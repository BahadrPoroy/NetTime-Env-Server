# 🕒 NetTime-Env-Server v3.0.4 🌐
![C++](https://img.shields.io/badge/C++-00599C?style=flat-square&logo=c%2B%2B&logoColor=white)
![Firebase](https://img.shields.io/badge/Firebase-ffca28?style=flat-square&logo=firebase&logoColor=black)
![ESP32](https://img.shields.io/badge/ESP32-414141?style=flat-square&logo=espressif&logoColor=white)
[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg?style=flat-square)](https://opensource.org/licenses/MIT)
## "The NetTime OS - Nextion Edition"

## ⚠️ Note: This version is currently in BETA.

### Bug Reporting: If you encounter any functional or visual bugs, please report them via [GitHub Issues](https://github.com/BahadrPoroy/NetTime-Env-Server/issues). Your feedback helps make **NetTime OS** more stable!

## 📸 Media

<p align="center">
  <img src="Assets/V1.2.0.gif" width="600" title="NetTime Server Live Dashboard">
</p>
<p align="center">
  <video src="Assets/Project_Showcase.mp4" width="400" autoplay muted loop>
  </video>
</p>

**NetTime-Env-Server** is a centralized environmental hub designed to provide synchronized time and climate data. It is the official successor to my previous [Date-Time-Temperature](https://github.com/BahadrPoroy/Date-Time-Tempreture) project.

While the original project was a standalone clock, this version transforms the device into a **Cloud-Connected Data Master**, capable of serving multiple clients and a real-time web interface simultaneously via Firebase.

## 🚀 What's New in v3.0.4

### System Improvements
- **Nextion TFT Display Migration:** Replaced the SPI TFT (`TFT_eSPI`) setup with a UART-connected Nextion display (`Serial2` on GPIO16/17) using `xNextionMutex` for thread-safe commands.
- **FreeRTOS Multi-Task Architecture:** Replaced the `millis()` super-loop with core-pinned FreeRTOS tasks (`TaskSensor`, `TaskNextion`, `TaskClock`, `TaskUIUpdate`, `TaskNetworkAndLogic`, `TaskWeatherUpdate`, `TaskReadSettings`) and deferred initial Firebase sync to avoid boot watchdogs.
- **Adaptive Backlight Brightness:** Automatically switches Nextion `dim` levels between daytime and nighttime using OpenWeather `sunrise` and `sunset` timestamps (`dayBright` / `nightBright`).
- **Feeder Retry & State Guards:** Added `xStateMutex` protection, periodic UDP `FEED_NOW` retries inside the active feeding window, and OTA-ready partition notes.

### Current Scope & Limitations
- **Single-Language UI:** Runtime multi-language switching is not enabled yet; screen labels are currently single-language.
- **Settings Screen Pending:** The on-device settings page has not been added yet (feeding window and brightness values are read from Firebase / defaults).

## 📂 Project Structure
NetTime-Env-Server
├── NetTime-Env-Server-V3.ino # FreeRTOS tasks, mutexes & Nextion bridge
├── config.h                  # Master Configuration (Pins & Constants)
├── structs.h                 # Centralized Data Structures (WeatherData, SettingsData)
├── NetworkManager.h          # Firebase, WiFi, UDP & OTA Updates
├── TimeManager.h             # NTP Sync & Time Formatting
├── HMI.HMI                   # HMI source file for Nextion screen
└── Assets                    # Showcases & reference media
├── Page_Icons
└── Weather_Icons

*Legacy SPI TFT files (`DisplayManager.h`, `ILI9341` setup, SD weather icon loading) are no longer used on the Nextion build.*

## 🛠️ Hardware Requirements

- **MCU:** ESP32 DevKit V1 (5V supply with adequate current margin to avoid brownouts)
- **Sensor:** DHT11 / DHT22 (Temp & Humidity)
- **Display:** Nextion TFT display (UART / `Serial2`)
- **Storage:** Built-in memory of Nextion Screen (for assets and fonts)

## 🌐 The NetTime Ecosystem

This **Master Server** is designed to work within the NetTime IoT Framework. While it can operate as a standalone node, it reaches its full potential when paired with other ecosystem components:

- **NetTime-Env-Server (This Repo):** The central hub that provides localized time, environmental data, and acts as the primary network master.
- [NetTime-Client-Display](https://github.com/BahadrPoroy/NetTime-Client-Display): A dedicated monitoring node that visualizes real-time climate data and synchronized time on a peripheral OLED/TFT display.
- [NetTime-Feeder-Client](https://github.com/BahadrPoroy/Feeder-Client): The ecosystem's actuator node, responsible for cloud-triggered hardware automation and persistent state logging.
- [Web Dashboard](https://bahadrporoy.github.io/NetTime-Env-Server/): A real-time interface (integrated within the Server) that allows manual overrides and global monitoring of all connected clients.

## 📡 Technology Stack
- **Firmware:** Arduino IDE (C++), FreeRTOS, ArduinoJson / Firebase client, NTPClient.
- **Backend:** Firebase Realtime Database, OpenWeather API.
- **Frontend:** HTML5, CSS3 (Custom Variables), Vanilla JavaScript.
- **Tracking:** Google Analytics GA4.

## 🌐 Setup & Installation
1. Wire the ESP32, DHT sensor, and Nextion UART according to `config.h`.
2. Create a `secrets.h` (or configure `config.h`) with your WiFi, Firebase, OpenWeather, and OTA credentials.
3. Flash the compiled `.tft` file to the Nextion display.
4. In Arduino IDE, select an **OTA-capable Partition Scheme** (avoid `Huge APP (No OTA)` if you plan to use `ArduinoOTA`), then perform the initial flash over USB.
5. Use `ArduinoOTA` for subsequent wireless updates once the partition table is in place.
