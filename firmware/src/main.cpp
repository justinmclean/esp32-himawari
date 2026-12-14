// Himawari viewer, for the M5Stack CoreS3.
//
// The latest picture of Australia from the Himawari-9 weather satellite, looped over the last
// hour to show the cloud moving. The Japan Meteorological Agency (JMA) puts a new picture of
// its Australia sector (110 to 155 E, 10 to 45 S) on its website every 10 minutes, about 12
// minutes after it's taken. The board fetches each one, shrinks it to a quarter (225 x 175)
// while decoding, and keeps the last hour.
//
// Pictures: true colour by day, infrared (cloud by its temperature, day and night) by night,
// or either one all the time. Tap the picture to zoom in on that spot; tap again to zoom out.
//
// Source: Japan Meteorological Agency website, https://www.data.jma.go.jp/mscweb/data/himawari/
// (Public Data License 1.0, compatible with CC BY 4.0). The true colour pictures are JMA's True
// Color Reproduction imagery, made with software from NOAA/NESDIS and CSU/CIRA.
//
// First run: the board makes its own Wi-Fi network, Himawari. Join it from a phone and fill in
// your Wi-Fi and your time zone (for showing local times). They're kept on the board only.
//
// Serial: "stats" lists the pictures held; "fetch" checks for a new one now; "shot" sends the
// screen to tools/screenshot.py; "tap X Y" touches it.
#include <M5Unified.h>
#include <WiFi.h>
#include <WiFiManager.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <time.h>
#include "root_ca.h"

static const int W = 240, H = 320;                  // portrait, as the other CoreS3 demos
static const int BAR_H = 20;
static const int IMG_W = 225, IMG_H = 175, IMG_X = (W - IMG_W) / 2, IMG_Y = BAR_H + 4;
static const int SRC_W = 901, SRC_H = 701;          // JMA's Australia pictures
static const int INFO_Y = IMG_Y + IMG_H + 6;
static const int BTN_H = 40, BTN_Y = H - BTN_H - 2, BTN_W = 76;

static const char *AP_NAME = "Himawari";
static const char *BASE = "https://www.data.jma.go.jp/mscweb/data/himawari/img/aus/aus_";
static const int STEP = 600;                        // a picture every 10 minutes
static const int LOOP_N = 7;                        // the last hour: 7 pictures, 10 minutes apart
static const int EARLIEST = 10 * 60;                // a picture appears about 12 minutes after it's taken
static const size_t MAX_JPG = 400000;               // they're 150 to 250 KB

static const char *ZONES[][2] = {
  {"Sydney, Melbourne", "AEST-10AEDT,M10.1.0,M4.1.0/3"},
  {"Hobart", "AEST-10AEDT,M10.1.0,M4.1.0/3"},
  {"Brisbane", "AEST-10"},
  {"Adelaide", "ACST-9:30ACDT,M10.1.0,M4.1.0/3"},
  {"Darwin", "ACST-9:30"},
  {"Perth", "AWST-8"},
  {"Lord Howe Island", "<+1030>-10:30<+11>-11,M10.1.0,M4.1.0"},
};

enum Mode { AUTO, COLOUR, INFRARED };
static const char *MODE_NAME[] = {"Auto", "Colour", "Infrared"};

struct Frame {
  time_t t;                                         // when it was taken (UTC), 0 if empty
  char code[4];                                     // "trm" true colour, "b13" infrared
  uint8_t *jpg;                                     // the picture as downloaded, for zooming
  size_t len;
  M5Canvas *small;                                  // decoded at a quarter, ready to show
};

static Frame frames[LOOP_N];
static SemaphoreHandle_t lock;
static Preferences prefs;
static char tz[48] = "AEST-10AEDT,M10.1.0,M4.1.0/3";
static Mode mode = AUTO;
static bool looping = true;
static bool zoomed = false;
static int zoomX, zoomY;                            // centre of the zoom, in source pixels
static volatile uint32_t gen;                       // bumps when the frames change
static volatile bool fetchNow;
static char netError[64];
static uint8_t *dl;                                 // download buffer
static M5Canvas zoomCanvas(&M5.Display);

static void *bigAlloc(size_t n) {
  void *p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM);
  return p ? p : malloc(n);
}

// ---- time -----------------------------------------------------------------------------------
static time_t utcFromCivil(int y, int mon, int d, int h, int mi, int s) {   // mon 1-12
  y -= mon <= 2;
  int era = (y >= 0 ? y : y - 399) / 400;
  unsigned yoe = y - era * 400;
  unsigned doy = (153 * (mon + (mon > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  long days = era * 146097L + doe - 719468;
  return days * 86400 + h * 3600 + mi * 60 + s;
}

// "Mon, 14 Dec 2026 00:12:34 GMT"
static time_t parseHttpDate(const String &v) {
  static const char *MON = "JanFebMarAprMayJunJulAugSepOctNovDec";
  char mon[4] = "";
  int d, y, h, mi, s;
  if (sscanf(v.c_str(), "%*3s, %d %3s %d %d:%d:%d", &d, mon, &y, &h, &mi, &s) != 6) return 0;
  const char *p = strstr(MON, mon);
  if (!p) return 0;
  return utcFromCivil(y, (p - MON) / 3 + 1, d, h, mi, s);
}

// Daytime over the middle of the sector (132 E, about 8.8 hours ahead of UTC), for Auto.
static bool daylight(time_t t) {
  float solar = fmodf((t % 86400) / 3600.0f + 8.8f, 24);
  return solar >= 7 && solar < 17.5f;
}

static volatile time_t loopEnd;                     // the newest picture time the loop wants

// The kind of picture for the loop. Auto picks one for the whole loop, from its newest
// picture's time, so the loop doesn't flick between true colour and infrared at dawn and dusk.
static const char *codeFor() {
  if (mode == COLOUR) return "trm";
  if (mode == INFRARED) return "b13";
  return daylight(loopEnd) ? "trm" : "b13";
}

// ---- settings --------------------------------------------------------------------------------
static void loadSettings() {
  prefs.begin("himawari", true);
  prefs.getString("tz", tz, sizeof tz);
  mode = (Mode)prefs.getUChar("mode", AUTO);
  looping = prefs.getBool("loop", true);
  prefs.end();
  if (mode > INFRARED) mode = AUTO;
}

static void saveChoice() {
  prefs.begin("himawari", false);
  prefs.putUChar("mode", mode);
  prefs.putBool("loop", looping);
  prefs.end();
}

// ---- fetching --------------------------------------------------------------------------------
// Downloads the picture taken at t, if JMA has it yet. Each file is named only by its time of
// day, so until today's is up, the address still holds yesterday's: the Last-Modified time
// tells them apart. Returns the length, 0 if it isn't there yet, -1 on an error.
static int download(const char *code, time_t t) {
  struct tm u;
  gmtime_r(&t, &u);
  char url[120];
  snprintf(url, sizeof url, "%s%s_%02d%02d.jpg", BASE, code, u.tm_hour, u.tm_min);
  WiFiClientSecure client;
  client.setCACert(ROOT_CA);
  HTTPClient http;
  if (!http.begin(client, url)) { snprintf(netError, sizeof netError, "can't open the address"); return -1; }
  http.setTimeout(15000);
  const char *keep[] = {"Last-Modified"};
  http.collectHeaders(keep, 1);
  int status = http.GET();
  if (status != 200) {
    http.end();
    if (status == 404) return 0;
    snprintf(netError, sizeof netError, "JMA answered %d", status);
    return -1;
  }
  time_t modified = parseHttpDate(http.header("Last-Modified"));
  if (modified && modified < t) { http.end(); return 0; }   // yesterday's
  int want = http.getSize();
  if (want > (int)MAX_JPG) { http.end(); snprintf(netError, sizeof netError, "picture too big"); return -1; }
  WiFiClient *s = http.getStreamPtr();
  int got = 0;
  uint32_t start = millis();
  while ((want < 0 || got < want) && got < (int)MAX_JPG && millis() - start < 30000) {
    int n = s->available();
    if (n > 0) got += s->readBytes(dl + got, min(n, (int)MAX_JPG - got));
    else if (!http.connected()) break;
    else delay(2);
  }
  http.end();
  if (want > 0 && got != want) { snprintf(netError, sizeof netError, "download cut short"); return -1; }
  return got;
}

static int slotOf(time_t t, const char *code) {
  for (int i = 0; i < LOOP_N; i++)
    if (frames[i].t == t && !strcmp(frames[i].code, code)) return i;
  return -1;
}

// Keeps the picture just downloaded: decoded small for the loop, and as it came, for zooming.
static void keep(time_t t, const char *code, int len) {
  uint8_t *copy = (uint8_t *)bigAlloc(len);
  M5Canvas *small = new M5Canvas(&M5.Display);
  small->setPsram(true);
  small->setColorDepth(16);
  if (!copy || !small->createSprite(IMG_W, IMG_H)) {
    free(copy);
    delete small;
    snprintf(netError, sizeof netError, "out of memory");
    return;
  }
  memcpy(copy, dl, len);
  small->fillSprite(TFT_BLACK);
  small->drawJpg(copy, len, 0, 0, IMG_W, IMG_H, 0, 0, (float)IMG_W / SRC_W, (float)IMG_H / SRC_H);
  // Replace an empty slot, else a picture of the wrong kind (after a mode change), else the oldest.
  xSemaphoreTake(lock, portMAX_DELAY);
  auto rank = [](const Frame &f) { return !f.t ? 0 : strcmp(f.code, codeFor()) ? 1 : 2; };
  int victim = 0;
  for (int i = 1; i < LOOP_N; i++) {
    int a = rank(frames[i]), b = rank(frames[victim]);
    if (a < b || (a == b && frames[i].t < frames[victim].t)) victim = i;
  }
  Frame &f = frames[victim];
  free(f.jpg);
  if (f.small) { f.small->deleteSprite(); delete f.small; }
  f.t = t;
  strcpy(f.code, code);
  f.jpg = copy;
  f.len = len;
  f.small = small;
  gen = gen + 1;
  xSemaphoreGive(lock);
}

// Fills the last hour, newest first, with the kind of picture each time calls for.
static void netTask(void *) {
  for (;;) {
    fetchNow = false;
    if (!WiFi.isConnected()) { WiFi.reconnect(); vTaskDelay(pdMS_TO_TICKS(10000)); continue; }
    time_t now = time(nullptr);
    // The newest picture that could be up: they appear about 12 minutes after they're taken.
    time_t newest = (now - EARLIEST) / STEP * STEP;
    loopEnd = newest;
    const char *code = codeFor();
    bool failed = false, gotNewest = false;
    for (int k = 0; k < LOOP_N && !failed; k++) {
      time_t t = newest - k * STEP;
      xSemaphoreTake(lock, portMAX_DELAY);
      bool have = slotOf(t, code) >= 0;
      time_t oldest = frames[0].t;
      int filled = 0;
      for (int i = 0; i < LOOP_N; i++) { if (frames[i].t) filled++; if (frames[i].t < oldest) oldest = frames[i].t; }
      xSemaphoreGive(lock);
      if (have) { gotNewest |= k == 0; continue; }
      if (filled == LOOP_N && t < oldest) break;   // older than everything kept: not worth it
      int len = download(code, t);
      if (len > 0) {
        keep(t, code, len);
        gotNewest |= k == 0;
        netError[0] = 0;
        Serial.printf("got %s %02lld:%02lld UTC, %d bytes\n", code, (long long)(t % 86400 / 3600),
                      (long long)(t % 3600 / 60), len);
      } else if (len < 0) {
        failed = true;
        Serial.printf("error: %s\n", netError);
      }
    }
    // Next check: in 30 s after an error, every 2 minutes while the newest is due, and otherwise
    // when the next one could be up.
    long wait = failed ? 30 : !gotNewest ? 120 : (long)(newest + STEP + EARLIEST - time(nullptr));
    wait = constrain(wait, 30L, 600L);
    for (long i = 0; i < wait * 10 && !fetchNow; i++) vTaskDelay(pdMS_TO_TICKS(100));
  }
}

// ---- drawing ---------------------------------------------------------------------------------
static int order[LOOP_N], nOrder;                   // frames oldest to newest, for the loop

// Only pictures of the kind wanted: after a change, the loop grows as they come in.
static void sortFrames() {
  nOrder = 0;
  for (int i = 0; i < LOOP_N; i++)
    if (frames[i].t && !strcmp(frames[i].code, codeFor())) order[nOrder++] = i;
  for (int a = 1; a < nOrder; a++)
    for (int b = a; b > 0 && frames[order[b]].t < frames[order[b - 1]].t; b--) std::swap(order[b], order[b - 1]);
}

static void drawBar() {
  M5.Display.fillRect(0, 0, W, BAR_H, 0x10A2);
  M5.Display.setFont(&fonts::Font2);
  M5.Display.setTextColor(TFT_WHITE);
  M5.Display.setTextDatum(middle_left);
  M5.Display.drawString("Himawari-9  Australia", 4, BAR_H / 2);
  time_t now = time(nullptr);
  struct tm l;
  localtime_r(&now, &l);
  char s[16];
  strftime(s, sizeof s, "%H:%M", &l);
  M5.Display.setTextDatum(middle_right);
  M5.Display.drawString(s, W - 4, BAR_H / 2);
}

static void drawButton(int i, const char *label, bool on) {
  int x = 4 + i * (BTN_W + 4);
  M5.Display.fillRoundRect(x, BTN_Y, BTN_W, BTN_H, 6, on ? 0x2A69 : 0x3186);
  M5.Display.setFont(&fonts::Font2);
  M5.Display.setTextColor(TFT_WHITE);
  M5.Display.setTextDatum(middle_center);
  M5.Display.drawString(label, x + BTN_W / 2, BTN_Y + BTN_H / 2);
}

static void drawButtons() {
  drawButton(0, MODE_NAME[mode], mode != AUTO);
  drawButton(1, looping ? "Loop" : "Latest", looping);
  drawButton(2, "Setup", false);
}

// What's on show, its time and age, and the credit line.
static void drawInfo(const Frame &f, int pos) {
  M5.Display.fillRect(0, INFO_Y, W, BTN_Y - INFO_Y, TFT_BLACK);
  M5.Display.setFont(&fonts::Font2);
  M5.Display.setTextDatum(top_left);
  if (f.t) {
    struct tm l;
    localtime_r(&f.t, &l);
    char when[40];
    strftime(when, sizeof when, "%a %H:%M", &l);
    long ago = (time(nullptr) - f.t) / 60;
    char line[64];
    snprintf(line, sizeof line, "%s  %s, %ld min ago", strcmp(f.code, "trm") ? "Infrared" : "True colour", when, ago);
    M5.Display.setTextColor(TFT_WHITE);
    M5.Display.drawString(line, 4, INFO_Y);
    // The loop's position: one dot a picture.
    for (int i = 0; i < nOrder; i++) {
      int x = 8 + i * 12;
      if (i == pos) M5.Display.fillCircle(x, INFO_Y + 25, 4, TFT_WHITE);
      else M5.Display.drawCircle(x, INFO_Y + 25, 4, TFT_DARKGREY);
    }
    if (zoomed) {
      M5.Display.setTextDatum(top_right);
      M5.Display.setTextColor(TFT_YELLOW);
      M5.Display.drawString("Zoomed: tap to go back", W - 4, INFO_Y + 18);
    }
  } else {
    M5.Display.setTextColor(netError[0] ? TFT_RED : TFT_LIGHTGREY);
    M5.Display.drawString(netError[0] ? netError : "Fetching the last hour...", 4, INFO_Y);
  }
  M5.Display.setTextColor(TFT_DARKGREY);
  M5.Display.setTextDatum(bottom_left);
  M5.Display.drawString(f.t && !strcmp(f.code, "trm") ? "Source: JMA, NOAA/NESDIS, CSU/CIRA" : "Source: Japan Meteorological Agency",
                        4, BTN_Y - 4);
}

// Zoomed: the newest picture at half size (twice the detail of the loop), around the tap.
static void drawZoom(const Frame &f) {
  const float s = 0.5f;
  int cx = constrain((int)(zoomX * s) - IMG_W / 2, 0, (int)(SRC_W * s) - IMG_W);
  int cy = constrain((int)(zoomY * s) - IMG_H / 2, 0, (int)(SRC_H * s) - IMG_H);
  zoomCanvas.fillSprite(TFT_BLACK);
  zoomCanvas.drawJpg(f.jpg, f.len, -cx, -cy, 0, 0, 0, 0, s, s);
  zoomCanvas.pushSprite(IMG_X, IMG_Y);
}

static int pos;                                     // place in the loop

static void drawPicture() {
  xSemaphoreTake(lock, portMAX_DELAY);
  sortFrames();
  if (!nOrder) {
    xSemaphoreGive(lock);
    M5.Display.fillRect(IMG_X, IMG_Y, IMG_W, IMG_H, 0x0841);
    Frame none = {};
    drawInfo(none, 0);
    return;
  }
  if (!looping || zoomed || pos >= nOrder) pos = nOrder - 1;
  const Frame &f = frames[order[pos]];
  if (zoomed) drawZoom(f);
  else f.small->pushSprite(IMG_X, IMG_Y);
  drawInfo(f, pos);
  xSemaphoreGive(lock);
}

// ---- set-up page -----------------------------------------------------------------------------
static void status(const char *a, const char *b = "", uint16_t colour = TFT_WHITE) {
  M5.Display.fillScreen(TFT_BLACK);
  M5.Display.setFont(&fonts::FreeSansBold9pt7b);
  M5.Display.setTextDatum(middle_center);
  M5.Display.setTextColor(colour);
  M5.Display.drawString(a, W / 2, H / 2 - 12);
  M5.Display.setFont(&fonts::Font2);
  M5.Display.setTextColor(TFT_LIGHTGREY);
  M5.Display.drawString(b, W / 2, H / 2 + 14);
}

static void runSetupPortal() {
  M5.Display.fillScreen(TFT_BLACK);
  M5.Display.setFont(&fonts::FreeSansBold9pt7b);
  M5.Display.setTextDatum(top_center);
  M5.Display.setTextColor(TFT_WHITE);
  M5.Display.drawString("Setup", W / 2, 10);
  M5.Display.setFont(&fonts::Font2);
  M5.Display.setTextColor(TFT_LIGHTGREY);
  M5.Display.drawString("Scan to join this board's Wi-Fi,", W / 2, 36);
  M5.Display.drawString("or join Himawari", W / 2, 54);
  char qr[64];
  snprintf(qr, sizeof qr, "WIFI:T:nopass;S:%s;;", AP_NAME);
  // A white border round the code (its "quiet zone", 4 modules): phone cameras can't find a
  // code drawn edge to edge on a black screen.
  M5.Display.fillRect((W - 170) / 2, 70, 170, 170, TFT_WHITE);
  M5.Display.qrcode(qr, (W - 138) / 2, 86, 138);
  M5.Display.drawString("Fill in the page that opens.", W / 2, 248);
  M5.Display.drawString("If none opens, go to 192.168.4.1", W / 2, 266);
  M5.Display.drawString("Closes after 10 minutes.", W / 2, 292);

  static String zoneHtml;
  zoneHtml = "<p>Your time zone, for showing local times. It stays on this board.</p>"
             "<label>Time zone</label><select onchange=\"document.getElementById('tz').value=this.value\">";
  for (auto &z : ZONES)
    zoneHtml += String("<option value='") + z[1] + "'" + (strcmp(z[1], tz) ? "" : " selected") + ">" + z[0] + "</option>";
  zoneHtml += "</select>";
  WiFiManagerParameter zoneP(zoneHtml.c_str());
  WiFiManagerParameter tzP("tz", "Time zone rule (filled in from the list)", tz, 47);
  WiFiManager wm;
  wm.setTitle("Himawari");
  wm.setParamsPage(true);
  std::vector<const char *> menu = {"wifi", "param", "exit"};
  wm.setMenu(menu);
  wm.addParameter(&zoneP);
  wm.addParameter(&tzP);
  wm.setBreakAfterConfig(true);
  wm.setConfigPortalTimeout(600);
  auto save = [&] {
    if (!strlen(tzP.getValue())) return;
    prefs.begin("himawari", false);
    prefs.putString("tz", tzP.getValue());
    prefs.end();
  };
  wm.setSaveConfigCallback(save);
  wm.setSaveParamsCallback([&] { save(); wm.stopConfigPortal(); });
  wm.startConfigPortal(AP_NAME);
  status("Restarting", "", TFT_CYAN);
  delay(1000);
  ESP.restart();
}

static bool connectWifi() {
  status("Joining Wi-Fi", "");
  WiFi.mode(WIFI_STA);
  WiFi.begin();                                     // the network saved by the set-up page
  for (int i = 0; i < 150 && !WiFi.isConnected(); i++) delay(100);
  return WiFi.isConnected();
}

static void setClock() {
  status("Setting the clock", "pool.ntp.org");
  configTzTime(tz, "pool.ntp.org", "time.google.com");
  for (int i = 0; i < 100 && time(nullptr) < 1700000000; i++) delay(100);
}

// ---- touch and serial ------------------------------------------------------------------------
static void touch(int x, int y) {
  if (y >= BTN_Y) {
    int b = (x - 4) / (BTN_W + 4);
    if (b == 0) {
      mode = (Mode)((mode + 1) % 3);
      saveChoice();
      fetchNow = true;                              // the last hour in the new kind of picture
    } else if (b == 1) {
      looping = !looping;
      saveChoice();
    } else if (b >= 2) {
      runSetupPortal();                             // restarts when done
    }
    drawButtons();
  } else if (y >= IMG_Y && y < IMG_Y + IMG_H && x >= IMG_X && x < IMG_X + IMG_W) {
    zoomed = !zoomed;
    zoomX = (x - IMG_X) * SRC_W / IMG_W;
    zoomY = (y - IMG_Y) * SRC_H / IMG_H;
  }
  drawPicture();
}

static void screenshot() {
  static uint16_t row[W];
  Serial.printf("SHOT %d %d\n", W, H);
  for (int y = 0; y < H; y++) {
    M5.Display.readRect(0, y, W, 1, row);
    Serial.write((const uint8_t *)row, W * 2);
  }
  Serial.flush();
}

static void printStats() {
  xSemaphoreTake(lock, portMAX_DELAY);
  sortFrames();
  Serial.printf("--- %d pictures, mode %s, PSRAM %u free, heap %u free\n", nOrder, MODE_NAME[mode],
                (unsigned)ESP.getFreePsram(), (unsigned)ESP.getFreeHeap());
  for (int i = 0; i < nOrder; i++) {
    const Frame &f = frames[order[i]];
    struct tm u;
    gmtime_r(&f.t, &u);
    Serial.printf("  %s %02d:%02d UTC  %u bytes  %ld min ago\n", f.code, u.tm_hour, u.tm_min, (unsigned)f.len,
                  (long)((time(nullptr) - f.t) / 60));
  }
  if (netError[0]) Serial.printf("--- error: %s\n", netError);
  xSemaphoreGive(lock);
}

static int fakeX = -1, fakeY = -1;
static bool clicked(int &x, int &y) {
  static char line[24];
  static int len;
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\n' || c == '\r') {
      line[len] = 0;
      if (!strcmp(line, "shot")) screenshot();
      if (!strcmp(line, "stats")) printStats();
      if (!strcmp(line, "fetch")) fetchNow = true;
      if (!strncmp(line, "tap ", 4)) sscanf(line + 4, "%d %d", &fakeX, &fakeY);
      len = 0;
    } else if (len < 23) line[len++] = c;
  }
  M5.update();
  if (fakeX >= 0) { x = fakeX; y = fakeY; fakeX = -1; return true; }
  auto t = M5.Touch.getDetail();
  if (!t.wasClicked()) return false;
  x = t.x;
  y = t.y;
  return true;
}

void setup() {
  M5.begin();
  Serial.begin(115200);
  M5.Display.setRotation(1);                        // portrait on the CoreS3, as the other demos
  lock = xSemaphoreCreateMutex();
  dl = (uint8_t *)bigAlloc(MAX_JPG);
  zoomCanvas.setPsram(true);
  zoomCanvas.createSprite(IMG_W, IMG_H);
  loadSettings();
  if (!connectWifi()) {
    status("Welcome", "Opening setup...");
    delay(2000);
    runSetupPortal();                               // restarts when done
  }
  setClock();
  xTaskCreatePinnedToCore(netTask, "net", 12288, nullptr, 1, nullptr, 0);
  M5.Display.fillScreen(TFT_BLACK);
  drawBar();
  drawButtons();
  drawPicture();
  Serial.println("himawari ready");
}

void loop() {
  static uint32_t lastBar, lastStep, lastGen;
  uint32_t ms = millis();
  int x, y;
  if (clicked(x, y)) touch(x, y);
  if (ms - lastBar >= 1000) { lastBar = ms; drawBar(); }
  // The loop: half a second a picture, two seconds on the newest.
  uint32_t hold = pos >= nOrder - 1 ? 2000 : 500;
  if (lastGen != gen || (looping && !zoomed && ms - lastStep >= hold)) {
    if (lastGen == gen) pos = pos + 1 >= nOrder ? 0 : pos + 1;
    lastGen = gen;
    lastStep = ms;
    drawPicture();
  }
  delay(5);
}
