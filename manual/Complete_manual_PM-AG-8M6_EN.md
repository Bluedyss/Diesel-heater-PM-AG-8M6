# Complete manual – PM-AG-8M6 Heater Controller

ESP32-C3 web controller for the PM-AG-8M6 standalone diesel heater · English edition · Covers both firmware variants and every menu item.

Contents

1. [About this manual and the two variants](#1-about-this-manual-and-the-two-variants)
2. [Safety instructions](#2-safety-instructions)
3. [Hardware, wiring and power](#3-hardware-wiring-and-power)
4. [How the system works](#4-how-the-system-works)
5. [First-time setup, step by step](#5-first-time-setup-step-by-step)
6. [Interface structure and saving rules](#6-interface-structure-and-saving-rules)
7. [Main page – complete reference](#7-main-page-complete-reference)
8. [Settings → General – complete reference](#8-settings-general-complete-reference)
9. [Settings → Temperature – complete reference](#9-settings-temperature-complete-reference)
10. [Settings → Time / NTP – complete reference](#10-settings-time-ntp-complete-reference)
11. [Settings → Timers – complete reference](#11-settings-timers-complete-reference)
12. [Settings → WiFi – complete reference](#12-settings-wifi-complete-reference)
13. [Settings → MQTT – complete reference](#13-settings-mqtt-complete-reference)
14. [Settings → SMS / GSM – complete reference \[GSM\]](#14-settings-sms-gsm-complete-reference-gsm)
15. [Settings → Advanced – complete reference](#15-settings-advanced-complete-reference)
16. [Help page](#16-help-page)
17. [Error codes E-01 … E-10](#17-error-codes-e-01-e-10)
18. [UART communication – decoding frames and how it works](#18-uart-communication-decoding-frames-and-how-it-works)
19. [Troubleshooting](#19-troubleshooting)
20. [Firmware updates, USB flashing and serial debug](#20-firmware-updates-usb-flashing-and-serial-debug)
21. [Defaults, data storage, glossary and FAQ](#21-defaults-data-storage-glossary-and-faq)

## 1. About this manual and the two variants

This manual explains **every** screen, readout, field, button, setting, SMS command, placeholder, error code and troubleshooting step of the ESP32-C3 controller for the PM-AG-8M6 diesel heater. It is written for end users; no programming knowledge is required.

| Variant | Directory / firmware | What it adds |
| --- | --- | --- |
| **WiFi + MQTT** | `heater-PM-AG-8M6-mqtt` | Web interface, weekly timers, NTP with automatic DST, optional home WiFi (STA), MQTT status publishing. |
| **WiFi + MQTT + GSM/SMS** | `heater-PM-AG-8M6-mqtt-gsm` | Everything above plus SIM800L GSM module: SMS commands, allowed phone numbers, reply templates, credit check, SMS log and GSM diagnostics. |

Sections and buttons marked `GSM` exist only in the GSM/SMS variant. Both variants provide a **CZ / EN** language switch; all names in this manual refer to the **English** interface. If your device shows Czech, go to **Settings → General → Language** and press **English (EN)** (the factory default is Czech).

## 2. Safety instructions

- Install and vent the heater strictly according to the manufacturer's instructions. The exhaust and combustion air intake must be outside occupied spaces; keep flammable materials away from the hot-air outlet.
- The controller provides remote control and status monitoring. It **does not replace** the heater's built-in safety devices, fuses, temperature limits, or human supervision. Never leave a running heater unattended in an enclosed space.
- **Start** initiates a real ignition (glow plug, fuel pump, fan). **Ventilation ON** runs the fan, **Manual pump ON** moves fuel. Use these controls deliberately and only when the heater is installed properly.
- The glow plug can draw **10–13 A**. Never test the heater from a weak USB supply or an undersized power supply; use a properly rated 12 V / 24 V source with a suitable fuse.
- Between the heater and the ESP32-C3, connect **only the signal wires and common ground (GND)**. **Never connect the heater's red 5 V wire to the controller.** Power the ESP32-C3 separately (e.g. USB or a regulated 5 V supply) with common GND.
- **Start-stop** mode behaves like a thermostat and may reignite the heater automatically after the temperature drops. Use **Stop** whenever you want a definitive shutdown.
- On errors **E-01 / E-02 / E-05**, stop operation immediately and eliminate the cause before restarting.
- Keep the heater off / in standby whenever you modify wiring, upload firmware or restart the controller.

## 3. Hardware, wiring and power

### 3.1 Connection to the heater (both variants)

| ESP32-C3 pin | Function | Connection |
| --- | --- | --- |
| **GPIO7** | UART1 TX (commands → heater) | Direct signal wire to the heater controller's serial input, common GND. |
| **GPIO6** | UART1 RX (status ← heater) | Direct signal wire from the heater controller's serial output, common GND. |
| **GND** | Common reference | Must be shared with the heater controller ground. |
| **GPIO5** | Not used | Leave unconnected / disabled. |
| **Heater red 5 V wire** | — | **Never connect to the ESP32-C3.** |

Serial parameters used by the controller: **250000 baud, 8 data bits, no parity, 1 stop bit (8N1)**. The ESP continuously listens for status reports from the heater; control actions are sent only when you request them (or when a timer fires).

> **Bluetooth is disabled while UART is connected:** As long as the ESP32-C3 is connected to the heater's UART (TX/RX), the heater's Bluetooth is inactive and unavailable (for example, the manufacturer's Bluetooth app cannot connect). Bluetooth works again only after disconnecting the UART connection to the ESP32-C3.

### 3.2 GSM/SMS variant – SIM800L `GSM`

| ESP32-C3 pin | Function | Notes |
| --- | --- | --- |
| **GPIO4** | GSM RX | Connect to SIM800L TX. |
| **GPIO10** | GSM TX | Connect to SIM800L RX. |
| **GPIO3** | GSM RST | Modem reset / re-initialization output. |

The SIM800L needs its **own adequate power supply** (transmit bursts draw up to ~2 A at 3.7–4.2 V) with common GND shared with the ESP. A weak supply causes modem resets and failed SMS delivery. Insert an active SIM card with credit and disable SIM PIN lock.

### 3.3 Power recommendations

- Power the ESP32-C3 from a stable 5 V source (USB or regulated converter) with sufficient current headroom.
- The heater's own power wiring must follow the manufacturer's specification, with an appropriately rated fuse close to the battery positive terminal.
- Do not share thin USB wiring with the heater's glow plug current.

## 4. How the system works

- **Two clocks, kept synchronized:** the ESP32-C3 keeps its own clock (from NTP or from your phone/PC), and the heater has its own internal display clock. Timers always use the **ESP clock**. To make the heater display show the same time as the web page, the controller sends the current day/hour/minute to the heater **once every minute** (and immediately after any time change). A manual adjustment on the heater display is therefore corrected within about a minute. This is a time-setting message only – it never starts the heater.
- **Status monitoring:** the controller reads status frames from the heater continuously and refreshes the web page every couple of seconds. **Status age (s)** shows how many seconds have elapsed since the last valid status frame; a steadily increasing value means the link is broken.
- **Timers run in the ESP:** weekly schedules are stored in the controller's non-volatile memory (NVS), not in the heater. They keep working across reboots without a home network or internet connection, as long as the ESP clock is correct.
- **Access point always on:** the controller's own WiFi AP `heater-XXXXXX` stays active even in Client (STA) mode, so you always have a fallback way to reach the web page at `http://192.168.4.1`.
- **PC WiFi is untouched:** connecting your phone/PC to the controller's AP does not alter your saved WiFi networks on that device.
- **MQTT is publish-only:** status and availability are published to your broker; MQTT cannot control the heater.
- **No automatic ignition:** the heater stays off/standby unless you explicitly press **Start**, enable a timer Start, or send an SMS `start` command.

## 5. First-time setup, step by step

1. **Power and wire the controller** as described in chapter 3, leaving the heater off/standby.
2. **Connect to its WiFi:** look for `heater-XXXXXX` (the six characters are derived from the last 3 bytes of the controller's MAC address, e.g. `heater-1A2B3C`). Password: `heater1234`.
3. **Log in to the web:** open `http://192.168.4.1`; username `Admin`, password `12345678`. Browser Basic Auth will prompt once per session.
4. **Verify live data on Main:** Voltage, Ambient temp, Burner temp and Actual state should update, and **Status age (s)** should stay low (a few seconds). If values are frozen or invalid, do not operate the heater – check the wiring, common GND and power supply.
5. **Set the clock:** in **Settings → Time / NTP**, press **Set time from this device** (uses your phone/PC time) or configure NTP once connected to the internet. This also syncs the heater display clock.
6. **Set language and password:** in **Settings → General** choose **English (EN)** if desired and change the default **Web password** (at least 4 characters; enter it twice).
7. **Optional – join your home network:** in **Settings → WiFi**, choose **Client (STA)**, enter your home SSID and password, then press **Save & reboot**. Reconnect your phone/PC to your home WiFi and find the controller's new IP in your router (or via `http://heater-ctrl.local`). NTP and MQTT require this connection.
8. **Optional – set up timers:** in **Settings → Timers**, configure the week and press **Save**.
9. **Optional – MQTT / SMS:** configure **Settings → MQTT** or **Settings → SMS** as needed and press the respective Save button.

> After any firmware update, press `Ctrl`+`F5` in the browser to force-reload the web page and its scripts.

## 6. Interface structure and saving rules

### 6.1 Navigation

- **Header:** controller title and the three main tabs **Main**, **Settings**, **Help**.
- **Main** has no sub-tabs: current time/day, readouts, set-temperature slider, Start/Stop.
- **Settings** has eight sub-tabs: **General**, **Temperature**, **Time / NTP**, **Timers**, **WiFi**, **MQTT**, **SMS** \[GSM\], **Advanced**.
- **Help** displays an in-device quick reference and the E-xx error table in the currently selected language.

### 6.2 When is a setting saved?

| Behavior | Where it applies |
| --- | --- |
| **Automatic (immediately on change)** | Language; Web password (when both fields match); heater control actions such as Set temperature, Temp difference, Gear, Temperature unit, operating modes, Clear error; Manual time after pressing **Set**; Time from this device; NTP server / UTC offset / auto-DST checkbox; 12-hour time checkbox; timer edits are kept on screen until **Save** is pressed. |
| **Explicit Save button** | **Save** (whole weekly timer grid), **Save & reboot** (WiFi), **Save MQTT**, **Save SMS** (contacts, commands, reply templates, credit settings). |
| **Action buttons (not settings)** | Start, Stop, Ventilation ON/OFF, Manual pump ON/OFF, Clear error, Query, Check credit, Read inbox, Delete SIM messages, Clear log, Run diagnostic, Reinit modem, Test (SMS), Sync now from NTP. |

> If you edit WiFi, MQTT or SMS fields and leave the page without pressing its Save button, those edits are discarded. All saved settings are stored in the ESP32-C3's NVS memory and survive power cycles.

## 7. Main page – complete reference

![Main page of the controller web interface](../images/photo_2026-12-24_03-22-38.jpg)

*Main page – controller web interface*

### 7.1 Clock card

| Field | Explanation |
| --- | --- |
| **Current time** | ESP clock in `dd.mm.yyyy hh:mm:ss` format, displayed in 24-hour or 12-hour AM/PM format according to **Settings → Timers → 12-hour time (AM/PM)**. This is the time used by the timers. |
| **Day** | Current day of week (Mon … Sun) used to pick the active column/row of the timer schedule. |

### 7.2 Status cards

| Field | Explanation |
| --- | --- |
| **Actual state** | Current heater operating mode decoded from status: *Start / initialization*, *Ignition*, *Constant temperature*, *Manual*, *Fuel burn-out*, *Standby*, *Error*, *Manual pump*, *Ventilation*, *Start-stop*. "Standby" is the normal idle state. |
| **Voltage** | Heater supply voltage in volts. A substantial drop during glow plug heating may cause E-01. |
| **Ambient temp** | Ambient / intake-side temperature measured by the heater's sensor. |
| **Burner temp** | Burner / heat-exchanger shell temperature. Rises during burning; overheating triggers E-05. |
| **Error** | Error code (e.g. `E-01`) with a short description, or "No error". See chapter 17 for the full table. |

### 7.3 Controls

| Control | Explanation |
| --- | --- |
| **Set temperature** (slider) | Range **0–35 °C** or **32–95 °F** depending on the heater's temperature unit; the min/max badges show the current range. Moving the slider sends the new target temperature automatically. The slider initially mirrors the target temperature reported by the heater's status frame; while you are editing it, incoming status does not overwrite your change, and once the heater confirms the new value the display locks onto it. |
| **Start** | Sends the Start command to the heater and begins real ignition. If a timer Start did not get a response, the controller retries up to twice, a couple of seconds apart. |
| **Stop** | Sends the Stop command, ending operation and returning to standby. The fan may keep running briefly to cool down the unit. |

## 8. Settings → General – complete reference

### 8.1 Language

Two buttons: **Čeština (CZ)** and **English (EN)**. Pressing one switches all labels, notes, placeholders, Help content and built-in error descriptions immediately and stores the choice in the controller. Factory default: Czech.

### 8.2 Diagnostic readings

| Card | Explanation |
| --- | --- |
| **Fan/RPM** | Fan speed / revolutions reported by the heater. |
| **Pump** | Fuel pump reading from the heater status. |
| **Ignition** | Glow plug / ignition reading from the heater status. |
| **WiFi signal** | Signal bars and dBm for the home (STA) WiFi connection, or AP indicator when not connected to a router. |
| **Status age (s)** | Seconds since the last valid status frame. A few seconds is normal; continuously growing means the heater is not sending status. It is also a useful diagnostic for wiring problems. |

### 8.3 Basic control

**Clear error** acknowledges a fault after you have fixed its cause. Clearing an error does not repair the underlying problem; if it persists, the fault will return.

### 8.4 Modes

| Button | Behavior |
| --- | --- |
| **Auto** | Heater's automatic operating mode. |
| **Manual** | Manual operating mode (no automatic thermostat cycling). |
| **Start-stop** | Thermostat mode: the heater can restart by itself when temperature drops below the setpoint minus **Temp difference**. Use **Stop** on Main for a full shutdown. |

### 8.5 Other parameters

**Gear** slider (1–10): fan power / speed level. Sent automatically when changed.

### 8.6 Web password

| Field | Explanation |
| --- | --- |
| **User** | Basic Auth username (default `Admin`, up to 32 characters). |
| **New password** | New password, 4–63 characters. |
| **Repeat password** | Enter the new password again. When both match, the credentials are saved automatically and your browser will ask for the new login on the next request. |

> Write down the new username and password. If forgotten, the controller cannot be recovered without reflashing and clearing NVS.

## 9. Settings → Temperature – complete reference

| Field | Explanation |
| --- | --- |
| **Set temperature** | Numeric target temperature, **0–35 °C** or **32–95 °F**. Saves/sends automatically after editing. Stays in sync with the value reported by the heater. |
| **Temp difference** | Hysteresis in °C / °F for thermostat (Start-stop) mode: how far the temperature may fall below the setpoint before the heater restarts. Sent automatically. |
| **Temperature unit (°C / °F)** | Drop-down switching the heater's display unit. Values are recalculated; timer temperatures are always entered in °C and converted when sent if the heater uses °F. |

The small °C/°F indicator beside the numeric fields reflects the active unit. There is no separate Save button on this tab.

## 10. Settings → Time / NTP – complete reference

| Field / button | Explanation |
| --- | --- |
| **Current time** | Large display of the ESP clock in `dd.mm.yyyy hh:mm:ss` format. Timers and the heater display clock sync are based on this time. |

### Manual time

| Field / button | Explanation |
| --- | --- |
| **Day** | Day of week (Mon–Sun) for manual clock setting. |
| **Hour** | Hour 0–23. |
| **Minute** | Minute 0–59. |
| **Set** | Applies the entered day/hour/minute to **both** the ESP clock and the heater internal clock. Nothing changes until you press this button. Afterwards, the controller keeps the heater clock synced to its own clock every minute. |

### Sync from this device

**Set time from this device** reads your phone/PC browser time and sets both the ESP clock and the heater clock immediately. Make sure your phone/PC time and time zone are correct.

### NTP synchronization

| Field / button | Explanation |
| --- | --- |
| **NTP server** | Time server hostname, default `pool.ntp.org`. Requires internet access through the home (STA) WiFi connection. |
| **UTC offset from NTP (auto DST)** | When checked (default), time zone and daylight saving time are derived automatically from the NTP time (for Czechia: UTC+1 in winter, UTC+2 in summer). Recommended. Saves automatically. |
| **UTC offset (hours)** | Fixed manual UTC offset (−12 … +14), used only when the auto-DST checkbox is unchecked. Saves automatically. |
| **Sync now from NTP** | Forces an immediate NTP time sync and sets the heater clock from the resulting ESP time. |

> Every minute the controller sends its current day/hour/minute to the heater so its display matches the web clock. This is a clock adjustment only; it never starts the heater. A manual change on the heater's own keypad is corrected within a minute.

## 11. Settings → Timers – complete reference

Timers live in the ESP32-C3 (stored in NVS), not in the heater. Each of the 7 days has **7 options**; each option has an enable checkbox, a time field, and (for options 1–6) a temperature field in **°C**.

| Element | Explanation |
| --- | --- |
| **12-hour time (AM/PM)** | Display-only switch: changes how the current time and timer times are shown (e.g. `02:30 PM`). Saved times remain in 24-hour `HH:MM` format internally. Saves automatically. |
| **Enabled** (next to each day Mon–Sun) | Master switch for that day. An unchecked day runs none of its options. Days are dimmed when disabled. |
| **Option 1 – Start** | Checkbox, time, temperature (°C). At the scheduled minute the controller sets the target temperature and starts the heater. If the heater does not report running (or report an error) on the first attempt, the Start command is retried up to twice, about 2.5 seconds apart. Leave unchecked if the heater should not start automatically. |
| **Options 2–6 – Temperature changes** | Five independent setpoints per day: checkbox, time, temperature (°C). At each scheduled minute the controller sends that temperature to the heater without starting or stopping it. |
| **Option 7 – Off** | Checkbox and time only. At the scheduled minute the controller sends the Stop command. |
| **Save** | Stores the entire week's schedule in the controller's NVS. Edits are not permanent until you press **Save**. |

### Execution rules

- Only the **ESP clock** and the current day of week decide which timers run. If the clock is wrong, timers fire at the wrong time.
- Timers are evaluated once per minute. If execution is delayed by **up to 10 minutes** (e.g. brief power cut or slow boot), the missed action is still caught up.
- Actions delayed by **more than 10 minutes** are skipped, so an old schedule is not suddenly executed after a long power outage.
- At boot and on date change, slots whose time is already in the past are marked as fired; they do not run retroactively.
- Temperature is always entered in °C in the timer grid; if the heater is set to °F, the controller converts it before sending.
- Retries of the Start command are bounded (at most two extra attempts) to avoid endless ignition attempts.

### Example: weekday heating schedule

Monday enabled; option 1 `06:00, 21 °C` (sets 21 °C and starts the heater); option 4 `09:00, 18 °C` (lowers to 18 °C); option 7 `22:00` (stops the heater). Repeat for Tuesday–Friday, press **Save**, and keep the ESP clock synchronized via NTP.

## 12. Settings → WiFi – complete reference

| Field / button | Explanation |
| --- | --- |
| **Mode** | **Access Point (AP)** = own WiFi only. **Client (STA)** = controller also connects to your home network; the own AP `heater-XXXXXX` **always remains on** as a fallback. Client (STA) is recommended and required for NTP and MQTT. |
| **STA SSID** | Name of the home WiFi network (2.4 GHz; ESP32-C3 does not support 5 GHz). |
| **Scan** | Scans nearby networks and offers them in the SSID drop-down list and results panel. |
| **STA password** | Home WiFi password. Use the eye button to show/hide it. Leave **blank** to keep the previously saved password. |
| **Hostname** | Network name of the device (default `heater-ctrl`); also reachable as `http://<hostname>.local` via mDNS on compatible networks. |
| **STA IP** | Read-only: controller's current IP on the home network, or "not connected". |
| **IP address** | **Automatic (DHCP)** (default, recommended) or **Static**, which reveals the four static fields below. |
| **IP / Gateway / Mask / DNS** | Static network configuration; shown only when **Static** is selected. Make sure the IP is outside your router's DHCP pool. |
| **Save & reboot** | Saves WiFi settings to NVS and restarts the controller so it can connect. Your computer's WiFi settings are never modified. |

> If you change WiFi settings incorrectly and lose access via the home IP, reconnect your phone/PC to `heater-XXXXXX` and open `http://192.168.4.1` to fix them.

## 13. Settings → MQTT – complete reference

MQTT is **publish-only**: the controller publishes its status and availability for dashboards such as Home Assistant. Sending commands to the heater over MQTT is not supported in this version.

| Field / button | Explanation |
| --- | --- |
| **Enable** | Checkbox turning MQTT publishing on/off. |
| **Host** | Broker hostname or IP address (e.g. `192.168.1.10`). |
| **Port** | Broker port, usually `1883` (1–65535). |
| **User** | Broker username, if authentication is required. |
| **Password** | Broker password; eye button toggles visibility. |
| **Topic base** | Prefix for published messages (default `heater/pmag8m6`). Retained state is published to `<topic>/state`; availability to `<topic>/availability`. |
| **Save MQTT** | Saves all MQTT settings to NVS. |
| **MQTT** status badge | Shows whether the controller is connected to the broker. |

MQTT requires an active home WiFi (STA) connection with access to the broker.

## 14. Settings → SMS / GSM – complete reference `GSM`

> SMS commands work only from **enabled phone numbers** and only for actions allowed for that number. Without an enabled contact, the controller sends nothing. The SIM800L uses UCS2 text encoding so Czech diacritics in SMS replies are preserved.

### 14.1 Status badges

- **GSM**: "connected" / "not connected" – modem readiness and network registration.
- **Last SMS**: identifier of the most recently processed SMS, if any.

### 14.2 GSM diagnostics

| Button | Explanation |
| --- | --- |
| **Run diagnostic** | Runs AT checks on the SIM800L: module identification, IMEI, SIM readiness, signal strength, network registration, operator, and SMS format. Output appears in the AT log below the buttons. Do not send an SMS while the test is running. |
| **Reinit modem** | Re-initializes the modem (useful after changing SIM cards or if registration fails). |

The controller continuously monitors modem health: if the modem stops responding, reports a SIM error, or is not registered on the network, it automatically re-initializes it after **30 seconds**.

### 14.3 Allowed phones (10 slots)

Ten numbered rows, each with:

| Field | Explanation |
| --- | --- |
| **Phone** | Phone number (2+ characters; accepts `*` and `#` for short codes). Usually in international format, e.g. `+420...`. |
| **Enabled** | Master switch for this number. Unchecked rows are ignored. |
| **Start reply** | Allow this number to send the Start command and receive status/error replies about starting. |
| **Stop reply** | Allow the Stop command. |
| **Set reply** | Allow temperature setting commands and receive their confirmation. |
| **Error reply** | Send this contact automatic error notifications. |
| **Test** | Sends a test SMS to the entered number so you can confirm replies actually arrive. The result is shown in the action output box. |

All contact, command, template and credit settings are saved with **Save SMS** at the bottom of the page.

### 14.4 Incoming SMS commands

| Purpose | Default word | Example and behavior |
| --- | --- | --- |
| Start | `start` | Starts the heater and sends the Start reply. The controller then verifies for **12 seconds** that the heater actually started; if it reports an error or fails to start, the requester also receives the **Error reply** containing the error details. |
| Stop | `stop` | Stops the heater and sends the Stop reply. |
| Status | `status` | Replies with the current heater status. An empty **Status reply** template produces an automatic status message. |
| Set temperature | `set` or `Teplota` | `Teplota 22`, `Teplota22`, `set 22c`, `set 72f` – sets temperature in °C (`c`) or °F (`f`) and replies with the temperature confirmed by the heater. The bare word `Teplota` (no number) returns the current status instead. Accepted range: 0–35 °C / 32–95 °F. |
| Clear error | `restart` (also `clear`) | Acknowledges the heater error and sends the Clear error reply. |
| Credit | `credit` | Replies with the last stored credit result and starts a fresh credit check in the background. |
| Delete SMS | `delete` | Deletes messages stored on the SIM card and sends the Delete reply. |
| Unknown command | — | Sends the Unknown command reply (if configured). |

Command matching is case-insensitive and works whether or not diacritics are used. The word `Teplota` is accepted regardless of the interface language.

### 14.5 Custom command words

Seven fields override the default command words (empty = default): **Start command**, **Stop command**, **Status command**, **Set command**, **Delete command**, **Credit command**, **Clear error command**. The custom Set command also accepts the `22c`/`72f` suffixes.

### 14.6 SMS reply templates

Nine fields (max. 160 characters each) let you customize outgoing replies: **Start reply**, **Stop reply**, **Set reply**, **Error reply**, **Status reply**, **Delete reply**, **Credit reply**, **Clear error reply**, **Unknown command reply**. An empty **Status reply** generates an automatic status message. Default placeholders include `Credit: {credit}` and `Error cleared`.

**Placeholders** (replaced with live values in any template):

| Placeholder | Replaced with |
| --- | --- |
| `{result}` | Temperature confirmed by the heater after a Set command |
| `{state}` | ON / OFF state |
| `{mode}` | Current heater mode name |
| `{voltage}` | Heater supply voltage |
| `{setTemp}` | Current set temperature |
| `{ambientTemp}` | Ambient temperature |
| `{heaterTemp}` | Burner temperature |
| `{intakeTemp}` / `{outletTemp}` | Intake / outlet temperatures |
| `{tempUnit}` | Active temperature unit (°C / °F) |
| `{errName}` / `{errCode}` | Error name and error code |
| `{error}` | Detailed error information (used by Error reply) |
| `{credit}` | Last detected credit result |
| `{creditCode}` / `{creditMsg}` | Credit check response code / message text |
| `{start}` `{stop}` `{status}` `{set}` `{delete}` | The currently configured command words (useful in help/status templates) |

Use `c/f` (not a vertical bar) when writing temperature units inside SMS templates, so the template parser keeps the whole text intact.

### 14.7 Credit check

| Setting | Explanation |
| --- | --- |
| **Credit check mode** | **USSD code** (dial a USSD string such as `*101*{phone}#`; `{phone}` is replaced with the first enabled phone number), **SMS message** (send a text to the operator's short code), or **Disabled** (hides credit fields). |
| **USSD code** / **SMS message** | Label and input field change according to the selected mode. |
| **Credit SMS number** | Shown in SMS mode: operator number receiving the credit request (accepts `*` and `#`). |
| **Check credit** | Runs a credit check immediately; the response is stored as `{credit}` for future SMS replies. |

### 14.8 Message management and log

- **Read inbox** – reads incoming SMS messages currently on the SIM card.
- **Delete SIM messages** – deletes messages from SIM memory (also triggered by SMS command `delete`).
- **Clear log** – clears the received SMS log in the web page.
- **Received SMS log (last 50)** – automatically refreshed list of the last 50 processed SMS messages with timestamps; useful for verifying command delivery and permissions.
- **Action output** – shows the result of Test, Check credit, Read inbox, Delete SIM messages and diagnostics.

## 15. Settings → Advanced – complete reference

**For experienced users only.** Several buttons directly operate the fan or fuel pump. Keep the heater installed and vented when using them.

### 15.1 Advanced readings

| Card | Explanation |
| --- | --- |
| **Altitude** | Altitude value reported by the heater controller. |
| **Intake temp** | Intake air temperature. |
| **Outlet temp** | Outlet / hot-air temperature. |
| **Machine raw** | Raw machine-status byte from the status report (diagnostic). |
| **Run raw** | Raw run-status byte from the status report (diagnostic). |
| **Type ID** | Heater type identifier reported by the controller. |
| **Seq** | Sequence number of the status report. |
| **Config bytes** | Configuration bytes from the status report (diagnostic). |
| **Raw status frame** | Hexadecimal dump of the last complete status report (diagnostic). |
| **Status bytes after F2** | Hexadecimal dump of the payload of the status report (diagnostic). |

### 15.2 Advanced control

| Button | What it does |
| --- | --- |
| **Ventilation ON** | Runs the fan only, without ignition. |
| **Ventilation OFF** | Stops ventilation. |
| **UART OFF** | Sends the stop command (same effect as **Stop** on Main). |
| **Query** | Requests an immediate status report from the heater. |

### 15.3 OTA update

**Open OTA update** opens `/update`, where you can upload a new `.bin` firmware image for this ESP32-C3. Keep the heater off/standby and never remove power during the upload. The **idle / updating** badge shows progress. After the update, press `Ctrl`+`F5` in your browser.

### 15.4 Pump / advanced

| Field / button | What it does |
| --- | --- |
| **Seconds** | Duration for manual pump operation, **20–120** seconds (default 20). |
| **Manual pump ON** | Runs the fuel pump for the chosen duration. The pump can move fuel – use only when bleeding the fuel line or diagnosing fuel delivery. |
| **Pump OFF** | Stops the manual pump. |
| **Auto-report** | Service command requesting automatic status reporting from the heater. |
| **CMD\_OK** | Service acknowledgement command. |
| **RF pair** | Service command for RF remote pairing. |

## 16. Help page

The **Help** tab contains a built-in summary of Main, General, Temperature, Time/NTP, Timers, WiFi, MQTT, Advanced and (in the GSM variant) SMS controls, plus the full manufacturer E-xx error table. Its content switches between Czech and English together with the interface language; the manufacturer's diagnostic descriptions are kept in their original Czech wording inside the device.

Use **Settings → General → Language** to switch between CZ and EN. Help also notes that the built-in manual and this web page are refreshed with `Ctrl`+`F5` after a firmware update.

## 17. Error codes E-01 … E-10

These codes are generated by the heater itself and shown both on its LCD display and in the controller's **Error** field / SMS error replies.

> After fixing the cause, press **Settings → General → Clear error**. If the same error returns, stop using the heater and have it serviced.

## 18. UART communication – decoding frames and how it works

This chapter is for users who want to understand **how the controller talks to the heater** and how to read the raw data shown in **Settings → Advanced** or in serial debug output. Normal operation never requires this – the web page decodes everything for you.

> **Caution:** Never send hand-crafted command frames to an installed heater. Start, Stop and manual-pump commands can ignite the burner or pump fuel. Use this information for diagnosis only, with the heater off/standby.

### 18.1 Physical layer and framing

- **Interface:** UART1 on the ESP32-C3 at **250000 baud, 8N1**, GPIO7 = TX (controller → heater), GPIO6 = RX (heater → controller), common GND. GPIO5 is unused.
- **Frame start:** every frame begins with `0xAA`. Command frames sent by the controller are **8 bytes total**: 6 payload bytes + 2 CRC bytes.
- **Frame separation:** the heater protocol is **time-gap based** – there is no length field. The controller treats an idle gap of more than **2 ms** with no incoming bytes as the end of a status frame. That is why a **120 ms gap** is inserted after each transmitted command frame (the heater's own main loop needs time to process a frame before the next one arrives).
- **CRC:** **CRC-16/XMODEM** (polynomial `0x1021`, initial value `0x0000`, no reflection, no final XOR), computed over all payload bytes and appended **big-endian** (high byte first, low byte second). Status frames are located by their `AA 09` prefix and `F2` marker plus the idle gap; the firmware does not reject a status frame on CRC mismatch, it decodes by structure.

### 18.2 Decoding a command frame

| Byte | Meaning |
| --- | --- |
| 0 | `0xAA` – start of frame |
| 1 | `0x00` – address / reserved |
| 2 | Function code: `0x61` = application command, `0x66` = short parameter set, `0x62` = manual fuel pump, `0x65` = query / auto-report |
| 3 | Sub-command or parameter index |
| 4–5 | Parameter bytes or a random value (for command frames) |
| 6–7 | CRC-16/XMODEM high byte, low byte |

**Worked CRC example:** payload `AA 00 61 01 D1 00` (Start command) → CRC `59 6A` → full frame `AA 00 61 01 D1 00 59 6A`. Another captured frame: `AA 00 66 03 61 39 DF 50` sets the heater clock (short parameter index 3, day/hour byte `0x61`, minute `0x39` = 57). You can verify either with any CRC-16/XMODEM calculator.

### 18.3 Command map (what each web/SMS button transmits)

| Function / sub-command | Meaning | Triggered by |
| --- | --- | --- |
| `0x61 / 0x01` | Start / ignition | **Start** on Main, SMS `start`, timer option 1 (with bounded retries) |
| `0x61 / 0x02` | Stop / off | **Stop**, **Ventilation OFF**, **Pump OFF**, **UART OFF**, SMS `stop`, timer option 7 |
| `0x61 / 0x05` | Clear error | **Clear error**, SMS `restart` / `clear` |
| `0x61 / 0x09` | Ventilation ON | **Ventilation ON** |
| `0x61 / 0x06`, `0x07`, `0x0F` | RF pairing, acknowledgement, firmware-success service command | **RF pair**, **CMD\_OK**, service use |
| `0x66 / 0` | Operating mode: a=0 Auto, a=1 Manual, a=2 Start-stop | **Auto / Manual / Start-stop** |
| `0x66 / 1` | Target temperature (a = unit 0 °C / 1 °F, b = value) | **Set temperature** slider/field, SMS `set`/`Teplota`, timer options 1–6 |
| `0x66 / 2` | Gear / fan power 1–10 | **Gear** slider |
| `0x66 / 3` | Heater clock (a = `(day<<5) \| hour` with Mon=0…Sun=6, b = minute) | Every-minute clock sync, **Set**, **Set time from this device**, **Sync now from NTP** |
| `0x66 / 4` | Temperature difference / hysteresis (a = unit, b = value) | **Temp difference** |
| `0x62 / sec` | Manual fuel pump for 20–120 seconds | **Manual pump ON** |
| `0x65` | Status query / auto-report service command | **Query**, **Auto-report** |

### 18.4 Decoding a status frame

The heater periodically sends a status frame beginning with `AA 09`, followed by `F2` and the status payload. Let `d[0]` be the first byte **after** `F2`. Multi-byte numbers are **little-endian** (low byte first); temperatures and voltage are divided by 10.

| Offset | Decoding | Displayed as |
| --- | --- | --- |
| `d[0] & 0x0F` | Operating mode index 0–9 | **Actual state** (see table below) |
| `d[0]` | Raw machine-status byte | **Machine raw** |
| `d[1]` | Raw run-status byte; bit 4 (`(d[1]>>4)&1`) = temperature unit (0 °C, 1 °F) | **Run raw**; unit used for conversions |
| `le16(d+2) / 10` | Supply voltage | **Voltage** (V) |
| `le16(d+4)` | Altitude | **Altitude** |
| `le16(d+6) / 10` | Ambient temperature | **Ambient temp** |
| `le16(d+8) / 10` | Burner / shell temperature | **Burner temp** |
| `le16(d+10)`, `le16(d+12)`, `le16(d+14)` | Pump, ignition, fan raw readings | **Pump**, **Ignition**, **Fan/RPM** |
| `le16(d+16)`, `le16(d+18)` | Intake and outlet raw temperatures | **Intake temp**, **Outlet temp** |
| `le16(d+20)` | Error bitmask (0 = no error); bit 0=E-01, 1=E-02, 2=E-03, 3=E-04, 4=E-05, 5=E-06, 6=E-07, 7=E-08, 8=E-09, 9=E-10 | **Error** (with detail from `d[28]&3`) |
| `d[22]` | Heater type identifier | **Type ID** |
| `d[23] … (last 2 bytes)` | Configuration bytes / remainder of frame | **Config bytes**, **Status bytes after F2** |
| `d[28] & 3` | Error sub-code refining E-03/E-04/E-06/E-07/E-10 | Error suffix in SMS replies (e.g. E-06-2) |
| `d[32]`, `d[33]` | Target gear and target temperature (present in longer frames) | Used to sync the **Set temperature** slider |
| bytes 6–7 of **Raw status frame** | Sequence number | **Seq** |

**Mode values:** `0` = Start / initialization, `1` = Ignition, `2` = Constant temperature, `3` = Manual, `4` = Fuel burn-out, `5` = Standby, `6` = Error, `7` = Manual pump, `8` = Ventilation, `9` = Start-stop.

#### Worked decoding example (illustrative frame)

Consider the 41-byte status frame `AA 09 F2 05 00 8C 00 1E 00 96 00 0C 01 14 00 00 00 0A 00 8C 00 96 00 00 00 01 12 34 56 78 9A 00 00 00 00 01 17 00 00 E4 C2` (last two bytes are the CRC):

- `d[0]=0x05` → mode 5 = **Standby**; `d[1]=0x00` → unit °C.
- `d[2..3]=8C 00` → 0x008C = 140 → **14.0 V**; `d[4..5]=1E 00` → altitude **30**.
- `d[6..7]=96 00` → 150 → **15.0 °C** ambient; `d[8..9]=0C 01` → 268 → **26.8 °C** burner.
- `d[10..11]=14 00` → pump 20; `d[12..13]=00 00` → ignition 0; `d[14..15]=0A 00` → fan 10.
- `d[16..17]=8C 00` → intake 140; `d[18..19]=96 00` → outlet 150; `d[20..21]=00 00` → **no error**; `d[22]=01` → Type ID 1.
- `d[28]&3=0` → no error sub-code; `d[32]=01` → target gear 1; `d[33]=0x17` → target temperature **23 °C**.
- **Config bytes** = `12 34 56 78 9A 00 00 00 00 01 17 00 00`; **Seq** = bytes 6–7 of the raw frame = `00 1E`.

### 18.5 How the controller works internally

1. **Status reception:** the main loop reads bytes from UART1 into a buffer, starting at `0xAA` and finishing after a >2 ms idle gap. `printStatus()` finds `AA 09` and `F2`, decodes the offsets above and updates the status structure plus the **updatedMs** timestamp. **Status age (s)** = seconds since that timestamp. If a new error bit appears, enabled SMS contacts with the Error permission are notified.
2. **Web updates:** the browser polls `/api/status` every ~2 seconds. The JSON contains decoded values, formatted time, timer schedule, WiFi/MQTT/SMS status and diagnostics: `up` (uptime in seconds), `maxLoop` (longest main-loop iteration in ms), `lastTimer` (last executed or skipped timer event with timestamp, e.g. `d3 s1 01:32 START 33C @01:32`), and `lastCmd` (last transmitted frame in hex, or `none`).
3. **Command spacing:** every transmitted command frame is followed by a 120 ms gap; timer option 1 waits **1500 ms** between sending the target temperature and sending Start, so the heater's slower main loop can process the setpoint first.
4. **Timer evaluation:** once per second the controller converts the ESP clock to `YYYYMMDD` + day-of-week + minute-of-day. On boot or date change, slots already in the past are marked `fired` so they never fire retroactively. Each enabled, not-yet-fired slot is checked on the **first pass at or after** its scheduled minute (so a slow loop or NTP jump cannot skip the whole minute). If execution is delayed ≤10 minutes, it still runs; if >10 minutes, it is logged as `SKIP`. Option 1 sends set temperature → 1500 ms → Start and, if the heater does not report running or an error, repeats Start up to twice at 2.5 s intervals (logged as `R1`/`R2` in `lastTimer`).
5. **Clock sync:** once per minute (seconds 30–39, intentionally away from the timer evaluation second) and immediately after any time change, the controller sends the current day/hour/minute to the heater. This only sets the heater's display clock; it never starts the heater.
6. **SMS verification:** after an SMS `start`, the controller arms a 12-second check. If the heater does not report running/fresh status or reports an error, the requester receives the configured **Error reply** with the error details. After an SMS temperature set, the controller reports the temperature actually confirmed by the heater.
7. **GSM supervision:** the modem is polled continuously; if it stops responding, reports a SIM error or loses network registration, it is automatically re-initialized after 30 seconds.
8. **Persistence:** user settings and the entire timer grid are stored in NVS and loaded at boot; firmware OTA updates do not erase them.

### 18.6 Tools for inspecting communication

- **Settings → Advanced:** **Raw status frame**, **Status bytes after F2**, **Config bytes**, **Seq**, **Machine raw**, **Run raw** show the decoded frame pieces live.
- **USB serial debug:** send `d` in the serial monitor to toggle output. It prints `TX ...` frames, `STATUS ...` decoded fields and `TIMER ...` events.
- **Web diagnostics:** `lastCmd` shows the last frame sent; `lastTimer` shows the last timer action/skip/retry; `maxLoop` reveals loop stalls; `up` shows uptime.
- **CRC check:** compute CRC-16/XMODEM over the payload bytes (excluding the final 2 CRC bytes) and compare with the last two bytes in big-endian order.

## 19. Troubleshooting

### 18.1 Cannot open the web interface at the home-network IP

- Use `http://<IP>` – not `www.` and not HTTPS – and log in with `Admin / 12345678` (or your changed credentials).
- Use the always-on fallback AP: connect your phone/PC to `heater-XXXXXX` (password `heater1234`) and open `http://192.168.4.1`.
- In Client (STA) mode, look up the controller's IP in your router's DHCP client list (match the **Hostname**) or in the MQTT status; `http://<hostname>.local` may also work.
- If you changed the WiFi password or static IP incorrectly, reconnect to the fallback AP and correct **Settings → WiFi**, then press **Save & reboot**.

### 18.2 Data does not update / Status age keeps growing

- **Status age (s)** counts seconds since the last valid status report from the heater. A rising value means status is not arriving.
- Verify the signal wires (GPIO7 TX, GPIO6 RX), common GND, and that the heater controller is powered; never use the red 5 V wire.
- If status does not recover, disconnect the controller from power for about **10 seconds** and reconnect it (restart). Keep the heater off/standby while doing so.
- Press **Settings → Advanced → Query** to request an immediate status report.
- Check **Settings → Advanced → Raw status frame**: if it never changes, the serial link is the problem.

### 18.3 Set temperature does not match the heater display

- The controller initially reads the target temperature from the heater status and keeps its slider/numeric field synchronized with it.
- Changes you make are sent automatically; allow a few seconds for the heater to report the new confirmed value.
- If the heater uses °F while you enter °C, the controller converts the value; check **Settings → Temperature → Temperature unit**.

### 18.4 Timer does not start the heater or change the temperature

- Check **Current time** and **Day** on **Main** (or Settings → Time / NTP). Timers use the ESP clock, and NTP requires an internet connection via STA.
- The day must have **Enabled** checked; the relevant option must be enabled and have a valid time (and temperature for options 1–6).
- Press **Save** at the bottom of the Timers tab – edits are not stored until saved.
- Option 1 sets the temperature and sends Start; leave it disabled if the heater should not start automatically.
- Remember the 10-minute catch-up window: older missed actions are intentionally skipped.
- If the temperature changes but the heater does not start, press **Start** once manually on **Main** and check the heater status (error code, voltage, sensors). Start retries in timers are limited to two extra attempts.

### 18.5 Heater display shows a different time from the web page

- The controller syncs the heater clock once per minute and immediately after time changes; allow up to about a minute for correction.
- Set the ESP clock first (**Set time from this device** or NTP) so that both clocks are derived from the same source.
- Note that a manual change on the heater keypad is overwritten by the next minute's sync by design.

### 18.6 MQTT does not publish

- Enable MQTT, fill in Host/Port (usually 1883), credentials if needed and Topic base, then press **Save MQTT**.
- Ensure the controller is connected to the home WiFi (STA IP is shown) and can reach the broker; check the **MQTT** status badge.
- Subscribe to `<topic>/state` and `<topic>/availability` on the broker.

### 18.7 SMS do not work `GSM`

- Run **Run diagnostic** and check SIM readiness, signal, network registration and operator. Ensure the SIM has credit and no PIN lock.
- Check the SIM800L power supply: transmit bursts require up to ~2 A; an undersized supply causes silent failures.
- Verify the sender number is listed in **Allowed phones** with **Enabled** and the appropriate action permission checked, then press **Save SMS**.
- Use **Test** next to the number and watch the **Received SMS log** and the action output.
- Check credit with **Check credit** (or an SMS `credit` command) and verify the USSD/SMS credit settings match your operator.
- If the modem loses registration, press **Reinit modem**; the controller also auto-reinitializes it after 30 seconds of error/no-network state.

## 20. Firmware updates, USB flashing and serial debug

### 19.1 Web (OTA) update – recommended after first flash

1. Download/build the `.pio/build/esp32c3/firmware.bin` file for your variant.
2. Keep the heater off/standby and do not disconnect power during the update.
3. Log in to the controller web page (AP `http://192.168.4.1` or the STA IP) → **Settings → Advanced → Open OTA update** (or navigate directly to `/update`).
4. Select the `.bin` file and start the upload; wait for completion and reboot.
5. Press `Ctrl`+`F5` in the browser to reload the updated web app.

### 19.2 USB flashing with PlatformIO

```
cd heater-PM-AG-8M6-mqtt        # or heater-PM-AG-8M6-mqtt-gsm
pio run -e esp32c3
pio run -e esp32c3 -t upload
pio device monitor              # 115200 baud
```

`platformio.ini` is configured for `esp32-c3-devkitm-1`, 160 MHz, USB CDC on boot, upload port `/dev/ttyACM0`, upload speed 460800. `serial_logger.py` is an optional helper for timestamped serial logging.

### 19.3 Serial debug output

Debug output on USB CDC is **off by default** (an open serial console can otherwise slow down the web loop). Send the single character `d` over the USB serial monitor to toggle debug output on/off.

## 21. Defaults, data storage, glossary and FAQ

### 20.1 Factory defaults

| Item | Default |
| --- | --- |
| AP SSID | `heater-XXXXXX` (six hex chars from the last 3 MAC bytes) |
| AP password | `heater1234` |
| AP address | `http://192.168.4.1` |
| Web login | `Admin` / `12345678` |
| Language | Czech (CZ); switchable to English (EN) |
| WiFi mode | Access Point (AP); STA optional |
| Hostname | `heater-ctrl` |
| NTP server | `pool.ntp.org` |
| Time zone | Automatic UTC offset from NTP with DST, UTC+1 base |
| Time display | 24-hour (`dd.mm.yyyy hh:mm:ss`) |
| Timers | All days disabled, all slots empty |
| MQTT | Disabled; port 1883; topic base `heater/pmag8m6` |
| SMS \[GSM\] | All 10 contacts disabled; default command words; credit check via USSD `*101*{phone}#` |

### 20.2 Where settings are stored

All configuration (language, web credentials, WiFi/STA settings, hostname, NTP/time zone, timers, MQTT settings, SMS contacts/commands/templates) is stored in the ESP32-C3's non-volatile **NVS** memory, separate from the firmware image. Updating firmware over OTA preserves these settings; erasing NVS or reflashing with "erase all" resets them to defaults.

### 20.3 Glossary

| Term | Meaning |
| --- | --- |
| AP (Access Point) | The controller's own WiFi network, always on, used for direct access at `192.168.4.1`. |
| STA (Client / Station) | Controller connecting to your home WiFi router for internet/NTP/MQTT access. |
| OTA (Over-the-Air) | Updating firmware through the web browser without a USB cable. |
| NTP | Network time protocol used to obtain accurate time and automatic DST from the internet. |
| NVS | Non-volatile storage inside the ESP32-C3 where settings survive power loss. |
| Status age | Seconds since the last valid status report arrived from the heater. |
| Hysteresis (Temp difference) | Deadband in thermostat (Start-stop) mode preventing rapid on/off cycling. |
| USSD | Carrier code (e.g. `*101#`) used to query prepaid credit without sending an SMS. |
| Placeholder | Token such as `{voltage}` in an SMS reply template, replaced with a live value when the message is sent. |

### 20.4 Frequently asked questions

- **Does the controller start the heater by itself?** Only if you enable option 1 (Start) in the weekly timers, send an SMS `start`, or press **Start** yourself. The clock-sync message sent every minute never starts the heater.
- **Do timers work without internet?** Yes. They run in the ESP and need only a correct ESP clock (set from your phone/PC once, or kept accurate by NTP when online).
- **Why does the heater display time keep correcting itself?** By design, the controller syncs the heater clock to the web clock every minute so both show the same time.
- **Can I control the heater via MQTT?** No. MQTT is publish-only in this version; use the web interface or SMS.
- **Can I keep using the AP after joining home WiFi?** Yes, the AP `heater-XXXXXX` is always on as a fallback.
- **Does connecting to the AP change my computer's WiFi?** No, it only joins your computer/phone to the controller temporarily.
- **What happens if a timed action is missed during a power outage?** Actions delayed by up to 10 minutes are caught up; older missed actions are skipped.
- **Where do I find the shorter quick guide?** See `User_manual_PM-AG-8M6_EN.md` in the same folder, or the **Help** tab directly on the device.

This manual describes PM-AG-8M6 controller firmware for ESP32-C3 (WiFi/MQTT and WiFi/MQTT + GSM/SMS variants). Firmware and built-in web application are provided as-is; observe the heater manufacturer's safety instructions.
