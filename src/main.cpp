#include <Arduino.h>
#include <Wire.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <PubSubClient.h>
#include <time.h>
#include <sys/time.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include "DHT.h"

// 1. Cấu hình WiFi
const char* ssid     = "VNPT";
const char* password = "lkjhg1998";

// 2. Cấu hình EMQX Cloud Broker
const char* mqtt_server = "af0e0770.ala.asia-southeast1.emqxsl.com"; // VD: xxxxx.ala.asia-southeast1.emqxsl.com
const int   mqtt_port   = 8883;
const char* mqtt_user   = "web_client";
const char* mqtt_pass   = "123";
const char* mqtt_topic  = "smartroom/data"; 

WiFiClientSecure espClient;
PubSubClient mqttClient(espClient);

// 3. Cấu hình Thời gian (GMT+7)
const long gmtOffset_sec = 7 * 3600;
const int  daylightOffset_sec = 0;

// 4. Cấu hình DHT22 & OLED
#define DHTPIN 4
#define DHTTYPE DHT22
DHT dht(DHTPIN, DHTTYPE);

#define I2C_SDA 6
#define I2C_SCL 7
#define SCREEN_WIDTH 128
#define SCREEN_HEIGHT 64
#define OLED_RESET -1
#define SCREEN_ADDRESS 0x3C

Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, OLED_RESET);

const unsigned long SCREEN_INTERVAL = 15000;
unsigned long lastScreenSwitch = 0;
unsigned long lastDhtRead = 0;
unsigned long lastOledDraw = 0;
unsigned long lastMqttPub = 0;
unsigned long lastMqttReconnect = 0;
int currentScreen = 0;

float nhietDo = 0.0;
float doAm = 0.0;
bool dhtError = false;

void setFallbackTime() {
  struct tm tm_init = {0};
  tm_init.tm_year = 2026 - 1900;
  tm_init.tm_mon  = 11 - 1;
  tm_init.tm_mday = 30;
  tm_init.tm_hour = 23;
  tm_init.tm_min  = 37;
  tm_init.tm_sec  = 0;
  time_t t = mktime(&tm_init);
  struct timeval now = { .tv_sec = t, .tv_usec = 0 };
  settimeofday(&now, NULL);
}

void reconnectMQTT() {
  if (WiFi.status() != WL_CONNECTED) return;
  Serial.print("Dang ket noi EMQX Broker...");
  String clientId = "ESP32C6-" + String(random(0xffff), HEX);
  if (mqttClient.connect(clientId.c_str(), mqtt_user, mqtt_pass)) {
    Serial.println("Thanh cong!");
  } else {
    Serial.print("That bai, rc=");
    Serial.println(mqttClient.state());
  }
}

void drawAnalogClock(int cx, int cy, int r, int hour, int minute, int second) {
  display.drawCircle(cx, cy, r, SSD1306_WHITE);
  display.fillCircle(cx, cy, 2, SSD1306_WHITE);

  for (int i = 0; i < 12; i++) {
    if (i % 3 == 0) continue;
    float angle = i * 30 * PI / 180.0;
    display.drawLine(cx + (r - 2) * sin(angle), cy - (r - 2) * cos(angle),
                     cx + r * sin(angle), cy - r * cos(angle), SSD1306_WHITE);
  }

  display.setTextSize(1);
  display.setCursor(cx - 5, cy - r + 3);  display.print(F("12"));
  display.setCursor(cx + r - 7, cy - 3);  display.print(F("3"));
  display.setCursor(cx - 2, cy + r - 9);  display.print(F("6"));
  display.setCursor(cx - r + 3, cy - 3);  display.print(F("9"));

  float secAngle  = second * 6 * PI / 180.0;
  float minAngle  = (minute + second / 60.0) * 6 * PI / 180.0;
  float hourAngle = ((hour % 12) + minute / 60.0) * 30 * PI / 180.0;

  display.drawLine(cx, cy, cx + (r * 0.42) * sin(hourAngle), cy - (r * 0.42) * cos(hourAngle), SSD1306_WHITE);
  display.drawLine(cx, cy, cx + (r * 0.60) * sin(minAngle),  cy - (r * 0.60) * cos(minAngle),  SSD1306_WHITE);
  display.drawLine(cx, cy, cx + (r * 0.70) * sin(secAngle),  cy - (r * 0.70) * cos(secAngle),  SSD1306_WHITE);
}

void showTempHumScreen() {
  display.clearDisplay();
  if (dhtError) {
    display.setTextSize(1);
    display.setCursor(15, 28);
    display.println(F("Loi cam bien DHT22!"));
    display.display();
    return;
  }
  display.setTextSize(1);
  display.setCursor(0, 14);
  display.print(F("Temp:"));
  display.setTextSize(2);
  display.setCursor(52, 10);
  display.print(nhietDo, 1);
  display.setTextSize(1);
  display.print(F("o"));
  display.setTextSize(2);
  display.print(F("C"));

  display.drawLine(0, 32, 128, 32, SSD1306_WHITE);

  display.setTextSize(1);
  display.setCursor(0, 44);
  display.print(F("Humidity:"));
  display.setTextSize(2);
  display.setCursor(58, 40);
  display.print(doAm, 1);
  display.print(F("%"));
  display.display();
}

void showClockScreen() {
  struct tm timeinfo;
  getLocalTime(&timeinfo, 0);
  int h = timeinfo.tm_hour;
  int m = timeinfo.tm_min;
  int s = timeinfo.tm_sec;

  display.clearDisplay();
  drawAnalogClock(29, 32, 29, h, m, s);

  display.setTextSize(1);
  display.setCursor(64, 6);
  if (WiFi.status() == WL_CONNECTED) {
    display.print(F("WiFi:"));
    display.print(WiFi.SSID());
  } else {
    display.print(F("WiFi: Off"));
  }
  display.drawLine(64, 17, 128, 17, SSD1306_WHITE);

  display.setCursor(64, 26);
  display.printf("%02d:%02d:%02d", h, m, s);
  display.setCursor(64, 44);
  display.printf("%02d/%02d/%04d", timeinfo.tm_mday, timeinfo.tm_mon + 1, timeinfo.tm_year + 1900);
  display.display();
}

void setup() {
  Serial.begin(115200);
  Wire.begin(I2C_SDA, I2C_SCL);

  if (!display.begin(SSD1306_SWITCHCAPVCC, SCREEN_ADDRESS)) {
    while (true);
  }

  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);
  display.setTextWrap(false);
  display.setTextSize(1);
  display.setCursor(10, 28);
  display.println(F("Dang ket noi WiFi..."));
  display.display();

  configTime(gmtOffset_sec, daylightOffset_sec, "vn.pool.ntp.org", "time.google.com", "pool.ntp.org");
  setenv("TZ", "ICT-7", 1);
  tzset();
  setFallbackTime();

  WiFi.mode(WIFI_STA);
  WiFi.begin(ssid, password);
  unsigned long startAttempt = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - startAttempt < 10000) {
    delay(500);
  }

  if (WiFi.status() == WL_CONNECTED) {
    configTime(gmtOffset_sec, daylightOffset_sec, "vn.pool.ntp.org", "time.google.com", "pool.ntp.org");
  }

  // Bỏ qua kiểm tra chứng chỉ CA để kết nối nhanh với EMQX Cloud TLS
  espClient.setInsecure();
  mqttClient.setServer(mqtt_server, mqtt_port);

  dht.begin();
  doAm = dht.readHumidity();
  nhietDo = dht.readTemperature();
  dhtError = isnan(doAm) || isnan(nhietDo);
  lastScreenSwitch = millis();
}

void loop() {
  unsigned long now = millis();

  // Duy trì kết nối MQTT (thử lại mỗi 5s nếu mất kết nối)
  if (!mqttClient.connected()) {
    if (now - lastMqttReconnect >= 5000) {
      lastMqttReconnect = now;
      reconnectMQTT();
    }
  } else {
    mqttClient.loop();
  }

  // Đọc DHT22 mỗi 2 giây
  if (now - lastDhtRead >= 2000) {
    lastDhtRead = now;
    float h = dht.readHumidity();
    float t = dht.readTemperature();
    if (isnan(h) || isnan(t)) {
      dhtError = true;
    } else {
      dhtError = false;
      nhietDo = t;
      doAm = h;
    }
  }

  // Gửi dữ liệu JSON lên EMQX Cloud mỗi 5 giây
  if (mqttClient.connected() && !dhtError && (now - lastMqttPub >= 5000)) {
    lastMqttPub = now;
    struct tm timeinfo;
    getLocalTime(&timeinfo, 0);

    char timeStr[25];
    snprintf(timeStr, sizeof(timeStr), "%02d:%02d:%02d %02d/%02d/%04d",
             timeinfo.tm_hour, timeinfo.tm_min, timeinfo.tm_sec,
             timeinfo.tm_mday, timeinfo.tm_mon + 1, timeinfo.tm_year + 1900);

    char payload[128];
    snprintf(payload, sizeof(payload), "{\"temp\":%.1f,\"hum\":%.1f,\"time\":\"%s\"}",
             nhietDo, doAm, timeStr);

    mqttClient.publish(mqtt_topic, payload);
    Serial.print("Da gui MQTT: ");
    Serial.println(payload);
  }

  // Chuyển màn hình OLED mỗi 15 giây
  if (now - lastScreenSwitch >= SCREEN_INTERVAL) {
    lastScreenSwitch = now;
    currentScreen = (currentScreen + 1) % 2;
  }

  // Cập nhật OLED mỗi 250ms
  if (now - lastOledDraw >= 250) {
    lastOledDraw = now;
    if (currentScreen == 0) {
      showTempHumScreen();
    } else {
      showClockScreen();
    }
  }
}