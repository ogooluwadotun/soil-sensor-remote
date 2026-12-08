#include <Arduino.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>

// === CONFIGURATION ===
uint8_t sensorMAC[] = {0xF4, 0x2D, 0xC9, 0x71, 0x74, 0xFC};
const char* WIFI_SSID = "TECNO SPARK 10 5G";
const char* WIFI_PASS = "99999999";
const char* FIREBASE_URL = "https://soil-sensor-2725e-default-rtdb.firebaseio.com";

#define BTN_PAGE   32   // Single button: cycles 1 -> 2 -> 3 -> 1
#define BTN_SCAN   14   // Instant scan button
#define LED_GREEN  25
#define LED_RED    26
#define BUZZER_PIN 27

LiquidCrystal_I2C lcd(0x27, 20, 4);

typedef struct __attribute__((packed)) {
  float moisture;
  float temperature;
  uint16_t ec;
  float ph;
  uint16_t nitrogen;
  uint16_t phosphorus;
  uint16_t potassium;
  bool valid;
} SoilPacket;

typedef struct __attribute__((packed)) {
  uint8_t command;
} CommandPacket;

SoilPacket latestData = {0, 0, 0, 0, 0, 0, 0, false};
bool hasReceivedAny = false;
volatile bool needsLCDUpdate = false;
volatile bool needsFirebasePush = false;
volatile bool webScanRequested = false;

int currentPage = 0;
unsigned long lastBtnPress = 0;

String getSoilCondition(const SoilPacket &d) {
  if (!d.valid) return "Sensor Error";
  if (d.moisture < 15.0) return "Dry / Sandy";
  if (d.moisture > 60.0) return "Waterlogged/Clay";
  if (d.ec > 1500) return "Saline Loam";
  return "Sandy Loam";
}

String getRecommendedCrops(const SoilPacket &d) {
  if (!d.valid) return "None";
  String crops = "";
  float ph = d.ph;
  uint16_t n = d.nitrogen, p = d.phosphorus, k = d.potassium;

  if (ph >= 5.5 && ph <= 7.5 && n >= 20 && p >= 15) crops += "Maize, ";
  if (ph >= 5.0 && ph <= 7.0 && k >= 40)            crops += "Cassava, ";
  if (ph >= 5.5 && ph <= 7.0 && d.moisture >= 45)   crops += "Rice, ";
  if (ph >= 5.5 && ph <= 7.5 && p >= 10)            crops += "Cowpea, ";
  if (ph >= 5.5 && ph <= 6.8 && n >= 25 && k >= 50) crops += "Yam, ";
  if (ph >= 5.8 && ph <= 7.0 && n >= 30 && p >= 20) crops += "Tomato, ";

  if (crops.length() == 0) return "Marginal (Amend)";
  crops.remove(crops.length() - 2);
  return crops;
}

void beep(int ms) {
  digitalWrite(BUZZER_PIN, HIGH);
  delay(ms);
  digitalWrite(BUZZER_PIN, LOW);
}

void triggerRemoteScan() {
  CommandPacket cmd = {1};
  esp_now_send(sensorMAC, (uint8_t *)&cmd, sizeof(cmd));
  beep(60);
  lcd.setCursor(0, 0);
  lcd.print("Scanning sensor...  ");
}

void updateLCD() {
  lcd.clear();
  if (!hasReceivedAny) {
    lcd.setCursor(0, 0); lcd.print("  SOILSENSE REMOTE  ");
    lcd.setCursor(0, 1); lcd.print("Waiting for node... ");
    lcd.setCursor(0, 2); lcd.print("WiFi: Connected     ");
    lcd.setCursor(0, 3); lcd.printf("Ch:%d  Firebase RTDB", WiFi.channel());
    return;
  }

  if (currentPage == 0) {
    lcd.setCursor(0, 0); lcd.print("NPK NUTRIENTS  (1/3)");
    lcd.setCursor(0, 1); lcd.printf("N: %d mg/kg", latestData.nitrogen);
    lcd.setCursor(0, 2); lcd.printf("P: %d mg/kg", latestData.phosphorus);
    lcd.setCursor(0, 3); lcd.printf("K: %d mg/kg %s", latestData.potassium, latestData.valid ? "[OK]" : "[ERR]");
  } else if (currentPage == 1) {
    lcd.setCursor(0, 0); lcd.print("SOIL METRICS   (2/3)");
    lcd.setCursor(0, 1); lcd.printf("pH: %.1f   EC: %d", latestData.ph, latestData.ec);
    lcd.setCursor(0, 2); lcd.printf("Moist: %.1f %%", latestData.moisture);
    lcd.setCursor(0, 3); lcd.printf("Temp:  %.1f C", latestData.temperature);
  } else {
    lcd.setCursor(0, 0); lcd.print("CROP ADVISORY  (3/3)");
    lcd.setCursor(0, 1); lcd.print("Soil: " + getSoilCondition(latestData));
    String crops = getRecommendedCrops(latestData);
    lcd.setCursor(0, 2); lcd.print(crops.substring(0, 20));
    if (crops.length() > 20) {
      lcd.setCursor(0, 3); lcd.print(crops.substring(20, 40));
    }
  }
}

void pushToFirebase(const SoilPacket &d) {
  if (WiFi.status() != WL_CONNECTED) return;
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setTimeout(3000);
  http.begin(client, String(FIREBASE_URL) + "/soil.json");
  http.addHeader("Content-Type", "application/json");

  String json = "{";
  json += "\"valid\":" + String(d.valid ? "true" : "false") + ",";
  json += "\"nitrogen\":" + String(d.nitrogen) + ",";
  json += "\"phosphorus\":" + String(d.phosphorus) + ",";
  json += "\"potassium\":" + String(d.potassium) + ",";
  json += "\"ph\":" + String(d.ph, 1) + ",";
  json += "\"moisture\":" + String(d.moisture, 1) + ",";
  json += "\"ec\":" + String(d.ec) + ",";
  json += "\"temperature\":" + String(d.temperature, 1) + ",";
  json += "\"soilType\":\"" + getSoilCondition(d) + "\",";
  json += "\"crops\":\"" + getRecommendedCrops(d) + "\"";
  json += "}";

  int code = http.PUT(json);
  Serial.printf("Firebase Push HTTP %d\n", code);
  http.end();
}

void checkFirebaseScanCommand() {
  if (WiFi.status() != WL_CONNECTED) return;
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setTimeout(3000);
  http.begin(client, String(FIREBASE_URL) + "/command/scan.json");
  int code = http.GET();
  if (code == 200) {
    String payload = http.getString();
    if (payload == "true") {
      http.end();
      HTTPClient resetHttp;
      resetHttp.setTimeout(3000);
      resetHttp.begin(client, String(FIREBASE_URL) + "/command/scan.json");
      resetHttp.PUT("false");
      resetHttp.end();
      webScanRequested = true; // Hand off to Core 1 for LCD/ESP-NOW
      return;
    }
  }
  http.end();
}

// Background task pinned to Core 0 — handles all slow HTTPS calls
void firebaseTask(void *pvParameters) {
  unsigned long lastCheck = 0;
  for (;;) {
    if (needsFirebasePush) {
      needsFirebasePush = false;
      SoilPacket snapshot = latestData;
      pushToFirebase(snapshot);
    }

    if (millis() - lastCheck >= 5000) {
      lastCheck = millis();
      checkFirebaseScanCommand();
    }

    vTaskDelay(pdMS_TO_TICKS(100));
  }
}

#if ESP_ARDUINO_VERSION_MAJOR >= 3
void OnDataRecv(const esp_now_recv_info_t *info, const uint8_t *incomingData, int len) {
#else
void OnDataRecv(const uint8_t *mac, const uint8_t *incomingData, int len) {
#endif
  if (len == sizeof(SoilPacket)) {
    memcpy(&latestData, incomingData, sizeof(latestData));
    hasReceivedAny = true;
    digitalWrite(LED_GREEN, latestData.valid ? HIGH : LOW);
    digitalWrite(LED_RED, latestData.valid ? LOW : HIGH);
    needsLCDUpdate = true;
    needsFirebasePush = true;
  }
}

void setup() {
  Serial.begin(115200);
  pinMode(BTN_PAGE, INPUT_PULLUP);
  pinMode(BTN_SCAN, INPUT_PULLUP);
  pinMode(LED_GREEN, OUTPUT);
  pinMode(LED_RED, OUTPUT);
  pinMode(BUZZER_PIN, OUTPUT);

  Wire.begin(21, 22);
  lcd.init();
  lcd.backlight();
  lcd.setCursor(0, 0); lcd.print("Connecting WiFi...");

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  while (WiFi.status() != WL_CONNECTED) {
    delay(400);
    Serial.print(".");
  }
  esp_wifi_set_ps(WIFI_PS_NONE); // Keep radio awake for snappy ESP-NOW
  Serial.printf("\nConnected! Wi-Fi Channel: %d\n", WiFi.channel());

  if (esp_now_init() != ESP_OK) {
    Serial.println("ESP-NOW Init Failed");
    return;
  }
  esp_now_register_recv_cb(OnDataRecv);

  esp_now_peer_info_t peerInfo = {};
  memcpy(peerInfo.peer_addr, sensorMAC, 6);
  peerInfo.channel = 0;
  peerInfo.encrypt = false;
  esp_now_add_peer(&peerInfo);

  // Run Firebase on Core 0 with 8KB stack for TLS
  xTaskCreatePinnedToCore(firebaseTask, "FirebaseTask", 8192, NULL, 1, NULL, 0);

  updateLCD();
  beep(100);
}

void loop() {
  if (needsLCDUpdate) {
    needsLCDUpdate = false;
    updateLCD();
  }

  if (webScanRequested) {
    webScanRequested = false;
    triggerRemoteScan();
  }

  // Single Page Button: Cycles 1 -> 2 -> 3 -> 1
  if (digitalRead(BTN_PAGE) == LOW && millis() - lastBtnPress > 250) {
    lastBtnPress = millis();
    currentPage = (currentPage + 1) % 3;
    updateLCD();
  }

  // Instant Scan Button
  if (digitalRead(BTN_SCAN) == LOW && millis() - lastBtnPress > 400) {
    lastBtnPress = millis();
    triggerRemoteScan();
  }
}