# PM-AG-8M6 Heater Controller (ESP32-C3)

<p align="center"><img src="images/photo_2026-12-24_03-22-38.jpg" alt="Main page of the PM-AG-8M6 controller web interface" width="420"></p>

Web controller for the PM-AG-8M6 standalone diesel heater. This repository contains two firmware variants and complete documentation in English.

| Directory | Variant | Description |
| --- | --- | --- |
| `heater-PM-AG-8M6-mqtt/` | WiFi + MQTT | Web interface, weekly ESP-side timers, NTP, MQTT status + optional MQTT control. |
| `heater-PM-AG-8M6-mqtt-gsm/` | WiFi + MQTT + GSM/SMS | Adds SIM800L: SMS commands, allowed phone numbers, reply templates, credit check, modem diagnostics. |
| `manual/` | Documentation | `User_manual_PM-AG-8M6_EN.md` (quick user guide) and `Complete_manual_PM-AG-8M6_EN.md` (full field-by-field reference, including protocol decoding). |
| `HA_INTEGRATION.md` | Guide | Step-by-step Home Assistant integration over MQTT (broker, entities, dashboard, automations). |
| `esphome/` | ESPHome example | Example ESPHome MQTT config (not tested). |

Both variants include a bilingual **CZ / EN** web interface (English default on first boot is Czech; switch to English in **Settings → General → Language**). The firmware source code and the built-in web app are unchanged; all repository documentation is in English.

## Features

- Own WiFi access point **always on**: SSID `heater-<last 3 MAC bytes>` (e.g. `heater-XXXXXX`), password `<AP_PASSWORD>` (default: see label/manual, change recommended), `http://<AP_IP>`.
- Web login: `<WEB_USER>` / `<WEB_PASSWORD>` (changeable in **Settings → General → Web password**).
- Pages **Main / Settings / Help**, CZ/EN language switch, 12/24-hour clock display.
- Serial (UART) heater control: set temperature (0–35 °C / 32–95 °F), Start, Stop, operating modes, gear, ventilation, manual fuel pump, heater clock, clear error.
- **Weekly timers in the ESP** (7 per day: Start with target temperature, 5 temperature changes, Off), stored in NVS; the heater display clock is synced with the web clock every minute.
- Optional home WiFi (STA), static IP, NTP with automatic daylight saving time, MQTT (`<topic>/state`, `<topic>/availability`) with optional command control from Home Assistant (disabled by default).
- GSM variant: SIM800L, SMS commands, allowed phone numbers with per-action permissions, UCS2, custom reply templates with placeholders, credit check (USSD/SMS), SMS log/inbox/SIM deletion, GSM diagnostics, automatic modem re-initialization.
- Firmware updates over the web (`/update`, `.bin` file).

## Wiring (ESP32-C3)

- UART1: **GPIO7 = TX** (to heater controller), **GPIO6 = RX** (status from heater), **250000 baud, 8N1**.
- Connect **signal wires and common ground (GND) only**. *Connect the heater's red 5 V wire to 5 V pin the ESP32-C3** – power the ESP.
- GPIO5 is not used.
- GSM variant additionally: SIM800L **GPIO4 = RX**, **GPIO10 = TX**, **GPIO3 = RST** (separate modem power supply with common GND).

> **Bluetooth:** While the ESP32-C3 is connected to the heater's UART (TX/RX), the heater's Bluetooth is inactive and cannot be used (including the manufacturer's Bluetooth app). Bluetooth becomes available again only after the UART connection to the ESP32-C3 is disconnected.

> The heater must be installed and vented according to the manufacturer's instructions. The controller does not replace the heater's safety devices or supervision. Bench tests require an adequate power source (glow plug draws 10–13 A).

## Build and upload

Requirements: [PlatformIO](https://platformio.org/) (IDE or CLI), ESP32-C3 board, USB cable.

```bash
cd heater-PM-AG-8M6-mqtt        # or heater-PM-AG-8M6-mqtt-gsm
pio run -e esp32c3              # build
pio run -e esp32c3 -t upload    # flash over USB
pio device monitor              # serial monitor (115200; send 'd' to enable debug output)
```

After the first USB flash, subsequent updates can be uploaded through the web interface: log in at `http://<AP_IP>` (or the STA IP) → **Settings → Advanced → Open OTA update** → select `.pio/build/esp32c3/firmware.bin`. Keep the heater off/standby and do not cut power during the update. Press `Ctrl+F5` in the browser after updating to reload the web app.

## Manuals

- [User manual (EN)](manual/User_manual_PM-AG-8M6_EN.md) – quick start and everyday operation (web + SMS).
- [Complete manual (EN)](manual/Complete_manual_PM-AG-8M6_EN.md) – every screen, field, button, setting, SMS command, placeholder, error code, UART protocol decoding and troubleshooting step explained.
- [Home Assistant integration (EN)](HA_INTEGRATION.md) – MQTT broker setup, sensors, Lovelace dashboard and automations.

---

All documentation in this repository is in English. Firmware sources retain their original comments and bilingual CZ/EN built-in Help.
