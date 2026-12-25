# ESPHome configuration (example, not tested)

This folder contains an **example ESPHome YAML** for integrating the PM-AG-8M6 heater controller's MQTT topics into Home Assistant via an ESPHome node.

- Status: **example only / not tested**.
- Purpose: show how to map the controller's MQTT `state`/`cmd` topics to ESPHome entities.
- This is **not** a replacement for the heater controller firmware in this repository.

## File

- `pmag8m6_mqtt.yaml` — ESPHome MQTT bridge/example config.

## Before use

1. Copy the YAML into your ESPHome project.
2. Replace placeholders (`<WIFI_SSID>`, `<WIFI_PASSWORD>`, `<MQTT_BROKER_IP>`, `<MQTT_USER>`, `<MQTT_PASSWORD>`, `<TOPIC_BASE>`).
3. Set `<TOPIC_BASE>` to the same value as **Settings → MQTT → Topic base** on the heater controller (default example: `heater/pmag8m6`).
4. Verify MQTT is enabled on the heater controller and the broker is reachable.

## Safety

- `start` is a real heater ignition command.
- Do not expose MQTT to untrusted networks.
- Test carefully in your own environment before using any control command.
