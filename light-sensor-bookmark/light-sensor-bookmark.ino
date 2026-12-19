/*
  A photoresistor sits at the tip of the leaf bookmark.
    - Bookmark inside a closed book  -> dark  -> Bookworm sleeps
    - Bookmark pulled out to read    -> light -> a reading session starts
    - Bookmark slid back in          -> dark  -> session summary, then sleep
  Reading time, daily total and the day streak are saved to flash, so they
  survive unplugging.

  Buttons 
  -------
    Left  (GPIO 0)  tap         : show stats
                    hold 1.5 s  : BOOK FINISHED - counts the book and resets "this book" time
                                  (a gold bar fills along the bottom; it fires while you hold)
    Right (GPIO 35) tap or hold : show stats, including the live light reading
                                  (also wakes the board from deep sleep - the left button can't)
    Both            hold 5 s    : RESET all saved stats (a red bar fills along the bottom)
*/

#include <TFT_eSPI.h>
#include <Preferences.h>
#include <WiFi.h>
#include <time.h>
#include <esp_sleep.h>
#include <driver/gpio.h>

const int  LIGHT_PIN        = 32;     // pin wired to the photoresistor divider
const int  BTN_LEFT         = 0;
const int  BTN_RIGHT        = 35;
const int  BACKLIGHT_PIN    = 4;
const int  ROTATION         = 1;     

// Two thresholds so readings near one line can't flip back and forth:
//   closed -> open once the reading reaches OPEN_ABOVE
//   open -> closed once it drops under CLOSE_BELOW
const int  OPEN_ABOVE       = 850;
const int  CLOSE_BELOW      = 650;
const bool SHOW_LIGHT       = true;   // live sensor number, bottom-left corner (set false when done tuning)
const int  TOO_DIM_LEVEL    = 800;    // open, but below this -> "Too dark to read!" warning
const unsigned long STABLE_MS     = 800;    // light/dark must hold this long before switching
const unsigned long MIN_SESSION_S = 10;     // short intervals don't count as reading
const unsigned long DAILY_GOAL_S  = 20UL * 60UL;

const unsigned long WAKE_MS       = 1000;
const unsigned long SUMMARY_MS    = 3000;
const unsigned long STATS_MS      = 6000;
const unsigned long FINISHED_MS   = 5000;
const unsigned long GOAL_MSG_MS   = 6000;   // "Daily goal reached!" message

const unsigned long HOLD_MS       = 1500;   // hold left --> book finished
const unsigned long RESET_MS      = 5000;   // hold BOTH --> reset all stats

// After NAP_AFTER_MS asleep on screen, the ESP32 deep-sleeps and wakes every CHECK_EVERY_S to check light
const unsigned long NAP_AFTER_MS  = 30000;
const uint64_t      CHECK_EVERY_S = 1;
const int           CPU_MHZ       = 80;     

// Wi-Fi so streaks follow real calendar days / blank to run offline
const char* WIFI_SSID = "";
const char* WIFI_PASS = "";
const long  TZ_OFFSET_S = -5 * 3600;  // New York (EST)

// Colors
#define C_BG      0xFFDE
#define C_INK     0x2124
#define C_PAGE    0xFFFF
#define C_RED     0xD9A7
#define C_GOLD    0xFE60
#define C_DUST    0x9CD3
#define C_NIGHT   0x10A6
#define C_SNAKE   0x4E8A
#define C_SNAKE_H 0x2C46

TFT_eSPI tft;
TFT_eSprite fb = TFT_eSprite(&tft);
Preferences prefs;

enum State { SLEEPING, WAKING, READING, SUMMARY, STATS, FINISHED };

struct Btn { int pin; bool down; bool fired; unsigned long at; };
Btn bL = {BTN_LEFT, false, false, 0};
Btn bR = {BTN_RIGHT, false, false, 0};

State state = SLEEPING;
unsigned long stateStart = 0;

int lightNow = 0;
bool isLightRaw = false, isLight = false;
unsigned long rawChangedAt = 0;

uint32_t lastReadDay = 0, streak = 0, todaySeconds = 0, bookSeconds = 0, sessions = 0;
uint32_t booksDone = 0, finishedBookS = 0;
bool timeSynced = false;

unsigned long sessionStart = 0;
uint32_t lastSessionS = 0;
bool goalCelebrated = false;
unsigned long goalAt = 0;
uint32_t daysAway = 0;

// Deep Sleep
void backlightOffAndHold() {
#if ESP_ARDUINO_VERSION_MAJOR >= 3
  ledcDetach(BACKLIGHT_PIN);
#else
  ledcDetachPin(BACKLIGHT_PIN);
#endif
  pinMode(BACKLIGHT_PIN, OUTPUT);
  digitalWrite(BACKLIGHT_PIN, LOW);
  gpio_hold_en((gpio_num_t)BACKLIGHT_PIN);   // keep the backlight off while sleeps
  gpio_deep_sleep_hold_en();
}

// Wakes on the timer (to check the light) or the right button.
void deepNap(bool displayIsOn) {
  if (displayIsOn) {
    tft.writecommand(TFT_DISPOFF);
    tft.writecommand(TFT_SLPIN);
  }
  backlightOffAndHold();
  Serial.flush();
  esp_sleep_enable_timer_wakeup(CHECK_EVERY_S * 1000000ULL);
  esp_sleep_enable_ext0_wakeup(GPIO_NUM_35, 0);   
  esp_deep_sleep_start();
}

int readLight() {
  long sum = 0;
  for (int i = 0; i < 16; i++) sum += analogRead(LIGHT_PIN);
  return sum / 16;
}

uint32_t today() {
  if (timeSynced) return (uint32_t)((time(nullptr) + TZ_OFFSET_S) / 86400);
  return (uint32_t)(time(nullptr) / 86400);
}

void initBacklight() {
#if ESP_ARDUINO_VERSION_MAJOR >= 3
  ledcAttach(BACKLIGHT_PIN, 5000, 8);
#else
  ledcSetup(0, 5000, 8);
  ledcAttachPin(BACKLIGHT_PIN, 0);
#endif
}

void setBacklight(int level) {
#if ESP_ARDUINO_VERSION_MAJOR >= 3
  ledcWrite(BACKLIGHT_PIN, level);
#else
  ledcWrite(0, level);
#endif
}

void loadStats() {
  prefs.begin("bookworm", true);
  lastReadDay  = prefs.getUInt("lastDay", 0);
  streak       = prefs.getUInt("streak", 0);
  todaySeconds = prefs.getUInt("todayS", 0);
  bookSeconds  = prefs.getUInt("bookS", 0);
  sessions     = prefs.getUInt("sessions", 0);
  booksDone    = prefs.getUInt("books", 0);
  finishedBookS = prefs.getUInt("lastBookS", 0);
  prefs.end();
}

void saveStats() {
  prefs.begin("bookworm", false);
  prefs.putUInt("lastDay", lastReadDay);
  prefs.putUInt("streak", streak);
  prefs.putUInt("todayS", todaySeconds);
  prefs.putUInt("bookS", bookSeconds);
  prefs.putUInt("sessions", sessions);
  prefs.putUInt("books", booksDone);
  prefs.putUInt("lastBookS", finishedBookS);
  prefs.end();
}

void resetStats() {
  lastReadDay = streak = todaySeconds = bookSeconds = sessions = 0;
  booksDone = finishedBookS = 0;
  saveStats();
}

void rollDay() {
  uint32_t d = today();
  if (lastReadDay != 0 && d != lastReadDay) todaySeconds = 0;
  if (lastReadDay != 0 && d > lastReadDay + 1) streak = 0;
}

void finishSession(uint32_t secs) {
  if (secs < MIN_SESSION_S) return;
  uint32_t d = today();
  rollDay();
  if (lastReadDay == 0 || d == lastReadDay + 1) streak++;
  else if (d != lastReadDay) streak = 1;
  if (streak == 0) streak = 1;
  lastReadDay = d;
  todaySeconds += secs;
  bookSeconds += secs;
  sessions++;
  saveStats();
}

String fmtTime(uint32_t s) {
  char buf[16];
  unsigned long u = s;
  if (u >= 3600) snprintf(buf, sizeof(buf), "%luh %02lum", u / 3600, (u % 3600) / 60);
  else           snprintf(buf, sizeof(buf), "%lu:%02lu", u / 60, u % 60);
  return String(buf);
}

void syncTime() {
  if (strlen(WIFI_SSID) == 0) return;
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  unsigned long t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 8000) delay(200);
  if (WiFi.status() == WL_CONNECTED) {
    configTime(0, 0, "pool.ntp.org");
    t0 = millis();
    while (time(nullptr) < 1700000000 && millis() - t0 < 8000) delay(200);
    timeSynced = time(nullptr) > 1700000000;
  }
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
}

// Snake
const int SN_CELL = 12;
const int SN_X = 72;                   
const int SN_BASE = 70;

const int8_t SN_FLAT[][2]  = {{0,0},{1,0},{2,0},{3,0},{4,0},{5,0},{6,0},{7,0}};
const int8_t SN_HUMP1[][2] = {{1,0},{2,0},{3,0},{3,-1},{4,-1},{5,-1},{5,0},{6,0},{7,0}};
const int8_t SN_HUMP2[][2] = {{2,0},{3,0},{3,-1},{3,-2},{4,-2},{5,-2},{5,-1},{5,0},{6,0},{7,0}};

void drawSnakeFrame(const int8_t cells[][2], int n, bool awake) {
  for (int i = 0; i < n; i++) {
    int x = SN_X + cells[i][0] * SN_CELL;
    int y = SN_BASE + cells[i][1] * SN_CELL;
    bool head = (i == n - 1);
    fb.fillRect(x + 1, y + 1, SN_CELL - 2, SN_CELL - 2, head ? C_SNAKE_H : C_SNAKE);
    if (head) {
      if (awake) {
        fb.fillRect(x + 3, y + 3, 2, 3, C_PAGE);
        fb.fillRect(x + 7, y + 3, 2, 3, C_PAGE);
      } else {
        fb.fillRect(x + 2, y + 5, 3, 1, C_PAGE);
        fb.fillRect(x + 7, y + 5, 3, 1, C_PAGE);
      }
    }
  }
}

// flat -> small hump -> big arch -> small hump
void drawSnakeAwake(int t) {
  switch ((t / 3) % 4) {
    case 0:  drawSnakeFrame(SN_FLAT, 8, true);   break;
    case 1:  drawSnakeFrame(SN_HUMP1, 9, true);  break;
    case 2:  drawSnakeFrame(SN_HUMP2, 10, true); break;
    default: drawSnakeFrame(SN_HUMP1, 9, true);  break;
  }
}

const char* const Z_GLYPH[5] = { "#####", "...#.", "..#..", ".#...", "#####" };

void drawZ(int x, int y, int s, uint16_t col) {
  for (int r = 0; r < 5; r++)
    for (int c = 0; c < 5; c++)
      if (Z_GLYPH[r][c] == '#') fb.fillRect(x + c * s, y + r * s, s, s, col);
}

// three Zs float from the snake's head
void drawZzz(int x, int y, int t) {
  for (int k = 0; k < 3; k++) {
    int p = (t + k * 8) % 24;
    int s = 1 + p / 8;
    uint16_t col = p < 16 ? 0xCF3A : (p < 20 ? 0x8DD5 : 0x4AAD);
    drawZ(x + p * 2, y - (p * 3) / 2, s, col);
  }
}

void drawSnakeAsleep(int t) {
  drawSnakeFrame(SN_FLAT, 8, false);
  drawZzz(SN_X + 7 * SN_CELL + 8, SN_BASE - 6, t);
}

void lineC(const String& txt, int y, int size, uint16_t col) {
  fb.setTextSize(size);
  fb.setTextColor(col);
  fb.setTextDatum(TC_DATUM);
  fb.drawString(txt, 120, y);
  fb.setTextDatum(TL_DATUM);
}

void line(const String& txt, int y, int size, uint16_t col) {
  fb.setTextSize(size);
  fb.setTextColor(col);
  fb.drawString(txt, 16, y);
}

void screenSleeping(int t) {
  fb.fillSprite(C_NIGHT);
  lineC("Bookworm is asleep", 8, 2, C_PAGE);
  drawSnakeAsleep(t);
  lineC("streak " + String(streak) + " day" + (streak == 1 ? "" : "s"), 118, 1, C_DUST);
}

void screenWaking() {
  fb.fillSprite(C_BG);
  line("Welcome back!", 8, 2, C_INK);
  if (daysAway >= 2) line(String(daysAway) + " days since your last read", 40, 1, C_INK);
  line("Day " + String(streak + (lastReadDay == today() ? 0 : 1)) + " of reading", 58, 1, C_INK);
}

void screenReading(int t) {
  uint32_t secs = (millis() - sessionStart) / 1000;
  uint32_t total = todaySeconds + secs;
  fb.fillSprite(C_BG);
  lineC(fmtTime(secs), 6, 3, C_INK);
  drawSnakeAwake(t);
  lineC("today " + fmtTime(total) + "  /  goal " + String(DAILY_GOAL_S / 60) + " min", 104, 1, C_INK);
  if (!goalCelebrated && total >= DAILY_GOAL_S) { goalCelebrated = true; goalAt = millis(); }
  if (goalAt && millis() - goalAt < GOAL_MSG_MS) lineC("Daily goal reached!", 118, 1, C_GOLD);
  else if (lightNow < TOO_DIM_LEVEL) lineC("Too dark to read!", 118, 1, C_RED);
}

void screenSummary() {
  fb.fillSprite(C_BG);
  line("Nice reading!", 8, 2, C_INK);
  line("this session " + fmtTime(lastSessionS), 40, 1, C_INK);
  line("today        " + fmtTime(todaySeconds), 56, 1, C_INK);
  line("streak       " + String(streak) + " day" + (streak == 1 ? "" : "s"), 72, 1, C_INK);
  line("this book    " + fmtTime(bookSeconds), 88, 1, C_INK);
}

void screenFinished() {
  fb.fillSprite(C_BG);
  line("Book finished!", 8, 2, C_GOLD);
  line("time on this book " + fmtTime(finishedBookS), 40, 1, C_INK);
  line("books finished    " + String(booksDone), 56, 1, C_INK);
  line("Book timer reset. On to the next one!", 88, 1, C_INK);
}

void screenStats() {
  fb.fillSprite(C_BG);
  line("Bookworm stats", 8, 2, C_INK);
  line("streak    " + String(streak) + " day" + (streak == 1 ? "" : "s"), 34, 1, C_INK);
  line("today     " + fmtTime(todaySeconds), 48, 1, C_INK);
  line("this book " + fmtTime(bookSeconds), 62, 1, C_INK);
  line("sessions  " + String(sessions) + "   books done " + String(booksDone), 76, 1, C_INK);
  line("light " + String(lightNow) + "  (open " + String(OPEN_ABOVE) + "+, closed <" + String(CLOSE_BELOW) + ")", 98, 1, C_INK);
  line(timeSynced ? "clock: synced" : "clock: offline", 112, 1, C_INK);
}

void enter(State s) {
  state = s;
  stateStart = millis();
  setBacklight(s == SLEEPING ? 25 : 255);
  if (s == WAKING) {
    uint32_t d = today();
    daysAway = (lastReadDay != 0 && d > lastReadDay) ? d - lastReadDay : 0;
  }
  if (s == READING) {
    sessionStart = millis();
    rollDay();
    goalCelebrated = todaySeconds >= DAILY_GOAL_S;
    goalAt = 0;
  }
}

void updateLight() {
  lightNow = readLight();
  bool raw = lightNow >= (isLightRaw ? CLOSE_BELOW : OPEN_ABOVE);
  if (raw != isLightRaw) { isLightRaw = raw; rawChangedAt = millis(); }
  if (isLight != isLightRaw && millis() - rawChangedAt > STABLE_MS) isLight = isLightRaw;
}

void finishBook() {
  if (state == READING) {
    uint32_t secs = (millis() - sessionStart) / 1000;
    finishSession(secs);
  }
  finishedBookS = bookSeconds;
  booksDone++;
  bookSeconds = 0;
  saveStats();
  Serial.printf("Book finished: %lu s, %lu books total\n", (unsigned long)finishedBookS, (unsigned long)booksDone);
  enter(FINISHED);
}

// ---------------- buttons ----------------
// Returns 0 nothing, 1 short press (on release), 2 long press
int readBtn(Btn& b) {
  bool d = digitalRead(b.pin) == LOW;
  int ev = 0;
  if (d && !b.down) { b.at = millis(); b.fired = false; }
  if (d && !b.fired && millis() - b.at >= HOLD_MS) { b.fired = true; ev = 2; }
  if (!d && b.down && !b.fired) ev = 1;
  b.down = d;
  return ev;
}

void drawHoldBar() {
  unsigned long now = millis();
  if (bL.down && bR.down) {
    unsigned long held = now - max(bL.at, bR.at);
    fb.fillRect(0, 129, 240, 6, C_DUST);
    fb.fillRect(0, 129, min(240UL, held * 240 / RESET_MS), 6, C_RED);
    fb.setTextDatum(TC_DATUM); fb.setTextSize(1); fb.setTextColor(C_RED, C_PAGE);
    fb.drawString(" keep holding to RESET everything ", 120, 116);
    fb.setTextDatum(TL_DATUM);
  } else if (bL.down && !bL.fired && now - bL.at > 250) {
    unsigned long held = now - bL.at;
    fb.fillRect(0, 129, 240, 6, C_DUST);
    fb.fillRect(0, 129, min(240UL, held * 240 / HOLD_MS), 6, C_GOLD);
  }
}

void setup() {
  Serial.begin(115200);
  pinMode(BTN_LEFT, INPUT_PULLUP);
  pinMode(BTN_RIGHT, INPUT);              // GPIO35 has an external pull-up on the T-Display
  analogReadResolution(12);
  analogSetPinAttenuation(LIGHT_PIN, ADC_11db);
  setCpuFrequencyMhz(CPU_MHZ);

  // woken by the timer and the book is still closed: go straight back to sleep
  esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
  if (cause == ESP_SLEEP_WAKEUP_TIMER && readLight() < OPEN_ABOVE) deepNap(false);
  gpio_hold_dis((gpio_num_t)BACKLIGHT_PIN);

  tft.init();
  tft.setRotation(ROTATION);
  initBacklight();
  setBacklight(255);
  fb.createSprite(240, 135);

  loadStats();

  tft.fillScreen(C_BG); tft.setTextColor(C_INK); tft.drawString("Bookworm is waking up...", 10, 10, 2);
  syncTime();
  rollDay();

  updateLight();
  isLight = isLightRaw;
  if (cause == ESP_SLEEP_WAKEUP_EXT0) enter(STATS);
  else enter(isLight ? WAKING : SLEEPING);
}

void loop() {
  static unsigned long lastFrame = 0;
  static bool resetDone = false;

  updateLight();

  int lb = readBtn(bL);
  int rb = readBtn(bR);
  if (bL.down && bR.down) {
    bL.fired = bR.fired = true;
    lb = rb = 0;
    if (!resetDone && millis() - max(bL.at, bR.at) >= RESET_MS) {
      resetDone = true;
      resetStats();
      Serial.println("Stats reset");
      enter(STATS);
    }
  } else {
    if (!bL.down && !bR.down) resetDone = false;
    if (lb == 1) enter(state == STATS ? SLEEPING : STATS);
    if (lb == 2) finishBook();
    if (rb == 1 || rb == 2) enter(STATS);
  }

  unsigned long inState = millis() - stateStart;
  switch (state) {
    case SLEEPING:
      if (isLight) { enter(WAKING); break; }
      if (inState > NAP_AFTER_MS && !bL.down && !bR.down) deepNap(true);
      break;
    case WAKING:
      if (!isLight) enter(SLEEPING);
      else if (inState > WAKE_MS) enter(READING);
      break;
    case READING:
      if (!isLight) {
        lastSessionS = (millis() - sessionStart) / 1000;
        finishSession(lastSessionS);
        enter(lastSessionS >= MIN_SESSION_S ? SUMMARY : SLEEPING);
      }
      break;
    case SUMMARY:
      if (inState > SUMMARY_MS) enter(isLight ? READING : SLEEPING);
      break;
    case STATS:
      if (inState > STATS_MS) enter(isLight ? READING : SLEEPING);
      break;
    case FINISHED:
      if (inState > FINISHED_MS) enter(isLight ? READING : SLEEPING);
      break;
  }

  static int t = 0;
  if (millis() - lastFrame > 125) {
    lastFrame = millis();
    t++;
    switch (state) {
      case SLEEPING: screenSleeping(t); break;
      case WAKING:   screenWaking();   break;
      case READING:  screenReading(t); break;
      case SUMMARY:  screenSummary();  break;
      case STATS:    screenStats();    break;
      case FINISHED: screenFinished(); break;
    }
    if (SHOW_LIGHT) {
      fb.setTextDatum(BL_DATUM); fb.setTextSize(1); fb.setTextColor(C_DUST);
      fb.drawString(String(lightNow), 3, 126);
      fb.setTextDatum(TL_DATUM);
    }
    drawHoldBar();
    fb.pushSprite(0, 0);
  }

  static unsigned long lastLog = 0;
  if (millis() - lastLog > 1000) {
    lastLog = millis();
    Serial.printf("light=%d  book %s  state=%d\n", lightNow, isLight ? "OPEN" : "closed", state);
  }
}