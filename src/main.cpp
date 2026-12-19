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
#include "secrets.h"

// 1. Cấu hình WiFi
const char* ssid     = WIFI_SSID;
const char* password = WIFI_PASSWORD;

// 2. Cấu hình EMQX Cloud Broker
const char* mqtt_server = MQTT_SERVER;
const int   mqtt_port   = MQTT_PORT;
const char* mqtt_user   = MQTT_USER;
const char* mqtt_pass   = MQTT_PASS;
const char* mqtt_topic  = MQTT_TOPIC;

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

// 5. Cấu hình MQ135 & Còi Buzzer
#define MQ135_PIN 0            // Chân ADC1_CH0 đọc AO của MQ135
#define BUZZER_PIN 12          // Chân điều khiển còi báo động
#define BUZZER_ACTIVE_LOW true // true nếu kích mức LOW là kêu

const int MQ135_THRESHOLD = 1800; // Ngưỡng cảnh báo (tùy chỉnh khi test thực tế từ 0-4095)
int mq135Raw = 0;
bool airAlert = false;
unsigned long lastMqRead = 0;
unsigned long lastBeepMs = 0;
bool beepState = false;

void setBuzzer(bool on) {
  if (BUZZER_ACTIVE_LOW) {
    digitalWrite(BUZZER_PIN, on ? LOW : HIGH);
  } else {
    digitalWrite(BUZZER_PIN, on ? HIGH : LOW);
  }
}

// 6. Cấu trúc dữ liệu & Chân cho 2 bộ bàn ghế
struct DeskUnit {
  uint8_t pinPerson;
  uint8_t pinItem;
  uint8_t pinLed;
  bool hasPerson;
  bool hasItem;
  int state;                 // 0: EMPTY, 1: OCCUPIED, 2: TEMP_AWAY (5s), 3: LEFT_BEHIND (15s)
  unsigned long awayStartMs; // Mốc thời gian bắt đầu vắng người nhưng còn đồ
  unsigned long lastBlinkMs;
  bool ledLevel;
};

DeskUnit desks[2] = {
  {1, 2, 10, false, false, 0, 0, 0, false}, // Bàn 1: Người=GPIO1, Đồ=GPIO2, LED=GPIO10
  {3, 5, 11, false, false, 0, 0, 0, false}  // Bàn 2: Người=GPIO3, Đồ=GPIO5, LED=GPIO11
};

const unsigned long TEMP_AWAY_MS   = 5000;  // 5s tạm vắng -> nháy chậm
const unsigned long LEFT_BEHIND_MS = 15000; // 15s quên đồ -> nháy nhanh

const unsigned long SCREEN_INTERVAL = 15000;
unsigned long lastScreenSwitch = 0;
unsigned long lastDhtRead = 0;
unsigned long lastOledDraw = 0;
unsigned long lastMqttPub = 0;
unsigned long lastMqttReconnect = 0;
unsigned long lastWifiCheck = 0;
int currentScreen = 0;

float nhietDo = 0.0;
float doAm = 0.0;
bool dhtError = false;
bool stateChangedFlag = false;

void setFallbackTime() {
  struct tm tm_init = {0};
  tm_init.tm_year = 2026 - 1900;
  tm_init.tm_mon  = 12 - 1;
  tm_init.tm_mday = 15;
  tm_init.tm_hour = 23;
  tm_init.tm_min  = 30;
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

void updateDesks(unsigned long now) {
  for (int i = 0; i < 2; i++) {
    // Công tắc nối GND với INPUT_PULLUP -> LOW là đang bị nhấn
    bool p = (digitalRead(desks[i].pinPerson) == LOW);
    bool it = (digitalRead(desks[i].pinItem) == LOW);

    if (p != desks[i].hasPerson || it != desks[i].hasItem) {
      desks[i].hasPerson = p;
      desks[i].hasItem = it;
      stateChangedFlag = true;
    }

    int newState = 0;

    if (p) {
      // Có người ngồi (có đồ hoặc không đồ đều tính là đang sử dụng)
      newState = 1;
      desks[i].awayStartMs = 0;
    } else if (it) {
      // Không có người nhưng có đồ trên bàn
      if (desks[i].awayStartMs == 0) {
        desks[i].awayStartMs = now;
      }
      unsigned long elapsed = now - desks[i].awayStartMs;

      if (elapsed >= LEFT_BEHIND_MS) {
        newState = 3; // Quên đồ >= 15s
      } else if (elapsed >= TEMP_AWAY_MS) {
        newState = 2; // Tạm vắng >= 5s
      } else {
        newState = 1; // Dưới 5s giữ trạng thái vừa đứng dậy
      }
    } else {
      // Không người, không đồ
      newState = 0;
      desks[i].awayStartMs = 0;
    }

    if (newState != desks[i].state) {
      desks[i].state = newState;
      stateChangedFlag = true;
    }

    // Điều khiển LED theo trạng thái
    if (desks[i].state == 0) {
      desks[i].ledLevel = false;
      digitalWrite(desks[i].pinLed, LOW);
    } else if (desks[i].state == 1) {
      desks[i].ledLevel = true;
      digitalWrite(desks[i].pinLed, HIGH);
    } else if (desks[i].state == 2) {
      // Nháy chậm: đổi trạng thái mỗi 500ms
      if (now - desks[i].lastBlinkMs >= 500) {
        desks[i].lastBlinkMs = now;
        desks[i].ledLevel = !desks[i].ledLevel;
        digitalWrite(desks[i].pinLed, desks[i].ledLevel ? HIGH : LOW);
      }
    } else if (desks[i].state == 3) {
      // Nháy nhanh: đổi trạng thái mỗi 150ms
      if (now - desks[i].lastBlinkMs >= 150) {
        desks[i].lastBlinkMs = now;
        desks[i].ledLevel = !desks[i].ledLevel;
        digitalWrite(desks[i].pinLed, desks[i].ledLevel ? HIGH : LOW);
      }
    }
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

  // Khởi tạo chân MQ135 & Còi Buzzer
  pinMode(MQ135_PIN, INPUT);
  pinMode(BUZZER_PIN, OUTPUT);
  setBuzzer(false);

  // Khởi tạo chân công tắc & LED cho 2 bàn
  for (int i = 0; i < 2; i++) {
    pinMode(desks[i].pinPerson, INPUT_PULLUP);
    pinMode(desks[i].pinItem, INPUT_PULLUP);
    pinMode(desks[i].pinLed, OUTPUT);
    digitalWrite(desks[i].pinLed, LOW);
  }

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

  espClient.setInsecure();
  mqttClient.setServer(mqtt_server, mqtt_port);
  mqttClient.setBufferSize(512);

  dht.begin();
  doAm = dht.readHumidity();
  nhietDo = dht.readTemperature();
  dhtError = isnan(doAm) || isnan(nhietDo);
  lastScreenSwitch = millis();
}

void loop() {
  unsigned long now = millis();

  // Tự động kiểm tra và kết nối lại Wi-Fi nếu rớt mạng
  if (WiFi.status() != WL_CONNECTED && (now - lastWifiCheck >= 10000)) {
    lastWifiCheck = now;
    WiFi.disconnect();
    WiFi.begin(ssid, password);
  }

  // Duy trì kết nối MQTT
  if (!mqttClient.connected()) {
    if (now - lastMqttReconnect >= 5000) {
      lastMqttReconnect = now;
      reconnectMQTT();
    }
  } else {
    mqttClient.loop();
  }

  // Cập nhật liên tục logic 2 bộ bàn ghế và LED
  updateDesks(now);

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

  // Đọc cảm biến MQ135 mỗi 1 giây
  if (now - lastMqRead >= 1000) {
    lastMqRead = now;
    long sum = 0;
    for (int i = 0; i < 5; i++) {
      sum += analogRead(MQ135_PIN);
    }
    mq135Raw = sum / 5;
    airAlert = (mq135Raw >= MQ135_THRESHOLD);
  }

  // Điều khiển còi báo động khi chất lượng không khí vượt ngưỡng
  if (airAlert) {
    if (now - lastBeepMs >= 500) {
      lastBeepMs = now;
      beepState = !beepState;
      setBuzzer(beepState);
    }
  } else {
    beepState = false;
    setBuzzer(false);
  }

  // Gửi MQTT mỗi 5 giây HOẶC gửi ngay lập tức khi trạng thái bàn thay đổi
  if (mqttClient.connected() && ((now - lastMqttPub >= 5000) || stateChangedFlag)) {
    lastMqttPub = now;
    stateChangedFlag = false;

    struct tm timeinfo;
    getLocalTime(&timeinfo, 0);

    char timeStr[25];
    snprintf(timeStr, sizeof(timeStr), "%02d:%02d:%02d %02d/%02d/%04d",
             timeinfo.tm_hour, timeinfo.tm_min, timeinfo.tm_sec,
             timeinfo.tm_mday, timeinfo.tm_mon + 1, timeinfo.tm_year + 1900);

    unsigned long d1Away = (desks[0].awayStartMs > 0) ? (now - desks[0].awayStartMs) / 1000 : 0;
    unsigned long d2Away = (desks[1].awayStartMs > 0) ? (now - desks[1].awayStartMs) / 1000 : 0;

    char payload[384];
    snprintf(payload, sizeof(payload),
             "{\"temp\":%.1f,\"hum\":%.1f,\"air\":%d,\"airAlert\":%d,\"time\":\"%s\","
             "\"d1\":{\"p\":%d,\"i\":%d,\"st\":%d,\"sec\":%lu},"
             "\"d2\":{\"p\":%d,\"i\":%d,\"st\":%d,\"sec\":%lu}}",
             dhtError ? 0.0 : nhietDo,
             dhtError ? 0.0 : doAm,
             mq135Raw,
             airAlert ? 1 : 0,
             timeStr,
             desks[0].hasPerson ? 1 : 0, desks[0].hasItem ? 1 : 0, desks[0].state, d1Away,
             desks[1].hasPerson ? 1 : 0, desks[1].hasItem ? 1 : 0, desks[1].state, d2Away);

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