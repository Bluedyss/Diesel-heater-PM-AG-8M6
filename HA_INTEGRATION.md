# Home Assistant integration (MQTT)

Step-by-step guide for connecting the PM-AG-8M6 controller to [Home Assistant](https://www.home-assistant.io/) through MQTT. Applies to both firmware variants (`heater-PM-AG-8M6-mqtt` and `heater-PM-AG-8M6-mqtt-gsm`).

> **Important limitation:** MQTT in this firmware is **publish-only**. Home Assistant can display all heater readings and trigger automations/notifications, but **cannot start, stop or configure the heater via MQTT**. For control use the controller's web interface or (GSM variant) SMS commands.

## 1. What you need

- Home Assistant with a working MQTT broker (the official **Mosquitto** add-on is the easiest option).
- The controller connected to your home WiFi in **Client (STA)** mode with internet access (needed for NTP so timestamps and timers are correct).
- Broker address, port (usually `1883`), and username/password if your broker requires authentication.
- Controller's web login (`Admin` / `12345678` by default).

## 2. Set up the MQTT broker in Home Assistant

If you do not have a broker yet:

1. In Home Assistant go to **Settings → Add-ons → Add-on Store** and install **Mosquitto broker**.
2. Open the add-on's **Configuration** tab and optionally add a user, e.g.:
   ```yaml
   logins:
     - username: heater
       password: your-strong-password
   anonymous: false
   ```
3. Start the add-on and enable **Watchdog** and **Start on boot**.
4. Note the broker address: from Home Assistant OS/Container use `127.0.0.1` (or `core-mosquitto` if your HA MQTT integration runs in a separate container); from another device on the LAN use the Home Assistant host's IP address. Port: `1883`.

## 3. Configure the controller

1. Connect to the controller's web interface (own AP `heater-XXXXXX` / `heater1234` / `http://192.168.4.1`, or its current home-network IP).
2. **Settings → WiFi**: select **Client (STA)**, enter your home **STA SSID** and **STA password**, then press **Save & reboot**. Wait until **STA IP** shows an address. Your own AP `heater-XXXXXX` stays on as a fallback.
3. **Settings → Time / NTP**: make sure the time is correct (auto-DST NTP is recommended).
4. **Settings → MQTT**:
   - check **Enable**
   - **Host**: Home Assistant IP (e.g. `192.168.1.10`); use `127.0.0.1` only if HA and the broker are on the same host (the ESP is a separate device, so use HA's LAN IP)
   - **Port**: `1883`
   - **User / Password**: broker credentials (leave blank if anonymous is enabled)
   - **Topic base**: `heater/pmag8m6` (or your own prefix)
   - press **Save MQTT**
5. Verify the **MQTT** badge on that tab shows **Yes**. If it shows **No**, see chapter 9 below.

## 4. Add the MQTT integration to Home Assistant

1. **Settings → Devices & services → Add integration → MQTT**.
2. Broker: `127.0.0.1` (for the Mosquitto add-on on HA OS) or your broker's host; port `1883`; enter the same username/password as on the controller.
3. Submit. To test, open **Developer tools → MQTT → Listen** and subscribe to `heater/pmag8m6/#`. Within 10 seconds you should see two retained messages.

## 5. Topics and payload reference

With the default topic base `heater/pmag8m6`:

| Topic | Retained | Content |
| --- | --- | --- |
| `heater/pmag8m6/state` | yes | JSON status object, published every **10 seconds** (and immediately on connect) |
| `heater/pmag8m6/availability` | yes | `online` when connected; `offline` is published as the Last Will and Testament if the controller disconnects |

Example `state` payload:

```json
{"mode":5,"label":"Standby","V":14.0,"T":15.0,"shell":26.8,"err":0,"err_plus":0,"fan":0,"pump":0,"ign":0,"aim":23,"ago":3}
```

| JSON key | Meaning | Unit / notes |
| --- | --- | --- |
| `mode` | Operating mode index | `0` Start/initialization, `1` Ignition, `2` Constant temperature, `3` Manual, `4` Fuel burn-out, `5` Standby, `6` Error, `7` Manual pump, `8` Ventilation, `9` Start-stop |
| `label` | Human-readable mode name | In the controller's selected language (CZ or EN, set in **Settings → General**) |
| `V` | Heater supply voltage | V |
| `T` | Ambient temperature | °C |
| `shell` | Burner / heat exchanger temperature | °C |
| `err` | Error bitmask | `0` = no error; bit 0=E-01 … bit 9=E-10 (see below) |
| `err_plus` | Error sub-code | Refines E-03/E-04/E-06/E-07/E-10 |
| `fan` | Fan reading | raw value from the heater |
| `pump` | Fuel pump reading | raw value from the heater |
| `ign` | Glow plug / ignition reading | raw value from the heater |
| `aim` | Target temperature set on the heater | °C |
| `ago` | Age of the last valid heater status | seconds; `-1` if no valid status has been received |

Error bitmask mapping: `1` = E-01 Undervoltage, `2` = E-02 Overvoltage, `4` = E-03 Glow plug, `8` = E-04 Fuel pump, `16` = E-05 Overheating, `32` = E-06 Blower motor, `64` = E-07 LCD communication, `128` = E-08 Flame-out, `256` = E-09 Temperature sensor, `512` = E-10 Start failure.

## 6. Create Home Assistant entities

Entities are created from the JSON payload with template sensors. Add the following to `configuration.yaml` (adjust the topic prefix if you changed **Topic base**), then **restart Home Assistant** or reload YAML via **Developer tools → YAML → Reload configuration**:

```yaml
mqtt:
  sensor:
    - name: "Heater mode"
      unique_id: pmag8m6_mode
      state_topic: "heater/pmag8m6/state"
      availability_topic: "heater/pmag8m6/availability"
      value_template: "{{ value_json.label }}"
      json_attributes_topic: "heater/pmag8m6/state"
      json_attributes_template: "{{ value_json | tojson }}"
      icon: mdi:fire

    - name: "Heater voltage"
      unique_id: pmag8m6_voltage
      state_topic: "heater/pmag8m6/state"
      availability_topic: "heater/pmag8m6/availability"
      value_template: "{{ value_json.V }}"
      unit_of_measurement: "V"
      device_class: voltage
      state_class: measurement

    - name: "Heater ambient temperature"
      unique_id: pmag8m6_ambient
      state_topic: "heater/pmag8m6/state"
      availability_topic: "heater/pmag8m6/availability"
      value_template: "{{ value_json.T }}"
      unit_of_measurement: "°C"
      device_class: temperature
      state_class: measurement

    - name: "Heater burner temperature"
      unique_id: pmag8m6_burner
      state_topic: "heater/pmag8m6/state"
      availability_topic: "heater/pmag8m6/availability"
      value_template: "{{ value_json.shell }}"
      unit_of_measurement: "°C"
      device_class: temperature
      state_class: measurement

    - name: "Heater target temperature"
      unique_id: pmag8m6_target
      state_topic: "heater/pmag8m6/state"
      availability_topic: "heater/pmag8m6/availability"
      value_template: "{{ value_json.aim }}"
      unit_of_measurement: "°C"
      icon: mdi:thermostat

    - name: "Heater error code"
      unique_id: pmag8m6_error
      state_topic: "heater/pmag8m6/state"
      availability_topic: "heater/pmag8m6/availability"
      value_template: >-
        {% set e = value_json.err | int %}
        {% if e == 0 %}OK
        {% else %}E-{{ '%02d' | format(e) }}{% endif %}
      icon: mdi:alert-circle

    - name: "Heater status age"
      unique_id: pmag8m6_age
      state_topic: "heater/pmag8m6/state"
      availability_topic: "heater/pmag8m6/availability"
      value_template: "{{ value_json.ago }}"
      unit_of_measurement: "s"
      icon: mdi:clock-outline
```

Optional: add all entities to one device using **MQTT device** metadata is not required; you can group them in a dashboard card or an area (e.g. "Garage").

## 7. Dashboard example (Lovelace)

Add a card in **Settings → Dashboards** (or edit a dashboard in YAML mode):

```yaml
type: vertical-stack
cards:
  - type: entities
    title: PM-AG-8M6 Heater
    entities:
      - sensor.heater_mode
      - sensor.heater_error_code
      - sensor.heater_ambient_temperature
      - sensor.heater_burner_temperature
      - sensor.heater_target_temperature
      - sensor.heater_voltage
      - sensor.heater_status_age
  - type: gauge
    entity: sensor.heater_burner_temperature
    name: Burner temperature
    min: 0
    max: 300
    needle: true
    severity:
      green: 0
      yellow: 200
      red: 270
```

## 8. Useful automations

Notify your phone when a heater error appears (uses the `err` attribute exposed by the "Heater mode" sensor above):

```yaml
automation:
  - alias: "Heater fault detected"
    trigger:
      - platform: template
        value_template: "{{ state_attr('sensor.heater_mode', 'err') | int(0) > 0 }}"
    for: "00:00:10"
    action:
      - service: persistent_notification.create
        data:
          title: "PM-AG-8M6 heater error"
          message: >-
            Error bitmask: {{ state_attr('sensor.heater_mode', 'err') }},
            mode: {{ states('sensor.heater_mode') }}.
            Check the heater and the web interface.
```

Warn when the heater stops sending status frames (wiring/power problem):

```yaml
automation:
  - alias: "Heater status stale"
    trigger:
      - platform: numeric_state
        entity_id: sensor.heater_status_age
        above: 30
        for: "00:01:00"
    action:
      - service: persistent_notification.create
        data:
          title: "Heater controller: no status"
          message: "No status from the heater for over 30 s. Check wiring, common GND and power."
```

Replace `persistent_notification.create` with `notify.mobile_app_<your_phone>` if you use the Home Assistant companion app.

## 9. Troubleshooting

| Symptom | Check |
| --- | --- |
| **MQTT** badge shows **No** in the controller | Controller must be in Client (STA) mode with an IP; verify Host (HA's LAN IP, not `127.0.0.1` from the ESP), Port `1883`, User/Password and that the broker allows connections from the LAN. |
| No messages in **Developer tools → MQTT** | Subscribe to `heater/pmag8m6/#`; wait 10 s for the next publish; verify **Topic base** matches the subscription and that the broker credentials match in both HA and the controller. |
| Entities show `unavailable` | Check `heater/pmag8m6/availability` is `online`; `offline` means the controller's Last Will was published after a disconnect. |
| Values work but mode label is in Czech | The `label` field uses the controller's language; switch to English in **Settings → General → Language**, or map `mode` numbers to English names in a template sensor. |
| `ago` grows or stays `-1` | This is a heater-side serial status problem, not MQTT. Check wiring, common GND and power; see the complete manual, chapter 19. |
| YAML entities do not appear | Check indentation and topic names, then **Developer tools → YAML → Reload configuration** or restart Home Assistant; look for errors in **Settings → System → Logs**. |
| Cannot control the heater from HA | By design: MQTT is publish-only. Use the web interface or SMS commands (GSM variant). |

## 10. Quick checklist

1. Mosquitto broker running, LAN access on port 1883, credentials known.
2. Controller in **Client (STA)** mode, correct clock (NTP).
3. **Settings → MQTT**: Enable, Host = HA LAN IP, Port 1883, credentials, Topic base `heater/pmag8m6`, **Save MQTT** → badge **Yes**.
4. HA **MQTT** integration configured with the same broker.
5. Paste the `mqtt:` sensors from chapter 6 into `configuration.yaml`, reload/restart HA.
6. Add the dashboard card and (optionally) the error/status automations.

For the full description of MQTT settings and heater diagnostics see [`manual/Complete_manual_PM-AG-8M6_EN.html`](manual/Complete_manual_PM-AG-8M6_EN.html), chapters 13 and 18.
