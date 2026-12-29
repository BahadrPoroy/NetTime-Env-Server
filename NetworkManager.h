#ifndef NETWORK_MANAGER_H
#define NETWORK_MANAGER_H

#include "structs.h"
#include <WiFi.h>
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
  FirebaseData firebaseData;
  FirebaseConfig config;
  FirebaseAuth auth;
  WiFiUDP udp;
  SemaphoreHandle_t firebaseMutex = nullptr;

  unsigned long lastWeatherCheck = 0;
  const unsigned long weatherInterval = 300000;  // 5 minutes (milliseconds)

  // Separated ports for different purposes
  const int OUTGOING_PORT = 4210;  // Sending port for Master
  const int INCOMING_PORT = 4211;  // Listening port for Master

  bool lockFirebase(TickType_t timeoutTicks = pdMS_TO_TICKS(3000)) {
    if (firebaseMutex == nullptr) return true;
    return xSemaphoreTake(firebaseMutex, timeoutTicks) == pdTRUE;
  }

  void unlockFirebase() {
    if (firebaseMutex != nullptr) {
      xSemaphoreGive(firebaseMutex);
    }
  }

  /**
   * @brief Fetches weather data from OpenWeather API using stream parsing to save RAM
   */
  void getWeatherData() {
    if (WiFi.status() != WL_CONNECTED) return;

    WiFiClient client;
    HTTPClient http;

    String url = "http://api.openweathermap.org/data/3.0/onecall?lat=" + String(YOUR_LATITUDE) +
                 "&lon=" + String(YOUR_LONGITUDE) +
                 "&exclude=minutely,hourly,daily,alerts&units=metric&appid=" + String(YOUR_OPENWEATHER_API_KEY);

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
        }
      } else {
        Serial.printf("[Weather] HTTP Error: %s\n", http.errorToString(httpCode).c_str());
      }
      http.end();
    }
  }

public:
  WeatherData currentWeather;

  void begin() {
    if (firebaseMutex == nullptr) {
      firebaseMutex = xSemaphoreCreateMutex();
    }

    WiFi.mode(WIFI_STA);
    WiFi.begin(YOUR_SSID, YOUR_PASS);

    Serial.print("Connecting to WiFi");
    while (WiFi.status() != WL_CONNECTED) {
      Serial.print(".");
      delay(500);
    }
    Serial.println("\nWiFi Connected");

    config.host = YOUR_URL;
    config.signer.tokens.legacy_token = YOUR_DATABASE_SECRET_KEY;
    Firebase.begin(&config, &auth);
    Firebase.reconnectWiFi(true);

    // OTA Callbacks
    ArduinoOTA.setHostname("NetTime-Env-Server");
    ArduinoOTA.setPassword(YOUR_OTA_PASS);

    static int lastPercentage = -1;

    ArduinoOTA.onStart([]() {
      lastPercentage = -1;
      Serial.println("[OTA] Update started...");
    });

    ArduinoOTA.onProgress([](unsigned int progress, unsigned int total) {
      int percentage = (total > 0) ? (int)((progress * 100ULL) / total) : 0;
      if (percentage != lastPercentage) {
        lastPercentage = percentage;
        Serial.printf("[OTA] Progress: %d%%\r\n", percentage);
      }
    });

    ArduinoOTA.onEnd([]() {
      Serial.println("\n[OTA] Update completed!");
    });

    ArduinoOTA.onError([](ota_error_t error) {
      Serial.printf("[OTA] Error [%u]: ", error);
      if (error == OTA_AUTH_ERROR) Serial.println("Auth Failed");
      else if (error == OTA_BEGIN_ERROR) Serial.println("Begin Failed");
      else if (error == OTA_CONNECT_ERROR) Serial.println("Connect Failed");
      else if (error == OTA_RECEIVE_ERROR) Serial.println("Receive Failed");
      else if (error == OTA_END_ERROR) Serial.println("End Failed");
    });

    ArduinoOTA.begin();
    udp.begin(INCOMING_PORT);
  }

  void updateFirebase(float temp, float hum, String time, String date, long ts, bool isFed, long lastFedTime) {
    if (WiFi.status() != WL_CONNECTED) return;
    if (!lockFirebase()) {
      Serial.println("[Firebase] Mutex timeout in updateFirebase");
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

  bool readFeeder() {
    if (WiFi.status() != WL_CONNECTED) return false;
    if (!lockFirebase()) {
      Serial.println("[Firebase] Mutex timeout in readFeeder");
      return false;
    }

    int feedCount = -1;
    int feedLimit = -2;
    bool okCount = Firebase.getInt(firebaseData, "/FeederStatus/FeedCount");
    if (okCount && firebaseData.dataType() == "int") {
      feedCount = firebaseData.intData();
    }

    bool okLimit = Firebase.getInt(firebaseData, "/FeederStatus/FeedLimit");
    if (okLimit && firebaseData.dataType() == "int") {
      feedLimit = firebaseData.intData();
    }

    unlockFirebase();
    return (okCount && okLimit && feedCount == feedLimit);
  }

  void readSettings(SettingsData &settings) {
    if (WiFi.status() != WL_CONNECTED) return;
    if (!lockFirebase()) {
      Serial.println("[Firebase] Mutex timeout in readSettings");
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
      return;
    }

    if (Firebase.getBool(firebaseData, "/NetTime/triggerFeed")) {
      if (firebaseData.dataType() == "boolean" && firebaseData.boolData() == true) {
        Serial.println("[REMOTE FEED] Feed command received from web UI; broadcasting UDP...");
        broadcastUDP("FEED_NOW");
        Firebase.setBool(firebaseData, "/NetTime/triggerFeed", false);
      }
    }

    if (Firebase.getBool(firebaseData, "/NetTime/triggerReset")) {
      if (firebaseData.dataType() == "boolean" && firebaseData.boolData() == true) {
        Serial.println("[REMOTE RESTART] Restart command received from web UI; broadcasting UDP...");
        broadcastUDP("RESTART");
        Firebase.setBool(firebaseData, "/NetTime/triggerReset", false);
        unlockFirebase();
        delay(200);
        ESP.restart();
      }
    }

    unlockFirebase();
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

      if (resp == "SUCCESS") {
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
