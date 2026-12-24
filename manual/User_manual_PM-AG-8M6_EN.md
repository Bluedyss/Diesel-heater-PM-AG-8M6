# User manual – setup and operation

Controller for the PM-AG-8M6 standalone diesel heater – web interface and SMS control.<br> Applies to **WiFi/MQTT** and **WiFi/MQTT + GSM/SMS** versions. Items marked **\[GSM\]** exist only in the SIM800L version.<br> Button and field names below match the **English** interface of the device; switch languages in **Settings → General** if your device is set to Czech.

### Safety – read before use

- The heater must be installed and vented safely, with air intake and exhaust located away from occupied spaces.
- The controller is for remote control and status monitoring. It **does not replace** the heater's safety devices or operator supervision.
- **Start**, **Ventilation ON** and **Manual pump ON** can start ignition, the fan or the fuel pump. Use them deliberately.
- Do not power the heater's high-current part from a weak USB supply during bench tests – the glow plug can draw 10–13 A.
- Connect **only signal wires and common ground (GND)** between the heater and the controller. **Never connect the heater's red 5 V wire** to the controller.
- For errors E-01/E-02/E-05, stop operation immediately and fix the cause.

## 1. Quick start

1. Connect your phone or computer to WiFi `heater-XXXXXX` (password `heater1234`).
2. Open `http://192.168.4.1` and log in: `Admin` / `12345678`.
3. On **Main**, verify that live data is displayed (voltage, temperatures, status age). If it does not update, do not operate the heater; check wiring and power.
4. In **Settings → Time / NTP**, set the time (e.g. **Set time from this device**). Timers will not work without a correct clock.
5. Optionally connect the controller to your home network in **Settings → WiFi** and press **Save & reboot**.
6. In **Settings → General**, optionally change the **Web password** or switch the language to **English (EN)**.

> **Bluetooth note:** While the ESP32-C3 is connected to the heater's UART (TX/RX), the heater's Bluetooth is inactive and cannot be used (including the manufacturer's Bluetooth app). It becomes available again only after disconnecting the UART connection to the ESP32-C3.

### Default access

**WiFi AP (SSID):** `heater-XXXXXX`<br> **WiFi password:** `heater1234`<br> **AP web address:** `http://192.168.4.1`<br> **Username:** `Admin`<br> **Web password:** `12345678`<br>

`XXXXXX` is six characters derived from the last 3 bytes of the controller's MAC address (e.g. `heater-1A2B3C`). Its own WiFi stays on even after connecting to a home network. Connecting to it does not change your computer's WiFi settings.

## 2. Interface overview

| Element | Purpose |
| --- | --- |
| **Main** | Current heater state, temperatures, set temperature control, Start/Stop. |
| **Settings** | Sub-tabs: **General**, **Temperature**, **Time / NTP**, **Timers**, **WiFi**, **MQTT**, **SMS** \[GSM\], **Advanced**. |
| **Help** | Short description of controls and the error table directly on the device. |
| Header | Controller name and page switch **Main** / **Settings** / **Help**. Status age and WiFi signal are in **Settings → General**. |

Except for changing the password, WiFi, MQTT and SMS settings, settings are saved automatically. After a firmware update, press `Ctrl`+`F5` in the browser.

## 3. Main page

![Main page of the controller web interface](../images/photo_2026-12-24_03-22-38.jpg)

*Main page – controller web interface*

### What you see here

| Field | Purpose |
| --- | --- |
| Current time / Day | Controller time and current day of week, used by the timers. |
| Actual state | Current heater mode (Start, Ignition, Constant temperature, Manual, Fuel burn-out, Standby, Error, Manual pump, Ventilation, Start-stop). |
| Voltage | Heater supply voltage, shown in V. |
| Ambient temp | Ambient temperature from the heater sensor. |
| Burner temp | Burner / heat exchanger temperature. |
| Error | Error code or "No error" (see error table). |

### Controls

| Element | What it does |
| --- | --- |
| **Set temperature** (slider) | Sets the desired heater temperature in **0–35 °C** (or **32–95 °F**). Sent automatically on change. |
| **Start** | Starts heater ignition. |
| **Stop** | Stops the heater and returns it to standby. The heater may still cool down for a while. |

## 4. Settings – General

| Element | What it does |
| --- | --- |
| **Language (Čeština CZ / English EN)** | Switches the language of the entire web interface and saves the choice in the controller. Takes effect immediately. |
| Fan/speed, Pump, Ignition, Status age (s) | Diagnostic readings of heater activity. A rising "Status age" means the controller is not receiving current status from the heater. |
| **Clear error** | Acknowledges the error. Use only after fixing its cause. |
| **Auto / Manual / Start-stop** | Control mode selection. **Start-stop** acts as a thermostat and may reignite the heater later by itself. |
| **Gear** (1–10) | Power / fan speed. Sent automatically on change. |
| **Web password** (User / New password / Repeat password) | Changes login credentials. Default `Admin / 12345678`. Saves automatically when both new passwords match (min. 4 characters). |

## 5. Settings – Temperature

| Element | What it does |
| --- | --- |
| **Set temperature** | Numeric entry of the desired temperature (0–35 °C / 32–95 °F); sent automatically. |
| **Temp difference** | Hysteresis for start-stop / thermostat mode (how many °C the temperature may drop before the heater restarts). Sent automatically. |
| **Temperature unit (°C / °F)** | Switches the unit on the heater and recalculates displayed values. |

## 6. Settings – Time / NTP

| Element / button | What it does |
| --- | --- |
| **Current time** | Controller time – used by the **Timers**. |
| **Manual time setting (Day / Hour / Minute) + Set** | Sets both the heater internal clock and the controller time. Applied only when **Set** is pressed; both clocks are then kept in sync. |
| **Set time from this device** | Sets the controller time and the heater clock from your phone/PC. |
| **NTP server** | Time server address (default `pool.ntp.org`). Works when connected to the internet (Client (STA) mode). |
| **UTC offset from NTP (auto DST)** | Checked = time zone and summer/winter time are derived automatically from NTP (Czechia: +1 winter, +2 summer). Recommended. |
| **UTC offset (hours)** | Manual time zone; used only when the option above is unchecked. Saves automatically. |
| **Sync now from NTP** | Sets the heater clock from internet time. |

> Timers always use

controller time

> . The controller syncs the heater clock with its own time every minute so the heater display shows the same time as the web page. A manual change on the heater display is therefore corrected within a minute.

## 7. Settings – Timers

- Timers run in the controller and are stored in its memory (heater-native timers are not used).
- **1st option – Start**: enable it, enter a **time** and a **temperature (°C)**. At the set time the controller sets the temperature and starts the heater. If the heater does not react on the first attempt, Start is repeated up to twice.
- For each day **Mon–Sun**, you can set **5 temperature changes** (options 2–6): enable each, enter a **time** and a **temperature (°C)**. At the set time the controller sends the chosen temperature to the heater.
- **7th option – Off**: enable it and enter the time at which the controller should stop the heater.
- Check **Enabled** next to a day to activate that day. Save the whole week with the **Save** button at the bottom.
- Timer temperatures are always entered in **°C**; if the heater uses °F, the controller converts the value when sending.
- **12-hour time (AM/PM)** changes only how the current time and timer times are displayed; stored times remain in 24-hour format (`HH:MM`).

Requirement:

> controller time must be correct (NTP or "Set time from this device"). If the controller is delayed by at most 10 minutes when executing an action, it still catches up; older missed actions after a power outage are not executed retroactively.

## 8. Settings – WiFi

| Element | What it does |
| --- | --- |
| **Mode** | **Access Point (AP)** = own WiFi only. **Client (STA)** = controller also joins your home network while its own AP `heater-XXXXXX` stays on (recommended). |
| **STA SSID / Scan** | Home network name; **Scan** searches for nearby networks. |
| **STA password** | Home WiFi password. Leaving it blank keeps the previously saved password. |
| **STA IP** | Current IP address on the home network (or "not connected"). |
| **Hostname** | Device name on the network; also available as `http://<hostname>.local`. |
| **IP address** | **Automatic (DHCP)** or **Static** (IP / Gateway / Mask / DNS fields). |
| **Save & reboot** | Saves settings in the controller and reboots it. Your computer's WiFi is never changed. |

## 9. Settings – MQTT

MQTT publishes heater status (e.g. to Home Assistant). Controlling the heater through MQTT is not active in this version.

| Element | What it does |
| --- | --- |
| **Enable** | Turns MQTT status publishing on/off. |
| **Host / Port** | Broker address and port (usually 1883). |
| **User / Password** | Broker login, if required. |
| **Topic base** | Message prefix: status is published to `<topic>/state`, availability to `<topic>/availability`. |
| **Save MQTT** | Saves the settings. |

## 10. Settings – SMS / GSM \[GSM\]

### Setup procedure

1. Insert a SIM card with active credit into the SIM800L modem and check the signal (**GSM** and **Last SMS** fields).
2. In **Allowed phones**, enter up to 10 numbers, check **Enabled** for each, and allow the actions that number may control (**Start / Stop / Set / Error reply**).
3. Use the **Test** button next to a number to verify that an SMS reply actually arrives.
4. Optionally edit **SMS commands** (command words) and **SMS reply text**.
5. Set the **Credit check mode** and press **Save SMS**.

Commands are accepted **only from enabled numbers** and only for actions enabled for that number. Without an enabled contact, nothing is sent.

### Incoming SMS commands

| Purpose | Default word | Example / what happens |
| --- | --- | --- |
| Start | `start` | Starts the heater and sends a reply. If the heater does not start within 12 seconds (e.g. error or no response), an **Error reply** is sent as well. |
| Stop | `stop` | Stops the heater and sends a reply. |
| Status | `status` | Replies with current heater status (empty **Status reply** = automatic status). |
| Set temperature | `set` (or `Teplota`) | `Teplota 22`, `Teplota22`, `set 22c` or `set 72f` – sets the temperature and sends confirmation. The word `Teplota` alone returns the current status. |
| Clear error | `restart` | Sends error acknowledgement to the heater and an SMS reply. Also accepts `clear`. |
| Credit | `credit` | Replies with the last detected credit and starts a new check. |
| Delete SMS | `delete` | Deletes messages from SIM memory. |

Command words can be changed in the **Start command / Stop command / Status command / Set command / Delete command / Credit command / Clear error command** fields. An empty field means the default word.

### Editing SMS replies

The fields **Start reply / Stop reply / Set reply / Error reply / Status reply / Delete reply / Credit reply / Clear error reply / Unknown command reply** accept arbitrary text and placeholders that are replaced with live values:

`{result}` confirmed temperature, `{state}` on/off, `{mode}` mode, `{voltage}` voltage, `{setTemp}` set temperature, `{ambientTemp}` ambient temperature, `{heaterTemp}` burner temperature, `{errName}` error name, `{errCode}` error code, `{credit}` detected credit, `{start}` `{stop}` `{status}` `{set}` `{creditCode}` `{creditMsg}` `{error}` `{intakeTemp}` `{outletTemp}` `{tempUnit}` `{delete}`.

### Credit check and message management

- **Credit check mode**: **USSD code** (e.g. `*101*{phone}#`), **SMS message** (operator number + message text), or **Disabled**.
- **Check credit** – checks the balance using the selected mode.
- **Save SMS** – saves contacts, commands and reply templates in the controller.
- **Read inbox** / **Delete SIM messages** / **Clear log** – SMS management.
- **Received SMS log (last 50)** refreshes automatically.
- **Run diagnostic** / **Reinit modem** – checks SIM, signal and network registration, or reinitializes the modem.
- The controller monitors modem health: if the modem stops responding, reports a SIM error or loses network registration, it automatically reinitializes it after **30 seconds**.

## 11. Settings – Advanced

**For experienced users only.** Some buttons can start the fan or fuel pump.

- **Ventilation ON / OFF** – runs only the fan without ignition, or stops operation.
- **Manual pump ON (Seconds 20–120) / Pump OFF** – the pump may move fuel; use with care.
- **Open OTA update** – page for uploading new `.bin` firmware for ESP32-C3. Keep the heater off/standby and do not cut power during the upload.

Other service buttons are for diagnostics and are not needed for normal operation.

## 12. E-xx error table

### COMPLETE AUTODIAGNOSTICS ERROR TABLE ON LCD DISPLAY

## 13. Troubleshooting

### Cannot open the web page at the home-network IP

- Always use `http://<IP>` (not `www.`, not HTTPS) and log in with `Admin / 12345678`.
- Fallback is always the controller's own WiFi: connect to `heater-XXXXXX` with password `heater1234` and open `http://192.168.4.1`.
- In Client (STA) mode, find the current IP in your router (by **Hostname**) or in the MQTT status; the own AP remains as a backup.

### Data does not update

- A rising **Status age (s)** means current data is not arriving from the heater.
- If status does not recover, disconnect the controller from power for about 10 seconds and reconnect it (restart). Keep the heater off/standby while doing so.

### Timer does not start the heater or change temperature

- Check **Current time** and the day on the **Main** page (or Settings → Time / NTP).
- The day must have **Enabled** checked, the relevant option must be enabled and have a time entered; confirm the whole week with **Save**.
- Option 1 sets the temperature and starts the heater; leave it unchecked if the heater should stay off.
- If the temperature changes but the heater does not start, try the same Start once manually with the **Start** button on **Main** and check heater status (especially error and sensors).

### SMS do not work \[GSM\]

- Run **Run diagnostic** (SIM, registration, signal), check credit and whether the number is enabled with the right permissions. Press **Save SMS** after any changes.

This manual matches the PM-AG-8M6 controller web interface (WiFi/MQTT and WiFi/MQTT + GSM/SMS versions). For a complete field-by-field reference see `Complete_manual_PM-AG-8M6_EN.md`.
