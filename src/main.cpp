#include <Arduino.h>
#include <WiFi.h>
#include <Firebase_ESP_Client.h>
#include <time.h>

// 1. Cấu hình Wi-Fi & Firebase
#define WIFI_SSID "LADY"
#define WIFI_PASSWORD "Tien2005"
#define DATABASE_URL "https://becathongminh-7eea4-default-rtdb.asia-southeast1.firebasedatabase.app"
#define DATABASE_SECRET "G2SthLNnLRdICC6dJyFklItwKmDK2uXFL0MTmcL1"

// 2. Khai báo Chân GPIO
#define TRIG_PIN 5
#define ECHO_PIN 18
#define PUMP_IN_PIN  25  // Bơm thêm nước (IBT-4 IN1: Active HIGH)
#define PUMP_OUT_PIN 26  // Bơm rút nước (IBT-4 IN2: Active HIGH)
#define TANK_HEIGHT  40  // Chiều cao bể (cm)

// 3. Cấu hình Ngưỡng An Toàn & Timeout
const float WATER_FULL_LIMIT  = 32.0; // cm - Đầy nước -> Tự bật Bơm Ra xả bớt
const float WATER_EMPTY_LIMIT = 5.0;  // cm - Cạn nước -> Tự bật Bơm Vào cấp nước
const unsigned long MAX_PUMP_RUNTIME = 180000U; // 3 phút (ms) - Chống cháy bơm

// 4. Khởi tạo Đối tượng Firebase
FirebaseData fbdoData;
FirebaseData fbdoHistory;
FirebaseData fbdoControl;
FirebaseAuth auth;
FirebaseConfig config;

// Variable Quản lý Thời gian
unsigned long lastMeasureTime = 0;
unsigned long lastHistoryTime = 0;
const unsigned long REALTIME_INTERVAL = 2000;  // 2 Giây
const unsigned long HISTORY_INTERVAL  = 60000; // 1 Phút

// Biến Quản lý Trạng thái & Timeout của Bơm
bool statePumpIn = false;
bool statePumpOut = false;
bool isAutoMode = false; // Biến lưu trạng thái Chế độ Tự Động từ App
unsigned long pumpInStartMillis = 0;
unsigned long pumpOutStartMillis = 0;
bool isFirstHistorySent = false;

// Khai báo trước các hàm điều khiển
void setPumpOut(bool turnOn);
void setPumpIn(bool turnOn);

// --- Hàm Đo Mực Nước Siêu Âm (Lọc nhiễu Lấy Trung bình 5 mẫu) ---
float readWaterLevel() {
  float sumDistance = 0;
  int validSamples = 0;

  for (int i = 0; i < 5; i++) {
    digitalWrite(TRIG_PIN, LOW);
    delayMicroseconds(2);
    digitalWrite(TRIG_PIN, HIGH);
    delayMicroseconds(10);
    digitalWrite(TRIG_PIN, LOW);

    long duration = pulseIn(ECHO_PIN, HIGH, 30000); // Timeout 30ms
    if (duration > 0) {
      float dist = (duration * 0.0343) / 2.0;
      if (dist > 1.0 && dist <= TANK_HEIGHT + 10.0) {
        sumDistance += dist;
        validSamples++;
      }
    }
    delay(10);
  }

  if (validSamples == 0) return -1.0; 

  float avgDistance = sumDistance / validSamples;
  float waterLevel = TANK_HEIGHT - avgDistance;
  return (waterLevel < 0) ? 0.0 : waterLevel;
}

// --- HÀM ĐIỀU KHIỂN BƠM VÀO ---
void setPumpIn(bool turnOn) {
  if (statePumpIn == turnOn) return;
  statePumpIn = turnOn;

  if (statePumpIn) {
    digitalWrite(PUMP_OUT_PIN, LOW); // Khóa chéo: Tắt chiều ngược lại
    digitalWrite(PUMP_IN_PIN, HIGH); // IBT-4 Active HIGH -> BẬT
    pumpInStartMillis = millis();
    Serial.println("➔ [LỆNH] BƠM VÀO: BẬT");
  } else {
    digitalWrite(PUMP_IN_PIN, LOW);  // IBT-4 Active HIGH -> TẮT
    Serial.println("➔ [LỆNH] BƠM VÀO: TẮT");
  }
}

// --- HÀM ĐIỀU KHIỂN BƠM RA ---
void setPumpOut(bool turnOn) {
  if (statePumpOut == turnOn) return;
  statePumpOut = turnOn;

  if (statePumpOut) {
    digitalWrite(PUMP_IN_PIN, LOW);   // Khóa chéo: Tắt chiều ngược lại
    digitalWrite(PUMP_OUT_PIN, HIGH); // IBT-4 Active HIGH -> BẬT
    pumpOutStartMillis = millis();
    Serial.println("➔ [LỆNH] BƠM RA: BẬT");
  } else {
    digitalWrite(PUMP_OUT_PIN, LOW);  // IBT-4 Active HIGH -> TẮT
    Serial.println("➔ [LỆNH] BƠM RA: TẮT");
  }
}

void setup() {
  Serial.begin(115200);

  pinMode(TRIG_PIN, OUTPUT);
  pinMode(ECHO_PIN, INPUT);
  pinMode(PUMP_IN_PIN, OUTPUT);
  pinMode(PUMP_OUT_PIN, OUTPUT);

  // Mặc định TẮT cả 2 chiều khi mới bật điện (IBT-4: LOW = TẮT)
  digitalWrite(PUMP_IN_PIN, LOW);
  digitalWrite(PUMP_OUT_PIN, LOW);

  // Kết nối Wi-Fi
  Serial.print("Đang kết nối Wi-Fi");
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
    Serial.print(".");
  }
  Serial.println("\nWi-Fi đã kết nối!");

  // Đồng bộ Giờ NTP Google
  configTime(25200, 0, "time.google.com", "pool.ntp.org");
  Serial.print("Đang đồng bộ giờ Internet");
  struct tm timeinfo;
  int retryNTP = 0;
  while (!getLocalTime(&timeinfo) && retryNTP < 10) {
    delay(500);
    Serial.print(".");
    retryNTP++;
  }
  if (retryNTP >= 10) {
    Serial.println("\n[CẢNH BÁO] Không lấy được giờ NTP, vẫn tiếp tục chạy!");
  } else {
    Serial.println("\nĐồng bộ thời gian THÀNH CÔNG!");
  }

  // Kết nối Firebase
  config.database_url = DATABASE_URL;
  config.signer.tokens.legacy_token = DATABASE_SECRET;
 
  Firebase.reconnectWiFi(true);
  Firebase.begin(&config, &auth);

  // Đọc trực tiếp trạng thái AutoMode khi khởi động
  if (Firebase.ready()) {
    if (Firebase.RTDB.getBool(&fbdoData, "SmartFishTank/Controls/autoMode")) {
      isAutoMode = fbdoData.boolData();
      Serial.printf("===> Trạng thái AutoMode ban đầu: %s <===\n", isAutoMode ? "BẬT (ON)" : "TẮT (OFF)");
    }
  }

  if (!Firebase.RTDB.beginStream(&fbdoControl, "SmartFishTank/Controls")) {
    Serial.printf("Lỗi tạo Stream Firebase: %s\n", fbdoControl.errorReason().c_str());
  }
}

void loop() {
  unsigned long currentMillis = millis();

  // -------------------------------------------------------------
  // TIẾN TRÌNH 1: ĐỌC MỰC NƯỚC & XỬ LÝ CHẾ ĐỘ TỰ ĐỘNG (MỖI 2 GIÂY)
  // -------------------------------------------------------------
  if (currentMillis - lastMeasureTime >= REALTIME_INTERVAL) {
    lastMeasureTime = currentMillis;

    float waterLevel = readWaterLevel();

    if (waterLevel >= 0) {
      Serial.printf("Mực nước: %.1f cm | AutoMode: %s | Bơm Vào: %s | Bơm Ra: %s\n",
                    waterLevel, isAutoMode ? "ON" : "OFF", statePumpIn ? "ON" : "OFF", statePumpOut ? "ON" : "OFF");

      if (Firebase.ready()) {
        Firebase.RTDB.setFloat(&fbdoData, "SmartFishTank/Sensors/waterLevel", waterLevel);
      }

      // 🤖 XỬ LÝ TỰ ĐỘNG ĐẦY ĐỦ 2 CHIỀU HÚT / ĐẨY
      if (isAutoMode) {
        
        // Kịch bản 1: Nước quá đầy (>= 32cm) -> BẬT Bơm Ra để xả nước
        if (waterLevel >= WATER_FULL_LIMIT) {
          if (statePumpIn) setPumpIn(false); // Ngắt ngay Bơm Vào nếu đang bật
          
          if (!statePumpOut) {
            Serial.println("🤖 [TỰ ĐỘNG] Nước quá đầy (>= 32cm)! BẬT Bơm Ra để xả bớt.");
            setPumpOut(true);
          }
        } 
        // Kịch bản 2: Nước quá cạn (<= 5cm) -> BẬT Bơm Vào để bơm cấp nước
        else if (waterLevel <= WATER_EMPTY_LIMIT) {
          if (statePumpOut) setPumpOut(false); // Ngắt ngay Bơm Ra nếu đang bật
          
          if (!statePumpIn) {
            Serial.println("🤖 [TỰ ĐỘNG] Nước cạn (<= 5cm)! BẬT Bơm Vào để thêm nước.");
            setPumpIn(true);
          }
        }
        // Kịch bản 3: Nước nằm trong khoảng an toàn (Từ 5cm đến 32cm)
        else {
          // Khi Bơm Ra đang xả mà nước đã hạ xuống dưới 28cm -> TẮT Bơm Ra
          if (statePumpOut && waterLevel <= (WATER_FULL_LIMIT - 4.0)) {
            Serial.println("🤖 [TỰ ĐỘNG] Mực nước đã hạ về mức an toàn (< 28cm)! TẮT Bơm Ra.");
            setPumpOut(false);
          }
        }

      }

    } else {
      Serial.println("⚠️ Lỗi: Không đọc được cảm biến siêu âm!");
    }
  }

  // 🛡️ BẢO VỆ TIMEOUT: ĐÃ SỬA LỖI TRÀN SỐ (Dùng trực tiếp millis() thời gian thực)
  if (statePumpIn && (millis() - pumpInStartMillis >= MAX_PUMP_RUNTIME)) {
    Serial.println("⛔ [CẢNH BÁO] Bơm Vào chạy quá 3 phút! Tự động ngắt.");
    setPumpIn(false);
  }
  if (statePumpOut && (millis() - pumpOutStartMillis >= MAX_PUMP_RUNTIME)) {
    Serial.println("⛔ [CẢNH BÁO] Bơm Ra chạy quá 3 phút! Tự động ngắt.");
    setPumpOut(false);
  }

  // -------------------------------------------------------------
  // TIẾN TRÌNH 2: GỬI LỊCH SỬ MỰC NƯỚC (MỖI 1 PHÚT)
  // -------------------------------------------------------------
  if (!isFirstHistorySent || (currentMillis - lastHistoryTime >= HISTORY_INTERVAL)) {
    lastHistoryTime = currentMillis;

    if (Firebase.ready()) {
      time_t now;
      time(&now);

      if (now > 1600000000) {
        float waterLevel = readWaterLevel();
        if (waterLevel < 0) waterLevel = 0;

        struct tm * ti = localtime(&now);
        char dateTimeStr[20];
        sprintf(dateTimeStr, "%04d-%02d-%02d %02d:%02d:%02d",
                ti->tm_year + 1900, ti->tm_mon + 1, ti->tm_mday,
                ti->tm_hour, ti->tm_min, ti->tm_sec);

        FirebaseJson historyJson;
        historyJson.set("waterLevel", (int)waterLevel);
        historyJson.set("timestamp", (double)now);
        historyJson.set("datetime", dateTimeStr);

        String historyPath = "SmartFishTank/Sensors_History/" + String(now);

        if (Firebase.RTDB.setJSON(&fbdoHistory, historyPath.c_str(), &historyJson)) {
          Serial.println("===> ĐÃ LƯU LỊCH SỬ MỰC NƯỚC THÀNH CÔNG! <===");
          isFirstHistorySent = true;
        } else {
          Serial.printf("Lỗi lưu lịch sử: %s\n", fbdoHistory.errorReason().c_str());
        }
      }
    }
  }

  // -------------------------------------------------------------
  // TIẾN TRÌNH 3: LẮNG NGHE LỆNH TỪ APP REALTIME (STREAM LINH HOẠT)
  // -------------------------------------------------------------
  if (Firebase.ready() && Firebase.RTDB.readStream(&fbdoControl)) {
    if (fbdoControl.streamAvailable()) {
      String path = fbdoControl.dataPath();
      String dataType = fbdoControl.dataType();

      if (path == "/autoMode" || path == "/automode") {
        if (dataType == "boolean") isAutoMode = fbdoControl.boolData();
        else if (dataType == "int") isAutoMode = (fbdoControl.intData() == 1);
        else if (dataType == "string") isAutoMode = (fbdoControl.stringData() == "true");
        Serial.printf("[APP Realtime] Chế độ Tự Động: %s\n", isAutoMode ? "BẬT" : "TẮT");
      }
      else if (path == "/pumpIn" || path == "/pumpin") {
        bool val = false;
        if (dataType == "boolean") val = fbdoControl.boolData();
        else if (dataType == "int") val = (fbdoControl.intData() == 1);
        if (!isAutoMode) setPumpIn(val);
      }
      else if (path == "/pumpOut" || path == "/pumpout") {
        bool val = false;
        if (dataType == "boolean") val = fbdoControl.boolData();
        else if (dataType == "int") val = (fbdoControl.intData() == 1);
        if (!isAutoMode) setPumpOut(val);
      }
      else if (path == "/" && dataType == "json") {
        FirebaseJson json = fbdoControl.jsonObject();
        FirebaseJsonData result;

        if (json.get(result, "autoMode") || json.get(result, "automode")) {
          if (result.typeNum == FirebaseJson::JSON_BOOL) isAutoMode = result.boolValue;
          else if (result.typeNum == FirebaseJson::JSON_INT) isAutoMode = (result.intValue == 1);
          else if (result.typeNum == FirebaseJson::JSON_STRING) isAutoMode = (result.stringValue == "true");
        }

        if (!isAutoMode) {
          if (json.get(result, "pumpIn") || json.get(result, "pumpin")) {
            bool val = (result.typeNum == FirebaseJson::JSON_BOOL) ? result.boolValue : (result.intValue == 1);
            setPumpIn(val);
          }
          if (json.get(result, "pumpOut") || json.get(result, "pumpout")) {
            bool val = (result.typeNum == FirebaseJson::JSON_BOOL) ? result.boolValue : (result.intValue == 1);
            setPumpOut(val);
          }
        }
      }
    }
  }
}