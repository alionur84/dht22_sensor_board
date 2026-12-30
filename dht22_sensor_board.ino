// esp01_dht.ino — ESP-01 + DHT22 kartı: 12 dk'da bir toglu.home'a gönderir, web sayfası sunar
#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <ESP8266HTTPClient.h>
#include <ESP8266mDNS.h>
#include <ArduinoOTA.h>
#include <DHT.h>
#include <time.h>
#include "secrets.h"

// ---- Ayarlar ----
const char* HOSTNAME    = "esp-salon";                    // http://esp-salon.local
const char* LOCATION    = "salon";                        // ev uygulamasına giden location alanı
const char* SERVER_URL  = "http://toglu.home/add_data";   // boş bırakılırsa ("") gönderim yapmaz

const float TEMP_OFFSET = -1.6;  // kartın kendi ısınması (30 Aralık 2026, aralıklı Wi-Fi ile HTU21D karşılaştırması)
const float HUM_OFFSET  = -1.8;  // nem düzeltilmiş sıcaklığa çevrildikten sonra kalan fark

const unsigned long READ_MS      = 30UL * 1000;        // okuma aralığı
const unsigned long POST_MS      = 12UL * 60 * 1000;   // gönderim aralığı
const unsigned long RETRY_MS     = 60UL * 1000;        // başarısız gönderimde tekrar
const unsigned long FIRST_POST_MS = 60UL * 1000;       // açılıştan sonra ilk gönderim
const unsigned long WINDOW_MS    = 10UL * 60 * 1000;   // açılıştan sonra web sayfası ve OTA için Wi-Fi açık kalır
const unsigned long CONNECT_MS   = 20UL * 1000;        // her gönderimde Wi-Fi bağlantısı için en uzun bekleme
const int           MAX_WIFI_FAIL = 5;                 // üst üste bu kadar bağlanamazsa kart yeniden başlar

#define DHT_PIN  2
#define DHT_TYPE DHT22

// ---- Durum ----
DHT dht(DHT_PIN, DHT_TYPE);
ESP8266WebServer server(80);

float lastT = NAN, lastH = NAN;
unsigned long lastReadAt = 0;
float sumT = 0, sumH = 0;
int nSum = 0;
int readErrors = 0;

unsigned long lastReadMs = 0;
unsigned long lastPostTryMs = 0;
unsigned long postInterval = FIRST_POST_MS;
int lastPostCode = 0;
String lastPostTime = "-";
float lastPostT = NAN, lastPostH = NAN;

bool otaStarted = false;
bool windowOpen = true;      // açılış penceresi
bool otaBusy = false;
int wifiFails = 0;

// ---- Yardımcılar ----
bool timeValid() { return time(nullptr) > 1700000000; }

String nowStr(const char* fmt) {
  if (!timeValid()) return "saat yok";
  time_t now = time(nullptr);
  struct tm t;
  localtime_r(&now, &t);
  char buf[24];
  strftime(buf, sizeof(buf), fmt, &t);
  return String(buf);
}

String uptimeStr() {
  unsigned long s = millis() / 1000;
  char buf[32];
  snprintf(buf, sizeof(buf), "%lug %02lu:%02lu:%02lu",
           s / 86400, (s / 3600) % 24, (s / 60) % 60, s % 60);
  return String(buf);
}

String fmt1(float v) { return isnan(v) ? String("--") : String(v, 1); }

// ---- Sensör ----
// Doymuş su buharı basıncı (hPa, Magnus)
float satVp(float t) { return 6.112f * exp(17.62f * t / (243.12f + t)); }

void readSensor() {
  float t = dht.readTemperature();
  float h = dht.readHumidity();
  if (isnan(t) || isnan(h) || t < -40 || t > 80 || h < 0 || h > 100) {
    readErrors++;
    Serial.println("DHT okuma hatasi");
    return;
  }
  float tRaw = t;
  t += TEMP_OFFSET;
  h = h * satVp(tRaw) / satVp(t);           // ısınmış sensörün nemini gerçek sıcaklığa çevir
  h = constrain(h + HUM_OFFSET, 0.0f, 100.0f);
  lastT = t;
  lastH = h;
  lastReadAt = millis();
  sumT += t;
  sumH += h;
  nSum++;
  Serial.printf("Okuma: %.1f C  %.1f %%\n", t, h);
}

// ---- Gönderim (esp-saat ile aynı JSON) ----
bool postReading() {
  if (SERVER_URL[0] == '\0' || WiFi.status() != WL_CONNECTED) return false;

  float t, h;
  if (nSum > 0)            { t = sumT / nSum; h = sumH / nSum; }
  else if (!isnan(lastT))  { t = lastT; h = lastH; }
  else return false;

  String body = "{";
  if (timeValid()) {
    body += "\"date\":\"" + nowStr("%Y-%m-%d") + "\",";
    body += "\"time\":\"" + nowStr("%H:%M") + "\",";
  }
  body += "\"sensor_temp\":" + String(t, 1) + ",";
  body += "\"sensor_hum\":" + String(h, 1) + ",";
  body += "\"openweather_temp\":null,\"openweather_hum\":null,";
  body += "\"location\":\"" + String(LOCATION) + "\"}";

  WiFiClient client;
  HTTPClient http;
  http.setTimeout(5000);
  if (!http.begin(client, SERVER_URL)) { lastPostCode = -1; return false; }
  http.addHeader("Content-Type", "application/json");
  int code = http.POST(body);
  http.end();
  lastPostCode = code;
  Serial.printf("POST %s -> %d\n", body.c_str(), code);

  bool ok = code >= 200 && code < 300;
  if (ok) {
    lastPostTime = nowStr("%d.%m %H:%M");
    lastPostT = t;
    lastPostH = h;
    sumT = sumH = 0;
    nSum = 0;
  }
  return ok;
}

// ---- Wi-Fi: açılış penceresinden sonra yalnızca gönderim sırasında açılır ----
bool wifiOn() {
  WiFi.forceSleepWake();
  delay(1);
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  unsigned long t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < CONNECT_MS) delay(100);
  return WiFi.status() == WL_CONNECTED;
}

void wifiOff() {
  WiFi.disconnect();
  delay(10);
  WiFi.forceSleepBegin();
  delay(1);
}

bool sendWithWifi() {
  bool ok = false;
  if (wifiOn()) {
    wifiFails = 0;
    ok = postReading();
  } else {
    wifiFails++;
    Serial.printf("Wi-Fi yok (%d)\n", wifiFails);
  }
  wifiOff();
  if (wifiFails >= MAX_WIFI_FAIL) ESP.restart();
  return ok;
}

// ---- Web ----
void handleRoot() {
  String ageStr = lastReadAt ? String((millis() - lastReadAt) / 1000) + " sn önce" : "henüz yok";
  String h;
  h.reserve(2200);
  h += F("<!DOCTYPE html><html><head><meta charset='utf-8'>"
         "<meta name='viewport' content='width=device-width,initial-scale=1'>"
         "<meta http-equiv='refresh' content='30'><title>");
  h += HOSTNAME;
  h += F("</title><style>"
         "body{font-family:system-ui,sans-serif;max-width:440px;margin:24px auto;padding:0 12px;background:#111;color:#eee}"
         ".big{display:flex;gap:16px;margin:16px 0}"
         ".card{flex:1;background:#1c1c1c;border-radius:12px;padding:16px;text-align:center}"
         ".v{font-size:44px;font-weight:600}.u{color:#999;font-size:14px}"
         "table{width:100%;border-collapse:collapse;font-size:14px}"
         "td{padding:6px 4px;border-bottom:1px solid #333}td:first-child{color:#999}"
         "</style></head><body><h2 style='margin:0'>");
  h += LOCATION;
  h += F("</h2><div class='big'><div class='card'><div class='v'>");
  h += fmt1(lastT);
  h += F("°</div><div class='u'>sıcaklık (°C)</div></div><div class='card'><div class='v'>");
  h += fmt1(lastH);
  h += F("%</div><div class='u'>nem</div></div></div><table>");
  h += "<tr><td>Son okuma</td><td>" + ageStr + "</td></tr>";
  h += "<tr><td>Saat</td><td>" + nowStr("%d.%m.%Y %H:%M") + "</td></tr>";
  h += "<tr><td>Son gönderim</td><td>" + lastPostTime + " (" + fmt1(lastPostT) + "° / " + fmt1(lastPostH) + "%)</td></tr>";
  h += "<tr><td>Son HTTP kodu</td><td>" + String(lastPostCode) + "</td></tr>";
  h += "<tr><td>Sunucu</td><td>" + String(SERVER_URL[0] ? SERVER_URL : "kapalı") + "</td></tr>";
  h += "<tr><td>Okuma hatası</td><td>" + String(readErrors) + "</td></tr>";
  h += "<tr><td>IP / sinyal</td><td>" + WiFi.localIP().toString() + " / " + String(WiFi.RSSI()) + " dBm</td></tr>";
  h += "<tr><td>Çalışma süresi</td><td>" + uptimeStr() + "</td></tr>";
  h += F("</table></body></html>");
  server.send(200, "text/html; charset=utf-8", h);
}

void handleJson() {
  String j = "{";
  j += "\"location\":\"" + String(LOCATION) + "\",";
  j += "\"temp\":" + (isnan(lastT) ? String("null") : String(lastT, 1)) + ",";
  j += "\"hum\":" + (isnan(lastH) ? String("null") : String(lastH, 1)) + ",";
  j += "\"read_age_s\":" + String(lastReadAt ? (long)((millis() - lastReadAt) / 1000) : -1) + ",";
  j += "\"last_post\":\"" + lastPostTime + "\",";
  j += "\"last_post_code\":" + String(lastPostCode) + ",";
  j += "\"read_errors\":" + String(readErrors) + ",";
  j += "\"rssi\":" + String(WiFi.RSSI()) + ",";
  j += "\"uptime_s\":" + String(millis() / 1000);
  j += "}";
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.send(200, "application/json", j);
}

// ---- OTA ----
void startOta() {
  ArduinoOTA.setHostname(HOSTNAME);
  ArduinoOTA.setPassword(OTA_PASSWORD);
  ArduinoOTA.onStart([]() { otaBusy = true; Serial.println("OTA basladi"); });
  ArduinoOTA.onEnd([]() { Serial.println("OTA bitti"); });
  ArduinoOTA.onError([](ota_error_t e) { otaBusy = false; Serial.printf("OTA hata %u\n", e); });
  ArduinoOTA.begin();                       // mDNS'i de başlatır
  MDNS.addService("http", "tcp", 80);
  otaStarted = true;
  Serial.printf("OTA ve mDNS hazir: http://%s.local\n", HOSTNAME);
}

// ---- Kurulum ----
void setup() {
  Serial.begin(115200);
  delay(100);
  Serial.println("\n=== ESP-01 DHT22 ===");

  dht.begin();

  WiFi.mode(WIFI_STA);
  WiFi.hostname(HOSTNAME);
  WiFi.setSleepMode(WIFI_LIGHT_SLEEP);      // ısınmayı azaltır; uyku kapalıyken fark ~6 °C'ye çıkıyordu
  WiFi.setAutoReconnect(true);
  WiFi.persistent(false);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  configTime("<+03>-3", "pool.ntp.org", "time.google.com");

  Serial.print("Wi-Fi'ye baglaniyor");
  unsigned long t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 20000) {
    delay(250);
    Serial.print(".");
  }
  Serial.println();
  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("Baglandi. IP: %s\n", WiFi.localIP().toString().c_str());
    startOta();
  } else {
    Serial.println("Baglanamadi, arka planda denemeye devam edecek.");
  }

  server.on("/", handleRoot);
  server.on("/json", handleJson);
  server.onNotFound([]() { server.send(404, "text/plain", "Bulunamadi"); });
  server.begin();

  delay(2000);                              // DHT22 açılış süresi
  readSensor();
  lastReadMs = millis();
  lastPostTryMs = millis();
}

// ---- Döngü ----
void loop() {
  if (windowOpen) {
    if (WiFi.status() == WL_CONNECTED && !otaStarted) startOta();
    if (otaStarted) ArduinoOTA.handle();
    server.handleClient();
    if (millis() >= WINDOW_MS && !otaBusy) {
      windowOpen = false;
      Serial.println("Pencere kapandi, Wi-Fi yalnizca gonderimde acilacak");
      wifiOff();
    }
  }

  if (millis() - lastReadMs >= READ_MS) {
    lastReadMs = millis();
    readSensor();
  }

  if (millis() - lastPostTryMs >= postInterval) {
    lastPostTryMs = millis();
    bool ok = windowOpen ? postReading() : sendWithWifi();
    postInterval = ok ? POST_MS : RETRY_MS;
  }

  delay(windowOpen ? 20 : 200);
}
