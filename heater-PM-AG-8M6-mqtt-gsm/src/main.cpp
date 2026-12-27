// ESP32-C3 standalone web controller for PM-AG-8M6.
// WiFi AP: SSID heater-<last 3 MAC bytes> / PASS heater1234 / http://192.168.4.1
// UART1 @250000: RX=GPIO6 (status), TX=GPIO7 (commands, direct wire, no resistor).
// GPIO5 is unused/disabled; all control is UART-based.
// GSM-only copy: SIM800L on UART0 RX=GPIO4, TX=GPIO10, RST=GPIO3.
#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <Preferences.h>
#include <ESPmDNS.h>
#include <time.h>
#include <Update.h>
#include "PubSubClient.h"

#define UART_RX_PIN 6
#define UART_TX_PIN 7

static HardwareSerial bt(1);
static WebServer server(80);
static Preferences prefs;
// Serial debug is OFF by default. Writing to USB CDC with no console open
// blocks the loop and makes the web page lag. Send 'd' on USB serial to toggle.
static bool dbg = false;
#define DPRINT(...)   do { if (dbg) { Serial.print(__VA_ARGS__); } } while (0)
#define DPRINTLN(...) do { if (dbg) { Serial.println(__VA_ARGS__); } } while (0)
#define DPRINTF(...)  do { if (dbg) { Serial.printf(__VA_ARGS__); } } while (0)
static uint8_t lang = 0;  // 0 = EN, 1 = CZ; stored in ESP NVS.
static bool time12 = false; // false = 24h, true = 12h AM/PM; stored in ESP NVS.
static uint8_t wifiMode = 0;  // 0 = AP only, 1 = AP+STA; stored in ESP NVS.
static uint8_t ipMode = 0;    // 0 = DHCP (automatic), 1 = static STA IP.
static String staSsid = "";
static String staPass = "";
static String hostname = "heater-ctrl";
static String apSsid = "heater-ctrl";
static String staIpStr = "";
static String staGwStr = "";
static String staMaskStr = "";
static String staDnsStr = "";
static String webUser = "Admin";
static String webPass = "12345678";
static String mqttHost = "";
static uint16_t mqttPort = 1883;
static String mqttUser = "";
static String mqttPass = "";
static String mqttTopic = "heater/pmag8m6";
static bool mqttEnabled = false;
static bool mqttCtrl = false; // allow MQTT commands (default off for safety)
static String mqttCmdLast = "";
static uint8_t tempDiff = 5;
static uint8_t tempDiffUnit = 0; // 0=C,1=F
static int8_t tzOffsetHours = 1; // Manual UTC offset hours
static bool tzAuto = true; // true = UTC offset + DST from NTP (Europe/Prague)
static String ntpServer = "pool.ntp.org";
static WiFiClient mqttNet;
static PubSubClient mqtt(mqttNet);
static unsigned long nextMqttTry = 0;
static unsigned long nextMqttPub = 0;
static bool ntpEnabled = true;
static long gmtOffsetSec = 0;
static int daylightOffsetSec = 0;
static bool otaBusy = false;
static String otaStatus = "nečinná";
static size_t otaTotal = 0;
static size_t otaWritten = 0;

struct TimerSlot {
  uint8_t en = 0;
  uint8_t h = 8;
  uint8_t m = 0;
  uint8_t temp = 22; // °C
  bool fired = false;
};
struct DayTimer {
  uint8_t enabled = 0; // 0 off, 1 on
  TimerSlot slot[7]; // 0 = start (Start), 1..5 = set temperature, 6 = turn off (Stop)
  uint8_t lastDay = 255;
};
static DayTimer dayTimers[7]; // 0=Mon..6=Sun
static uint32_t lastTimerDate = 0; // YYYYMMDD of last fired-flag reset
static int lastClockDayHour = -1, lastClockMin = -1;
static bool heaterClockSynced = false;
static char lastTimerEvent[96] = ""; // diagnostic of last executed/skipped timer
static uint8_t timerStartRetries = 0, timerStartAttempt = 0;
static unsigned long timerStartNextMs = 0;
static unsigned long maxLoopMs = 0;

static uint32_t timerDateKey(struct tm &t) {
  return (uint32_t)(t.tm_year + 1900) * 10000 + (uint32_t)(t.tm_mon + 1) * 100 + (uint32_t)t.tm_mday;
}
static int timerMon0(struct tm &t) { return (t.tm_wday == 0) ? 6 : (t.tm_wday - 1); }
static void resetTimerFired(uint32_t dateKey, int todayIdx, int nowMin) {
  lastTimerDate = dateKey;
  for (int i=0;i<7;i++) for (int s=0;s<7;s++) dayTimers[i].slot[s].fired = false;
  // On boot / date change, do not retroactively fire slots that are long past.
  if (todayIdx >= 0 && todayIdx < 7) {
    for (int s=0;s<7;s++) {
      TimerSlot &sl = dayTimers[todayIdx].slot[s];
      if (nowMin > (int)sl.h*60 + (int)sl.m) sl.fired = true; // on boot/date change, never fire past slots retroactively
    }
  }
}
static void markSavedTimerFired(int d) {
  time_t nowt = time(nullptr); struct tm tmnow;
  if (nowt <= 1700000000 || !localtime_r(&nowt, &tmnow)) return;
  if (timerMon0(tmnow) != d) return;
  int nowMin = tmnow.tm_hour*60 + tmnow.tm_min;
  for (int s=0;s<7;s++) {
    if (nowMin > (int)dayTimers[d].slot[s].h*60 + (int)dayTimers[d].slot[s].m)
      dayTimers[d].slot[s].fired = true; // saved after its time: do not fire retroactively
  }
}
static void loadTimers() {
  const uint8_t defH[7] = {7, 6, 9, 12, 17, 21, 23};
  const uint8_t defT[7] = {22, 22, 20, 20, 22, 20, 0};
  for (int i=0;i<7;i++) {
    for (int s=0;s<7;s++){ dayTimers[i].slot[s].en=0; dayTimers[i].slot[s].h=defH[s]; dayTimers[i].slot[s].m=0; dayTimers[i].slot[s].temp=defT[s]; dayTimers[i].slot[s].fired=false; }
    String k = "tv4_"+String(i);
    String v = prefs.getString(k.c_str(), "");
    if (v.length()) {
      // format: en;h:m,t,e;h:m,t,e;h:m,t,e;h:m,t,e;h:m,t,e
      dayTimers[i].enabled = (uint8_t) v.substring(0, v.indexOf(';')).toInt();
      int pos = v.indexOf(';');
      for (int s=0;s<7;s++) {
        if (pos < 0) break;
        int next = v.indexOf(';', pos+1);
        String part = (next>=0) ? v.substring(pos+1,next) : v.substring(pos+1);
        int c1 = part.indexOf(':'); int c2 = part.indexOf(',', c1+1); int c3 = part.indexOf(',', c2+1);
        if (c1>0 && c2>c1) {
          dayTimers[i].slot[s].h = (uint8_t)part.substring(0,c1).toInt();
          dayTimers[i].slot[s].m = (uint8_t)part.substring(c1+1,c2).toInt();
          dayTimers[i].slot[s].temp = (uint8_t)part.substring(c2+1, (c3>c2?c3:part.length())).toInt();
          if (c3>c2) dayTimers[i].slot[s].en = (uint8_t)part.substring(c3+1).toInt();
        }
        pos = next;
      }
    } else {
      // migrate old format if present: t<i> = "mode,HH:MM,HH:MM" -> start slot sets no temp; just keep day off
      String old = prefs.getString(("t"+String(i)).c_str(), "");
      if (old.length()) {
        dayTimers[i].enabled = 0; // don't auto-fire old on/off semantics
      }
    }
  }
}
static void saveTimer(int i){
  String v = String(dayTimers[i].enabled);
  for (int s=0;s<7;s++) {
    char buf[24]; snprintf(buf,sizeof(buf),";%02u:%02u,%u,%u", dayTimers[i].slot[s].h, dayTimers[i].slot[s].m, (unsigned)dayTimers[i].slot[s].temp, (unsigned)dayTimers[i].slot[s].en);
    v += buf;
  }
  String k="tv4_"+String(i); prefs.putString(k.c_str(), v);
}

static int todayMon0(){ time_t now=time(nullptr); struct tm tmnow; if(now<1700000000||!localtime_r(&now,&tmnow)) return -1; int d=tmnow.tm_wday; // Sun=0
  return (d==0)?6:(d-1); }
static void applyTimeConfig(){
  if (tzAuto) {
    configTzTime("CET-1CEST,M3.5.0,M10.5.0/3", ntpServer.c_str(), "time.nist.gov");
  } else {
    configTime(gmtOffsetSec, 0, ntpServer.c_str(), "time.nist.gov");
  }
}

static bool authOk() {
  if (!server.authenticate(webUser.c_str(), webPass.c_str())) {
    server.requestAuthentication(BASIC_AUTH, "Heater-PM-AG-8M6-mqtt", "Login required");
    return false;
  }
  return true;
}

// Cached WiFi scan result. Scan is started asynchronously by the web UI and
// collected in loop(), so the HTTP handler never blocks the heater UART poll.
static String wifiScanJson = "{\"scanning\":0,\"networks\":[]}";
static bool wifiScanBusy = false;

static String safeHostname(String h) {
  h.trim();
  h.toLowerCase();
  for (unsigned int i = 0; i < h.length(); i++) {
    char c = h[i];
    if (!isalnum((unsigned char)c) && c != '-') h[i] = '-';
  }
  while (h.length() && h[0] == '-') h.remove(0, 1);
  while (h.length() && h[h.length()-1] == '-') h.remove(h.length()-1);
  if (!h.length()) h = "heater-ctrl";
  if (h.length() > 31) h = h.substring(0, 31);
  return h;
}



struct HeaterStatus {
  int mode = -1, machine = -1, run = -1, alt = -1;
  int pump = -1, ign = -1, fan = -1, inT = -1, outT = -1, err = -1;
  int type = -1, seq = -1, aimTemp = -1, aimGear = -1, tempUnit = -1, errPlus = -1;
  float V = NAN, T = NAN, shell = NAN;
  char cfg[80] = "";
  char raw[340] = "";
  unsigned long updatedMs = 0;
  bool valid = false;
};
static HeaterStatus st;
static char lastCmd[96] = "none";

static uint16_t crc16xmodem(const uint8_t* d, size_t n) {
  uint16_t c = 0;
  for (size_t i = 0; i < n; i++) {
    c ^= (uint16_t)d[i] << 8;
    for (int k = 0; k < 8; k++)
      c = (c & 0x8000) ? ((c << 1) ^ 0x1021) & 0xFFFF : (c << 1) & 0xFFFF;
  }
  return c;
}

static void printHex(const uint8_t* p, size_t n) {
  for (size_t i = 0; i < n; i++) {
    if (p[i] < 16) DPRINT('0');
    DPRINT(p[i], HEX);
  }
}

static void hexStr(const uint8_t* p, size_t n, char* out, size_t outSize) {
  size_t k = 0;
  for (size_t i = 0; i < n && k + 2 < outSize; i++) {
    static const char* h = "0123456789ABCDEF";
    out[k++] = h[p[i] >> 4];
    out[k++] = h[p[i] & 15];
  }
  out[k] = 0;
}

static void setLast(String s) {
  s.toCharArray(lastCmd, sizeof(lastCmd));
}

static void sendFrame(const uint8_t* p, int n) {
  uint8_t tmp[32];
  if (n < 6 || n > 24) return;
  memcpy(tmp, p, n);
  uint16_t c = crc16xmodem(tmp, n);
  tmp[n] = c >> 8;
  tmp[n + 1] = c & 0xFF;

  DPRINT("TX ");
  for (int i = 0; i < n + 2; i++) {
    if (tmp[i] < 16) DPRINT('0');
    DPRINT(tmp[i], HEX);
    DPRINT(' ');
  }
  DPRINTLN();

  String s = "TX ";
  for (int i = 0; i < n + 2; i++) {
    if (tmp[i] < 16) s += '0';
    s += String(tmp[i], HEX);
    s += ' ';
  }
  setLast(s);

  bt.write(tmp, n + 2);
  bt.flush();
  delay(120); // heater needs a gap between consecutive UART frames
}

static void appCmd(uint8_t cmd) {
  uint8_t p[6] = {0xAA, 0x00, 0x61, cmd, (uint8_t)random(1, 255), 0x00};
  sendFrame(p, 6);
}

static void shortPara(uint8_t idx, uint8_t a, uint8_t b) {
  uint8_t p[6] = {0xAA, 0x00, 0x66, idx, a, b};
  sendFrame(p, 6);
}

// Keep the heater display clock aligned with the ESP (web/NTP) clock.
static void syncHeaterClock(bool force) {
  time_t now = time(nullptr); struct tm tmnow;
  if (now <= 1700000000 || !localtime_r(&now, &tmnow)) return;
  int day = (tmnow.tm_wday == 0) ? 6 : (tmnow.tm_wday - 1); // Mon=0..Sun=6
  uint8_t dayHour = (uint8_t)(((day & 7) << 5) | (tmnow.tm_hour & 31));
  uint8_t minute = (uint8_t)(tmnow.tm_min & 63);
  if (!force && heaterClockSynced && dayHour == lastClockDayHour && minute == lastClockMin) return;
  shortPara(3, dayHour, minute);
  lastClockDayHour = dayHour; lastClockMin = minute; heaterClockSynced = true;
}

// App manual pump: DB0_DN_MANU_PUMP (0x62), timeout 20..120 s, random, 0.
static void manuPump(uint8_t seconds) {
  if (seconds < 20) seconds = 20;
  if (seconds > 120) seconds = 120;
  uint8_t p[6] = {0xAA, 0x00, 0x62, seconds, (uint8_t)random(1, 255), 0x00};
  sendFrame(p, 6);
}

static bool sendRawHex(String hex) {
  hex.trim();
  hex.replace(" ", "");
  if (!hex.length() || hex.length() % 2 || hex.length() > 48) return false;
  uint8_t p[24];
  int n = hex.length() / 2;
  for (int i = 0; i < n; i++) {
    char c[3] = {hex[2 * i], hex[2 * i + 1], 0};
    p[i] = (uint8_t)strtoul(c, nullptr, 16);
  }
  DPRINT("TX_RAW ");
  printHex(p, n);
  DPRINTLN();
  String s = "TX_RAW ";
  for (int i = 0; i < n; i++) {
    if (p[i] < 16) s += '0';
    s += String(p[i], HEX);
    s += ' ';
  }
  setLast(s);
  bt.write(p, n);
  bt.flush();
  return true;
}

static int16_t le16(const uint8_t* p) { return (int16_t)((p[1] << 8) | p[0]); }

static const char* modeLabel(int m) {
  switch (m) {
    case 0: return lang ? "Start / inicializace" : "Start / initialization";
    case 1: return lang ? "Zapalování" : "Ignition";
    case 2: return lang ? "Konstantní teplota" : "Constant temperature";
    case 3: return lang ? "Manuál" : "Manual";
    case 4: return lang ? "Dohořívání paliva" : "Fuel burn-out";
    case 5: return lang ? "Klidový" : "Standby";
    case 6: return lang ? "Chyba" : "Error";
    case 7: return lang ? "Manuální čerpadlo" : "Manual pump";
    case 8: return lang ? "Větrání" : "Ventilation";
    case 9: return "Start-stop";
    default: return lang ? "Neznámý" : "Unknown";
  }
}

static int hexNibble(char c);

// ===== GSM / SIM800L SMS (GSM-only copy) =====
// ESP32-C3 safe pins: avoid heater UART 6/7, strapping 8/9, USB 18/19.
#define GSM_RX_PIN 4    // ESP RX  <- SIM800L TX
#define GSM_TX_PIN 10   // ESP TX  -> SIM800L RX
#define GSM_RST_PIN 3   // ESP -> SIM800L RST (active LOW pulse, then float)
#define GSM_MAX_CONTACTS 10
#define SMS_LOG_MAX 50
static HardwareSerial gsmSerial(0); // UART0 remapped; heater keeps UART1

struct SmsContact {
  bool en = false;
  String phone = "";
  bool onStart = true;
  bool onStop = true;
  bool onSet = true;
  bool onError = true;
};
static SmsContact smsContacts[GSM_MAX_CONTACTS];
static String smsCmdStart = "start";
static String smsCmdStop = "stop";
static String smsCmdStatus = "status";
static String smsCmdSet = "set";
static String smsCmdDelete = "delete";
static String smsCmdCredit = "credit";
static String smsCmdClear = "restart";
static String smsMsgStart = "Heater start command received.";
static String smsMsgStop  = "Heater stop command received.";
static String smsMsgSet   = "Temperature was set.";
static String smsMsgError = "Heater error.";
static String smsMsgStatus = ""; // empty = auto status report
static String smsMsgDelete = "SIM messages deleted.";
static String smsMsgCredit = "Credit: {credit}";
static String smsMsgClear = "Příkaz pro vymazání chyby odeslán.";
static String smsMsgUnknown = "Commands: {start}, {stop}, {set} <temp>c|f, {status}, {credit}, {delete}";
static String smsCreditCode = "*101*{phone}#";
static String smsCreditMsg = "What is the heater status?";
static uint8_t smsCreditMode = 0; // 0=USSD,1=SMS,2=disabled
static String smsCreditPhone = "";
static String smsCreditReply = "";
static String smsCreditLastPart = "";
static unsigned long smsCreditLastPartMs = 0;
static String lastSmsResult = "";
static unsigned long lastSmsMs = 0;
static String gsmLastResponse = "";
struct SmsLogEntry {
  uint32_t seq = 0;
  uint32_t epoch = 0;
  uint32_t uptimeMs = 0;
  bool allowed = false;
  String from = "";
  String body = "";
};
static SmsLogEntry smsLog[SMS_LOG_MAX];
static uint32_t smsLogSeq = 0;
static int lastErrSent = 0;
struct SmsSetConfirm {
  bool active = false;
  bool broadcast = false;
  String from = "";
  uint8_t requestedUnit = 0;
  int requestedVal = -1;
  unsigned long armMs = 0;
  unsigned long lastQueryMs = 0;
  unsigned long deadlineMs = 0;
};
static SmsSetConfirm smsSetConfirm;
static bool gsmModemReady = false;
static bool gsmUrcBusy = false;
static bool gsmBootDuringWait = false;
static unsigned long gsmBootCount = 0, gsmLastBootMs = 0;
static int smsCharset = -1; // 0=GSM 7-bit, 1=UCS2, -1=unknown
static int gsmAtFail = 0, gsmSimFail = 0;
static unsigned long nextGsmCheck = 0;
static bool smsReplyToUrc(const String& line);
static String gsmSendUssd(const String& code);
static String creditCheckNow(const String& codeOverride = "", const String& phoneOverride = "");
static void handleSmsReceived(const String& from, const String& body);
static void smsLogAdd(const String& from, const String& body, bool allowed);
static void gsmInit();
static String gsmDiagJson();
static String gsmAtDiag(const String& cmd, unsigned long timeout = 1500);
static int gsmNthInt(const String& s, int nth);
static bool gsmRespOk(const String& s);

static String normPhone(String p) {
  p.trim();
  p.replace(" ", ""); p.replace("-", ""); p.replace("(", "");
  p.replace(")", ""); p.replace("/", "");
  if (p.startsWith("+")) p.remove(0, 1);
  else if (p.startsWith("00")) p.remove(0, 2);
  String out;
  for (unsigned int i = 0; i < p.length(); i++) {
    char c = p[i];
    if ((c >= '0' && c <= '9') || c == '*' || c == '#') out += c;
  }
  return out;
}
static String ussdDigits(String p) {
  p.trim();
  if (p.startsWith("+")) p.remove(0, 1);
  else if (p.startsWith("00")) p.remove(0, 2);
  String d;
  for (unsigned int i = 0; i < p.length(); i++) {
    if (p[i] >= '0' && p[i] <= '9') d += p[i];
  }
  return d;
}
static bool isDigitsOnly(const String& s) {
  if (!s.length()) return false;
  for (unsigned int i = 0; i < s.length(); i++) {
    if (s[i] < '0' || s[i] > '9') return false;
  }
  return true;
}
static bool phoneAllowed(const String& p) {
  String n = normPhone(p);
  if (n.length() < 2) return false;
  for (int i = 0; i < GSM_MAX_CONTACTS; i++) {
    if (!smsContacts[i].en) continue;
    String c = normPhone(smsContacts[i].phone);
    if (c.length() < 2) continue;
    if (c == n) return true;
    // tolerate national/international formatting for full phone numbers only
    if (isDigitsOnly(c) && isDigitsOnly(n) && c.length() >= 9 && n.length() >= 9) {
      if (c.substring(c.length() - 9) == n.substring(n.length() - 9)) return true;
    }
  }
  return false;
}
static void utf8AppendCodepoint(String& out, uint16_t cp) {
  if (cp < 0x80) { out += (char)cp; }
  else if (cp < 0x800) {
    out += (char)(0xC0 | (cp >> 6));
    out += (char)(0x80 | (cp & 0x3F));
  } else {
    out += (char)(0xE0 | (cp >> 12));
    out += (char)(0x80 | ((cp >> 6) & 0x3F));
    out += (char)(0x80 | (cp & 0x3F));
  }
}
static bool utf8Next(const String& s, unsigned int& i, uint16_t& cp) {
  if (i >= s.length()) return false;
  uint8_t c = (uint8_t)s[i++];
  if (c < 0x80) { cp = c; return true; }
  if ((c & 0xE0) == 0xC0 && i < s.length()) {
    uint8_t c2 = (uint8_t)s[i++];
    if ((c2 & 0xC0) != 0x80) { cp = '?'; return true; }
    cp = ((uint16_t)(c & 0x1F) << 6) | (uint16_t)(c2 & 0x3F);
    return true;
  }
  if ((c & 0xF0) == 0xE0 && i + 1 < s.length()) {
    uint8_t c2 = (uint8_t)s[i++]; uint8_t c3 = (uint8_t)s[i++];
    if ((c2 & 0xC0) != 0x80 || (c3 & 0xC0) != 0x80) { cp = '?'; return true; }
    cp = ((uint16_t)(c & 0x0F) << 12) | ((uint16_t)(c2 & 0x3F) << 6) | (uint16_t)(c3 & 0x3F);
    return true;
  }
  // skip unsupported 4-byte or bad lead
  if ((c & 0xF8) == 0xF0) { // 4-byte, skip continuation
    unsigned int need = 3;
    while (need-- && i < s.length() && (((uint8_t)s[i] & 0xC0) == 0x80)) i++;
    cp = '?'; return true;
  }
  cp = '?'; return true;
}
static String utf8ToUcs2Hex(const String& s) {
  static const char* H = "0123456789ABCDEF";
  String out; out.reserve(s.length() * 4);
  unsigned int i = 0; uint16_t cp = 0;
  while (utf8Next(s, i, cp)) {
    uint8_t hi = (cp >> 8) & 0xFF;
    uint8_t lo = cp & 0xFF;
    out += H[hi >> 4]; out += H[hi & 0x0F];
    out += H[lo >> 4]; out += H[lo & 0x0F];
  }
  return out;
}
static int hexNib(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  return -1;
}
static bool isUcs2Hex(const String& s) {
  if (s.length() < 4 || (s.length() % 4) != 0) return false;
  for (unsigned int i = 0; i < s.length(); i++) if (hexNib(s[i]) < 0) return false;
  return true;
}
static bool looksUcs2Latin(const String& s) {
  if (!isUcs2Hex(s)) return false;
  for (unsigned int i = 0; i + 3 < s.length(); i += 4) {
    int hi = (hexNib(s[i]) << 4) | hexNib(s[i+1]);
    if (hi > 1) return false; // not ASCII/Latin-1 UCS2 (e.g. plain "7700" sender)
  }
  return true;
}
static String ucs2HexToUtf8(const String& s) {
  String in = s; in.trim();
  // sometimes modem gives quoted hex
  if (in.startsWith("\"") && in.endsWith("\"") && in.length() > 1) in = in.substring(1, in.length()-1);
  if (!looksUcs2Latin(in)) return s; // not UCS2 Latin hex, return as-is
  String out; out.reserve(in.length() / 2);
  for (unsigned int i = 0; i + 3 < in.length(); i += 4) {
    int h1 = hexNib(in[i]); int h2 = hexNib(in[i+1]); int h3 = hexNib(in[i+2]); int h4 = hexNib(in[i+3]);
    if (h1 < 0 || h2 < 0 || h3 < 0 || h4 < 0) { out += '?'; continue; }
    uint16_t cp = (uint16_t)((h1 << 12) | (h2 << 8) | (h3 << 4) | h4);
    utf8AppendCodepoint(out, cp);
  }
  return out;
}
static String smsJsonEsc(String s) {
  s.replace("\\", "\\\\"); s.replace("\"", "\\\"");
  s.replace("\r", " "); s.replace("\n", " ");
  return s;
}
static String smsLogPack(const SmsLogEntry& e) {
  return String(e.seq) + "|" + String(e.epoch) + "|" + String(e.uptimeMs) + "|" +
         (e.allowed ? "1" : "0") + "|" + e.from + "|" + e.body;
}
static bool smsLogUnpack(const String& rec, SmsLogEntry& e) {
  int p[5], pos = 0;
  for (int i = 0; i < 5; i++) {
    int q = rec.indexOf('|', pos);
    if (q < 0) return false;
    p[i] = q;
    pos = q + 1;
  }
  e.seq = (uint32_t)rec.substring(0, p[0]).toInt();
  e.epoch = (uint32_t)rec.substring(p[0] + 1, p[1]).toInt();
  e.uptimeMs = (uint32_t)rec.substring(p[1] + 1, p[2]).toInt();
  e.allowed = rec.substring(p[2] + 1, p[3]) == "1";
  e.from = rec.substring(p[3] + 1, p[4]);
  e.body = rec.substring(p[4] + 1);
  return e.seq != 0;
}
static void loadSmsLog() {
  smsLogSeq = prefs.getUInt("smsLogSeq", 0);
  for (int i = 0; i < SMS_LOG_MAX; i++) {
    String rec = prefs.getString(("smsLog" + String(i)).c_str(), "");
    if (rec.length() && smsLogUnpack(rec, smsLog[i])) {
      if (smsLog[i].seq > smsLogSeq) smsLogSeq = smsLog[i].seq;
    } else {
      smsLog[i] = SmsLogEntry();
    }
  }
}
static void smsLogAdd(const String& from, const String& body, bool allowed) {
  if (!body.length()) return;
  SmsLogEntry e;
  e.seq = ++smsLogSeq;
  time_t now = time(nullptr);
  e.epoch = (now > 1700000000) ? (uint32_t)now : 0;
  e.uptimeMs = millis();
  e.allowed = allowed;
  e.from = from;
  if (e.from.length() > 24) e.from = e.from.substring(0, 24);
  e.body = body;
  if (e.body.length() > 160) e.body = e.body.substring(0, 160);
  int idx = (int)(e.seq % SMS_LOG_MAX);
  smsLog[idx] = e;
  prefs.putUInt("smsLogSeq", e.seq);
  prefs.putString(("smsLog" + String(idx)).c_str(), smsLogPack(e));
  // Keep SIM memory from filling up (log holds last 50).
  if ((e.seq % SMS_LOG_MAX) == 0) {
    // Deferred to gsmPoll/gsm handlers; call here only if available later.
    // gsmSendAt("AT+CMGD=1,4");
  }
}
static void smsLogClear() {
  smsLogSeq = 0;
  prefs.remove("smsLogSeq");
  for (int i = 0; i < SMS_LOG_MAX; i++) {
    smsLog[i] = SmsLogEntry();
    prefs.remove(("smsLog" + String(i)).c_str());
  }
}
static String smsLogJson() {
  int idx[SMS_LOG_MAX], n = 0;
  for (int i = 0; i < SMS_LOG_MAX; i++) if (smsLog[i].seq) idx[n++] = i;
  for (int i = 1; i < n; i++) {
    int v = idx[i], j = i - 1;
    while (j >= 0 && smsLog[idx[j]].seq > smsLog[v].seq) { idx[j + 1] = idx[j]; j--; }
    idx[j + 1] = v;
  }
  String out = "[";
  for (int k = n - 1; k >= 0; k--) {
    const SmsLogEntry& e = smsLog[idx[k]];
    if (k != n - 1) out += ',';
    out += "{\"seq\":"; out += e.seq;
    out += ",\"ts\":"; out += e.epoch;
    out += ",\"uptime\":"; out += e.uptimeMs;
    out += ",\"allowed\":"; out += e.allowed ? 1 : 0;
    out += ",\"from\":\""; out += smsJsonEsc(e.from);
    out += "\",\"text\":\""; out += smsJsonEsc(e.body);
    out += "\"}";
  }
  out += ']';
  return out;
}
static void loadSmsSettings() {
  for (int i = 0; i < GSM_MAX_CONTACTS; i++) {
    String k = String(i);
    smsContacts[i].phone = prefs.getString(("smsPhone" + k).c_str(), "");
    smsContacts[i].en = prefs.getUChar(("smsEn" + k).c_str(), 0) ? true : false;
    smsContacts[i].onStart = prefs.getUChar(("smsStart" + k).c_str(), 1) ? true : false;
    smsContacts[i].onStop  = prefs.getUChar(("smsStop" + k).c_str(), 1) ? true : false;
    smsContacts[i].onSet   = prefs.getUChar(("smsSet" + k).c_str(), 1) ? true : false;
    smsContacts[i].onError = prefs.getUChar(("smsError" + k).c_str(), 1) ? true : false;
  }
  String v;
  v = prefs.getString("smsCmdStart", ""); if (v.length()) smsCmdStart = v;
  v = prefs.getString("smsCmdStop", ""); if (v.length()) smsCmdStop = v;
  v = prefs.getString("smsCmdStatus", ""); if (v.length()) smsCmdStatus = v;
  v = prefs.getString("smsCmdSet", ""); if (v.length()) smsCmdSet = v;
  v = prefs.getString("smsCmdDelete", ""); if (v.length()) smsCmdDelete = v;
  v = prefs.getString("smsCmdCredit", ""); if (v.length()) smsCmdCredit = v;
  v = prefs.getString("smsCmdClear", ""); if (v.length()) smsCmdClear = v;
  v = prefs.getString("smsMsgStart", ""); if (v.length()) smsMsgStart = v;
  v = prefs.getString("smsMsgStop",  ""); if (v.length()) smsMsgStop  = v;
  v = prefs.getString("smsMsgSet",   ""); if (v.length()) smsMsgSet   = v;
  v = prefs.getString("smsMsgError", ""); if (v.length()) smsMsgError = v;
  v = prefs.getString("smsMsgStatus", ""); smsMsgStatus = v;
  v = prefs.getString("smsMsgDelete", ""); if (v.length()) smsMsgDelete = v;
  v = prefs.getString("smsMsgCredit", ""); if (v.length()) smsMsgCredit = v;
  v = prefs.getString("smsMsgClear", ""); if (v.length()) smsMsgClear = v;
  v = prefs.getString("smsMsgUnknown", ""); if (v.length()) smsMsgUnknown = v;
  v = prefs.getString("smsCreditCode", ""); if (v.length()) smsCreditCode = v;
  if (smsCreditCode == "*101#") smsCreditCode = "*101*{phone}#";
  v = prefs.getString("smsCreditMsg", "");
  if (!v.length()) v = prefs.getString("smsPreset", ""); // migrate old preset
  if (v.length()) smsCreditMsg = v;
  smsCreditMode = prefs.getUChar("smsCreditMode", 0);
  if (smsCreditMode > 2) smsCreditMode = 0;
  v = prefs.getString("smsCreditPhone", ""); smsCreditPhone = v;
  v = prefs.getString("smsCreditReply", ""); smsCreditReply = v;
}
static void saveSmsSettings() {
  for (int i = 0; i < GSM_MAX_CONTACTS; i++) {
    String k = String(i);
    prefs.putString(("smsPhone" + k).c_str(), smsContacts[i].phone);
    prefs.putUChar(("smsEn" + k).c_str(), smsContacts[i].en ? 1 : 0);
    prefs.putUChar(("smsStart" + k).c_str(), smsContacts[i].onStart ? 1 : 0);
    prefs.putUChar(("smsStop" + k).c_str(), smsContacts[i].onStop ? 1 : 0);
    prefs.putUChar(("smsSet" + k).c_str(), smsContacts[i].onSet ? 1 : 0);
    prefs.putUChar(("smsError" + k).c_str(), smsContacts[i].onError ? 1 : 0);
  }
  prefs.putString("smsCmdStart", smsCmdStart);
  prefs.putString("smsCmdStop", smsCmdStop);
  prefs.putString("smsCmdStatus", smsCmdStatus);
  prefs.putString("smsCmdSet", smsCmdSet);
  prefs.putString("smsCmdDelete", smsCmdDelete);
  prefs.putString("smsCmdCredit", smsCmdCredit);
  prefs.putString("smsCmdClear", smsCmdClear);
  prefs.putString("smsMsgStart", smsMsgStart);
  prefs.putString("smsMsgStop",  smsMsgStop);
  prefs.putString("smsMsgSet",   smsMsgSet);
  prefs.putString("smsMsgError", smsMsgError);
  prefs.putString("smsMsgStatus", smsMsgStatus);
  prefs.putString("smsMsgDelete", smsMsgDelete);
  prefs.putString("smsMsgCredit", smsMsgCredit);
  prefs.putString("smsMsgClear", smsMsgClear);
  prefs.putString("smsMsgUnknown", smsMsgUnknown);
  prefs.putString("smsCreditCode", smsCreditCode);
  prefs.putString("smsCreditMsg", smsCreditMsg);
  prefs.putUChar("smsCreditMode", smsCreditMode);
  prefs.putString("smsCreditPhone", smsCreditPhone);
  prefs.putString("smsCreditReply", smsCreditReply);
}
static String gsmTrace[48];
static int gsmTraceIdx = 0;
static void gsmTraceAdd(const String& s) {
  gsmTrace[gsmTraceIdx] = s;
  gsmTraceIdx = (gsmTraceIdx + 1) % 48;
}
static void gsmNoteBootUrc(const String& line) {
  // SIM800L emits Call Ready / SMS Ready only after boot or reset.
  if (line == "Call Ready" || line == "SMS Ready") {
    gsmModemReady = false;
    smsCharset = -1;
    gsmBootDuringWait = true;
  }
  if (line == "SMS Ready") { // once per boot, after SIM initialisation
    gsmBootCount++;
    gsmLastBootMs = millis();
    nextGsmCheck = millis() + 8000; // let the modem finish booting before AT setup
    gsmTraceAdd("BOOT " + line);
  }
}
static String smsToGsm7(const String& s) {
  // Transliterate Czech/Slovak diacritics so every outgoing SMS stays in GSM 7-bit,
  // which all SIM cards and operators accept (UCS2 is rejected by some networks).
  static const struct { const char* from; const char* to; } map[] = {
    {"\303\241","a"},{"\303\201","A"},{"\303\215","c"},{"\303\204","C"},
    {"\304\257","d"},{"\304\256","D"},{"\303\251","e"},{"\303\211","E"},
    {"\304\233","e"},{"\304\232","E"},{"\303\255","i"},{"\303\215","I"},
    {"\305\210","n"},{"\305\207","N"},{"\303\263","o"},{"\303\223","O"},
    {"\303\230","r"},{"\305\230","R"},
    {"\305\241","s"},{"\305\240","S"},{"\305\245","t"},{"\305\244","T"},
    {"\303\272","u"},{"\303\232","U"},{"\305\257","u"},{"\305\256","U"},
    {"\303\275","y"},{"\303\235","Y"},{"\305\276","z"},{"\305\275","Z"},
    {"\302\260",""},{"\342\202\254","-"},{"\342\202\235","-"},{"\342\200\236","\""},{"\342\200\234","\""},{"\342\200\235","\""}
  };
  String out = s;
  for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) out.replace(map[i].from, map[i].to);
  for (unsigned int i = 0; i < out.length(); i++) {
    if ((uint8_t)out[i] >= 0x80) out.setCharAt(i, '?');
  }
  return out;
}
static void gsmSendAt(const String& cmd) {
  gsmSerial.print(cmd); gsmSerial.print("\r\n");
  gsmTraceAdd("TX " + cmd);
  DPRINTF("GSM TX %s\n", cmd.c_str());
}
static bool gsmWaitFor(const String& expect, unsigned long timeout) {
  gsmLastResponse = "";
  if (expect != "__drain__") gsmBootDuringWait = false;
  unsigned long end = millis() + timeout;
  String line;
  while (millis() < end) {
    while (gsmSerial.available()) {
      char c = (char)gsmSerial.read();
      if (expect == ">" && c == '>') { gsmTraceAdd("RX >"); DPRINTLN("GSM RX >"); return true; }
      if (c == '\r') continue;
      if (c == '\n') {
        line.trim();
        if (line.length()) {
          gsmTraceAdd("RX " + line);
          DPRINTF("GSM RX %s\n", line.c_str());
          gsmLastResponse = line;
          gsmNoteBootUrc(line);
          smsReplyToUrc(line);
        }
        if (line.indexOf("ERROR") >= 0) return false;
        if (line == expect) return true;
        line = "";
      } else if (line.length() < 160) {
        line += c;
      }
    }
    if (gsmBootDuringWait) { gsmTraceAdd("ABORT modem reboot"); return false; }
    delay(5);
  }
  gsmTraceAdd("TIMEOUT waiting " + expect);
  return false;
}
static bool gsmSendAtWait(const String& cmd, const String& expect, unsigned long timeout) {
  gsmSendAt(cmd);
  return gsmWaitFor(expect, timeout);
}
static void gsmFlushOk(unsigned long timeout = 1500) {
  gsmWaitFor("OK", timeout); // discard trailing OK/ERROR of the previous AT command
}
static bool gsmSetSmsTextMode(bool unicode) {
  (void)unicode; // outgoing SMS always uses GSM 7-bit for maximum SIM compatibility
  if (gsmModemReady && smsCharset == 0) return true;
  gsmSendAtWait("ATE0", "OK", 1000); // disable echo so reply text cannot be mistaken for AT response
  bool ok = gsmSendAtWait("AT+CMGF=1", "OK", 2000);
  if (ok) {
    gsmSendAtWait("AT+CSCS=\"GSM\"", "OK", 2000);
    gsmSendAtWait("AT+CSMP=17,167,0,0", "OK", 2000); // GSM 7-bit
    smsCharset = 0;
    gsmModemReady = true;
  }
  return ok;
}
static bool smsSendBusy = false;
static String smsQueuedTo = "", smsQueuedText = "";
static unsigned long lastSmsTxMs = 0, smsNextTxMs = 0;
static int smsRetryLeft = 0;
static String smsRetryTo = "", smsRetryText = "";
static unsigned long smsRetryAt = 0;
static bool gsmSendSmsNow(const String& to, const String& text) {
  if (!to.length()) return false;
  // SIM800L draws high current during TX bursts; space consecutive submissions.
  if (lastSmsTxMs) {
    unsigned long since = millis() - lastSmsTxMs;
    if (since < 5000) delay(5000 - since);
  }
  lastSmsTxMs = millis();
  // After a modem reboot, wait until it is registered before submitting SMS.
  if (gsmLastBootMs && millis() - gsmLastBootMs < 60000) {
    for (int i = 0; i < 12; i++) {
      String cr = gsmAtDiag("AT+CREG?", 1200);
      int p = cr.indexOf("+CREG:");
      int reg = (p >= 0) ? gsmNthInt(cr.substring(p + 6), 1) : -1;
      if (reg == 1 || reg == 5) break;
      delay(1500);
    }
  }
  unsigned long bootBefore = gsmBootCount;
  String toSend = to;
  toSend.replace("+", ""); // GSM charset accepts digits; leading + can stall CMGS
  String body = smsToGsm7(text);
  bool unicode = false;

  gsmSetSmsTextMode(unicode);
  gsmLastResponse = "";
  // Drain any pending URC/old response so the CMGS prompt is not missed.
  gsmWaitFor("__drain__", 120);
  gsmTraceAdd(String("TX AT+CMGS=\"") + toSend + "\" (to=" + to + ",unicode=" + (unicode?1:0) + ")");
  gsmSerial.print("AT+CMGS=\""); gsmSerial.print(toSend); gsmSerial.print("\"\r\n");
  if (!gsmWaitFor(">", 5000)) {
    lastSmsMs = millis();
    lastSmsResult = "CMGS_TIMEOUT";
    DPRINTLN("GSM CMGS prompt timeout");
    gsmSetSmsTextMode(false);
    return false;
  }
  gsmTraceAdd("TX BODY len=" + String(body.length()) + " subj='" + body.substring(0, 24) + "'");
  gsmSerial.print(body);
  gsmSerial.write(26);
  gsmTraceAdd("TX CTRL_Z");
  bool ok = gsmWaitFor("OK", 15000);
  lastSmsMs = millis();
  if (!ok && gsmBootCount > bootBefore && smsRetryLeft < 2) {
    // Modem rebooted before +CMGS completed: SMS was not delivered, retry once recovered.
    smsRetryTo = to; smsRetryText = text;
    smsRetryLeft = 2;
    smsRetryAt = millis() + 8000;
    gsmTraceAdd("TX SCHEDULED RETRY");
  }
  if (ok) lastSmsResult = unicode ? "OK_UCS2" : "OK";
  else {
    lastSmsResult = "FAIL";
    if (gsmLastResponse.length()) { lastSmsResult += ": "; lastSmsResult += gsmLastResponse; }
  }
  DPRINTF("GSM SMS to %s: %s (%s)\n", to.c_str(), text.c_str(), lastSmsResult.c_str());
  // Return to GSM mode for normal incoming SMS handling.
  gsmSetSmsTextMode(false);
  return ok;
}
static bool gsmSendSms(const String& to, const String& text) {
  if (smsSendBusy || (smsQueuedText.length() && millis() < smsNextTxMs)) {
    smsQueuedTo = to; smsQueuedText = text;
    return true;
  }
  smsSendBusy = true;
  bool ok = gsmSendSmsNow(to, text);
  smsSendBusy = false;
  smsNextTxMs = millis() + 5000;
  return ok;
}
static void gsmSendQueued() {
  if (smsSendBusy || !smsQueuedText.length() || millis() < smsNextTxMs) return;
  String qTo = smsQueuedTo, qText = smsQueuedText;
  smsQueuedTo = ""; smsQueuedText = "";
  gsmSendSms(qTo, qText);
}
static void gsmRunRetry() {
  if (!smsRetryLeft || smsSendBusy || millis() < smsRetryAt) return;
  String to = smsRetryTo, text = smsRetryText;
  if (--smsRetryLeft <= 0) { smsRetryTo = ""; smsRetryText = ""; }
  smsSendBusy = true;
  gsmSendSmsNow(to, text);
  smsSendBusy = false;
  smsNextTxMs = millis() + 5000;
}
static String smsNum1(float v) {
  if (isnan(v)) return String("--");
  char b[16]; snprintf(b, sizeof(b), "%.1f", v); return String(b);
}
static String smsIval(int v) {
  if (v == -32768 || v <= -1000) return String("--");
  return String(v);
}
static void smsErrNameParts(int bit, int plus, String& code, String& name) {
  switch (bit) {
    case 1:   code = "E-01";    name = lang ? "Podpětí" : "Undervoltage"; break;
    case 2:   code = "E-02";    name = lang ? "Přepětí" : "Overvoltage"; break;
    case 4:   code = plus == 2 ? "E-03-2" : "E-03-1";
              name = plus == 2 ? (lang ? "Žhavicí svíčka odchylka" : "Glow plug drift")
                               : (lang ? "Žhavicí svíčka přerušení/zkrat" : "Glow plug open/short"); break;
    case 8:   code = plus == 2 ? "E-04-2" : "E-04-1";
              name = plus == 2 ? (lang ? "Čerpadlo zablokováno" : "Fuel pump blocked")
                               : (lang ? "Čerpadlo porucha" : "Fuel pump fault"); break;
    case 16:  code = "E-05";    name = lang ? "Přehřátí" : "Overheating"; break;
    case 32:  code = plus == 1 ? "E-06-1" : plus == 2 ? "E-06-2" : plus == 3 ? "E-06-3" : "E-06";
              name = plus == 1 ? (lang ? "Nízké otáčky ventilátoru" : "Fan speed low")
                   : plus == 2 ? (lang ? "Zastavení ventilátoru" : "Fan stall")
                   : plus == 3 ? (lang ? "Porucha ventilátoru" : "Fan fault")
                               : (lang ? "Porucha ventilátoru" : "Fan fault"); break;
    case 64:  code = plus == 2 ? "E-07-2" : "E-07-1";
              name = plus == 2 ? (lang ? "Porucha LCD" : "LCD fault")
                               : (lang ? "Chyba LCD komunikace" : "LCD comm error"); break;
    case 128: code = "E-08";    name = lang ? "Nezapálení / vyhasnutí" : "No ignition / flame-out"; break;
    case 256: code = "E-09";    name = lang ? "Porucha čidla teploty" : "Temp sensor fault"; break;
    case 512: code = plus == 2 ? "E-10-2" : "E-10-1";
              name = plus == 2 ? (lang ? "CO alarm 10 ppm" : "CO alarm 10 ppm")
                               : (lang ? "CO alarm 40 ppm" : "CO alarm 40 ppm"); break;
    default:  code = "E-??";    name = lang ? "Neznámá chyba" : "Unknown error"; break;
  }
}
static String smsErrName(int err) {
  if (!err) return lang ? "Bez chyby" : "No error";
  static const int bits[] = {1, 2, 4, 8, 16, 32, 64, 128, 256, 512};
  String out;
  for (int i = 0; i < 10; i++) {
    if (!(err & bits[i])) continue;
    String code, name; smsErrNameParts(bits[i], st.errPlus, code, name);
    if (out.length()) out += ", ";
    out += name;
  }
  return out.length() ? out : (lang ? "Neznámá chyba" : "Unknown error");
}
static String smsErrorInfo(int err, int plus) {
  if (!err) return lang ? "Bez chyby" : "No error";
  static const int bits[] = {1, 2, 4, 8, 16, 32, 64, 128, 256, 512};
  String out;
  for (int i = 0; i < 10; i++) {
    int bit = bits[i];
    if (!(err & bit)) continue;
    String code, name;
    smsErrNameParts(bit, plus, code, name);
    if (out.length()) out += ", ";
    out += code; out += " "; out += name;
  }
  out += " (raw "; out += err; out += ")";
  return out;
}
static String smsStateText() {
  bool on = st.valid && (st.mode == 1 || st.mode == 2 || st.mode == 3 || st.mode == 4 || st.mode == 7 || st.mode == 8 || st.mode == 9);
  if (lang) return on ? "zapnuto" : "vypnuto";
  return on ? "ON" : "OFF";
}
static String smsTpl(String t) {
  // Refresh credit on demand when a reply template asks for {credit}.
  if (smsCreditMode == 0 && t.indexOf("{credit}") >= 0) {
    String code = smsCreditCode;
    String phone = smsCreditPhone.length() ? smsCreditPhone : "";
    if (!phone.length()) {
      for (int i = 0; i < GSM_MAX_CONTACTS; i++) {
        if (smsContacts[i].en && smsContacts[i].phone.length()) { phone = smsContacts[i].phone; break; }
      }
    }
    code.replace("{phone}", ussdDigits(phone));
    gsmSendUssd(code);
  }
  t.replace("{start}", smsCmdStart);
  t.replace("{stop}", smsCmdStop);
  t.replace("{status}", smsCmdStatus);
  t.replace("{set}", smsCmdSet);
  t.replace("{delete}", smsCmdDelete);
  String unit = (st.tempUnit == 1) ? "F" : "C";
  t.replace("{ambientTemp}", smsNum1(st.T));
  t.replace("{coreTemp}", smsNum1(st.T));
  t.replace("{ambient}", smsNum1(st.T));
  t.replace("{heaterTemp}", smsNum1(st.shell));
  t.replace("{shellTemp}", smsNum1(st.shell));
  t.replace("{shell}", smsNum1(st.shell));
  t.replace("{intakeTemp}", smsIval(st.inT));
  t.replace("{inletTemp}", smsIval(st.inT));
  t.replace("{inTemp}", smsIval(st.inT));
  t.replace("{outletTemp}", smsIval(st.outT));
  t.replace("{exhaustTemp}", smsIval(st.outT));
  t.replace("{outTemp}", smsIval(st.outT));
  t.replace("{setTemp}", smsIval(st.aimTemp));
  t.replace("{targetTemp}", smsIval(st.aimTemp));
  t.replace("{aimTemp}", smsIval(st.aimTemp));
  t.replace("{tempUnit}", unit);
  t.replace("{unit}", unit);
  t.replace("{voltage}", smsNum1(st.V));
  t.replace("{mode}", String(st.mode));
  t.replace("{errName}", smsErrName(st.err));
  t.replace("{errCode}", String(st.err));
  t.replace("{state}", smsStateText());
  t.replace("{creditCode}", smsCreditCode);
  t.replace("{creditMsg}", smsCreditMsg);
  bool unicodeReply = false;
  for (unsigned int i = 0; i < t.length(); i++) { if ((uint8_t)t[i] >= 0x80) { unicodeReply = true; break; } }
  int limit = unicodeReply ? 70 : 160;
  int room = limit - ((int)t.length() - 8); // "{credit}" is 8 chars
  if (room < 0) room = 0;
  String credit = smsCreditReply;
  if ((int)credit.length() > room) credit = (room > 3) ? (credit.substring(0, room - 3) + "...") : credit.substring(0, room);
  t.replace("{credit}", credit);
  return t;
}
static String smsReplyWithExtra(String msg, const String& extra, const String& token) {
  msg = smsTpl(msg);
  if (extra.length()) {
    if (msg.indexOf(token) >= 0) msg.replace(token, extra);
    else if (msg.indexOf("{extra}") >= 0) msg.replace("{extra}", extra);
    else { msg += " "; msg += extra; }
  } else {
    msg.replace(token, "");
    msg.replace("{extra}", "");
    msg.trim();
  }
  return msg;
}
static void smsNotify(const String& kind, const String& extra = "") {
  String msg = kind == "start" ? smsTpl(smsMsgStart)
              : kind == "stop" ? smsTpl(smsMsgStop)
              : kind == "set" ? smsReplyWithExtra(smsMsgSet, extra, "{result}")
              : smsReplyWithExtra(smsMsgError, extra, "{error}");
  for (int i = 0; i < GSM_MAX_CONTACTS; i++) {
    if (!smsContacts[i].en || !smsContacts[i].phone.length()) continue;
    bool ok = (kind == "start" && smsContacts[i].onStart) ||
              (kind == "stop"  && smsContacts[i].onStop)  ||
              (kind == "set"   && smsContacts[i].onSet)   ||
              (kind == "error" && smsContacts[i].onError);
    if (ok) gsmSendSms(smsContacts[i].phone, msg);
  }
}

static void smsSendSetReply(const String& from, bool broadcast, const String& extra) {
  String msg = smsReplyWithExtra(smsMsgSet, extra, "{result}");
  if (broadcast) {
    for (int i = 0; i < GSM_MAX_CONTACTS; i++) {
      if (smsContacts[i].en && smsContacts[i].onSet && smsContacts[i].phone.length()) {
        gsmSendSms(smsContacts[i].phone, msg);
      }
    }
  } else if (from.length()) {
    gsmSendSms(from, msg);
  }
}
static void startSmsSetConfirmation(const String& from, bool broadcast, uint8_t unit, int val) {
  smsSetConfirm.active = true;
  smsSetConfirm.broadcast = broadcast;
  smsSetConfirm.from = from;
  smsSetConfirm.requestedUnit = unit;
  smsSetConfirm.requestedVal = val;
  smsSetConfirm.armMs = millis();
  smsSetConfirm.lastQueryMs = 0;
  smsSetConfirm.deadlineMs = millis() + 7000;
}
static void printStatus(const uint8_t* b, size_t n) {
  int j = -1;
  for (size_t i = 0; i + 1 < n; i++) if (b[i] == 0xAA && b[i + 1] == 0x09) { j = i; break; }

  if (j < 0) return;
  int f = -1;
  for (size_t i = j; i < n; i++) if (b[i] == 0xF2) { f = i + 1; break; }
  if (f < 0 || (int)n < f + 23) return;
  const uint8_t* d = b + f;

  int mode = d[0] & 0x0F;
  float volt = le16(d + 2) / 10.0;
  uint16_t alt = le16(d + 4);
  float temp = le16(d + 6) / 10.0;
  float shell = le16(d + 8) / 10.0;
  int pump = le16(d + 10);
  int ign = le16(d + 12);
  int fan = le16(d + 14);
  int inT = le16(d + 16), outT = le16(d + 18), err = le16(d + 20);
  int typeId = d[22];

  int cfgStart = f + 23;
  int cfgEnd = (int)n - 2;
  int cfgLen = cfgEnd - cfgStart;
  if (cfgLen < 0) cfgLen = 0;

  st.mode = mode;
  st.machine = d[0];
  st.run = d[1];
  st.V = volt;
  st.alt = alt;
  st.T = temp;
  st.shell = shell;
  st.pump = pump;
  st.ign = ign;
  st.fan = fan;
  st.inT = inT;
  st.outT = outT;
  st.err = err;
  st.type = typeId;
  if ((int)n >= f + 36) {
    st.aimGear = d[32];
    st.aimTemp = d[33];
    st.tempUnit = (d[1] >> 4) & 1;  // deviceRuningStatus bit 4: 0=°C, 1=°F
  } else {
    st.aimGear = -1; st.aimTemp = -1; st.tempUnit = -1;
  }
  st.errPlus = ((int)n >= f + 29) ? (d[28] & 3) : -1;
  hexStr(b + cfgStart, cfgLen, st.cfg, sizeof(st.cfg));
  hexStr(b + j, n - j, st.raw, sizeof(st.raw));
  if (strlen(st.raw) >= 8) st.seq = (hexNibble(st.raw[6]) << 4) | hexNibble(st.raw[7]);
  st.updatedMs = millis();
  st.valid = true;
  if (st.err != 0 && st.err != lastErrSent) {
    lastErrSent = st.err;
    smsNotify("error", smsErrorInfo(st.err, st.errPlus));
  }
  if (st.err == 0) lastErrSent = 0;

  DPRINTF("STATUS mode=%d machine=%u run=%u V=%.1f alt=%u T=%.1f shell=%.1f pump=%d ign=%d fan=%d in=%d out=%d err=%d type=%d aim=%d gear=%d unit=%d cfg=%s raw=%s\n",
                mode, d[0], d[1], volt, alt, temp, shell, pump, ign, fan, inT, outT, err, typeId,
                st.aimTemp, st.aimGear, st.tempUnit, st.cfg, st.raw);
}

static int hexNibble(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

static void handleLine(String line) {
  line.trim();
  if (!line.length()) return;
  char c = line[0];
  if (c == 'd') { dbg = !dbg; if (dbg) DPRINTLN("DEBUG_ON"); return; }
  if (c == 'n') appCmd(0x01);
  else if (c == 'F') appCmd(0x02);
  else if (c == 'b') appCmd(0x09);
  else if (c == 'p') manuPump(20);
  else if (c == 'P') appCmd(0x02);
  else if (c == 's') { uint8_t p[6] = {0xAA,0,0x65,0x02,0x0A,0}; sendFrame(p,6); }
  else if (c == 'a') shortPara(0,0,0);
  else if (c == 'm') shortPara(0,0,1);
  else if (c == 'q') shortPara(0,0,2);
  else if (c == 'B') sendRawHex(line.substring(1));
  else if (c == 'h') DPRINTF("HEAP %u up=%lu\n", ESP.getFreeHeap(), millis());
  else if (c == 'g') DPRINTF("GSM_DIAG %s\n", gsmDiagJson().c_str());
  else { DPRINT("CMD? "); DPRINTLN(line); }
}

static const char* statusJson() {
  static char buf[3600];
  long ago = st.valid ? (long)((millis() - st.updatedMs) / 1000) : -1;
  String ip = (WiFi.status() == WL_CONNECTED) ? WiFi.localIP().toString() : String("0.0.0.0");
  String ssid = staSsid, host = hostname;
  ssid.replace('"', ' '); ssid.replace('\\', ' ');
  host.replace('"', ' '); host.replace('\\', ' ');
  char timebuf[32] = ""; char timebuf12[32] = ""; time_t now = time(nullptr); struct tm tmnow; 
  int dayIdx = -1;
  if (now > 1700000000 && localtime_r(&now, &tmnow)) {
    strftime(timebuf, sizeof(timebuf), "%d.%m.%Y %H:%M:%S", &tmnow);
    strftime(timebuf12, sizeof(timebuf12), "%d.%m.%Y %I:%M:%S %p", &tmnow);
    dayIdx = (tmnow.tm_wday + 6) % 7; // 0=Mon..6=Sun
  }
  int effTz = tzAuto ? (localtime_r(&now, &tmnow) && tmnow.tm_isdst ? 2 : 1) : (int)tzOffsetHours;
  String ntpEsc = ntpServer; ntpEsc.replace('"',' '); ntpEsc.replace('\\',' ');
  String mqHostEsc=mqttHost; mqHostEsc.replace('"',' '); mqHostEsc.replace('\\',' ');
  String mqUserEsc=mqttUser; mqUserEsc.replace('"',' '); mqUserEsc.replace('\\',' ');
  String mqTopicEsc=mqttTopic; mqTopicEsc.replace('"',' '); mqTopicEsc.replace('\\',' ');
  String timers="[";
  for(int i=0;i<7;i++){
    if(i) timers+=",";
    timers += "{\"en\":" + String(dayTimers[i].enabled) + ",\"slots\":[";
    for(int si=0;si<7;si++){
      if(si) timers+=",";
      char tb[96]; snprintf(tb,sizeof(tb),"{\"en\":%u,\"t\":\"%02u:%02u\",\"temp\":%u%s}", dayTimers[i].slot[si].en, dayTimers[i].slot[si].h, dayTimers[i].slot[si].m, dayTimers[i].slot[si].temp, (si==0 ? ",\"act\":\"start\"" : (si==6 ? ",\"act\":\"off\"" : "")));
      timers += tb;
    }
    timers += "]}";
  }
  timers+="]";
  int rssi = (WiFi.status() == WL_CONNECTED) ? (int)WiFi.RSSI() : 0;
  snprintf(buf, sizeof(buf),
    "{\"mode\":%d,\"mode_label\":\"%s\",\"machine\":%d,\"run\":%d,"
    "\"V\":%.1f,\"T\":%.1f,\"shell\":%.1f,\"alt\":%d,"
    "\"pump\":%d,\"ign\":%d,\"fan\":%d,\"in\":%d,\"out\":%d,"
    "\"err\":%d,\"err_plus\":%d,\"type\":%d,\"seq\":%d,\"aim_temp\":%d,\"aim_gear\":%d,\"temp_unit\":%d,"
    "\"cfg\":\"%s\",\"raw\":\"%s\","
    "\"ago\":%ld,\"lang\":%d,\"wifi\":%d,\"sta_conn\":%d,\"sta_ip\":\"%s\",\"sta_ssid\":\"%s\","
    "\"host\":\"%s\",\"ip_mode\":%d,\"ip_cfg\":\"%s\",\"gw\":\"%s\",\"mask\":\"%s\",\"dns\":\"%s\","
    "\"ssid\":\"%s\",\"ip\":\"192.168.4.1\",\"rssi\":%d,\"time\":\"%s\",\"timeFmt\":%d,\"time12\":\"%s\",\"dayIdx\":%d,\"tz\":%d,\"tzAuto\":%d,\"ntp\":\"%s\",\"timers\":%s,"
    "\"mqen\":%d,\"mqctrl\":%d,\"mqhost\":\"%s\",\"mqport\":%u,\"mquser\":\"%s\",\"mqtopic\":\"%s\",\"mqconn\":%d,"
    "\"temp_diff\":%u,\"temp_diff_unit\":%u,"
    "\"up\":%lu,\"lastTimer\":\"%s\",\"maxLoop\":%lu,\"lastCmd\":\"%s\",\"lastMqttCmd\":\"%s\"}",
    st.mode, modeLabel(st.mode), st.machine, st.run,
    isnan(st.V) ? 0.0f : st.V, isnan(st.T) ? 0.0f : st.T, isnan(st.shell) ? 0.0f : st.shell,
    st.alt, st.pump, st.ign, st.fan, st.inT, st.outT, st.err, st.errPlus, st.type, st.seq,
    st.aimTemp, st.aimGear, st.tempUnit,
    st.cfg, st.raw, ago, lang, wifiMode, WiFi.status() == WL_CONNECTED ? 1 : 0,
    ip.c_str(), ssid.c_str(), host.c_str(), ipMode,
    staIpStr.c_str(), staGwStr.c_str(), staMaskStr.c_str(), staDnsStr.c_str(), apSsid.c_str(),
    rssi,
    timebuf, time12?1:0, timebuf12, dayIdx, effTz, tzAuto?1:0, ntpEsc.c_str(), timers.c_str(),
    mqttEnabled?1:0, mqttEnabled?1:0, mqHostEsc.c_str(), (unsigned)mqttPort, mqUserEsc.c_str(), mqTopicEsc.c_str(), mqtt.connected()?1:0,
    (unsigned)tempDiff, (unsigned)tempDiffUnit,
    (unsigned long)(millis()/1000), lastTimerEvent, maxLoopMs, lastCmd, mqttCmdLast.c_str());
  return buf;
}


static String smsCmdNorm(String s) {
  s.trim(); s.toLowerCase();
  return s;
}
static String smsStatusText() {
  if (smsMsgStatus.length()) return smsTpl(smsMsgStatus);
  char b[200];
  snprintf(b, sizeof(b), "Mode %d V=%.1f T=%.1f shell=%.1f err=%d aim=%d",
           st.mode, isnan(st.V) ? 0 : st.V, isnan(st.T) ? 0 : st.T,
           isnan(st.shell) ? 0 : st.shell, st.err, st.aimTemp);
  return String(b);
}
static bool smsIsCmd(const String& body, const String& cmd, const String& legacy = "") {
  String c = smsCmdNorm(cmd);
  String l = smsCmdNorm(legacy);
  if (c.length() && body == c) return true;
  if (l.length() && body == l) return true;
  return false;
}
static bool smsIsSetCmd(const String& body, String& valOut) {
  auto starts = [&](const String& cmd) -> bool {
    String c = smsCmdNorm(cmd);
    if (!c.length()) return false;
    String pfx = c + " ";
    if (body.startsWith(pfx)) { valOut = body.substring(pfx.length()); valOut.trim(); return true; }
    // Also accept "Teplota22" (no space) when followed by a digit/sign.
    if (body.startsWith(c) && body.length() > c.length()) {
      char ch = body.charAt(c.length());
      if ((ch >= '0' && ch <= '9') || ch == '-' || ch == '+') { valOut = body.substring(c.length()); valOut.trim(); return true; }
    }
    return false;
  };
  if (starts(smsCmdSet)) return true;
  if (starts("set")) return true;
  if (starts("teplota")) return true;
  return false;
}
static bool smsStartVerify = false;
static String smsStartVerifyFrom;
static unsigned long smsStartVerifyMs = 0;
static void handleSmsCommand(const String& from, String body) {
  body.trim();
  body.toLowerCase();
  DPRINTF("SMS CMD from %s: %s\n", from.c_str(), body.c_str());
  String setVal;
  if (smsIsCmd(body, smsCmdStart)) {
    smsStartVerify = true;
    smsStartVerifyFrom = from;
    smsStartVerifyMs = millis();
    appCmd(0x01);
    gsmSendSms(from, smsTpl(smsMsgStart));
  } else if (smsIsCmd(body, smsCmdStop, "off")) {
    appCmd(0x02);
    gsmSendSms(from, smsTpl(smsMsgStop));
  } else if (smsIsSetCmd(body, setVal)) {
    bool isF = setVal.endsWith("f");
    bool isC = setVal.endsWith("c");
    if (isF || isC) setVal.remove(setVal.length() - 1);
    setVal.trim();
    // Ignore a trailing degree symbol/word debris.
    while (setVal.length() && (setVal.charAt(setVal.length()-1) < '0' || setVal.charAt(setVal.length()-1) > '9') && setVal.charAt(setVal.length()-1) != '-') setVal.remove(setVal.length()-1);
    int val = setVal.toInt();
    uint8_t unit = isF ? 1 : 0;
    if (unit) { if (val < 32) val = 32; if (val > 95) val = 95; }
    else      { if (val < 0)  val = 0;  if (val > 35) val = 35; }
    if (setVal.length() && (setVal == String(val) || setVal == String((long)val))) {
      shortPara(1, unit, (uint8_t)val);
      startSmsSetConfirmation(from, false, unit, val);
    } else {
      gsmSendSms(from, smsTpl(smsMsgUnknown));
    }
  } else if (smsIsCmd(body, smsCmdSet) || smsIsCmd(body, "teplota")) {
    // Bare "Teplota" / set-command word: report current status/temperature.
    gsmSendSms(from, smsStatusText());
  } else if (smsIsCmd(body, smsCmdStatus)) {
    gsmSendSms(from, smsStatusText());
  } else if (smsIsCmd(body, smsCmdCredit)) {
    if (smsCreditMode == 1) {
      String last = smsCreditReply.length() ? smsCreditReply : (lang ? "žádný výsledek kontroly kreditu" : "no credit result yet");
      String reply = smsMsgCredit.length() ? smsMsgCredit : "Credit: {credit}";
      reply.replace("{credit}", last);
      gsmSendSms(from, smsTpl(reply));
      creditCheckNow(); // refresh stored result for the next request
    } else if (smsCreditMode == 0) {
      gsmSendSms(from, smsTpl(smsMsgCredit));
    } else {
      String reply = smsMsgCredit.length() ? smsMsgCredit : "Credit: {credit}";
      reply.replace("{credit}", lang ? "kontrola kreditu vypnuta" : "credit check disabled");
      gsmSendSms(from, smsTpl(reply));
    }
  } else if (smsIsCmd(body, smsCmdClear, "clear") || smsIsCmd(body, "restart")) {
    appCmd(0x05);
    gsmSendSms(from, smsTpl(smsMsgClear));
  } else if (smsIsCmd(body, smsCmdDelete)) {
    gsmSendAt("AT+CMGD=1,4");
    gsmSendSms(from, smsTpl(smsMsgDelete));
  } else {
    gsmSendSms(from, smsTpl(smsMsgUnknown));
  }
}

static void handleSmsReceived(const String& from, const String& body) {
  if (!body.length()) return;
  bool allowed = phoneAllowed(from);
  smsLogAdd(from, body, allowed);

  // If credit-check SMS mode is active, capture reply from configured credit number.
  if (smsCreditMode == 1 && smsCreditPhone.length()) {
    String n = normPhone(from);
    String c = normPhone(smsCreditPhone);
    bool match = (n.length() >= 2 && c.length() >= 2 && n == c);
    if (!match && isDigitsOnly(c) && isDigitsOnly(n) && c.length() >= 9 && n.length() >= 9) {
      match = c.substring(c.length() - 9) == n.substring(n.length() - 9);
    }
    if (match) {
      bool duplicate = (body == smsCreditLastPart && (millis() - smsCreditLastPartMs) < 120000);
      if (!duplicate) {
        if (smsCreditReply.length()) smsCreditReply += " ";
        smsCreditReply += body;
      }
      smsCreditLastPart = body;
      smsCreditLastPartMs = millis();
      saveSmsSettings();
      DPRINTF("SMS credit reply captured from %s (%d chars)\n", from.c_str(), smsCreditReply.length());
    }
  }

  if (allowed) handleSmsCommand(from, body);
  else DPRINTF("SMS ignored from %s\n", from.c_str());
}

static void checkSmsSetConfirm() {
  if (!smsSetConfirm.active) return;
  unsigned long now = millis();
  if (now >= smsSetConfirm.deadlineMs) {
    smsSetConfirm.active = false;
    smsSendSetReply(smsSetConfirm.from, smsSetConfirm.broadcast, "Command sent; no confirmation from heater");
    return;
  }
  if (now - smsSetConfirm.lastQueryMs >= 700) {
    smsSetConfirm.lastQueryMs = now;
    handleLine("s");
  }
  if (st.valid && st.updatedMs > smsSetConfirm.armMs && st.aimTemp >= 0) {
    uint8_t unit = (st.tempUnit >= 0) ? (uint8_t)st.tempUnit : smsSetConfirm.requestedUnit;
    smsSetConfirm.active = false;
    String extra = String("Confirmed ") + st.aimTemp + (unit ? "F" : "C");
    if (smsSetConfirm.requestedVal >= 0 && (st.aimTemp != smsSetConfirm.requestedVal || smsSetConfirm.requestedUnit != unit)) {
      extra += " (requested ";
      extra += smsSetConfirm.requestedVal;
      extra += (smsSetConfirm.requestedUnit ? "F" : "C");
      extra += ")";
    }
    smsSendSetReply(smsSetConfirm.from, smsSetConfirm.broadcast, extra);
  }
}

static bool smsReplyToUrc(const String& line) {
  static bool pendingCmt = false;
  static String cmtFrom = "";
  if (smsSendBusy || gsmUrcBusy) return false; // avoid nested AT commands during SMS TX/reply
  if (line.startsWith("+CMT:")) {
    int q1 = line.indexOf('"');
    int q2 = (q1 >= 0) ? line.indexOf('"', q1 + 1) : -1;
    cmtFrom = (q1 >= 0 && q2 > q1) ? line.substring(q1 + 1, q2) : "";
    cmtFrom = ucs2HexToUtf8(cmtFrom);
    pendingCmt = true;
    return true;
  }
  if (pendingCmt) {
    String body = line;
    pendingCmt = false;
    gsmUrcBusy = true;
    gsmSendAtWait("AT+CMGD=1,4", "OK", 1500);
    handleSmsReceived(cmtFrom, ucs2HexToUtf8(body));
    gsmUrcBusy = false;
    return true;
  }
  return false;
}

static void handleSmsGet() {
  if (!authOk()) return;
  String out = "{\"ready\":";
  out += gsmModemReady ? 1 : 0;
  out += ",\"lastSms\":\""; out += smsJsonEsc(lastSmsResult);
  out += "\",\"lastSmsMs\":"; out += lastSmsMs;
  out += ",\"charset\":"; out += smsCharset;
  out += ",\"atFail\":"; out += gsmAtFail;
  out += ",\"simFail\":"; out += gsmSimFail;
  out += ",\"queued\":"; out += smsQueuedText.length() ? 1 : 0;
  out += ",\"retry\":"; out += smsRetryLeft;
  out += ",\"boots\":"; out += gsmBootCount;
  out += ",\"gsmTrace\":[";
  for (int i = 0; i < 48; i++) {
    int k = (gsmTraceIdx + i) % 48;
    if (!gsmTrace[k].length()) continue;
    if (out.charAt(out.length()-1) != '[') out += ",";
    out += "\""; out += smsJsonEsc(gsmTrace[k]); out += "\"";
  }
  out += "],\"cmdStart\":\""; out += smsJsonEsc(smsCmdStart);
  out += "\",\"cmdStop\":\""; out += smsJsonEsc(smsCmdStop);
  out += "\",\"cmdStatus\":\""; out += smsJsonEsc(smsCmdStatus);
  out += "\",\"cmdSet\":\""; out += smsJsonEsc(smsCmdSet);
  out += "\",\"cmdDelete\":\""; out += smsJsonEsc(smsCmdDelete);
  out += "\",\"cmdCredit\":\""; out += smsJsonEsc(smsCmdCredit);
  out += "\",\"cmdClear\":\""; out += smsJsonEsc(smsCmdClear);
  out += "\",\"msgStart\":\""; out += smsJsonEsc(smsMsgStart);
  out += "\",\"msgStop\":\""; out += smsJsonEsc(smsMsgStop);
  out += "\",\"msgSet\":\""; out += smsJsonEsc(smsMsgSet);
  out += "\",\"msgError\":\""; out += smsJsonEsc(smsMsgError);
  out += "\",\"msgStatus\":\""; out += smsJsonEsc(smsMsgStatus);
  out += "\",\"msgDelete\":\""; out += smsJsonEsc(smsMsgDelete);
  out += "\",\"msgCredit\":\""; out += smsJsonEsc(smsMsgCredit);
  out += "\",\"msgClear\":\""; out += smsJsonEsc(smsMsgClear);
  out += "\",\"msgUnknown\":\""; out += smsJsonEsc(smsMsgUnknown);
  out += "\",\"creditCode\":\""; out += smsJsonEsc(smsCreditCode);
  out += "\",\"creditMsg\":\""; out += smsJsonEsc(smsCreditMsg);
  out += "\",\"creditMode\":"; out += String((int)smsCreditMode);
  out += ",\"creditPhone\":\""; out += smsJsonEsc(smsCreditPhone);
  out += "\",\"creditReply\":\""; out += smsJsonEsc(smsCreditReply);
  out += "\",\"contacts\":[";
  for (int i = 0; i < GSM_MAX_CONTACTS; i++) {
    if (i) out += ',';
    out += "{\"phone\":\""; out += smsJsonEsc(smsContacts[i].phone);
    out += "\",\"en\":"; out += smsContacts[i].en ? 1 : 0;
    out += ",\"start\":"; out += smsContacts[i].onStart ? 1 : 0;
    out += ",\"stop\":"; out += smsContacts[i].onStop ? 1 : 0;
    out += ",\"set\":"; out += smsContacts[i].onSet ? 1 : 0;
    out += ",\"error\":"; out += smsContacts[i].onError ? 1 : 0;
    out += '}';
  }
  out += "],\"smsLog\":";
  out += smsLogJson();
  out += '}';
  server.send(200, "application/json", out);
}

static void gsmPoll() {
  static String line;
  static bool pendingCmt = false, pendingCmgr = false;
  static String cmtFrom = "", cmgrFrom = "";
  if (gsmSerial.available() <= 0) {
    gsmRunRetry();
    gsmSendQueued();
    if (millis() >= nextGsmCheck) {
      nextGsmCheck = millis() + 60000;
      if (smsSendBusy || gsmUrcBusy) return; // never reset the modem during SMS TX/reply
      if (gsmRespOk(gsmAtDiag("AT", 2500))) {
        gsmAtFail = 0;
        if (gsmAtDiag("AT+CPIN?", 2000).indexOf("READY") >= 0) {
          gsmSimFail = 0;
          if (!gsmModemReady) {
            gsmModemReady = true;
            gsmSendAtWait("ATE0", "OK", 1500);
            gsmSendAtWait("AT+CMGF=1", "OK", 1500);
            gsmSendAtWait("AT+CNMI=2,2,0,0,0", "OK", 1500);
            gsmSendAtWait("AT+CSCS=\"GSM\"", "OK", 1500);
            smsCharset = 0;
            DPRINTLN("GSM watchdog: modem configured");
          }
        } else if (++gsmSimFail >= 3) {
          gsmSimFail = 0;
          gsmModemReady = false; // retry AT setup, no hardware reset
          DPRINTLN("GSM watchdog: SIM not ready, retrying config");
        }
      } else if (++gsmAtFail >= 4) {
        gsmAtFail = 0;
        gsmModemReady = false; // software reconfig only; RST pin is for manual gsm_reinit
        DPRINTLN("GSM watchdog: AT unresponsive, retrying config");
      }
      // Registration (CREG 2/4) alone must NOT trigger a hardware reset:
      // SIM800L can take minutes to register on a weak network, and frequent
      // resets prevent registration and kill in-flight SMS replies.
    }
    return;
  }
  while (gsmSerial.available()) {
    char c = (char)gsmSerial.read();
    if (c == '\r') continue;
    if (c == '\n') {
      String l = line; line = ""; l.trim();
      if (!l.length()) continue;
      gsmTraceAdd("RX " + l);
      DPRINTF("GSM RX %s\n", l.c_str());
      gsmNoteBootUrc(l);
      if (smsReplyToUrc(l)) continue;
      if (l.startsWith("+CMT:")) {
        int q1 = l.indexOf('\"');
        int q2 = l.indexOf('\"', q1 + 1);
        cmtFrom = (q1 >= 0 && q2 > q1) ? l.substring(q1 + 1, q2) : "";
        cmtFrom = ucs2HexToUtf8(cmtFrom);
        pendingCmt = true;
      } else if (pendingCmt) {
        String body = l; pendingCmt = false;
        handleSmsReceived(cmtFrom, ucs2HexToUtf8(body));
        gsmSendAt("AT+CMGD=1,4");
      } else if (l.startsWith("+CMTI:")) {
        if (smsCharset != 0) gsmSetSmsTextMode(false); // ensure text mode after modem reset
        int comma = l.lastIndexOf(',');
        if (comma >= 0) gsmSendAt("AT+CMGR=" + l.substring(comma + 1));
      } else if (l.startsWith("+CMGR:")) {
        // Text-mode +CMGR: "REC UNREAD","+420...","","<date>" -> sender is the 2nd quoted field.
        int q1 = l.indexOf('\"');
        int q2 = (q1 >= 0) ? l.indexOf('\"', q1 + 1) : -1;
        int q3 = (q2 >= 0) ? l.indexOf('\"', q2 + 1) : -1;
        int q4 = (q3 >= 0) ? l.indexOf('\"', q3 + 1) : -1;
        cmgrFrom = (q3 >= 0 && q4 > q3) ? l.substring(q3 + 1, q4) : "";
        cmgrFrom = ucs2HexToUtf8(cmgrFrom);
        pendingCmgr = true;
      } else if (pendingCmgr) {
        String body = l; pendingCmgr = false;
        gsmFlushOk(1500); // consume trailing OK from AT+CMGR before sending AT+CMGS
        gsmSendAtWait("AT+CMGD=1,4", "OK", 1500);
        handleSmsReceived(cmgrFrom, ucs2HexToUtf8(body));
      }
    } else if (line.length() < 200) {
      line += c;
    }
  }
}

static void gsmInit() {
  pinMode(GSM_RST_PIN, OUTPUT);
  digitalWrite(GSM_RST_PIN, LOW);
  delay(300);
  pinMode(GSM_RST_PIN, INPUT_PULLUP); // hold RST firmly high after release
  gsmSerial.begin(9600, SERIAL_8N1, GSM_RX_PIN, GSM_TX_PIN);
  delay(1200);
  gsmModemReady = gsmSendAtWait("AT", "OK", 2000);
  if (gsmModemReady) {
    gsmSendAtWait("ATE0", "OK", 1500);
    gsmSendAtWait("AT+CMGF=1", "OK", 1500);
    gsmSendAtWait("AT+CNMI=2,2,0,0,0", "OK", 1500);
    gsmSendAtWait("AT+CSCS=\"GSM\"", "OK", 1500);
    smsCharset = 0;
    gsmSendAt("AT+CMGD=1,4");
  }
  DPRINTF("GSM init %s\n", gsmModemReady ? "OK" : "FAILED");
}
// ===== end GSM =====

static void publishMqtt() {
  if (!mqttEnabled || !mqttHost.length() || WiFi.status() != WL_CONNECTED) return;
  if (!mqtt.connected()) return;
  String base = mqttTopic; if (!base.length()) base = "heater/pmag8m6";
  char buf[420];
  snprintf(buf,sizeof(buf),"{\"mode\":%d,\"label\":\"%s\",\"V\":%.1f,\"T\":%.1f,\"shell\":%.1f,\"err\":%d,\"err_plus\":%d,\"fan\":%d,\"pump\":%d,\"ign\":%d,\"aim\":%d,\"gear\":%d,\"unit\":%d,\"run\":%d,\"ago\":%ld,\"mqtt_ctrl\":%d,\"temp_diff\":%u,\"temp_diff_unit\":%u}",
    st.mode, modeLabel(st.mode), isnan(st.V)?0:st.V, isnan(st.T)?0:st.T, isnan(st.shell)?0:st.shell,
    st.err, st.errPlus, st.fan, st.pump, st.ign, st.aimTemp, st.aimGear, st.tempUnit, st.run, st.valid?(long)((millis()-st.updatedMs)/1000):-1, mqttCtrl?1:0, (unsigned)tempDiff, (unsigned)tempDiffUnit);
  mqtt.publish((base+"/state").c_str(), buf, true);
  mqtt.publish((base+"/availability").c_str(), "online", true);
}

static bool mqttApplyCommand(String cmd, String val) {
  cmd.trim(); val.trim();
  String low = cmd; low.toLowerCase();
  String vlow = val; vlow.toLowerCase();
  if (low == "start" || low == "on" || (low=="power" && (vlow=="on"||vlow=="1"||vlow=="start"))) { appCmd(0x01); mqttCmdLast = "start"; return true; }
  if (low == "stop" || low == "off" || (low=="power" && (vlow=="off"||vlow=="0"||vlow=="stop"))) { appCmd(0x02); mqttCmdLast = "stop"; return true; }
  if (low == "clear" || low == "clear_error") { appCmd(0x05); mqttCmdLast = "clear"; return true; }
  if (low == "vent_on") { appCmd(0x09); mqttCmdLast = "vent_on"; return true; }
  if (low == "vent_off") { appCmd(0x02); mqttCmdLast = "vent_off"; return true; }
  if (low == "mode_auto") { shortPara(0,0,0); mqttCmdLast = "mode_auto"; return true; }
  if (low == "mode_manual") { shortPara(0,0,1); mqttCmdLast = "mode_manual"; return true; }
  if (low == "mode_startstop") { shortPara(0,0,2); mqttCmdLast = "mode_startstop"; return true; }
  if (low == "set_temp" || low == "temp" || low == "temperature") {
    int t = val.toInt(); if (t < 0 || t > 35) return false;
    shortPara(1, 0, (uint8_t)t); mqttCmdLast = "set_temp=" + String(t); return true;
  }
  if (low == "set_gear" || low == "gear") {
    int g = val.toInt(); if (g < 1 || g > 10) return false;
    shortPara(2, 0, (uint8_t)g); mqttCmdLast = "set_gear=" + String(g); return true;
  }
  if (low == "set_tempdiff" || low == "tempdiff" || low == "diff" || low == "temp_diff") {
    int d = val.toInt(); if (d < 0 || d > 35) return false;
    tempDiff = (uint8_t)d; tempDiffUnit = (st.tempUnit >= 0) ? (uint8_t)st.tempUnit : 0;
    prefs.putUChar("tdiff", tempDiff); prefs.putUChar("tdiffu", tempDiffUnit);
    shortPara(4, tempDiffUnit, tempDiff); mqttCmdLast = "set_tempdiff=" + String(d); return true;
  }
  return false;
}

static void mqttCallback(char* topic, byte* payload, unsigned int length) {
  if (!mqttEnabled) return;
  String base = mqttTopic; if (!base.length()) base = "heater/pmag8m6";
  String t = String(topic);
  String msg; msg.reserve(length + 1);
  for (unsigned int i=0;i<length;i++) msg += (char)payload[i];
  msg.trim();
  String cmd = t;
  String val = msg;
  if (t.startsWith(base + "/cmd/")) {
    cmd = t.substring((base + "/cmd/").length());
  } else if (t == base + "/cmd") {
    if (msg.startsWith("{")) {
      auto getStr = [&](const char* key)->String{
        String k = String("\"") + key + "\"";
        int p = msg.indexOf(k); if (p < 0) return "";
        p = msg.indexOf(':', p + k.length()); if (p < 0) return "";
        p++; while (p < (int)msg.length() && (msg[p]==' '||msg[p]=='\"')) p++;
        int e = p; while (e < (int)msg.length() && msg[e]!='\"' && msg[e]!=',' && msg[e]!='}' && msg[e]!=' ' ) e++;
        return msg.substring(p,e);
      };
      String a = getStr("action"); if (!a.length()) a = getStr("cmd");
      String v = getStr("value"); if (!v.length()) v = getStr("temp"); if (!v.length()) v = getStr("gear");
      cmd = a; val = v;
    } else {
      int sp = msg.indexOf(' '); if (sp < 0) sp = msg.indexOf('=');
      if (sp > 0) { cmd = msg.substring(0,sp); val = msg.substring(sp+1); }
      else { cmd = msg; val = ""; }
    }
  } else {
    return;
  }
  bool ok = mqttApplyCommand(cmd, val);
  String ack = String("{\"ok\":") + (ok?"true":"false") + ",\"cmd\":\"" + cmd + "\",\"val\":\"" + val + "\"}";
  mqtt.publish((base+"/cmd_ack").c_str(), ack.c_str(), false);
  if (ok) publishMqtt();
}

static void ensureMqtt() {
  if (!mqttEnabled || !mqttHost.length() || WiFi.status() != WL_CONNECTED) return;
  if (mqtt.connected()) { mqtt.loop(); if (millis() >= nextMqttPub) { nextMqttPub = millis()+10000; publishMqtt(); } return; }
  if (millis() < nextMqttTry) return;
  nextMqttTry = millis() + 5000;
  mqtt.setServer(mqttHost.c_str(), mqttPort);
  mqtt.setCallback(mqttCallback);
  String cid = "heater-" + hostname;
  String base = mqttTopic; if(!base.length()) base="heater/pmag8m6";
  bool ok;
  if (mqttUser.length()) ok = mqtt.connect(cid.c_str(), mqttUser.c_str(), mqttPass.c_str(), (base+"/availability").c_str(), 0, true, "offline");
  else ok = mqtt.connect(cid.c_str(), (base+"/availability").c_str(), 0, true, "offline");
  DPRINTF("MQTT connect %s\n", ok?"OK":"FAIL");
  if (ok) {
    mqtt.publish((base+"/availability").c_str(),"online",true);
    mqtt.subscribe((base+"/cmd").c_str());
    mqtt.subscribe((base+"/cmd/#").c_str());
    publishMqtt();
    nextMqttPub = millis()+10000;
  }
}

static void handleStatus() {
  if (!authOk()) return;
  server.send(200, "application/json", statusJson());
}

static String jsonEsc(String s) {
  s.replace("\\", "\\\\");
  s.replace("\"", "\\\"");
  s.replace("\r", " ");
  s.replace("\n", " ");
  return s;
}

// ===== GSM diagnostic (on demand; does not change normal SMS polling) =====
static String gsmRespDataLine(const String& resp) {
  int pos = 0;
  while (pos < (int)resp.length()) {
    int end = resp.indexOf(" | ", pos);
    if (end < 0) end = resp.length();
    String l = resp.substring(pos, end);
    l.trim();
    if (l.length() && l != "OK" && l != "ERROR" && l.indexOf("ERROR") < 0) return l;
    pos = end + 3;
  }
  return "";
}
static int gsmNthInt(const String& s, int nth) {
  int idx = 0;
  while (idx < (int)s.length()) {
    bool neg = (s[idx] == '-');
    bool digit = (s[idx] >= '0' && s[idx] <= '9');
    if (!digit && !neg) { idx++; continue; }
    int start = idx;
    if (neg) idx++;
    while (idx < (int)s.length() && s[idx] >= '0' && s[idx] <= '9') idx++;
    int v = s.substring(start, idx).toInt();
    if (nth <= 0) return v;
    nth--;
  }
  return -1;
}
static String gsmQuoted(const String& s) {
  int q1 = s.indexOf('"');
  int q2 = (q1 >= 0) ? s.indexOf('"', q1 + 1) : -1;
  if (q1 < 0 || q2 <= q1) return "";
  return s.substring(q1 + 1, q2);
}
static String gsmSendUssd(const String& code) {
  if (!code.length()) return "NO_CODE";
  gsmWaitFor("__drain__", 300);
  String cmd = "AT+CUSD=1,\"" + code + "\",15";
  gsmSendAt(cmd);
  unsigned long end = millis() + 20000;
  String line, cusd, err;
  bool done = false;
  while (millis() < end && !done) {
    while (gsmSerial.available()) {
      char c = (char)gsmSerial.read();
      if (c == '\r') continue;
      if (c == '\n') {
        line.trim();
        if (line.length()) {
          smsReplyToUrc(line);
          if (line.startsWith("+CUSD:")) cusd = line;
          else if (cusd.length() && line.indexOf("ERROR") >= 0) err = line;
        }
        // OK/ERROR before the USSD reply is stale output from a previous AT command.
        if (cusd.length() && (line == "OK" || line.indexOf("ERROR") >= 0)) done = true;
        line = "";
      } else if (line.length() < 240) line += c;
    }
  }
  if (err.length()) return err;
  if (!cusd.length()) return "no USSD response";
  String text = gsmQuoted(cusd);
  if (!text.length()) {
    int comma = cusd.indexOf(',');
    text = (comma >= 0) ? cusd.substring(comma + 1) : cusd;
  }
  text = ucs2HexToUtf8(text);
  smsCreditReply = text;
  saveSmsSettings();
  return text;
}

static String creditCheckNow(const String& codeOverride, const String& phoneOverride) {
  if (smsCreditMode == 2) return "CREDIT_CHECK_DISABLED";
  String phone = phoneOverride;
  if (!phone.length()) phone = smsCreditPhone;
  if (!phone.length()) {
    for (int i = 0; i < GSM_MAX_CONTACTS; i++) {
      if (smsContacts[i].en && smsContacts[i].phone.length()) { phone = smsContacts[i].phone; break; }
    }
  }
  if (smsCreditMode == 1) {
    if (!phone.length()) return "NO_CREDIT_PHONE";
    bool ok = gsmSendSms(phone, smsCreditMsg.length() ? smsCreditMsg : "Credit?");
    if (ok) {
      smsCreditReply = "";
      smsCreditLastPart = "";
      smsCreditLastPartMs = 0;
      saveSmsSettings();
    }
    return ok ? "OK_CREDIT_SMS_SENT" : ("CREDIT_SMS_FAILED: " + lastSmsResult);
  }
  String code = codeOverride.length() ? codeOverride : smsCreditCode;
  if (!code.length()) return "NO_CODE";
  code.replace("{phone}", ussdDigits(phone));
  return gsmSendUssd(code);
}
static int gsmReadInbox() {
  gsmWaitFor("__drain__", 300);
  bool textMode = false;
  for (int attempt = 0; attempt < 2 && !textMode; attempt++) {
    textMode = gsmSendAtWait("AT+CMGF=1", "OK", 2500);
    if (!textMode) delay(200);
  }
  if (!textMode) return -1;
  gsmSendAt("AT+CMGL=\"ALL\"");
  unsigned long end = millis() + 15000;
  String line, pendingFrom;
  int added = 0;
  bool done = false;
  while (millis() < end && !done) {
    while (gsmSerial.available()) {
      char c = (char)gsmSerial.read();
      if (c == '\r') continue;
      if (c == '\n') {
        line.trim();
        if (line.length()) {
          smsReplyToUrc(line);
          if (line.startsWith("+CMGL:")) {
            int q1 = line.indexOf('"');
            int q2 = (q1 >= 0) ? line.indexOf('"', q1 + 1) : -1;
            int q3 = (q2 >= 0) ? line.indexOf('"', q2 + 1) : -1;
            int q4 = (q3 >= 0) ? line.indexOf('"', q3 + 1) : -1;
            pendingFrom = (q3 >= 0 && q4 > q3) ? line.substring(q3 + 1, q4) : "";
          } else if (pendingFrom.length()) {
            smsLogAdd(pendingFrom, line, phoneAllowed(pendingFrom));
            added++;
            pendingFrom = "";
          }
        }
        if (line == "OK" || line.indexOf("ERROR") >= 0) done = true;
        line = "";
      } else if (line.length() < 240) line += c;
    }
  }
  return added;
}
static String gsmAtDiag(const String& cmd, unsigned long timeout) {
  gsmSerial.print(cmd); gsmSerial.print("\r\n");
  unsigned long end = millis() + timeout;
  String line, out;
  while (millis() < end) {
    while (gsmSerial.available()) {
      char c = (char)gsmSerial.read();
      if (c == '\r') continue;
      if (c == '\n') {
        line.trim();
        if (line.length()) {
          gsmNoteBootUrc(line);
          smsReplyToUrc(line);
          if (out.length()) out += " | "; out += line;
        }
        if (line == "OK" || line.indexOf("ERROR") >= 0) return out;
        line = "";
      } else if (line.length() < 200) line += c;
    }
    delay(5);
  }
  if (line.length()) { if (out.length()) out += " | "; out += line; }
  if (!out.length()) out = "(no response)";
  return out;
}
static bool gsmRespOk(const String& s) {
  return s.indexOf("OK") >= 0 && s.indexOf("ERROR") < 0;
}
static String gsmDiagJson() {
  static const char* cmds[] = {"AT", "ATI", "AT+CGSN", "AT+CPIN?", "AT+CSQ", "AT+CREG?", "AT+COPS?", "AT+CMGF?",
                               "AT+CPOWERS?", "AT+CBAND?", "AT+CGATT?"};
  const int N = (int)(sizeof(cmds) / sizeof(cmds[0]));
  String resp[N];
  for (int i = 0; i < N; i++) resp[i] = gsmAtDiag(cmds[i], 1500);

  bool atOk = gsmRespOk(resp[0]);
  bool simReady = resp[3].indexOf("READY") >= 0;
  int rssi = -1, ber = -1, reg = -1, fmt = -1;
  int p = resp[4].indexOf("+CSQ:");
  if (p >= 0) { String v = resp[4].substring(p + 5); rssi = gsmNthInt(v, 0); ber = gsmNthInt(v, 1); }
  p = resp[5].indexOf("+CREG:");
  if (p >= 0) reg = gsmNthInt(resp[5].substring(p + 6), 1);
  p = resp[7].indexOf("+CMGF:");
  if (p >= 0) fmt = gsmNthInt(resp[7].substring(p + 6), 0);
  int dbm = (rssi >= 0 && rssi < 99) ? (-113 + 2 * rssi) : 0;

  String out = "{";
  out += "\"ready\":";       out += (gsmModemReady ? "true" : "false");
  out += ",\"at\":";         out += (atOk ? "true" : "false");
  out += ",\"model\":\"";    out += jsonEsc(gsmRespDataLine(resp[1])); out += '"';
  out += ",\"imei\":\"";     out += jsonEsc(gsmRespDataLine(resp[2])); out += '"';
  out += ",\"simReady\":";   out += (simReady ? "true" : "false");
  out += ",\"rssi\":";       out += rssi;
  out += ",\"ber\":";        out += ber;
  out += ",\"dbm\":";        out += dbm;
  out += ",\"reg\":";        out += reg;
  out += ",\"registered\":"; out += ((reg == 1 || reg == 5) ? "true" : "false");
  out += ",\"operator\":\""; out += jsonEsc(gsmQuoted(resp[6])); out += '"';
  out += ",\"smsFormat\":";  out += fmt;
  out += ",\"ms\":";         out += millis();
  out += ",\"checks\":[";
  for (int i = 0; i < N; i++) {
    if (i) out += ',';
    out += "{\"cmd\":\""; out += cmds[i];
    out += "\",\"ok\":"; out += (gsmRespOk(resp[i]) ? "true" : "false");
    out += ",\"resp\":\""; out += jsonEsc(resp[i]); out += "\"}";
  }
  out += "]}";
  return out;
}
static void handleGsmDiag() {
  if (!authOk()) return;
  server.send(200, "application/json", gsmDiagJson());
}

static void runWifiScanSync() {
  if (wifiScanBusy) return;
  wifiScanBusy = true;
  wifiScanJson = "{\"scanning\":1,\"networks\":[]}";
  DPRINTLN("WIFI_SCAN start");

  bool staConfigured = (wifiMode && staSsid.length());
  wl_status_t st0 = WiFi.status();
  bool needReconnect = false;
  if (staConfigured && st0 != WL_CONNECTED) {
    WiFi.disconnect(false, false);
    delay(120);
    needReconnect = true;
  }

  WiFi.scanDelete();
  int16_t n = WiFi.scanNetworks(/*async=*/false, /*hidden=*/true);
  if (n == WIFI_SCAN_FAILED) {
    DPRINTLN("WIFI_SCAN retry1");
    WiFi.scanDelete();
    delay(200);
    n = WiFi.scanNetworks(/*async=*/false, /*hidden=*/true);
  }
  if (n == WIFI_SCAN_FAILED && staConfigured) {
    DPRINTLN("WIFI_SCAN retry2 mode refresh");
    WiFi.mode(WIFI_AP_STA);
    delay(100);
    WiFi.scanDelete();
    n = WiFi.scanNetworks(/*async=*/false, /*hidden=*/true);
    needReconnect = true;
  }

  if (n < 0) {
    wifiScanJson = String("{\"scanning\":0,\"error\":1,\"code\":") + n + ",\"msg\":\"scan_failed\",\"networks\":[]}";
    DPRINTF("WIFI_SCAN failed n=%d\n", (int)n);
    WiFi.scanDelete();
  } else {
    String out = "{\"scanning\":0,\"networks\":[";
    int limit = (int)n < 30 ? (int)n : 30;
    int emitted = 0;
    for (int i = 0; i < n && emitted < limit; i++) {
      String ss = WiFi.SSID(i);
      if (!ss.length()) continue;
      if (emitted) out += ',';
      out += "{\"ssid\":\"";
      out += jsonEsc(ss);
      out += "\",\"rssi\":";
      out += WiFi.RSSI(i);
      out += ",\"ch\":";
      out += WiFi.channel(i);
      out += ",\"secure\":";
      out += (WiFi.encryptionType(i) != WIFI_AUTH_OPEN) ? 1 : 0;
      out += '}';
      emitted++;
    }
    out += "]}";
    wifiScanJson = out;
    WiFi.scanDelete();
    DPRINTF("WIFI_SCAN done n=%d emitted=%d\n", (int)n, emitted);
  }

  if (needReconnect && staConfigured) {
    if (ipMode) {
      IPAddress ip, gw, mask, dns;
      if (ip.fromString(staIpStr) && gw.fromString(staGwStr) &&
          mask.fromString(staMaskStr) && dns.fromString(staDnsStr)) {
        WiFi.config(ip, gw, mask, dns);
      }
    }
    WiFi.begin(staSsid.c_str(), staPass.c_str());
  }

  wifiScanBusy = false;
}

static void handleWifiScan() {
  if (!authOk()) return;
  if (server.hasArg("start")) {
    runWifiScanSync();
  }
  server.send(200, "application/json", wifiScanJson);
}

static void handleOtaPage() {
  if (!authOk()) return;
  server.send(200, "text/html",
    "<!doctype html><html><head><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>OTA aktualizace</title><style>body{font:14px system-ui,sans-serif;background:#101418;color:#e8eef5;padding:20px}"
    ".box{max-width:560px;margin:0 auto;background:#1a2128;border:1px solid #2d3a47;border-radius:10px;padding:16px}"
    "input,button{font:inherit}button{padding:8px 14px;border-radius:8px;border:1px solid #4faf78;background:#2f6b4c;color:#dfffe9;cursor:pointer}"
    ".muted{color:#9fb0c0;font-size:12px;margin-top:10px}</style></head><body><div class='box'>"
    "<h2 style='margin:0 0 10px'>OTA aktualizace firmwaru</h2>"
    "<p class='muted'>Nahrajte soubor firmwaru <code>.bin</code> sestavený pro ESP32-C3. Během nahrávání nevypínejte napájení. Topení musí být vypnuté / v klidového stavu.</p>"
    "<form method='POST' action='/update' enctype='multipart/form-data'>"
    "<input type='file' name='firmware' accept='.bin,application/octet-stream' required> "
    "<button type='submit'>Nahrát firmware</button></form>"
    "<p class='muted'><a href='/' style='color:#6fb3ff'>Zpět</a></p></div></body></html>");
}

static void handleOtaStatus() {
  if (!authOk()) return;
  String out = "{";
  out += "\"busy\":"; out += otaBusy ? "true" : "false";
  out += ",\"status\":\""; out += smsJsonEsc(otaStatus); out += "\"";
  out += ",\"written\":"; out += String((unsigned long)otaWritten);
  out += ",\"total\":"; out += String((unsigned long)otaTotal);
  out += "}";
  server.send(200, "application/json", out);
}

static void handleOtaUpload() {
  HTTPUpload& up = server.upload();
  if (up.status == UPLOAD_FILE_START) {
    otaBusy = true;
    otaTotal = 0;
    otaWritten = 0;
    otaStatus = "zahájeno";
    DPRINTF("OTA start: %s\n", up.filename.c_str());
    if (!Update.begin(UPDATE_SIZE_UNKNOWN)) {
      otaStatus = String("zahájení selhalo: ") + Update.errorString();
      DPRINTF("OTA begin failed: %s\n", Update.errorString());
    }
  } else if (up.status == UPLOAD_FILE_WRITE) {
    otaTotal += up.currentSize;
    if (!Update.hasError()) {
      size_t w = Update.write(up.buf, up.currentSize);
      otaWritten += w;
      if (w != up.currentSize) {
        otaStatus = String("zápis selhal: ") + Update.errorString();
      }
    }
  } else if (up.status == UPLOAD_FILE_END) {
    if (!Update.hasError() && Update.end(true)) {
      otaStatus = "hotovo";
      DPRINTF("OTA success, %u bytes\n", (unsigned)up.totalSize);
    } else {
      if (otaStatus == "zahájeno" || otaStatus == "hotovo") {
        otaStatus = String("dokončení selhalo: ") + Update.errorString();
      }
      DPRINTF("OTA end failed: %s\n", Update.errorString());
    }
    otaBusy = false;
  } else if (up.status == UPLOAD_FILE_ABORTED) {
    Update.abort();
    otaBusy = false;
    otaStatus = "přerušeno";
  }
  yield();
}

static void handleOtaResult() {
  if (!authOk()) return;
  const bool ok = !Update.hasError();
  String msg = ok
    ? "<!doctype html><html><head><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'>"
      "<title>OTA</title></head><body style='font:14px system-ui,sans-serif;background:#101418;color:#e8eef5;padding:20px'>"
      "<h2>Aktualizace OK</h2><p>Firmware byl nahrán. Zařízení se restartuje...</p></body></html>"
    : "<!doctype html><html><head><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'>"
      "<title>OTA</title></head><body style='font:14px system-ui,sans-serif;background:#101418;color:#e8eef5;padding:20px'>"
      "<h2>Aktualizace selhala</h2><p>" + otaStatus + "</p><p><a href='/update' style='color:#6fb3ff'>Zpět</a></p></body></html>";
  server.sendHeader("Connection", "close");
  server.send(ok ? 200 : 500, "text/html", msg);
  if (ok) {
    delay(600);
    ESP.restart();
  }
}

static void handleCmd() {
  if (!authOk()) return;
  if (!server.hasArg("action")) { server.send(400, "text/plain", "NO_ACTION"); return; }
  String a = server.arg("action");
  DPRINTF("WEB_CMD %s t=%lu heap=%u\n", a.c_str(), millis(), ESP.getFreeHeap());

  if (a == "lang") {
    lang = server.arg("v").toInt() ? 1 : 0;  // 0 = EN, 1 = CZ
    prefs.putUChar("lang", lang);
    server.send(200, "text/plain", lang ? "OK_CZ" : "OK_EN");
    return;
  }
  else if (a == "time_format_save") {
    time12 = server.arg("v").toInt() ? true : false;
    prefs.putUChar("time12", time12 ? 1 : 0);
    server.send(200, "text/plain", time12 ? "OK_TIMEFMT_12" : "OK_TIMEFMT_24");
    return;
  }
  else if (a == "wifi_save") {
    uint8_t newWifi = server.arg("mode").toInt() ? 1 : 0;
    uint8_t newIp = server.arg("ipmode").toInt() ? 1 : 0;
    String ss = server.arg("ssid");
    ss.trim();
    ss.replace('"', ' ');
    ss.replace('\\', ' ');
    String pw = server.arg("pass");  // blank keeps the stored password
    String host = safeHostname(server.arg("host"));
    String ip = server.arg("ip"); ip.trim();
    String gw = server.arg("gw"); gw.trim();
    String mask = server.arg("mask"); mask.trim();
    String dns = server.arg("dns"); dns.trim();
    if (!dns.length()) dns = gw;
    IPAddress test;
    if (newIp && (!test.fromString(ip) || !test.fromString(gw) ||
                  !test.fromString(mask) || !test.fromString(dns))) {
      server.send(400, "text/plain", "BAD_IP"); return;
    }
    if (newWifi && !ss.length()) { server.send(400, "text/plain", "BAD_SSID"); return; }

    wifiMode = newWifi;
    ipMode = newIp;
    staSsid = ss;
    hostname = host;
    staIpStr = ip; staGwStr = gw; staMaskStr = mask; staDnsStr = dns;
    prefs.putUChar("wifiMode", wifiMode);
    prefs.putUChar("ipMode", ipMode);
    prefs.putString("staSsid", staSsid);
    prefs.putString("host", hostname);
    prefs.putString("staIp", staIpStr);
    prefs.putString("staGw", staGwStr);
    prefs.putString("staMask", staMaskStr);
    prefs.putString("staDns", staDnsStr);
    if (pw.length()) prefs.putString("staPass", pw);
    server.send(200, "text/plain", "OK_REBOOT");
    delay(200);
    ESP.restart();
    return;
  }
  else if (a == "auth_save") {
    String u = server.arg("user"); u.trim();
    String p1 = server.arg("pass"); String p2 = server.arg("pass2");
    if (u.length() < 1 || u.length() > 32) { server.send(400,"text/plain","BAD_USER"); return; }
    if (p1.length() < 4 || p1.length() > 63) { server.send(400,"text/plain","BAD_PASS"); return; }
    if (p1 != p2) { server.send(400,"text/plain","PASS_MISMATCH"); return; }
    webUser = u; webPass = p1;
    prefs.putString("webUser", webUser);
    prefs.putString("webPass", webPass);
    server.send(200, "text/plain", "OK_AUTH");
    return;
  }
  else if (a == "time_save") {
    tzAuto = server.hasArg("tzAuto") ? (server.arg("tzAuto").toInt() != 0) : true;
    tzOffsetHours = (int8_t) constrain(server.arg("tz").toInt(), -12, 14);
    ntpServer = server.arg("ntp"); ntpServer.trim(); if(!ntpServer.length()) ntpServer = "pool.ntp.org";
    gmtOffsetSec = (long)tzOffsetHours * 3600;
    prefs.putUChar("tzAuto", tzAuto ? 1 : 0);
    prefs.putChar("tz", tzOffsetHours);
    prefs.putString("ntp", ntpServer);
    applyTimeConfig();
    syncHeaterClock(true);
    server.send(200, "text/plain", "OK_TIME");
    return;
  }
  else if (a == "time_set_local") {
    long epoch = server.arg("v").toInt();
    if (epoch > 1700000000) {
      struct timeval tv = { epoch, 0 };
      settimeofday(&tv, nullptr);
      syncHeaterClock(true);
      server.send(200,"text/plain","OK_TIME_LOCAL");
    } else server.send(400,"text/plain","BAD_TIME");
    return;
  }
  else if (a == "heater_time_set") {
    // dayHour: bits 7..5 = day (Mon=0..Sun=6), bits 4..0 = hour
    uint8_t dayHour = (uint8_t)server.arg("dayhour").toInt();
    uint8_t minute = (uint8_t)server.arg("minute").toInt();
    shortPara(3, dayHour, minute);
    // Keep ESP time aligned with heater time (weekday/hour/minute)
    int targetDay = (dayHour >> 5) & 7; // Mon=0..Sun=6
    int hour = dayHour & 31;
    time_t now = time(nullptr);
    struct tm tmnow;
    if (localtime_r(&now, &tmnow)) {
      int curDay = (tmnow.tm_wday == 0) ? 6 : (tmnow.tm_wday - 1); // Mon=0..Sun=6
      int diff = targetDay - curDay;
      tmnow.tm_hour = hour;
      tmnow.tm_min = minute;
      tmnow.tm_sec = 0;
      time_t base = mktime(&tmnow);
      struct timeval tv = { base + (time_t)diff * 86400, 0 };
      settimeofday(&tv, nullptr);
    }
    lastClockDayHour = dayHour; lastClockMin = minute; heaterClockSynced = true;
    server.send(200,"text/plain","OK_HEATER_TIME");
    return;
  }
  else if (a == "heater_time_ntp") {
    time_t now = time(nullptr);
    struct tm tmnow;
    if (now < 1700000000 || !localtime_r(&now, &tmnow)) { server.send(400,"text/plain","NO_NTP_TIME"); return; }
    int day = (tmnow.tm_wday == 0) ? 6 : (tmnow.tm_wday - 1); // Mon=0..Sun=6
    uint8_t dayHour = (uint8_t)(((day & 7) << 5) | (tmnow.tm_hour & 31));
    uint8_t minute = (uint8_t)(tmnow.tm_min & 63);
    syncHeaterClock(true);
    server.send(200,"text/plain","OK_HEATER_TIME_NTP");
    return;
  }
  else if (a == "timer_save") {
    int d = constrain(server.arg("day").toInt(), 0, 6);
    dayTimers[d].enabled = (uint8_t) constrain(server.arg("en").toInt(), 0, 1);
    String slots = server.arg("slots");
    int pos = 0;
    for (int si=0; si<7; si++) {
      int next = slots.indexOf(';', pos);
      String part = (next>=0) ? slots.substring(pos,next) : (pos < (int)slots.length() ? slots.substring(pos) : "");
      if (part.length()) {
        int c1 = part.indexOf(':'); int c2 = part.indexOf(',', c1+1); int c3 = part.indexOf(',', c2+1);
        if (c1>0 && c2>c1) {
          dayTimers[d].slot[si].h = (uint8_t)constrain(part.substring(0,c1).toInt(),0,23);
          dayTimers[d].slot[si].m = (uint8_t)constrain(part.substring(c1+1,c2).toInt(),0,59);
          dayTimers[d].slot[si].temp = (uint8_t)constrain(part.substring(c2+1,(c3>c2?c3:part.length())).toInt(),0,35);
          dayTimers[d].slot[si].en = (c3>c2) ? (uint8_t)constrain(part.substring(c3+1).toInt(),0,1) : 1;
          dayTimers[d].slot[si].fired = false;
        }
      }
      if (next < 0) break;
      pos = next + 1;
    }
    markSavedTimerFired(d);
    dayTimers[d].lastDay = 255;
    saveTimer(d);
    server.send(200,"text/plain","OK_TIMER");
    return;
  }
  else if (a == "timers_save_all") {
    String days = server.arg("days");
    int dpos = 0;
    for (int d=0; d<7; d++) {
      int dnext = days.indexOf("||", dpos);
      String dpart = (dnext>=0) ? days.substring(dpos,dnext) : (dpos < (int)days.length() ? days.substring(dpos) : "");
      int bar = dpart.indexOf('|');
      if (bar >= 0) {
        dayTimers[d].enabled = (uint8_t)constrain(dpart.substring(0,bar).toInt(),0,1);
        String slots = dpart.substring(bar+1);
        int pos = 0;
        for (int si=0; si<7; si++) {
          int next = slots.indexOf(';', pos);
          String part = (next>=0) ? slots.substring(pos,next) : (pos < (int)slots.length() ? slots.substring(pos) : "");
          if (part.length()) {
            int c1 = part.indexOf(':'); int c2 = part.indexOf(',', c1+1); int c3 = part.indexOf(',', c2+1);
            if (c1>0 && c2>c1) {
              dayTimers[d].slot[si].h = (uint8_t)constrain(part.substring(0,c1).toInt(),0,23);
              dayTimers[d].slot[si].m = (uint8_t)constrain(part.substring(c1+1,c2).toInt(),0,59);
              dayTimers[d].slot[si].temp = (uint8_t)constrain(part.substring(c2+1,(c3>c2?c3:part.length())).toInt(),0,35);
              dayTimers[d].slot[si].en = (c3>c2) ? (uint8_t)constrain(part.substring(c3+1).toInt(),0,1) : 1;
              dayTimers[d].slot[si].fired = false;
            }
          }
          if (next < 0) break;
          pos = next + 1;
        }
      }
      markSavedTimerFired(d);
      dayTimers[d].lastDay = 255;
      saveTimer(d);
      if (dnext < 0) break;
      dpos = dnext + 2;
    }
    server.send(200,"text/plain","OK_TIMERS");
    return;
  }
  else if (a == "mqtt_save") {
    mqttEnabled = server.arg("en").toInt() ? true : false;
    mqttCtrl = mqttEnabled; // control follows MQTT enable
    mqttHost = server.arg("host"); mqttHost.trim();
    mqttPort = (uint16_t) constrain(server.arg("port").toInt(), 1, 65535);
    mqttUser = server.arg("user"); mqttUser.trim();
    String pw = server.arg("pass");
    mqttTopic = server.arg("topic"); mqttTopic.trim(); if(!mqttTopic.length()) mqttTopic = "heater/pmag8m6";
    prefs.putUChar("mqen", mqttEnabled?1:0);
    prefs.putUChar("mqctrl", mqttCtrl?1:0); // kept for compat
    prefs.putString("mqhost", mqttHost);
    prefs.putUShort("mqport", mqttPort);
    prefs.putString("mquser", mqttUser);
    if (pw.length()) { mqttPass = pw; prefs.putString("mqpass", mqttPass); }
    prefs.putString("mqtopic", mqttTopic);
    if (mqtt.connected()) mqtt.disconnect();
    nextMqttTry = 0;
    server.send(200, "text/plain", "OK_MQTT");
    return;
  }
  else if (a == "sms_save") {
    for (int i = 0; i < GSM_MAX_CONTACTS; i++) {
      String k = String(i);
      smsContacts[i].phone = server.arg("phone" + k);
      smsContacts[i].en = server.arg("en" + k) == "1";
      smsContacts[i].onStart = server.arg("start" + k) == "1";
      smsContacts[i].onStop = server.arg("stop" + k) == "1";
      smsContacts[i].onSet = server.arg("set" + k) == "1";
      smsContacts[i].onError = server.arg("error" + k) == "1";
    }
    if (server.hasArg("cmdStart")) smsCmdStart = server.arg("cmdStart");
    if (server.hasArg("cmdStop")) smsCmdStop = server.arg("cmdStop");
    if (server.hasArg("cmdStatus")) smsCmdStatus = server.arg("cmdStatus");
    if (server.hasArg("cmdSet")) smsCmdSet = server.arg("cmdSet");
    if (server.hasArg("cmdDelete")) smsCmdDelete = server.arg("cmdDelete");
    if (server.hasArg("cmdCredit")) smsCmdCredit = server.arg("cmdCredit");
    if (server.hasArg("cmdClear")) smsCmdClear = server.arg("cmdClear");
    if (server.hasArg("msgStart")) smsMsgStart = server.arg("msgStart");
    if (server.hasArg("msgStop"))  smsMsgStop  = server.arg("msgStop");
    if (server.hasArg("msgSet"))   smsMsgSet   = server.arg("msgSet");
    if (server.hasArg("msgError")) smsMsgError = server.arg("msgError");
    if (server.hasArg("msgStatus")) smsMsgStatus = server.arg("msgStatus");
    if (server.hasArg("msgDelete")) smsMsgDelete = server.arg("msgDelete");
    if (server.hasArg("msgCredit")) smsMsgCredit = server.arg("msgCredit");
    if (server.hasArg("msgClear")) smsMsgClear = server.arg("msgClear");
    if (server.hasArg("msgUnknown")) smsMsgUnknown = server.arg("msgUnknown");
    if (server.hasArg("creditCode")) smsCreditCode = server.arg("creditCode");
    if (server.hasArg("creditMsg")) smsCreditMsg = server.arg("creditMsg");
    if (server.hasArg("creditMode")) smsCreditMode = (uint8_t)constrain(server.arg("creditMode").toInt(), 0, 2);
    if (server.hasArg("creditPhone")) smsCreditPhone = server.arg("creditPhone");
    if (server.hasArg("creditReply")) smsCreditReply = server.arg("creditReply");
    saveSmsSettings();
    server.send(200, "text/plain", "OK_SMS");
    return;
  }
  else if (a == "sms_test") {
    String to = server.arg("phone");
    if (!to.length()) {
      for (int i = 0; i < GSM_MAX_CONTACTS; i++) {
        if (smsContacts[i].en && smsContacts[i].phone.length()) { to = smsContacts[i].phone; break; }
      }
    }
    if (!to.length()) { server.send(400, "text/plain", "NO_PHONE"); return; }
    bool ok = gsmSendSms(to, "Heater controller test SMS.");
    server.send(ok ? 200 : 502, "text/plain", ok ? "OK_SMS_TEST" : ("SMS_SEND_FAILED: " + lastSmsResult));
    return;
  }
  else if (a == "sms_delete") {
    gsmSendAt("AT+CMGD=1,4");
    server.send(200, "text/plain", "OK_SMS_DELETE");
    return;
  }
  else if (a == "sms_log_clear") {
    smsLogClear();
    gsmSendAt("AT+CMGD=1,4"); // also clear SIM memory
    server.send(200, "text/plain", "OK_SMS_LOG_CLEAR");
    return;
  }
  else if (a == "gsm_credit") {
    server.send(200, "text/plain", creditCheckNow(server.arg("code"), server.arg("phone")));
    return;
  }
  else if (a == "sms_inbox_read") {
    int n = gsmReadInbox();
    server.send(200, "text/plain", n < 0 ? "INBOX_FAIL" : (String("INBOX_READ ") + n));
    return;
  }
  else if (a == "sms_send") {
    String to = server.arg("phone");
    String text = server.arg("text");
    if (!to.length() || !text.length()) { server.send(400, "text/plain", "NO_PHONE_OR_TEXT"); return; }
    bool ok = gsmSendSms(to, text);
    server.send(ok ? 200 : 502, "text/plain", ok ? "OK_SMS_SENT" : ("SMS_SEND_FAILED: " + lastSmsResult));
    return;
  }
  else if (a == "gsm_reinit") {
    gsmInit();
    server.send(200, "text/plain", gsmModemReady ? "OK_GSM_READY" : "ERR_GSM_NO_ANSWER");
    return;
  }
  else if (a == "gsm_at") {
    String cmd = server.arg("cmd");
    if (!cmd.length()) { server.send(400, "text/plain", "NO_CMD"); return; }
    server.send(200, "text/plain", gsmAtDiag(cmd, 4000));
    return;
  }
  else if (a == "uart_on") { appCmd(0x01); smsNotify("start", "(web)"); }
  else if (a == "uart_off") { appCmd(0x02); smsNotify("stop", "(web)"); }
  else if (a == "vent_on") appCmd(0x09);
  else if (a == "vent_off") appCmd(0x02);
  else if (a == "pump_on") manuPump((uint8_t)server.arg("sec").toInt());
  else if (a == "pump_off") appCmd(0x02);
  else if (a == "query") handleLine("s");
  else if (a == "mode_auto") shortPara(0,0,0);
  else if (a == "mode_manual") shortPara(0,0,1);
  else if (a == "mode_startstop") shortPara(0,0,2);
  else if (a == "clear") appCmd(0x05);
  else if (a == "up") appCmd(0x03);
  else if (a == "down") appCmd(0x04);
  else if (a == "temp_fc") appCmd(0x08);
  else if (a == "temp_cf") appCmd(0x0A);
  else if (a == "rf_pair") appCmd(0x06);
  else if (a == "ok") appCmd(0x07);
  else if (a == "fw_succ") appCmd(0x0F);
  else if (a == "auto_report") sendRawHex("AA006502141ED095");
  else if (a == "set_temp") {
    uint8_t unit = (uint8_t)server.arg("unit").toInt();
    uint8_t val = (uint8_t)server.arg("value").toInt();
    shortPara(1, unit, val);
    startSmsSetConfirmation("", true, unit, val);
  }
  else if (a == "set_gear") shortPara(2, 0, (uint8_t)server.arg("value").toInt());
  else if (a == "set_tempdiff") { tempDiffUnit = (uint8_t)server.arg("unit").toInt(); tempDiff = (uint8_t)server.arg("value").toInt(); prefs.putUChar("tdiff", tempDiff); prefs.putUChar("tdiffu", tempDiffUnit); shortPara(4, tempDiffUnit, tempDiff); }
  else if (a == "set_timer") { uint8_t dh = (uint8_t)server.arg("dayhour").toInt(), mn = (uint8_t)server.arg("minute").toInt(); shortPara(3, dh, mn); lastClockDayHour = dh; lastClockMin = mn; heaterClockSynced = true; }
  else if (a == "raw") {
    if (!sendRawHex(server.arg("hex"))) { server.send(400, "text/plain", "BAD_HEX"); return; }
  }
  else if (a == "raw_crc") {
    String hex = server.arg("hex");
    hex.trim(); hex.replace(" ", "");
    if (!hex.length() || hex.length() % 2 || hex.length() > 48) { server.send(400, "text/plain", "BAD_HEX"); return; }
    int n = hex.length() / 2;
    uint8_t p[24];
    for (int i = 0; i < n; i++) {
      char c[3] = {hex[2*i], hex[2*i+1], 0};
      p[i] = (uint8_t)strtoul(c, nullptr, 16);
    }
    uint16_t crc = crc16xmodem(p, n);
    uint8_t out[26];
    memcpy(out, p, n);
    out[n] = crc >> 8;
    out[n+1] = crc & 0xFF;
    String full;
    for (int i = 0; i < n + 2; i++) {
      if (out[i] < 16) full += '0';
      full += String(out[i], HEX);
    }
    if (!sendRawHex(full)) { server.send(400, "text/plain", "BAD_HEX"); return; }
  }
  else { server.send(400, "text/plain", "UNKNOWN_ACTION"); return; }

  server.send(200, "text/plain", "OK " + a);
}

const char PAGE[] PROGMEM = R"HTML(<!doctype html>
<html lang="cs"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>Ovladač topení PM-AG-8M6</title>
<style>
:root{--bg:#101418;--panel:#1a2128;--fg:#e8eef5;--muted:#9fb0c0;--ok:#5ddc8a;--warn:#ffcc66;--bad:#ff7b7b;--accent:#6fb3ff}
*{box-sizing:border-box}body{margin:0;background:var(--bg);color:var(--fg);font:14px/1.45 system-ui,sans-serif}
header{padding:12px 16px;background:#18232c;border-bottom:1px solid #2b3945;display:flex;gap:12px;align-items:center;flex-wrap:wrap}
h1{font-size:17px;margin:0}.badge{padding:3px 9px;border-radius:20px;background:#25323d;color:var(--muted);font-size:12px}
.tabs,.langs,.subtabs{display:flex;gap:6px}.tabs{margin-left:auto}.tab.active,.subtab.active{background:#2f6b4c;color:#dfffe9;border-color:#4faf78}
.subtabs{margin-bottom:12px}.subpage{display:none}.subpage.active{display:block}
.lang{padding:4px 9px;font-size:12px}.lang.active{background:#6fb3ff;color:#101418;border-color:#9ccaff}
main{padding:14px 16px 40px;max-width:1100px;margin:auto}.page{display:none}.page.active{display:block}
.grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(150px,1fr));gap:8px;margin-bottom:14px}
.grid.main{grid-template-columns:repeat(auto-fit,minmax(130px,1fr))}
.hidden-ip{display:none}
.wifi-results{display:flex;flex-wrap:wrap;gap:6px;margin-top:8px}.wifi-results button{font-size:12px;padding:5px 8px}
.card{background:var(--panel);border:1px solid #2b3945;border-radius:9px;padding:10px}
.card .k{color:var(--muted);font-size:10px;text-transform:uppercase}.card .v{font-size:20px;font-weight:650;margin-top:3px;word-break:break-all}
.card .v.big{font-size:24px}.card .v.small{font-size:11px;font-weight:500;color:var(--muted)}
section{background:var(--panel);border:1px solid #2b3945;border-radius:9px;padding:12px;margin-bottom:12px}
h2{font-size:13px;margin:0 0 10px;color:var(--accent);text-transform:uppercase;letter-spacing:.7px}
.row{display:flex;flex-wrap:wrap;gap:7px;align-items:center}
button{background:#263541;color:var(--fg);border:1px solid #3a4b59;border-radius:6px;padding:7px 11px;cursor:pointer;font:inherit}
button:hover{background:#30414e}.safe{border-color:#2f6b4c;color:#a8f0c4}.caution{border-color:#7a5a1e;color:var(--warn)}.danger{border-color:#7a2f2f;color:#ffb3b3;background:#331f22}
label{color:var(--muted)}input,select{background:#12181e;color:var(--fg);border:1px solid #354654;border-radius:5px;padding:6px 8px;font:inherit;min-height:38px;box-sizing:border-box}
input:not([type=checkbox]),select{width:100%;min-width:120px;max-width:420px}
label>input:not([type=checkbox]),label>select{width:100%;max-width:420px}
.inpw input{max-width:none !important}
#tempSlider{max-width:260px !important}
.chk input[type=checkbox]{width:20px;min-width:20px;height:20px;padding:0}
input[type=number]{width:72px}
.note{color:var(--muted);font-size:12px;margin-top:7px}.err{color:var(--bad)}.ok{color:var(--ok)}.warn{color:var(--warn)}
.card .v.errtext{font-size:15px;line-height:1.25}
.help-block h3{font-size:14px;color:var(--warn);margin:14px 0 4px}.help-block p,.help-block li{margin:5px 0;color:#c9d6e2}.help-block ul{margin:5px 0 8px 18px;padding:0}
.help-block table{border-collapse:collapse;width:100%;margin:8px 0 14px;font-size:12px}.help-block th,.help-block td{border:1px solid #2b3945;padding:6px;vertical-align:top;text-align:left}.help-block th{background:#22303a;color:var(--accent)}
.inpw{position:relative;display:block}.inpw input{width:100%;padding-right:44px;min-height:38px}.inbtn{position:absolute;right:5px;top:50%;transform:translateY(-50%);height:24px;min-height:24px;padding:0 7px;border-radius:6px;border:1px solid #b9c6d6;background:#f4f7fb;color:#223;cursor:pointer;font-weight:700;white-space:nowrap;font-size:10px;line-height:24px;max-width:52px;overflow:hidden;text-overflow:ellipsis;display:inline-flex;align-items:center;justify-content:center;margin:0}.inunit{position:absolute;right:8px;top:50%;transform:translateY(-50%);display:inline-flex;gap:8px;align-items:center;font-size:13px;font-weight:700;color:#7b8794;user-select:none}
.uopt{cursor:pointer;padding:2px 0}.uopt.on{color:#17324d;text-decoration:underline;text-underline-offset:3px}
.uopt:hover{color:#17324d}
.unitval{color:#5f6f7f;padding:2px 0;font-weight:700;cursor:default;user-select:none}.inbtn:hover{background:#e8eef6}#toggleStaPass{width:28px;padding:0;font-size:13px}
.sig{display:inline-flex;align-items:flex-end;gap:2px;height:18px;vertical-align:middle;margin-right:6px}
.sig i{width:4px;background:#d5dce5;border-radius:1px;display:inline-block}
.sig i.on.r{background:#dc2626}.sig i.on.o{background:#f59e0b}.sig i.on.g{background:#16a34a}
.sig .s1{height:4px}.sig .s2{height:8px}.sig .s3{height:12px}.sig .s4{height:16px}
.chk{display:inline-flex;align-items:center;gap:10px;font-weight:700}.chk input[type=checkbox]{width:20px;height:20px;accent-color:#0b74de}
.tgrid{display:grid;grid-template-columns:repeat(auto-fit,minmax(310px,1fr));gap:10px}
.tday{background:#151e26;border:1px solid #2b3945;border-radius:8px;padding:10px}
.tday .dh{display:flex;align-items:center;justify-content:space-between;margin-bottom:8px;padding-bottom:6px;border-bottom:1px solid #2b3945}
.tday .dh .day-name{font-weight:700;font-size:14px;color:#d7e6f7}
.tday .dh .chk{font-size:12px;gap:6px}
.tday .dh .chk input,.tday .slot .chk input{width:16px;min-width:16px;height:16px}
.tday .slot{display:flex;align-items:center;gap:7px;margin:6px 0}
.tday .slot .sn{color:var(--muted);font-size:11px;min-width:12px}
.tday .slot input[type=text]{flex:1;min-width:0;max-width:none;width:auto;padding:4px 7px;min-height:32px;font-size:13px;text-align:center}
.tday .slot input[type=number]{flex:0 0 62px;width:62px;min-width:0;max-width:none;padding:4px 5px;min-height:32px;font-size:13px;text-align:center}
.tday .slot .u{color:var(--muted);font-size:12px;min-width:18px}
.tday.off{opacity:.55}
</style></head><body>
<header><h1 i18n="appTitle">Ovladač topení PM-AG-8M6</h1>
<div class="tabs"><button class="tab active" data-page="main" i18n="tabMain">Hlavní</button><button class="tab" data-page="settings" i18n="tabSettings">Nastavení</button><button class="tab" data-page="help" i18n="tabHelp">Nápověda</button></div>
<span id="ago" style="display:none">–</span></header>

<main class="page active" id="page-main">
<div class="card" style="display:flex;align-items:center;justify-content:space-between;gap:12px;margin:0 0 14px;flex-wrap:wrap">
  <div><div class="k" i18n="espTime">Aktuální čas</div><div class="v" id="f_main_time" style="font-size:26px">–</div></div>
  <span class="badge" id="f_day" style="font-size:16px;padding:7px 14px" i18n="dayLabel">Den</span>
</div>
<div class="grid main">
<div class="card"><div class="k" i18n="actualState">Aktuální stav</div><div class="v big" id="f_mode_label">–</div></div>
<div class="card"><div class="k" i18n="voltage">Napětí</div><div class="v big" id="f_V">–</div></div>
<div class="card"><div class="k" i18n="coreTemp">Teplota okolí</div><div class="v big" id="f_T">–</div></div>
<div class="card"><div class="k" i18n="shellTemp">Teplota hořáku</div><div class="v big" id="f_shell">–</div></div>
<div class="card"><div class="k" i18n="error">Chyba</div><div class="v big errtext" id="f_err">–</div></div>
</div>
<section><h2 i18n="targetTemp">Nastavená teplota</h2>
<div class="row" style="align-items:center;gap:10px">
  <span class="badge" id="tempSliderMin" style="min-width:52px;text-align:center">0 °C</span>
  <input id="tempSlider" type="range" min="0" max="35" value="25" step="1" style="flex:0 1 260px;min-width:140px;max-width:260px;accent-color:#0b74de;height:28px">
  <span class="badge" id="tempSliderMax" style="min-width:52px;text-align:center">35 °C</span>
  <span class="badge" id="tempSliderVal" style="min-width:84px;text-align:center;font-size:18px;font-weight:700;color:#17324d;background:#eaf3ff;border:1px solid #bfd7fb">25 °C</span>
</div>
<div class="note" id="tempSliderNote">Posuňte posuvník pro nastavení cílové teploty (odešle se automaticky).</div>
</section>
<section><h2 i18n="fullIgnition">Zapalování</h2><div class="row">
<button class="danger" data-a="uart_on" i18n="fullOn">Start</button><button class="safe" data-a="uart_off" i18n="fullOff">Stop</button>
</div><div class="note" i18n="fullNote">Použijte Stop pro zastavení kdykoli.</div></section>
</main>

<main class="page" id="page-settings">
<div class="subtabs"><button class="subtab active" data-sub="general" i18n="subGeneral">Obecné</button><button class="subtab" data-sub="temperature" i18n="subTemperature">Teplota</button><button class="subtab" data-sub="time" i18n="subTime">Čas / NTP</button><button class="subtab" data-sub="timers" i18n="subTimers">Časovače</button><button class="subtab" data-sub="wifi" i18n="subWifi">WiFi</button><button class="subtab" data-sub="mqtt" i18n="subMqtt">MQTT</button><button class="subtab" data-sub="sms" i18n="subSms">SMS</button><button class="subtab" data-sub="advanced" i18n="subAdvanced">Rozšířené</button></div>

<div class="subpage active" id="sub-general">
<section><h2 i18n="languageTitle">Jazyk / Language</h2>
<div class="row" style="align-items:center;gap:8px">
  <button type="button" class="lang" data-lang-switch="1">Čeština (CZ)</button>
  <button type="button" class="lang" data-lang-switch="0">English (EN)</button>
  <span class="note" style="margin:0" i18n="languageNote">Změní jazyk rozhraní a uloží se do ESP.</span>
</div></section>
<div class="grid">
<div class="card"><div class="k" i18n="fan">Ventilátor/otáčky</div><div class="v" id="f_fan">–</div></div>
<div class="card"><div class="k" i18n="pumpRaw">Čerpadlo</div><div class="v" id="f_pump">–</div></div>
<div class="card"><div class="k" i18n="ignition">Zapalování</div><div class="v" id="f_ign">–</div></div>
<div class="card"><div class="k" i18n="wifiSignal">WiFi signál</div><div class="v" id="f_rssi">–</div></div>
<div class="card"><div class="k" i18n="statusAge">Stáří stavu (s)</div><div class="v" id="f_ago">–</div></div>
</div>
<section><h2 i18n="basicControl">Základní ovládání</h2><div class="row">
<button class="safe" data-a="clear" i18n="clear">Vymazat chybu</button>
</div></section>
<section><h2 i18n="modes">Režimy</h2><div class="row">
<button class="safe" data-a="mode_auto" i18n="auto">Auto</button><button class="safe" data-a="mode_manual" i18n="manual">Manuál</button><button class="safe" data-a="mode_startstop" i18n="startStop">Start-stop</button>
</div></section>
<section><h2 i18n="otherParams">Ostatní parametry</h2>
<div class="row" style="align-items:center;gap:12px">
  <label style="min-width:70px"><span i18n="gear">Rychlost</span></label>
  <input id="gearValue" type="range" min="1" max="10" step="1" value="1" style="flex:0 1 200px;min-width:120px;max-width:200px;accent-color:#0b74de;height:28px">
  <span class="badge" id="gearValueLabel" style="min-width:44px;text-align:center;font-size:16px;font-weight:700">1</span>
</div>
</section>
<section><h2 i18n="passwordTitle">Webové heslo</h2>
<div class="row" style="margin-top:0"><label style="min-width:160px;max-width:220px;flex:0 0 auto"><span i18n="user">Uživatel</span> <input id="webUser" maxlength=32 autocomplete=username value="Admin" style="width:200px;min-width:160px;max-width:200px"></label></div>
<div class="row" style="margin-top:8px"><label style="min-width:160px;max-width:220px;flex:0 0 auto"><span i18n="newPass">Nové heslo</span> <input id="webPass" type=password maxlength=63 autocomplete=new-password style="width:200px;min-width:160px;max-width:200px"></label></div>
<div class="row" style="margin-top:8px"><label style="min-width:160px;max-width:220px;flex:0 0 auto"><span i18n="newPass2">Zopakovat heslo</span> <input id="webPass2" type=password maxlength=63 autocomplete=new-password style="width:200px;min-width:160px;max-width:200px"></label></div>
<div class="note" i18n="passNote">Výchozí přihlášení: Admin / 12345678. Uloží se automaticky, když se obě hesla shodují.</div></section>
</div>

<div class="subpage" id="sub-temperature">
<section><h2 i18n="setTemps">Nastavení teplot</h2>
<div class="row" style="align-items:end">
<label style="min-width:180px;max-width:240px;flex:0 0 auto"><span i18n="targetTemp">Nastavená teplota</span>
  <div class="inpw" style="width:120px">
    <input id="tempValue" type=number min=0 max=255 value=25 style="padding-right:44px;width:120px;min-width:120px;max-width:120px">
    <input type="hidden" id="tempUnit" value="0">
    <span class="inunit"><span class="unitval" id="tempUnitToggle">°C</span></span>
  </div>
</label>
</div>
<div class="row" style="margin-top:10px;align-items:end">
<label style="min-width:180px;max-width:240px;flex:0 0 auto"><span i18n="tempDiff">Diference Teploty</span>
  <div class="inpw" style="width:120px">
    <input id="diffValue" type=number min=0 max=255 value=5 style="padding-right:44px;width:120px;min-width:120px;max-width:120px">
    <input type="hidden" id="diffUnit" value="0">
    <span class="inunit"><span class="unitval" id="diffUnitToggle">°C</span></span>
  </div>
</label>
</div>
<div class="note" id="tempAutoNote"></div></section>
<section><h2 i18n="tempUnitTitle">Jednotka teploty</h2>
<div class="row">
<label style="min-width:140px;max-width:180px;flex:0 0 auto"><span i18n="tempUnitTitle">Jednotka teploty</span>
<select id="tempUnitSelect" style="width:84px;min-width:84px;max-width:84px"><option value="0">°C</option><option value="1">°F</option></select></label>
</div>
<div class="note" i18n="tempUnitNote">Přepne jednotku teploty na řadiči a přepočítá hodnoty.</div></section>
</div>

<div class="subpage" id="sub-time">
<section><h2 i18n="timeTitle">Čas</h2>
<div class="row" style="align-items:center;justify-content:space-between;gap:12px">
  <div>
    <div class="note" style="margin:0 0 4px 0" i18n="espTime">Aktuální čas</div>
    <div id="f_time" style="font-size:28px;font-weight:700;letter-spacing:0.3px;color:#e8eef5">–</div>
  </div>
</div>
</section>

<section><h2 i18n="timeManual">Ruční čas</h2>
<div class="row" style="align-items:end">
<label style="min-width:150px;max-width:200px;flex:1"><span i18n="hDay">Den</span> <select id="hDay"><option value="0" i18n="mon">Po</option><option value="1" i18n="tue">Út</option><option value="2" i18n="wed">St</option><option value="3" i18n="thu">Čt</option><option value="4" i18n="fri">Pá</option><option value="5" i18n="sat">So</option><option value="6" i18n="sun">Ne</option></select></label>
<label style="min-width:110px;max-width:150px;flex:1"><span i18n="hHour">Hodina</span> <input id="hHour" type=number min=0 max=23 value=0></label>
<label style="min-width:110px;max-width:150px;flex:1"><span i18n="hMinute">Minuta</span> <input id="hMinute" type=number min=0 max=59 value=0></label>
<div style="display:flex;align-items:end"><button class="safe" data-a="heater_time_set" i18n="apply">Nastavit</button></div>
</div>
<div class="note" i18n="timeManualNote">Nastavte den/hodinu/minutu ručně a stiskněte Nastavit.</div>
</section>

<section><h2 i18n="timePc">Synchronizace z tohoto zařízení</h2>
<div class="row" style="align-items:center;justify-content:space-between;gap:12px">
<div class="note" style="margin:0;flex:1" i18n="timePcNote">Použije čas telefonu/PC.</div>
<button class="safe" data-a="time_from_device" i18n="heaterTimeNow">Nastavit čas z tohoto zařízení</button>
</div>
</section>

<section><h2 i18n="timeNtp">NTP synchronizace</h2>
<div class="row" style="align-items:end">
<label style="min-width:220px;max-width:340px;flex:2"><span i18n="ntpServer">NTP server</span> <input id="ntpServer" maxlength=63 value="pool.ntp.org"></label>
<label class="chk" style="min-width:260px"><input id="tzAuto" type="checkbox" checked> <span i18n="tzAuto">Posun UTC podle NTP (automaticky, vč. letního času)</span></label>
<label style="min-width:150px;max-width:200px;flex:1"><span i18n="tz">Posun UTC (hodiny)</span> <input id="tzOffset" type=number min=-12 max=14 step="0.5" value=1></label>
<div style="display:flex;align-items:end"><button class="safe" data-a="heater_time_ntp" i18n="syncHeaterNtp">Synchronizovat nyní z NTP</button></div>
</div>
<div class="note" i18n="timeNtpNote">Nastavení NTP se ukládá automaticky. Synchronizuje hodiny.</div>
</section>
</div>

<div class="subpage" id="sub-timers">
<section><h2 i18n="timersTitle">Časovače</h2>
<div class="row" style="margin:0 0 10px 0;align-items:center">
  <label class="chk" style="min-width:220px"><input id="timerTime12" type="checkbox"> <span i18n="time12h">12hodinový čas (AM/PM)</span></label>
  <span class="note" i18n="timeFormatNote">Platí pro časy časovačů a aktuální čas.</span>
</div>
<div class="tgrid" id="timerRows"></div>
<div class="row" style="margin-top:10px;align-items:center;gap:10px"><button class="safe" id="timersSaveAll" i18n="save">Uložit</button><span class="note" id="timersSaveNote" style="margin:0"></span></div>
<div class="note" id="timerNote" i18n="timersNote">Pro každý den lze nastavit 1 čas zapnutí s cílovou teplotou (1. možnost nastaví teplotu a odešle Start), 5 změn teploty (zaškrtnutí, čas, cílová teplota °C) a 1 čas vypnutí (7. možnost odešle Stop). Uloženo v ESP po stisknutí Uložit.</div>
</section>
</div>

<div class="subpage" id="sub-wifi">
<section><h2 i18n="wifiTitle">WiFi / hostname / IP</h2>
<div class="row">
<label><span i18n="wifiMode">Režim</span> <select id="staMode"><option value=0 i18n="wifiApOnly">Přístupový bod (AP)</option><option value=1 i18n="wifiApSta">Klient (STA)</option></select></label>
</div>
<div class="row" style="margin-top:8px">
<label style="min-width:200px;max-width:300px;flex:0 0 auto"><span i18n="staSsid">STA SSID</span><div class="inpw" style="width:260px"><input id="staSsid" list="wifiList" maxlength=32 autocomplete=off style="padding-right:62px;width:260px;min-width:260px;max-width:260px"><button type="button" id="scanWifi" class="inbtn inbtn-scan" i18n="scanWifi">Hledat</button></div></label>
<label style="min-width:200px;max-width:300px;flex:0 0 auto"><span i18n="staPass">STA heslo</span><div class="inpw" style="width:260px"><input id="staPass" type=password maxlength=63 autocomplete=new-password placeholder="••••••••" style="padding-right:38px;width:260px;min-width:260px;max-width:260px"><button type="button" class="inbtn" id="toggleStaPass" title="Show / hide" data-i18n-title="showHide">👁</button></div></label>
</div>
<datalist id="wifiList"></datalist>
<div id="scanStatus" class="note"></div>
<div id="wifiResults" class="wifi-results"></div>
<div class="row" style="margin-top:8px">
<label style="min-width:180px;max-width:260px;flex:0 0 auto"><span i18n="hostname">Hostname</span> <input id="hostname" maxlength=31 value="heater-ctrl" autocomplete=off style="width:220px;min-width:180px;max-width:220px"></label>
</div>
<div class="row" style="margin-top:8px">
<div class="card" style="margin:0"><div class="k" i18n="staIp">STA IP</div><div class="v" id="f_sta_ip">–</div></div>
</div>
<div class="row" style="margin-top:8px"><label><span i18n="ipMode">IP adresa</span> <select id="ipMode"><option value=0 i18n="ipDhcp">Automatická (DHCP)</option><option value=1 i18n="ipStatic">Statická</option></select></label></div>
<div class="row" id="ipFields" style="margin-top:8px;display:none">
<label style="flex:0 0 auto"><span i18n="ipAddr">IP</span> <input id="ipAddr" maxlength=15 placeholder="192.168.1.50" style="width:160px;min-width:140px;max-width:160px"></label>
<label style="flex:0 0 auto"><span i18n="ipGw">Brána</span> <input id="ipGw" maxlength=15 placeholder="192.168.1.1" style="width:160px;min-width:140px;max-width:160px"></label>
<label style="flex:0 0 auto"><span i18n="ipMask">Maska</span> <input id="ipMask" maxlength=15 placeholder="255.255.255.0" style="width:160px;min-width:140px;max-width:160px"></label>
<label style="flex:0 0 auto"><span i18n="ipDns">DNS</span> <input id="ipDns" maxlength=15 placeholder="8.8.8.8" style="width:160px;min-width:140px;max-width:160px"></label>
</div>
<div class="row" style="margin-top:8px"><button class="caution" data-a="wifi_save" i18n="wifiSave">Uložit a restartovat</button></div>
</section>
</div>

<div class="subpage" id="sub-mqtt">
<section><h2 i18n="mqttTitle">MQTT</h2>
<div class="row" style="margin-top:0"><label class="chk"><input id="mqttEn" type="checkbox"> <span i18n="mqttEnable">Povolit</span></label></div>
<div class="row" style="margin-top:8px"><label style="min-width:180px;max-width:260px;flex:0 0 auto"><span i18n="mqttHost">Host</span> <input id="mqttHost" maxlength=63 placeholder="192.168.1.10" style="width:240px;min-width:180px;max-width:240px"></label></div>
<div class="row" style="margin-top:8px"><label style="min-width:180px;max-width:260px;flex:0 0 auto"><span i18n="mqttPort">Port</span> <input id="mqttPort" type=number min=1 max=65535 value=1883 style="width:120px;min-width:100px;max-width:120px"></label></div>
<div class="row" style="margin-top:8px"><label style="min-width:180px;max-width:260px;flex:0 0 auto"><span i18n="mqttUser">Uživatel</span> <input id="mqttUser" maxlength=63 style="width:240px;min-width:160px;max-width:240px"></label></div>
<div class="row" style="margin-top:8px"><label style="min-width:180px;max-width:260px;flex:0 0 auto"><span i18n="mqttPass">Heslo</span><div class="inpw" style="width:240px"><input id="mqttPass" type=password maxlength=63 autocomplete=new-password placeholder="••••••••" style="padding-right:38px;width:240px;min-width:160px;max-width:240px"><button type="button" class="inbtn" id="toggleMqttPass" title="Show / hide" data-i18n-title="showHide">👁</button></div></label></div>
<div class="row" style="margin-top:8px"><label style="min-width:180px;max-width:260px;flex:0 0 auto"><span i18n="mqttTopic">Základ topicu</span> <input id="mqttTopic" maxlength=63 value="heater/pmag8m6" style="width:240px;min-width:180px;max-width:240px"></label></div>
<div class="row" style="margin-top:10px"><button class="caution" data-a="mqtt_save" i18n="mqttSave">Uložit MQTT</button></div>
<div class="note" i18n="mqttNote">MQTT publikuje stav do &lt;topic&gt;/state a dostupnost do &lt;topic&gt;/availability, když je ESP připojeno k síti.</div>
<div class="row" style="margin-top:8px"><span class="badge" i18n="mqttStatus">MQTT</span><span class="badge" id="f_mq">–</span></div></section>
</div>

<div class="subpage" id="sub-sms">
<section><h2 i18n="smsTitle">SMS / GSM (SIM800L)</h2>
<div class="note" i18n="smsNote">SMS příkazy fungují jen z povolených telefonních čísel. Příkazy: start, stop, set/Teplota &lt;hodnota&gt;c/f (např. Teplota 22 nebo Teplota22), status, credit, delete, restart (vymazání chyby). Samotné „Teplota“ vrátí aktuální stav. Odpověď na nastavení uvádí teplotu potvrzenou topením. Odpověď na chybu obsahuje skutečný kód a název chyby. Bez povoleného kontaktu se nic neodesílá.</div>
<div class="row" style="margin-top:8px"><span class="badge" i18n="smsStatus">GSM</span><span class="badge" id="f_sms">–</span><span class="badge" style="margin-left:8px" i18n="smsLast">Poslední SMS</span><span class="badge" id="f_sms_last">–</span></div>
<section><h2 i18n="gsmDiagTitle">Diagnostika GSM</h2>
<div class="note" i18n="gsmDiagNote">Spustí AT kontroly SIM800L: modul, SIM, signál, síť a nastavení SMS. Během testu neposílejte SMS.</div>
<div class="row" style="margin-top:8px"><button type="button" id="gsmDiagBtn" class="safe" i18n="gsmDiagRun">Spustit diagnostiku</button><button type="button" id="gsmReinitBtn" class="caution" i18n="gsmReinit">Znovu inicializovat modem</button></div>
<div id="gsmDiagOut" class="note" style="white-space:pre-wrap;font-family:monospace;margin-top:8px">–</div>
</section>
<div id="smsContacts"></div>
<section><h2 i18n="smsLogTitle">Protokol přijatých SMS (posledních 50)</h2>
<div class="row" style="margin-top:8px"><button type="button" id="smsLogClear" class="caution" i18n="smsLogClear">Vymazat protokol</button></div>
<div id="smsLog" class="note" style="white-space:pre-wrap;font-family:monospace;margin-top:8px">–</div>
</section>
<section><h2 i18n="smsCommands">SMS příkazy (příchozí)</h2>
<div class="note" i18n="smsCommandsNote">Nastavte příkazová slova, která řadič přijímá přes SMS. Prázdné = výchozí. Příkaz „Set“ přijímá také: &lt;setCmd&gt; 22c / 72f.</div>
<div class="row" style="margin-top:8px"><label style="min-width:140px;max-width:220px;flex:0 0 auto"><span i18n="smsCmdStart">Příkaz Start</span> <input id="smsCmdStart" maxlength=20 style="width:160px;min-width:120px;max-width:160px" placeholder="start"></label><label style="min-width:140px;max-width:220px;flex:0 0 auto"><span i18n="smsCmdStop">Příkaz Stop</span> <input id="smsCmdStop" maxlength=20 style="width:160px;min-width:120px;max-width:160px" placeholder="stop"></label><label style="min-width:140px;max-width:220px;flex:0 0 auto"><span i18n="smsCmdStatus">Příkaz Status</span> <input id="smsCmdStatus" maxlength=20 style="width:160px;min-width:120px;max-width:160px" placeholder="status"></label></div>
<div class="row" style="margin-top:8px"><label style="min-width:140px;max-width:220px;flex:0 0 auto"><span i18n="smsCmdSet">Příkaz Nastavit</span> <input id="smsCmdSet" maxlength=20 style="width:160px;min-width:120px;max-width:160px" placeholder="set"></label><label style="min-width:140px;max-width:220px;flex:0 0 auto"><span i18n="smsCmdDelete">Příkaz Smazat</span> <input id="smsCmdDelete" maxlength=20 style="width:160px;min-width:120px;max-width:160px" placeholder="delete"></label><label style="min-width:140px;max-width:220px;flex:0 0 auto"><span i18n="smsCmdCredit">Příkaz Kredit</span> <input id="smsCmdCredit" maxlength=20 style="width:160px;min-width:120px;max-width:160px" placeholder="credit"></label><label style="min-width:140px;max-width:220px;flex:0 0 auto"><span i18n="smsCmdClear">Příkaz Vymazat chybu</span> <input id="smsCmdClear" maxlength=20 style="width:160px;min-width:120px;max-width:160px" placeholder="restart"></label></div>
</section>
<section><h2 i18n="smsMessages">Text odpovědí SMS</h2>
<div class="note" i18n="smsReplyNote">Upravte odpovědi. Zástupné symboly: {start} {stop} {status} {set} {credit} {delete} {state} (zapnuto/vypnuto) {credit} (poslední výsledek kreditu) {creditCode} {creditMsg} {result} (potvrzení nastavení) {error} (detail chyby) {ambientTemp} {heaterTemp} {intakeTemp} {outletTemp} {setTemp} {tempUnit} {voltage} {mode} {errName} {errCode}. Prázdná odpověď Status = automatický stav.</div>
<div class="row" style="margin-top:0"><label style="min-width:180px;max-width:420px;flex:0 0 auto"><span i18n="smsMsgStart">Odpověď Start</span> <input id="smsMsgStart" maxlength=160 style="width:360px;min-width:260px;max-width:360px"></label></div>
<div class="row" style="margin-top:8px"><label style="min-width:180px;max-width:420px;flex:0 0 auto"><span i18n="smsMsgStop">Odpověď Stop</span> <input id="smsMsgStop" maxlength=160 style="width:360px;min-width:260px;max-width:360px"></label></div>
<div class="row" style="margin-top:8px"><label style="min-width:180px;max-width:420px;flex:0 0 auto"><span i18n="smsMsgSet">Odpověď Nastavit</span> <input id="smsMsgSet" maxlength=160 style="width:360px;min-width:260px;max-width:360px"></label></div>
<div class="row" style="margin-top:8px"><label style="min-width:180px;max-width:420px;flex:0 0 auto"><span i18n="smsMsgError">Odpověď Chyba</span> <input id="smsMsgError" maxlength=160 style="width:360px;min-width:260px;max-width:360px"></label></div>
<div class="row" style="margin-top:8px"><label style="min-width:180px;max-width:420px;flex:0 0 auto"><span i18n="smsMsgStatus">Odpověď Status</span> <input id="smsMsgStatus" maxlength=160 style="width:360px;min-width:260px;max-width:360px" placeholder="(automatic)" data-i18n-ph="smsMsgStatusAuto"></label></div>
<div class="row" style="margin-top:8px"><label style="min-width:180px;max-width:420px;flex:0 0 auto"><span i18n="smsMsgDelete">Odpověď Smazat</span> <input id="smsMsgDelete" maxlength=160 style="width:360px;min-width:260px;max-width:360px"></label></div>
<div class="row" style="margin-top:8px"><label style="min-width:180px;max-width:420px;flex:0 0 auto"><span i18n="smsMsgCredit">Odpověď Kredit</span> <input id="smsMsgCredit" maxlength=160 style="width:360px;min-width:260px;max-width:360px" placeholder="Credit: {credit}" data-i18n-ph="smsMsgCreditPlaceholder"></label></div>
<div class="row" style="margin-top:8px"><label style="min-width:180px;max-width:420px;flex:0 0 auto"><span i18n="smsMsgClear">Odpověď Vymazat chybu</span> <input id="smsMsgClear" maxlength=160 style="width:360px;min-width:260px;max-width:360px" placeholder="Error cleared" data-i18n-ph="smsMsgClearPlaceholder"></label></div>
<div class="row" style="margin-top:8px"><label style="min-width:180px;max-width:420px;flex:0 0 auto"><span i18n="smsMsgUnknown">Odpověď Neznámý příkaz</span> <input id="smsMsgUnknown" maxlength=160 style="width:360px;min-width:260px;max-width:360px"></label></div>
</section>
<div class="row" style="margin-top:10px"><label style="min-width:180px;max-width:240px;flex:0 0 auto"><span i18n="smsCreditMode">Režim kontroly kreditu</span> <select id="smsCreditMode" style="width:200px;min-width:160px;max-width:200px"><option value=0 i18n="creditModeUssd">USSD kód</option><option value=1 i18n="creditModeSms">SMS zpráva</option><option value=2 i18n="creditModeDisable">Vypnuto</option></select></label></div>
<div class="row" id="creditPhoneWrap" style="margin-top:8px;display:none"><label style="min-width:180px;max-width:280px;flex:0 0 auto"><span i18n="smsCreditPhone">Číslo pro SMS kredit</span> <input id="smsCreditPhone" maxlength=32 placeholder="+420..." style="width:220px;min-width:180px;max-width:220px"></label></div>
<div class="row" id="creditCodeWrap" style="margin-top:8px"><label style="min-width:180px;max-width:420px;flex:0 0 auto"><span id="smsCreditValueLabel" i18n="smsCreditUssdCode">USSD kód</span> <input id="smsCreditCode" maxlength=160 value="*101*{phone}#" style="width:360px;min-width:260px;max-width:360px"></label></div>
<div class="note" id="smsCreditNote" style="margin-top:6px" i18n="smsCreditNote">Režim USSD: zobrazí se jen kód ({phone} použije první povolené číslo). Režim SMS: zobrazí se číslo a zpráva; odpověď se uloží jako {credit}. Vypnuto: žádná pole. Příkaz {credit} odpoví jednou zprávou s posledním uloženým výsledkem a spustí novou kontrolu. {creditCode} / {creditMsg} vloží kód/zprávu.</div>
<div class="note" style="margin-top:6px" i18n="smsPhoneNote">Pole pro číslo přijímá 2 a více znaků včetně * a # (krátké kódy).</div>
<div class="row" style="margin-top:10px"><button class="caution" data-a="sms_save" i18n="smsSave">Uložit SMS</button><button class="safe" id="smsCreditBtn" i18n="smsCreditCheck">Zkontrolovat kredit</button><button class="safe" id="smsInboxBtn" i18n="smsInboxRead">Načíst doručené zprávy</button><button class="safe" data-a="sms_delete" i18n="smsDelete">Smazat zprávy v SIM</button></div>
<div id="smsActionOut" class="note" style="white-space:pre-wrap;font-family:monospace;margin-top:8px">–</div>
</section></div>
<div class="subpage" id="sub-advanced">
<section><h2 i18n="advancedReadings">Rozšířené odečty</h2><div class="grid">
<div class="card"><div class="k" i18n="altitude">Nadmořská výška</div><div class="v" id="f_alt">–</div></div>
<div class="card"><div class="k" i18n="intakeTemp">Vstupní teplota</div><div class="v" id="f_in">–</div></div>
<div class="card"><div class="k" i18n="outletTemp">Výstupní teplota</div><div class="v" id="f_out">–</div></div>
<div class="card"><div class="k" i18n="machineRaw">Stroj surově</div><div class="v" id="f_machine">–</div></div>
<div class="card"><div class="k" i18n="runRaw">Běh surově</div><div class="v" id="f_run">–</div></div>
<div class="card"><div class="k" i18n="typeId">Typ ID</div><div class="v" id="f_type">–</div></div>
<div class="card"><div class="k" i18n="seq">Pořadí</div><div class="v" id="f_seq">–</div></div>
<div class="card"><div class="k" i18n="cfg">Konfigurační bajty</div><div class="v small" id="f_cfg">–</div></div>
<div class="card" style="grid-column:1/-1"><div class="k" i18n="rawFrame">Surový stavový rámec</div><div class="v small" id="f_raw">–</div></div>
<div class="card" style="grid-column:1/-1"><div class="k" i18n="statusBytes">Stavové bajty za F2</div><div class="v small" id="f_bytes">–</div></div>
</div></section>
<section><h2 i18n="advancedControl">Rozšířené ovládání</h2><div class="row">
<button class="safe" data-a="vent_on" i18n="ventOn">Větrání ON</button><button class="safe" data-a="vent_off" i18n="ventOff">Větrání OFF</button>
<button class="safe" data-a="uart_off">UART OFF</button><button class="safe" data-a="query" i18n="query">Dotaz</button>
</div></section>
<section><h2 i18n="otaTitle">OTA aktualizace</h2>
<div class="note" i18n="otaNote">Nahrajte firmware (.bin) pro tento ESP32-C3. Nechte topení vypnuté/pohotovost a během aktualizace nevypínejte napájení.</div>
<div class="row" style="margin-top:8px"><a class="tab" href="/update" style="text-decoration:none;display:inline-block" i18n="otaOpen">Otevřít OTA aktualizaci</a><span class="badge" id="otaStatus">nečinná</span></div>
</section>
<section><h2 i18n="oilAdvanced">Čerpadlo / rozšířené</h2><div class="row">
<label><span i18n="seconds">Sekundy</span> <input id="pumpSec" type=number min=20 max=120 value=20></label>
<button class="caution" data-a="pump_on" i18n="pumpOn">Manuální čerpadlo ON</button><button class="safe" data-a="pump_off" i18n="pumpOff">Čerpadlo OFF</button>
<button class="safe" data-a="auto_report" i18n="autoReport">Auto-hlášení</button><button class="safe" data-a="ok">CMD_OK</button><button class="safe" data-a="rf_pair" i18n="rfPair">RF párování</button>
</div><div class="note" i18n="pumpNote">Používá rámec aplikace 0x62 (20–120 s). Čerpadlo může čerpat palivo.</div></section>
</div>
</main>

<main class="page" id="page-help">
<section class="help-block" data-help-lang="1">
<h3>Hlavní stránka – odečty</h3><ul>
<li><b>Aktuální stav</b> – režim řadiče ze stavového rámce: pohotovost, větrání, zapalování, chyba atd.</li>
<li><b>Napětí</b> – napájecí napětí řadiče ze stavového rámce.</li>
<li><b>Teplota okolí / Teplota hořáku</b> – dekódované teploty v desetinách stupně.</li>
<li><b>Chyba</b> – kód chyby. Nula znamená bez chyby.</li>
</ul>
<h3>Hlavní stránka – ovládání</h3><ul>
<li><b>Nastavená teplota (posuvník)</b> – nastaví cílovou teplotu topení (0–35 °C / 32–95 °F). Odešle se automaticky po změně.</li>
<li><b>Start</b> – odešle UART CMD_ON (0x01). Spustí skutečné zapalování.</li>
<li><b>Stop</b> – odešle UART CMD_OFF (0x02). Zastaví topení a vrátí do klidového stavu. Použijte pro přerušení.</li>
</ul>
<h3>Nastavení – Obecné</h3><ul>
<li><b>Jazyk (CZ / EN)</b> – přepne jazyk rozhraní a uloží se do ESP.</li>
<li><b>Ventilátor/otáčky, Čerpadlo, Zapalování, Nadmořská výška, Stáří stavu (s)</b> – diagnostické hodnoty ze stavového rámce.</li>
<li><b>Vymazat chybu</b> – odešle CMD_CLEAR. Použijte až po odstranění příčiny.</li>
<li><b>Auto / Manuál / Start-stop</b> – volba režimu. Start-stop je termostat a může později sám znovu zapnout.</li>
<li><b>Rychlost (gear 1–10)</b> – výkon/otáčky; odesílá se automaticky po změně.</li>
<li><b>Webové heslo</b> – výchozí přihlášení Admin / 12345678. Nové heslo se uloží automaticky, když se obě pole shodují.</li>
</ul>
<h3>Nastavení – Teplota</h3><ul>
<li><b>Nastavená teplota</b> – číselné zadání cílové teploty (0–35 °C / 32–95 °F), odesílá se automaticky.</li>
<li><b>Diference Teploty</b> – hystereze pro režim start-stop / termostat, odesílá se automaticky.</li>
<li><b>Jednotka teploty (°C / °F)</b> – přepne jednotku na řadiči topení a přepočítá zobrazené hodnoty.</li>
</ul>
<h3>Nastavení – Čas / NTP</h3><ul>
<li><b>Aktuální čas</b> – čas ESP, který používají časovače.</li>
<li><b>Ruční nastavení času (Den / Hodina / Minuta) + Nastavit</b> – nastaví interní hodiny topení i čas ovladače. Použije se až po stisknutí tlačítka <b>Nastavit</b>; poté se hodiny topení průběžně synchronizují s časem ovladače.</li>
<li><b>Nastavit čas z tohoto zařízení</b> – nastaví čas ESP i hodiny topení podle telefonu/PC.</li>
<li><b>NTP server / Posun UTC (hodiny)</b> – synchronizace času ESP z internetu (vyžaduje AP+STA). Nastavení se ukládá automaticky.</li>
<li><b>Synchronizovat nyní z NTP</b> – nastaví hodiny topení podle NTP času ESP.</li>
</ul>
<h3>Nastavení – Časovače</h3><ul>
<li>Časovače běží v ESP a ukládají se do paměti ESP (nikoli do nativních časovačů topení). Pro každý den lze nastavit 1. možnost Start (s cílovou teplotou), 5 změn teploty a 7. možnost Vypnout.</li>
<li>Pro každý den (Po–Ne) lze zapnout a nastavit až <b>5 změn teploty</b> (zaškrtnutí, čas, cílová teplota °C). V daný čas ESP odešle do topení nastavenou teplotu přes UART.</li>
<li><b>1. možnost – Start</b> (zaškrtnutí + čas + cílová teplota °C) v daný čas nastaví teplotu a odešle příkaz Start (spustí topení), <b>7. možnost – Vypnout</b> odešle příkaz Stop. Zaškrtnutím <b>Zapnuto</b> aktivujete den; nastavení se uloží po stisknutí <b>Uložit</b> dole.</li>
<li><b>12hodinový čas (AM/PM)</b> – mění jen zobrazení časovačů a aktuálního času; uložené hodnoty zůstávají ve 24h formátu.</li>
</ul>
<h3>Nastavení – WiFi</h3><ul>
<li><b>Režim</b>: Přístupový bod (AP) nebo Klient (STA) = AP + STA. Vlastní AP <code>heater-XXXXXX</code> zůstává vždy zapnutý.</li>
<li><b>STA SSID / STA heslo / Hledat</b> – připojení k domácí WiFi (volitelné).</li>
<li><b>Hostname</b> – název zařízení v síti, dostupný také jako http://&lt;hostname&gt;.local.</li>
<li><b>IP adresa</b> – Automatická (DHCP) nebo Statická (IP / Brána / Maska / DNS).</li>
<li><b>Uložit a restartovat</b> – uloží nastavení a restartuje ESP. WiFi počítače se nikdy nemění.</li>
</ul>
<h3>Nastavení – MQTT</h3><ul>
<li><b>Povolit, Host, Port, Uživatel, Heslo, Základ topicu</b> – konfigurace MQTT brokeru. Stav se publikuje do &lt;topic&gt;/state a dostupnost do &lt;topic&gt;/availability.</li>
<li><b>Uložit MQTT</b> – uloží nastavení.</li>
</ul>
<h3>Nastavení – SMS / GSM (pouze verze SIM800L)</h3><ul>
<li><b>Povolená čísla</b> – max. 10 telefonů; pro každý lze nastavit Zapnuto, Start, Stop, Set, Chyba a tlačítko Test.</li>
<li><b>Příkazy (příchozí)</b> – výchozí: start, stop, status, set/Teplota &lt;hodnota&gt;c/f, delete, credit, restart (vymazání chyby). Lze upravit. Samotné „Teplota“ vrátí stav.</li>
<li><b>Text odpovědí SMS</b> – šablony se zástupnými značkami {start} {stop} {status} {set} {credit} {delete} {state} {creditCode} {creditMsg} {result} {error} {ambientTemp} {heaterTemp} {intakeTemp} {outletTemp} {setTemp} {tempUnit} {voltage} {mode} {errName} {errCode}. Prázdná odpověď Status = automatický stav.</li>
<li><b>Režim kontroly kreditu</b> – USSD kód / SMS zpráva / Vypnuto; tlačítko <b>Zkontrolovat kredit</b>.</li>
<li><b>Uložit SMS, Načíst doručené zprávy, Smazat zprávy v SIM, Vymazat protokol</b> – správa SMS.</li>
<li><b>Diagnostika GSM / Znovu inicializovat modem</b> – kontrola modemu, SIM, sítě a signálu. Pokud modem neodpovídá, má chybu SIM nebo není registrován v síti, ovladač ho po <b>30 s</b> automaticky znovu inicializuje.</li>
<li>SMS <b>start</b>: pokud se topení do 12 s nespustí, odešle se <b>Odpověď Chyba</b> s detailem.</li>
</ul>
<h3>Nastavení – Rozšířené</h3><ul>
<li><b>Rozšířené odečty</b> – Nadmořská výška, Vstupní/Výstupní teplota, Stroj surově, Běh surově, Typ ID, Pořadí, Konfigurační bajty, Surový stavový rámec, Stavové bajty za F2.</li>
<li><b>Větrání ON / OFF, UART OFF, Query</b> – Query spustí hlášení stavu každou 1 s (není to jednorázový dotaz).</li>
<li><b>Manuální čerpadlo ON (20–120 s) / Čerpadlo OFF</b> – čerpadlo může čerpat palivo.</li>
<li><b>Auto-report, CMD_OK, RF párování</b> – servisní/protokolové příkazy, pro běžné ovládání nepotřebné.</li>
<li><b>OTA aktualizace</b> – nahrání firmwaru .bin pro ESP32-C3; během nahrávání nevypínejte napájení.</li>
</ul>
<h3 i18n="errorTableTitle">KOMPLETNÍ TABULKA CHYBOVÝCH HLÁŠENÍ AUTODIAGNOSTIKY NA LCD DISPLEJI</h3>
<table><thead><tr><th>Kód</th><th>Význam poruchy</th><th>Nejčastější příčina a přesný postup odstranění uživatelem</th></tr></thead><tbody>
<tr><td>E-01</td><td>Podpětí napájení</td><td>Napětí kleslo při rozžhavení svíčky (10–13 A) pod mez (10,5 V u 12V / 21 V u 24V sítě). Dobijte baterii, připojte vodiče přímo na póly baterie přes 20A pojistku (ne do autozapalovače!) nebo použijte síť 230 V.</td></tr>
<tr><td>E-02</td><td>Přepětí napájení</td><td>Napětí překročilo povolený limit (např. 12V topení připojeno na 24V kamion nebo pulzní nabíječku v režimu Boost/Recond). Ihned odpojte a připojte ke správnému zdroji (12 V / 24 V DC)!</td></tr>
<tr><td>E-03</td><td>Porucha žhavicí svíčky</td><td>Povolený konektor keramické žhavicí svíčky na řídicí jednotce ECU nebo přerušená/zkratovaná svíčka. Ve vypnutém a vychladlém stavu zkontrolujte konektor svíčky.</td></tr>
<tr><td>E-04</td><td>Porucha palivového čerpadla</td><td>Nedocvaknutý či zoxidovaný 2pinový konektor pulzního čerpadla, přerušený vodič nebo zablokovaný pístek nečistotou. Zkontrolujte konektor čerpadla a čistotu nafty.</td></tr>
<tr><td>E-05</td><td>Přehřátí komory (&gt; 270 °C)</td><td>Zablokovaná zadní sací mřížka ventilátoru, přiražení ke stěně nebo skřípnutá/uzavřená horkovzdušná hadice. Uvolněte proudění vzduchu a nechte agregát 15 minut vychladnout.</td></tr>
<tr><td>E-06</td><td>Závada motoru dmychadla</td><td>Cizí předmět drhne o lopatky ventilátoru nebo porucha Hallova snímače otáček. Ve vypnutém stavu zkontrolujte zadní mřížkou volné otáčení oběžného kola.</td></tr>
<tr><td>E-07</td><td>Chyba komunikace LCD</td><td>Povolený 3pinový konektor propojovacího kabelu mezi LCD panelem a řídicí jednotkou ECU. Zkontrolujte zacvaknutí konektoru.</td></tr>
<tr><td>E-08</td><td>Vyhasnutí / nezapálení plamene</td><td>1) Prázdná nádrž nebo vzduch v hadičce → dolijte naftu a spusťte ruční odvzdušnění H-ON (Str. 4). 2) Zatuhlá letní nafta v mrazu → natankujte zimní naftu. 3) Ucpaný výfuk či sání sněhem/listím.</td></tr>
<tr><td>E-09</td><td>Porucha čidla teploty</td><td>Uvolněný konektor nebo přerušený vodič kombinovaného teplotního snímače na hliníkovém těle výměníku.</td></tr>
<tr><td>E-10</td><td>Selhání startu (2 pokusy)</td><td>Dva neúspěšné pokusy o zážeh po sobě (nedotekla nafta nebo zakarbonované sítko svíčky). Odvzdušněte palivo (H-ON), zkontrolujte filtr a průchodnost výfuku.</td></tr>
</tbody></table>
</section>

<section class="help-block" data-help-lang="0" style="display:none">
<h3>Main page – readings</h3><ul>
<li><b>Current state</b> – controller mode from the status frame: standby, ventilation, ignition, error, etc.</li>
<li><b>Voltage</b> – controller supply voltage from the status frame.</li>
<li><b>Ambient temp / Burner temp</b> – decoded temperatures in tenths of a degree.</li>
<li><b>Error</b> – error code; zero means no error.</li>
</ul>
<h3>Main page – controls</h3><ul>
<li><b>Set temperature (slider)</b> – sets the heater target temperature (0–35 °C / 32–95 °F). Sent automatically on change.</li>
<li><b>Start</b> – sends UART CMD_ON (0x01). Starts real ignition.</li>
<li><b>Stop</b> – sends UART CMD_OFF (0x02). Stops the heater and returns to standby.</li>
</ul>
<h3>Settings – General</h3><ul>
<li><b>Language</b> – switch CZ / EN; saved in ESP immediately.</li>
<li><b>Fan / speed, Pump, Ignition, Altitude, Status age (s)</b> – diagnostic values from the status frame.</li>
<li><b>Clear error</b> – sends CMD_CLEAR. Use only after fixing the cause.</li>
<li><b>Auto / Manual / Start-stop</b> – operating mode selection. Start-stop is a thermostat and may reignite automatically.</li>
<li><b>Gear (1–10)</b> – fan speed/power; sent automatically on change.</li>
<li><b>Web password</b> – default login Admin / 12345678. A new password is saved automatically when both fields match.</li>
</ul>
<h3>Settings – Temperature</h3><ul>
<li><b>Set temperature</b> – numeric target temperature (0–35 °C / 32–95 °F), sent automatically.</li>
<li><b>Temp difference</b> – hysteresis for start-stop / thermostat mode, sent automatically.</li>
<li><b>Temperature unit (°C / °F)</b> – switches the controller unit and recalculates displayed values.</li>
</ul>
<h3>Settings – Time / NTP</h3><ul>
<li><b>Current time</b> – ESP time used by the timers.</li>
<li><b>Manual time setting (Day / Hour / Minute) + Set</b> – sets both the heater internal clock and the ESP time. Applied only when <b>Set</b> is pressed; afterwards the heater clock is kept in sync with the ESP clock.</li>
<li><b>Set time from this device</b> – sets ESP time and the heater clock from your phone/PC.</li>
<li><b>NTP server / UTC offset (hours)</b> – synchronizes ESP time from the internet (requires AP+STA). Saved automatically.</li>
<li><b>Sync now from NTP</b> – sets the heater clock from ESP NTP time.</li>
</ul>
<h3>Settings – Timers</h3><ul>
<li>Timers run in ESP and are stored in ESP NVS (heater-native timers are not used). Each day supports a 1st Start option (with target temperature), 5 temperature changes and a 7th Off option (Stop).</li>
<li>For each day <b>Mon–Sun</b> you can enable up to <b>5 temperature changes</b>: each has an <b>enable checkbox</b>, <b>time</b> and <b>target temperature (°C)</b>. At the scheduled time ESP sends the target temperature over UART.</li>
<li>The <b>1st option – Start</b> (checkbox + time + target temperature °C) sets the temperature and sends a Start command (starts the heater) at the scheduled time; the <b>7th option – Off</b> sends a Stop command. Enable the day with <b>Enabled</b>; click <b>Save</b> at the bottom to store the whole week.</li>
<li><b>12-hour time (AM/PM)</b> – changes display only; stored values stay in 24-hour <code>HH:MM</code>.</li>
</ul>
<h3>Settings – WiFi</h3><ul>
<li><b>Mode</b>: Access Point (AP) or Client (STA) = AP + STA. The own AP <code>heater-XXXXXX</code> always stays on.</li>
<li><b>STA SSID / STA password / Scan</b> – optional home WiFi connection.</li>
<li><b>Hostname</b> – network name, also available as http://&lt;hostname&gt;.local.</li>
<li><b>IP address</b> – Automatic (DHCP) or Static (IP / Gateway / Mask / DNS).</li>
<li><b>Save &amp; reboot</b> – saves settings and reboots ESP. Your PC's WiFi is never changed.</li>
</ul>
<h3>Settings – MQTT</h3><ul>
<li><b>Enable, Host, Port, User, Password, Base topic</b> – MQTT broker configuration. State is published to &lt;topic&gt;/state and availability to &lt;topic&gt;/availability.</li>
<li><b>Save MQTT</b> – saves the settings.</li>
</ul>
<h3>Settings – SMS / GSM (SIM800L version only)</h3><ul>
<li><b>Allowed phones</b> – up to 10 numbers; each with Enabled, Start, Stop, Set, Error flags and a Test button.</li>
<li><b>Incoming commands</b> – defaults: start, stop, status, set/Teplota &lt;value&gt;c|f, delete, credit, restart (clear error). Configurable. Bare <code>Teplota</code> returns the current status.</li>
<li><b>SMS reply text</b> – templates with placeholders {start} {stop} {status} {set} {credit} {delete} {state} {creditCode} {creditMsg} {result} {error} {ambientTemp} {heaterTemp} {intakeTemp} {outletTemp} {setTemp} {tempUnit} {voltage} {mode} {errName} {errCode}. Empty Status reply = automatic status.</li>
<li><b>Credit check mode</b> – USSD code / SMS message / Disabled; <b>Check credit</b> button.</li>
<li><b>Save SMS, Read inbox, Delete SIM messages, Clear log</b> – SMS management.</li>
<li><b>GSM diagnostic / Reinit modem</b> – checks modem, SIM, network and signal. If the modem stops responding, has a SIM error or is not registered to the network, the controller automatically reinitialises it after <b>30 s</b>.</li>
<li>SMS <b>start</b>: if the heater does not start within 12 s, the configured <b>Error reply</b> is sent with details.</li>
</ul>
<h3>Settings – Advanced</h3><ul>
<li><b>Advanced readings</b> – Altitude, Intake/Outlet temperature, Machine raw, Run raw, Type ID, Sequence, Config bytes, Raw status frame, Status bytes after F2.</li>
<li><b>Ventilation ON / OFF, UART OFF, Query</b> – Query starts 1 s periodic status reporting (not a one-shot request).</li>
<li><b>Manual pump ON (20–120 s) / Pump OFF</b> – the pump can move fuel.</li>
<li><b>Auto-report, CMD_OK, RF pair</b> – service/protocol commands, not needed for normal operation.</li>
<li><b>OTA update</b> – upload a .bin firmware for ESP32-C3; do not power off during the upload.</li>
</ul>
</section>

<section class="help-block">
<h3 i18n="languageTitle">Jazyk / Language</h3><p i18n="helpLanguageNote">Jazyk CZ/EN lze přepnout v Nastavení → Obecné.</p>
<div class="note small" i18n="errorTableNote">Popisy poruch výrobce níže jsou ponechány v původním českém znění.|The manufacturer diagnostic descriptions below are kept in their original Czech wording.</div>
</section>
</main>
<script>
const I18N={appTitle:'Heater controller PM-AG-8M6|Ovladač topení PM-AG-8M6',languageTitle:'Language|Jazyk',languageNote:'Switches the interface language and saves it in ESP.|Změní jazyk rozhraní a uloží se do ESP.',errorTableTitle:'COMPLETE AUTODIAGNOSTICS ERROR TABLE ON LCD DISPLAY|KOMPLETNÍ TABULKA CHYBOVÝCH HLÁŠENÍ AUTODIAGNOSTIKY NA LCD DISPLEJI',helpLanguageNote:'Switch between CZ and EN in Settings → General.|Jazyk CZ/EN lze přepnout v Nastavení → Obecné.',errorTableNote:'The manufacturer diagnostic descriptions below are kept in their original Czech wording.|Popisy poruch výrobce níže jsou ponechány v původním českém znění.',apply:'Set|Nastavit',sent:'sent|odesláno',tmEnable:'Enabled|Zapnuto',tempDiff:'Temp difference|Diference Teploty',na:'N/A|N/A',off:'Off|Vypnuto',sending:'Sending...|Odesílání...',smsMsgStart:'Start reply|Odpověď Start',smsMsgStop:'Stop reply|Odpověď Stop',smsMsgSet:'Set reply|Odpověď Nastavit',smsMsgError:'Error reply|Odpověď Chyba',timeManual:'Manual time|Ruční nastavení času',timePc:'Sync from this device|Synchronizace z tohoto zařízení',timeNtp:'NTP sync|NTP synchronizace',timeManualNote:'Set day/hour/minute manually and press Set. The heater clock is then kept in sync with this time every minute.|Nastavte den/hodinu/minutu ručně a stiskněte Nastavit. Hodiny topení se pak každou minutu synchronizují s tímto časem.',timePcNote:'Uses your phone/PC time.|Použije čas telefonu/PC.',timeNtpNote:'NTP settings are saved automatically. The heater clock is synced with the ESP clock every minute.|Nastavení NTP se ukládá automaticky. Hodiny topení se každou minutu synchronizují s časem ESP.',mon:'Mon|Po',tue:'Tue|Út',wed:'Wed|St',thu:'Thu|Čt',fri:'Fri|Pá',sat:'Sat|So',sun:'Sun|Ne',
tabMain:'Main|Hlavní',tabSettings:'Settings|Nastavení',tabHelp:'Help|Nápověda',
actualState:'Actual state|Aktuální stav',voltage:'Voltage|Napětí',coreTemp:'Ambient temp|Teplota okolí',shellTemp:'Burner temp|Teplota hořáku',intakeTemp:'Intake temp|Vstupní teplota',outletTemp:'Outlet temp|Výstupní teplota',error:'Error|Chyba',
fullIgnition:'Ignition|Zapalování',fullOn:'Start|Start',fullOff:'Stop|Stop',fullNote:'Use Stop to stop at any time.|Použijte Stop pro zastavení kdykoli.',
setTemps:'Set temperatures|Nastavení teplot',targetTemp:'Set temperature|Nastavená teplota',unit:'Unit|Jednotka',targetRaw:'Target raw|Cílová surová',setTarget:'Set target temp|Nastavit cílovou teplotu',diffUnit:'Diff unit|Jednotka rozdílu',diffRaw:'Diff raw|Rozdíl surový',setDiff:'Set temp difference|Nastavit rozdíl teplot',
fan:'Fan/RPM|Ventilátor/otáčky',pumpRaw:'Pump|Čerpadlo',ignition:'Ignition|Zapalování',altitude:'Altitude|Nadmořská výška',machineRaw:'Machine raw|Stroj surově',runRaw:'Run raw|Běh surově',typeId:'Type ID|Typ ID',seq:'Seq|Pořadí',cfg:'Config bytes|Konfigurační bajty',statusAge:'Status age (s)|Stáří stavu (s)',
subGeneral:'General|Obecné',subTemperature:'Temperature|Teplota',subWifi:'WiFi|WiFi',subAdvanced:'Advanced|Rozšířené',advancedReadings:'Advanced readings|Rozšířené odečty',advancedControl:'Advanced control|Rozšířené ovládání',otaTitle:'OTA update|OTA aktualizace',otaNote:'Upload firmware (.bin) for this ESP32-C3. Keep heater OFF/standby and do not power off during update.|Nahrajte firmware (.bin) pro tento ESP32-C3. Nechte topení vypnuté/pohotovost a během aktualizace nevypínejte napájení.',otaOpen:'Open OTA update|Otevřít OTA aktualizaci',rawFrame:'Raw status frame|Surový stavový rámec',statusBytes:'Status bytes after F2|Stavové bajty za F2',
subTimers:'Timers|Časovače',heaterClockTitle:'Heater clock|Hodiny topení',hDay:'Day|Den',hHour:'Hour|Hodina',hMinute:'Minute|Minuta',setHeaterClock:'Set heater clock|Nastavit hodiny topení',heaterTimeNow:'Set time from this device|Nastavit čas z tohoto zařízení',heaterClockNote:'Sets the heater internal clock via UART. Does not change ESP time.|Nastaví interní hodiny topení přes UART. Nemění čas ESP.',timeTitle:'Time|Čas',ntpServer:'NTP server|NTP server',tz:'UTC offset (hours)|Posun UTC (hodiny)',tzAuto:'UTC offset from NTP (auto DST)|Posun UTC podle NTP (automaticky, vč. letního času)',saveTime:'Save NTP settings|Uložit NTP',setLocalTime:'Set ESP time from this device|Nastavit čas ESP z tohoto zařízení',espTime:'Current time|Aktuální čas',dayLabel:'Day|Den',heaterEspSame:'Heater + ESP|Topení + ESP',statusAgo:'Status age|Stáří stavu',reading:'Reading...|Načítání...',readFailed:'Read failed|Čtení selhalo',saving:'Saving...|Ukládání...',saved:'Saved|Uloženo',saveFailed:'Save failed|Uložení selhalo',manualTimeApplied:'Manual time applied|Ruční čas použit',ntpSaved:'NTP settings saved|Nastavení NTP uloženo',timeSetFromDevice:'Time set from device|Čas nastaven z tohoto zařízení',enabled:'Enabled|Zapnuto',timersTitle:'Timers|Časovače',tmOff:'Off|Vypnout',tmStart:'Start|Spustit',timersNote:'For each day you can enable 1 start time with target temperature (1st option sets the temperature and sends Start), 5 temperature changes (checkbox, time, target temperature °C) and 1 off time (7th option sends Stop). Saved in ESP after pressing Save.|Pro každý den lze nastavit 1 čas zapnutí s cílovou teplotou (1. možnost nastaví teplotu a odešle Start), 5 změn teploty (zaškrtnutí, čas, cílová teplota °C) a 1 čas vypnutí (7. možnost odešle Stop). Uloženo v ESP po stisknutí Uložit.',time12h:'12-hour time (AM/PM)|12hodinový čas (AM/PM)',timeFormatNote:'Applies to timer times and the current time.|Platí pro časy časovačů a aktuální čas.',tmDisabled:'Disabled|Vypnuto',tmOnce:'Once|Jednou',tmRepeat:'Repeat|Opakovat',save:'Save|Uložit',tmEnable:'Enabled|Zapnuto',passwordTitle:'Web password|Webové heslo',user:'User|Uživatel',newPass:'New password|Nové heslo',newPass2:'Repeat password|Zopakovat heslo',savePass:'Save password|Uložit heslo',passNote:'Default login: Admin / 12345678. Saves automatically when both password fields match.|Výchozí přihlášení: Admin / 12345678. Uloží se automaticky, když se obě hesla shodují.',
subTime:'Time / NTP|Čas / NTP',subMqtt:'MQTT|MQTT',ntpSyncTitle:'NTP / auto sync|NTP / auto synchronizace',syncHeaterNtp:'Sync now from NTP|Synchronizovat nyní z NTP',wifiSignal:'WiFi signal|WiFi signál',
mqttTitle:'MQTT|MQTT',mqttEnable:'Enable|Povolit',mqttHost:'Host|Host',mqttPort:'Port|Port',mqttUser:'User|Uživatel',mqttPass:'Password|Heslo',mqttTopic:'Topic base|Základ topicu',mqttSave:'Save MQTT|Uložit MQTT',mqttNote:'MQTT publishes status to <topic>/state and availability to <topic>/availability. If control is enabled, the controller subscribes to <topic>/cmd (payload: start, stop, clear, vent_on, vent_off, mode_auto, mode_manual, mode_startstop, set_temp 22, set_gear 5, or JSON {"action":"start"}). Only enable control on a trusted broker.|MQTT publikuje stav do <topic>/state a dostupnost do <topic>/availability. Pokud je ovládání povoleno, ovladač odebírá <topic>/cmd (payload: start, stop, clear, vent_on, vent_off, mode_auto, mode_manual, mode_startstop, set_temp 22, set_gear 5 nebo JSON {"action":"start"}). Ovládání zapínejte jen na důvěryhodném brokeru.',mqttStatus:'MQTT|MQTT',no:'No|Ne',yes:'Yes|Ano',
wifiTitle:'WiFi / hostname / IP|WiFi / hostname / IP',wifiMode:'Mode|Režim',wifiApOnly:'Access Point (AP)|Přístupový bod (AP)',wifiApSta:'Client (STA)|Klient (STA)',staSsid:'STA SSID|STA SSID',staPass:'STA password|STA heslo',staIp:'STA IP|IP STA',hostname:'Hostname|Hostname',ipMode:'IP address|IP adresa',ipDhcp:'Automatic (DHCP)|Automatická (DHCP)',ipStatic:'Static|Statická',ipAddr:'IP|IP',ipGw:'Gateway|Brána',ipMask:'Mask|Maska',ipDns:'DNS|DNS',wifiSave:'Save & reboot|Uložit a restartovat',scanWifi:'Scan|Hledat',scanning:'Scanning...|Vyhledávání...',scanDone:'Found networks|Nalezené sítě',scanFail:'Scan failed|Vyhledávání selhalo',noNetworks:'No networks found|Žádné sítě nenalezeny',wifiNote:'AP heater-XXXXXX stays on. STA is optional and saved in ESP. Leave password blank to keep the saved one. Hostname is also served as http://&lt;hostname&gt;.local. Your PC WiFi is not changed.|AP heater-XXXXXX zůstává zapnutý. STA je volitelná a uložená v ESP. Prázdné heslo ponechá uložené heslo. Hostname je dostupný také jako http://&lt;hostname&gt;.local. WiFi vašeho PC se nemění.',wifiCurrent:'Current|Aktuální',wifiSta:'Client (STA)|Klient (STA)',wifiAp:'Access Point (AP)|Přístupový bod (AP)',connected:'connected|připojeno',notConnected:'not connected|nepřipojeno',
basicControl:'Basic control|Základní ovládání',ventOn:'Ventilation ON|Větrání ON',ventOff:'Ventilation OFF|Větrání OFF',query:'Query|Dotaz',clear:'Clear error|Vymazat chybu',
modes:'Modes|Režimy',auto:'Auto|Auto',manual:'Manual|Manuál',startStop:'Start/stop|Start-stop',tempUnitTitle:'Temperature unit|Jednotka teploty',tempUnitNote:'Switches controller temperature unit and recalculates values.|Přepne jednotku teploty na řadiči a přepočítá hodnoty.',sliderNote:'Move the slider to set the target temperature (sent automatically).|Posuňte posuvník pro nastavení cílové teploty (odešle se automaticky).',
oilAdvanced:'Oil pump / advanced|Čerpadlo / rozšířené',seconds:'Seconds|Sekundy',pumpOn:'Manual pump ON|Manuální čerpadlo ON',pumpOff:'Pump OFF|Čerpadlo OFF',autoReport:'Auto-report|Auto-hlášení',rfPair:'RF pair|RF párování',pumpNote:'Uses app manual-pump frame 0x62 (20–120 s). Pump can move fuel.|Používá rámec aplikace 0x62 (20–120 s). Čerpadlo může čerpat palivo.',
otherParams:'Other parameters|Ostatní parametry',gear:'Gear|Rychlost',setGear:'Set gear|Nastavit rychlost',dayHour:'Day/hour|Den/hodina',minute:'Minute|Minuta',setTimer:'Set timer|Nastavit časovač',
subSms:'SMS|SMS',smsTitle:'SMS / GSM (SIM800L)|SMS / GSM (SIM800L)',smsNote:'SMS commands work only from enabled phone numbers. Commands: start, stop, set/Teplota <value>c/f, status, credit, delete, restart (clear error). Bare Teplota returns status. The set reply reports the temperature confirmed by the heater. Error replies include the actual error code and name. No SIM message is sent unless a contact is enabled.|SMS příkazy fungují jen z povolených telefonních čísel. Příkazy: start, stop, set/Teplota <hodnota>c/f, status, credit, delete, restart (vymazání chyby). Samotné „Teplota“ vrátí stav. Odpověď na set uvádí teplotu potvrzenou topením. Odpověď na chybu obsahuje skutečný kód a název chyby. Bez povoleného kontaktu se nic neodesílá.',smsStatus:'GSM|GSM',smsAllowed:'Allowed phones|Povolená čísla',smsPhone:'Phone|Telefon',smsStart:'Start reply|Odpověď Start',smsStop:'Stop reply|Odpověď Stop',smsSet:'Set reply|Odpověď Nastavit',smsError:'Error reply|Odpověď Chyba',smsMessages:'SMS reply text|Text odpovědí SMS',smsCommands:'SMS commands (incoming)|SMS příkazy (příchozí)',smsCommandsNote:'Set the command words the controller accepts by SMS. Leave empty to use defaults. "Set" command also accepts: <setCmd> 22c / 72f.|Nastavte příkazová slova, která řadič přijímá přes SMS. Prázdné = výchozí. Příkaz „Set“ přijímá také: <setCmd> 22c / 72f.',smsReplyNote:'Customize replies. Placeholders: {start} {stop} {status} {set} {delete} {state} (ON/OFF) {credit} (last credit result) {creditCode} {creditMsg} {result} (set confirmation) {error} (error details) {ambientTemp} {heaterTemp} {intakeTemp} {outletTemp} {setTemp} {tempUnit} {voltage} {mode} {errName} {errCode}. Leave Status reply empty for automatic status.|Upravte odpovědi. Zástupné symboly: {start} {stop} {status} {set} {credit} {delete} {state} (zapnuto/vypnuto) {credit} (poslední výsledek kreditu) {creditCode} {creditMsg} {result} (potvrzení nastavení) {error} (detail chyby) {ambientTemp} {heaterTemp} {intakeTemp} {outletTemp} {setTemp} {tempUnit} {voltage} {mode} {errName} {errCode}. Prázdná odpověď Status = automatický stav.',smsCmdStart:'Start command|Příkaz Start',smsCmdStop:'Stop command|Příkaz Stop',smsCmdStatus:'Status command|Příkaz Status',smsCmdSet:'Set command|Příkaz Nastavit',smsCmdDelete:'Delete command|Příkaz Smazat',smsCmdCredit:'Credit command|Příkaz Kredit',smsCmdClear:'Clear error command|Příkaz Vymazat chybu',smsMsgClear:'Clear error reply|Odpověď Vymazat chybu',smsMsgStatus:'Status reply|Odpověď Status',smsMsgDelete:'Delete reply|Odpověď Smazat',smsMsgCredit:'Credit reply|Odpověď Kredit',smsMsgUnknown:'Unknown command reply|Odpověď Neznámý příkaz',smsSave:'Save SMS|Uložit SMS',smsTest:'Test|Test',smsTestNoPhone:'Enter a number first|Nejprve zadejte číslo',smsDelete:'Delete SIM messages|Smazat zprávy v SIM',smsLast:'Last SMS|Poslední SMS',smsLogTitle:'Received SMS log (last 50)|Protokol přijatých SMS (posledních 50)',smsLogClear:'Clear log|Vymazat protokol',smsLogEmpty:'No messages received yet.|Zatím žádné zprávy.',smsCreditUssdCode:'USSD code|USSD kód',smsCreditSmsMessage:'SMS message|SMS zpráva',smsCreditCheck:'Check credit|Zkontrolovat kredit',smsCreditMode:'Credit check mode|Režim kontroly kreditu',creditModeUssd:'USSD code|USSD kód',creditModeSms:'SMS message|SMS zpráva',creditModeDisable:'Disabled|Vypnuto',smsCreditPhone:'Credit SMS number|Číslo pro SMS kredit',smsCreditNote:'USSD mode: only the code is shown ({phone} uses the first enabled phone). SMS mode: number and message are shown; the reply is stored as {credit}. Disabled: no credit fields. The {credit} command replies with the saved result. {creditCode} / {creditMsg} insert the code/message.|Režim USSD: zobrazí se jen kód ({phone} použije první povolené číslo). Režim SMS: zobrazí se číslo a zpráva; odpověď se uloží jako {credit}. Vypnuto: žádná pole. Příkaz {credit} odpoví jednou zprávou s posledním uloženým výsledkem a spustí novou kontrolu. {creditCode} / {creditMsg} vloží kód/zprávu.',smsInboxRead:'Read inbox|Načíst doručené zprávy',smsPhoneNote:'Phone field accepts 2+ characters, including * and # (short codes).|Pole pro číslo přijímá 2 a více znaků včetně * a # (krátké kódy).',gsmDiagTitle:'GSM diagnostic|Diagnostika GSM',gsmDiagNote:'Runs AT checks on the SIM800L: module, SIM, signal, network and SMS settings. Do not send an SMS while the test is running.|Spustí AT kontroly SIM800L: modul, SIM, signál, síť a nastavení SMS. Během testu neposílejte SMS.',gsmDiagRun:'Run diagnostic|Spustit diagnostiku',gsmReinit:'Reinit modem|Znovu inicializovat modem',gsmDiagRunning:'Running...|Probíhá...',gsmDiagAt:'AT response|Odpověď AT',gsmDiagModem:'Modem|Modem',gsmDiagImei:'IMEI|IMEI',gsmDiagSim:'SIM|SIM',gsmDiagSignal:'Signal|Signál',gsmDiagReg:'Network|Síť',gsmDiagOperator:'Operator|Operátor',gsmDiagSmsFmt:'SMS format|Formát SMS',gsmDiagLog:'AT log|Protokol AT',gsmDiagReady:'ready|připraven',gsmDiagNotReady:'not ready|nepřipraven',gsmDiagSimReady:'READY|PŘIPRAVENA',gsmDiagSimMissing:'not ready / check SIM|nepřipravena / zkontrolujte SIM',gsmDiagRegistered:'registered|registrován',gsmDiagNotRegistered:'not registered|neregistrován',gsmDiagUnknown:'unknown|neznámé',gsmDiagNoResp:'no response|bez odpovědi',smsBlocked:'Blocked|Zablokováno',smsMsgStatusAuto:'(automatic)|(automaticky)',smsMsgCreditPlaceholder:'Credit: {credit}|Kredit: {credit}',smsMsgClearPlaceholder:'Error cleared|Chyba vymazána',smsPhonePlaceholder:'+420... or *101#|+420... nebo *101#',gsmReinitLabel:'Reinit|Reinicializace',gsmCreditLabel:'Credit|Kredit',gsmInboxLabel:'Inbox|Doručené',gsmDiagOk:'OK|OK',showHide:'Show / hide|Zobrazit / skrýt'
};
const ERRORS=[['E-01','Undervoltage','Podpětí napájení'],['E-02','Overvoltage','Přepětí napájení'],['E-03','Glow plug fault','Porucha žhavicí svíčky'],['E-04','Fuel pump fault','Porucha palivového čerpadla'],['E-05','Chamber overheating','Přehřátí komory'],['E-06','Blower motor fault','Závada motoru dmychadla'],['E-07','LCD communication error','Chyba komunikace LCD'],['E-08','Flame-out / no ignition','Vyhasnutí / nezapálení plamene'],['E-09','Temperature sensor fault','Porucha čidla teploty'],['E-10','Start failure (2 attempts)','Selhání startu (2 pokusy)'],['E-11','Unknown','Neznámá'],['E-12','Unknown','Neznámá'],['E-13','Unknown','Neznámá'],['E-14','Unknown','Neznámá'],['E-15','Unknown','Neznámá'],['E-16','Unknown','Neznámá']];
const defs=['mode_label','V','T','shell','in','out','err','fan','pump','ign','alt','machine','run','type','seq','cfg','ago'];
let LANG=1,wifiLoaded=false; // 0 = EN, 1 = CZ (default CZ)
function tr(k){const v=I18N[k];if(!v)return null;const p=v.indexOf('|');return p<0?v:(LANG?v.substring(p+1):v.substring(0,p));}
function applyCreditModeUI(){
  const sel=document.getElementById('smsCreditMode'); if(!sel) return;
  const m=sel.value||'0';
  const codeWrap=document.getElementById('creditCodeWrap'), phoneWrap=document.getElementById('creditPhoneWrap');
  const note=document.getElementById('smsCreditNote'), label=document.getElementById('smsCreditValueLabel');
  if(codeWrap) codeWrap.style.display=(m==='2')?'none':'flex';
  if(phoneWrap) phoneWrap.style.display=(m==='1')?'flex':'none';
  if(note) note.style.display=(m==='2')?'none':'block';
  if(label){const key=(m==='1')?'smsCreditSmsMessage':'smsCreditUssdCode';label.setAttribute('i18n',key);const t=tr(key);if(t!==null)label.textContent=t;}
}
function applyLang(l){LANG=(Number(l)===0)?0:1;document.documentElement.lang=LANG?'cs':'en';document.querySelectorAll('[i18n]').forEach(e=>{const t=tr(e.getAttribute('i18n'));if(t!==null)e.textContent=t;});document.querySelectorAll('[data-i18n-ph]').forEach(e=>e.setAttribute('placeholder',tr(e.dataset.i18nPh)));document.querySelectorAll('[data-i18n-title]').forEach(e=>e.setAttribute('title',tr(e.dataset.i18nTitle)));document.querySelectorAll('[data-help-lang]').forEach(e=>e.style.display=(Number(e.dataset.helpLang)===LANG)?'block':'none');document.querySelectorAll('[data-lang-switch]').forEach(b=>b.classList.toggle('active',Number(b.dataset.langSwitch)===LANG));document.querySelectorAll('.tday .day-name').forEach((e,i)=>{if(DAY_NAMES[i]) e.textContent=DAY_NAMES[i][LANG];});if(lastStatus) renderClock(lastStatus);renderDynamicStatus(lastStatus);if(lastStatus) postApply(lastStatus);const tus=document.getElementById('tempUnitSelect'); if(tus) tus.value=(document.getElementById('tempUnit')?.value||'0'); syncTempSlider();applyCreditModeUI();}
function updateIp(){const on=document.getElementById('ipMode').value==='1';document.getElementById('ipFields').style.display=on?'flex':'none';}
function set(k,v){const e=document.getElementById('f_'+k);if(e)e.textContent=(v===undefined||v===null)?'–':String(v);}
function renderBytes(raw){
  const e=document.getElementById('f_bytes');if(!e)return;
  if(!raw){e.textContent='–';return;}
  const hex=raw.replace(/[^0-9A-Fa-f]/g,'').toUpperCase();
  const i=hex.indexOf('F2');
  if(i<0){e.textContent='F2 nenalezeno';return;}
  const b=hex.slice(i+2).match(/../g)||[];
  let out='';for(let k=0;k<b.length;k++){out+=String(k).padStart(2,'0')+':'+b[k]+(k%8===7?'\n':' ');}
  e.textContent=out.trim();
}
function scanMsg(txt,cls){const e=document.getElementById('scanStatus');e.textContent=txt;e.className='note '+(cls||'');}
async function pollWifiScan(){
  try{
    const j=await (await fetch('/api/wifi_scan')).json();
    if(j.scanning){scanMsg(tr('scanning'));setTimeout(pollWifiScan,700);return;}
    if(j.error){scanMsg(tr('scanFail')+(j.msg?(': '+j.msg):''),'err');return;}
    const nets=j.networks||[];
    if(!nets.length){scanMsg(tr('noNetworks'));}
    else scanMsg(tr('scanDone')+': '+nets.length);
    const dl=document.getElementById('wifiList');dl.innerHTML='';
    const box=document.getElementById('wifiResults');box.innerHTML='';
    nets.forEach(n=>{
      const o=document.createElement('option');o.value=n.ssid;dl.appendChild(o);
      const b=document.createElement('button');b.type='button';
      b.textContent=(n.secure?'🔒 ':'')+n.ssid+' ('+n.rssi+' dBm, ch '+n.ch+')';
      b.title=n.ssid;b.addEventListener('click',()=>{document.getElementById('staSsid').value=n.ssid;});
      box.appendChild(b);
    });
  }catch(e){scanMsg(tr('scanFail')+': '+e,'err');}
}
document.getElementById('scanWifi').addEventListener('click',async()=>{
  scanMsg(tr('scanning'));
  try{
    const r=await fetch('/api/wifi_scan?start=1');
    const j=await r.json();
    // handle synchronous scan response
    if(j.scanning){ setTimeout(pollWifiScan,800); return; }
    if(j.error){ scanMsg(tr('scanFail')+(j.msg?(': '+j.msg):'')+(j.code!==undefined?(' ['+j.code+']'):''),'err'); return; }
    const nets=j.networks||[];
    if(!nets.length){scanMsg(tr('noNetworks'));}
    else scanMsg(tr('scanDone')+': '+nets.length);
    const dl=document.getElementById('wifiList');dl.innerHTML='';
    const box=document.getElementById('wifiResults');box.innerHTML='';
    nets.forEach(n=>{
      const o=document.createElement('option');o.value=n.ssid;dl.appendChild(o);
      const b=document.createElement('button');b.type='button';
      b.textContent=(n.secure?'🔒 ':'')+n.ssid+' ('+n.rssi+' dBm, ch '+n.ch+')';
      b.title=n.ssid;b.addEventListener('click',()=>{document.getElementById('staSsid').value=n.ssid;});
      box.appendChild(b);
    });
  }catch(e){scanMsg(tr('scanFail')+': '+e,'err');}
});
const DAY_NAMES=[['Mon','Po'],['Tue','Út'],['Wed','St'],['Thu','Čt'],['Fri','Pá'],['Sat','So'],['Sun','Ne']];
let TIME12=0, timersCache=null, timeFmtPending=false, pendingTimeFmt=null;
function fmtClock(v){
  const m=String(v||'').match(/^(\d{1,2}):(\d{2})$/);
  if(!m) return TIME12?'08:00 AM':'08:00';
  let h=Number(m[1]), mi=Number(m[2]);
  if(h>23||mi>59) return TIME12?'08:00 AM':'08:00';
  if(!TIME12) return String(h).padStart(2,'0')+':'+String(mi).padStart(2,'0');
  const ap=h>=12?'PM':'AM'; let hh=h%12; if(!hh) hh=12;
  return String(hh).padStart(2,'0')+':'+String(mi).padStart(2,'0')+' '+ap;
}
function parseClock(v){
  const m=String(v||'').trim().match(/^(\d{1,2}):(\d{2})\s*(AM|PM)?$/i);
  if(!m) return '';
  let h=Number(m[1]), mi=Number(m[2]); const ap=(m[3]||'').toUpperCase();
  if(ap){ if(h<1||h>12) return ''; h=h%12; if(ap==='PM') h+=12; }
  if(h>23||mi>59) return '';
  return String(h).padStart(2,'0')+':'+String(mi).padStart(2,'0');
}
function renderTimers(timers){
  const box=document.getElementById('timerRows'); if(!box) return;
  if(!timers) return;
  timersCache=timers; box.dataset.fmt=String(TIME12);
  box.innerHTML='';
  timers.forEach((t,i)=>{
    const card=document.createElement('div'); card.className='tday'+(Number(t.en||0)?'':' off');
    let slotsHtml='';
    const slots = t.slots || [];
    for(let si=0; si<7; si++){
      const isStart=(si===0), isOff=(si===6);
      const defT=(isStart?'07:00':(isOff?'23:00':'08:00'));
      const sl = slots[si] || {en:0,t:defT,temp:(isOff?0:22)};
      const tv = fmtClock(sl.t || defT);
      const tp = (sl.temp===undefined||sl.temp===null)?(isOff?0:22):Number(sl.temp);
      slotsHtml += `<div class="slot"><span class="sn">${si+1}</span>
        <label class="chk"><input id="tmSen_${i}_${si}" type="checkbox" ${Number(sl.en||0)?'checked':''}></label>
        <input id="tmT_${i}_${si}" type="text" inputmode="numeric" maxlength=8 value="${tv}">
        ${isOff ? `<span class="u" style="flex:1;text-align:right;color:#f0c36a">${tr('tmOff')}</span>` : `<input id="tmV_${i}_${si}" type="number" min="0" max="35" step="1" value="${tp}"><span class="u">°C</span>${isStart ? `<span class="u" style="min-width:40px;text-align:right;color:#7ee0a0">${tr('tmStart')}</span>` : ''}`}</div>`;
    }
    card.innerHTML = `<div class="dh"><span class="day-name">${DAY_NAMES[i][LANG]}</span>
      <label class="chk"><input id="tmEn_${i}" type="checkbox" ${Number(t.en||0)?'checked':''}><span>${tr('tmEnable')}</span></label></div>` + slotsHtml;
    box.appendChild(card);
    const dayCb=card.querySelector('#tmEn_'+i);
    dayCb.addEventListener('change',()=>card.classList.toggle('off',!dayCb.checked));
  });
}
function collectTimersPayload(){
  const days=[];
  for(let i=0;i<7;i++){
    const en = document.getElementById('tmEn_'+i)?.checked ? 1 : 0;
    const parts=[];
    for(let si=0; si<7; si++){
      const tRaw = document.getElementById('tmT_'+i+'_'+si)?.value || '';
      const vRaw = (si===6) ? '0' : (document.getElementById('tmV_'+i+'_'+si)?.value || '22');
      const sen = document.getElementById('tmSen_'+i+'_'+si)?.checked ? 1 : 0;
      const tv = parseClock(tRaw) || '08:00';
      let temp = parseInt(vRaw,10); if(!Number.isFinite(temp)) temp=22; if(temp<0) temp=0; if(temp>35) temp=35;
      parts.push(tv+','+temp+','+sen);
    }
    days.push(String(en)+'|'+parts.join(';'));
  }
  return days.join('||');
}
const timersSaveBtn=document.getElementById('timersSaveAll');
if(timersSaveBtn) timersSaveBtn.addEventListener('click', async()=>{
  const note=document.getElementById('timersSaveNote'); if(note) note.textContent=tr('saving');
  try{
    const p=new URLSearchParams(); p.set('action','timers_save_all'); p.set('days', collectTimersPayload());
    const r=await fetch('/api/cmd',{method:'POST',body:p}); const t=await r.text();
    if(note) note.textContent=(r.ok ? (tr('saved')) : ((tr('saveFailed'))+': '+t));
    setTimeout(pollOnce,400);
  }catch(e){ if(note) note.textContent=(tr('saveFailed'))+': '+e; }
});
const tfToggle=document.getElementById('timerTime12');
if(tfToggle) tfToggle.addEventListener('change',async()=>{
  const want=tfToggle.checked?1:0;
  TIME12=want; pendingTimeFmt=want; timeFmtPending=true;
  if(timersCache) renderTimers(timersCache);
  try{
    const p=new URLSearchParams(); p.set('action','time_format_save'); p.set('v',String(want));
    await fetch('/api/cmd',{method:'POST',body:p});
  }catch(e){}
  timeFmtPending=false; pendingTimeFmt=null;
  setTimeout(pollOnce,300);
});
function errInfo(err,plus){
  if(!err)return LANG?'Bez chyby':'No error';
  const n=Number(err),p=Number(plus)||0;
  let code;
  switch(n){case 1:code='E-01';break;case 2:code='E-02';break;case 4:code=p===2?'E-03-2':'E-03-1';break;case 8:code=p===2?'E-04-2':'E-04-1';break;case 16:code='E-05';break;case 32:code=p===1?'E-06-1':p===2?'E-06-2':p===3?'E-06-3':'E-06';break;case 64:code=p===2?'E-07-2':'E-07-1';break;case 128:code='E-08';break;case 256:code='E-09';break;case 512:code=p===2?'E-10-2':'E-10-1';break;default:code='E-'+(n<16?'0':'')+n.toString(16).toUpperCase();}
  const names={'E-01':['Undervoltage','Podpětí'],'E-02':['Overvoltage','Přepětí'],'E-03-1':['Glow plug open/short','Žhavicí svíčka přerušení/zkrat'],'E-03-2':['Glow plug drift','Žhavicí svíčka odchylka'],'E-04-1':['Fuel pump fault','Čerpadlo porucha'],'E-04-2':['Fuel pump blocked','Čerpadlo zablokováno'],'E-05':['Overheating','Přehřátí'],'E-06-1':['Fan speed low','Nízké otáčky ventilátoru'],'E-06-2':['Fan stall','Zastavení ventilátoru'],'E-06-3':['Fan fault','Porucha ventilátoru'],'E-07-1':['LCD comm error','Chyba LCD komunikace'],'E-07-2':['LCD fault','Porucha LCD'],'E-08':['No ignition / flame-out','Nezapálení / vyhasnutí'],'E-09':['Temp sensor fault','Porucha čidla teploty'],'E-10-1':['Start failure','Selhání startu'],'E-10-2':['Start failure (2 attempts)','Selhání startu (2 pokusy)']};
  const name=names[code]?.[LANG]||(LANG?'Neznámá chyba':'Unknown error');
  return code+' — '+name;
}
let lastStatus=null;
function renderClock(s){
  if(!s) return;
  const tv=(TIME12?(s.time12||s.time):s.time)||'–';
  set('time',tv); set('main_time',tv);
  const di=Number(s.dayIdx);
  set('day',(di>=0&&di<7&&DAY_NAMES[di])?DAY_NAMES[di][LANG]:'–');
}
let tempEditUntil = 0, pendingAimVal = -1, pendingAimUntil = 0;
function markTempEdit(){ tempEditUntil = Date.now() + 6000; }
function syncAimTempFromStatus(s){
  if(!s || s.aim_temp===undefined || s.aim_temp===null || Number(s.aim_temp)<0) return;
  if(Date.now() < tempEditUntil) return;
  if(Date.now() < pendingAimUntil && Number(s.aim_temp) !== pendingAimVal) return;
  pendingAimUntil = 0;
  const ae=document.activeElement;
  const tv=document.getElementById('tempValue');
  const sl=document.getElementById('tempSlider');
  if(!tv) return;
  if(ae===tv || ae===sl) return;
  const u=(s.temp_unit!==undefined && s.temp_unit!==null && s.temp_unit!=='') ? String(Number(s.temp_unit)||0) : (document.getElementById('tempUnit')?.value||'0');
  const min=(u==='1')?32:0, max=(u==='1')?95:35;
  let v=Math.round(Number(s.aim_temp));
  if(!isFinite(v)) return;
  if(v<min) v=min; if(v>max) v=max;
  if(tv.value !== String(v)){ tv.value=String(v); syncTempSlider(); }
}
function renderDynamicStatus(s){
  if(!s) return;
  set('err',errInfo(s.err,s.err_plus));
  const er=document.getElementById('f_err');if(er)er.className='v big errtext '+(Number(s.err)!==0?'err':'ok');
  const ago=document.getElementById('f_ago'); if(ago) ago.textContent=s.ago;
  syncAimTempFromStatus(s);
  
  set('mq',(s.mqen?(s.mqconn?(tr('connected')):(tr('enabled'))):(tr('off'))));
}
function apply(s){lastStatus=s; if(s.lang!==undefined&&s.lang!==LANG)applyLang(s.lang);
  const serverFmt=Number(s.timeFmt)||0;
  TIME12=(timeFmtPending&&pendingTimeFmt!==null)?pendingTimeFmt:serverFmt;
  if(s.timers) timersCache=s.timers;
  const tfEl=document.getElementById('timerTime12'); if(tfEl && !timeFmtPending) tfEl.checked=!!TIME12;
  if(s.temp_unit!==undefined && s.temp_unit!==null && s.temp_unit!==''){
    const su = String(Number(s.temp_unit)||0);
    const cur = localStorage.getItem('unit');
    if(cur !== su){ applyUnitUI(su, false); }
  }
for(const k of defs){let v=s[k];if((k==='in'||k==='out')&&Number(v)===32760)v=(tr('na'));set(k,v);}if(s.V!==undefined&&s.V!==null&&s.V!=='')set('V',Number(s.V).toFixed(1)+' V');set('raw',s.raw);renderBytes(s.raw);
const u = (s.temp_unit!==undefined && s.temp_unit!==null && s.temp_unit!=='') ? String(Number(s.temp_unit)||0) : (localStorage.getItem('unit') || document.getElementById('tempUnit')?.value || '0');
const unit = (u==='1') ? '°F' : '°C';
const fmtTemp = (v)=>{ const n=Number(v); if(!isFinite(n)) return String(v); const val=(u==='1') ? (n*9/5+32) : n; return val.toFixed(1)+' '+unit; };
if(s.T!==undefined && s.T!==null && s.T!=='') set('T', fmtTemp(s.T));
if(s.shell!==undefined && s.shell!==null && s.shell!=='') set('shell', fmtTemp(s.shell));
if(s.in!==undefined && s.in!==null && s.in!=='' && Number(s.in)!==32760) set('in', fmtTemp(s.in));
if(s.out!==undefined && s.out!==null && s.out!=='' && Number(s.out)!==32760) set('out', fmtTemp(s.out));
set('sta_ip',s.sta_conn?(s.sta_ip||'–'):(tr('notConnected')));if(!wifiLoaded){document.getElementById('staMode').value=String(s.wifi||0);document.getElementById('staSsid').value=s.sta_ssid||'';document.getElementById('hostname').value=s.host||'heater-ctrl';document.getElementById('ipMode').value=String(s.ip_mode||0);document.getElementById('ipAddr').value=s.ip_cfg||'';document.getElementById('ipGw').value=s.gw||'';document.getElementById('ipMask').value=s.mask||'';document.getElementById('ipDns').value=s.dns||'';document.getElementById('ntpServer').value=s.ntp||'pool.ntp.org';document.getElementById('tzAuto').checked=(s.tzAuto===undefined)?true:!!Number(s.tzAuto);document.getElementById('tzOffset').value=(s.tz===undefined)?1:Number(s.tz);updateTzUI();document.getElementById('mqttEn').checked=!!s.mqen;document.getElementById('mqttHost').value=s.mqhost||'';document.getElementById('mqttPort').value=s.mqport||1883;document.getElementById('mqttUser').value=s.mquser||'';document.getElementById('mqttTopic').value=s.mqtopic||'heater/pmag8m6';var dv=document.getElementById('diffValue'); if(dv&&s.temp_diff!==undefined) dv.value=s.temp_diff;updateIp();renderTimers(s.timers);wifiLoaded=true;}if(s.timers && (document.getElementById('timerRows')?.dataset.fmt !== String(TIME12))) renderTimers(s.timers);// wifi status shown in f_wifi
renderClock(s);set('mq',(s.mqen?(s.mqconn?(tr('connected')):(tr('enabled'))):(tr('off'))));if(!wifiLoaded){}else{ /* keep */ }
renderDynamicStatus(s);}
function postApply(j){
  try{
    const modeText=j.wifi?((tr('wifiAp'))+' + '+(tr('wifiSta'))):(tr('wifiAp'));
    const wifiText=modeText+' / AP: '+(j.ssid||'–')+' / '+((tr('wifiSta'))+': '+(j.sta_conn?(tr('connected')):(tr('notConnected'))))+' / '+(j.sta_ssid||'–');
    const fw=document.getElementById('f_wifi'); if(fw) fw.innerHTML=wifiText+' &nbsp;'+signalBars(j.rssi, !!j.sta_conn);
    const fr=document.getElementById('f_rssi'); if(fr) fr.innerHTML=signalBars(j.rssi, !!j.sta_conn);
  }catch(e){}
}
async function pollOnce(){try{const r=await fetch('/api/status');const j=await r.json();apply(j);postApply(j);}catch(e){}} 
let autoQueried=false;
async function poll(){await pollOnce(); if(!autoQueried){autoQueried=true; try{await fetch('/api/cmd',{method:'POST',body:new URLSearchParams({action:'query'})});}catch(e){} } setTimeout(poll,700);}poll();
function params(a){const p=new URLSearchParams();p.set('action',a);const g=id=>document.getElementById(id).value;
if(a==='set_temp'){p.set('unit',g('tempUnit'));p.set('value',g('tempValue'));}
if(a==='set_tempdiff'){p.set('unit',g('diffUnit'));p.set('value',g('diffValue'));}
if(a==='set_gear')p.set('value',g('gearValue'));
if(a==='set_timer'){p.set('day',g('timerDay'));p.set('minute',g('timerMinute'));}
if(a==='pump_on')p.set('sec',g('pumpSec'));
if(a==='wifi_save'){p.set('mode',g('staMode'));p.set('ssid',g('staSsid'));p.set('pass',g('staPass'));p.set('host',g('hostname'));p.set('ipmode',g('ipMode'));p.set('ip',g('ipAddr'));p.set('gw',g('ipGw'));p.set('mask',g('ipMask'));p.set('dns',g('ipDns'));}
if(a==='mqtt_save'){p.set('en',document.getElementById('mqttEn').checked?'1':'0');p.set('host',g('mqttHost'));p.set('port',g('mqttPort'));p.set('user',g('mqttUser'));p.set('pass',g('mqttPass'));p.set('topic',g('mqttTopic'));}
if(a==='auth_save'){p.set('user',g('webUser'));p.set('pass',g('webPass'));p.set('pass2',g('webPass2'));}
if(a==='sms_save'){for(let i=0;i<10;i++){const k=String(i);p.set('phone'+k,g('smsPhone'+i));p.set('en'+k,document.getElementById('smsEn'+i).checked?'1':'0');p.set('start'+k,document.getElementById('smsStart'+i).checked?'1':'0');p.set('stop'+k,document.getElementById('smsStop'+i).checked?'1':'0');p.set('set'+k,document.getElementById('smsSet'+i).checked?'1':'0');p.set('error'+k,document.getElementById('smsError'+i).checked?'1':'0');}p.set('cmdStart',g('smsCmdStart'));p.set('cmdStop',g('smsCmdStop'));p.set('cmdStatus',g('smsCmdStatus'));p.set('cmdSet',g('smsCmdSet'));p.set('cmdDelete',g('smsCmdDelete'));p.set('cmdCredit',g('smsCmdCredit'));p.set('cmdClear',g('smsCmdClear'));p.set('msgStart',g('smsMsgStart'));p.set('msgStop',g('smsMsgStop'));p.set('msgSet',g('smsMsgSet'));p.set('msgError',g('smsMsgError'));p.set('msgStatus',g('smsMsgStatus'));p.set('msgDelete',g('smsMsgDelete'));p.set('msgCredit',g('smsMsgCredit'));p.set('msgClear',g('smsMsgClear'));p.set('msgUnknown',g('smsMsgUnknown'));p.set('creditMode',g('smsCreditMode'));p.set('creditPhone',g('smsCreditPhone'));if(g('smsCreditMode')==='1')p.set('creditMsg',g('smsCreditCode'));else p.set('creditCode',g('smsCreditCode'));}
if(a==='time_save'){p.set('tz',g('tzOffset'));p.set('ntp',g('ntpServer'));p.set('tzAuto',document.getElementById('tzAuto')?.checked?'1':'0');}
if(a==='time_set_local')p.set('v',Math.floor(Date.now()/1000));
if(a==='heater_time_set'){p.set('dayhour', String((parseInt(document.getElementById('hDay').value||'0')<<5) | (parseInt(document.getElementById('hHour').value||'0')&31))); p.set('minute', String(parseInt(document.getElementById('hMinute').value||'0')&63));}
if(a==='heater_time_now'){ const d=new Date(); const day=(d.getDay()==0)?6:(d.getDay()-1); p.set('dayhour', String((day<<5)|(d.getHours()&31))); p.set('minute', String(d.getMinutes()&63)); }
if(a==='raw_send')p.set('hex',g('rawHex'));
if(a==='raw_crc')p.set('hex',g('rawHex2'));
return p;
}
async function sendSilent(a){ try{ await fetch('/api/cmd',{method:'POST',body:params(a)}); }catch(e){} }
async function timeFromDevice(){
  try{ await fetch('/api/cmd',{method:'POST',body:params('time_set_local')}); }catch(e){}
  try{ await fetch('/api/cmd',{method:'POST',body:params('heater_time_now')}); }catch(e){}
  const el=document.getElementById('ago'); if(el) el.textContent=tr('timeSetFromDevice');
  setTimeout(pollOnce,500); setTimeout(pollOnce,1500);
}
async function send(a){try{
  if(a==='time_from_device'){ await timeFromDevice(); return; }
  const body=params(a);
  const r=await fetch('/api/cmd',{method:'POST',body});
  const t=await r.text();
  if(['time_set_local','time_save','mqtt_save','wifi_save','auth_save','sms_save','sms_test','sms_delete','timer_save','timers_save_all','heater_time_set','heater_time_now','heater_time_ntp'].includes(a)){const el=document.getElementById('ago'); if(el) el.textContent=t;}
  if(['time_set_local','time_save','heater_time_ntp','heater_time_set','heater_time_now'].includes(a)){setTimeout(pollOnce,700); setTimeout(pollOnce,1800);}
}catch(e){const el=document.getElementById('ago'); if(el) el.textContent='ERR';}}
document.querySelectorAll('button[data-a]').forEach(b=>b.addEventListener('click',()=>send(b.dataset.a)));
const _tsp=document.getElementById('toggleStaPass'); if(_tsp) _tsp.addEventListener('click',()=>{const p=document.getElementById('staPass'); p.type=(p.type==='password'?'text':'password');});
const _tmp=document.getElementById('toggleMqttPass'); if(_tmp) _tmp.addEventListener('click',()=>{const p=document.getElementById('mqttPass'); p.type=(p.type==='password'?'text':'password');});
// manual time is applied only by the Nastavit / Set button
const autoNtpSave=debounce(async()=>{ await sendSilent('time_save'); const el=document.getElementById('ago'); if(el) el.textContent=tr('ntpSaved'); }, 600);
function updateTzUI(){const ac=document.getElementById('tzAuto');const off=document.getElementById('tzOffset');if(!off)return;const on=ac?ac.checked:true;off.disabled=on;off.style.opacity=on?'0.5':'1';}
['ntpServer','tzOffset','tzAuto'].forEach(id=>{ const el=document.getElementById(id); if(el) el.addEventListener('change',()=>{updateTzUI();autoNtpSave();}); });updateTzUI();
const autoGear=debounce(()=>{ send('set_gear'); }, 400);
const ge=document.getElementById('gearValue'); const gel=document.getElementById('gearValueLabel');
if(ge){ const syncGear=()=>{ if(gel) gel.textContent=ge.value; }; ge.addEventListener('input',syncGear); ge.addEventListener('change',()=>{ syncGear(); autoGear(); }); syncGear(); }
const autoPass=debounce(()=>{ const p1=document.getElementById('webPass').value; const p2=document.getElementById('webPass2').value; if(p1 && p1===p2) send('auth_save'); }, 800);
['webUser','webPass','webPass2'].forEach(id=>{const el=document.getElementById(id); if(el) el.addEventListener('change',autoPass);});

function debounce(fn,ms){let t;return (...a)=>{clearTimeout(t);t=setTimeout(()=>fn(...a),ms);};}
const autoTemp=debounce(()=>{ pendingAimVal=parseInt(document.getElementById('tempValue').value,10); pendingAimUntil=Date.now()+8000; send('set_temp'); const n=document.getElementById('tempAutoNote'); if(n) n.textContent=(tr('targetTemp'))+' '+(tr('sent')); }, 500);
const autoDiff=debounce(()=>{ send('set_tempdiff'); const n=document.getElementById('tempAutoNote'); if(n) n.textContent=(tr('tempDiff'))+' '+(tr('sent')); }, 500);
function cToF(v){return Math.round(v*9/5+32);} function fToC(v){return Math.round((v-32)*5/9);}
function cDiffToF(v){return Math.round(v*9/5);} function fDiffToC(v){return Math.round(v*5/9);}
function clamp(v){ if(isNaN(v)) return v; return Math.max(0,Math.min(255,v)); }
function syncTempSlider(){
  const u=document.getElementById('tempUnit').value||'0';
  const tv=document.getElementById('tempValue');
  const sl=document.getElementById('tempSlider');
  const sv=document.getElementById('tempSliderVal');
  if(!sl||!sv||!tv) return;
  const min = (u==='1')?32:0;
  const max = (u==='1')?95:35;
  const unit = (u==='1')?'°F':'°C';
  sl.min=String(min); sl.max=String(max);
  let v=parseInt(tv.value,10);
  if(isNaN(v)) v=(u==='1'?77:25);
  if(v<min) v=min; if(v>max) v=max;
  sl.value=String(v);
  sv.textContent=v+' '+unit;
  const smin=document.getElementById('tempSliderMin'); if(smin) smin.textContent=min+' '+unit;
  const smax=document.getElementById('tempSliderMax'); if(smax) smax.textContent=max+' '+unit;
  const note=document.getElementById('tempSliderNote'); if(note) note.textContent=(tr('sliderNote'));
}
function applyUnitUI(unit, convert){
  const u = String(unit)==='1'?'1':'0';
  const prev = document.getElementById('tempUnit').value || '0';
  const tv=document.getElementById('tempValue'); const dv=document.getElementById('diffValue');
  let t=parseInt(tv.value,10); let d=parseInt(dv.value,10);
  if(convert && prev!==u){
    if(prev==='0' && u==='1'){ if(!isNaN(t)) tv.value=clamp(cToF(t)); if(!isNaN(d)) dv.value=clamp(cDiffToF(d)); }
    if(prev==='1' && u==='0'){ if(!isNaN(t)) tv.value=clamp(fToC(t)); if(!isNaN(d)) dv.value=clamp(fDiffToC(d)); }
  }
  document.getElementById('tempUnit').value=u; document.getElementById('diffUnit').value=u;
  const sym = (u==='1'?'°F':'°C');
  const t1=document.getElementById('tempUnitToggle'); if(t1) t1.textContent=sym;
  const t2=document.getElementById('diffUnitToggle'); if(t2) t2.textContent=sym;
  const tus=document.getElementById('tempUnitSelect'); if(tus) tus.value=u;
  syncTempSlider();
  localStorage.setItem('unit',u);
  const n=document.getElementById('tempAutoNote'); if(n && (n.textContent||'').startsWith((tr('unit'))+':')) n.textContent='';
}
function setControllerUnit(u){
  markTempEdit();
  const unit = String(u)==='1'?'1':'0';
  applyUnitUI(unit, true);
  send(unit==='1' ? 'temp_cf' : 'temp_fc');
}
// unit display is read-only; change unit via Temperature unit dropdown
document.getElementById('tempValue').addEventListener('input',markTempEdit);
document.getElementById('tempValue').addEventListener('change',()=>{ markTempEdit(); syncTempSlider(); autoTemp(); });
document.getElementById('diffValue').addEventListener('change',autoDiff);
const tus=document.getElementById('tempUnitSelect'); if(tus){ tus.addEventListener('change',()=>setControllerUnit(tus.value)); }
const tsl=document.getElementById('tempSlider'); if(tsl){
  tsl.addEventListener('input',()=>{ markTempEdit(); const tv=document.getElementById('tempValue'); tv.value=tsl.value; syncTempSlider(); });
  tsl.addEventListener('change',()=>{ markTempEdit(); const tv=document.getElementById('tempValue'); tv.value=tsl.value; syncTempSlider(); autoTemp(); });
}
syncTempSlider();
async function setLang(l){LANG=(Number(l)===0)?0:1;try{const p=new URLSearchParams();p.set('action','lang');p.set('v',String(LANG));await fetch('/api/cmd',{method:'POST',body:p});}catch(e){}applyLang(LANG);}
document.querySelectorAll('[data-lang-switch]').forEach(b=>b.addEventListener('click',()=>setLang(b.dataset.langSwitch)));
document.getElementById('ipMode').addEventListener('change',updateIp);updateIp();
function renderSmsContacts(){
  const host=document.getElementById('smsContacts'); if(!host || host.dataset.ready==='1') return;
  host.innerHTML='<div class="row" style="margin-top:10px"><span class="badge" style="min-width:52px">'+(tr('smsAllowed'))+'</span></div>'+Array.from({length:10},(_,i)=>`<div class="row" style="margin-top:6px;align-items:end"><span class="badge" style="min-width:30px">${i+1}</span><label style="min-width:170px;max-width:220px;flex:0 0 auto"><span>${tr('smsPhone')}</span><input id="smsPhone${i}" maxlength=32 autocomplete=off placeholder="${tr('smsPhonePlaceholder')}" style="width:180px;min-width:150px;max-width:180px"></label><label class="chk" style="min-width:70px"><input id="smsEn${i}" type="checkbox"> <span>${tr('tmEnable')}</span></label><label class="chk" style="min-width:70px"><input id="smsStart${i}" type="checkbox" checked> <span>${tr('smsStart')}</span></label><label class="chk" style="min-width:70px"><input id="smsStop${i}" type="checkbox" checked> <span>${tr('smsStop')}</span></label><label class="chk" style="min-width:70px"><input id="smsSet${i}" type="checkbox" checked> <span>${tr('smsSet')}</span></label><label class="chk" style="min-width:70px"><input id="smsError${i}" type="checkbox" checked> <span>${tr('smsError')}</span></label><button type="button" class="safe" data-test-phone="${i}" i18n="smsTest" style="margin-left:8px">${tr('smsTest')}</button></div>`).join('');
  host.addEventListener('click',async ev=>{
    const btn=ev.target.closest('[data-test-phone]'); if(!btn) return;
    const idx=btn.dataset.testPhone;
    const phone=(document.getElementById('smsPhone'+idx)?.value||'').trim();
    const out=document.getElementById('smsActionOut');
    if(!phone){ if(out) out.textContent=tr('smsTestNoPhone'); return; }
    if(out) out.textContent=tr('sending');
    try{
      const p=new URLSearchParams(); p.set('action','sms_test'); p.set('phone',phone);
      const r=await fetch('/api/cmd',{method:'POST',body:p}); const t=await r.text();
      if(out) out.textContent=(tr('smsTest'))+' '+phone+': '+t;
    }catch(e){ if(out) out.textContent='ERR '+e; }
  });
  host.dataset.ready='1';
}
function pad2(n){return String(n).padStart(2,'0');}
function fmtSmsLogTime(e){
  if(e.ts>1700000000){const d=new Date(e.ts*1000);return pad2(d.getDate())+'.'+pad2(d.getMonth()+1)+'.'+d.getFullYear()+' '+pad2(d.getHours())+':'+pad2(d.getMinutes())+':'+pad2(d.getSeconds());}
  return '+'+((e.uptime||0)/1000).toFixed(1)+'s';
}
let smsLogSig='',smsLogBusy=false;
async function refreshSmsLogAuto(){
  const sub=document.querySelector('.subpage.active'); if(!sub||sub.id!=='sub-sms'||smsLogBusy) return;
  smsLogBusy=true;
  try{
    const r=await fetch('/api/sms'); const j=await r.json(); const list=j.smsLog||[];
    const sig=list.map(e=>e.seq).join(',');
    if(sig!==smsLogSig){smsLogSig=sig;renderSmsLog(j);}
    const st=document.getElementById('f_sms'); if(st) st.textContent=j.ready?(tr('connected')):(tr('notConnected'));
    const ls=document.getElementById('f_sms_last'); if(ls) ls.textContent=(j.lastSms&&j.lastSms!=='none')?j.lastSms:'';
  }catch(e){}finally{smsLogBusy=false;}
}
setInterval(refreshSmsLogAuto,1500);
function renderSmsLog(j){
  const host=document.getElementById('smsLog'); if(!host) return;
  const list=j.smsLog||[];
  if(!list.length){host.textContent=tr('smsLogEmpty');return;}
  host.textContent=list.map(e=>fmtSmsLogTime(e)+' '+(e.allowed?tr('smsAllowed'):tr('smsBlocked'))+' '+e.from+': '+e.text).join('\n');
}
async function loadSmsSettings(){
  renderSmsContacts();
  try{
    const r=await fetch('/api/sms'); const j=await r.json();
    const setV=(id,v)=>{const e=document.getElementById(id);if(e)e.value=v||'';};
    const setC=(id,v)=>{const e=document.getElementById(id);if(e)e.checked=!!v;};
    setV('smsCmdStart',j.cmdStart); setV('smsCmdStop',j.cmdStop); setV('smsCmdStatus',j.cmdStatus); setV('smsCmdSet',j.cmdSet); setV('smsCmdDelete',j.cmdDelete); setV('smsCmdCredit',j.cmdCredit); setV('smsCmdClear',j.cmdClear);
    setV('smsMsgStart',j.msgStart); setV('smsMsgStop',j.msgStop); setV('smsMsgSet',j.msgSet); setV('smsMsgError',j.msgError); setV('smsMsgStatus',j.msgStatus); setV('smsMsgDelete',j.msgDelete); setV('smsMsgCredit',j.msgCredit); setV('smsMsgClear',j.msgClear); setV('smsMsgUnknown',j.msgUnknown); const cm=document.getElementById('smsCreditMode'); if(cm) cm.value=String(j.creditMode||0); setV('smsCreditCode',(j.creditMode===1)?j.creditMsg:j.creditCode); setV('smsCreditPhone',j.creditPhone); applyCreditModeUI();
    (j.contacts||[]).forEach((c,i)=>{setV('smsPhone'+i,c.phone);setC('smsEn'+i,c.en);setC('smsStart'+i,c.start);setC('smsStop'+i,c.stop);setC('smsSet'+i,c.set);setC('smsError'+i,c.error);});
    const st=document.getElementById('f_sms'); if(st) st.textContent=j.ready?(tr('connected')):(tr('notConnected'));
    const ls=document.getElementById('f_sms_last'); if(ls) ls.textContent=(j.lastSms&&j.lastSms!=='none')?j.lastSms:'';
    renderSmsLog(j); smsLogSig=(j.smsLog||[]).map(e=>e.seq).join(',');
  }catch(e){}
}
async function runGsmDiag(){
  const out=document.getElementById('gsmDiagOut'); if(!out) return;
  out.textContent=tr('gsmDiagRunning');
  try{
    const r=await fetch('/api/gsm_diag'); const j=await r.json();
    const kv=(k,v)=>k+': '+v;
    const sig=(j.rssi>=0 && j.rssi<99)?(j.dbm+' dBm (CSQ '+j.rssi+', BER '+j.ber+')'):(tr('gsmDiagUnknown'));
    const net=(j.registered?(tr('gsmDiagRegistered')):(tr('gsmDiagNotRegistered')))+' (raw '+j.reg+')';
    const lines=[
      kv(tr('gsmDiagAt'), j.at?tr('gsmDiagOk'):tr('gsmDiagNoResp')),
      kv(tr('gsmDiagModem'), j.model||'-'),
      kv(tr('gsmDiagImei'), j.imei||'-'),
      kv(tr('gsmDiagSim'), j.simReady?(tr('gsmDiagSimReady')):(tr('gsmDiagSimMissing'))),
      kv(tr('gsmDiagSignal'), sig),
      kv(tr('gsmDiagReg'), net),
      kv(tr('gsmDiagOperator'), j.operator||'-'),
      kv(tr('gsmDiagSmsFmt'), j.smsFormat>=0?String(j.smsFormat):'-'),
      '',
      tr('gsmDiagLog')
    ].concat((j.checks||[]).map(c=>c.cmd+' -> '+c.resp));
    out.textContent=lines.join('\n');
    const st=document.getElementById('f_sms'); if(st) st.textContent=j.ready?(tr('connected')):(tr('notConnected'));
    const ls=document.getElementById('f_sms_last'); if(ls) ls.textContent=(j.lastSms&&j.lastSms!=='none')?j.lastSms:'';
  }catch(e){ out.textContent='ERR '+e; }
}
const gdBtn=document.getElementById('gsmDiagBtn'); if(gdBtn) gdBtn.addEventListener('click',runGsmDiag);
const grBtn=document.getElementById('gsmReinitBtn'); if(grBtn) grBtn.addEventListener('click',async()=>{
  const out=document.getElementById('gsmDiagOut'); if(out) out.textContent=tr('gsmDiagRunning');
  try{ const r=await fetch('/api/cmd',{method:'POST',body:params('gsm_reinit')}); const t=await r.text(); if(out) out.textContent=tr('gsmReinitLabel')+': '+t; setTimeout(runGsmDiag,300); }catch(e){ if(out) out.textContent='ERR '+e; }
});
const smsOut=()=>document.getElementById('smsActionOut');
const creditModeSel=document.getElementById('smsCreditMode'); if(creditModeSel) creditModeSel.addEventListener('change',applyCreditModeUI);
const creditBtn=document.getElementById('smsCreditBtn'); if(creditBtn) creditBtn.addEventListener('click',async()=>{
  const out=smsOut(); if(out) out.textContent=tr('gsmDiagRunning');
  try{
    const code=(document.getElementById('smsCreditCode')?.value||'').trim();
    const mode=(document.getElementById('smsCreditMode')?.value||'0');
    let phone=(document.getElementById('smsCreditPhone')?.value||'').trim();
    if(mode!=='1'){for(let i=0;i<10;i++){const en=document.getElementById('smsEn'+i),pv=document.getElementById('smsPhone'+i);if(en&&en.checked&&pv&&pv.value.trim()){phone=pv.value.trim();break;}}}
    const p=new URLSearchParams(); p.set('action','gsm_credit'); p.set('code',code); p.set('phone',phone);
    const r=await fetch('/api/cmd',{method:'POST',body:p}); const t=await r.text();
    if(out) out.textContent=tr('gsmCreditLabel')+' ('+code+'): '+t;
    setTimeout(loadSmsSettings,300);
  }catch(e){ if(out) out.textContent='ERR '+e; }
});
const inboxBtn=document.getElementById('smsInboxBtn'); if(inboxBtn) inboxBtn.addEventListener('click',async()=>{
  const out=smsOut(); if(out) out.textContent=tr('gsmDiagRunning');
  try{ const r=await fetch('/api/cmd',{method:'POST',body:params('sms_inbox_read')}); const t=await r.text(); if(out) out.textContent=tr('gsmInboxLabel')+': '+t; await loadSmsSettings(); }catch(e){ if(out) out.textContent='ERR '+e; }
});
const logClear=document.getElementById('smsLogClear'); if(logClear) logClear.addEventListener('click',async()=>{
  try{ await fetch('/api/cmd',{method:'POST',body:params('sms_log_clear')}); await loadSmsSettings(); }catch(e){}
});
function showSub(p){document.querySelectorAll('.subpage').forEach(e=>e.classList.toggle('active',e.id==='sub-'+p));document.querySelectorAll('.subtab').forEach(b=>b.classList.toggle('active',b.dataset.sub===p));}
document.querySelectorAll('[data-sub]').forEach(b=>b.addEventListener('click',()=>{ showSub(b.dataset.sub); if(b.dataset.sub==='sms') loadSmsSettings(); }));
function show(p){document.querySelectorAll('.page').forEach(e=>e.classList.toggle('active',e.id==='page-'+p));document.querySelectorAll('.tab').forEach(b=>b.classList.toggle('active',b.dataset.page===p));location.hash=p;}
document.querySelectorAll('[data-page]').forEach(b=>b.addEventListener('click',()=>{ show(b.dataset.page); }));
const h=location.hash.replace('#','');if(h==='settings'||h==='help')show(h);
</script></body></html>)HTML";

void setup() {
  Serial.begin(115200);
  delay(200);
  prefs.begin("heater", false);
  lang = prefs.getUChar("lang", 1) ? 1 : 0;  // 0 = EN, 1 = CZ (default CZ)
  time12 = prefs.getUChar("time12", 0) ? true : false;
  loadTimers();
  wifiMode = prefs.getUChar("wifiMode", 0) ? 1 : 0;
  ipMode = prefs.getUChar("ipMode", 0) ? 1 : 0;
  staSsid = prefs.getString("staSsid", "");
  staPass = prefs.getString("staPass", "");
  hostname = safeHostname(prefs.getString("host", "heater-ctrl"));
  staIpStr = prefs.getString("staIp", "");
  staGwStr = prefs.getString("staGw", "");
  staMaskStr = prefs.getString("staMask", "");
  staDnsStr = prefs.getString("staDns", "");
  webUser = prefs.getString("webUser", "Admin");
  webPass = prefs.getString("webPass", "12345678");
  tzAuto = prefs.getUChar("tzAuto", 1) ? true : false;
  tzOffsetHours = prefs.getChar("tz", 1);
  gmtOffsetSec = (long)tzOffsetHours * 3600;
  ntpServer = prefs.getString("ntp", "pool.ntp.org");
  mqttEnabled = prefs.getUChar("mqen", 0) ? true : false;
  mqttCtrl = prefs.getUChar("mqen", 0) ? true : false; // control follows MQTT enable
  mqttHost = prefs.getString("mqhost", "");
  mqttPort = (uint16_t)prefs.getUShort("mqport", 1883);
  mqttUser = prefs.getString("mquser", "");
  mqttPass = prefs.getString("mqpass", "");
  mqttTopic = prefs.getString("mqtopic", "heater/pmag8m6");
  tempDiff = prefs.getUChar("tdiff", 5);
  tempDiffUnit = prefs.getUChar("tdiffu", 0);
  loadSmsSettings();
  loadSmsLog();
  // GPIO5 is no longer used. Hold it low so the transistor cannot activate.
  pinMode(5, INPUT_PULLDOWN);
  pinMode(GSM_RST_PIN, INPUT_PULLUP); // keep SIM800L out of reset during ESP boot
  bt.begin(250000, SERIAL_8N1, UART_RX_PIN, UART_TX_PIN);
  gsmInit();

  char apName[32];
  snprintf(apName, sizeof(apName), "heater-%06X", (unsigned int)(ESP.getEfuseMac() & 0xFFFFFFULL));
  apSsid = apName;

  WiFi.setSleep(false);
  WiFi.setHostname(hostname.c_str());
  IPAddress apIP(192, 168, 4, 1);
  WiFi.softAPConfig(apIP, apIP, IPAddress(255, 255, 255, 0));
  if (wifiMode && staSsid.length()) {
    WiFi.mode(WIFI_AP_STA);
    WiFi.softAP(apSsid.c_str(), "heater1234");
    if (ipMode) {
      IPAddress ip, gw, mask, dns;
      if (ip.fromString(staIpStr) && gw.fromString(staGwStr) &&
          mask.fromString(staMaskStr) && dns.fromString(staDnsStr)) {
        WiFi.config(ip, gw, mask, dns);
      }
    }
    WiFi.setAutoReconnect(true);
    WiFi.begin(staSsid.c_str(), staPass.c_str());
  } else {
    WiFi.mode(WIFI_AP);
    WiFi.softAP(apSsid.c_str(), "heater1234");
  }
  if (MDNS.begin(hostname.c_str())) MDNS.addService("http", "tcp", 80);
  applyTimeConfig();

  server.on("/", HTTP_GET, []() { if (!authOk()) return; server.send_P(200, "text/html", PAGE); });
  server.on("/api/status", HTTP_GET, handleStatus);
  server.on("/api/sms", HTTP_GET, handleSmsGet);
  server.on("/api/gsm_diag", HTTP_GET, handleGsmDiag);
  server.on("/api/wifi_scan", HTTP_GET, handleWifiScan);
  server.on("/api/ota", HTTP_GET, handleOtaStatus);
  server.on("/update", HTTP_GET, handleOtaPage);
  server.on("/update", HTTP_POST, handleOtaResult, handleOtaUpload);
  server.on("/api/cmd", HTTP_POST, handleCmd);
  server.begin();
  mqtt.setBufferSize(512);

  DPRINTF("HEATER_ESP_AP_READY SSID=%s PASS=heater1234 IP=192.168.4.1\n", apSsid.c_str());
}

void loop() {
  unsigned long loopStartMs = millis();
  static unsigned long nextHeap = 0;
  if (millis() >= nextHeap) {
    DPRINTF("HEAP %u up=%lu clients=%d\n", ESP.getFreeHeap(), millis(), (int)WiFi.softAPgetStationNum());
    nextHeap = millis() + 10000;
  }
  server.handleClient();
  // wifi scan runs synchronously in handler
  ensureMqtt();

  // Periodically ask heater for a fresh status frame so web/HA values update even when heater is quiet.
  static unsigned long nextHeaterQuery = 0;
  static bool firstHeaterQueryDone = false;
  if (!firstHeaterQueryDone && millis() > 5000) {
    firstHeaterQueryDone = true;
    nextHeaterQuery = millis();
  }
  if (millis() >= nextHeaterQuery) {
    handleLine("s");
    long age = st.valid ? (long)((millis() - st.updatedMs) / 1000) : 9999;
    nextHeaterQuery = millis() + ((age > 10) ? 5000UL : 10000UL);
  }
  // Verify that an SMS "start" actually turned the heater on; otherwise reply with the configured error SMS.
  if (smsStartVerify && millis() - smsStartVerifyMs > 12000UL) {
    smsStartVerify = false;
    long age = st.valid ? (long)((millis() - st.updatedMs) / 1000) : -1;
    bool running = st.valid && age >= 0 && age < 10 && st.err == 0 &&
                   (st.mode == 0 || st.mode == 1 || st.mode == 2 || st.mode == 3 || st.mode == 4 || st.mode == 9);
    if (!running) {
      String detail = st.err ? smsErrorInfo(st.err, st.errPlus)
                     : ((age < 0 || age >= 10) ? (lang ? "žádná odezva z topení" : "no heater response")
                                               : (lang ? "topení se nezapnulo" : "heater did not start"));
      gsmSendSms(smsStartVerifyFrom, smsReplyWithExtra(smsMsgError, detail, "{error}"));
    }
  }
  // Weekly timers (ESP local clock). Fire on the first check at/after the scheduled
  // minute so a briefly blocked loop or an NTP time jump cannot skip the whole minute.
  static unsigned long nextTimerCheck = 0;
  if (millis() >= nextTimerCheck) {
    nextTimerCheck = millis() + 1000;
    time_t nowt = time(nullptr); struct tm tmnow;
    if (nowt > 1700000000 && localtime_r(&nowt, &tmnow)) {
      uint32_t dateKey = timerDateKey(tmnow);
      int nowMin = tmnow.tm_hour*60 + tmnow.tm_min;
      int d = timerMon0(tmnow);
      if (dateKey != lastTimerDate) resetTimerFired(dateKey, d, nowMin);
      if (d>=0 && d<7) {
        DayTimer &dt = dayTimers[d];
        if (dt.enabled != 0) {
          for (int si=0; si<7; si++) {
            TimerSlot &sl = dt.slot[si];
            if (!sl.en || sl.fired) continue;
            int tMin = (int)sl.h*60 + (int)sl.m;
            if (nowMin < tMin) continue;
            sl.fired = true;
            char ev[96];
            if (nowMin > tMin + 10) {
              snprintf(ev, sizeof(ev), "SKIP d%d s%d %02u:%02u at %02u:%02u", d, si+1,
                       (unsigned)sl.h, (unsigned)sl.m, (unsigned)tmnow.tm_hour, (unsigned)tmnow.tm_min);
              strncpy(lastTimerEvent, ev, sizeof(lastTimerEvent)-1); lastTimerEvent[sizeof(lastTimerEvent)-1] = 0;
              DPRINTF("TIMER %s\n", lastTimerEvent);
              continue; // too late (e.g. long outage): do not send a burst of stale commands
            }
            if (si == 6) {
              appCmd(0x02); // STOP / turn heater off
              snprintf(ev, sizeof(ev), "d%d s7 %02u:%02u OFF @%02u:%02u", d, (unsigned)sl.h, (unsigned)sl.m, (unsigned)tmnow.tm_hour, (unsigned)tmnow.tm_min);
            } else {
              uint8_t unit = (st.tempUnit >= 0) ? (uint8_t)st.tempUnit : 0;
              uint8_t val = sl.temp;
              if (unit == 1) {
                int f = (int)lround((double)val * 9.0 / 5.0 + 32.0);
                if (f < 32) f = 32; if (f > 95) f = 95;
                val = (uint8_t)f;
              } else {
                if (val > 35) val = 35;
              }
              shortPara(1, unit, val);
              if (si == 0) {
                delay(1500); // heater main loop can take ~1.5 s to process the setpoint before Start
                appCmd(0x01); // START / start heater with the configured target temperature
                timerStartRetries = 2; timerStartAttempt = 0; timerStartNextMs = millis() + 2500;
                snprintf(ev, sizeof(ev), "d%d s1 %02u:%02u START %u%s @%02u:%02u", d, (unsigned)sl.h, (unsigned)sl.m, (unsigned)val, unit?"F":"C", (unsigned)tmnow.tm_hour, (unsigned)tmnow.tm_min);
              } else {
                snprintf(ev, sizeof(ev), "d%d s%d %02u:%02u SET %u%s @%02u:%02u", d, si+1, (unsigned)sl.h, (unsigned)sl.m, (unsigned)val, unit?"F":"C", (unsigned)tmnow.tm_hour, (unsigned)tmnow.tm_min);
              }
            }
            strncpy(lastTimerEvent, ev, sizeof(lastTimerEvent)-1);
            lastTimerEvent[sizeof(lastTimerEvent)-1] = 0;
            DPRINTF("TIMER %s\n", lastTimerEvent);
          }
        }
      }
    }
  }

  // Keep the heater display clock aligned with the ESP web clock (once per minute, off the timer minute).
  static unsigned long nextClockCheck = 0;
  if (millis() >= nextClockCheck) {
    nextClockCheck = millis() + 1000;
    time_t nowc = time(nullptr); struct tm tmclock;
    if (nowc > 1700000000 && localtime_r(&nowc, &tmclock)) {
      if (!heaterClockSynced || (tmclock.tm_sec >= 30 && tmclock.tm_sec < 40)) syncHeaterClock(false);
    }
  }

  // Bounded retries if the heater did not acknowledge a timer Start.
  if (timerStartRetries && millis() >= timerStartNextMs) {
    long age = st.valid ? (long)((millis() - st.updatedMs) / 1000) : -1;
    bool running = st.valid && age >= 0 && age < 10 && st.err == 0 &&
                   (st.mode == 0 || st.mode == 1 || st.mode == 2 || st.mode == 3 || st.mode == 4 || st.mode == 9);
    if (running || st.err != 0) {
      timerStartRetries = 0;
    } else {
      appCmd(0x01);
      timerStartRetries--; timerStartAttempt++;
      timerStartNextMs = millis() + 2500;
      size_t L = strlen(lastTimerEvent);
      if (L + 4 < sizeof(lastTimerEvent)) {
        lastTimerEvent[L] = ' '; lastTimerEvent[L+1] = 'R'; lastTimerEvent[L+2] = (char)('0' + timerStartAttempt); lastTimerEvent[L+3] = 0;
      }
      DPRINTF("TIMER %s\n", lastTimerEvent);
    }
  }

  static unsigned long nextStaTry = 0;
  if (wifiMode && staSsid.length() && WiFi.status() != WL_CONNECTED && millis() >= nextStaTry) {
    if (ipMode) {
      IPAddress ip, gw, mask, dns;
      if (ip.fromString(staIpStr) && gw.fromString(staGwStr) &&
          mask.fromString(staMaskStr) && dns.fromString(staDnsStr)) {
        WiFi.config(ip, gw, mask, dns);
      }
    }
    WiFi.begin(staSsid.c_str(), staPass.c_str());
    nextStaTry = millis() + 15000;
  }

  static uint8_t frame[160];
  static size_t fn = 0;
  static unsigned long last = 0;
  unsigned long now = micros();
  while (bt.available()) {
    uint8_t x = bt.read();
    now = micros();
    if (fn && now - last > 2000) fn = 0;
    if (fn == 0 && x != 0xAA) continue;
    if (fn < sizeof(frame)) frame[fn++] = x;
    last = now;
  }
  if (fn && now - last > 2000) {
    printStatus(frame, fn);
    fn = 0;
  }

  static String line;
  while (Serial.available()) {
    char ch = Serial.read();
    if (ch == '\n' || ch == '\r') { handleLine(line); line = ""; }
    else if (line.length() < 128) line += ch;
  }
  checkSmsSetConfirm();
  gsmPoll();
  unsigned long loopDur = millis() - loopStartMs;
  if (loopDur > maxLoopMs) maxLoopMs = loopDur;
  delay(1);
}
