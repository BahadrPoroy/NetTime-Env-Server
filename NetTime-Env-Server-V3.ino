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

// Feeding retry window configuration
const unsigned long FEED_RETRY_INTERVAL_MS = 30000UL;

// Nextion UART
#define NextionSerial Serial2
SemaphoreHandle_t xNextionMutex = nullptr;
SemaphoreHandle_t xStateMutex = nullptr;
TaskHandle_t xUIUpdateTaskHandle = nullptr;

// --- Helper: thread-safe Nextion command ---
void sendNextionCommand(const String &cmd) {
  if (xSemaphoreTake(xNextionMutex, pdMS_TO_TICKS(500)) == pdTRUE) {
    NextionSerial.print(cmd);
    NextionSerial.write(0xFF);
    NextionSerial.write(0xFF);
    NextionSerial.write(0xFF);
    xSemaphoreGive(xNextionMutex);
  } else {
    Serial.printf("[Nextion] Mutex timeout, dropped cmd: %s\n", cmd.c_str());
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
void TaskSensor(void *pvParameters) {
  (void)pvParameters;
  for (;;) {
    float t = dhtSensor.readTemperature();
    float h = dhtSensor.readHumidity();

    if (!isnan(t) && !isnan(h)) {
      if (xSemaphoreTake(xStateMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        currentTemp = t;
        currentHum = h;
        xSemaphoreGive(xStateMutex);
      }
    }
    vTaskDelay(pdMS_TO_TICKS(5000));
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
          netBox.broadcastUDP("FEED_NOW");
          long ts = timeBox.getTimestamp();
          if (xSemaphoreTake(xStateMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
            lastFedTime = ts;
            xSemaphoreGive(xStateMutex);
          }
        } else if (nextionCommandBuffer == "RESET") {
          netBox.broadcastUDP("RESTART");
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

// 3. Network, Firebase, UDP & OTA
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
        xSemaphoreGive(xStateMutex);
      }
      lastMidnightResetDone = true;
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
        if (xSemaphoreTake(xStateMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
          isFed = initIsFed;
          feederAckReceived = initIsFed;
          lastFedTime = initLastFed;
          xSemaphoreGive(xStateMutex);
        }

        netBox.readSettings(settingsData);
      }

      String localStatus;
      bool localIsFed;
      bool localAck;
      bool localLimitReached;
      long localLastFed;
      float localTemp;
      float localHum;

      if (xSemaphoreTake(xStateMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        localStatus = feederStatus;
        localIsFed = isFed;
        localAck = feederAckReceived;
        localLimitReached = feederLimitReached;
        localLastFed = lastFedTime;
        localTemp = currentTemp;
        localHum = currentHum;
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

      bool inFeedingWindow = (settingsData.feederStart <= settingsData.feederEnd)
                                 ? (hour >= settingsData.feederStart && hour <= settingsData.feederEnd)
                                 : (hour >= settingsData.feederStart || hour <= settingsData.feederEnd);

      if (inFeedingWindow && !localIsFed && !localLimitReached && !localAck) {
        if (lastFeedBroadcast == 0 || (now - lastFeedBroadcast >= FEED_RETRY_INTERVAL_MS)) {
          lastFeedBroadcast = now;
          Serial.println("[FEEDER] Window active; broadcasting FEED_NOW...");
          netBox.broadcastUDP("FEED_NOW");
        }
      }

      if (now - lastFirebaseSync >= 3000 || lastFirebaseSync == 0) {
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

    if (xSemaphoreTake(xStateMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
      weatherCopy = netBox.currentWeather;
      localTemp = currentTemp;
      localHum = currentHum;
      localIsFed = isFed;
      localLimitReached = feederLimitReached;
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
    if (localIsFed || localLimitReached) {
      sendNextionCommand("feeder.txt=\"Beslendi\"");
      sendNextionCommand("feeder.pco=2016");
    } else if (hour <= settingsData.feederStart) {
      sendNextionCommand("feeder.txt=\"Bekleniyor\"");
      sendNextionCommand("feeder.pco=65504");
    } else if (hour > settingsData.feederEnd) {
      sendNextionCommand("feeder.txt=\"HATA\"");
      sendNextionCommand("feeder.pco=63488");
    }

    unsigned long nowTs = timeBox.getTimestamp();
    if (weatherCopy.sunset > weatherCopy.sunrise) {
      bool itIsDaytime = (nowTs >= weatherCopy.sunrise && nowTs < weatherCopy.sunset);
      if (!lastDayStateValid || itIsDaytime != lastDayState) {
        sendNextionCommand("dim=" + String(itIsDaytime ? settingsData.dayBright : settingsData.nightBright));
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
    netBox.readSettings(settingsData);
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
  // Core 1: Network, Firebase, settings, and weather tasks
  xTaskCreatePinnedToCore(TaskNetworkAndLogic, "NetLogicTask", 8192, nullptr, 2, nullptr, 1);
  xTaskCreatePinnedToCore(TaskWeatherUpdate, "openWeather", 8192, nullptr, 1, nullptr, 1);
  xTaskCreatePinnedToCore(TaskReadSettings, "SettingsTask", 10240, nullptr, 1, nullptr, 1);

  // Core 0: UI, Nextion UART, clock, and sensor tasks
  xTaskCreatePinnedToCore(TaskNextion, "NextionTask", 4096, nullptr, 2, nullptr, 0);
  xTaskCreatePinnedToCore(TaskUIUpdate, "UIUpdateTask", 4096, nullptr, 1, &xUIUpdateTaskHandle, 0);
  xTaskCreatePinnedToCore(TaskClock, "ClockTask", 2048, nullptr, 1, nullptr, 0);
  xTaskCreatePinnedToCore(TaskSensor, "SensorTask", 2048, nullptr, 1, nullptr, 0);

  Serial.println("[BOOT] 4. Scheduler active");
}

void loop() {
  vTaskDelete(nullptr);
}
