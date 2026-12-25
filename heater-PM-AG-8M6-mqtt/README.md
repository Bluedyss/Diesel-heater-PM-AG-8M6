# heater-PM-AG-8M6-mqtt

ESP32-C3 firmware: web control of the PM-AG-8M6 heater over UART, plus optional MQTT (status and availability publishing only).

- Main source: `src/main.cpp`
- MQTT library: `src/PubSubClient.h`, `src/PubSubClient.cpp`
- Build configuration: `platformio.ini` (`esp32-c3-devkitm-1`, Arduino framework)
- `serial_logger.py`: optional serial output logger for debugging

Build: `pio run -e esp32c3`  
Flash over USB: `pio run -e esp32c3 -t upload`  
Web update: `http://<AP_IP>/update` (select `.pio/build/esp32c3/firmware.bin`)

Default access: AP `heater-<last 3 MAC bytes>` / `<AP_PASSWORD>` / `http://<AP_IP>`, web login `<WEB_USER>` / `<WEB_PASSWORD>`.

See the root `README.md` for wiring and features, `manual/Complete_manual_PM-AG-8M6_EN.md` for the complete field-by-field guide, and `../HA_INTEGRATION.md` for Home Assistant setup.
