#ifndef NETWORK_MANAGER_H
#define NETWORK_MANAGER_H

#include "structs.h"
#include <WiFi.h>
#include <WebServer.h>
#include <FirebaseESP8266.h>
#include <ArduinoOTA.h>
#include <WiFiUdp.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <ArduinoJson.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "secrets.h"

class NetBoxManager {
private:
  struct WebLogEntry {
    uint32_t ts;
    char tag[16];
    char ip[16];
    char msg[96];
  };

  static constexpr size_t kMaxLocalLogs = 128;

  FirebaseData firebaseData;
  FirebaseConfig config;
  FirebaseAuth auth;
  WiFiUDP udp;
  WebServer localLogServer{ 80 };
  SemaphoreHandle_t firebaseMutex = nullptr;
  SemaphoreHandle_t logMutex = nullptr;

  WebLogEntry logRing[kMaxLocalLogs];
  size_t logHead = 0;
  size_t logCount = 0;
  bool localLogServerStarted = false;

  unsigned long lastWeatherCheck = 0;
  const unsigned long weatherInterval = 300000;  // 5 minutes (milliseconds)

  // Separated ports for different purposes
  const int OUTGOING_PORT = 4210;  // Sending port for Master
  const int INCOMING_PORT = 4211;  // Listening port for Master

  bool lockFirebase(TickType_t timeoutTicks = pdMS_TO_TICKS(4000)) {
    if (firebaseMutex == nullptr) return true;
    return xSemaphoreTake(firebaseMutex, timeoutTicks) == pdTRUE;
  }

  void unlockFirebase() {
    if (firebaseMutex != nullptr) {
      xSemaphoreGive(firebaseMutex);
    }
  }

  bool isTargetLocalRequest() {
    const IPAddress targetIp(192, 168, 50, 4);
    if (WiFi.status() != WL_CONNECTED) return false;
    if (WiFi.localIP() != targetIp) return false;

    String host = localLogServer.hostHeader();
    host.trim();
    return (host == "192.168.50.4" || host.startsWith("192.168.50.4:"));
  }

  void appendJsonEscaped(String &dst, const char *src) {
    for (const char *p = src; p && *p; ++p) {
      if (*p == '"') dst += "\\\"";
      else if (*p == '\\') dst += "\\\\";
      else if (*p == '\n') dst += "\\n";
      else if (*p == '\r') dst += "\\r";
      else dst += *p;
    }
  }

  void handleRootLogPage() {
    if (!isTargetLocalRequest()) {
      localLogServer.send(403, "text/plain", "Forbidden: local log IP mismatch");
      return;
    }

    String remoteIp = localLogServer.client().remoteIP().toString();
    appendLocalLog("HTTP", "GET /", remoteIp.c_str());

    static const char kLogPageHtml[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html lang="en">
<head>
  <meta charset="utf-8">
  <meta name="viewport" content="width=device-width, initial-scale=1">
  <title>NetTime Local Logs (192.168.50.4)</title>
  <style>
    body { font-family: monospace; background: #0f1115; color: #e6edf3; margin: 16px; }
    .bar { display: flex; gap: 10px; align-items: center; margin-bottom: 12px; }
    button { background: #1f2630; color: #e6edf3; border: 1px solid #3a4656; padding: 6px 12px; cursor: pointer; }
    table { width: 100%; border-collapse: collapse; font-size: 13px; }
    th, td { border: 1px solid #2b3340; padding: 6px 8px; text-align: left; }
    th { background: #181d24; position: sticky; top: 0; }
  </style>
</head>
<body>
  <div class="bar">
    <strong>NetTime-Env-Server Logs</strong>
    <span>192.168.50.4</span>
    <button onclick="fetchLogs()">Refresh</button>
    <label><input type="checkbox" id="auto" checked> Auto (3s)</label>
  </div>
  <table>
    <thead>
      <tr><th>Uptime (s)</th><th>Tag</th><th>Source</th><th>Message</th></tr>
    </thead>
    <tbody id="rows"></tbody>
  </table>
  <script>
    async function fetchLogs() {
      const res = await fetch('/api/logs', { cache: 'no-store' });
      if (!res.ok) return;
      const entries = await res.json();
      const tbody = document.getElementById('rows');
      tbody.innerHTML = entries.map(e =>
        `<tr><td>${e.ts}</td><td>${e.tag}</td><td>${e.ip}</td><td>${e.msg}</td></tr>`
      ).join('');
    }
    fetchLogs();
    setInterval(() => {
      if (document.getElementById('auto').checked) fetchLogs();
    }, 3000);
  </script>
</body>
</html>
)rawliteral";

    localLogServer.send_P(200, "text/html; charset=utf-8", kLogPageHtml);
  }

  void handleApiLogsJson() {
    if (!isTargetLocalRequest()) {
      localLogServer.send(403, "application/json", "{\"error\":\"forbidden\"}");
      return;
    }

    if (logMutex == nullptr || xSemaphoreTake(logMutex, pdMS_TO_TICKS(100)) != pdTRUE) {
      localLogServer.send(503, "application/json", "[]");
      return;
    }

    String json;
    json.reserve(logCount * 96 + 16);
    json += "[";

    for (size_t i = 0; i < logCount; ++i) {
      size_t idx = (logHead + kMaxLocalLogs - 1 - i) % kMaxLocalLogs;
      const WebLogEntry &e = logRing[idx];

      if (i > 0) json += ",";
      json += "{\"ts\":";
      json += String(e.ts);
      json += ",\"tag\":\"";
      appendJsonEscaped(json, e.tag);
      json += "\",\"ip\":\"";
      appendJsonEscaped(json, e.ip);
      json += "\",\"msg\":\"";
      appendJsonEscaped(json, e.msg);
      json += "\"}";
    }

    json += "]";
    xSemaphoreGive(logMutex);

    localLogServer.send(200, "application/json; charset=utf-8", json);
  }

  /**
   * @brief Fetches weather data from OpenWeather API using stream parsing to save RAM
   */
  void getWeatherData() {
    if (WiFi.status() != WL_CONNECTED) return;

    WiFiClient client;
    HTTPClient http;

    String url = "http://api.openweathermap.org/data/3.0/onecall?lat=" + String(YOUR_LATITUDE) + "&lon=" + String(YOUR_LONGITUDE) + "&exclude=minutely,hourly,daily,alerts&units=metric&appid=" + String(YOUR_OPENWEATHER_API_KEY);

    http.setTimeout(5000);
    if (http.begin(client, url)) {
      int httpCode = http.GET();

      if (httpCode == HTTP_CODE_OK) {
        JsonDocument filter;
        filter["current"]["temp"] = true;
        filter["current"]["humidity"] = true;
        filter["current"]["weather"][0]["icon"] = true;
        filter["current"]["weather"][0]["description"] = true;
        filter["current"]["sunrise"] = true;
        filter["current"]["sunset"] = true;

        JsonDocument doc;
        DeserializationError error = deserializeJson(doc, http.getStream(), DeserializationOption::Filter(filter));

        if (!error) {
          if (lockFirebase(pdMS_TO_TICKS(500))) {
            currentWeather.temp = doc["current"]["temp"];
            currentWeather.humidity = doc["current"]["humidity"];
            currentWeather.icon = doc["current"]["weather"][0]["icon"].as<String>();
            currentWeather.description = doc["current"]["weather"][0]["description"].as<String>();
            currentWeather.sunrise = doc["current"]["sunrise"];
            currentWeather.sunset = doc["current"]["sunset"];
            currentWeather.updated = true;
            unlockFirebase();
          }
          appendLocalLog("WEATHER", "OpenWeather updated");
        } else {
          appendLocalLog("WEATHER", "JSON parse error");
        }
      } else {
        Serial.printf("[Weather] HTTP Error: %s\n", http.errorToString(httpCode).c_str());
        appendLocalLog("WEATHER", http.errorToString(httpCode).c_str());
      }
      http.end();
    }
  }

public:
  WeatherData currentWeather;

  void appendLocalLog(const char *tag, const char *msg, const char *source = "local") {
    if (logMutex == nullptr) return;
    if (xSemaphoreTake(logMutex, pdMS_TO_TICKS(50)) != pdTRUE) return;

    WebLogEntry &entry = logRing[logHead];
    entry.ts = static_cast<uint32_t>(millis() / 1000UL);
    snprintf(entry.tag, sizeof(entry.tag), "%s", tag ? tag : "SYS");
    snprintf(entry.ip, sizeof(entry.ip), "%s", source ? source : "local");
    snprintf(entry.msg, sizeof(entry.msg), "%s", msg ? msg : "");

    logHead = (logHead + 1) % kMaxLocalLogs;
    if (logCount < kMaxLocalLogs) {
      logCount++;
    }

    xSemaphoreGive(logMutex);
  }

  void beginLocalLogServer(uint16_t port = 80) {
    (void)port;
    if (localLogServerStarted) return;

    localLogServer.on("/", HTTP_GET, [this]() {
      handleRootLogPage();
    });
    localLogServer.on("/api/logs", HTTP_GET, [this]() {
      handleApiLogsJson();
    });
    localLogServer.onNotFound([this]() {
      if (!isTargetLocalRequest()) {
        localLogServer.send(403, "text/plain", "Forbidden");
        return;
      }
      localLogServer.send(404, "text/plain", "Not Found");
    });

    localLogServer.begin();
    localLogServerStarted = true;
    appendLocalLog("WEB", "Local log server started on :80");
  }

  void handleLocalLogServer() {
    if (!localLogServerStarted) return;
    localLogServer.handleClient();
  }

  void begin() {
    if (firebaseMutex == nullptr) {
      firebaseMutex = xSemaphoreCreateMutex();
    }
    if (logMutex == nullptr) {
      logMutex = xSemaphoreCreateMutex();
    }

    WiFi.mode(WIFI_STA);
    WiFi.begin(YOUR_SSID, YOUR_PASS);

    Serial.print("Connecting to WiFi");
    while (WiFi.status() != WL_CONNECTED) {
      Serial.print(".");
      delay(500);
    }
    Serial.println("\nWiFi Connected");
    Serial.print("IP: ");
    Serial.println(WiFi.localIP());

    char ipBuf[32];
    snprintf(ipBuf, sizeof(ipBuf), "WiFi IP %s", WiFi.localIP().toString().c_str());
    appendLocalLog("WIFI", ipBuf);

    config.host = YOUR_URL;
    config.signer.tokens.legacy_token = YOUR_DATABASE_SECRET_KEY;
    Firebase.begin(&config, &auth);
    Firebase.reconnectWiFi(true);

    // OTA Callbacks
    ArduinoOTA.setHostname("NetTime-Env-Server");
    ArduinoOTA.setPassword(YOUR_OTA_PASS);

    static int lastPercentage = -1;

    ArduinoOTA.onStart([this]() {
      lastPercentage = -1;
      Serial.println("[OTA] Update started...");
      appendLocalLog("OTA", "Update started");
    });

    ArduinoOTA.onProgress([](unsigned int progress, unsigned int total) {
      int percentage = (total > 0) ? (int)((progress * 100ULL) / total) : 0;
      if (percentage != lastPercentage) {
        lastPercentage = percentage;
        Serial.printf("[OTA] Progress: %d%%\r\n", percentage);
      }
    });

    ArduinoOTA.onEnd([this]() {
      Serial.println("\n[OTA] Update completed!");
      appendLocalLog("OTA", "Update completed");
    });

    ArduinoOTA.onError([this](ota_error_t error) {
      Serial.printf("[OTA] Error [%u]: ", error);
      if (error == OTA_AUTH_ERROR) Serial.println("Auth Failed");
      else if (error == OTA_BEGIN_ERROR) Serial.println("Begin Failed");
      else if (error == OTA_CONNECT_ERROR) Serial.println("Connect Failed");
      else if (error == OTA_RECEIVE_ERROR) Serial.println("Receive Failed");
      else if (error == OTA_END_ERROR) Serial.println("End Failed");
      appendLocalLog("OTA", "Update error");
    });

    ArduinoOTA.begin();
    udp.begin(INCOMING_PORT);
    beginLocalLogServer(80);
  }

  void updateFirebase(float temp, float hum, String time, String date, long ts, bool isFed, long lastFedTime) {
    if (WiFi.status() != WL_CONNECTED) return;
    if (!lockFirebase()) {
      Serial.println("[Firebase] Mutex timeout in updateFirebase");
      appendLocalLog("FB", "Mutex timeout in updateFirebase");
      return;
    }

    Firebase.setFloat(firebaseData, "/NetTime/sicaklik", temp);
    Firebase.setFloat(firebaseData, "/NetTime/nem", hum);
    Firebase.setString(firebaseData, "/NetTime/son_guncelleme", time);
    Firebase.setString(firebaseData, "/NetTime/tarih", date);
    Firebase.setInt(firebaseData, "/NetTime/timestamp", ts);
    Firebase.setBool(firebaseData, "/NetTime/isFed", isFed);
    Firebase.setInt(firebaseData, "/NetTime/lastFedTime", lastFedTime);

    unlockFirebase();
  }

  bool readFeederStatus(int &outCount, int &outLimit, String &outStatus) {
    if (WiFi.status() != WL_CONNECTED) return false;
    if (!lockFirebase()) {
      Serial.println("[Firebase] Mutex timeout in readFeederStatus");
      appendLocalLog("FB", "Mutex timeout in readFeederStatus");
      return false;
    }

    int countVal = outCount;
    int limitVal = outLimit;
    String statusVal = outStatus;

    bool okCount = Firebase.getInt(firebaseData, "/FeederStatus/FeedCount");
    if (okCount && firebaseData.dataType() == "int") {
      countVal = firebaseData.intData();
    }

    bool okLimit = Firebase.getInt(firebaseData, "/FeederStatus/FeedLimit");
    if (okLimit && firebaseData.dataType() == "int") {
      limitVal = firebaseData.intData();
    }

    if (Firebase.getString(firebaseData, "/FeederStatus/Status")) {
      if (firebaseData.dataType() == "string") {
        statusVal = firebaseData.stringData();
      }
    }

    unlockFirebase();

    outCount = countVal;
    outLimit = (limitVal > 0) ? limitVal : 1;
    outStatus = statusVal;
    return (okCount && okLimit);
  }

  bool readFeeder() {
    int countVal = 0;
    int limitVal = 1;
    String statusVal = "IDLE";
    if (!readFeederStatus(countVal, limitVal, statusVal)) {
      return false;
    }
    return (countVal >= limitVal);
  }

  void readSettings(SettingsData &settings) {
    if (WiFi.status() != WL_CONNECTED) return;
    if (!lockFirebase()) {
      Serial.println("[Firebase] Mutex timeout in readSettings");
      appendLocalLog("FB", "Mutex timeout in readSettings");
      return;
    }

    if (Firebase.getJSON(firebaseData, "/Settings")) {
      FirebaseJson settingsJson = firebaseData.jsonObject();
      FirebaseJsonData data;

      if (settingsJson.get(data, "feederStart")) settings.feederStart = data.intValue;
      if (settingsJson.get(data, "feederEnd")) settings.feederEnd = data.intValue;
      if (settingsJson.get(data, "dayBright")) settings.dayBright = data.intValue;
      if (settingsJson.get(data, "manBright")) settings.manBright = data.intValue;
      if (settingsJson.get(data, "nightBright")) settings.nightBright = data.intValue;
      if (settingsJson.get(data, "isAdaptive")) settings.isAdaptive = data.boolValue;
      if (settingsJson.get(data, "language")) settings.language = data.intValue;
    }

    unlockFirebase();
  }

  void updateSetting(String key, int value) {
    if (!lockFirebase()) return;
    Firebase.setInt(firebaseData, "/Settings/" + key, value);
    unlockFirebase();
  }

  void updateSetting(String key, bool value) {
    if (!lockFirebase()) return;
    Firebase.setBool(firebaseData, "/Settings/" + key, value);
    unlockFirebase();
  }

  void readFirebase(bool &isFed, long &lastFedTime) {
    if (WiFi.status() != WL_CONNECTED) return;
    if (!lockFirebase()) return;

    if (Firebase.getBool(firebaseData, "/NetTime/isFed")) {
      isFed = firebaseData.boolData();
    }
    if (Firebase.getInt(firebaseData, "/NetTime/lastFedTime")) {
      lastFedTime = firebaseData.intData();
    }

    unlockFirebase();
  }

  void broadcastUDP(String message) {
    if (WiFi.status() != WL_CONNECTED) return;
    IPAddress broadcastIP = WiFi.localIP();
    broadcastIP[3] = 255;
    udp.beginPacket(broadcastIP, OUTGOING_PORT);
    udp.write((const uint8_t *)message.c_str(), message.length());
    udp.endPacket();
    appendLocalLog("UDP", message.c_str(), "broadcast");
  }

  void handleOTA() {
    ArduinoOTA.handle();
  }

  int getSignalLevel() {
    long rssi = WiFi.RSSI();
    if (rssi > -55) return 4;
    else if (rssi > -70) return 3;
    else if (rssi > -85) return 2;
    else if (rssi > -100) return 1;
    return 0;
  }

  void checkRemoteFeedTrigger() {
    if (WiFi.status() != WL_CONNECTED) return;
    if (!lockFirebase()) {
      Serial.println("[Firebase] Mutex timeout in checkRemoteFeedTrigger");
      appendLocalLog("FB", "Mutex timeout in checkRemoteFeedTrigger");
      return;
    }

    bool shouldFeed = false;
    bool shouldRestart = false;

    if (Firebase.getBool(firebaseData, "/NetTime/triggerFeed")) {
      if (firebaseData.dataType() == "boolean" && firebaseData.boolData() == true) {
        shouldFeed = true;
        Firebase.setBool(firebaseData, "/NetTime/triggerFeed", false);
      }
    }

    if (Firebase.getBool(firebaseData, "/NetTime/triggerReset")) {
      if (firebaseData.dataType() == "boolean" && firebaseData.boolData() == true) {
        shouldRestart = true;
        Firebase.setBool(firebaseData, "/NetTime/triggerReset", false);
      }
    }

    unlockFirebase();

    if (shouldFeed) {
      Serial.println("[REMOTE FEED] Feed command received from web UI; broadcasting UDP...");
      appendLocalLog("REMOTE", "Feed command -> UDP FEED_NOW");
      broadcastUDP("FEED_NOW");
    }

    if (shouldRestart) {
      Serial.println("[REMOTE RESTART] Restart command received from web UI; broadcasting UDP...");
      appendLocalLog("REMOTE", "Restart command -> UDP RESTART");
      broadcastUDP("RESTART");
      vTaskDelay(pdMS_TO_TICKS(200));
      ESP.restart();
    }
  }

  void handleFeederNetwork(String &currentFedState, bool &isFed, long &lastFedTime, long currentTimestamp, bool &ackReceived) {
    int packetSize = udp.parsePacket();

    if (packetSize) {
      char buf[32];
      int len = udp.read(buf, 31);
      buf[len] = 0;
      String resp = String(buf);
      resp.trim();

      currentFedState = resp;
      appendLocalLog("UDP", resp.c_str(), "feeder");

      if (resp == "SUCCESS" || resp == "DONE" || resp == "ACK") {
        isFed = true;
        ackReceived = true;
        lastFedTime = currentTimestamp;
      } else if (resp == "IDLE") {
        currentFedState = "IDLE";
      }
    }
  }

  void handleOpenWeather() {
    if (millis() - lastWeatherCheck >= weatherInterval || lastWeatherCheck == 0) {
      lastWeatherCheck = millis();
      getWeatherData();
    }
  }
};
#endif