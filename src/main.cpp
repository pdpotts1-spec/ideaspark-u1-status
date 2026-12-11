// Ideaspark: print status screen for the Snapmaker U1
// Board: ideaspark ESP32 2.8" (ST7789, 320x240, XPT2046 touch)
// Shows an animated face plus progress, read from the printer's Moonraker API.
// See README.md for setup
// MIT License, see LICENSE

#include <Arduino.h>
#include <SPI.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <WiFiManager.h>
#include <ArduinoJson.h>
#include <AnimatedGIF.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ST7789.h>
#include <Fonts/FreeSansBold24pt7b.h>
#include <Fonts/FreeSansBold18pt7b.h>
#include <Fonts/FreeSansBold12pt7b.h>
#include <Fonts/FreeSans9pt7b.h>
#include <Fonts/FreeSans12pt7b.h>
#include "gifs.h"
#include <esp_system.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <Update.h>

#define FW_VERSION "v3.0"

// Breadcrumbs survive a crash-restart so the next boot can report where it died.
RTC_NOINIT_ATTR char crumb[40];
RTC_NOINIT_ATTR uint32_t crumbMagic;
RTC_NOINIT_ATTR uint32_t crumbHeap;
RTC_NOINIT_ATTR uint32_t healMagic, healCount;   // self-restarts in a row while the printer is unreachable
void mark(const char* s) { strncpy(crumb, s, sizeof(crumb) - 1); crumb[sizeof(crumb) - 1] = 0; crumbMagic = 0xC0FFEE42; crumbHeap = ESP.getMaxAllocHeap(); }

// ---------- Pins (ideaspark pinout) ----------
#define PIN_SCLK 18
#define PIN_MOSI 23
#define PIN_MISO 19
#define LCD_CS 15
#define LCD_DC 2
#define LCD_RST 4
#define LCD_BL 32
#define TOUCH_CS 33
#define TOUCH_IRQ 27
#define SD_CS 13
#define BOOT_BTN 0

// ---------- Colors (RGB565) ----------
#define C_BLACK 0x0000
#define C_WHITE 0xFFFF
#define C_GREY 0x8C71
#define C_LGREY 0xC618
#define C_DARK 0x2945
#define C_GREEN 0x2E68   // #22c55e
#define C_AMBER 0xF4E1   // #f59e0b
#define C_RED 0xEA28     // #ef4444
#define C_SLATE 0x6B6E   // #6b7280

Adafruit_ST7789 tft(LCD_CS, LCD_DC, LCD_RST);
AnimatedGIF gif;
Preferences prefs;

String printerIp;
String updatePass;               // password for the update page; blank = updates over Wi-Fi off

// ---------- Printer state ----------
enum Mode { M_CONNECTING, M_READY, M_HEATING, M_PREPARING, M_PRINTING, M_DONE, M_PAUSED, M_ERROR, M_STOPPED, M_NOSIGNAL };
Mode mode = M_CONNECTING;
struct Status {
  String state, filename, message, klippy, klippyMsg, tool, lastJob;
  float progress = 0, duration = 0, nozzle = 0, nozzleT = 0, bed = 0, bedT = 0;
  int layer = -1, layers = -1;
} st;
volatile uint32_t lastOk = 0;
// read lastOk before the clock, since the other core may update it at any moment
uint32_t sinceOk() { uint32_t o = lastOk; uint32_t n = millis(); return n >= o ? n - o : 0; }
uint32_t lastPoll = 0;
volatile int lastErr = 0;       // shown on the No signal screen: -100 Wi-Fi down, -101 no request, -102 bad reply, other = HTTP result
volatile bool everConnected = false;
Status fresh;                         // filled by the background checker
volatile bool freshReady = false;
SemaphoreHandle_t stLock;

// ---------- GIF playback ----------
uint8_t* sdGifBuf = nullptr;
const char* gifName = "";
bool gifOpen = false;
uint32_t nextFrameAt = 0;
const int GIF_X = 4, GIF_Y = 30;

// Faster playback: each frame is decoded into memory, then only the changed area
// is sent to the screen in one burst.
uint16_t* fb = nullptr;              // 160x160 face image
int dMinX, dMinY, dMaxX, dMaxY;      // changed area of the current frame
void fbReset() { dMinX = dMinY = 9999; dMaxX = dMaxY = -1; }

void gifDrawFb(GIFDRAW* d) {
  int y = d->iY + d->y;
  if (y < 0 || y >= 160) return;
  int x0 = d->iX, w = d->iWidth;
  if (x0 < 0) { w += x0; x0 = 0; }
  if (x0 + w > 160) w = 160 - x0;
  if (w <= 0) return;
  uint8_t* s = d->pPixels;
  uint16_t* pal = d->pPalette;
  uint16_t* row = fb + y * 160 + x0;
  int lo = 9999, hi = -1;
  if (d->ucHasTransparency) {
    uint8_t t = d->ucTransparent;
    for (int i = 0; i < w; i++) if (s[i] != t) { uint16_t c = pal[s[i]]; if (row[i] != c) { row[i] = c; if (i < lo) lo = i; hi = i; } }
  } else {
    for (int i = 0; i < w; i++) { uint16_t c = pal[s[i]]; if (row[i] != c) { row[i] = c; if (i < lo) lo = i; hi = i; } }
  }
  if (hi >= 0) {
    if (x0 + lo < dMinX) dMinX = x0 + lo;
    if (x0 + hi > dMaxX) dMaxX = x0 + hi;
    if (y < dMinY) dMinY = y;
    if (y > dMaxY) dMaxY = y;
  }
}

void fbPush() {
  if (dMaxX < 0) return;
  int w = dMaxX - dMinX + 1, h = dMaxY - dMinY + 1;
  tft.startWrite();
  tft.setAddrWindow(GIF_X + dMinX, GIF_Y + dMinY, w, h);
  for (int y = dMinY; y <= dMaxY; y++) tft.writePixels(fb + y * 160 + dMinX, w, true, false);
  tft.endWrite();
  fbReset();
}

void gifDraw(GIFDRAW* d) {
  if (fb) { gifDrawFb(d); return; }
  static uint16_t line[320];
  int y = d->iY + d->y + GIF_Y;
  int w = d->iWidth; if (w > 320) w = 320;
  uint8_t* s = d->pPixels;
  uint16_t* pal = d->pPalette;
  int x0 = d->iX + GIF_X;
  if (d->ucHasTransparency) {
    uint8_t t = d->ucTransparent;
    int i = 0;
    while (i < w) {
      while (i < w && s[i] == t) i++;
      int start = i, n = 0;
      while (i < w && s[i] != t) { line[n++] = pal[s[i]]; i++; }
      if (n) { tft.startWrite(); tft.setAddrWindow(x0 + start, y, n, 1); tft.writePixels(line, n, true, false); tft.endWrite(); }
    }
  } else {
    for (int i = 0; i < w; i++) line[i] = pal[s[i]];
    tft.startWrite(); tft.setAddrWindow(x0, y, w, 1); tft.writePixels(line, w, true, false); tft.endWrite();
  }
}

void closeGif() {
  if (gifOpen) { gif.close(); gifOpen = false; }
  if (sdGifBuf) { free(sdGifBuf); sdGifBuf = nullptr; }
}

void openGif(const char* name) {
  mark("open face");
  if (strcmp(name, gifName) == 0 && gifOpen) return;
  closeGif();
  gifName = name;
  tft.fillRect(GIF_X, GIF_Y, 160, 160, C_BLACK);
  if (fb) { memset(fb, 0, 160 * 160 * 2); fbReset(); }
  const uint8_t* data = GIF_READY; uint32_t len = GIF_READY_LEN;
  if (!strcmp(name, "heating")) { data = GIF_HEATING; len = GIF_HEATING_LEN; }
  else if (!strcmp(name, "leveling")) { data = GIF_LEVELING; len = GIF_LEVELING_LEN; }
  else if (!strcmp(name, "printing")) { data = GIF_PRINTING; len = GIF_PRINTING_LEN; }
  else if (!strcmp(name, "done")) { data = GIF_DONE; len = GIF_DONE_LEN; }
  else if (!strcmp(name, "error")) { data = GIF_ERROR; len = GIF_ERROR_LEN; }
  else if (!strcmp(name, "nosignal")) { data = GIF_NOSIGNAL; len = GIF_NOSIGNAL_LEN; }
  if (gif.open((uint8_t*)data, len, gifDraw)) { gifOpen = true; nextFrameAt = 0; }
}

void serviceGif() {
  if (!gifOpen || millis() < nextFrameAt) return;
  mark("play face");
  int delayMs = 100;
  if (!gif.playFrame(false, &delayMs)) gif.reset();
  if (fb) fbPush();
  if (delayMs < 20) delayMs = 20;
  // keep a steady rhythm: time the next frame from when this one was due
  uint32_t now = millis();
  nextFrameAt = (nextFrameAt && now - nextFrameAt < 200) ? nextFrameAt + delayMs : now + delayMs;
}

// ---------- Text helpers ----------
String hm(float secs) {
  if (secs < 0) secs = 0;
  long m = (long)(secs / 60.0f + 0.5f);
  long h = m / 60; m %= 60;
  if (h > 0) return String(h) + "h " + String(m) + "m";
  return String(m) + "m";
}

void textAt(Adafruit_GFX& g, const GFXfont* f, uint16_t col, int x, int y, const String& s) {
  g.setFont(f); g.setTextColor(col); g.setCursor(x, y); g.print(s);
}

// word-wrap into the panel width
int wrapText(Adafruit_GFX& g, const GFXfont* f, uint16_t col, int x, int y, int w, const String& s, int lineH, int maxLines) {
  g.setFont(f); g.setTextColor(col);
  String word, lineStr; int lines = 0;
  auto widthOf = [&](const String& t) { int16_t bx, by; uint16_t bw, bh; g.getTextBounds(t, 0, 0, &bx, &by, &bw, &bh); return (int)bw; };
  String rest = s + " ";
  for (unsigned i = 0; i < rest.length() && lines < maxLines; i++) {
    char c = rest[i];
    if (c == ' ' || c == '\n') {
      String trial = lineStr.length() ? lineStr + " " + word : word;
      if (widthOf(trial) > w && lineStr.length()) {
        g.setCursor(x, y + lines * lineH); g.print(lineStr); lines++; lineStr = word;
      } else lineStr = trial;
      word = "";
    } else word += c;
  }
  if (lineStr.length() && lines < maxLines) { g.setCursor(x, y + lines * lineH); g.print(lineStr); lines++; }
  return lines;
}

// ---------- Screen drawing ----------
uint32_t lastDrawHash = 0;
uint32_t hashStr(const String& s) { uint32_t h = 2166136261u; for (unsigned i = 0; i < s.length(); i++) { h ^= (uint8_t)s[i]; h *= 16777619u; } return h; }

uint16_t modeColor() {
  switch (mode) {
    case M_READY: case M_DONE: return C_GREEN;
    case M_HEATING: case M_PREPARING: case M_PRINTING: return C_AMBER;
    case M_ERROR: case M_PAUSED: case M_STOPPED: return C_RED;
    default: return C_SLATE;
  }
}
const char* modeName() {
  switch (mode) {
    case M_READY: return "Ready"; case M_HEATING: return "Heating"; case M_PREPARING: return "Preparing";
    case M_PRINTING: return "Printing"; case M_DONE: return "Done"; case M_PAUSED: return "Paused";
    case M_ERROR: return "Error"; case M_STOPPED: return "Stopped"; case M_NOSIGNAL: return "No signal";
    default: return "Connecting";
  }
}
const char* modeGif() {
  switch (mode) {
    case M_READY: return "ready"; case M_HEATING: return "heating"; case M_PREPARING: return "leveling";
    case M_PRINTING: return "printing"; case M_DONE: return "done";
    case M_ERROR: case M_PAUSED: case M_STOPPED: return "error";
    default: return "nosignal";
  }
}

String shortName(String f) {
  int slash = f.lastIndexOf('/'); if (slash >= 0) f = f.substring(slash + 1);
  if (f.endsWith(".gcode")) f = f.substring(0, f.length() - 6);
  if (f.length() > 22) f = f.substring(0, 21) + "...";
  return f;
}

// Draws onto the real screen at an offset, so no memory buffer is needed.
class Region : public Adafruit_GFX {
 public:
  Region(int x, int y, int w, int h) : Adafruit_GFX(w, h), ox(x), oy(y) {}
  void drawPixel(int16_t x, int16_t y, uint16_t c) override {
    if (x < 0 || y < 0 || x >= _width || y >= _height) return;
    tft.drawPixel(ox + x, oy + y, c); }
  void fillRect(int16_t x, int16_t y, int16_t w, int16_t h, uint16_t c) override {
    if (x < 0) { w += x; x = 0; } if (y < 0) { h += y; y = 0; }
    if (x + w > _width) w = _width - x; if (y + h > _height) h = _height - y;
    if (w > 0 && h > 0) tft.fillRect(ox + x, oy + y, w, h, c); }
  void drawFastHLine(int16_t x, int16_t y, int16_t w, uint16_t c) override { fillRect(x, y, w, 1, c); }
  void drawFastVLine(int16_t x, int16_t y, int16_t h, uint16_t c) override { fillRect(x, y, 1, h, c); }
  void fillScreen(uint16_t c) override { tft.fillRect(ox, oy, _width, _height, c); }
  // Letters are drawn pixel by pixel; batch each letter into one screen transaction.
  void startWrite() override { tft.startWrite(); }
  void endWrite() override { tft.endWrite(); }
  void writePixel(int16_t x, int16_t y, uint16_t c) override {
    if (x < 0 || y < 0 || x >= _width || y >= _height) return;
    tft.writePixel(ox + x, oy + y, c); }
  void writeFillRect(int16_t x, int16_t y, int16_t w, int16_t h, uint16_t c) override {
    if (x < 0) { w += x; x = 0; } if (y < 0) { h += y; y = 0; }
    if (x + w > _width) w = _width - x; if (y + h > _height) h = _height - y;
    if (w > 0 && h > 0) tft.writeFillRect(ox + x, oy + y, w, h, c); }
  void writeFastHLine(int16_t x, int16_t y, int16_t w, uint16_t c) override { writeFillRect(x, y, w, 1, c); }
  void writeFastVLine(int16_t x, int16_t y, int16_t h, uint16_t c) override { writeFillRect(x, y, 1, h, c); }
  int ox, oy;
};
Region panel(168, 30, 148, 160);
Region footer(0, 192, 320, 48);

void drawScreen(bool force) {
  mark("draw text");
  String toolLabel = "T" + String(st.tool.length() > 8 ? st.tool.substring(8).toInt() + 1 : 1);
  String key = String((int)mode) + "|" + String((int)(st.progress * 1000)) + "|" + String((int)st.nozzle) + "|" + String((int)st.nozzleT) + "|" +
               String((int)st.bed) + "|" + String((int)st.bedT) + "|" + String(st.layer) + "|" + st.filename + "|" + st.message + "|" + toolLabel + "|" +
               String((int)(st.duration / 60)) + "|" + String(lastErr) + "|" + String((int)WiFi.status());
  uint32_t h = hashStr(key);
  if (!force && h == lastDrawHash) return;
  lastDrawHash = h;
  uint16_t col = modeColor();

  // top stripe and status line
  tft.fillRect(0, 0, 320, 6, col);
  tft.fillRect(0, 6, 320, 22, C_BLACK);
  tft.setFont(&FreeSans9pt7b); tft.setTextColor(C_LGREY);
  tft.setCursor(6, 22); tft.print(modeName());
  if (st.filename.length() && (mode == M_PRINTING || mode == M_HEATING || mode == M_PREPARING || mode == M_DONE || mode == M_PAUSED)) {
    String n = shortName(st.filename);
    int16_t bx, by; uint16_t bw, bh; tft.getTextBounds(n, 0, 0, &bx, &by, &bw, &bh);
    tft.setCursor(314 - bw, 22); tft.print(n);
  }

  // right panel
  panel.fillScreen(C_BLACK);
  switch (mode) {
    case M_PRINTING: {
      String pct = String((int)(st.progress * 100)) + "%";
      textAt(panel, &FreeSansBold24pt7b, C_AMBER, 2, 40, pct);
      textAt(panel, &FreeSans9pt7b, C_GREY, 2, 72, "Time left");
      float left = (st.progress > 0.01f) ? (st.duration / st.progress - st.duration) : -1;
      textAt(panel, &FreeSansBold18pt7b, C_WHITE, 2, 104, left >= 0 ? hm(left) : String("--"));
      if (st.layers > 0) {
        textAt(panel, &FreeSans9pt7b, C_GREY, 2, 130, "Layer");
        textAt(panel, &FreeSansBold12pt7b, C_WHITE, 2, 154, String(st.layer) + " / " + String(st.layers));
      }
      break; }
    case M_HEATING:
      textAt(panel, &FreeSansBold18pt7b, C_AMBER, 2, 34, "Heating");
      textAt(panel, &FreeSans9pt7b, C_GREY, 2, 66, "Nozzle");
      textAt(panel, &FreeSansBold12pt7b, C_WHITE, 2, 90, String((int)st.nozzle) + " / " + String((int)st.nozzleT));
      textAt(panel, &FreeSans9pt7b, C_GREY, 2, 118, "Bed");
      textAt(panel, &FreeSansBold12pt7b, C_WHITE, 2, 142, String((int)st.bed) + " / " + String((int)st.bedT));
      break;
    case M_PREPARING:
      textAt(panel, &FreeSansBold18pt7b, C_AMBER, 2, 34, "Getting");
      textAt(panel, &FreeSansBold18pt7b, C_AMBER, 2, 70, "ready");
      wrapText(panel, &FreeSans9pt7b, C_LGREY, 2, 100, 144, "Leveling and calibrating", 20, 3);
      break;
    case M_READY:
      textAt(panel, &FreeSansBold24pt7b, C_GREEN, 2, 44, "Ready");
      wrapText(panel, &FreeSans12pt7b, C_LGREY, 2, 84, 144, "Printer is idle", 26, 2);
      break;
    case M_DONE:
      textAt(panel, &FreeSansBold24pt7b, C_GREEN, 2, 44, "Done!");
      wrapText(panel, &FreeSans12pt7b, C_LGREY, 2, 84, 144, "Print finished", 26, 2);
      if (st.duration > 0) textAt(panel, &FreeSans9pt7b, C_GREY, 2, 146, "Took " + hm(st.duration));
      break;
    case M_PAUSED:
      textAt(panel, &FreeSansBold18pt7b, C_RED, 2, 38, "Paused");      // 24pt would be 170 px and wrap
      wrapText(panel, &FreeSans12pt7b, C_LGREY, 2, 84, 144, st.message.length() ? st.message : String("Check printer"), 24, 3);
      break;
    case M_ERROR:
      textAt(panel, &FreeSansBold24pt7b, C_RED, 2, 44, "Error");
      wrapText(panel, &FreeSans9pt7b, C_LGREY, 2, 76, 144, st.message.length() ? st.message : String("Check printer"), 20, 4);
      break;
    case M_STOPPED:
      textAt(panel, &FreeSansBold18pt7b, C_RED, 2, 34, "Stopped");
      wrapText(panel, &FreeSans12pt7b, C_LGREY, 2, 70, 144, "Print was interrupted", 24, 2);
      textAt(panel, &FreeSans9pt7b, C_GREY, 2, 140, "Tap screen to clear");
      break;
    case M_NOSIGNAL:
      textAt(panel, &FreeSansBold12pt7b, C_SLATE, 2, 30, "No signal");   // 18pt is 157 px, wider than the 148 px panel
      wrapText(panel, &FreeSans12pt7b, C_LGREY, 2, 70, 144, "Can't reach the printer", 24, 3);
      break;
    default:
      textAt(panel, &FreeSansBold18pt7b, C_SLATE, 2, 34, "Hello!");
      wrapText(panel, &FreeSans12pt7b, C_LGREY, 2, 70, 144, "Connecting to printer...", 24, 3);
      break;
  }

  // small version number, lower-right corner of the panel (classic 6x8 font)
  panel.setFont(nullptr); panel.setTextSize(1); panel.setTextColor(C_SLATE);
  panel.setCursor(146 - 6 * (int)strlen(FW_VERSION), 151); panel.print(FW_VERSION);

  // footer: progress bar + temps
  footer.fillScreen(C_BLACK);
  if (mode == M_PRINTING) {
    footer.fillRoundRect(8, 4, 304, 10, 5, C_DARK);
    int w = (int)(304 * st.progress); if (w < 10 && st.progress > 0) w = 10;
    if (w > 0) footer.fillRoundRect(8, 4, w, 10, 5, C_AMBER);
  }
  if (mode != M_NOSIGNAL && mode != M_CONNECTING) {
    footer.setFont(&FreeSans9pt7b); footer.setTextColor(C_LGREY);
    footer.setCursor(8, 38); footer.print("Nozzle " + String((int)st.nozzle)); footer.drawCircle(footer.getCursorX() + 4, 27, 2, C_LGREY);
    footer.setCursor(128, 38); footer.print("Bed " + String((int)st.bed)); footer.drawCircle(footer.getCursorX() + 4, 27, 2, C_LGREY);
    footer.setCursor(248, 38); footer.print(toolLabel);
  } else if (mode == M_NOSIGNAL) {
    footer.setFont(&FreeSans9pt7b); footer.setTextColor(C_GREY);
    footer.setCursor(8, 38);
    footer.print("Printer " + printerIp + (WiFi.status() == WL_CONNECTED ? "  WiFi ok" : "  WiFi lost") + "  #" + String(lastErr) + (WiFi.status() == WL_CONNECTED ? "  " + String(WiFi.RSSI()) + "dB" : String("")));
  }
}

// ---------- Printer polling ----------
bool pollPrinter(Status& st) {
  mark("ask printer");
  if (WiFi.status() != WL_CONNECTED || printerIp.isEmpty()) { lastErr = -100; return false; }
  HTTPClient http;
  String url = "http://" + printerIp + ":7125/printer/objects/query?webhooks=state,state_message"
               "&print_stats=state,filename,print_duration,message,info&virtual_sdcard=progress"
               "&heater_bed=temperature,target&toolhead=extruder"
               "&extruder=temperature,target&extruder1=temperature,target&extruder2=temperature,target&extruder3=temperature,target";
  http.setConnectTimeout(5000); http.setTimeout(10000);
  if (!http.begin(url)) { lastErr = -101; return false; }
  mark("http get");
  int code = http.GET();
  if (code != 200) { lastErr = code; http.end(); return false; }
  JsonDocument doc;
  String body = http.getString();
  http.end();
  mark("read reply");
  DeserializationError err = deserializeJson(doc, body);
  if (err) { lastErr = -102; return false; }
  JsonObject s = doc["result"]["status"];
  st.klippy = s["webhooks"]["state"] | "ready";
  st.klippyMsg = s["webhooks"]["state_message"] | "";
  JsonObject ps = s["print_stats"];
  st.state = ps["state"] | "standby";
  st.filename = ps["filename"] | "";
  st.message = ps["message"] | "";
  st.duration = ps["print_duration"] | 0.0f;
  st.layer = ps["info"]["current_layer"].is<int>() ? ps["info"]["current_layer"].as<int>() : -1;
  st.layers = ps["info"]["total_layer"].is<int>() ? ps["info"]["total_layer"].as<int>() : -1;
  st.progress = s["virtual_sdcard"]["progress"] | 0.0f;
  st.bed = s["heater_bed"]["temperature"] | 0.0f;
  st.bedT = s["heater_bed"]["target"] | 0.0f;
  st.tool = s["toolhead"]["extruder"] | "extruder";
  JsonObject ex = s[st.tool.c_str()];
  if (ex.isNull()) ex = s["extruder"];
  st.nozzle = ex["temperature"] | 0.0f;
  st.nozzleT = ex["target"] | 0.0f;
  return true;
}

// How did the printer's most recent job end? ("completed", "cancelled", "error", "klippy_shutdown", ...)
String lastJobStatus() {
  HTTPClient http;
  String url = "http://" + printerIp + ":7125/server/history/list?limit=1&order=desc";
  http.setConnectTimeout(5000); http.setTimeout(8000);
  if (!http.begin(url)) return "";
  int code = http.GET();
  if (code != 200) { http.end(); return ""; }
  String body = http.getString();
  http.end();
  JsonDocument filter; filter["result"]["jobs"][0]["status"] = true;
  JsonDocument doc;
  if (deserializeJson(doc, body, DeserializationOption::Filter(filter))) return "";
  return doc["result"]["jobs"][0]["status"] | "";
}

// Remember an unfinished print across power loss
bool wasPrinting = false, stoppedFlag = false;

// Asks the printer every 3 seconds on the board's second core, so the face keeps
// moving smoothly while waiting for an answer.
void pollTask(void*) {
  Status local;
  uint32_t lastRejoin = 0;
  for (;;) {
    uint32_t t0 = millis();
    if (pollPrinter(local)) {
      // a print was running last time; if the printer is now idle, find out how that print ended
      local.lastJob = (wasPrinting && local.state == "standby") ? lastJobStatus() : String("");
      xSemaphoreTake(stLock, portMAX_DELAY);
      fresh = local; freshReady = true;
      xSemaphoreGive(stLock);
      lastOk = millis(); everConnected = true; lastErr = 0;
      if (healCount) healCount = 0;
    } else if (WiFi.status() != WL_CONNECTED) {
      // rejoin at most every 30 s so each attempt has time to finish
      if (millis() - lastRejoin > 30000) { lastRejoin = millis(); WiFi.disconnect(); WiFi.setTxPower(WIFI_POWER_19_5dBm); WiFi.begin(); }
    }
    uint32_t used = millis() - t0;
    vTaskDelay(pdMS_TO_TICKS(used < 3000 ? 3000 - used : 100));
  }
}

void setWasPrinting(bool v) { if (v != wasPrinting) { wasPrinting = v; prefs.putBool("wasPrint", v); } }
void setStopped(bool v) { if (v != stoppedFlag) { stoppedFlag = v; prefs.putBool("stopped", v); } }

void updateMode() {
  mark("update mode");
  if (st.klippy != "ready") {
    mode = M_ERROR;
    st.message = st.klippyMsg.length() ? st.klippyMsg : String("Printer firmware error");
    int nl = st.message.indexOf('\n'); if (nl > 0) st.message = st.message.substring(0, nl);
    return;
  }
  const String& s = st.state;
  if (s == "printing") {
    setWasPrinting(true); setStopped(false);
    // Before layer 1 the printer is still heating / leveling. Print files start with preview
    // pictures, so file progress alone runs ahead; use the layer number when the slicer provides it.
    bool notStarted = (st.layers > 0) ? (st.layer < 1) : (st.progress < 0.02f);
    bool cold = (st.nozzleT > 0 && st.nozzle < st.nozzleT - 4) || (st.bedT > 0 && st.bed < st.bedT - 3);
    if (notStarted && cold) mode = M_HEATING;
    else if (notStarted) mode = M_PREPARING;
    else mode = M_PRINTING;
  } else if (s == "paused") {
    setWasPrinting(true); mode = M_PAUSED;
  } else if (s == "error") {
    setWasPrinting(false); mode = M_ERROR;
  } else if (s == "complete") {
    setWasPrinting(false); setStopped(false); mode = M_DONE;
  } else if (s == "cancelled") {
    setWasPrinting(false); setStopped(false); mode = M_READY;
  } else { // standby
    if (wasPrinting) {
      // only warn if the print really didn't finish (e.g. the screen was unplugged when it ended)
      setStopped(!(st.lastJob == "completed" || st.lastJob == "cancelled"));
      setWasPrinting(false);
    }
    mode = stoppedFlag ? M_STOPPED : M_READY;
  }
}

// ---------- Setup screens ----------
void drawCentered(const GFXfont* f, uint16_t col, int y, const String& s) {
  tft.setFont(f); tft.setTextColor(col);
  int16_t bx, by; uint16_t bw, bh; tft.getTextBounds(s, 0, 0, &bx, &by, &bw, &bh);
  tft.setCursor((320 - bw) / 2, y); tft.print(s);
}

void showSetupScreen() {
  Serial.println("[S] setup screen");
  tft.fillScreen(C_BLACK);
  tft.fillRect(0, 0, 320, 6, C_AMBER);
  drawCentered(&FreeSansBold18pt7b, C_WHITE, 44, "Setup");
  drawCentered(&FreeSans12pt7b, C_LGREY, 84, "On your phone, join Wi-Fi:");
  drawCentered(&FreeSansBold18pt7b, C_AMBER, 122, "Printer-Screen");
  drawCentered(&FreeSans9pt7b, C_LGREY, 158, "A setup page opens. If not, open");
  drawCentered(&FreeSansBold12pt7b, C_WHITE, 184, "192.168.4.1");
  drawCentered(&FreeSans9pt7b, C_LGREY, 214, "Pick your Wi-Fi, enter printer IP");
  tft.setFont(nullptr); tft.setTextSize(1); tft.setTextColor(C_SLATE); tft.setCursor(314 - 6 * strlen(FW_VERSION), 230); tft.print(FW_VERSION);
}

bool shouldSaveConfig = false;

void wifiSetup(bool forcePortal) {
  WiFiManager wm;
  wm.setHostname("Ideaspark");
  WiFi.mode(WIFI_STA);
  WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);          // look at every access point...
  WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);      // ...and join the strongest one
  WiFi.setTxPower(WIFI_POWER_19_5dBm);                // full transmit power
  char ipBuf[40]; strncpy(ipBuf, printerIp.c_str(), sizeof(ipBuf)); ipBuf[39] = 0;
  WiFiManagerParameter ipParam("printer_ip", "Printer IP address (from U1: Settings > Wi-Fi)", ipBuf, 39);
  wm.addParameter(&ipParam);
  char pwBuf[33]; strncpy(pwBuf, updatePass.c_str(), sizeof(pwBuf)); pwBuf[32] = 0;
  WiFiManagerParameter pwParam("update_pw", "Update page password (leave blank to turn updates over Wi-Fi off)", pwBuf, 32);
  wm.addParameter(&pwParam);
  wm.setSaveParamsCallback([]() { shouldSaveConfig = true; });
  wm.setSaveConfigCallback([]() { shouldSaveConfig = true; });
  wm.setTitle("Printer Screen");
  wm.setConnectTimeout(20);
  wm.setAPCallback([](WiFiManager*) { showSetupScreen(); });
  bool ok;
  if (forcePortal) { showSetupScreen(); ok = wm.startConfigPortal("Printer-Screen"); }
  else {
    tft.fillScreen(C_BLACK);
    drawCentered(&FreeSansBold18pt7b, C_WHITE, 110, "Hello!");
    drawCentered(&FreeSans12pt7b, C_LGREY, 146, "Joining Wi-Fi...");
    drawCentered(&FreeSans9pt7b, C_GREY, 225, "Version " FW_VERSION);
    ok = wm.autoConnect("Printer-Screen");
  }
  String newIp = String(ipParam.getValue()); newIp.trim();
  if (newIp.length()) { printerIp = newIp; prefs.putString("ip", printerIp); }
  if (shouldSaveConfig) { updatePass = String(pwParam.getValue()); updatePass.trim(); prefs.putString("updpw", updatePass); }
  if (!ok) ESP.restart();
  // Joined Wi-Fi but no printer address yet: go back to the setup page to get one.
  if (printerIp.isEmpty()) { prefs.putBool("portal", true); WiFi.disconnect(); delay(500); ESP.restart(); }
}

void factoryReset() {
  tft.fillScreen(C_BLACK);
  drawCentered(&FreeSansBold18pt7b, C_AMBER, 110, "Resetting");
  drawCentered(&FreeSans12pt7b, C_LGREY, 146, "Starting Wi-Fi setup...");
  WiFiManager wm; wm.resetSettings();
  prefs.remove("ip");
  prefs.remove("updpw");
  prefs.putBool("portal", true);
  delay(1500);
  ESP.restart();
}


// ---------- Screen keep-alive ----------
// Electrical noise can knock the screen's controller back to its blank power-on state while
// the board keeps running. Re-send the wake-up settings regularly (harmless if already awake)
// and redraw everything every couple of minutes so a blank screen recovers by itself.
void screenWake() {
  tft.sendCommand(0x11);            // sleep out
  delay(10);
  tft.sendCommand(0x3A, (const uint8_t*)"\x55", 1);   // 16-bit color
  tft.sendCommand(0x13);            // normal display mode
  tft.invertDisplay(true);
  tft.setRotation(1);               // re-sends the orientation setting
  tft.sendCommand(0x29);            // display on
  digitalWrite(LCD_BL, HIGH);
}
bool shownNote = false;
void forceRedraw() {
  shownNote = false;
  tft.fillRect(0, 0, 320, 240, C_BLACK);
  gifName = "";                     // makes openGif reload and draw a full first frame
  openGif(modeGif());
  drawScreen(true);
}

// ---------- Main ----------
void setup() {
  Serial.begin(115200); delay(200);
  Serial.println("\n[1] starting");
  pinMode(LCD_BL, OUTPUT); digitalWrite(LCD_BL, HIGH);
  pinMode(TOUCH_CS, OUTPUT); digitalWrite(TOUCH_CS, HIGH);
  pinMode(SD_CS, OUTPUT); digitalWrite(SD_CS, HIGH);
  pinMode(BOOT_BTN, INPUT_PULLUP);
  SPI.begin(PIN_SCLK, PIN_MISO, PIN_MOSI);
  tft.init(240, 320);
  tft.setSPISpeed(80000000);   // v2.7: twice as fast (was 40 MHz)
  tft.invertDisplay(true);
  tft.setRotation(1);
  tft.fillScreen(C_BLACK);
  esp_reset_reason_t rr = esp_reset_reason();
  const char* why = rr == ESP_RST_PANIC ? "Crash" : rr == ESP_RST_BROWNOUT ? "Power dip" : (rr == ESP_RST_INT_WDT || rr == ESP_RST_TASK_WDT || rr == ESP_RST_WDT) ? "Froze" : nullptr;
  if (why && crumbMagic == 0xC0FFEE42) {
    tft.fillScreen(C_BLACK);
    tft.fillRect(0, 0, 320, 6, C_RED);
    drawCentered(&FreeSansBold18pt7b, C_RED, 50, String(why));
    drawCentered(&FreeSans12pt7b, C_LGREY, 90, "Last step:");
    drawCentered(&FreeSansBold18pt7b, C_WHITE, 130, String(crumb));
    drawCentered(&FreeSans12pt7b, C_LGREY, 172, "Memory: " + String(crumbHeap));
    drawCentered(&FreeSans9pt7b, C_GREY, 214, "Photo this for a bug report. Tap.");
    tft.setFont(nullptr); tft.setTextSize(1); tft.setTextColor(C_SLATE); tft.setCursor(314 - 6 * strlen(FW_VERSION), 230); tft.print(FW_VERSION);
    crumbMagic = 0;
    pinMode(TOUCH_IRQ, INPUT_PULLUP);
    while (digitalRead(TOUCH_IRQ) == HIGH && digitalRead(BOOT_BTN) == HIGH) delay(20);
    delay(300);
  }
  crumbMagic = 0;
  drawCentered(&FreeSansBold18pt7b, C_WHITE, 110, "Starting...");
  drawCentered(&FreeSans9pt7b, C_GREY, 225, "Version " FW_VERSION);
  Serial.println("[2] screen ok");
  pinMode(TOUCH_IRQ, INPUT_PULLUP);
  // The SD card slot is not used: it shares wires with the screen and stalled startup.
  Serial.printf("[3] heap %u\n", ESP.getFreeHeap());

  gif.begin(GIF_PALETTE_RGB565_LE);   // required before playing any face
  prefs.begin("pscreen", false);
  printerIp = prefs.getString("ip", "");
  updatePass = prefs.getString("updpw", "");
  wasPrinting = prefs.getBool("wasPrint", false);
  stoppedFlag = prefs.getBool("stopped", false);

  // Hold BOOT while powering up to redo Wi-Fi setup
  bool force = digitalRead(BOOT_BTN) == LOW || prefs.getBool("portal", false);
  prefs.remove("portal");
  Serial.printf("[4] ip '%s' force %d\n", printerIp.c_str(), force);
  mark("wifi setup");
  WiFi.setHostname("Ideaspark");    // name shown in the router's device list
  wifiSetup(force);
  Serial.println("[5] wifi done");

  WiFi.setTxPower(WIFI_POWER_19_5dBm);
  WiFi.setSleep(false);             // stay fully awake on Wi-Fi; it's plugged in
  WiFi.setAutoReconnect(true);
  screenWake();                     // the Wi-Fi start-up current can disturb the screen
  tft.fillScreen(C_BLACK);
  fb = (uint16_t*)malloc(160 * 160 * 2);   // if this fails, faces are drawn the old way
  Serial.printf("[6] face buffer %s, heap %u\n", fb ? "ok" : "none", ESP.getFreeHeap());
  mode = M_CONNECTING;
  openGif(modeGif());
  drawScreen(true);
  stLock = xSemaphoreCreateMutex();
  xTaskCreatePinnedToCore(pollTask, "poll", 12288, nullptr, 1, nullptr, 0);
}

// ---------- Status and update page: http://ideaspark.local ----------
WebServer server(80);
bool updating = false;
const char* PAGE_HEAD = "<!doctype html><html><head><meta charset=utf-8><meta name=viewport content='width=device-width'>"
  "<title>Ideaspark</title><style>body{font-family:-apple-system,Helvetica,sans-serif;max-width:480px;margin:40px auto;padding:0 16px;font-size:17px}"
  "h1{font-size:26px}.box{border:1px solid #ccc;border-radius:10px;padding:16px;margin:16px 0;line-height:1.6}"
  "button{font-size:18px;padding:10px 24px;border-radius:8px}</style></head><body>";

void handleRoot() {
  // with updates turned on, the page asks for the password first so the browser has it for the upload
  if (!updatePass.isEmpty() && !server.authenticate("admin", updatePass.c_str())) { server.requestAuthentication(); return; }
  String h = PAGE_HEAD;
  h += "<h1>Ideaspark</h1><p>Snapmaker U1 print status screen</p><div class=box>Version: <b>" FW_VERSION "</b><br>Showing: <b>" + String(modeName()) +
       "</b><br>Printer: " + printerIp + "<br>Wi-Fi signal: " + String(WiFi.RSSI()) + " dB</div>";
  if (updatePass.isEmpty())
    h += "<div class=box><b>Updates over Wi-Fi are off</b><br>To turn them on, redo Wi-Fi setup (hold the screen for 10 seconds) and set an update page password.</div></body></html>";
  else
    h += "<div class=box><b>Update the screen</b><br>Choose the new screen file (its name ends in <i>ota.bin</i>), then click Update."
         "<form method=POST action=/update enctype=multipart/form-data><p><input type=file name=fw accept=.bin></p>"
         "<button>Update</button></form></div></body></html>";
  server.send(200, "text/html", h);
}

bool uploadAllowed = false;

void handleUpdateDone() {
  if (!uploadAllowed) { if (!updatePass.isEmpty()) server.requestAuthentication(); else server.send(403, "text/plain", "Updates over Wi-Fi are off"); return; }
  bool ok = !Update.hasError();
  String h = PAGE_HEAD;
  h += ok ? "<h1>Update done</h1><p>The screen is restarting. In about 30 seconds, <a href=/>open this page again</a> to see the new version.</p>"
          : "<h1>Update failed</h1><p>The screen kept its old version. Make sure you picked the screen file whose name ends in <i>OTA.bin</i>, then try again.</p><p><a href=/>Back</a></p>";
  server.send(200, "text/html", h);
  delay(800);
  if (ok) {
    tft.fillScreen(C_BLACK);
    drawCentered(&FreeSansBold18pt7b, C_GREEN, 120, "Restarting...");
    delay(300);
    ESP.restart();
  }
  updating = false;
  forceRedraw();
}

void handleUpload() {
  HTTPUpload& up = server.upload();
  if (up.status == UPLOAD_FILE_START) {
    uploadAllowed = !updatePass.isEmpty() && server.authenticate("admin", updatePass.c_str());
    if (!uploadAllowed) return;
    updating = true;
    closeGif();
    tft.fillScreen(C_BLACK);
    tft.fillRect(0, 0, 320, 6, C_AMBER);
    drawCentered(&FreeSansBold18pt7b, C_WHITE, 110, "Updating...");
    drawCentered(&FreeSans12pt7b, C_LGREY, 146, "Please wait");
    if (!Update.begin(UPDATE_SIZE_UNKNOWN)) Update.printError(Serial);
  } else if (!uploadAllowed) {
    return;
  } else if (up.status == UPLOAD_FILE_WRITE) {
    if (Update.write(up.buf, up.currentSize) != up.currentSize) Update.printError(Serial);
  } else if (up.status == UPLOAD_FILE_END) {
    if (!Update.end(true)) Update.printError(Serial);
  } else if (up.status == UPLOAD_FILE_ABORTED) {
    Update.abort(); updating = false; forceRedraw();
  }
}

void startWebPage() {
  MDNS.begin("ideaspark");
  MDNS.addService("http", "tcp", 80);
  server.on("/", HTTP_GET, handleRoot);
  server.on("/update", HTTP_POST, handleUpdateDone, handleUpload);
  server.begin();
}

void onTap() {
  if (mode == M_STOPPED) { setStopped(false); mode = M_READY; openGif(modeGif()); drawScreen(true); }
}

uint32_t bootDownAt = 0;
void loop() {
  static bool webStarted = false;
  if (!webStarted && WiFi.status() == WL_CONNECTED) { startWebPage(); webStarted = true; }
  if (webStarted) server.handleClient();
  if (updating) { delay(2); return; }   // hold everything else while a new version comes in
  serviceGif();

  // Hold BOOT for 6 seconds to reset Wi-Fi and printer settings
  if (digitalRead(BOOT_BTN) == LOW) {
    if (!bootDownAt) bootDownAt = millis();
    else if (millis() - bootDownAt > 6000) factoryReset();
  } else {
    if (bootDownAt && millis() - bootDownAt > 50 && millis() - bootDownAt < 1500 && mode == M_STOPPED) { setStopped(false); updateMode(); }
    bootDownAt = 0;
  }

  // Tap the screen to clear an interrupted-print warning
  // The touch chip pulls pin 27 low while the screen is pressed.
  static uint32_t pressStart = 0; static bool tapHandled = false;
  if (digitalRead(TOUCH_IRQ) == LOW) {
    if (!pressStart) pressStart = millis();
    if (!tapHandled && millis() - pressStart > 60) {
      tapHandled = true;
      onTap();
    }
    // Hold the screen for 10 seconds to redo Wi-Fi setup (for when BOOT is hard to reach)
    if (millis() - pressStart > 10000) factoryReset();
  } else { pressStart = 0; tapHandled = false; }

  if (freshReady || millis() - lastPoll > 3000) {
    lastPoll = millis();
    if (freshReady) {
      xSemaphoreTake(stLock, portMAX_DELAY);
      st = fresh; freshReady = false;
      xSemaphoreGive(stLock);
      updateMode();
    }
    // backstop: restart if the printer has been unreachable for a while
    // (5 minutes the first time, then every 15 minutes in case the printer is simply switched off)
    uint32_t healAfter = (healMagic == 0x4EA1 && healCount > 0) ? 900000UL : 300000UL;
    if (sinceOk() > healAfter) {
      if (healMagic != 0x4EA1) { healMagic = 0x4EA1; healCount = 0; }
      healCount++;
      crumbMagic = 0;
      ESP.restart();
    }
    if (sinceOk() > 180000 && (everConnected || millis() > 180000)) mode = M_NOSIGNAL;
    openGif(modeGif());
    drawScreen(false);
    // small "Reconnecting..." note during short drops
    bool dropping = everConnected && mode != M_NOSIGNAL && sinceOk() > 15000;
    if (dropping != shownNote) {
      shownNote = dropping;
      tft.fillRect(170, 8, 150, 20, C_BLACK);
      if (dropping) { tft.setFont(&FreeSans9pt7b); tft.setTextColor(C_GREY); tft.setCursor(196, 22); tft.print("Reconnecting..."); }
      else lastDrawHash = 0;   // redraw the normal status line
    }
  }
  static uint32_t lastWake = 0, lastFull = 0;
  if (millis() - lastWake > 20000) { lastWake = millis(); screenWake(); }
  if (millis() - lastFull > 120000) { lastFull = millis(); forceRedraw(); }
  delay(2);
}
