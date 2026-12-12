/*
 * PowerBox ESP32 firmware
 * -----------------------
 * Serves the PowerBox web UI (powerbox-control.html + powerbox-control.js)
 * directly from flash and provides the HTTP API the UI expects:
 *
 *   GET  /                        -> web UI (PROGMEM)
 *   GET  /powerbox-control.js     -> client logic (PROGMEM)
 *   POST /api/chat                -> proxy to the OpenAI-compatible AI endpoint
 *   POST /api/settings            -> store Wi-Fi + AI settings in NVS
 *   GET  /api/wifi/scan           -> scan Wi-Fi networks as JSON
 *
 * Board : ESP32 Dev Module (classic ESP32, tested on ESP32-D0WD-V3)
 * Port  : COM5 (CP210x USB-UART) on this machine
 * FQBN  : esp32:esp32:esp32:PartitionScheme=huge_app
 *
 * First boot has no Wi-Fi credentials, so the board starts a setup hotspot:
 *   SSID     : PowerBox_AP
 *   Password : 12345678
 *   URL      : http://192.168.4.1
 *
 * Open the UI there, go to Settings -> Wi-Fi, enter your home network and save.
 * The board joins it (the setup AP stays available) and keeps the credentials
 * in NVS across reboots. mDNS: http://powerbox.local
 */

#include <WiFi.h>
#include <WebServer.h>
#include <ESPAsyncWebServer.h>
#include <ESPmDNS.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <Preferences.h>

#include "powerbox_assets.h"

#if __has_include("secrets.h")
#include "secrets.h"
#else
#include "secrets.example.h"
#endif

namespace {

// Fixed AP name, matching the upstream repo so saved profiles work.
// The AP password is configurable (NVS) and defaults to the old value.
const char *AP_SSID_NAME = "PowerBox_AP";
const char *AP_DEFAULT_PASSWORD = "12345678";

const IPAddress AP_IP(192, 168, 4, 1);
const IPAddress AP_MASK(255, 255, 255, 0);
const IPAddress AP_LEASE(192, 168, 4, 2);

const uint8_t AP_MAX_CLIENTS = 8;
const unsigned long AP_RESTART_DELAY_MS = 2500;

// Relays (see PINOUT.txt). JQC3F-05VDC modules are ACTIVE-LOW and driven
// open-drain: LOW sinks to GND (relay energised), HIGH floats (released).
const int OUTPUT1_PIN = 27; // Output 1 (normal load / DC circuit)
const int OUTPUT2_PIN = 33; // Output 2 (master shut-off)
const bool OUTPUT_ACTIVE_LOW = true;
const bool OUTPUT1_ON_ENERGISES = true;
const bool OUTPUT2_ON_ENERGISES = false;  // master ON cuts power

const uint32_t SERIAL_BAUD = 115200;
const unsigned long STA_RETRY_MIN_MS = 10000;
const unsigned long STA_RETRY_MAX_MS = 300000;  // 5 min: an absent network must not
                                                // keep scanning and starving the AP
const unsigned long STA_JOIN_TIMEOUT_MS = 15000; // one join attempt is "in flight"
const unsigned long AI_TIMEOUT_MS = 45000;

/* ── Analog sensors (see PINOUT.txt) ─────────────────────────────────── */
// All three inputs are on ADC1 (GPIO 32-39): ADC2 does not work while Wi-Fi
// is active, and this firmware is always on Wi-Fi.

const int AC_PIN = 34;   // ZMPT101B            (ADC1_CH6)
const int DC_PIN = 35;   // battery divider     (ADC1_CH7)
const int AMP_PIN = 32;  // ACS712              (ADC1_CH4)

// ---- CALIBRATION: tune these against a multimeter, then re-flash ----------
const float ZMPT_CALIBRATION = 696.0f; // AC scale: ADC RMS -> mains RMS
                                       // (tuned 220.9 V real / 0.3174 V raw)
const float DC_DIVIDER_RATIO = 5.00f;  // (R1 + R2) / R2
const float DC_OFFSET = 0.00f;         // small correction, in volts
// ACS712-30A (ACS712ELCTR-30A): 0.066 V/A at 5.0 V, ratiometric.
// ACS_VCC is the measured supply at the module, ACS_OUTPUT_DIVIDER is the
// divider ratio at the ADC pin (1.0 = OUT wired straight to GPIO32, 0.5 =
// 10k/10k 2:1 divider). A 30 A sensor cannot use its full range directly:
// zero is VCC/2 (~2.5 V) and the ESP32 ADC tops out near 3.1 V, so a direct
// connection saturates around 9 A. With a 2:1 divider the full 30 A range
// stays under 2.25 V and ACS_SENSITIVITY becomes 0.033 V/A.
const float ACS_VCC = 5.00f;
const float ACS_OUTPUT_DIVIDER = 1.0f;
const float ACS_SENSITIVITY =
    0.066f * (ACS_VCC / 5.0f) * ACS_OUTPUT_DIVIDER;
// The ACS712 on this box is fitted on the battery/DC wire, so the UI shows the
// DC component. Set false if the sensor is moved to the AC load wire instead.
const bool ACS_ON_DC_WIRE = true;
// Battery % for the 3S Li-ion pack fitted to this box (12 V, 25 A BMS,
// 2500 mAh). Endpoints measured at rest with a multimeter: 12.24 V = 100 %
// (full), 11.12 V = 0 % (stop drawing power; the BMS cuts off lower). A
// straight line between those two measured values is used on purpose.
// The DC rail is measured continuously, but the % is only recomputed while the
// master relay is live (see sampleSensors): when the box is switched off the
// UI keeps the last value taken during a live run, and that value is stored in
// NVS so it survives a reboot. Under a heavy load the pack sags and the % drops
// early (no DC current sensor exists to compensate). Readings under 2 V are
// treated as a wiring fault (bat = -1), not as 0 %.
const bool BATT_PERCENT_ENABLED = true;
const float BATT_EMPTY_V = 11.12f;
const float BATT_FULL_V = 12.24f;

struct BattPoint {
  float volts;
  uint8_t pct;
};
const BattPoint BATT_CURVE[] = {
    {BATT_FULL_V, 100},
    {BATT_EMPTY_V, 0},
};
// -------------------------------------------------------------------------

const unsigned long SENSOR_INTERVAL_MS = 1000;
const unsigned long SENSOR_LOG_INTERVAL_MS = 2000;

// Live push channel (Server-Sent Events). It runs on its own asynchronous
// server / port so it keeps streaming even while a blocking port-80 handler
// (notably /api/chat, up to AI_TIMEOUT_MS) is holding loop(). The UI opens an
// EventSource at http://<box>:81/events and only falls back to polling when
// the stream cannot be established.
const uint16_t SSE_PORT = 81;

WebServer server(80);
AsyncWebServer sseServer(SSE_PORT);
AsyncEventSource sseEvents("/events");
Preferences prefs;

struct Config {
  String ssid;
  String pass;
  String apiKey;
  String apiUrl;
  String apiModel;
  String apPass;
  String okSsid;   // last network that actually connected (fallback target)
  String okPass;
} cfg;

bool staAnnounced = false;
unsigned long lastWifiRetry = 0;
unsigned long staRetryDelay = STA_RETRY_MIN_MS;
bool everConnected = false;

// Join state machine. The retry decision uses these flags instead of
// WiFi.status(), whose values differ between core versions while a join is
// still in progress.
unsigned long staJoinStartedAt = 0;
uint8_t staFailCount = 0;
bool fallbackActive = false;   // currently trying cfg.okSsid instead of cfg.ssid
uint8_t staChannel = 0;        // uplink channel, cached to skip full scans
uint8_t staBssid[6] = {0};
bool staBssidValid = false;
int lastDisconnectReason = 0;
bool saveOkPending = false;    // NVS write requested from the event callback

// Defined with the Wi-Fi helpers further down; the HTTP handlers need them.
uint8_t apChannel();
const String &joinSsid();
const String &joinPass();
void startStaJoin(bool useCache);
void pushSseStatus();   // defined with the HTTP handlers, used by loop() hooks

// Logical output state: true = relay commanded on. Output 2 is inverted in
// hardware, so output2State == false means the master relay is energised and
// power flows. Boot defaults: master OFF (box dead until switched on from the
// UI), DC off.
bool output1State = false;
bool output2State = false;

// Internet sharing (AP clients -> STA uplink via lwIP NAPT)
bool naptActive = false;
IPAddress shareDns;
unsigned long apRestartAt = 0;
unsigned long lastShareTry = 0;

// Measured values (updated by sampleSensors())
float acVolts = 0.0f;
float dcVolts = 0.0f;
float amps = 0.0f;             // value shown by the UI (see ACS_ON_DC_WIRE)
float ampsAc = 0.0f;           // AC RMS component
float ampsDc = 0.0f;           // DC component (signed)
int battPct = -1;              // held value shown by the UI (-1 = unknown)
int battPctLive = -1;          // raw % from the current DC reading (debug)
float acsZeroVolts = 1.65f;    // ACS712 zero point, calibrated at boot
bool sensorReadOk = false;

// Last raw ADC capture, exposed by /api/sensors for calibration.
struct AcCapture {
  uint16_t mvMin;
  uint16_t mvMax;
  uint16_t mvAvg;
  uint16_t samples;
};
AcCapture acDebug = {0, 0, 0, 0};

unsigned long lastSensorRead = 0;
unsigned long lastSensorLog = 0;

/* ── NVS ─────────────────────────────────────────────────────────────── */

void loadConfig() {
  prefs.begin("powerbox", true);
  cfg.ssid     = prefs.getString("ssid", "");
  cfg.pass     = prefs.getString("pass", "");
  cfg.apiKey   = prefs.getString("apiKey", DEFAULT_API_KEY);
  cfg.apiUrl   = prefs.getString("apiUrl", DEFAULT_API_URL);
  cfg.apiModel = prefs.getString("apiModel", DEFAULT_API_MODEL);
  cfg.apPass   = prefs.getString("apPass", AP_DEFAULT_PASSWORD);
  cfg.okSsid   = prefs.getString("okSsid", "");
  cfg.okPass   = prefs.getString("okPass", "");
  prefs.end();

  if (cfg.apiUrl.isEmpty())   cfg.apiUrl = DEFAULT_API_URL;
  if (cfg.apiModel.isEmpty()) cfg.apiModel = DEFAULT_API_MODEL;
  if (cfg.apPass.length() < 8) cfg.apPass = AP_DEFAULT_PASSWORD;

  Serial.println("[cfg] loaded from NVS");
}

void saveConfig() {
  prefs.begin("powerbox", false);
  prefs.putString("ssid", cfg.ssid);
  prefs.putString("pass", cfg.pass);
  prefs.putString("apiKey", cfg.apiKey);
  prefs.putString("apiUrl", cfg.apiUrl);
  prefs.putString("apiModel", cfg.apiModel);
  prefs.putString("apPass", cfg.apPass);
  prefs.putString("okSsid", cfg.okSsid);
  prefs.putString("okPass", cfg.okPass);
  prefs.end();
  Serial.println("[cfg] saved to NVS");
}

/* ── Minimal JSON helpers (no external library needed) ───────────────── */

// Reads a flat string value: {"key": "value"}. Good enough for the settings
// payload the UI sends; escapes are decoded, \uXXXX is not needed for SSIDs.
bool jsonReadString(const String &src, const char *key, String &out) {
  String needle = String("\"") + key + "\"";
  int k = src.indexOf(needle);
  if (k < 0) return false;

  int colon = src.indexOf(':', k + needle.length());
  if (colon < 0) return false;

  int i = colon + 1;
  while (i < (int)src.length() && isspace((unsigned char)src[i])) i++;
  if (i >= (int)src.length() || src[i] != '"') return false;
  i++;

  String val;
  while (i < (int)src.length()) {
    char c = src[i];
    if (c == '\\') {
      i++;
      if (i >= (int)src.length()) break;
      switch (src[i]) {
        case 'n':  val += '\n'; break;
        case 'r':  val += '\r'; break;
        case 't':  val += '\t'; break;
        case '"':  val += '"';  break;
        case '\\': val += '\\'; break;
        case '/':  val += '/';  break;
        default:   val += src[i]; break;
      }
      i++;
    } else if (c == '"') {
      break;
    } else {
      val += c;
      i++;
    }
  }

  out = val;
  return true;
}

// Reads a flat boolean value: {"key": true}. Used for UI toggles.
bool jsonReadBool(const String &src, const char *key, bool &out) {
  String needle = String("\"") + key + "\"";
  int k = src.indexOf(needle);
  if (k < 0) return false;

  int colon = src.indexOf(':', k + needle.length());
  if (colon < 0) return false;

  int i = colon + 1;
  while (i < (int)src.length() && isspace((unsigned char)src[i])) i++;
  if (src.startsWith("true", i))  { out = true;  return true; }
  if (src.startsWith("false", i)) { out = false; return true; }
  return false;
}

String jsonEscape(const String &in) {
  String out;
  out.reserve(in.length() + 8);
  for (size_t i = 0; i < in.length(); i++) {
    char c = in[i];
    switch (c) {
      case '"':  out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n";  break;
      case '\r': out += "\\r";  break;
      case '\t': out += "\\t";  break;
      default:
        if ((unsigned char)c < 0x20) {
          char buf[7];
          snprintf(buf, sizeof(buf), "\\u%04x", (unsigned char)c);
          out += buf;
        } else {
          out += c;  // UTF-8 bytes pass through untouched
        }
    }
  }
  return out;
}

void sendJson(int code, const String &body) {
  server.sendHeader("Cache-Control", "no-store");
  server.send(code, "application/json; charset=utf-8", body);
}

// Send a large PROGMEM buffer in small pieces. A single 40-60 KB write can be
// truncated on some clients / weak links, which leaves the browser with a
// half-received page (dark background, no content).
void sendProgmemPage(int code, const char *contentType,
                     const char *data, size_t len) {
  server.client().setNoDelay(true);
  server.setContentLength(len);
  server.send(code, contentType, "");

  const size_t CHUNK = 1024;
  for (size_t offset = 0; offset < len; offset += CHUNK) {
    size_t n = (len - offset > CHUNK) ? CHUNK : (len - offset);
    server.sendContent_P(data + offset, n);
  }
}

/* ── Relay outputs ───────────────────────────────────────────────────── */

// Drive one relay pin given whether its coil should be energised. With the
// active-low module the pin is open-drain, so HIGH means "release" (high-Z).
void driveRelay(int pin, bool energised) {
  if (OUTPUT_ACTIVE_LOW) {
    digitalWrite(pin, energised ? LOW : HIGH);
  } else {
    digitalWrite(pin, energised ? HIGH : LOW);
  }
}

// num 1 = Output 1 (DC circuit), num 2 = Output 2 (master shut-off).
// `on` is the LOGICAL state used by the UI: for output 2, on = power flows.
void setOutput(int num, bool on) {
  if (num == 1) {
    output1State = on;
    bool energised = OUTPUT1_ON_ENERGISES ? on : !on;
    driveRelay(OUTPUT1_PIN, energised);
    Serial.printf("[power] out1 %s -> GPIO%d %s\n", on ? "ON" : "OFF",
                  OUTPUT1_PIN, energised ? "LOW" : "HIGH");
  } else if (num == 2) {
    output2State = on;
    // Master is inverted in hardware: logical ON releases the coil and the
    // shunt CUTS power; the coil stays energised while power FLOWS.
    bool energised = OUTPUT2_ON_ENERGISES ? on : !on;
    driveRelay(OUTPUT2_PIN, energised);
    Serial.printf("[power] out2 %s (power %s) -> GPIO%d %s\n",
                  on ? "ON" : "OFF", on ? "CUT" : "LIVE",
                  OUTPUT2_PIN, energised ? "LOW" : "HIGH");
  }
}

// Apply both relays from the UI's point of view (master ON = power flows).
void applyPower(bool masterOn, bool dcOn) {
  setOutput(2, !masterOn);  // master ON  -> Output 2 logical off -> power live
  setOutput(1, dcOn);
  pushSseStatus();          // push the new relay state right away
}

/* ── Analog sensors ──────────────────────────────────────────────────── */

// Raw pin readings kept for /api/sensors (calibration aid).
float lastDcMv = 0.0f;
float lastAmpMv = 0.0f;

// AC RMS from the ZMPT101B. The signal is a sine riding on a DC bias
// (~VCC/2), so like the current channel the RMS is taken around the batch's
// own mean: immune to the 5 V rail sagging during Wi-Fi bursts, and far
// less jittery than the old min/max peak method, where single noise spikes
// stretch the envelope. acDebug still reports min/max for the pot-tuning
// workflow (watch ac_pp_mv while turning the pot).
// One batch of raw ADC RMS on the AC pin (~42 ms window).
float readAcBatch(uint16_t &mn, uint16_t &mx, float &meanOut) {
  float sumSq = 0.0f, sumV = 0.0f;
  // analogReadMilliVolts costs ~42 us, so 1000 samples fill ~42 ms, about
  // 2.1 mains cycles at 50 Hz. A shorter window truncates the sine and the
  // RMS jumps around with the sampling phase (seen as +-15% jitter at 400).
  const int samples = 1000;

  mn = 5000; mx = 0;
  for (int i = 0; i < samples; i++) {
    uint16_t v = (uint16_t)analogReadMilliVolts(AC_PIN);
    float fv = v / 1000.0f;
    sumSq += fv * fv;
    sumV += fv;
    if (v < mn) mn = v;
    if (v > mx) mx = v;
  }

  meanOut = sumV / samples;
  float variance = (sumSq / samples) - (meanOut * meanOut);
  if (variance < 0.0f) variance = 0.0f;
  return sqrtf(variance);
}

float readAcVolts() {
  // Median of 3 batches: a Wi-Fi burst can inflate one batch's variance,
  // and the median throws that batch away instead of averaging it in.
  float rms[3];
  uint16_t mn, mx, mnAll = 5000, mxAll = 0;
  float mean, meanSum = 0.0f;
  for (int b = 0; b < 3; b++) {
    rms[b] = readAcBatch(mn, mx, mean);
    meanSum += mean;
    if (mn < mnAll) mnAll = mn;
    if (mx > mxAll) mxAll = mx;
  }

  acDebug.mvMin = mnAll;
  acDebug.mvMax = mxAll;
  acDebug.mvAvg = (uint16_t)((meanSum / 3.0f) * 1000.0f);
  acDebug.samples = 3000;

  if (rms[0] > rms[1]) { float t = rms[0]; rms[0] = rms[1]; rms[1] = t; }
  if (rms[1] > rms[2]) { float t = rms[1]; rms[1] = rms[2]; rms[2] = t; }
  if (rms[0] > rms[1]) { float t = rms[0]; rms[0] = rms[1]; rms[1] = t; }
  float mid = rms[1];

  if (mid < 0.05f) return 0.0f;  // noise floor when the primary sees no mains
  return mid * ZMPT_CALIBRATION;
}

// Battery voltage through the resistor divider.
float readDcVolts() {
  uint32_t sum = 0;
  for (int i = 0; i < 20; i++) {
    sum += analogReadMilliVolts(DC_PIN);
  }
  lastDcMv = sum / 20.0f;
  return (lastDcMv / 1000.0f) * DC_DIVIDER_RATIO + DC_OFFSET;
}

// Current from the ACS712, reported as two components:
//   ampsAc = RMS around the batch mean  -> AC load current
//   ampsDc = (mean - zero)              -> DC / battery current
// The AC path ignores the stored zero on purpose (mains averages to zero, and
// the ratiometric zero moves with VCC). The DC path needs the zero, which is
// calibrated at boot with no load and slowly re-tracked while Output 1 is off.
float readAmps() {
  float sumSq = 0.0f;
  float sumV = 0.0f;
  const int samples = 1000;  // ~42 ms, about 2.1 mains cycles (see readAcVolts)

  for (int i = 0; i < samples; i++) {
    float v = analogReadMilliVolts(AMP_PIN) / 1000.0f;
    sumSq += v * v;
    sumV += v;
  }
  float mean = sumV / samples;
  lastAmpMv = mean * 1000.0f;

  // AC: variance = E[x^2] - E[x]^2 (RMS^2 around the batch mean).
  float variance = (sumSq / samples) - (mean * mean);
  if (variance < 0.0f) variance = 0.0f;   // float rounding guard
  ampsAc = sqrtf(variance) / ACS_SENSITIVITY;
  if (ampsAc < 0.05f) ampsAc = 0.0f;   // dead zone near zero

  // DC: signed offset from the no-load zero.
  ampsDc = (mean - acsZeroVolts) / ACS_SENSITIVITY;
  if (fabsf(ampsDc) < 0.05f) ampsDc = 0.0f;

  // No load current flows while Output 1 (DC) is released, so slowly follow
  // the zero there to cancel VCC/temperature drift.
  if (!output1State) {
    acsZeroVolts += (mean - acsZeroVolts) * 0.01f;
  }

  return ACS_ON_DC_WIRE ? fabsf(ampsDc) : ampsAc;
}

// 0-100 % from the pack voltage, or -1 while the chemistry is unknown /
// the divider is disconnected (a real 12 V pack never reads under 2 V).
// BATT_CURVE is sorted high -> low; interpolate the segment containing the
// reading so the flat middle of the Li-ion discharge curve is respected.
int batteryPercent(float volts) {
  if (!BATT_PERCENT_ENABLED) return -1;
  if (volts < 2.0f) return -1;   // wiring fault -> UI shows the raw voltage

  const int n = (int)(sizeof(BATT_CURVE) / sizeof(BATT_CURVE[0]));
  if (volts >= BATT_CURVE[0].volts) return 100;
  if (volts <= BATT_CURVE[n - 1].volts) return 0;

  for (int i = 0; i < n - 1; i++) {
    float hi = BATT_CURVE[i].volts;
    float lo = BATT_CURVE[i + 1].volts;
    if (volts <= hi && volts >= lo) {
      float t = (volts - lo) / (hi - lo);
      float pct = BATT_CURVE[i + 1].pct +
                  t * (BATT_CURVE[i].pct - BATT_CURVE[i + 1].pct);
      return (int)(pct + 0.5f);
    }
  }
  return 0;
}

// Last battery % measured while the box was switched on, kept in NVS. A reboot
// with the box off then shows the value from the last live run instead of a
// fresh estimate from the resting pack voltage.
int loadSavedBattPct() {
  prefs.begin("powerbox", true);
  int v = prefs.getInt("batPct", -1);
  prefs.end();
  if (v < 0) return -1;
  return v > 100 ? 100 : v;
}

void saveBattPct(int pct) {
  if (pct < 0) return;
  prefs.begin("powerbox", false);
  prefs.putInt("batPct", pct);
  prefs.end();
}

// ACS712 zero point. Must run with no load current: called before the master
// relay is energised, so the box is still unpowered for these ~400 ms.
void calibrateCurrentZero() {
  uint32_t sum = 0;
  const int samples = 200;
  for (int i = 0; i < samples; i++) {
    sum += analogReadMilliVolts(AMP_PIN);
    delay(2);
  }
  acsZeroVolts = (sum / (float)samples) / 1000.0f;
  Serial.printf("[adc] ACS712 zero = %.3f V\n", acsZeroVolts);
}

void sampleSensors() {
  float ac = readAcVolts();
  // Light smoothing on the AC channel: the UI polls every 5 s, so a raw
  // +-2% ADC/mains jitter would look jumpy. Half-and-half converges within
  // ~3 s while staying responsive; jump-start from zero after boot.
  acVolts = (acVolts < 1.0f && ac > 0.0f) ? ac : (acVolts + ac) * 0.5f;
  dcVolts = readDcVolts();
  amps = readAmps();

  // Battery % always comes from the DC rail, which this box measures all the
  // time. It is only refreshed while the box is switched on (master relay
  // live): with the load released the pack rests at a slightly different
  // voltage, so the UI keeps the last value taken during a live run until the
  // box is switched on again. That value is also kept in NVS so a reboot with
  // the box off still shows the last live reading (see loadSavedBattPct).
  battPctLive = batteryPercent(dcVolts);
  bool masterOn = !output2State;   // logical master ON = "เปิดไฟทั้งกล่อง"
  static bool prevMasterOn = false;
  static int savedPct = -1;
  static unsigned long lastPctSave = 0;
  if (masterOn) {
    if (battPctLive >= 0) {
      battPct = battPctLive;
      // Persist on change, at most once a minute, to spare the flash.
      if (battPct != savedPct && millis() - lastPctSave > 60000UL) {
        savedPct = battPct;
        lastPctSave = millis();
        saveBattPct(battPct);
      }
    }
  } else {
    if (prevMasterOn) saveBattPct(battPct);   // freeze the exact value on switch-off
    if (battPct < 0) battPct = battPctLive;   // no saved value yet (fresh board)
  }
  prevMasterOn = masterOn;

  sensorReadOk = true;
  pushSseStatus();   // once per second, after every value is updated
}

/* ── Internet sharing (AP clients get the STA uplink) ────────────────── */

// DNS that AP clients should use: the uplink's DNS, else its gateway, else a
// public resolver. Without this the DHCP server would advertise the ESP32
// itself (192.168.4.1), which has no DNS service.
IPAddress upstreamDns() {
  IPAddress dns = WiFi.STA.dnsIP(0);
  if ((uint32_t)dns != 0) return dns;
  IPAddress gw = WiFi.gatewayIP();
  if ((uint32_t)gw != 0) return gw;
  return IPAddress(8, 8, 8, 8);
}

// Turn lwIP NAPT on/off to follow the uplink state. Sharing is always on —
// it is no longer a user setting, so there is no way to disable it by mistake.
// Called from loop(); only does work when something actually changed.
void applyShareState() {
  bool want = (WiFi.status() == WL_CONNECTED);

  if (want) {
    IPAddress dns = upstreamDns();
    if (!naptActive || dns != shareDns) {
      // Retry at most every 3 s so a persistent failure cannot hammer the AP.
      if (lastShareTry != 0 && (millis() - lastShareTry) < 3000) return;
      lastShareTry = millis();
      // Re-apply the DHCP DNS option, then enable NAPT on the AP interface.
      WiFi.softAPConfig(AP_IP, AP_IP, AP_MASK, AP_LEASE, dns);
      bool ok = WiFi.AP.enableNAPT(true);
      naptActive = ok;
      shareDns = dns;
      Serial.printf("[share] %s (dns %s, clients %u)\n",
                    ok ? "ON" : "FAILED", dns.toString().c_str(),
                    (unsigned)WiFi.softAPgetStationNum());
    }
  } else if (naptActive) {
    WiFi.AP.enableNAPT(false);
    naptActive = false;
    Serial.println("[share] OFF");
  }
}

/* ── HTTP handlers ───────────────────────────────────────────────────── */

void handleRoot() {
  server.sendHeader("Cache-Control", "no-store");
  sendProgmemPage(200, "text/html; charset=utf-8",
                  POWERBOX_HTML, sizeof(POWERBOX_HTML) - 1);
}

void handleJs() {
  server.sendHeader("Cache-Control", "no-store");
  sendProgmemPage(200, "application/javascript; charset=utf-8",
                  POWERBOX_JS, sizeof(POWERBOX_JS) - 1);
}

// Minimal page used to tell "server unreachable" apart from "big page cut off".
void handleTest() {
  server.send(200, "text/html; charset=utf-8",
              "<!doctype html><meta name=viewport content=\"width=device-width\">"
              "<body style=\"background:#151515;color:#eee;font:16px sans-serif;padding:24px\">"
              "<h1 style=\"color:#ff5a4a\">PowerBox OK</h1>"
              "<p>The ESP32 web server is reachable.</p>"
              "<p><a style=\"color:#ff8a7a\" href=\"/\">Open the app</a></p>"
              "</body>");
}

// One JSON document shared by GET /api/status and the SSE stream, so both
// channels always report exactly the same fields.
void buildStatusJson(char *buf, size_t len) {
  bool staUp = (WiFi.status() == WL_CONNECTED);
  bool apBusy = (WiFi.softAPgetStationNum() > 0);
  // Seconds until the next automatic join attempt; -1 = none scheduled.
  long retryIn = -1;
  if (!staUp && !apBusy && !joinSsid().isEmpty()) {
    long due = (long)(lastWifiRetry + staRetryDelay) - (long)millis();
    retryIn = due > 0 ? (due + 999) / 1000 : 0;
  }
  snprintf(buf, len,
           "{\"ap\":\"%s\",\"ap_ip\":\"%s\",\"sta_up\":%s,"
           "\"sta_ssid\":\"%s\",\"sta_ip\":\"%s\",\"rssi\":%d,"
           "\"configured\":%s,\"target_ssid\":\"%s\",\"heap\":%u,"
           "\"last_ok_ssid\":\"%s\",\"retry_in_s\":%ld,\"retry_paused\":%s,"
           "\"last_reason\":%d,\"sta_channel\":%u,"
           "\"master\":%s,\"dc\":%s,"
           "\"ac_v\":%.1f,\"dc_v\":%.2f,\"amp\":%.2f,\"bat\":%d,"
           "\"napt\":%s,\"clients\":%u,\"sse\":%u,\"upstream_dns\":\"%s\"}",
           AP_SSID_NAME,
           WiFi.softAPIP().toString().c_str(),
           staUp ? "true" : "false",
           staUp ? jsonEscape(WiFi.SSID()).c_str() : "",
           staUp ? WiFi.localIP().toString().c_str() : "",
           staUp ? (int)WiFi.RSSI() : 0,
           cfg.ssid.isEmpty() ? "false" : "true",
           jsonEscape(cfg.ssid).c_str(),
           (unsigned)ESP.getFreeHeap(),
           jsonEscape(cfg.okSsid).c_str(),
           retryIn,
           apBusy ? "true" : "false",
           lastDisconnectReason,
           (unsigned)staChannel,
           output2State ? "false" : "true",   // master ON = Output 2 released
           output1State ? "true" : "false",
           acVolts, dcVolts, amps, battPct,
           naptActive ? "true" : "false",
           (unsigned)WiFi.softAPgetStationNum(),
           (unsigned)sseEvents.count(),
           naptActive ? shareDns.toString().c_str() : "");
}

// Send the current state to every connected SSE client. Only loop() calls
// this (sensor tick + relay changes); AsyncEventSource does its own locking
// and copies the payload, so it never blocks the caller.
void pushSseStatus() {
  static char buf[1024];
  buildStatusJson(buf, sizeof(buf));
  sseEvents.send(buf, "status", millis());
}

// Small diagnostic endpoint: confirms the web server is reachable and shows
// whether the upstream link is up. Open http://192.168.4.1/api/status.
void handleStatus() {
  char buf[1024];
  buildStatusJson(buf, sizeof(buf));
  sendJson(200, buf);
}

// GET /api/sensors -> raw ADC values + calibration factors. Open this from a
// phone while tuning ZMPT_CALIBRATION / DC_DIVIDER_RATIO / ACS_SENSITIVITY.
void handleSensors() {
  char buf[768];
  snprintf(buf, sizeof(buf),
           "{\"ok\":true,\"ac_v\":%.2f,\"dc_v\":%.2f,\"amp\":%.2f,"
           "\"amp_ac\":%.2f,\"amp_dc\":%.2f,\"bat\":%d,\"bat_live\":%d,"
           "\"raw\":{\"ac_min_mv\":%u,\"ac_max_mv\":%u,\"ac_avg_mv\":%u,"
           "\"ac_pp_mv\":%u,\"ac_samples\":%u,\"dc_mv\":%.0f,\"amp_mv\":%.0f},"
           "\"cal\":{\"ac_scale\":%.3f,\"dc_ratio\":%.3f,\"dc_offset\":%.3f,"
           "\"acs_sensitivity\":%.3f,\"acs_zero_v\":%.3f}}",
           acVolts, dcVolts, amps, ampsAc, ampsDc, battPct, battPctLive,
           (unsigned)acDebug.mvMin, (unsigned)acDebug.mvMax,
           (unsigned)acDebug.mvAvg,
           (unsigned)(acDebug.mvMax >= acDebug.mvMin ? acDebug.mvMax - acDebug.mvMin : 0),
           (unsigned)acDebug.samples, lastDcMv, lastAmpMv,
           ZMPT_CALIBRATION, DC_DIVIDER_RATIO, DC_OFFSET,
           ACS_SENSITIVITY, acsZeroVolts);
  sendJson(200, buf);
}

// POST /api/sensors/recal -> re-measure the ACS712 zero point. Only valid
// while no load current flows (same rule as the boot calibration): switch
// the loads off first, or use it right after wiring the sensor.
void handleSensorsRecal() {
  calibrateCurrentZero();
  char buf[96];
  snprintf(buf, sizeof(buf), "{\"ok\":true,\"acs_zero_v\":%.3f}", acsZeroVolts);
  sendJson(200, buf);
}

// GET /api/power -> current relay state; POST -> set master and/or dc.
void handlePowerGet() {
  char buf[160];
  snprintf(buf, sizeof(buf),
           "{\"ok\":true,\"master\":%s,\"dc\":%s,\"out1\":%s,\"out2\":%s}",
           output2State ? "false" : "true",
           output1State ? "true" : "false",
           output1State ? "true" : "false",
           output2State ? "true" : "false");
  sendJson(200, buf);
}

void handlePowerSet() {
  if (!server.hasArg("plain")) {
    sendJson(400, "{\"ok\":false,\"error\":\"empty request body\"}");
    return;
  }
  String body = server.arg("plain");

  bool master = (output2State == false);  // current logical master state
  bool dc = output1State;
  bool wantMaster, wantDc;
  bool hasMaster = jsonReadBool(body, "master", wantMaster);
  bool hasDc = jsonReadBool(body, "dc", wantDc);

  if (!hasMaster && !hasDc) {
    sendJson(400, "{\"ok\":false,\"error\":\"expected master and/or dc\"}");
    return;
  }
  if (hasMaster) master = wantMaster;
  if (hasDc) dc = wantDc;

  applyPower(master, dc);

  char buf[160];
  snprintf(buf, sizeof(buf),
           "{\"ok\":true,\"master\":%s,\"dc\":%s,\"out1\":%s,\"out2\":%s}",
           master ? "true" : "false",
           dc ? "true" : "false",
           output1State ? "true" : "false",
           output2State ? "true" : "false");
  sendJson(200, buf);
}

// Captive-portal probes: send phones/laptops straight to the web app.
void redirectToPortal() {
  server.sendHeader("Location", "http://192.168.4.1/", true);
  server.send(302, "text/plain; charset=utf-8", "");
}

const char *authName(wifi_auth_mode_t mode) {
  switch (mode) {
    case WIFI_AUTH_OPEN:            return "OPEN";
    case WIFI_AUTH_WEP:             return "WEP";
    case WIFI_AUTH_WPA_PSK:         return "WPA";
    case WIFI_AUTH_WPA2_PSK:        return "WPA2";
    case WIFI_AUTH_WPA_WPA2_PSK:    return "WPA/WPA2";
    case WIFI_AUTH_WPA2_ENTERPRISE: return "WPA2-ENT";
    case WIFI_AUTH_WPA3_PSK:        return "WPA3";
    case WIFI_AUTH_WPA2_WPA3_PSK:   return "WPA2/WPA3";
    default:                        return "UNKNOWN";
  }
}

void handleWifiScan() {
  WiFi.scanDelete();
  int found = WiFi.scanNetworks();
  if (found < 0) {
    // บอกความล้มเหลวให้ UI รู้ ไม่ใช่ส่ง [] แล้วให้ UI เดา
    sendJson(500, "{\"error\":\"wifi scan failed\"}");
    return;
  }

  String json = "[";
  bool first = true;
  for (int i = 0; i < found; i++) {
    String ssid = WiFi.SSID(i);
    if (ssid.isEmpty()) continue;  // hidden network
    if (!first) json += ",";
    first = false;

    json += "{\"ssid\":\"" + jsonEscape(ssid) + "\"";
    json += ",\"rssi\":" + String(WiFi.RSSI(i));
    json += ",\"sec\":\"" + String(authName(WiFi.encryptionType(i))) + "\"}";
  }
  json += "]";

  WiFi.scanDelete();
  sendJson(200, json);
}

void handleChat() {
  if (!server.hasArg("plain") || server.arg("plain").isEmpty()) {
    sendJson(400, "{\"error\":{\"message\":\"empty request body\"}}");
    return;
  }
  if (cfg.apiKey.isEmpty()) {
    sendJson(500, "{\"error\":{\"message\":\"NO_API_KEY: open Settings and save an API key\"}}");
    return;
  }
  if (!cfg.apiUrl.startsWith("http")) {
    sendJson(500, "{\"error\":{\"message\":\"API base URL must start with http/https\"}}");
    return;
  }

  HTTPClient http;
  WiFiClientSecure tls;
  tls.setInsecure();  // prototype: no certificate pinning

  http.setConnectTimeout(15000);
  http.setTimeout(AI_TIMEOUT_MS);
  http.setReuse(false);

  if (!http.begin(tls, cfg.apiUrl)) {
    sendJson(502, "{\"error\":{\"message\":\"cannot open AI endpoint\"}}");
    return;
  }

  http.addHeader("Content-Type", "application/json");
  http.addHeader("Accept", "application/json");
  http.addHeader("Authorization", "Bearer " + cfg.apiKey);

  Serial.printf("[ai] POST %s\n", cfg.apiUrl.c_str());
  int code = http.POST(server.arg("plain"));
  String payload = http.getString();
  http.end();

  Serial.printf("[ai] response %d (%u bytes)\n", code, (unsigned)payload.length());

  if (code <= 0) {
    sendJson(502, "{\"error\":{\"message\":\"AI request failed (network/timeout)\"}}");
    return;
  }
  if (payload.isEmpty()) {
    sendJson(502, "{\"error\":{\"message\":\"empty AI response\"}}");
    return;
  }

  sendJson(code, payload);
}

// GET /api/settings -> non-secret settings stored in NVS, so the browser never
// has to keep credentials. Passwords / API keys are reported as flags only.
void handleSettingsGet() {
  char buf[640];
  snprintf(buf, sizeof(buf),
           "{\"ok\":true,\"ssid\":\"%s\",\"api_url\":\"%s\",\"api_model\":\"%s\","
           "\"has_pass\":%s,\"has_api_key\":%s,\"ap_pass_set\":%s}",
           jsonEscape(cfg.ssid).c_str(),
           jsonEscape(cfg.apiUrl).c_str(),
           jsonEscape(cfg.apiModel).c_str(),
           cfg.pass.isEmpty() ? "false" : "true",
           cfg.apiKey.isEmpty() ? "false" : "true",
           cfg.apPass.isEmpty() ? "false" : "true");
  sendJson(200, buf);
}

void handleSettings() {
  if (!server.hasArg("plain")) {
    sendJson(400, "{\"ok\":false,\"error\":\"empty request body\"}");
    return;
  }
  String body = server.arg("plain");

  String newSsid, newPass, newKey, newUrl, newModel, newApPass;
  bool hasSsid = false, hasApPass = false;
  bool wifiChanged = false, apChanged = false;
  // UI ส่ง true เมื่อยังต่อเน็ตไม่ได้ — ให้ลองเชื่อมต่อใหม่ทันทีแม้ค่าไม่เปลี่ยน
  bool forceJoin = false;
  jsonReadBool(body, "reconnect", forceJoin);

  hasSsid = jsonReadString(body, "ssid", newSsid) || jsonReadString(body, "wifiSsid", newSsid);
  if (hasSsid) newSsid.trim();
  if (hasSsid && newSsid.isEmpty()) {
    // ห้ามเขียนทับ credentials เดิมด้วย SSID ว่าง
    sendJson(400, "{\"ok\":false,\"error\":\"SSID must not be empty\"}");
    return;
  }

  hasApPass = jsonReadString(body, "apPassword", newApPass);
  if (hasApPass && !newApPass.isEmpty() &&
      (newApPass.length() < 8 || newApPass.length() > 63)) {
    sendJson(400, "{\"ok\":false,\"error\":\"AP password must be 8-63 characters\"}");
    return;
  }

  if (hasSsid) {
    if (newSsid != cfg.ssid) wifiChanged = true;
    cfg.ssid = newSsid;
  }
  if (jsonReadString(body, "password", newPass) || jsonReadString(body, "wifiPass", newPass)) {
    // ช่องรหัสว่าง = คงรหัสเดิม (ฟอร์มไม่ได้ pre-fill รหัสจริงจากอุปกรณ์)
    // เว้นแต่ SSID เปลี่ยน ซึ่งแปลว่าเป็นเครือข่ายใหม่
    if (!newPass.isEmpty() || wifiChanged) {
      if (newPass != cfg.pass) wifiChanged = true;
      cfg.pass = newPass;
    }
  }
  if (hasApPass && !newApPass.isEmpty() && newApPass != cfg.apPass) {
    cfg.apPass = newApPass;
    apChanged = true;
  }

  if (jsonReadString(body, "API_KEY", newKey) || jsonReadString(body, "apiKey", newKey)) {
    newKey.trim();
    // ช่องว่าง = ใช้คีย์เดิมที่เก็บใน NVS (ฟอร์มไม่ได้ส่งคีย์จริงกลับมา)
    if (!newKey.isEmpty()) cfg.apiKey = newKey;
  }
  bool clearKey = false;
  jsonReadBool(body, "clearApiKey", clearKey);
  if (clearKey) cfg.apiKey = "";
  if (jsonReadString(body, "AI_BASE_URL", newUrl) || jsonReadString(body, "apiUrl", newUrl)) {
    newUrl.trim();
    if (!newUrl.isEmpty()) cfg.apiUrl = newUrl;
  }
  if (jsonReadString(body, "AI_MODEL", newModel) || jsonReadString(body, "apiModel", newModel)) {
    newModel.trim();
    if (!newModel.isEmpty()) cfg.apiModel = newModel;
  }

  saveConfig();

  // ต่อใหม่เฉพาะเมื่อค่า Wi-Fi เปลี่ยน — การกดบันทึกค่า AI API อย่างเดียว
  // ต้องไม่ไปกระตุ้นการสแกน Wi-Fi ที่ทำให้ AP กระตุก
  bool shouldJoin = wifiChanged || (forceJoin && !cfg.ssid.isEmpty());
  if (shouldJoin && !cfg.ssid.isEmpty()) {
    Serial.printf("[wifi] joining \"%s\"\n", cfg.ssid.c_str());
    fallbackActive = false;
    staFailCount = 0;
    staBssidValid = false;   // SSID/รหัสใหม่อาจอยู่คนละ BSSID/channel
    WiFi.disconnect();  // ตัดการเชื่อมต่อเดิมก่อนสลับเครือข่าย
    staRetryDelay = STA_RETRY_MIN_MS;
    startStaJoin(false);
    staAnnounced = false;
  }

  // Changing the AP password drops every AP client, so restart the AP a
  // little later — after this HTTP response has been sent.
  if (apChanged) {
    apRestartAt = millis() + AP_RESTART_DELAY_MS;
  }

  char resp[96];
  snprintf(resp, sizeof(resp),
           "{\"ok\":true,\"wifi_changed\":%s,\"ap_restart\":%s}",
           wifiChanged ? "true" : "false",
           apChanged ? "true" : "false");
  sendJson(200, resp);
}

// POST /api/wifi/reconnect -> join the saved network right now. The user asked
// for it explicitly, so this runs even while an AP client is connected.
void handleWifiReconnect() {
  if (cfg.ssid.isEmpty()) {
    sendJson(400, "{\"ok\":false,\"error\":\"no saved network\"}");
    return;
  }
  fallbackActive = false;
  staFailCount = 0;
  staBssidValid = false;
  staRetryDelay = STA_RETRY_MIN_MS;
  WiFi.disconnect();
  startStaJoin(false);
  staAnnounced = false;
  sendJson(200, "{\"ok\":true}");
}

// POST /api/wifi/forget -> forget the saved uplink so the box stops hunting for
// a network that is no longer around. The setup AP keeps running.
void handleWifiForget() {
  cfg.ssid = "";
  cfg.pass = "";
  cfg.okSsid = "";
  cfg.okPass = "";
  saveConfig();

  fallbackActive = false;
  staFailCount = 0;
  staBssidValid = false;
  staChannel = 0;
  staAnnounced = false;
  WiFi.disconnect();

  Serial.println("[wifi] saved network forgotten (AP only)");
  sendJson(200, "{\"ok\":true}");
}

void handleNotFound() {
  // The UI requests the JS with "?v=5"; be tolerant of the query string.
  if (server.uri().startsWith("/powerbox-control.js")) {
    handleJs();
    return;
  }
  server.sendHeader("Cache-Control", "no-store");
  server.send(404, "text/plain; charset=utf-8", "Not found");
}

/* ── Wi-Fi status helpers ────────────────────────────────────────────── */

// The AP follows the uplink channel when known: the single radio cannot serve
// two channels, and starting on the right one avoids dropping AP clients every
// time the uplink comes back.
uint8_t apChannel() {
  return staChannel ? staChannel : 1;
}

// Target of the next join attempt. Normally the network the user saved last;
// after repeated failures the last network that actually worked.
const String &joinSsid() { return fallbackActive ? cfg.okSsid : cfg.ssid; }
const String &joinPass() { return fallbackActive ? cfg.okPass : cfg.pass; }

// useCache = connect straight to the remembered channel/BSSID, which skips the
// full-channel scan that would knock AP clients off for a second or two.
void startStaJoin(bool useCache) {
  const String &ssid = joinSsid();
  const String &pass = joinPass();
  if (ssid.isEmpty()) return;

  staJoinStartedAt = millis();
  lastWifiRetry = millis();

  if (useCache && staBssidValid && staChannel) {
    WiFi.begin(ssid.c_str(), pass.c_str(), staChannel, staBssid);
    Serial.printf("[wifi] join \"%s\" (ch %u, no scan)\n",
                  ssid.c_str(), (unsigned)staChannel);
  } else {
    WiFi.begin(ssid.c_str(), pass.c_str());
    Serial.printf("[wifi] join \"%s\" (scan)\n", ssid.c_str());
  }
}

void printNetworkInfo() {
  Serial.println();
  Serial.println("--------- PowerBox network ---------");
  Serial.printf("AP SSID   : %s\n", WiFi.softAPSSID().c_str());
  Serial.printf("AP pass   : %s\n", cfg.apPass.isEmpty() ? "(none)" : "(set, 8+ chars)");
  Serial.printf("AP URL    : http://%s\n", WiFi.softAPIP().toString().c_str());
  Serial.printf("Share net : %s\n", naptActive ? "ON (NAPT)" : "auto - starts when the uplink is up");
  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("Home Wi-Fi: %s\n", WiFi.SSID().c_str());
    Serial.printf("STA IP    : http://%s\n", WiFi.localIP().toString().c_str());
    Serial.println("mDNS      : http://powerbox.local");
  } else {
    Serial.println("Home Wi-Fi: not connected (setup AP only)");
  }
  if (!cfg.okSsid.isEmpty() && cfg.okSsid != cfg.ssid) {
    Serial.printf("Last good : %s (fallback)\n", cfg.okSsid.c_str());
  }
  Serial.println("------------------------------------");
  Serial.println();
}

// Wi-Fi events: makes AP/client problems visible on the serial log.
void onWifiEvent(arduino_event_id_t event, arduino_event_info_t info) {
  switch (event) {
    case ARDUINO_EVENT_WIFI_AP_START:
      Serial.printf("[wifi] AP started: \"%s\"\n", WiFi.softAPSSID().c_str());
      break;
    case ARDUINO_EVENT_WIFI_AP_STAIPASSIGNED:
      Serial.printf("[wifi] AP client joined, IP %s\n",
                    IPAddress(info.wifi_ap_staipassigned.ip.addr).toString().c_str());
      break;
    case ARDUINO_EVENT_WIFI_AP_STADISCONNECTED:
      Serial.println("[wifi] AP client left");
      break;
    case ARDUINO_EVENT_WIFI_STA_GOT_IP: {
      bool wasFallback = fallbackActive;
      staRetryDelay = STA_RETRY_MIN_MS;
      staFailCount = 0;
      fallbackActive = false;
      staChannel = WiFi.channel();
      const uint8_t *bssid = WiFi.BSSID();
      if (bssid) {
        memcpy(staBssid, bssid, 6);
        staBssidValid = true;
      }
      // Remember the network that really worked, so a typo in a later setting
      // can fall back to it. Do not overwrite it when we just connected to it.
      if (!wasFallback &&
          (cfg.ssid != cfg.okSsid || cfg.pass != cfg.okPass)) {
        cfg.okSsid = cfg.ssid;
        cfg.okPass = cfg.pass;
        saveOkPending = true;
      }
      Serial.printf("[wifi] STA got IP %s (ch %u)\n",
                    WiFi.localIP().toString().c_str(), (unsigned)staChannel);
      break;
    }
    case ARDUINO_EVENT_WIFI_STA_DISCONNECTED:
      lastDisconnectReason = (int)info.wifi_sta_disconnected.reason;
      Serial.printf("[wifi] STA disconnected (reason %d)\n", lastDisconnectReason);
      // Three misses on the saved network -> try the last known-good one;
      // three misses there too -> go back, so it keeps alternating slowly.
      if (++staFailCount >= 3) {
        staFailCount = 0;
        staBssidValid = false;
        if (!fallbackActive && !cfg.okSsid.isEmpty() && cfg.okSsid != cfg.ssid) {
          fallbackActive = true;
          Serial.printf("[wifi] falling back to last known-good \"%s\"\n",
                        cfg.okSsid.c_str());
        } else if (fallbackActive) {
          fallbackActive = false;
          Serial.println("[wifi] fallback failed too - back to the saved network");
        }
      }
      break;
    default:
      break;
  }
}

void beginWifi() {
  WiFi.persistent(false);
  WiFi.setSleep(false);
  // Retries are driven by loop() only: the core's own reconnect would scan
  // behind our back and make the AP unreachable while the uplink is missing.
  WiFi.setAutoReconnect(false);
  WiFi.mode(WIFI_AP_STA);

  // Explicit AP addressing + DHCP pool (same as the upstream repo), so clients
  // always get an address instead of falling back to 169.254.x.x.
  if (!WiFi.softAPConfig(AP_IP, AP_IP, AP_MASK, AP_LEASE)) {
    Serial.println("[wifi] softAPConfig failed");
  }

  bool apOk = WiFi.softAP(AP_SSID_NAME, cfg.apPass.c_str(), apChannel(), 0, AP_MAX_CLIENTS);
  Serial.printf("[wifi] softAP \"%s\" %s, IP %s (ch %u)\n",
                AP_SSID_NAME, apOk ? "OK" : "FAILED",
                WiFi.softAPIP().toString().c_str(), (unsigned)apChannel());

  if (!cfg.ssid.isEmpty()) {
    Serial.printf("[wifi] connecting to \"%s\"\n", cfg.ssid.c_str());
    startStaJoin(false);
  } else {
    Serial.println("[wifi] no saved credentials - setup AP only");
  }
}

}  // namespace

/* ── Arduino lifecycle ───────────────────────────────────────────────── */

void setup() {
  Serial.begin(SERIAL_BAUD);
  delay(300);
  Serial.println();
  Serial.println("PowerBox ESP32 booting...");

  // Relays first: pre-load HIGH before switching to open-drain so the pin
  // never glitches LOW (which would energise an active-low relay). In this
  // init window both coils are released, so the master is CUT: no load current
  // flows while the ACS712 zero is measured below. applyPower(false, false)
  // right after keeps it CUT (boot state = box off) until the UI switches it
  // on, so a power cut or reboot never energises the load by itself.
  digitalWrite(OUTPUT1_PIN, HIGH);
  digitalWrite(OUTPUT2_PIN, HIGH);
  if (OUTPUT_ACTIVE_LOW) {
    pinMode(OUTPUT1_PIN, OUTPUT_OPEN_DRAIN);
    pinMode(OUTPUT2_PIN, OUTPUT_OPEN_DRAIN);
  } else {
    pinMode(OUTPUT1_PIN, OUTPUT);
    pinMode(OUTPUT2_PIN, OUTPUT);
  }

  // ADC setup before anything is read. All three pins are ADC1, which keeps
  // working while Wi-Fi is on.
  analogReadResolution(12);
  analogSetPinAttenuation(AC_PIN, ADC_11db);
  analogSetPinAttenuation(DC_PIN, ADC_11db);
  analogSetPinAttenuation(AMP_PIN, ADC_11db);

  // ACS712 zero point. The master relay is still released here (power cut),
  // so no load current flows while we measure the offset.
  calibrateCurrentZero();

  applyPower(false, false);
  Serial.printf("[power] boot master=OFF (power cut) dc=OFF (out1=%d out2=%d)\n",
                output1State ? 1 : 0, output2State ? 1 : 0);

  // Show the last live battery reading until the box is switched on again.
  battPct = loadSavedBattPct();
  sampleSensors();
  Serial.printf("[adc] first: ac=%.1fV dc=%.2fV amp=%.2fA\n",
                acVolts, dcVolts, amps);

  loadConfig();
  beginWifi();
  WiFi.onEvent(onWifiEvent);

  if (MDNS.begin("powerbox")) {
    MDNS.addService("http", "tcp", 80);
    Serial.println("[mdns] http://powerbox.local");
  }

  server.on("/", HTTP_GET, handleRoot);
  server.on("/test", HTTP_GET, handleTest);
  server.on("/powerbox-control.js", HTTP_GET, handleJs);
  server.on("/api/chat", HTTP_POST, handleChat);
  server.on("/api/settings", HTTP_POST, handleSettings);
  server.on("/api/settings", HTTP_GET, handleSettingsGet);
  server.on("/api/status", HTTP_GET, handleStatus);
  server.on("/api/sensors", HTTP_GET, handleSensors);
  server.on("/api/sensors/recal", HTTP_POST, handleSensorsRecal);
  // GET too, so the calibration can be triggered from a phone browser.
  server.on("/api/sensors/recal", HTTP_GET, handleSensorsRecal);
  server.on("/api/power", HTTP_GET, handlePowerGet);
  server.on("/api/power", HTTP_POST, handlePowerSet);
  server.on("/api/wifi/scan", HTTP_GET, handleWifiScan);
  server.on("/api/wifi/reconnect", HTTP_POST, handleWifiReconnect);
  server.on("/api/wifi/forget", HTTP_POST, handleWifiForget);
  server.on("/favicon.ico", HTTP_GET, []() { server.send(204); });

  // Captive-portal probes used by Android / iOS / Windows.
  server.on("/generate_204", HTTP_GET, redirectToPortal);
  server.on("/gen_204", HTTP_GET, redirectToPortal);
  server.on("/hotspot-detect.html", HTTP_GET, redirectToPortal);
  server.on("/connecttest.txt", HTTP_GET, redirectToPortal);
  server.on("/ncsi.txt", HTTP_GET, redirectToPortal);
  server.onNotFound(handleNotFound);

  server.begin();
  Serial.println("[http] listening on port 80");

  // Live push channel (SSE) on its own asynchronous server. Separate port keeps
  // it independent from the blocking handlers on port 80, and DefaultHeaders is
  // what gives the browser the CORS header for the cross-port EventSource.
  DefaultHeaders::Instance().addHeader("Access-Control-Allow-Origin", "*");
  sseServer.addHandler(&sseEvents);
  sseServer.begin();
  Serial.printf("[sse] listening on port %u\n", (unsigned)SSE_PORT);

  printNetworkInfo();
}

void loop() {
  server.handleClient();

  unsigned long now = millis();
  bool connected = (WiFi.status() == WL_CONNECTED);

  // Apply a pending AP password change after the HTTP response was flushed.
  if (apRestartAt != 0 && (long)(now - apRestartAt) >= 0) {
    apRestartAt = 0;
    Serial.println("[wifi] applying new AP password");
    WiFi.softAP(AP_SSID_NAME, cfg.apPass.c_str(), apChannel(), 0, AP_MAX_CLIENTS);
    naptActive = false;  // re-apply sharing on the next tick
  }

  if (connected && !staAnnounced) {
    staAnnounced = true;
    everConnected = true;
    Serial.printf("[wifi] connected to \"%s\" - http://%s\n",
                  WiFi.SSID().c_str(), WiFi.localIP().toString().c_str());
    printNetworkInfo();
  }

  if (!connected && staAnnounced) {
    staAnnounced = false;
    Serial.println("[wifi] connection lost");
  }

  // Enable/disable internet sharing (NAPT) to match config + uplink state.
  applyShareState();

  // Sample the analog inputs once per second (~40-80 ms per pass).
  if (now - lastSensorRead >= SENSOR_INTERVAL_MS) {
    lastSensorRead = now;
    sampleSensors();
  }

  // Periodic serial line so the readings can be compared with a multimeter.
  if (now - lastSensorLog >= SENSOR_LOG_INTERVAL_MS) {
    lastSensorLog = now;
    Serial.printf("[adc] ac=%.3fV (pp %umV) dc=%.2fV (%.0fmV) amp=%.2fA "
                  "(ac %.2f dc %+.2f) bat=%d%%\n",
                  acVolts, (unsigned)(acDebug.mvMax >= acDebug.mvMin ? acDebug.mvMax - acDebug.mvMin : 0),
                  dcVolts, lastDcMv, amps, ampsAc, ampsDc, battPct);
  }

  // Keep trying the saved credentials with exponential backoff, but never while
  // an AP client is connected: a join attempt scans all channels on the single
  // radio and makes the setup AP unreachable for a couple of seconds.
  bool apBusy = (WiFi.softAPgetStationNum() > 0);
  bool joinDue = (now - lastWifiRetry > staRetryDelay) &&
                 (now - staJoinStartedAt > STA_JOIN_TIMEOUT_MS);
  if (!connected && !apBusy && !joinSsid().isEmpty() && joinDue) {
    Serial.printf("[wifi] retrying \"%s\" (backoff %lus%s)\n",
                  joinSsid().c_str(), staRetryDelay / 1000UL,
                  fallbackActive ? ", fallback" : "");
    startStaJoin(true);
    staRetryDelay = min(staRetryDelay * 2UL, STA_RETRY_MAX_MS);
  }

  // NVS write requested by the Wi-Fi event callback (must not run in the
  // event task).
  if (saveOkPending) {
    saveOkPending = false;
    saveConfig();
  }
}
