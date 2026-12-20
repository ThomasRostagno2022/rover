/*
  Desk Air Display
  ----------------
  Elecrow CrowPanel Advance 4.3" (ESP32-S3, 800x480) + Adafruit SCD-41 CO2 sensor
  + Adafruit I2C rotary encoder (seesaw) + speaker.

  What it does
  - Shows room CO2 (green/amber/red), temperature and humidity.
  - Shows NYC weather for Hudson Square (Open-Meteo, no key needed).
  - A knob-driven timer with a chime.
  - Once an hour (7 AM - 9 PM ET) asks Claude for one sharp, relevant note
    plus a small drawing, and shows it in the big panel.
  - Air coach: keeps a week of CO2 readings; once a day (8 AM) Claude looks for
    the pattern and sets a timed reminder, e.g. "open the window at 1:30".
  - When a focus timer of 10+ minutes ends, Claude suggests the break.
  - Tap Claude's panel to ask a quick question ("Go out now?", "Air the room?"...).
  - Do-not-disturb 9 PM - 7 AM ET: screen and knob light off, no automatic Claude
    calls. Any touch or knob turn wakes the screen for 30 seconds.

  First start (or hold the knob down while powering on): the display creates a
  Wi-Fi network called "DeskAir-Setup". Join it from your phone and enter your
  Wi-Fi name, password and Claude API key. Nothing secret lives in this code.

  Arduino IDE settings (Tools menu):
    Board: ESP32S3 Dev Module
    Flash Size: 16MB (128Mb)
    PSRAM: OPI PSRAM
    Partition Scheme: 16M Flash (3MB APP/9.9MB FATFS)
    USB CDC On Boot: Disabled   (this board's USB goes through a USB-to-serial chip)
  Libraries (Tools > Manage Libraries):
    LovyanGFX (lovyan03), Adafruit seesaw Library (+ Adafruit BusIO), ArduinoJson (Benoit Blanchon, v7)
*/

#include <Arduino.h>
#include <Wire.h>
#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <Preferences.h>
#include <ArduinoJson.h>
#include <Adafruit_seesaw.h>
#include <seesaw_neopixel.h>
#include <ESP_I2S.h>
#include <time.h>
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_random.h"
#include "esp_heap_caps.h"
#include "LGFX_CrowPanel43.h"
#include "fonts_vlw.h"          // anti-aliased fonts, built by tools/make_fonts.py
#if __has_include("secrets.h")
#include "secrets.h"   // optional, see secrets.example.h
#endif

// ============================================================
// Settings you might want to change
// ============================================================
static const char *DEFAULT_MODEL = "claude-sonnet-5-5";
static const char *CLAUDE_EFFORT = "medium";       // low | medium | high
static const bool USE_REFUSAL_FALLBACK = true;     // server-side fallback if Claude declines
static const char *QUICK_MODEL = "claude-haiku-5-5"; // fast + cheap: tap-to-ask answers and break ideas
static const char *QUICK_EFFORT = "low";
static const int COACH_HOUR = 8;                   // daily air coach runs from this hour (once a day)
static const int BREAK_MIN_TIMER_MIN = 10;         // timers at least this long get a break suggestion

static const float LAT = 40.7262f;                 // Hudson Square, Manhattan
static const float LON = -74.0080f;
static const char *PLACE = "Hudson Square, Manhattan, New York City";
static const char *TZ_INFO = "EST5EDT,M3.2.0,M11.1.0";   // America/New_York

static const int DND_START_HOUR = 21;              // 9 PM
static const int DND_END_HOUR = 7;                 // 7 AM
static const uint32_t DND_WAKE_MS = 30000;         // screen stays on this long after you touch it at night

static const uint8_t BACKLIGHT_DAY = 20;           // 0 = brightest, 245 = off
static const uint8_t BACKLIGHT_NIGHT_WAKE = 150;   // dimmer when woken at night
static const int KNOB_DIR = -1;                    // flip to 1 if the knob turns the wrong way

static const uint32_t WEATHER_EVERY_MS = 20UL * 60UL * 1000UL;
static const uint32_t ON_DEMAND_MIN_GAP_MS = 2UL * 60UL * 1000UL;

// ============================================================
// Board pins and addresses (from Elecrow's examples)
// ============================================================
static const int I2C_SDA = 15, I2C_SCL = 16;
static const uint8_t BOARD_CTRL = 0x30;            // backlight / amplifier helper chip
static const uint8_t ADDR_TOUCH = 0x5D;
static const uint8_t ADDR_SCD4X = 0x62;
static const uint8_t ADDR_KNOB = 0x36;
static const int SPK_BCLK = 5, SPK_LRCLK = 6, SPK_DATA = 4;
static const int SS_SWITCH = 24, SS_NEOPIX = 6;

// ============================================================
// Globals
// ============================================================
LGFX gfx;
LGFX_Sprite frame(&gfx);

// Smooth (anti-aliased) fonts kept loaded side by side.
struct SmoothFont { lgfx::PointerWrapper data; lgfx::VLWfont font; bool ok = false; const lgfx::IFont *fallback; };
SmoothFont fHuge, fBig, fTitle, fBody, fLabel, fMono;
void loadSmooth(SmoothFont &f, const uint8_t *arr, size_t len, const lgfx::IFont *fallback) {
  f.fallback = fallback;
  f.data.set(arr, len);
  f.ok = f.font.loadFont(&f.data);
  if (!f.ok) Serial.println("Smooth font failed to load, using a built-in font");
}
void useF(SmoothFont &f, float size = 1.0f) {
  frame.setFont(f.ok ? (const lgfx::IFont *)&f.font : f.fallback);
  frame.setTextSize(size);
}
Adafruit_seesaw knob;
seesaw_NeoPixel knobPixel(1, SS_NEOPIX, NEO_GRB + NEO_KHZ800);
I2SClass i2s;
Preferences prefs;
SemaphoreHandle_t dataLock;

String cfgSsid, cfgPass, cfgKey, cfgModel;
bool haveKnob = false, haveScd = false, haveAudio = false;

// --- sensor ---
struct Air {
  bool valid = false;
  uint16_t co2 = 0;
  float tempF = 0, rh = 0;
  uint16_t maxToday = 0;
} air;
static const int HIST_N = 36;                      // one sample every 5 min = 3 h
uint16_t co2Hist[HIST_N];
int histCount = 0, histHead = 0;
uint32_t lastHistMs = 0;

// One week of CO2 as 15-minute averages, for the daily air coach. Kept in flash.
static const int WK_Q = 96;                        // quarter hours per day
uint16_t co2Week[7][WK_Q];                         // [weekday][quarter], 0 = no data
int32_t co2WeekDay[7];                             // which day (day number) each row holds
uint32_t wkSum = 0; uint16_t wkCount = 0;
int wkRow = -1, wkQ = -1, wkCommits = 0; int32_t wkDay = -1;

// --- weather ---
struct Weather {
  bool valid = false;
  float tNow = 0, feels = 0, wind = 0, hi = 0, lo = 0;
  int code = 0;
  int isDay = 1;
  uint8_t pop[12] = {0}, hour[12] = {0};
  int nHours = 0;
  String sunset;          // "4:31 PM"
  String rainNote;        // "Rain likely 4 PM (70%)" or ""
  String next12;          // compact text for Claude
  uint32_t fetchedMs = 0;
} weather;

// --- Claude note ---
struct Shape {
  uint8_t kind;           // 0 rect, 1 roundrect, 2 circle, 3 line, 4 triangle
  int16_t x1, y1, x2, y2, x3, y3, r;
  uint16_t color;
  bool filled;
};
static const int MAX_SHAPES = 24;
struct Note {
  bool valid = false;
  String title, body, tone, timeLabel;
  String source;          // "" = hourly note, "AIR COACH", "BREAK"
  Shape shapes[MAX_SHAPES];
  int nShapes = 0;
} note;
String recentNotes[3];
String netStatus = "Starting...";

// --- air coach ---
String coachInsight;                               // this morning's finding, shared with the hourly note
int coachRemindMin = -1;                           // minute of the day for the reminder, -1 = none
int32_t coachRemindDay = -1;
String coachRemindText;
int32_t lastCoachDay = -1;
uint32_t lastCoachOkMs = 0;

// --- tap to ask ---
enum AskState { ASK_MENU, ASK_WAIT, ASK_ANSWER, ASK_ERROR };
struct AskQ { const char *label; const char *prompt; };
const AskQ ASK_QS[4] = {
  { "Go out now?", "Is now a good time to step outside for a walk or errand, or should I wait? Consider rain chances over the next hours, temperature, wind and daylight left." },
  { "Air the room?", "Should I open a window to air the room now, and for how many minutes? Consider CO2 now and its trend, outside temperature, wind and rain." },
  { "What to wear?", "What should I wear if I go out in the next couple of hours? Consider temperature, feels-like, wind and rain chances." },
  { "Break or keep going?", "Should I take a break now or keep focusing? Consider how long I have focused today, whether a timer is running, the time of day and the room CO2." },
};
volatile int askState = ASK_MENU;
int askIdx = 0;
String askAnswer, askTone;
uint32_t askStartMs = 0;

// requests for the network task
volatile int askRequested = -1;
volatile int breakRequestedMin = 0;
volatile bool coachRequested = false;
TaskHandle_t netTaskHandle = nullptr;
void pokeNet() { if (netTaskHandle) xTaskNotifyGive(netTaskHandle); }

// --- timer ---
enum Screen { HOME, SET, ALARM, SETUP_PORTAL, DIAG, ASK };
Screen screen = HOME;
int setMin = 10;
bool tRunning = false, tPaused = false;
int32_t tRemainMs = 0, tTotalMs = 0;
uint32_t tLastMs = 0, alarmStartMs = 0, lastChimeMs = 0, setIdleMs = 0;
int timersToday = 0, focusMinToday = 0, lastYday = -1;

// --- display / interaction ---
volatile bool dirty = true;
uint32_t lastDrawMs = 0, lastInteractMs = 0;
bool screenOn = true;
uint8_t currentBacklight = 255;
String toastText;
uint32_t toastUntil = 0;
volatile bool claudeRequested = false;
volatile bool weatherRequested = false;
uint32_t lastOnDemandMs = 0;

// shared snapshot for the network task
struct Snapshot {
  bool airValid; uint16_t co2, maxToday, co2HourAgo; float tempF, rh;
  String co2Trend;
  int timersToday, focusMin; bool tRunning; int tLeftMin, tTotalMin;
} snap;

// ============================================================
// Small helpers
// ============================================================
static inline uint16_t C(uint32_t rgb) { return lgfx::color565((rgb >> 16) & 0xFF, (rgb >> 8) & 0xFF, rgb & 0xFF); }

const uint16_t COL_BG = C(0x0E1117), COL_CARD = C(0x151B25), COL_LINE = C(0x222A35);
const uint16_t COL_INK = C(0xE8EDF3), COL_MUTED = C(0x8C97A6);
const uint16_t COL_GOOD = C(0x3FBF7F), COL_WARN = C(0xF0A63A), COL_BAD = C(0xEF5A4C), COL_INFO = C(0x5AA7E8);

bool timeValid(struct tm &t) { return getLocalTime(&t, 0) && t.tm_year > 120; }

// Consecutive local day number (changes at local midnight).
int32_t dayNumOf(const struct tm &t) {
  struct tm c = t; c.tm_hour = 12; c.tm_min = 0; c.tm_sec = 0; c.tm_isdst = -1;
  return (int32_t)(mktime(&c) / 86400);
}

bool isDnd() {
  struct tm t;
  if (!timeValid(t)) return false;
  return t.tm_hour >= DND_START_HOUR || t.tm_hour < DND_END_HOUR;
}

String hour12(int h, int m, bool withMin) {
  int hh = h % 12; if (hh == 0) hh = 12;
  char b[16];
  if (withMin) snprintf(b, sizeof b, "%d:%02d %s", hh, m, h < 12 ? "AM" : "PM");
  else snprintf(b, sizeof b, "%d %s", hh, h < 12 ? "AM" : "PM");
  return String(b);
}

// Keep only characters the built-in fonts can draw.
String asciiOnly(const String &in) {
  String out; out.reserve(in.length());
  for (size_t i = 0; i < in.length(); i++) {
    uint8_t c = in[i];
    if (c >= 32 && c < 127) { out += (char)c; continue; }
    if (c == 0xE2 && i + 2 < in.length()) {          // common UTF-8 punctuation
      uint8_t c2 = in[i + 1], c3 = in[i + 2];
      if (c2 == 0x80 && (c3 == 0x98 || c3 == 0x99)) out += '\'';
      else if (c2 == 0x80 && (c3 == 0x9C || c3 == 0x9D)) out += '"';
      else if (c2 == 0x80 && (c3 == 0x93 || c3 == 0x94)) out += '-';
      else if (c2 == 0x80 && c3 == 0xA6) out += "...";
      i += 2; continue;
    }
    if (c == 0xC2 && i + 1 < in.length() && (uint8_t)in[i + 1] == 0xB0) { out += " deg"; i++; continue; }
    // skip other multi-byte characters
    if ((c & 0xE0) == 0xC0) i += 1; else if ((c & 0xF0) == 0xE0) i += 2; else if ((c & 0xF8) == 0xF0) i += 3;
  }
  return out;
}

void setStatus(const String &s) {
  bool changed;
  xSemaphoreTake(dataLock, portMAX_DELAY);
  changed = netStatus != s;
  netStatus = s;
  xSemaphoreGive(dataLock);
  if (changed) dirty = true;
}

// ============================================================
// Error codes (see firmware/README.md for the full table)
// ============================================================
static const char *FW_VERSION = "1.5";
String eWifi, eNet, eTime, eWeather, eClaude, eHw, eCo2, eKnob;
int wifiReason = 0;
int lastWeatherHttp = 0, lastClaudeHttp = 0;
uint32_t lastWeatherOkMs = 0, lastClaudeOkMs = 0;
String lastHttpErr, i2cFound;
int co2ReadFails = 0;

void setErr(String &slot, const String &v) {
  bool changed = false;
  xSemaphoreTake(dataLock, portMAX_DELAY);
  if (slot != v) { slot = v; changed = true; }
  xSemaphoreGive(dataLock);
  if (changed) { Serial.println(v.length() ? "[ERROR] " + v : String("[cleared]")); dirty = true; }
}

// The one error worth showing on the home screen, most important first.
String topError() {
  String out;
  xSemaphoreTake(dataLock, portMAX_DELAY);
  const String *order[] = { &eWifi, &eNet, &eClaude, &eWeather, &eTime, &eHw };
  for (auto e : order) if (e->length()) { out = *e; break; }
  xSemaphoreGive(dataLock);
  return out;
}

const char *wifiReasonText(int r) {
  switch (r) {
    case 2: case 15: case 202: case 204: return "password rejected";
    case 201: case 211: case 212: return "network not found (2.4 GHz?)";
    case 210: return "router security not supported (WPA3-only?)";
    case 200: return "signal lost";
    case 203: return "router refused the connection";
    case 205: return "connection failed";
    case 8: return "left the network";
    default: return "could not join";
  }
}
String wifiCode(int r) {
  switch (r) {
    case 201: case 211: case 212: return "W02";
    case 2: case 15: case 202: case 204: return "W03";
    case 210: return "W05";
    case 200: return "W06";
    default: return "W04";
  }
}

void toast(const String &s) { toastText = s; toastUntil = millis() + 1600; dirty = true; }

// ============================================================
// Board helper chip (backlight, amplifier)
// ============================================================
bool i2cPresent(uint8_t a) { Wire.beginTransmission(a); return Wire.endTransmission() == 0; }

bool boardCmd(uint8_t c) { Wire.beginTransmission(BOARD_CTRL); Wire.write(c); return Wire.endTransmission() == 0; }

void setBacklight(uint8_t level) {
  if (level == currentBacklight) return;
  currentBacklight = level;
  boardCmd(level);
}

void boardInit() {
  // Same start-up handshake as Elecrow's example, with a time limit.
  uint32_t start = millis();
  while (!(i2cPresent(BOARD_CTRL) && i2cPresent(ADDR_TOUCH)) && millis() - start < 4000) {
    boardCmd(250);                 // wake the touch controller
    pinMode(1, OUTPUT); digitalWrite(1, LOW); delay(120); pinMode(1, INPUT);
    delay(100);
  }
  Serial.printf("Board controller %s, touch %s\n", i2cPresent(BOARD_CTRL) ? "ok" : "MISSING", i2cPresent(ADDR_TOUCH) ? "ok" : "MISSING");
  setBacklight(BACKLIGHT_DAY);
}

// ============================================================
// SCD-41 (direct I2C, no library needed)
// ============================================================
uint8_t scdCrc(const uint8_t *d, int n) {
  uint8_t crc = 0xFF;
  for (int i = 0; i < n; i++) {
    crc ^= d[i];
    for (int b = 0; b < 8; b++) crc = (crc & 0x80) ? (uint8_t)((crc << 1) ^ 0x31) : (uint8_t)(crc << 1);
  }
  return crc;
}
bool scdCmd(uint16_t cmd) {
  Wire.beginTransmission(ADDR_SCD4X); Wire.write(cmd >> 8); Wire.write(cmd & 0xFF);
  return Wire.endTransmission() == 0;
}
bool scdRead(uint16_t cmd, uint16_t *words, int n) {
  if (!scdCmd(cmd)) return false;
  delay(2);
  if (Wire.requestFrom((int)ADDR_SCD4X, n * 3) != n * 3) return false;
  for (int i = 0; i < n; i++) {
    uint8_t b[3] = { (uint8_t)Wire.read(), (uint8_t)Wire.read(), (uint8_t)Wire.read() };
    if (scdCrc(b, 2) != b[2]) return false;
    words[i] = ((uint16_t)b[0] << 8) | b[1];
  }
  return true;
}
void scdInit() {
  haveScd = i2cPresent(ADDR_SCD4X);
  if (!haveScd) { Serial.println("SCD-41 not found at 0x62"); return; }
  scdCmd(0x3F86); delay(500);     // stop any running measurement
  scdCmd(0x21B1);                 // start periodic measurement (new value every 5 s)
  Serial.println("SCD-41 started");
}
void scdPoll() {
  if (!haveScd) return;
  uint16_t ready;
  if (!scdRead(0xE4B8, &ready, 1) || (ready & 0x07FF) == 0) return;
  uint16_t w[3];
  if (!scdRead(0xEC05, w, 3)) { if (++co2ReadFails == 5) setErr(eCo2, "H11 CO2 sensor not answering - reseat its cables"); return; }
  if (co2ReadFails) { co2ReadFails = 0; setErr(eCo2, ""); }
  if (w[0] == 0) return;
  air.co2 = w[0];
  float c = -45.0f + 175.0f * w[1] / 65535.0f;
  air.tempF = c * 9.0f / 5.0f + 32.0f;
  air.rh = 100.0f * w[2] / 65535.0f;
  air.valid = true;
  if (air.co2 > air.maxToday) air.maxToday = air.co2;
  if (histCount == 0 || millis() - lastHistMs >= 5UL * 60UL * 1000UL) {
    co2Hist[histHead] = air.co2; histHead = (histHead + 1) % HIST_N;
    if (histCount < HIST_N) histCount++;
    lastHistMs = millis();
  }
  weekLog(air.co2);
  dirty = true;
}
uint16_t histAgo(int samplesBack) {   // 0 = newest
  if (samplesBack >= histCount) return 0;
  return co2Hist[(histHead - 1 - samplesBack + HIST_N * 2) % HIST_N];
}

// ---- week log (15-minute averages, saved to flash about once an hour) ----
void weekSave() {
  Preferences p;
  if (!p.begin("deskair", false)) return;
  xSemaphoreTake(dataLock, portMAX_DELAY);
  p.putBytes("co2wk", co2Week, sizeof co2Week);
  p.putBytes("co2day", co2WeekDay, sizeof co2WeekDay);
  xSemaphoreGive(dataLock);
  p.end();
}
void weekLoad() {
  memset(co2Week, 0, sizeof co2Week);
  for (int i = 0; i < 7; i++) co2WeekDay[i] = -1;
  Preferences p;
  if (!p.begin("deskair", true)) return;
  if (p.getBytesLength("co2wk") == sizeof co2Week && p.getBytesLength("co2day") == sizeof co2WeekDay) {
    p.getBytes("co2wk", co2Week, sizeof co2Week);
    p.getBytes("co2day", co2WeekDay, sizeof co2WeekDay);
  }
  lastCoachDay = p.getInt("coachday", -1);
  p.end();
}
void weekCommit() {
  if (wkCount && wkRow >= 0) {
    xSemaphoreTake(dataLock, portMAX_DELAY);
    if (co2WeekDay[wkRow] == wkDay) co2Week[wkRow][wkQ] = wkSum / wkCount;
    xSemaphoreGive(dataLock);
  }
  wkSum = 0; wkCount = 0;
  if (++wkCommits % 4 == 0) weekSave();
}
void weekLog(uint16_t ppm) {
  struct tm t;
  if (!timeValid(t)) return;
  int32_t day = dayNumOf(t);
  int row = t.tm_wday, q = t.tm_hour * 4 + t.tm_min / 15;
  if (wkCount && (row != wkRow || q != wkQ || day != wkDay)) weekCommit();
  if (co2WeekDay[row] != day) {                      // a new day reuses last week's row
    xSemaphoreTake(dataLock, portMAX_DELAY);
    memset(co2Week[row], 0, sizeof co2Week[row]);
    co2WeekDay[row] = day;
    xSemaphoreGive(dataLock);
  }
  wkRow = row; wkQ = q; wkDay = day;
  wkSum += ppm; wkCount++;
}

// The last 7 days as text for Claude: one line per day, "HH:MM=ppm" every half hour.
String buildWeekTable(int &halfHours) {
  halfHours = 0;
  struct tm t;
  if (!timeValid(t)) return "";
  int32_t today = dayNumOf(t);
  uint16_t (*wk)[WK_Q] = (uint16_t (*)[WK_Q])malloc(sizeof co2Week);
  if (!wk) return "";
  int32_t days[7];
  xSemaphoreTake(dataLock, portMAX_DELAY);
  memcpy(wk, co2Week, sizeof co2Week); memcpy(days, co2WeekDay, sizeof days);
  xSemaphoreGive(dataLock);
  String out;
  for (int32_t d = today - 6; d <= today; d++) {
    int row = -1;
    for (int r = 0; r < 7; r++) if (days[r] == d) row = r;
    if (row < 0) continue;
    String line; int n = 0;
    for (int h = 0; h < 48; h++) {
      uint16_t a = wk[row][2 * h], b = wk[row][2 * h + 1];
      uint16_t v = (a && b) ? (a + b) / 2 : (a ? a : b);
      if (!v) continue;
      char buf[16]; snprintf(buf, sizeof buf, " %02d:%02d=%u", h / 2, (h % 2) * 30, v);
      line += buf; n++;
    }
    if (!n) continue;
    time_t tt = (time_t)d * 86400 + 12 * 3600;   // inside that local day
    struct tm dt; localtime_r(&tt, &dt);
    char label[24]; strftime(label, sizeof label, "%a %b %d", &dt);
    out += String(label) + (d == today ? " (today so far)" : "") + ":" + line + "\n";
    halfHours += n;
  }
  free(wk);
  return out;
}

// ============================================================
// Speaker chime
// ============================================================
int16_t *chimeBuf = nullptr;
size_t chimeBytes = 0;

void audioInit() {
  const int rate = 16000;
  const int n1 = rate * 15 / 100, n2 = rate * 22 / 100;     // 150 ms + 220 ms
  const int n = n1 + n2;
  chimeBuf = (int16_t *)heap_caps_malloc(n * 2 * sizeof(int16_t), MALLOC_CAP_SPIRAM);
  if (!chimeBuf) return;
  for (int i = 0; i < n; i++) {
    bool first = i < n1;
    int k = first ? i : i - n1, len = first ? n1 : n2;
    float f = first ? 988.0f : 1319.0f;
    float env = min(1.0f, k / 160.0f) * (1.0f - (float)k / len);
    int16_t s = (int16_t)(sinf(2.0f * PI * f * k / rate) * 9000.0f * env);
    chimeBuf[i * 2] = 0;          // left unused
    chimeBuf[i * 2 + 1] = s;      // speaker is on the right channel
  }
  chimeBytes = n * 2 * sizeof(int16_t);
  i2s.setPins(SPK_BCLK, SPK_LRCLK, SPK_DATA);
  haveAudio = i2s.begin(I2S_MODE_STD, rate, I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO);
  boardCmd(249);                  // keep amplifier muted between chimes
  Serial.printf("Speaker %s\n", haveAudio ? "ready" : "init failed");
}
void playChime() {
  if (!haveAudio || !chimeBuf) return;
  boardCmd(248);                  // unmute
  i2s.write((uint8_t *)chimeBuf, chimeBytes);
  delay(20);
  boardCmd(249);                  // mute
}

// ============================================================
// HTTPS (uses the ESP32's built-in root certificate bundle)
// ============================================================
int httpsRequest(const char *url, bool post, const String &body, const char *apiKey, bool beta, String &out) {
  esp_http_client_config_t cfg = {};
  cfg.url = url;
  cfg.method = post ? HTTP_METHOD_POST : HTTP_METHOD_GET;
  cfg.timeout_ms = 90000;
  cfg.crt_bundle_attach = esp_crt_bundle_attach;
  cfg.buffer_size = 4096;
  cfg.buffer_size_tx = 2048;
  esp_http_client_handle_t c = esp_http_client_init(&cfg);
  if (!c) { lastHttpErr = "client init failed"; return -2; }
  if (post) {
    esp_http_client_set_header(c, "content-type", "application/json");
    esp_http_client_set_header(c, "anthropic-version", "2026-10-21");
    if (apiKey) esp_http_client_set_header(c, "x-api-key", apiKey);
    if (beta) esp_http_client_set_header(c, "anthropic-beta", "server-side-fallback-2026-07-01");
  }
  int status = -1;
  esp_err_t oe = esp_http_client_open(c, post ? body.length() : 0);
  if (oe != ESP_OK) lastHttpErr = esp_err_to_name(oe);
  if (oe == ESP_OK) {
    if (post) {
      size_t sent = 0;
      while (sent < body.length()) {
        int w = esp_http_client_write(c, body.c_str() + sent, body.length() - sent);
        if (w <= 0) break;
        sent += w;
      }
    }
    esp_http_client_fetch_headers(c);
    status = esp_http_client_get_status_code(c);
    out = "";
    char buf[1024];
    int r;
    while ((r = esp_http_client_read(c, buf, sizeof buf)) > 0) out.concat(buf, r);
  }
  esp_http_client_close(c);
  esp_http_client_cleanup(c);
  return status;
}

// ============================================================
// Weather (Open-Meteo, free, no key)
// ============================================================
const char *wxText(int code) {
  if (code == 0) return "clear";
  if (code == 1) return "mostly clear";
  if (code == 2) return "partly cloudy";
  if (code == 3) return "overcast";
  if (code == 45 || code == 48) return "fog";
  if (code >= 51 && code <= 57) return "drizzle";
  if (code >= 61 && code <= 67) return "rain";
  if (code >= 71 && code <= 77) return "snow";
  if (code >= 80 && code <= 82) return "showers";
  if (code == 85 || code == 86) return "snow showers";
  if (code >= 95) return "thunderstorms";
  return "mixed";
}

bool fetchWeather() {
  char url[512];
  snprintf(url, sizeof url,
           "https://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f"
           "&current=temperature_2m,apparent_temperature,weather_code,wind_speed_10m,is_day"
           "&hourly=temperature_2m,precipitation_probability,weather_code"
           "&daily=temperature_2m_max,temperature_2m_min,sunset"
           "&timezone=America%%2FNew_York&forecast_days=2&temperature_unit=fahrenheit&wind_speed_unit=mph",
           LAT, LON);
  String resp;
  int st = httpsRequest(url, false, "", nullptr, false, resp);
  lastWeatherHttp = st;
  if (st < 0) { setErr(eNet, "N01 Can't reach the internet (" + lastHttpErr + ")"); return false; }
  setErr(eNet, "");
  if (st >= 500) { setErr(eWeather, "E01 Weather service temporarily down (HTTP " + String(st) + "), retrying in 2 min"); return false; }
  if (st != 200) { setErr(eWeather, "E01 Weather service error (HTTP " + String(st) + ")"); return false; }
  JsonDocument d;
  if (deserializeJson(d, resp)) { setErr(eWeather, "E02 Weather reply unreadable"); return false; }
  setErr(eWeather, "");
  lastWeatherOkMs = millis();

  Weather w;
  w.tNow = d["current"]["temperature_2m"] | 0.0f;
  w.feels = d["current"]["apparent_temperature"] | 0.0f;
  w.code = d["current"]["weather_code"] | 0;
  w.isDay = d["current"]["is_day"] | 1;
  w.wind = d["current"]["wind_speed_10m"] | 0.0f;
  w.hi = d["daily"]["temperature_2m_max"][0] | 0.0f;
  w.lo = d["daily"]["temperature_2m_min"][0] | 0.0f;
  String ss = d["daily"]["sunset"][0] | "";          // "2026-11-25T16:31"
  if (ss.length() >= 16) w.sunset = hour12(ss.substring(11, 13).toInt(), ss.substring(14, 16).toInt(), true);

  String nowStr = d["current"]["time"] | "";
  String nowHour = nowStr.substring(0, 13);
  JsonArray times = d["hourly"]["time"];
  int start = 0;
  for (size_t i = 0; i < times.size(); i++) {
    String t = times[i] | "";
    if (t.substring(0, 13) >= nowHour) { start = i; break; }
  }
  String next;
  for (int i = start; i < start + 12 && i < (int)times.size(); i++) {
    String t = times[i] | "";
    int h = t.substring(11, 13).toInt();
    float tp = d["hourly"]["temperature_2m"][i] | 0.0f;
    int pop = d["hourly"]["precipitation_probability"][i] | 0;
    int code = d["hourly"]["weather_code"][i] | 0;
    char line[64];
    snprintf(line, sizeof line, "%s %.0fF %d%% %s; ", hour12(h, 0, false).c_str(), tp, pop, wxText(code));
    next += line;
    if (w.nHours < 12) { w.pop[w.nHours] = pop; w.hour[w.nHours] = h; w.nHours++; }
    if (w.rainNote.length() == 0 && pop >= 40 && i > start) {
      char rn[48];
      snprintf(rn, sizeof rn, "%s likely %s \xC2\xB7 %d%%", (code >= 71 && code <= 86) ? "Snow" : "Rain", hour12(h, 0, false).c_str(), pop);
      w.rainNote = rn;
    }
  }
  w.next12 = next;
  w.valid = true;
  w.fetchedMs = millis();

  xSemaphoreTake(dataLock, portMAX_DELAY);
  weather = w;
  xSemaphoreGive(dataLock);
  dirty = true;
  Serial.println("Weather updated");
  return true;
}

// ============================================================
// Claude
// ============================================================
static const char *SYSTEM_PROMPT =
  "You write the hourly panel for a small desk display in Hudson Square, Manhattan. "
  "The person reading it is working at that desk. Be sharp and relevant: give one specific, useful observation "
  "or nudge grounded only in the data provided - room air (CO2 trend, temperature, humidity), the next hours of "
  "weather, time of day and day of week, and their timer use. Favor what changes their next hour: when to step out "
  "before rain, when to air the room, a break after long focus, sunset and daylight, the evening commute. "
  "Use real numbers from the data. Never invent news, events, places or facts you were not given. "
  "No greetings, no motivational filler, no generic trivia, no emojis. Do not repeat or closely paraphrase the recent panels. "
  "Title: at most 32 characters. Body: at most 140 characters. Plain ASCII only. "
  "tone: alert for things needing action now (CO2 >= 1200, rain within the hour), nudge for a suggestion, info for a "
  "useful fact about the next hours, good when things are fine and worth confirming. "
  "Also draw a small, clear pictogram for the point with 3 to 14 shapes inside the canvas size you are given "
  "(origin top-left). Shape fields: rect and roundrect use (x1,y1)-(x2,y2) corners and r as corner radius; "
  "circle uses center (x1,y1) and radius r; line goes (x1,y1)-(x2,y2) with r as thickness 1-6; triangle uses "
  "(x1,y1),(x2,y2),(x3,y3). Set unused fields to 0. Colors are #RRGGBB and must read well on the dark background.";

static const char *NOTE_SCHEMA = R"JSON({
 "type":"object","additionalProperties":false,
 "required":["title","body","tone","shapes"],
 "properties":{
  "title":{"type":"string"},
  "body":{"type":"string"},
  "tone":{"type":"string","enum":["info","nudge","alert","good"]},
  "shapes":{"type":"array","items":{
    "type":"object","additionalProperties":false,
    "required":["kind","x1","y1","x2","y2","x3","y3","r","color","filled"],
    "properties":{
      "kind":{"type":"string","enum":["rect","roundrect","circle","line","triangle"]},
      "x1":{"type":"integer"},"y1":{"type":"integer"},
      "x2":{"type":"integer"},"y2":{"type":"integer"},
      "x3":{"type":"integer"},"y3":{"type":"integer"},
      "r":{"type":"integer"},
      "color":{"type":"string"},
      "filled":{"type":"boolean"}}}}}
})JSON";

// Canvas the drawing goes into (also used when drawing it).
static const int ART_X = 34, ART_Y = 166, ART_W = 290, ART_H = 290;

// The live data every request starts from: time, place, room air, weather, timer use.
String buildFacts() {
  Snapshot s; Weather w;
  xSemaphoreTake(dataLock, portMAX_DELAY);
  s = snap; w = weather;
  xSemaphoreGive(dataLock);

  struct tm t; getLocalTime(&t, 0);
  char date[48];
  strftime(date, sizeof date, "%A %b %d", &t);
  String ctx;
  ctx.reserve(1600);
  ctx += "Local time: " + String(date) + ", " + hour12(t.tm_hour, t.tm_min, true) + " (New York).\n";
  ctx += "Location: " + String(PLACE) + ".\n";
  if (s.airValid) {
    char b[200];
    snprintf(b, sizeof b, "Room air at the desk: CO2 %u ppm (1 hour ago %u, today's max %u), %.0fF, %.0f%% humidity.\n",
             s.co2, s.co2HourAgo, s.maxToday, s.tempF, s.rh);
    ctx += b;
    if (s.co2Trend.length()) ctx += "CO2 every 15 min, oldest first: " + s.co2Trend + "\n";
  } else ctx += "Room air: sensor not ready.\n";
  if (w.valid) {
    char b[220];
    snprintf(b, sizeof b, "Weather now: %.0fF (feels %.0fF), %s, wind %.0f mph. Today high %.0fF, low %.0fF. Sunset %s.\n",
             w.tNow, w.feels, wxText(w.code), w.wind, w.hi, w.lo, w.sunset.c_str());
    ctx += b;
    ctx += "Next 12 hours (time temp rain-chance sky): " + w.next12 + "\n";
  } else ctx += "Weather: unavailable.\n";
  ctx += "Timers today: " + String(s.timersToday) + " finished, " + String(s.focusMin) + " minutes total.";
  if (s.tRunning) ctx += " A timer is running: " + String(s.tLeftMin) + " of " + String(s.tTotalMin) + " min left.";
  ctx += "\n";
  return ctx;
}

// The hourly note's request: the facts, plus what it should not repeat.
String buildContext() {
  String recent[3], insight;
  int32_t insightDay;
  xSemaphoreTake(dataLock, portMAX_DELAY);
  for (int i = 0; i < 3; i++) recent[i] = recentNotes[i];
  insight = coachInsight; insightDay = lastCoachDay;
  xSemaphoreGive(dataLock);
  struct tm t; getLocalTime(&t, 0);
  Snapshot s;
  xSemaphoreTake(dataLock, portMAX_DELAY); s = snap; xSemaphoreGive(dataLock);

  String ctx = buildFacts();
  if (insight.length() && insightDay == dayNumOf(t)) ctx += "This morning's air check of the past week: " + insight + "\n";
  if (t.tm_hour == 18 && s.timersToday > 0)
    ctx += "It is the end of the workday: make this panel a short recap of today's focus time (timers and minutes), with one suggestion for tomorrow.\n";
  ctx += "Recent panels (do not repeat):\n";
  bool any = false;
  for (int i = 0; i < 3; i++) if (recent[i].length()) { ctx += "- " + recent[i] + "\n"; any = true; }
  if (!any) ctx += "- none yet\n";
  ctx += "Drawing canvas: " + String(ART_W) + " x " + String(ART_H) + " px, background #151B25.\n";
  ctx += "Write this hour's panel.";
  return ctx;
}

uint16_t parseColor(const char *s) {
  if (!s || s[0] != '#' || strlen(s) < 7) return COL_INK;
  return C(strtoul(s + 1, nullptr, 16));
}

static bool fallbackOk = USE_REFUSAL_FALLBACK;      // switched off if the API rejects the parameter

// One request to Claude whose reply must match `schema`. Returns the HTTP status
// (200 = ok, negative = network or reply problem) and puts the reply's JSON text
// in `json`. Errors are shown with the codes in firmware/README.md (C01-C11).
int claudeCall(const String &model, const char *effort, int maxTokens, const char *system,
               const char *schema, const String &user, String &json) {
  if (cfgKey.length() == 0) { setErr(eClaude, "C01 No Claude API key saved (hold screen 5 s for setup)"); return -10; }
  bool canFallback = !model.startsWith("claude-haiku");   // Haiku has no server-side fallback

  for (int attempt = 0; attempt < 2; attempt++) {
    bool fb = canFallback && fallbackOk;
    JsonDocument req;
    req["model"] = model;
    req["max_tokens"] = maxTokens;
    req["system"] = system;
    req["output_config"]["effort"] = effort;
    req["output_config"]["format"]["type"] = "json_schema";
    req["output_config"]["format"]["schema"] = serialized(schema);
    if (fb) req["fallbacks"] = "default";
    JsonArray msgs = req["messages"].to<JsonArray>();
    JsonObject m = msgs.add<JsonObject>();
    m["role"] = "user";
    m["content"] = user;
    String body;
    serializeJson(req, body);

    String resp;
    uint32_t t0 = millis();
    int st = httpsRequest("https://api.anthropic.com/v1/messages", true, body, cfgKey.c_str(), fb, resp);
    Serial.printf("Claude (%s) HTTP %d, %u bytes, %.1f s\n", model.c_str(), st, resp.length(), (millis() - t0) / 1000.0f);
    lastClaudeHttp = st;

    if (st == 400 && fb && resp.indexOf("fallback") >= 0) { fallbackOk = false; continue; }  // retry without it
    if (st != 200) {
      JsonDocument e; deserializeJson(e, resp);
      String msg = e["error"]["message"] | "";
      String type = e["error"]["type"] | "";
      String hint = msg.substring(0, 70);
      if (st < 0) { setErr(eNet, "N01 Can't reach the internet (" + lastHttpErr + ")"); setErr(eClaude, "C08 Claude unreachable"); }
      else if (st == 401) setErr(eClaude, "C02 API key rejected (401) - re-enter it in setup");
      else if (st == 403) setErr(eClaude, "C03 API key not allowed (403): " + hint);
      else if (st == 404) setErr(eClaude, "C04 Model not found (404): " + model);
      else if (st == 429) setErr(eClaude, "C05 Rate or spend limit reached (429), retrying later");
      else if (st == 400 && msg.indexOf("credit") >= 0) setErr(eClaude, "C11 Out of API credit - add credit in the Claude Console");
      else if (st == 400) setErr(eClaude, "C06 Request rejected (400): " + hint);
      else if (st == 529 || type == "overloaded_error") setErr(eClaude, "C07 Claude busy (" + String(st) + "), retrying later");
      else setErr(eClaude, "C07 Claude server error (" + String(st) + "), retrying later");
      Serial.println(resp.substring(0, 400));
      return st;
    }

    JsonDocument filter;
    filter["stop_reason"] = true;
    filter["content"][0]["type"] = true;
    filter["content"][0]["text"] = true;
    JsonDocument d;
    if (deserializeJson(d, resp, DeserializationOption::Filter(filter))) { setErr(eClaude, "C10 Claude reply unreadable"); return -12; }
    String stop = d["stop_reason"] | "";
    if (stop == "refusal") { setErr(eClaude, "C09 Claude declined this request"); return -11; }
    String text;
    for (JsonObject b : d["content"].as<JsonArray>()) {
      if (String((const char *)(b["type"] | "")) == "text") text = b["text"] | "";
    }
    if (text.length() == 0) { setErr(eClaude, "C10 Claude reply was empty (" + stop + ")"); return -12; }
    json = text;
    setErr(eClaude, ""); setErr(eNet, "");
    lastClaudeOkMs = millis();
    return 200;
  }
  return -13;
}

// Quick requests use the fast model; if the key can't use it, use the main model.
int quickCall(const char *system, const char *schema, const String &user, String &json) {
  int st = claudeCall(QUICK_MODEL, QUICK_EFFORT, 2000, system, schema, user, json);
  if (st == 404) st = claudeCall(cfgModel, "low", 4000, system, schema, user, json);
  return st;
}

// Put a note in Claude's panel (called from either core).
void publishNote(struct Note &n) {
  struct tm t; getLocalTime(&t, 0);
  n.timeLabel = hour12(t.tm_hour, t.tm_min, true);
  n.valid = n.title.length() > 0;
  xSemaphoreTake(dataLock, portMAX_DELAY);
  note = n;
  recentNotes[2] = recentNotes[1]; recentNotes[1] = recentNotes[0];
  recentNotes[0] = n.title + " - " + n.body;
  xSemaphoreGive(dataLock);
  dirty = true;
  Serial.printf("Note%s: %s | %s\n", n.source.length() ? (" (" + n.source + ")").c_str() : "", n.title.c_str(), n.body.c_str());
}

// ---- the hourly note ----
bool askClaude() {
  String json;
  setStatus("Asking Claude...");
  int st = claudeCall(cfgModel, CLAUDE_EFFORT, 4000, SYSTEM_PROMPT, NOTE_SCHEMA, buildContext(), json);
  setStatus("");
  if (st != 200) return false;
  JsonDocument nd;
  if (deserializeJson(nd, json)) { setErr(eClaude, "C10 Claude reply was not in the expected format"); return false; }

  Note n;
  n.title = asciiOnly(nd["title"] | "");
  n.body = asciiOnly(nd["body"] | "");
  n.tone = nd["tone"] | "info";
  for (JsonObject s : nd["shapes"].as<JsonArray>()) {
    if (n.nShapes >= MAX_SHAPES) break;
    Shape &sh = n.shapes[n.nShapes];
    String k = s["kind"] | "";
    sh.kind = k == "rect" ? 0 : k == "roundrect" ? 1 : k == "circle" ? 2 : k == "line" ? 3 : k == "triangle" ? 4 : 255;
    if (sh.kind == 255) continue;
    sh.x1 = constrain((int)(s["x1"] | 0), 0, ART_W); sh.y1 = constrain((int)(s["y1"] | 0), 0, ART_H);
    sh.x2 = constrain((int)(s["x2"] | 0), 0, ART_W); sh.y2 = constrain((int)(s["y2"] | 0), 0, ART_H);
    sh.x3 = constrain((int)(s["x3"] | 0), 0, ART_W); sh.y3 = constrain((int)(s["y3"] | 0), 0, ART_H);
    sh.r = constrain((int)(s["r"] | 0), 0, ART_W / 2);
    sh.color = parseColor(s["color"] | "#E8EDF3");
    sh.filled = s["filled"] | true;
    n.nShapes++;
  }
  publishNote(n);
  return n.valid;
}

// ---- 1. daily air coach ----
static const char *COACH_PROMPT =
  "You are the room-air coach for a small desk display in Hudson Square, Manhattan. You get up to a week of CO2 "
  "readings from a sensor at the person's desk (half-hour averages in ppm), plus today's weather. Find the single most "
  "useful pattern: when CO2 usually climbs past 1000-1200 ppm, how fast it rises, which days differ, and what helped "
  "(a sudden drop usually means a window or door was opened). Turn it into one concrete, timed recommendation for "
  "today, using real numbers from the data. Take the outside temperature and rain into account when suggesting how "
  "long to open a window. If there is too little data or no clear pattern, say so plainly and use tone info. "
  "Never invent readings. Plain ASCII only, no emojis, no greetings. Title: at most 32 characters. Body: at most 160 characters. "
  "remind_at: a 24-hour time later today (HH:MM) when the person should act, or an empty string if nothing is needed. "
  "remind_text: at most 36 characters, the reminder shown at that time, e.g. \"Open the window for 10 min\".";

static const char *COACH_SCHEMA = R"JSON({
 "type":"object","additionalProperties":false,
 "required":["title","body","tone","remind_at","remind_text"],
 "properties":{
  "title":{"type":"string"},
  "body":{"type":"string"},
  "tone":{"type":"string","enum":["info","nudge","alert","good"]},
  "remind_at":{"type":"string"},
  "remind_text":{"type":"string"}}
})JSON";

// 1 = done, 0 = failed (retry later), -1 = not enough data yet
int askCoach() {
  int halfHours = 0;
  String table = buildWeekTable(halfHours);
  if (halfHours < 24) {
    Serial.printf("Air coach: only %d half-hours of CO2 history so far, needs 24 (12 hours)\n", halfHours);
    return -1;
  }
  String ctx = buildFacts();
  ctx += "CO2 at the desk, half-hour averages in ppm (time=ppm), oldest day first:\n" + table;
  ctx += "Write today's air-coach panel.";
  String json;
  setStatus("Checking the week's air...");
  int st = claudeCall(cfgModel, CLAUDE_EFFORT, 6000, COACH_PROMPT, COACH_SCHEMA, ctx, json);
  setStatus("");
  if (st != 200) return 0;
  JsonDocument d;
  if (deserializeJson(d, json)) { setErr(eClaude, "C10 Claude reply was not in the expected format"); return 0; }

  Note n;
  n.title = asciiOnly(d["title"] | "");
  n.body = asciiOnly(d["body"] | "");
  n.tone = d["tone"] | "info";
  n.source = "AIR COACH";
  publishNote(n);

  struct tm t; getLocalTime(&t, 0);
  int32_t today = dayNumOf(t);
  String at = d["remind_at"] | "";
  String rt = asciiOnly(d["remind_text"] | "");
  int hh = -1, mm = -1, mins = -1;
  if (sscanf(at.c_str(), "%d:%d", &hh, &mm) == 2 && hh >= 0 && hh < 24 && mm >= 0 && mm < 60) mins = hh * 60 + mm;
  bool valid = mins > t.tm_hour * 60 + t.tm_min && mins < DND_START_HOUR * 60 && rt.length() > 0;
  xSemaphoreTake(dataLock, portMAX_DELAY);
  coachInsight = n.title + " - " + n.body;
  coachRemindMin = valid ? mins : -1;
  coachRemindDay = today;
  coachRemindText = rt;
  xSemaphoreGive(dataLock);
  lastCoachOkMs = millis();
  if (valid) Serial.printf("Air coach reminder set for %s: %s\n", at.c_str(), rt.c_str());
  return 1;
}

// ---- 2. break suggestion when a focus timer ends ----
static const char *BREAK_PROMPT =
  "A focus timer just finished on a desk display in Hudson Square, Manhattan. Suggest what to do with the break, "
  "grounded only in the data given: rain timing, temperature, daylight left, room CO2 and how long they have focused "
  "today. One specific action, with a duration when useful (for example a 10-minute walk before rain at 3:40, or "
  "opening the window for 5 minutes). No greetings, no filler, no emojis. Plain ASCII only. "
  "Title: at most 32 characters. Body: at most 120 characters.";

static const char *BREAK_SCHEMA = R"JSON({
 "type":"object","additionalProperties":false,
 "required":["title","body","tone"],
 "properties":{
  "title":{"type":"string"},
  "body":{"type":"string"},
  "tone":{"type":"string","enum":["info","nudge","alert","good"]}}
})JSON";

bool askBreak(int minutes) {
  String ctx = buildFacts();
  ctx += "A " + String(minutes) + "-minute focus timer just finished. Suggest the break.";
  String json;
  if (quickCall(BREAK_PROMPT, BREAK_SCHEMA, ctx, json) != 200) return false;
  JsonDocument d;
  if (deserializeJson(d, json)) { setErr(eClaude, "C10 Claude reply was not in the expected format"); return false; }
  Note n;
  n.title = asciiOnly(d["title"] | "");
  n.body = asciiOnly(d["body"] | "");
  n.tone = d["tone"] | "nudge";
  n.source = "BREAK";
  publishNote(n);
  return n.valid;
}

// ---- 3. tap to ask ----
static const char *ASK_PROMPT =
  "You answer a quick question tapped on a desk display in Hudson Square, Manhattan, using only the data given "
  "(room air, weather now and over the next hours, time, timer use). Start with the direct answer (yes, no, or what "
  "to do), then the reason with real numbers. At most 200 characters. Plain ASCII only, no greetings, no emojis. "
  "tone: alert if they should act now, nudge for a suggestion, good if things are fine, info otherwise.";

static const char *ASK_SCHEMA = R"JSON({
 "type":"object","additionalProperties":false,
 "required":["answer","tone"],
 "properties":{
  "answer":{"type":"string"},
  "tone":{"type":"string","enum":["info","nudge","alert","good"]}}
})JSON";

void runAsk(int idx) {
  String ctx = buildFacts();
  ctx += "Question: ";
  ctx += ASK_QS[idx].prompt;
  String json, answer, tone = "info";
  bool ok = false;
  if (quickCall(ASK_PROMPT, ASK_SCHEMA, ctx, json) == 200) {
    JsonDocument d;
    if (!deserializeJson(d, json)) {
      answer = asciiOnly(d["answer"] | "");
      tone = d["tone"] | "info";
      ok = answer.length() > 0;
    }
    if (!ok) setErr(eClaude, "C10 Claude reply was not in the expected format");
  }
  if (!ok) {
    xSemaphoreTake(dataLock, portMAX_DELAY);
    answer = eClaude.length() ? eClaude : String("No answer - try again in a minute.");
    xSemaphoreGive(dataLock);
  }
  xSemaphoreTake(dataLock, portMAX_DELAY);
  if (askState == ASK_WAIT && askIdx == idx) {
    askAnswer = answer; askTone = tone;
    askState = ok ? ASK_ANSWER : ASK_ERROR;
  }
  xSemaphoreGive(dataLock);
  lastInteractMs = millis();        // keep the screen on while the answer is read
  dirty = true;
  if (ok) Serial.printf("Answer (%s): %s\n", ASK_QS[idx].label, answer.c_str());
}

// ============================================================
// Network task (runs alongside the screen)
// ============================================================
void netTask(void *) {
  WiFi.onEvent([](WiFiEvent_t e, WiFiEventInfo_t info) {
    if (e == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) { wifiReason = info.wifi_sta_disconnected.reason; Serial.printf("Wi-Fi disconnected, reason %d\n", wifiReason); }
  });
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(cfgSsid.c_str(), cfgPass.c_str());
  bool timeStarted = false;
  uint32_t nextWeather = 0, claudeRetryAt = 0;
  int lastClaudeHourKey = -1;

  uint32_t wifiStart = millis(), lastRetry = millis();
  for (;;) {
    wl_status_t ws = WiFi.status();
    if (ws != WL_CONNECTED) {
      uint32_t waited = millis() - wifiStart;
      if (waited < 20000) { setStatus("Connecting to Wi-Fi \"" + cfgSsid + "\"..."); }
      else {
        setStatus("");
        int r = wifiReason ? wifiReason : (ws == WL_NO_SSID_AVAIL ? 201 : 0);
        setErr(eWifi, wifiCode(r) + " Wi-Fi: " + wifiReasonText(r) + " (reason " + String(r) + ")");
      }
      if (waited > 20000 && millis() - lastRetry > 30000) {
        Serial.printf("Wi-Fi status %d, retrying\n", (int)ws);
        WiFi.disconnect();
        WiFi.begin(cfgSsid.c_str(), cfgPass.c_str());
        lastRetry = millis();
      }
      vTaskDelay(pdMS_TO_TICKS(1000));
      continue;
    }
    wifiStart = millis();
    if (eWifi.length()) setErr(eWifi, "");
    static uint32_t timeStartMs = 0;
    if (!timeStarted) {
      configTzTime(TZ_INFO, "pool.ntp.org", "time.nist.gov");
      timeStarted = true;
      timeStartMs = millis();
      setStatus("");
    }
    { struct tm tt; bool ok = timeValid(tt);
      if (!ok && millis() - timeStartMs > 60000) setErr(eTime, "T01 Clock not set: time server unreachable");
      else if (ok && eTime.length()) setErr(eTime, ""); }
    uint32_t now = millis();
    if (weatherRequested) { weatherRequested = false; nextWeather = 0; }
    if (now >= nextWeather) {
      // retry sooner when the service was just busy (5xx); the last forecast stays on screen meanwhile
      nextWeather = now + (fetchWeather() ? WEATHER_EVERY_MS : (lastWeatherHttp >= 500 ? 2UL : 5UL) * 60UL * 1000UL);
    }

    // things a person is waiting for come first
    if (askRequested >= 0) { int i = askRequested; askRequested = -1; runAsk(i); }
    if (breakRequestedMin > 0) { int m = breakRequestedMin; breakRequestedMin = 0; askBreak(m); }

    struct tm t;
    if (timeValid(t)) {
      int hourKey = t.tm_yday * 24 + t.tm_hour;
      bool dnd = isDnd();
      now = millis();

      // daily air coach; its panel stands in for that hour's regular note
      int32_t today = dayNumOf(t);
      static uint32_t coachRetryAt = 0;
      bool coachDue = !dnd && haveScd && t.tm_hour >= COACH_HOUR && today != lastCoachDay && now >= coachRetryAt;
      if (coachDue || coachRequested) {
        bool forced = coachRequested;
        coachRequested = false;
        int r = askCoach();
        if (r == 1) { lastClaudeHourKey = hourKey; coachRetryAt = 0; }
        else if (r == 0) coachRetryAt = millis() + 15UL * 60UL * 1000UL;
        if (r != 0 && !forced) {
          lastCoachDay = today;
          Preferences p; if (p.begin("deskair", false)) { p.putInt("coachday", today); p.end(); }
        }
        dirty = true;
      }

      bool scheduled = !dnd && hourKey != lastClaudeHourKey && now >= claudeRetryAt;
      bool onDemand = claudeRequested;
      if (scheduled || onDemand) {
        claudeRequested = false;
        if (askClaude()) { lastClaudeHourKey = hourKey; claudeRetryAt = 0; }
        else if (scheduled) claudeRetryAt = millis() + 10UL * 60UL * 1000UL;
        dirty = true;
      }
    }
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(2000));   // wakes early when a request arrives
  }
}

// ============================================================
// Drawing
// ============================================================
void drawDeg(int x, int y, int r) { frame.drawCircle(x, y, r, COL_INK); frame.drawCircle(x, y, r - 1, COL_INK); }

uint16_t co2Color(uint16_t c) { return c >= 1200 ? COL_BAD : c >= 800 ? COL_WARN : COL_GOOD; }
const char *co2Label(uint16_t c) { return c >= 1200 ? "Open a window" : c >= 800 ? "Getting stuffy" : "Fresh"; }

String fmtMs(int32_t ms) {
  if (ms < 0) ms = 0;
  int s = (ms + 999) / 1000;
  char b[12]; snprintf(b, sizeof b, "%02d:%02d", s / 60, s % 60);
  return String(b);
}

// Word-wrap text into a box; returns the y after the last line.
int drawWrapped(const String &text, int x, int y, int w, int lineH, int maxLines) {
  String line, word;
  int lines = 0;
  auto flush = [&](bool last) {
    if (lines >= maxLines) return;
    if (lines == maxLines - 1 && !last) line += "...";
    frame.drawString(line, x, y + lines * lineH);
    lines++;
    line = "";
  };
  for (size_t i = 0; i <= text.length(); i++) {
    char c = i < text.length() ? text[i] : ' ';
    if (c == ' ') {
      String trial = line.length() ? line + " " + word : word;
      if (frame.textWidth(trial) > w && line.length()) { flush(false); line = word; }
      else line = trial;
      word = "";
      if (lines >= maxLines) break;
    } else word += c;
  }
  if (line.length() && lines < maxLines) flush(true);
  return y + lines * lineH;
}

// ---------------- home screen design ----------------
const uint16_t D_BG = C(0x05070A), D_SURF = C(0x0D1218), D_SURF2 = C(0x131A24), D_LINE = C(0x1C2531);
const uint16_t D_INK = C(0xF2F5F8), D_SUB = C(0x9AA5B4), D_DIM = C(0x5C6775), D_CLOUD = C(0xC9D2DE);
const uint32_t R_GOOD = 0x34D399, R_WARN = 0xFBBF24, R_BAD = 0xF87171, R_INFO = 0x60A5FA, R_BG = 0x05070A, R_SURF2 = 0x131A24;

uint16_t mixc(uint32_t a, uint32_t b, float t) {
  int r = ((a >> 16) & 255) * (1 - t) + ((b >> 16) & 255) * t;
  int g = ((a >> 8) & 255) * (1 - t) + ((b >> 8) & 255) * t;
  int bl = (a & 255) * (1 - t) + (b & 255) * t;
  return lgfx::color565(r, g, bl);
}
uint32_t zoneRgb(uint16_t ppm) { return ppm >= 1200 ? R_BAD : ppm >= 800 ? R_WARN : R_GOOD; }

// gauge angle: 135 deg (lower left) .. 405 deg (lower right), 400..2000 ppm
float gaugeAng(float ppm) { float t = (ppm - 400) / 1600.0f; t = t < 0 ? 0 : t > 1 ? 1 : t; return 135 + 270 * t; }

void drawGauge(int cx, int cy, bool valid, uint16_t ppm) {
  const int R0 = 128, R1 = 114;
  frame.fillArc(cx, cy, R0, R1, 135, gaugeAng(800), mixc(R_BG, R_GOOD, 0.22f));
  frame.fillArc(cx, cy, R0, R1, gaugeAng(800), gaugeAng(1200), mixc(R_BG, R_WARN, 0.22f));
  frame.fillArc(cx, cy, R0, R1, gaugeAng(1200), 405, mixc(R_BG, R_BAD, 0.22f));
  uint32_t z = zoneRgb(ppm);
  if (valid) {
    float a = gaugeAng(ppm);
    if (ppm > 400) frame.fillArc(cx, cy, R0, R1, 135, min(a, gaugeAng(800)), C(R_GOOD));
    if (ppm > 800) frame.fillArc(cx, cy, R0, R1, gaugeAng(800), min(a, gaugeAng(1200)), C(R_WARN));
    if (ppm > 1200) frame.fillArc(cx, cy, R0, R1, gaugeAng(1200), a, C(R_BAD));
    float rad = a * DEG_TO_RAD;
    int mx = cx + 121 * cosf(rad), my = cy + 121 * sinf(rad);
    frame.fillCircle(mx, my, 11, D_BG); frame.fillCircle(mx, my, 9, D_INK); frame.fillCircle(mx, my, 5, C(z));
  }
  frame.setTextDatum(textdatum_t::middle_center);
  useF(fHuge); frame.setTextColor(valid ? D_INK : D_DIM);
  frame.drawString(valid ? String(ppm) : String("--"), cx, cy - 6);
  useF(fLabel); frame.setTextColor(D_SUB);
  frame.drawString("ppm CO2", cx, cy + 42);
  const char *label = !valid ? (haveScd ? "WARMING UP" : "NO SENSOR") : ppm >= 1200 ? "OPEN A WINDOW" : ppm >= 800 ? "GETTING STUFFY" : "FRESH";
  useF(fMono);
  int pw = frame.textWidth(label) + 28;
  frame.fillRoundRect(cx - pw / 2, cy + 70, pw, 26, 13, valid ? mixc(R_BG, z, 0.18f) : D_SURF2);
  frame.setTextColor(valid ? C(z) : D_SUB);
  frame.drawString(label, cx, cy + 83);
  frame.setTextColor(D_DIM);
  frame.drawString("400", cx - 92, cy + 118);
  frame.drawString("2000", cx + 92, cy + 118);
}

void drawCloud(int x, int y, int s, uint16_t col) {
  frame.fillCircle(x - s * 18 / 100, y + s * 2 / 100, s * 20 / 100, col);
  frame.fillCircle(x + s * 5 / 100, y - s * 8 / 100, s * 27 / 100, col);
  frame.fillCircle(x + s * 26 / 100, y + s * 5 / 100, s * 18 / 100, col);
  frame.fillRoundRect(x - s * 38 / 100, y + s * 2 / 100, s * 82 / 100, s * 21 / 100, s * 10 / 100, col);
}

// Weather pictogram centred near (x, y), about 60 px.
void drawWxIcon(int x, int y, int code, bool day) {
  bool clear = code <= 1, partly = code == 2;
  bool rain = (code >= 51 && code <= 67) || (code >= 80 && code <= 82);
  bool snow = (code >= 71 && code <= 77) || code == 85 || code == 86;
  bool storm = code >= 95, fog = code == 45 || code == 48;
  if (clear || partly) {
    int sx = partly ? x - 12 : x, sy = partly ? y - 10 : y;
    if (day) {
      frame.fillCircle(sx, sy, 13, C(R_WARN));
      for (int i = 0; i < 8; i++) {
        float a = i * PI / 4;
        frame.drawWideLine(sx + 19 * cosf(a), sy + 19 * sinf(a), sx + 25 * cosf(a), sy + 25 * sinf(a), 1.5f, C(R_WARN));
      }
    } else {
      frame.fillCircle(sx, sy, 15, C(0xE8E1C8));
      frame.fillCircle(sx + 8, sy - 6, 13, D_BG);
    }
    if (clear) return;
  }
  if (fog) { for (int i = 0; i < 4; i++) frame.fillRoundRect(x - 26 + (i % 2) * 6, y - 14 + i * 9, 46, 4, 2, D_CLOUD); return; }
  drawCloud(x, partly ? y + 4 : y - 4, 58, D_CLOUD);
  if (rain) for (int i = 0; i < 3; i++) frame.drawWideLine(x - 12 + i * 13, y + 22, x - 18 + i * 13, y + 34, 1.6f, C(R_INFO));
  if (snow) for (int i = 0; i < 3; i++) frame.fillCircle(x - 13 + i * 13, y + 28 + (i % 2) * 5, 3, D_INK);
  if (storm) frame.fillTriangle(x - 2, y + 18, x - 10, y + 34, x + 6, y + 30, C(R_WARN));
}

void drawWifiIcon(int x, int y, bool ok, bool err) {
  uint16_t col = ok ? D_INK : D_DIM;
  frame.fillArc(x, y, 18, 15, 225, 315, col);
  frame.fillArc(x, y, 12, 9, 225, 315, col);
  frame.fillCircle(x, y - 2, 3, col);
  if (err) frame.fillCircle(x + 14, y - 16, 5, C(R_BAD));
}

void drawShapes(const struct Note &n, int ox, int oy, float sc) {   // "struct" keeps the Arduino prototype generator happy
  for (int i = 0; i < n.nShapes; i++) {
    const Shape &s = n.shapes[i];
    int x1 = ox + s.x1 * sc, y1 = oy + s.y1 * sc, x2 = ox + s.x2 * sc, y2 = oy + s.y2 * sc, x3 = ox + s.x3 * sc, y3 = oy + s.y3 * sc;
    int r = max(1, (int)(s.r * sc));
    int x0 = min(x1, x2), y0 = min(y1, y2), ww = abs(x2 - x1), hh = abs(y2 - y1);
    switch (s.kind) {
      case 0: if (s.filled) frame.fillRect(x0, y0, ww, hh, s.color); else frame.drawRect(x0, y0, ww, hh, s.color); break;
      case 1: { int rr = min(r, min(ww, hh) / 2); if (s.filled) frame.fillRoundRect(x0, y0, ww, hh, rr, s.color); else frame.drawRoundRect(x0, y0, ww, hh, rr, s.color); } break;
      case 2: if (s.filled) frame.fillCircle(x1, y1, r, s.color); else frame.drawCircle(x1, y1, r, s.color); break;
      case 3: frame.drawWideLine(x1, y1, x2, y2, max(0.6f, min((int)s.r, 6) * sc / 2.0f), s.color); break;
      case 4: if (s.filled) frame.fillTriangle(x1, y1, x2, y2, x3, y3, s.color); else frame.drawTriangle(x1, y1, x2, y2, x3, y3, s.color); break;
    }
  }
}

String ellipsize(const String &in, int maxW) {
  if (frame.textWidth(in) <= maxW) return in;
  String s = in;
  while (s.length() > 1 && frame.textWidth(s + "...") > maxW) s.remove(s.length() - 1);
  return s + "...";
}

void drawHome() {
  struct tm t; bool tv = timeValid(t);
  Weather w; Note n; String status;
  xSemaphoreTake(dataLock, portMAX_DELAY);
  w = weather; n = note; status = netStatus;
  xSemaphoreGive(dataLock);
  String err = topError();
  bool wifiOk = WiFi.status() == WL_CONNECTED;

  frame.fillScreen(D_BG);
  if (tRunning && tTotalMs > 0) {                       // hairline timer progress along the top edge
    float frac = 1.0f - (float)tRemainMs / tTotalMs;
    frame.fillRect(0, 0, (int)(800 * frac), 3, C(R_WARN));
  }

  // ---- CO2 gauge ----
  drawGauge(170, 168, air.valid, air.co2);

  // ---- clock + date ----
  const int X = 344;
  frame.setTextDatum(textdatum_t::top_left);
  useF(fHuge); frame.setTextColor(D_INK);
  if (tv) {
    int hh = t.tm_hour % 12; if (hh == 0) hh = 12;
    char b[8]; snprintf(b, sizeof b, "%d:%02d", hh, t.tm_min);
    frame.drawString(b, X, 22);
    int cw = frame.textWidth(b);
    useF(fLabel); frame.setTextColor(D_SUB);
    frame.setTextDatum(textdatum_t::baseline_left);
    frame.drawString(t.tm_hour < 12 ? "AM" : "PM", X + cw + 8, 96);
    frame.setTextDatum(textdatum_t::top_left);
    char date[40]; strftime(date, sizeof date, "%A, %B %e", &t);
    String ds = date; ds.replace("  ", " ");
    if (isDnd()) ds += "  \xC2\xB7  quiet hours";
    frame.drawString(ds, X + 2, 112);
  } else {
    frame.setTextColor(D_DIM); frame.drawString("--:--", X, 22);
  }

  // ---- status corner (tap for diagnostics) ----
  drawWifiIcon(770, 30, wifiOk, err.length() > 0);

  // ---- timer chip ----
  if (tRunning) {
    frame.fillRoundRect(612, 48, 172, 52, 26, D_SURF2);
    float frac = tTotalMs > 0 ? (float)tRemainMs / tTotalMs : 0;
    frame.fillArc(640, 74, 15, 12, 0, 360, D_LINE);
    if (frac > 0) frame.fillArc(640, 74, 15, 12, -90, -90 + 360 * frac, tPaused ? D_DIM : C(R_WARN));
    useF(fBig, 0.68f); frame.setTextColor(tPaused ? D_SUB : D_INK);
    frame.setTextDatum(textdatum_t::middle_left);
    frame.drawString(fmtMs(tRemainMs), 664, 74);
  }

  // ---- outside / inside ----
  const int Y0 = 146;
  frame.setTextDatum(textdatum_t::top_left);
  if (w.valid) {
    drawWxIcon(X + 30, Y0 + 30, w.code, w.isDay);
    useF(fBig); frame.setTextColor(D_INK);
    frame.drawString(String(w.tNow, 0) + "\xC2\xB0", X + 76, Y0 - 2);
    useF(fLabel); frame.setTextColor(D_INK);
    String cond = wxText(w.code); cond.setCharAt(0, toupper(cond[0]));
    frame.drawString(cond, X + 78, Y0 + 50);
    useF(fMono); frame.setTextColor(D_SUB);
    frame.drawString("feels " + String(w.feels, 0) + " \xC2\xB7 H " + String(w.hi, 0) + " L " + String(w.lo, 0), X + 78, Y0 + 72);
  } else {
    useF(fLabel); frame.setTextColor(D_DIM);
    frame.drawString(wifiOk ? "Loading weather..." : "Weather needs Wi-Fi", X, Y0 + 20);
  }
  frame.drawFastVLine(584, Y0 + 4, 82, D_LINE);
  useF(fMono); frame.setTextColor(D_DIM);
  frame.drawString("INSIDE", 600, Y0 + 4);
  useF(fBig, 0.82f); frame.setTextColor(air.valid ? D_INK : D_DIM);
  frame.drawString(air.valid ? String(String(air.tempF, 0) + "\xC2\xB0") : String("--"), 600, Y0 + 18);
  useF(fLabel); frame.setTextColor(D_SUB);
  frame.drawString(air.valid ? String(String(air.rh, 0) + "% humidity") : String(haveScd ? "warming up" : "sensor not connected"), 600, Y0 + 62);

  // ---- next 12 hours: rain chance bars ----
  if (w.valid && w.nHours > 0) {
    useF(fMono);
    frame.setTextColor(D_DIM); frame.drawString("NEXT 12 H", X, Y0 + 94);
    frame.setTextDatum(textdatum_t::top_right);
    frame.setTextColor(w.rainNote.length() ? C(R_INFO) : D_DIM);
    frame.drawString(w.rainNote.length() ? w.rainNote : String("No rain expected"), 784, Y0 + 94);
    frame.setTextDatum(textdatum_t::top_left);
    const int bw = 32, gap = 5, bh = 24, by = Y0 + 112;
    for (int i = 0; i < w.nHours; i++) {
      int p = w.pop[i], h = max(3, bh * p / 100), x = X + i * (bw + gap);
      frame.fillRoundRect(x, by + bh - h, bw, h, 3, mixc(R_SURF2, R_INFO, 0.25f + 0.75f * p / 100.0f));
      if (i % 3 == 0) {
        int hr = w.hour[i] % 12; if (hr == 0) hr = 12;
        frame.setTextColor(D_DIM);
        frame.drawString(String(hr) + (w.hour[i] < 12 ? "A" : "P"), x, by + bh + 5);
      }
    }
  }

  // ---- Claude card ----
  frame.fillRoundRect(16, 316, 768, 152, 20, D_SURF);
  if (n.valid) {
    frame.fillRoundRect(28, 328, 128, 128, 14, D_SURF2);
    uint32_t tone = toneRgb(n.tone);
    if (n.nShapes) drawShapes(n, 28, 328, 128.0f / ART_W);
    else drawNoteIcon(n.source, tone, 28, 328);
    String tag = n.tone; tag.toUpperCase();
    frame.fillCircle(178, 346, 4, C(tone));
    useF(fMono); frame.setTextColor(D_SUB); frame.setTextDatum(textdatum_t::middle_left);
    frame.drawString(tag + "  \xC2\xB7  " + (n.source.length() ? n.source : String("CLAUDE")) + "  \xC2\xB7  " + n.timeLabel, 188, 346);
    frame.setTextDatum(textdatum_t::top_left);
    useF(fTitle); frame.setTextColor(D_INK);
    frame.drawString(ellipsize(n.title, 590), 174, 362);
    useF(fBody); frame.setTextColor(D_SUB);
    drawWrapped(n.body, 174, 402, 590, 26, 2);
  } else {
    useF(fBody); frame.setTextColor(D_DIM); frame.setTextDatum(textdatum_t::middle_center);
    frame.drawString(isDnd() ? "Quiet hours \xC2\xB7 Claude is back at 7 AM" : "Claude's first note is on its way", 400, 392);
  }
  // progress or error, small, top right of the card; otherwise how to use it
  useF(fMono); frame.setTextDatum(textdatum_t::middle_right);
  if (status.length() || err.length()) {
    frame.setTextColor(status.length() ? D_DIM : C(R_BAD));
    String line = status;
    if (!line.length()) { int sp = err.indexOf(' '); line = (sp > 0 ? err.substring(0, sp) : err) + "  tap Wi-Fi icon"; }
    frame.drawString(ellipsize(line, 260), 770, 346);
  } else if (screenOn) {
    frame.setTextColor(D_DIM);
    frame.drawString("TAP TO ASK", 770, 346);
  }
}

uint32_t toneRgb(const String &tone) {
  return tone == "alert" ? R_BAD : tone == "nudge" ? R_WARN : tone == "good" ? R_GOOD : R_INFO;
}

// Picture for notes that come without a drawing, in a 128 px box at (x, y).
void drawNoteIcon(const String &source, uint32_t tone, int x, int y) {
  if (source == "AIR COACH") {
    // the last 3 hours of CO2 as a small chart, with the 800 / 1200 ppm lines
    int n = min(histCount, HIST_N);
    uint16_t hi = 1400;
    for (int i = 0; i < n; i++) hi = max(hi, histAgo(i));
    auto py = [&](int ppm) { return y + 112 - (int)((ppm - 400) * 96L / (hi - 400)); };
    frame.drawFastHLine(x + 12, py(800), 104, mixc(R_SURF2, R_WARN, 0.5f));
    frame.drawFastHLine(x + 12, py(1200), 104, mixc(R_SURF2, R_BAD, 0.5f));
    for (int i = n - 1; i > 0; i--) {
      uint16_t a = histAgo(i), b = histAgo(i - 1);
      int xa = x + 12 + (n - 1 - i) * 104 / max(1, n - 1), xb = x + 12 + (n - i) * 104 / max(1, n - 1);
      frame.drawWideLine(xa, py(max<uint16_t>(a, 400)), xb, py(max<uint16_t>(b, 400)), 1.6f, C(zoneRgb(b)));
    }
    if (n < 2) { frame.fillCircle(x + 64, y + 64, 22, mixc(R_SURF2, tone, 0.6f)); }
  } else if (source == "BREAK") {
    // a cup with steam
    uint16_t col = C(tone);
    frame.fillRoundRect(x + 36, y + 56, 44, 40, 8, col);
    frame.fillRect(x + 36, y + 56, 44, 10, col);
    frame.drawCircle(x + 86, y + 74, 11, col); frame.drawCircle(x + 86, y + 74, 10, col);
    frame.fillRoundRect(x + 28, y + 98, 60, 6, 3, col);
    for (int i = 0; i < 3; i++) frame.drawWideLine(x + 46 + i * 12, y + 46, x + 50 + i * 12, y + 30, 1.6f, D_SUB);
  } else {
    frame.fillCircle(x + 64, y + 64, 26, mixc(R_SURF2, tone, 0.6f));
  }
}

// ---------------- tap to ask ----------------
void askButtonRect(int i, int &bx, int &by, int &bw, int &bh) {
  bw = 352; bh = 124;
  bx = 36 + (i % 2) * (bw + 24);
  by = 108 + (i / 2) * (bh + 20);
}

void drawAsk() {
  int st; String answer, tone; int idx;
  xSemaphoreTake(dataLock, portMAX_DELAY);
  st = askState; answer = askAnswer; tone = askTone; idx = askIdx;
  xSemaphoreGive(dataLock);

  frame.fillScreen(D_BG);
  frame.setTextDatum(textdatum_t::middle_left);
  useF(fBody); frame.setTextColor(D_SUB);
  frame.drawString(st == ASK_MENU ? "< Back" : "< Close", 28, 40);
  frame.setTextDatum(textdatum_t::middle_right);
  useF(fMono); frame.setTextColor(D_DIM);
  frame.drawString("ASK CLAUDE  \xC2\xB7  USES THE AIR, WEATHER AND TIME RIGHT NOW", 772, 40);

  if (st == ASK_MENU) {
    for (int i = 0; i < 4; i++) {
      int bx, by, bw, bh; askButtonRect(i, bx, by, bw, bh);
      frame.fillRoundRect(bx, by, bw, bh, 18, D_SURF2);
      frame.setTextDatum(textdatum_t::middle_center);
      useF(fTitle); frame.setTextColor(D_INK);
      frame.drawString(ASK_QS[i].label, bx + bw / 2, by + bh / 2);
    }
    frame.setTextDatum(textdatum_t::middle_center);
    useF(fMono); frame.setTextColor(D_DIM);
    frame.drawString("Tap a question  \xC2\xB7  answers in a few seconds", 400, 438);
    return;
  }

  // question, then the answer (or progress / error)
  frame.setTextDatum(textdatum_t::top_left);
  useF(fLabel); frame.setTextColor(D_SUB);
  frame.drawString(ASK_QS[idx].label, 40, 92);
  if (st == ASK_WAIT) {
    int dots = (millis() / 400) % 4;
    useF(fTitle); frame.setTextColor(D_DIM);
    frame.drawString(String("Thinking") + String("...").substring(0, dots), 40, 130);
    return;
  }
  uint32_t rgb = st == ASK_ERROR ? R_BAD : toneRgb(tone);
  frame.fillRoundRect(40, 132, 6, 150, 3, C(rgb));
  useF(fTitle); frame.setTextColor(st == ASK_ERROR ? D_SUB : D_INK);
  drawWrapped(answer, 64, 130, 690, 40, 7);
  frame.setTextDatum(textdatum_t::middle_center);
  useF(fMono); frame.setTextColor(D_DIM);
  frame.drawString("Tap anywhere to close", 400, 452);
}

void drawSet() {
  frame.fillScreen(COL_BG);
  int cx = 400, cy = 205;
  frame.fillArc(cx, cy, 150, 136, 0, 360, COL_LINE);
  float frac = min(setMin, 60) / 60.0f;
  if (frac > 0) frame.fillArc(cx, cy, 150, 136, -90, -90 + 360.0f * frac, COL_WARN);
  frame.setTextDatum(textdatum_t::middle_center);
  frame.setTextColor(COL_INK);
  useF(fHuge);
  char b[8]; snprintf(b, sizeof b, "%02d:00", setMin);
  frame.drawString(b, cx, cy - 6);
  frame.setTextSize(1);
  useF(fBody); frame.setTextColor(COL_MUTED);
  frame.drawString(setMin == 0 ? (haveKnob ? "turn or tap + to set" : "tap + or a preset") : String(setMin) + (setMin == 1 ? " minute" : " minutes"), cx, cy + 62);
  const int presets[5] = { 5, 10, 15, 25, 45 };
  for (int i = 0; i < 5; i++) {
    int px = 240 + i * 80;
    bool on = presets[i] == setMin;
    frame.drawRoundRect(px - 30, 384, 60, 34, 17, on ? COL_WARN : COL_LINE);
    frame.setTextColor(on ? COL_INK : COL_MUTED);
    frame.drawString(String(presets[i]), px, 401);
  }
  // touch buttons: minus, plus, cancel
  useF(fBig);
  for (int i = 0; i < 2; i++) {
    int bx = i ? 630 : 170;
    frame.drawCircle(bx, cy, 40, COL_LINE); frame.drawCircle(bx, cy, 39, COL_LINE);
    frame.setTextColor(COL_INK);
    frame.drawString(i ? "+" : "-", bx, cy - 2);
  }
  useF(fBody); frame.setTextColor(COL_MUTED);
  frame.setTextDatum(textdatum_t::middle_left);
  frame.drawString("< Cancel", 28, 40);
  frame.setTextDatum(textdatum_t::middle_center);
  useF(fMono); frame.setTextColor(COL_MUTED);
  frame.drawString(haveKnob ? "Tap the dial or press the knob to start  -  Hold to cancel" : "Tap the dial to start  -  Hold to cancel", cx, 448);
}

void drawAlarm() {
  bool on = (millis() / 450) % 2;
  frame.fillScreen(on ? C(0xB4561F) : C(0x3A1D12));
  frame.setTextDatum(textdatum_t::middle_center);
  frame.setTextColor(COL_INK);
  useF(fBig, 1.5f);
  frame.drawString("Time's up", 400, 210);
  frame.setTextSize(1);
  useF(fBody); frame.setTextColor(C(0xFFE7D2));
  frame.drawString(String(tTotalMs / 60000) + " min timer  -  press the knob to stop", 400, 290);
}

void drawToast() {
  if (millis() > toastUntil) return;
  useF(fLabel);
  int w = frame.textWidth(toastText) + 40;
  frame.fillRoundRect(400 - w / 2, 410, w, 40, 20, C(0xE8EDF3));
  frame.setTextColor(C(0x10141A));
  frame.setTextDatum(textdatum_t::middle_center);
  frame.drawString(toastText, 400, 430);
}

void drawDiag() {
  frame.fillScreen(COL_BG);
  frame.setTextDatum(textdatum_t::top_left);
  useF(fTitle); frame.setTextColor(COL_INK);
  frame.drawString("Diagnostics", 28, 18);
  useF(fMono); frame.setTextColor(COL_MUTED);
  frame.drawString("firmware " + String(FW_VERSION) + "   up " + String(millis() / 60000) + " min   heap " + String(ESP.getFreeHeap() / 1024) + " KB   PSRAM " + String(ESP.getFreePsram() / 1024) + " KB", 300, 30);

  String ew, en, et, ewe, ec, eh, eco, ek;
  xSemaphoreTake(dataLock, portMAX_DELAY);
  ew = eWifi; en = eNet; et = eTime; ewe = eWeather; ec = eClaude; eh = eHw; eco = eCo2; ek = eKnob;
  xSemaphoreGive(dataLock);
  struct tm t; bool tv = timeValid(t);
  bool wifiOk = WiFi.status() == WL_CONNECTED;
  auto ago = [](uint32_t ms) -> String { if (!ms) return String("not yet"); return String((millis() - ms) / 60000) + " min ago"; };

  String okWifi = "connecting";
  if (wifiOk) okWifi = cfgSsid + "   signal " + String(WiFi.RSSI()) + " dBm   " + WiFi.localIP().toString();
  else if (wifiReason) okWifi = "connecting (last reason " + String(wifiReason) + ")";
  String okNet = (lastWeatherOkMs || lastClaudeOkMs) ? "reachable" : "not checked yet";
  String okClock = "waiting for time server";
  if (tv) { okClock = hour12(t.tm_hour, t.tm_min, true); if (isDnd()) okClock += "   (quiet hours)"; }
  String okWeather = "updated " + ago(lastWeatherOkMs);
  if (lastWeatherHttp) okWeather += "   HTTP " + String(lastWeatherHttp);
  String okClaude = cfgModel + "   last note " + ago(lastClaudeOkMs);
  if (lastClaudeHttp) okClaude += "   HTTP " + String(lastClaudeHttp);
  String okCo2 = "warming up";
  if (air.valid) okCo2 = String(air.co2) + " ppm";

  struct Row { const char *label; String err; String ok; };
  Row rows[] = {
    { "Wi-Fi", ew, okWifi },
    { "Internet", en, okNet },
    { "Clock", et, okClock },
    { "Weather", ewe, okWeather },
    { "Claude", ec, okClaude },
    { "Screen, touch, speaker", eh, String("OK") },
    { "CO2 sensor", eco, okCo2 },
    { "Knob", ek, String("OK") },
  };
  int y = 78;
  for (auto &r : rows) {
    bool bad = r.err.length() > 0;
    frame.fillCircle(38, y + 11, 7, bad ? COL_BAD : COL_GOOD);
    useF(fLabel); frame.setTextColor(COL_INK);
    frame.drawString(r.label, 56, y);
    useF(fBody); frame.setTextColor(bad ? COL_WARN : COL_MUTED);
    String v = bad ? r.err : r.ok;
    while (v.length() > 8 && frame.textWidth(v) > 470) v.remove(v.length() - 4);
    frame.drawString(v, 310, y);
    y += 40;
  }
  useF(fMono); frame.setTextColor(COL_MUTED);
  frame.drawString("I2C devices: " + i2cFound, 28, y + 4);
  frame.setTextDatum(textdatum_t::bottom_center);
  frame.drawString("Tap anywhere to close   -   Hold 5 s for Wi-Fi / API key setup", 400, 470);
}

void printDiag() {
  Serial.printf("--- Diagnostics (firmware %s) ---\n", FW_VERSION);
  xSemaphoreTake(dataLock, portMAX_DELAY);
  const String *all[] = { &eWifi, &eNet, &eTime, &eWeather, &eClaude, &eHw, &eCo2, &eKnob };
  for (auto e : all) if (e->length()) Serial.println("  " + *e);
  xSemaphoreGive(dataLock);
  Serial.printf("  Wi-Fi status %d, last reason %d, RSSI %d, IP %s\n", (int)WiFi.status(), wifiReason, WiFi.RSSI(), WiFi.localIP().toString().c_str());
  Serial.printf("  Weather HTTP %d, Claude HTTP %d, last HTTP error: %s\n", lastWeatherHttp, lastClaudeHttp, lastHttpErr.c_str());
  Serial.println("  I2C: " + i2cFound);
  int hh = 0; buildWeekTable(hh);
  xSemaphoreTake(dataLock, portMAX_DELAY);
  int rm = coachRemindMin; String rt = coachRemindText;
  xSemaphoreGive(dataLock);
  Serial.printf("  Air coach: %d half-hours logged, last run %s, reminder %s\n", hh,
                lastCoachOkMs ? (String((millis() - lastCoachOkMs) / 60000) + " min ago").c_str() : "not this session",
                rm >= 0 ? (hour12(rm / 60, rm % 60, true) + " - " + rt).c_str() : "none");
}

void render() {
  if (screen == HOME) drawHome();
  else if (screen == DIAG) drawDiag();
  else if (screen == SET) drawSet();
  else if (screen == ALARM) drawAlarm();
  else if (screen == ASK) drawAsk();
  drawToast();
  frame.pushSprite(0, 0);
  lastDrawMs = millis();
  dirty = false;
}

// ============================================================
// Timer logic
// ============================================================
void startTimer() {
  if (setMin <= 0) { toast("Turn the knob to pick a time"); return; }
  tTotalMs = tRemainMs = setMin * 60000;
  tRunning = true; tPaused = false; tLastMs = millis();
  screen = HOME; toast("Timer started: " + String(setMin) + " min");
}
void cancelTimer() {
  bool had = tRunning || screen == SET;
  tRunning = tPaused = false; screen = HOME;
  if (had) toast("Timer cancelled");
}
void startAlarm() {
  tRunning = false;
  timersToday++; focusMinToday += tTotalMs / 60000;
  screen = ALARM; alarmStartMs = millis(); lastChimeMs = 0;
  lastInteractMs = millis();     // light the screen even at night
  int mins = tTotalMs / 60000;
  if (mins >= BREAK_MIN_TIMER_MIN && !isDnd() && cfgKey.length()) {
    updateSnapshot();            // so Claude sees this timer in today's total
    breakRequestedMin = mins;
    pokeNet();
  }
}
void stopAlarm() { screen = HOME; toast("Alarm stopped"); }

void updateTimer() {
  uint32_t now = millis();
  if (tRunning && !tPaused) {
    tRemainMs -= (int32_t)(now - tLastMs);
    if (tRemainMs <= 0) { tRemainMs = 0; startAlarm(); }
  }
  tLastMs = now;
  if (screen == ALARM) {
    if (now - lastChimeMs > 1200) { playChime(); lastChimeMs = millis(); }
    if (now - alarmStartMs > 60000) stopAlarm();
    dirty = true;
  }
  if (screen == SET && now - setIdleMs > 7000) { screen = HOME; toast("Not started - press the knob to start"); }
}

// ============================================================
// Knob + touch input
// ============================================================
bool btnDown = false, longFired = false, clickPending = false;
uint32_t btnDownMs = 0, clickMs = 0, lastStepMs = 0;

// Returns true if the input should only wake the screen (night, screen off).
bool wakeOnly() {
  bool wasOff = !screenOn;
  lastInteractMs = millis();
  if (wasOff) { dirty = true; return true; }
  return false;
}

void onTurn(int steps) {
  if (wakeOnly()) return;
  uint32_t now = millis();
  int d = steps * ((now - lastStepMs < 60) ? 5 : 1);
  lastStepMs = now;
  if (screen == ALARM || screen == ASK) return;
  if (screen == HOME) {
    if (tRunning) {
      tRemainMs = max<int32_t>(1000, tRemainMs + d * 60000);
      if (tRemainMs > tTotalMs) tTotalMs = tRemainMs;
      toast((d > 0 ? "+" : "") + String(d) + " min");
      return;
    }
    screen = SET;
  } else {
    setMin = constrain(setMin + d, 0, 120);
  }
  setIdleMs = now; dirty = true;
}
void onPress() {
  if (wakeOnly()) return;
  if (screen == ALARM) { stopAlarm(); return; }
  if (screen == ASK || screen == DIAG) { screen = HOME; dirty = true; return; }
  if (screen == SET) { startTimer(); return; }
  if (tRunning) { tPaused = !tPaused; toast(tPaused ? "Paused" : "Resumed"); return; }
  screen = SET; setIdleMs = millis(); dirty = true;
}
void onLongPress() {
  if (wakeOnly()) return;
  if (screen == ALARM) { stopAlarm(); return; }
  cancelTimer();
}
void onDoublePress() {
  if (wakeOnly()) return;
  if (isDnd()) { toast("Quiet hours - no new notes until 7 AM"); return; }
  if (millis() - lastOnDemandMs < ON_DEMAND_MIN_GAP_MS && lastOnDemandMs) { toast("New note available in a minute or two"); return; }
  lastOnDemandMs = millis();
  claudeRequested = true;
  toast("Asking Claude for a new note...");
}

void pollKnob() {
  if (!haveKnob) return;
  int32_t delta = knob.getEncoderDelta();
  if (delta) onTurn(delta * KNOB_DIR);

  bool down = !knob.digitalRead(SS_SWITCH);
  uint32_t now = millis();
  if (down && !btnDown) { btnDown = true; btnDownMs = now; longFired = false; }
  if (down && btnDown && !longFired && now - btnDownMs > 800) { longFired = true; clickPending = false; onLongPress(); }
  if (!down && btnDown) {
    btnDown = false;
    if (!longFired && now - btnDownMs > 20) {
      bool canDouble = screen == HOME && !tRunning && screenOn;
      if (!canDouble) onPress();
      else if (clickPending && now - clickMs < 320) { clickPending = false; onDoublePress(); }
      else { clickPending = true; clickMs = now; }
    }
  }
  if (clickPending && now - clickMs >= 320) { clickPending = false; onPress(); }
}

// Touch: tap, double-tap and long-press, mapped to the same actions as the knob.
const int PRESETS[5] = { 5, 10, 15, 25, 45 };
bool tDown = false, tLongFired = false, tTapPending = false;
uint32_t tDownMs = 0, tTapMs = 0;
int tX = 0, tY = 0, tTapX = 0, tTapY = 0;

bool inRect(int x, int y, int x0, int y0, int w, int h) { return x >= x0 && x < x0 + w && y >= y0 && y < y0 + h; }

void setTimerMinutes(int m) { setMin = constrain(m, 0, 120); setIdleMs = millis(); dirty = true; }

void openAsk() {
  xSemaphoreTake(dataLock, portMAX_DELAY);
  if (askState != ASK_WAIT) askState = ASK_MENU;     // a question still being answered stays on screen
  xSemaphoreGive(dataLock);
  screen = ASK; dirty = true;
}

void startAsk(int i) {
  String problem;
  if (WiFi.status() != WL_CONNECTED) problem = "No Wi-Fi right now. Tap the Wi-Fi icon on the home screen for details.";
  else if (!cfgKey.length()) problem = "No Claude API key saved. Hold the home screen for 5 seconds to open setup.";
  xSemaphoreTake(dataLock, portMAX_DELAY);
  askIdx = i;
  if (problem.length()) { askAnswer = problem; askState = ASK_ERROR; }
  else { askAnswer = ""; askState = ASK_WAIT; askStartMs = millis(); }
  xSemaphoreGive(dataLock);
  if (!problem.length()) { askRequested = i; pokeNet(); }
  dirty = true;
}

void onTap(int x, int y) {
  if (wakeOnly()) return;
  if (screen == ALARM) { stopAlarm(); return; }
  if (screen == DIAG) { screen = HOME; dirty = true; return; }
  if (screen == HOME && x > 720 && y < 56) { screen = DIAG; printDiag(); dirty = true; return; }
  if (screen == ASK) {
    if (askState == ASK_MENU) {
      if (inRect(x, y, 0, 0, 200, 80)) { screen = HOME; dirty = true; return; }   // Back
      for (int i = 0; i < 4; i++) {
        int bx, by, bw, bh; askButtonRect(i, bx, by, bw, bh);
        if (inRect(x, y, bx, by, bw, bh)) { startAsk(i); return; }
      }
      return;
    }
    screen = HOME; dirty = true;        // answer shown (or still thinking): tap closes
    return;
  }
  if (screen == SET) {
    if (inRect(x, y, 0, 0, 200, 80)) { cancelTimer(); return; }                      // Cancel
    for (int i = 0; i < 5; i++)
      if (inRect(x, y, 240 + i * 80 - 36, 378, 72, 46)) { setTimerMinutes(PRESETS[i]); return; }
    if ((x - 170) * (x - 170) + (y - 205) * (y - 205) < 48 * 48) { setTimerMinutes(setMin - 1); return; }  // minus
    if ((x - 630) * (x - 630) + (y - 205) * (y - 205) < 48 * 48) { setTimerMinutes(setMin + 1); return; }  // plus
    if ((x - 400) * (x - 400) + (y - 205) * (y - 205) < 150 * 150) { startTimer(); return; }               // dial
    return;
  }
  // HOME
  if (tRunning && inRect(x, y, 600, 40, 200, 70)) { tPaused = !tPaused; toast(tPaused ? "Paused" : "Resumed"); return; }
  if (y < 300 && !tRunning) { screen = SET; setIdleMs = millis(); dirty = true; return; }
  if (y >= 310) { openAsk(); return; }   // Claude's panel
}

void onTouchLong(int x, int y) {
  if (wakeOnly()) return;
  if (screen == ALARM) { stopAlarm(); return; }
  if (screen == SET || (tRunning && inRect(x, y, 600, 40, 200, 70))) cancelTimer();
}

void pollTouch() {
  static uint32_t last = 0;
  uint32_t now = millis();
  if (now - last < 30) return;
  last = now;
  lgfx::touch_point_t tp;
  bool down = gfx.getTouch(&tp, 1) > 0;
  if (down) { tX = tp.x; tY = tp.y; }
  if (down && !tDown) { tDown = true; tDownMs = now; tLongFired = false; }
  if (down && tDown && !tLongFired && now - tDownMs > 800) { tLongFired = true; tTapPending = false; onTouchLong(tX, tY); }
  if (down && tDown && (screen == HOME || screen == DIAG) && now - tDownMs > 5000) {
    // hold anywhere for 5 s: restart into the phone setup screen
    prefs.begin("deskair", false); prefs.putBool("portal", true); prefs.end();
    toast("Opening setup..."); render(); delay(600);
    ESP.restart();
  }
  if (!down && tDown) {
    tDown = false;
    if (!tLongFired) {
      // a double-tap on Claude's panel asks for a new note; everything else acts at once
      bool onPanel = screen == HOME && screenOn && tY > 310;
      if (!onPanel) onTap(tX, tY);
      else if (tTapPending && now - tTapMs < 350) { tTapPending = false; onDoublePress(); }
      else { tTapPending = true; tTapMs = now; tTapX = tX; tTapY = tY; }
    }
  }
  if (tTapPending && now - tTapMs >= 350) { tTapPending = false; onTap(tTapX, tTapY); }
}

// ============================================================
// Night mode, knob light, daily reset, snapshot for Claude
// ============================================================
void updateScreenPower() {
  bool dnd = isDnd();
  bool awake = !dnd || screen == ALARM || millis() - lastInteractMs < DND_WAKE_MS;
  if (awake != screenOn) { screenOn = awake; dirty = true; }
  setBacklight(screenOn ? (dnd ? BACKLIGHT_NIGHT_WAKE : BACKLIGHT_DAY) : 245);

  static uint32_t lastPix = 0; static uint32_t lastColor = 1;
  if (haveKnob && millis() - lastPix > 2000) {
    lastPix = millis();
    uint32_t col = 0;
    if (screenOn && air.valid) col = air.co2 >= 1200 ? 0xFF1E10 : air.co2 >= 800 ? 0xFF8C00 : 0x00C850;
    if (col != lastColor) { knobPixel.setPixelColor(0, (col >> 16) & 0xFF, (col >> 8) & 0xFF, col & 0xFF); knobPixel.show(); lastColor = col; }
  }
}

// The air coach's timed reminder ("Open the window for 10 min" at 1:30 PM).
void checkCoachReminder() {
  struct tm t;
  if (!timeValid(t) || isDnd()) return;
  int mins = t.tm_hour * 60 + t.tm_min;
  String text; bool due = false;
  xSemaphoreTake(dataLock, portMAX_DELAY);
  if (coachRemindMin >= 0 && coachRemindDay == dayNumOf(t) && mins >= coachRemindMin) {
    due = true; text = coachRemindText; coachRemindMin = -1;
  }
  xSemaphoreGive(dataLock);
  if (!due) return;
  Note n;
  n.title = text;
  n.body = air.valid ? "From this morning's air check. CO2 is " + String(air.co2) + " ppm right now."
                     : String("From this morning's air check.");
  n.tone = "nudge";
  n.source = "AIR COACH";
  publishNote(n);
  toast(text);
}

// Tap-to-ask housekeeping: give up on slow answers, close the screen when idle.
void updateAsk() {
  bool timedOut = false;
  xSemaphoreTake(dataLock, portMAX_DELAY);
  if (askState == ASK_WAIT && millis() - askStartMs > 90000) {
    askState = ASK_ERROR; askAnswer = "No answer in time. Try again in a minute."; timedOut = true;
  }
  xSemaphoreGive(dataLock);
  if (timedOut) dirty = true;
  if (screen == ASK && askState != ASK_WAIT && millis() - lastInteractMs > 60000) { screen = HOME; dirty = true; }
}

void dailyReset() {
  struct tm t;
  if (!timeValid(t)) return;
  if (lastYday != -1 && t.tm_yday != lastYday) { timersToday = 0; focusMinToday = 0; air.maxToday = air.co2; }
  lastYday = t.tm_yday;
}

void updateSnapshot() {
  Snapshot s;
  s.airValid = air.valid; s.co2 = air.co2; s.maxToday = air.maxToday; s.tempF = air.tempF; s.rh = air.rh;
  s.co2HourAgo = histAgo(12) ? histAgo(12) : air.co2;
  String trend;
  for (int i = 24; i >= 0; i -= 3) { uint16_t v = histAgo(i); if (v) trend += String(v) + " "; }
  s.co2Trend = trend;
  s.timersToday = timersToday; s.focusMin = focusMinToday;
  s.tRunning = tRunning; s.tLeftMin = (tRemainMs + 59999) / 60000; s.tTotalMin = tTotalMs / 60000;
  xSemaphoreTake(dataLock, portMAX_DELAY);
  snap = s;
  xSemaphoreGive(dataLock);
}

// ============================================================
// Setup portal (phone-based Wi-Fi + API key entry)
// ============================================================
WebServer *web = nullptr;
DNSServer *dns = nullptr;
String apPass;

String htmlEscape(const String &s) {
  String o;
  for (char c : s) { if (c == '<') o += "&lt;"; else if (c == '>') o += "&gt;"; else if (c == '&') o += "&amp;"; else if (c == '"') o += "&quot;"; else o += c; }
  return o;
}

String scanList;   // networks the display can see (all 2.4 GHz: this chip has no 5 GHz radio)

void scanNetworks() {
  int n = WiFi.scanNetworks();
  scanList = "";
  String seen = "|";
  for (int i = 0; i < n; i++) {
    String name = WiFi.SSID(i);
    if (!name.length() || seen.indexOf("|" + name + "|") >= 0) continue;
    seen += name + "|";
    int rssi = WiFi.RSSI(i);
    const char *bars = rssi > -60 ? "strong" : rssi > -72 ? "good" : rssi > -82 ? "weak" : "very weak";
    String esc = htmlEscape(name);
    scanList += "<li><a href='#' onclick=\"document.getElementsByName('ssid')[0].value=this.dataset.n;return false\" data-n=\"" + esc + "\">" + esc + "</a> <small>" + bars + "</small></li>";
  }
  Serial.printf("Wi-Fi scan: %d networks\n", n);
  WiFi.scanDelete();
}

void handleRoot() {
  String page =
    "<!doctype html><meta name=viewport content='width=device-width,initial-scale=1'>"
    "<title>Desk Air setup</title><style>body{font-family:system-ui;max-width:460px;margin:24px auto;padding:0 16px}"
    "label{display:block;margin-top:14px;font-weight:600}input{width:100%;padding:10px;font-size:16px;box-sizing:border-box}"
    "button{margin-top:20px;padding:12px 18px;font-size:16px}small{color:#666}</style>"
    "<h2>Desk Air setup</h2><form method=post action=/save>"
    "<p><b>Networks this display can see</b><br><small>It only sees 2.4 GHz networks, so if yours is listed, it will work. Tap one to fill in the name.</small></p>"
    "<ul>" + (scanList.length() ? scanList : String("<li><small>None found - move closer to the router</small></li>")) + "</ul>"
    "<label>Wi-Fi name (2.4 GHz)</label><input name=ssid value=\"" + htmlEscape(cfgSsid) + "\" required>"
    "<label>Wi-Fi password</label><input name=pass type=password placeholder='" + String(cfgPass.length() ? "leave blank to keep" : "") + "'>"
    "<label>Claude API key</label><input name=key type=password placeholder='" + String(cfgKey.length() ? "saved - leave blank to keep" : "sk-ant-...") + "'>"
    "<label>Claude model</label><input name=model value=\"" + htmlEscape(cfgModel) + "\">"
    "<small>e.g. claude-sonnet-5-5, claude-opus-5-5, claude-haiku-5-5</small>"
    "<br><button>Save and restart</button></form>";
  web->send(200, "text/html", page);
}
void handleSave() {
  prefs.begin("deskair", false);
  if (web->arg("ssid").length()) prefs.putString("ssid", web->arg("ssid"));
  if (web->arg("pass").length()) prefs.putString("pass", web->arg("pass"));
  if (web->arg("key").length()) prefs.putString("key", web->arg("key"));
  if (web->arg("model").length()) prefs.putString("model", web->arg("model"));
  prefs.end();
  web->send(200, "text/html", "<meta name=viewport content='width=device-width'><h3>Saved. The display is restarting.</h3>");
  delay(1500);
  ESP.restart();
}

void startPortal() {
  screen = SETUP_PORTAL;
  char pw[9];
  snprintf(pw, sizeof pw, "%08lu", (unsigned long)(esp_random() % 100000000UL));
  apPass = pw;
  WiFi.mode(WIFI_AP_STA);
  scanNetworks();
  WiFi.softAP("DeskAir-Setup", apPass.c_str());
  dns = new DNSServer();
  dns->start(53, "*", WiFi.softAPIP());
  web = new WebServer(80);
  web->on("/", handleRoot);
  web->on("/save", HTTP_POST, handleSave);
  web->onNotFound([] { web->sendHeader("Location", "http://192.168.4.1/"); web->send(302, "text/plain", ""); });
  web->begin();

  frame.fillScreen(COL_BG);
  frame.setTextDatum(textdatum_t::top_left);
  frame.setTextColor(COL_INK);
  useF(fTitle);
  frame.drawString("Set up Desk Air", 40, 40);
  useF(fBody);
  frame.drawString("1. On your phone, join this Wi-Fi network:", 40, 120);
  useF(fTitle);
  frame.drawString("DeskAir-Setup", 70, 160);
  useF(fBody);
  frame.drawString("Password:", 70, 214);
  useF(fTitle);
  frame.drawString(apPass.substring(0, 4) + " " + apPass.substring(4), 200, 206);
  useF(fBody);
  frame.drawString("2. A setup page should open. If not, go to 192.168.4.1", 40, 290);
  frame.drawString("3. Enter your Wi-Fi and Claude API key, then Save.", 40, 340);
  frame.setTextColor(COL_MUTED);
  frame.drawString("To come back here later: hold the screen for 5 seconds.", 40, 410);
  frame.pushSprite(0, 0);
  Serial.println("Setup portal running");
}

// ============================================================
// Arduino entry points
// ============================================================
void setup() {
  Serial.begin(115200);
  delay(300);
  Serial.println("\nDesk Air Display starting");
  Serial.println("Type 'help' in the Serial Monitor for test commands.");
  dataLock = xSemaphoreCreateMutex();

  Wire.begin(I2C_SDA, I2C_SCL);
  delay(50);
  boardInit();

  gfx.init();
  gfx.fillScreen(TFT_BLACK);
  loadSmooth(fHuge, font_huge, sizeof(font_huge), &fonts::FreeSansBold24pt7b);
  loadSmooth(fBig, font_big, sizeof(font_big), &fonts::FreeSansBold24pt7b);
  loadSmooth(fTitle, font_title, sizeof(font_title), &fonts::FreeSansBold18pt7b);
  loadSmooth(fBody, font_body, sizeof(font_body), &fonts::FreeSans12pt7b);
  loadSmooth(fLabel, font_label, sizeof(font_label), &fonts::FreeSans9pt7b);
  loadSmooth(fMono, font_mono, sizeof(font_mono), &fonts::FreeMono9pt7b);
  frame.setColorDepth(16);
  frame.setPsram(true);
  bool fbOk = frame.createSprite(800, 480);
  if (!fbOk) Serial.println("ERROR: could not allocate frame buffer (is PSRAM set to OPI?)");

  haveKnob = knob.begin(ADDR_KNOB);
  if (haveKnob) {
    knob.pinMode(SS_SWITCH, INPUT_PULLUP);
    knob.getEncoderDelta();      // clear
    knobPixel.begin(ADDR_KNOB);
    knobPixel.setBrightness(25);
    knobPixel.setPixelColor(0, 0); knobPixel.show();
  }
  Serial.printf("Knob %s\n", haveKnob ? "ok" : "NOT FOUND at 0x36");

  scdInit();
  audioInit();

  // hardware check -> error codes
  for (uint8_t a = 1; a < 127; a++) if (i2cPresent(a)) { char b[8]; snprintf(b, sizeof b, "0x%02X ", a); i2cFound += b; }
  String hw;
  if (!i2cPresent(BOARD_CTRL)) hw += "H01 Board controller (0x30) missing - press RESET. ";
  if (!i2cPresent(ADDR_TOUCH)) hw += "H02 Touch (0x5D) missing - press RESET. ";
  if (!fbOk) hw += "H03 No screen memory - set Tools > PSRAM to OPI PSRAM. ";
  if (!haveAudio) hw += "H04 Speaker failed to start - check the function switch. ";
  hw.trim(); eHw = hw;
  if (!haveScd) eCo2 = "H10 CO2 sensor not found (0x62) - check its cable";
  if (!haveKnob) eKnob = "H20 Knob not found (0x36) - check its cable";
  Serial.println("I2C devices: " + i2cFound);
  if (eHw.length()) Serial.println("[ERROR] " + eHw);
  if (eCo2.length()) Serial.println("[info] " + eCo2);
  if (eKnob.length()) Serial.println("[info] " + eKnob);

  prefs.begin("deskair", true);
  cfgSsid = prefs.getString("ssid", "");
  cfgPass = prefs.getString("pass", "");
  cfgKey = prefs.getString("key", "");
  cfgModel = prefs.getString("model", DEFAULT_MODEL);
  prefs.end();
#ifdef SECRET_WIFI_SSID
  // values in secrets.h win over anything saved through the phone setup page
  cfgSsid = SECRET_WIFI_SSID; cfgPass = SECRET_WIFI_PASSWORD;
  if (String(SECRET_CLAUDE_KEY).startsWith("sk-ant-") && String(SECRET_CLAUDE_KEY).length() > 20) cfgKey = SECRET_CLAUDE_KEY;
  Serial.println("Using Wi-Fi settings from secrets.h");
#endif

  bool portalFlag = false;
  prefs.begin("deskair", false); portalFlag = prefs.getBool("portal", false); if (portalFlag) prefs.remove("portal"); prefs.end();
  lgfx::touch_point_t bootTp;
  bool holdForSetup = portalFlag || (haveKnob && !knob.digitalRead(SS_SWITCH)) || gfx.getTouch(&bootTp, 1) > 0;
  if (cfgSsid.length() == 0 || holdForSetup) { startPortal(); return; }

  weekLoad();
  xTaskCreatePinnedToCore(netTask, "net", 16384, nullptr, 1, &netTaskHandle, 0);
  lastInteractMs = millis();
  render();
}

// Commands typed into the Serial Monitor (115200 baud, line ending "Newline").
void handleSerial() {
  static String line;
  while (Serial.available()) {
    char c = Serial.read();
    if (c != '\n' && c != '\r') { if (line.length() < 40) line += c; continue; }
    line.trim(); line.toLowerCase();
    if (!line.length()) continue;
    Serial.println("> " + line);
    if (line == "claude" || line == "note") {
      Serial.println("Asking Claude now (quiet hours ignored for this test)...");
      claudeRequested = true;
    } else if (line == "context") {
      updateSnapshot();
      Serial.println("--- What Claude receives ---");
      Serial.println(buildContext());
      Serial.println("----------------------------");
    } else if (line == "coach") {
      Serial.println("Running the air coach now...");
      coachRequested = true; pokeNet();
    } else if (line == "week") {
      int hh = 0; String table = buildWeekTable(hh);
      Serial.printf("--- CO2 week log: %d half-hours ---\n", hh);
      Serial.print(table.length() ? table : String("(empty - it fills as the sensor runs)\n"));
    } else if (line == "break") {
      Serial.println("Asking for a break suggestion (as if a 25-minute timer just ended)...");
      breakRequestedMin = 25; pokeNet();
    } else if (line.length() == 4 && line.startsWith("ask") && line[3] >= '1' && line[3] <= '4') {
      int i = line[3] - '1';
      Serial.printf("Asking: %s\n", ASK_QS[i].label);
      openAsk(); startAsk(i);
    } else if (line == "weather") {
      Serial.println("Refreshing weather..."); weatherRequested = true;
    } else if (line == "diag") {
      printDiag();
    } else if (line == "chime") {
      Serial.println(haveAudio ? "Playing chime" : "Speaker not available (H04)"); playChime();
    } else if (line == "reboot") {
      Serial.println("Restarting..."); delay(200); ESP.restart();
    } else {
      Serial.println("Commands: claude, context, coach, week, break, ask1-ask4, weather, diag, chime, reboot");
    }
    line = "";
  }
}

void loop() {
  if (screen == SETUP_PORTAL) {
    dns->processNextRequest();
    web->handleClient();
    delay(5);
    return;
  }

  handleSerial();
  pollKnob();
  pollTouch();

  static uint32_t lastSensor = 0, lastSnap = 0;
  uint32_t now = millis();
  if (now - lastSensor > 1000) { lastSensor = now; scdPoll(); dailyReset(); checkCoachReminder(); }
  if (now - lastSnap > 5000) { lastSnap = now; updateSnapshot(); }

  updateTimer();
  updateAsk();
  updateScreenPower();

  if (screenOn) {
    // Redraw only when something visible changed: every full-screen push competes
    // with the display's own refresh for memory bandwidth and can cause flicker.
    static int lastMinute = -1;
    static bool toastShown = false;
    struct tm tnow;
    if (timeValid(tnow) && tnow.tm_min != lastMinute) { lastMinute = tnow.tm_min; dirty = true; }
    bool toastNow = millis() < toastUntil;
    if (toastShown && !toastNow) dirty = true;
    toastShown = toastNow;
    uint32_t every = 0;                                  // 0 = only when dirty
    if (screen == ALARM) every = 450;
    else if (screen == HOME && tRunning && !tPaused) every = 1000;
    else if (screen == ASK && askState == ASK_WAIT) every = 400;
    else if (screen == DIAG) every = 5000;
    if (dirty || (every && now - lastDrawMs >= every)) render();
  }
  delay(15);
}
