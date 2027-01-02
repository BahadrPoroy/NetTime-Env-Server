#include "config.h"
#include "structs.h"
#include <DHT.h>
#include <DHT_U.h>
#include "NetworkManager.h"
#include "TimeManager.h"

// FreeRTOS libraries
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

// --- Global objects ---
SettingsData settingsData;
DHT dhtSensor(DHTPIN, DHTTYPE);
NetBoxManager netBox;
TimeManager timeBox;

// --- Shared state ---
float currentTemp = 0.0f;
float currentHum = 0.0f;
bool isFed = false;
bool feederLimitReached = false;
bool feederAckReceived = false;
String feederStatus = "IDLE";
long lastFedTime = 0;
String currentPage = "main";

// Feeder dose tracking (synced from Firebase FeederStatus)
int feedCount = 0;
int feedLimit = 1;
bool manualFeedOverride = false;

// Feeding retry window configuration
const unsigned long FEED_RETRY_INTERVAL_MS = 30000UL;

// Nextion UART
#define NextionSerial Serial2
SemaphoreHandle_t xNextionMutex = nullptr;
SemaphoreHandle_t xStateMutex = nullptr;
TaskHandle_t xUIUpdateTaskHandle = nullptr;

// --- Helper: thread-safe Nextion command ---
void sendNextionCommand(const String &cmd) {
  if (xSemaphoreTake(xNextionMutex, pdMS_TO_TICKS(200)) == pdTRUE) {
    NextionSerial.print(cmd);
    NextionSerial.write(0xFF);
    NextionSerial.write(0xFF);
    NextionSerial.write(0xFF);
    xSemaphoreGive(xNextionMutex);
  } else {
    Serial.printf("[Nextion] Mutex timeout, dropped cmd: %s\n", cmd.c_str());
    netBox.appendLocalLog("NEXTION", "Mutex timeout, dropped cmd", "uart");
  }
}

// --- Helper: OpenWeather icon ID ---
int getWeatherPicId(const String &icon) {
  if (icon == "01d") return 7;
  if (icon == "01n") return 8;
  if (icon == "02d") return 9;
  if (icon == "02n") return 10;
  if (icon == "03d") return 11;
  if (icon == "03n") return 12;
  if (icon == "04d") return 13;
  if (icon == "04n") return 14;
  if (icon == "09d") return 15;
  if (icon == "09n") return 16;
  if (icon == "10d") return 17;
  if (icon == "10n") return 18;
  if (icon == "11d") return 19;
  if (icon == "11n") return 20;
  if (icon == "13d") return 21;
  if (icon == "13n") return 22;
  if (icon == "50d") return 23;
  if (icon == "50n") return 24;
  return 0;
}

// --- Tasks ---

// 1. Sensor reading
// Keep DHT reads in TaskSensor with safe interval and error guarding
// Isolate DHT timing jitter so Core 0 Interrupt WDT is not starved
void TaskSensor(void *pvParameters) {
  (void)pvParameters;
  vTaskDelay(pdMS_TO_TICKS(3000));

  for (;;) {
    // Give Wi-Fi/ISR scheduler breathing room before bit-banging
    taskYIELD();
    float h = dhtSensor.readHumidity();
    float t = dhtSensor.readTemperature();

    if (!isnan(t) && !isnan(h)) {
      if (xSemaphoreTake(xStateMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        currentTemp = t;
        currentHum = h;
        xSemaphoreGive(xStateMutex);
      }
      Serial.printf("[Sensor] T=%.1f H=%.1f\n", t, h);
      char logBuf[64];
      snprintf(logBuf, sizeof(logBuf), "T=%.1f H=%.1f", t, h);
      netBox.appendLocalLog("SENSOR", logBuf, "dht");
    } else {
      Serial.println("[Sensor] DHT read NaN");
      netBox.appendLocalLog("SENSOR", "DHT read NaN", "dht");
    }

    vTaskDelay(pdMS_TO_TICKS(10000));
  }
}

// 2. Nextion command parser
void TaskNextion(void *pvParameters) {
  (void)pvParameters;
  String nextionCommandBuffer = "";

  for (;;) {
    while (NextionSerial.available() > 0) {
      char inChar = (char)NextionSerial.read();
      if (inChar == '\n') {
        nextionCommandBuffer.trim();
        if (nextionCommandBuffer == "FEED") {
          int localCount = 0;
          int localLimit = 1;
          bool localAck = false;

          if (xSemaphoreTake(xStateMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
            localCount = feedCount;
            localLimit = (feedLimit > 0) ? feedLimit : 1;
            localAck = feederAckReceived;
            xSemaphoreGive(xStateMutex);
          }

          bool doseIncomplete = (localCount < localLimit) || (!localAck && localCount == 0);

          if (doseIncomplete) {
            long ts = timeBox.getTimestamp();
            netBox.broadcastUDP("FEED_NOW");

            if (xSemaphoreTake(xStateMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
              lastFedTime = ts;
              feederStatus = "MANUAL_PENDING";
              manualFeedOverride = true;
              xSemaphoreGive(xStateMutex);
            }

            if (xUIUpdateTaskHandle != nullptr) {
              xTaskNotifyGive(xUIUpdateTaskHandle);
            }
            Serial.printf("[FEEDER] Manual FEED sent (%d/%d, window bypassed)\n", localCount, localLimit);
            char logBuf[64];
            snprintf(logBuf, sizeof(logBuf), "Manual FEED sent (%d/%d)", localCount, localLimit);
            netBox.appendLocalLog("FEEDER", logBuf, "nextion");
          } else {
            Serial.printf("[FEEDER] Manual FEED skipped: limit reached (%d/%d)\n", localCount, localLimit);
            char logBuf[64];
            snprintf(logBuf, sizeof(logBuf), "Manual FEED skipped (%d/%d)", localCount, localLimit);
            netBox.appendLocalLog("FEEDER", logBuf, "nextion");
          }
        } else if (nextionCommandBuffer == "RESET") {
          netBox.broadcastUDP("RESTART");
          netBox.appendLocalLog("FEEDER", "Manual RESET -> UDP RESTART", "nextion");
        } else if (nextionCommandBuffer.startsWith("PAGE:")) {
          String page = nextionCommandBuffer.substring(5);
          page.trim();
          if (xSemaphoreTake(xStateMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
            currentPage = page;
            xSemaphoreGive(xStateMutex);
          }
          if (xUIUpdateTaskHandle != nullptr) {
            xTaskNotifyGive(xUIUpdateTaskHandle);
          }
        } else if (nextionCommandBuffer == "PAGE_CHANGED" || nextionCommandBuffer.startsWith("PAGE")) {
          if (xUIUpdateTaskHandle != nullptr) {
            xTaskNotifyGive(xUIUpdateTaskHandle);
          }
        }
        nextionCommandBuffer = "";
      } else if (inChar != '\r') {
        nextionCommandBuffer += inChar;
      }
    }
    vTaskDelay(pdMS_TO_TICKS(50));
  }
}

// 3. Network, Firebase, UDP, OTA & Local Log Server
void TaskNetworkAndLogic(void *pvParameters) {
  (void)pvParameters;
  unsigned long lastFirebaseSync = 0;
  unsigned long lastTriggerCheck = 0;
  unsigned long lastFeederPoll = 0;
  unsigned long lastFeedBroadcast = 0;
  bool lastMidnightResetDone = false;
  bool initialSyncDone = false;

  for (;;) {
    netBox.handleOTA();
    netBox.handleLocalLogServer();

    int hour = timeBox.getHour();
    int minute = timeBox.getMinute();
    long ts = timeBox.getTimestamp();

    if (hour == 0 && minute == 0 && !lastMidnightResetDone) {
      if (xSemaphoreTake(xStateMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        if (isFed) {
          isFed = false;
          lastFedTime = 0;
        }
        feederAckReceived = false;
        feedCount = 0;
        manualFeedOverride = false;
        xSemaphoreGive(xStateMutex);
      }
      lastMidnightResetDone = true;
      netBox.appendLocalLog("SYS", "Midnight feeder state reset", "clock");
    } else if (hour != 0 || minute != 0) {
      lastMidnightResetDone = false;
    }

    if (WiFi.status() == WL_CONNECTED) {
      if (!initialSyncDone) {
        initialSyncDone = true;
        vTaskDelay(pdMS_TO_TICKS(500));

        long initLastFed = 0;
        bool initIsFed = false;
        netBox.readFirebase(initIsFed, initLastFed);

        SettingsData fetchedSettings = settingsData;
        netBox.readSettings(fetchedSettings);

        if (xSemaphoreTake(xStateMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
          isFed = initIsFed;
          feederAckReceived = initIsFed;
          lastFedTime = initLastFed;
          settingsData = fetchedSettings;
          xSemaphoreGive(xStateMutex);
        }
        netBox.appendLocalLog("FB", "Initial sync completed", "firebase");
      }

      String localStatus;
      bool localIsFed;
      bool localAck;
      bool localLimitReached;
      bool localManualOverride;
      int localFeedCount;
      int localFeedLimit;
      long localLastFed;
      float localTemp;
      float localHum;
      SettingsData localSettings;

      if (xSemaphoreTake(xStateMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        localStatus = feederStatus;
        localIsFed = isFed;
        localAck = feederAckReceived;
        localLimitReached = feederLimitReached;
        localManualOverride = manualFeedOverride;
        localFeedCount = feedCount;
        localFeedLimit = (feedLimit > 0) ? feedLimit : 1;
        localLastFed = lastFedTime;
        localTemp = currentTemp;
        localHum = currentHum;
        localSettings = settingsData;
        xSemaphoreGive(xStateMutex);
      }

      netBox.handleFeederNetwork(localStatus, localIsFed, localLastFed, ts, localAck);

      unsigned long now = millis();
      if (now - lastFeederPoll >= 10000 || lastFeederPoll == 0) {
        lastFeederPoll = now;
        bool limitState = netBox.readFeeder();
        if (xSemaphoreTake(xStateMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
          feederLimitReached = limitState;
          localLimitReached = limitState;
          xSemaphoreGive(xStateMutex);
        }
      }

      bool inFeedingWindow = (localSettings.feederStart <= localSettings.feederEnd)
                               ? (hour >= localSettings.feederStart && hour <= localSettings.feederEnd)
                               : (hour >= localSettings.feederStart || hour <= localSettings.feederEnd);

      bool doseIncomplete = (localFeedCount < localFeedLimit) && !localLimitReached && !localAck;

      if (inFeedingWindow && !localIsFed && doseIncomplete) {
        if (lastFeedBroadcast == 0 || (now - lastFeedBroadcast >= FEED_RETRY_INTERVAL_MS)) {
          lastFeedBroadcast = now;
          Serial.println("[FEEDER] Window active; broadcasting FEED_NOW...");
          netBox.appendLocalLog("FEEDER", "Window active -> FEED_NOW", "scheduler");
          netBox.broadcastUDP("FEED_NOW");
        }
      }

      if (now - lastFirebaseSync >= 5000 || lastFirebaseSync == 0) {
        lastFirebaseSync = now;
        netBox.updateFirebase(
          localTemp, localHum, timeBox.getFormattedTime(),
          timeBox.getFormattedDate(), ts, localIsFed, localLastFed);
      }

      if (now - lastTriggerCheck >= 2000 || lastTriggerCheck == 0) {
        lastTriggerCheck = now;
        netBox.checkRemoteFeedTrigger();
      }

      if (xSemaphoreTake(xStateMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        if (localManualOverride && localStatus != "MANUAL_PENDING") {
          // Keep manual pending state until external completion/ACK clears it
          localStatus = "MANUAL_PENDING";
        }
        if (localAck || localFeedCount >= localFeedLimit || localStatus == "DONE") {
          manualFeedOverride = false;
        }
        feederStatus = localStatus;
        isFed = localIsFed;
        feederAckReceived = localAck;
        lastFedTime = localLastFed;
        xSemaphoreGive(xStateMutex);
      }
    }

    vTaskDelay(pdMS_TO_TICKS(250));
  }
}

// 4. Weather update task
void TaskWeatherUpdate(void *pvParameters) {
  (void)pvParameters;
  vTaskDelay(pdMS_TO_TICKS(10000));
  for (;;) {
    if (WiFi.status() == WL_CONNECTED) {
      netBox.handleOpenWeather();
    }
    vTaskDelay(pdMS_TO_TICKS(300000));
  }
}

// 5. UI update task
void TaskUIUpdate(void *pvParameters) {
  (void)pvParameters;
  static bool lastDayStateValid = false;
  static bool lastDayState = false;
  static unsigned long lastDiagLog = 0;

  for (;;) {
    WeatherData weatherCopy;
    float localTemp;
    float localHum;
    bool localIsFed;
    bool localLimitReached;
    bool localManualOverride;
    int localFeedCount;
    int localFeedLimit;
    SettingsData localSettings;

    if (xSemaphoreTake(xStateMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
      weatherCopy = netBox.currentWeather;
      localTemp = currentTemp;
      localHum = currentHum;
      localIsFed = isFed;
      localLimitReached = feederLimitReached;
      localManualOverride = manualFeedOverride;
      localFeedCount = feedCount;
      localFeedLimit = (feedLimit > 0) ? feedLimit : 1;
      localSettings = settingsData;
      xSemaphoreGive(xStateMutex);
    }

    if (weatherCopy.updated) {
      if (weatherCopy.icon.length() > 0) {
        sendNextionCommand("Weather.pic=" + String(getWeatherPicId(weatherCopy.icon)));
      }
      sendNextionCommand("outTemp.txt=\"" + String(weatherCopy.temp, 1) + " C\"");
      sendNextionCommand("outHum.txt=\"" + String(weatherCopy.humidity, 1) + "%\"");
    }

    sendNextionCommand("inTemp.txt=\"" + String(localTemp, 1) + " C\"");
    sendNextionCommand("inHum.txt=\"" + String(localHum, 1) + "%\"");

    int hour = timeBox.getHour();
    if (localFeedCount >= localFeedLimit || localIsFed || localLimitReached) {
      sendNextionCommand("feeder.txt=\"Beslendi\"");
      sendNextionCommand("feeder.pco=2016");
    } else if (localManualOverride) {
      sendNextionCommand("feeder.txt=\"Besleniyor\"");
      sendNextionCommand("feeder.pco=65504");
    } else if (hour <= localSettings.feederStart) {
      sendNextionCommand("feeder.txt=\"Bekleniyor\"");
      sendNextionCommand("feeder.pco=65504");
    } else if (hour > localSettings.feederEnd) {
      sendNextionCommand("feeder.txt=\"HATA\"");
      sendNextionCommand("feeder.pco=63488");
    }

    unsigned long nowTs = timeBox.getTimestamp();
    if (weatherCopy.sunset > weatherCopy.sunrise) {
      bool itIsDaytime = (nowTs >= weatherCopy.sunrise && nowTs < weatherCopy.sunset);
      if (!lastDayStateValid || itIsDaytime != lastDayState) {
        sendNextionCommand("dim=" + String(itIsDaytime ? localSettings.dayBright : localSettings.nightBright));
        lastDayState = itIsDaytime;
        lastDayStateValid = true;
      }
    }

    if (millis() - lastDiagLog >= 60000) {
      lastDiagLog = millis();
      Serial.printf("[Diag] UI stack free: %u words\n", (unsigned int)uxTaskGetStackHighWaterMark(nullptr));
    }

    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(10000));
  }
}

// 6. Clock task
void TaskClock(void *pvParameters) {
  (void)pvParameters;
  for (;;) {
    timeBox.updateInternalTime();
    sendNextionCommand("tTime.txt=\"" + timeBox.getFormattedHour() + "\"");
    vTaskDelay(pdMS_TO_TICKS(1000));
  }
}

// 7. Settings polling task
void TaskReadSettings(void *pvParameters) {
  (void)pvParameters;
  vTaskDelay(pdMS_TO_TICKS(15000));
  for (;;) {
    SettingsData fetchedSettings;
    if (xSemaphoreTake(xStateMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
      fetchedSettings = settingsData;
      xSemaphoreGive(xStateMutex);
    }

    netBox.readSettings(fetchedSettings);

    if (xSemaphoreTake(xStateMutex, pdMS_TO_TICKS(200)) == pdTRUE) {
      settingsData = fetchedSettings;
      xSemaphoreGive(xStateMutex);
    }
    vTaskDelay(pdMS_TO_TICKS(900000UL));
  }
}

void setup() {
  Serial.begin(115200);
  NextionSerial.begin(9600, SERIAL_8N1, NEXTION_RX, NEXTION_TX);

  xNextionMutex = xSemaphoreCreateMutex();
  xStateMutex = xSemaphoreCreateMutex();

  Serial.println("[BOOT] 1. Mutexes & begin");
  netBox.begin();

  Serial.println("[BOOT] 2. TimeBox begin");
  timeBox.begin();
  dhtSensor.begin();

  Serial.println("[BOOT] 3. Creating tasks (Firebase initial sync deferred)");
  // Core 1: Network, Firebase, settings, weather, and local log server tasks
  xTaskCreatePinnedToCore(TaskNetworkAndLogic, "NetLogicTask", 8192, nullptr, 2, nullptr, 1);
  xTaskCreatePinnedToCore(TaskWeatherUpdate, "openWeather", 8192, nullptr, 1, nullptr, 1);
  xTaskCreatePinnedToCore(TaskReadSettings, "SettingsTask", 10240, nullptr, 1, nullptr, 1);

  // Core 0: UI, Nextion UART, clock, and sensor tasks
  xTaskCreatePinnedToCore(TaskNextion, "NextionTask", 4096, nullptr, 2, nullptr, 0);
  xTaskCreatePinnedToCore(TaskUIUpdate, "UIUpdateTask", 4096, nullptr, 1, &xUIUpdateTaskHandle, 0);
  xTaskCreatePinnedToCore(TaskClock, "ClockTask", 3072, nullptr, 1, nullptr, 0);
  xTaskCreatePinnedToCore(TaskSensor, "SensorTask", 4096, nullptr, 1, nullptr, 0);

  Serial.println("[BOOT] 4. Scheduler active");
  netBox.appendLocalLog("BOOT", "Scheduler active", "rtos");
}

void loop() {
  vTaskDelete(nullptr);
}
