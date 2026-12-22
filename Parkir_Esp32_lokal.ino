// ===================== PARKIR CANGGIH - DASHBOARD LOKAL =====================
// Data dikirim lewat WiFi ke server di laptop (server.py), tanpa Blynk.

#include <SPI.h>
#include <MFRC522.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <LiquidCrystal_I2C.h>
#include <ESP32Servo.h>

// ===================== PIN & KONFIGURASI =====================
#define SS_PIN   5
#define RST_PIN  4

const int PIN_SERVO  = 15;
const int PIN_BUZZER = 13;

const int SERVO_CLOSED = 0;
const int SERVO_OPEN   = 90;

const unsigned long OPEN_DURATION_MS   = 3000;
const unsigned long DENIED_DURATION_MS = 2000;
const unsigned long RFID_REFRESH_MS    = 5000;
const unsigned long WIFI_RETRY_MS      = 30000;
const unsigned long SERVER_FRESH_MS    = 25000;   // server dianggap tersambung jika sukses dalam 25 detik

char ssid[] = "realme C71";
char pass[] = "11111111";

// ===================== SERVER DASHBOARD (LAPTOP) =====================
// Isi dengan "Alamat untuk ESP32" yang tampil saat server.py dijalankan.
// Laptop dan ESP32 harus berada di WiFi yang sama.
const char* SERVER_URL = "http://10.157.71.16:5000";
const char* SERVER_KEY = "muhammad";   // harus sama dengan SECRET di server.py

// ===================== DATA KARTU =====================
const int CARD_COUNT = 4;
const char* masterCards[CARD_COUNT] = {"D1 10 3B 66", "A6 1A 27 DF", "08 10 46 7D", "08 3A 71 A7"};
const char* memberNames[CARD_COUNT] = {"Member 1", "Member 2", "Member 3", "Muhammad"};

// ===================== OBJEK =====================
MFRC522 rfid(SS_PIN, RST_PIN);
LiquidCrystal_I2C lcd(0x27, 16, 2);
Servo gate;

// ===================== STATE MACHINE =====================
enum State { STANDBY, GATE_OPEN, DENIED };
State state = STANDBY;
unsigned long stateStart = 0;

// ===================== BUZZER (non-blocking) =====================
unsigned long buzzerOffAt = 0;
bool buzzerOn = false;

void beep(unsigned int freq, unsigned int durationMs) {
#if ESP_ARDUINO_VERSION_MAJOR >= 3
  tone(PIN_BUZZER, freq);
#else
  ledcWriteTone(4, freq);
#endif
  buzzerOn = true;
  buzzerOffAt = millis() + durationMs;
}

void updateBuzzer() {
  if (buzzerOn && millis() >= buzzerOffAt) {
#if ESP_ARDUINO_VERSION_MAJOR >= 3
    noTone(PIN_BUZZER);
#else
    ledcWriteTone(4, 0);
#endif
    buzzerOn = false;
  }
}

// ===================== LCD HELPER =====================
char statusChar = 'x';   // * server tersambung, ~ WiFi saja, x offline

void drawStatus() {
  lcd.setCursor(15, 0);
  lcd.print(statusChar);
}

void lcdLine(uint8_t row, const String& text) {
  String t = text;
  int width = (row == 0) ? 15 : 16;   // kolom terakhir baris 0 untuk ikon status
  while ((int)t.length() < width) t += ' ';
  lcd.setCursor(0, row);
  lcd.print(t.substring(0, width));
  if (row == 0) drawStatus();
}

void showStandby() {
  lcdLine(0, "MUHAMMAD CENTER");
  lcdLine(1, "TAP YOUR CARD");
}

// ===================== KIRIM DATA KE SERVER =====================
struct LogItem {
  char uid[24];
  char name[24];
  char status[12];
  unsigned long tapMs;
};

QueueHandle_t logQueue = NULL;
volatile unsigned long lastServerOk = 0;
volatile bool everServerOk = false;

String urlEncode(const char* s) {
  String out = "";
  const char* hex = "0123456789ABCDEF";
  for (; *s; s++) {
    unsigned char c = (unsigned char)*s;
    if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
      out += (char)c;
    } else {
      out += '%';
      out += hex[c >> 4];
      out += hex[c & 15];
    }
  }
  return out;
}

bool postForm(const char* path, const String& body, int& code) {
  WiFiClient client;
  HTTPClient http;
  http.setConnectTimeout(3000);
  http.setTimeout(4000);
  if (!http.begin(client, String(SERVER_URL) + path)) {
    code = -1;
    return false;
  }
  http.addHeader("Content-Type", "application/x-www-form-urlencoded");
  code = http.POST(body);
  http.end();
  if (code == 200) {
    lastServerOk = millis();
    everServerOk = true;
    return true;
  }
  return false;
}

// Berjalan di tugas terpisah supaya palang dan RFID tidak tertahan.
// Log yang belum terkirim ditahan sampai WiFi dan server tersedia lagi.
// Kalau tidak ada log, kirim sinyal "hidup" tiap 10 detik.
void netTask(void* param) {
  LogItem item;
  for (;;) {
    if (xQueueReceive(logQueue, &item, 10000 / portTICK_PERIOD_MS) == pdTRUE) {
      for (;;) {
        if (WiFi.status() != WL_CONNECTED) {
          vTaskDelay(5000 / portTICK_PERIOD_MS);
          continue;
        }
        unsigned long ago = (millis() - item.tapMs) / 1000;
        String body = String("kunci=") + urlEncode(SERVER_KEY) +
                      "&uid=" + urlEncode(item.uid) +
                      "&nama=" + urlEncode(item.name) +
                      "&status=" + urlEncode(item.status) +
                      "&lalu=" + String(ago);
        int code = 0;
        if (postForm("/api/log", body, code)) break;
        Serial.printf("Kirim log gagal (HTTP %d)\n", code);
        if (code >= 400 && code < 500) break;   // ditolak server (misalnya kunci salah), jangan diulang
        vTaskDelay(5000 / portTICK_PERIOD_MS);
      }
    } else if (WiFi.status() == WL_CONNECTED) {
      int code = 0;
      String body = String("kunci=") + urlEncode(SERVER_KEY) + "&rssi=" + String(WiFi.RSSI());
      postForm("/api/ping", body, code);
    }
  }
}

void sendLog(const char* uid, const char* name, const char* status) {
  if (!logQueue) return;
  LogItem item;
  strlcpy(item.uid, uid, sizeof(item.uid));
  strlcpy(item.name, name, sizeof(item.name));
  strlcpy(item.status, status, sizeof(item.status));
  item.tapMs = millis();
  xQueueSend(logQueue, &item, 0);
}

// ===================== KONEKSI WIFI (tidak memblokir) =====================
unsigned long lastWifiTry = 0;

void maintainConnection() {
  unsigned long now = millis();

  if (WiFi.status() != WL_CONNECTED && now - lastWifiTry >= WIFI_RETRY_MS) {
    lastWifiTry = now;
    Serial.println("WiFi putus, mencoba lagi...");
    WiFi.disconnect();
    WiFi.begin(ssid, pass);
  }

  char c;
  if (WiFi.status() != WL_CONNECTED) {
    c = 'x';
  } else if (everServerOk && (now - lastServerOk) < SERVER_FRESH_MS) {
    c = '*';
  } else {
    c = '~';
  }
  if (c != statusChar) {
    statusChar = c;
    drawStatus();
  }
}

// ===================== AKSI =====================
void setState(State s) {
  state = s;
  stateStart = millis();
}

void accessGranted(const char* name) {
  lcdLine(0, "AKSES DITERIMA");
  lcdLine(1, name);
  beep(1500, 200);
  gate.write(SERVO_OPEN);
  setState(GATE_OPEN);
}

void accessDenied() {
  lcdLine(0, "AKSES DITOLAK!");
  lcdLine(1, "KARTU ASING");
  beep(500, 1000);
  setState(DENIED);
}

String readUID() {
  String uid = "";
  for (byte i = 0; i < rfid.uid.size; i++) {
    if (i > 0) uid += ' ';
    if (rfid.uid.uidByte[i] < 0x10) uid += '0';
    uid += String(rfid.uid.uidByte[i], HEX);
  }
  uid.toUpperCase();
  return uid;
}

void handleCard() {
  String uid = readUID();
  Serial.println("UID: " + uid);

  for (int i = 0; i < CARD_COUNT; i++) {
    if (uid == masterCards[i]) {
      accessGranted(memberNames[i]);
      sendLog(uid.c_str(), memberNames[i], "DITERIMA");
      return;
    }
  }
  accessDenied();
  sendLog(uid.c_str(), "Kartu asing", "DITOLAK");
}

// ===================== PEMULIHAN RFID =====================
unsigned long lastRfidRefresh = 0;

void checkRfid() {
  if (millis() - lastRfidRefresh < RFID_REFRESH_MS) return;
  lastRfidRefresh = millis();

  byte v = rfid.PCD_ReadRegister(MFRC522::VersionReg);
  if (v == 0x00 || v == 0xFF) {
    Serial.println("RFID tidak merespons, reset ulang...");
  }
  rfid.PCD_Init();
  rfid.PCD_AntennaOn();
}

// ===================== SETUP =====================
void setup() {
  Serial.begin(115200);
  delay(1000);
  Serial.println("PARKIR CANGGIH (DASHBOARD LOKAL) MULAI");

  SPI.begin(18, 19, 23, 5);
  rfid.PCD_Init();
  delay(100);
  rfid.PCD_DumpVersionToSerial();

  pinMode(PIN_BUZZER, OUTPUT);
#if ESP_ARDUINO_VERSION_MAJOR < 3
  ledcSetup(4, 2000, 8);
  ledcAttachPin(PIN_BUZZER, 4);
#endif

  gate.setPeriodHertz(50);
  gate.attach(PIN_SERVO, 500, 2400);
  gate.write(SERVO_CLOSED);

  lcd.init();
  lcd.backlight();
  showStandby();   // langsung siaga, tidak menunggu WiFi

  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(ssid, pass);
  lastWifiTry = millis();

  logQueue = xQueueCreate(30, sizeof(LogItem));
  xTaskCreate(netTask, "netTask", 8192, NULL, 1, NULL);
}

// ===================== LOOP =====================
void loop() {
  maintainConnection();
  updateBuzzer();

  unsigned long now = millis();

  switch (state) {
    case STANDBY:
      checkRfid();
      if (rfid.PICC_IsNewCardPresent() && rfid.PICC_ReadCardSerial()) {
        handleCard();
        rfid.PICC_HaltA();
        rfid.PCD_StopCrypto1();
      }
      break;

    case GATE_OPEN:
      if (now - stateStart >= OPEN_DURATION_MS) {
        gate.write(SERVO_CLOSED);
        showStandby();
        setState(STANDBY);
      }
      break;

    case DENIED:
      if (now - stateStart >= DENIED_DURATION_MS) {
        showStandby();
        setState(STANDBY);
      }
      break;
  }
}
