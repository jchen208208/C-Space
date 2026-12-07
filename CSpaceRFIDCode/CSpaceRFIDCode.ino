// =====================================================================
//  Workout tracker with RFID login – Arduino UNO Q (STM32 MCU side)
//
//  Wiring (matches pin chart):
//    D2..D7   LCD RS, E, DB4, DB5, DB6, DB7   (LCD VDD + backlight on 5V)
//    D9       RC522 RST
//    D10      RC522 SDA (SS)
//    D11..13  RC522 MOSI / MISO / SCK          (RC522 VCC on 3.3V only!)
//    A0       Rep potentiometer wiper          (pot ends on 3.3V and GND)
//    A2       Button 1  OK / NEXT              (other leg to GND)
//    A1       Button 2  BACK                   (other leg to GND)
//    A4 / A5  OLED 2 SDA / SCL  (progress)     (software I2C)
//    SDA/SCL header next to AREF: OLED 1 (target reps, hardware I2C)
//
//  Libraries (Library Manager): U8g2, MFRC522 (by GithubCommunity),
//  LiquidCrystal, Arduino_RouterBridge (for Monitor output on UNO Q).
//
//  How it works (two-tap flow, one set per tap-pair):
//    1. "Scan your card" – tap an RFID card/tag. The patient's plan is loaded
//       from the website and the station shows the NEXT set to do (preview):
//       exercise name and target reps/minutes. No input yet.
//         - Press B1 (OK) (or wait 30 s) to go back to idle, then go do the set.
//    2. Come back and tap the SAME card again (within 10 minutes). Other
//       patients can tap their own cards in between: each card keeps its own
//       open set. Now the station lets you enter what you did for that one set. Strength: turn
//       the knob to the reps done. Cardio: minutes. Mobility: done/skipped.
//         - Press B1 to save that set. If you leave the knob and B1 alone for
//           30 s it idles without saving.
//    3. "Saving..." until the website confirms. Then "Saved", or "Save failed"
//       with B1 = retry, B2 = discard. Tap again (twice) for the next set.
//
//    A card tapped more than 10 minutes after its preview starts a fresh
//    preview. Press B1 on the scan screen to start as a guest (not saved).
// =====================================================================

#include <Arduino.h>
#include <Wire.h>
#include <SPI.h>
// Set USE_OLED to 0 to build without the two OLED screens (and without the U8g2 library).
#define USE_OLED 1
#if USE_OLED
#include <U8g2lib.h>
#endif
#include <LiquidCrystal.h>
#include "MFRC522.h"   // bundled in the sketch folder (App Lab picker does not offer it)
#include <Arduino_RouterBridge.h>   // UNO Q: Monitor = USB / App Lab console

// ---------- Pins ----------
const uint8_t PIN_POT   = A0;
const uint8_t PIN_B1    = A2;   // OK / next  (swapped to match the physical buttons)
const uint8_t PIN_B2    = A1;   // back
const uint8_t PIN_RC_SS = 10;
const uint8_t PIN_RC_RST = 9;

// ---------- Screens & RFID ----------
LiquidCrystal lcd(2, 3, 4, 5, 6, 7);
#if USE_OLED
U8G2_SSD1306_128X64_NONAME_1_HW_I2C oled1(U8G2_R0, U8X8_PIN_NONE);                 // target reps (header SDA/SCL)
U8G2_SSD1306_128X64_NONAME_1_SW_I2C oled2(U8G2_R0, /*clock=*/A5, /*data=*/A4, U8X8_PIN_NONE); // progress (A4/A5)
#endif
MFRC522 rfid(PIN_RC_SS, PIN_RC_RST);

// ---------- Exercises (edit these) ----------
// The normal plan comes from the website: after a card tap, python/main.py fetches the
// patient's plan from the server and sends it here (load_plan). The DEFAULT_* lists below
// are only used for guests and as an offline fallback (USERS[]) if the server doesn't answer.
const int MAX_STEPS = 16;             // most steps (one per set) a plan can have; same as python/main.py
const int DEFAULT_EX = 4;
const char* defaultName[DEFAULT_EX] = {"Chest press", "Squat", "Row", "Shoulder press"};
const int defaultTarget[DEFAULT_EX] = {10, 12, 10, 8};
const int MAX_REPS = 30;        // knob range for strength: 0..MAX_REPS reps over the full turn
const int MAX_MINUTES = 40;     // knob range for cardio: 0..MAX_MINUTES minutes
const unsigned long PLAN_WAIT_MS = 4000;   // how long to wait for the server before falling back
const unsigned long SAVE_WAIT_MS = 8000;   // how long to wait for the server to confirm a save
const unsigned long PREVIEW_IDLE_MS = 30000;   // preview screen: idle out after 30 s with no press
const unsigned long INPUT_IDLE_MS   = 30000;   // input screen: idle out after 30 s with no press
const unsigned long PAIR_WINDOW_MS  = 600000UL; // a 2nd tap of the same card within 10 min = input tap

// ---------- Offline fallback users ----------
// Only used if the server can't be reached. Cards normally live in the website.
// Workouts from these sessions are NOT saved (they aren't tied to the patient's real plan).
struct User {
  uint8_t uidLen;               // 4 for most cards/fobs, 7 for some tags
  uint8_t uid[7];
  const char* name;             // max 13 chars so "Hi <name>" fits the LCD
  int target[DEFAULT_EX];
};

const User USERS[] = {
  { 4, {0xDE, 0xAD, 0xBE, 0xEF}, "Andre", {10, 12, 10, 8} },
  { 4, {0x12, 0x34, 0x56, 0x78}, "Guest2", {8, 10, 8, 6} },};
const int NUM_USERS = sizeof(USERS) / sizeof(USERS[0]);

// ---------- Session data ----------
// One "step" per set: a strength exercise with 2 sets is 2 steps.
int numSteps = DEFAULT_EX;
char exName[MAX_STEPS][17];     // max 16 chars
char exKind[MAX_STEPS];         // 's' strength (reps), 'c' cardio (minutes), 'm' mobility (done/skipped)
int dosageId[MAX_STEPS];        // the exercise's ID on the website (0 = not from the website)
int setNo[MAX_STEPS];           // set number the website logs this step as
int setIdx[MAX_STEPS];          // shown as "Set setIdx/setsOf"
int setsOf[MAX_STEPS];
int target[MAX_STEPS];          // prescribed reps / minutes (1 for mobility)
int actual[MAX_STEPS];          // what was done: reps, minutes, or 1 = done / 0 = skipped
char userName[16] = "Guest";
char lastUid[22] = "";          // "DE AD BE EF" style text
int pendingUser = -1;           // offline fallback match for the card being loaded
bool noPlan = false;            // card is registered but the patient has no exercises yet
bool allDone = false;           // every exercise in the patient's plan is already logged today
bool fromServer = false;        // plan came from the website, so the workout can be saved

// Two-tap flow. Each tap-pair handles ONE set: the next one due (idx into the arrays).
// loadPlan fills the arrays with the plan; the station then works on step `idx` only.
bool inputTap = false;          // this tap is the 2nd of a pair (enter reps) vs the 1st (preview)

// Open pairs: cards that have seen their set (1st tap) and not logged it yet. One per card, so
// patients can take turns: card 1 previews, card 2 previews, card 1's next tap still logs card 1's
// set. A pair closes when its set is saved or dropped, or after PAIR_WINDOW_MS.
const int MAX_PAIRS = 16;
struct Pair { char uid[22]; unsigned long since; };   // uid "" = free slot; since = 1st tap millis()
Pair pairs[MAX_PAIRS];
long setSeconds = -1;           // how long this set took: 1st tap (preview) to 2nd tap (log), in
                                // seconds; sent with the save. -1 = unknown (guest, offline)

enum SaveResult { SAVE_OK, SAVE_GUEST, SAVE_OFFLINE };
SaveResult saveResult = SAVE_OK;
char saveError[22] = "";        // reason shown on "Save failed"

// ---------- Buttons ----------
const unsigned long DEBOUNCE_MS = 30;
struct Btn { uint8_t pin; bool stable; bool lastRead; unsigned long t; };
Btn b1 = {PIN_B1, HIGH, HIGH, 0};
Btn b2 = {PIN_B2, HIGH, HIGH, 0};

// Returns true once per press (debounced, INPUT_PULLUP so pressed = LOW)
bool pressed(Btn &b) {
  bool r = digitalRead(b.pin);
  unsigned long now = millis();
  if (r != b.lastRead) { b.lastRead = r; b.t = now; }
  if (now - b.t > DEBOUNCE_MS && r != b.stable) {
    b.stable = r;
    if (r == LOW) return true;
  }
  return false;
}

// ---------- State ----------
enum State { S_SCAN, S_LOADING, S_UNKNOWN, S_PREVIEW, S_INPUT, S_SAVING, S_SAVE_FAILED, S_DONE };
State state = S_SCAN;
int idx = 0;                    // the one step (set) this tap-pair is working on
bool dirty = true;
unsigned long unknownSince = 0;
unsigned long loadingSince = 0;
unsigned long savingSince = 0;
unsigned long previewSince = 0;
unsigned long inputSince = 0;
const unsigned long UNKNOWN_SHOW_MS = 4000;

// ---------- Small helpers ----------
int clampInt(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

// ---------- Open pairs (see `pairs`) ----------
// The open pair for this card, or -1. Pairs older than PAIR_WINDOW_MS are closed on the way.
int findPair(const char* uid, unsigned long now) {
  int found = -1;
  for (int i = 0; i < MAX_PAIRS; i++) {
    if (!pairs[i].uid[0]) continue;
    if (now - pairs[i].since > PAIR_WINDOW_MS) { pairs[i].uid[0] = '\0'; continue; }
    if (strcmp(pairs[i].uid, uid) == 0) found = i;
  }
  return found;
}

// 1st tap: open a pair for this card (in a free slot, or the oldest one if all are in use).
void openPair(const char* uid, unsigned long now) {
  if (!uid[0]) return;
  int slot = findPair(uid, now);
  for (int i = 0; slot < 0 && i < MAX_PAIRS; i++) if (!pairs[i].uid[0]) slot = i;
  if (slot < 0) {                       // all in use: reuse the oldest
    slot = 0;
    for (int i = 1; i < MAX_PAIRS; i++)
      if (now - pairs[i].since > now - pairs[slot].since) slot = i;
  }
  strncpy(pairs[slot].uid, uid, sizeof(pairs[slot].uid) - 1);
  pairs[slot].uid[sizeof(pairs[slot].uid) - 1] = '\0';
  pairs[slot].since = now;
}

// This card's set is logged / dropped / not needed: its next tap is a fresh preview.
void closePair(const char* uid) {
  if (!uid[0]) return;
  for (int i = 0; i < MAX_PAIRS; i++) if (strcmp(pairs[i].uid, uid) == 0) pairs[i].uid[0] = '\0';
}

// Seconds as "m:ss" (95 -> "1:35"), or "-" if unknown. out needs room for 8 chars.
void fmtDuration(long s, char* out) {
  if (s < 0) { strcpy(out, "-"); return; }
  unsigned int minutes = (unsigned int)(s / 60) % 100;   // pairs last 10 min, so this never wraps
  unsigned int secs = (unsigned int)(s % 60);
  snprintf(out, 8, "%u:%02u", minutes, secs);
}

int maxForKind(char kind) {
  if (kind == 's') return MAX_REPS;
  if (kind == 'c') return MAX_MINUTES;
  return 1;                     // mobility: 0 = skipped, 1 = done
}

// n-th field (from 0) of a text split on sep; "" if there is no such field
String fieldAt(const String &s, char sep, int n) {
  int start = 0;
  for (int k = 0; k < n; k++) {
    start = s.indexOf(sep, start);
    if (start < 0) return "";
    start++;
  }
  int end = s.indexOf(sep, start);
  return end < 0 ? s.substring(start) : s.substring(start, end);
}

int countFields(const String &s, char sep) {
  int n = 1;
  for (unsigned int i = 0; i < s.length(); i++) if (s.charAt(i) == sep) n++;
  return n;
}

// ---------- Potentiometer ----------
// "Pick-up" behaviour: when you arrive on a step, the knob does nothing
// until you actually turn it, so the old value isn't overwritten by
// wherever the knob happened to be.
const int ADC_MAX = 1023;       // 10-bit (set in setup)
const int PICKUP_MARGIN = 40;   // how far the knob must move to "grab" the value
const int TOGGLE_MARGIN = 250;  // mobility: a turn this big switches done <-> skipped
int potBase = 0;
bool potLive = false;
unsigned long lastPotRead = 0;

// Pot auto-calibration.
// The pot often doesn't swing the pin across the full 0..1023 ADC range (e.g. it's powered
// from 3.3V, or it's a cheaper pot), so the top of the dial would read the ceiling early and
// the value would stick at the max before the knob is fully turned. Instead of assuming a
// fixed 0..1023, we learn the pot's real end-to-end range and spread the reps across THAT.
// potLo/potHi start as a narrow guess and widen to the true endpoints as the knob is turned.
const int POT_MARGIN = 15;      // ignore a sliver at each physical end (dead zone / noise)
const int POT_MIN_SPAN = 200;   // never map across less than this, so early readings aren't jumpy
int potLo = 400;                // seeded mid-ish; shrinks down as a low reading is seen
int potHi = 600;                // seeded mid-ish; grows up as a high reading is seen

int readPot() {
  long sum = 0;
  for (int i = 0; i < 8; i++) sum += analogRead(PIN_POT);
  return (int)(sum / 8);
}

// Widen the learned range to include this reading (minus a small end margin).
void calibratePot(int raw) {
  if (raw - POT_MARGIN < potLo) potLo = raw - POT_MARGIN;
  if (raw + POT_MARGIN > potHi) potHi = raw + POT_MARGIN;
}

// Raw reading -> 0..maxV, spread across the pot's learned travel, with hysteresis so the
// number doesn't flicker between neighbours.
int potToValue(int raw, int current, int maxV) {
  calibratePot(raw);
  int lo = potLo, hi = potHi;
  if (hi - lo < POT_MIN_SPAN) hi = lo + POT_MIN_SPAN;   // guard against a tiny early span
  // Position along the learned range, 0..1
  float frac = (float)(raw - lo) / (float)(hi - lo);
  if (frac < 0) frac = 0;
  if (frac > 1) frac = 1;
  const float step = 1.0f / (maxV + 1);                // each value owns this slice of the range
  float centre = (current + 0.5f) * step;
  if (fabs(frac - centre) < step * 0.65f) return current;   // stay put (hysteresis)
  int v = (int)(frac / step);
  return clampInt(v, 0, maxV);
}

void armPot() {
  potBase = readPot();
  calibratePot(potBase);   // fold the resting position into the learned range
  potLive = false;
}

// One-time calibration at boot: ask the user to turn the knob fully both ways so we capture
// its true min and max reading. The rep count is then spread evenly across that real travel.
// Called from setup() (so it may use the LCD, which is already started).
void calibratePotStartup() {
  lcd.clear();
  lcd.print("Turn knob fully");
  lcd.setCursor(0, 1);
  lcd.print("both ways...");
  Monitor.println("Calibrating pot: turn the knob fully both ways.");

  int lo = ADC_MAX, hi = 0;
  unsigned long start = millis();
  while (millis() - start < 4000) {        // sample for 4 seconds
    int raw = readPot();
    if (raw < lo) lo = raw;
    if (raw > hi) hi = raw;
    delay(5);
  }

  if (hi - lo >= POT_MIN_SPAN) {           // got a real sweep: use it
    potLo = lo + POT_MARGIN;
    potHi = hi - POT_MARGIN;
    if (potHi - potLo < POT_MIN_SPAN) { potLo = lo; potHi = hi; }  // sweep was modest; keep raw ends
  } else {                                 // barely moved: fall back to a sensible default range
    potLo = 10;
    potHi = ADC_MAX - 10;
  }
  Monitor.print("Pot range learned: ");
  Monitor.print(potLo); Monitor.print(" .. "); Monitor.println(potHi);
}

// ---------- Session control ----------
// The built-in exercises (guests / offline fallback). These are never saved.
// In the two-tap flow one tap-pair handles a single set, so we load just the
// first default exercise as step 0.
void loadDefaults(const int* targets) {
  numSteps = 1;
  strncpy(exName[0], defaultName[0], 16); exName[0][16] = '\0';
  exKind[0] = 's';
  dosageId[0] = 0;
  setNo[0] = 1; setIdx[0] = 1; setsOf[0] = 1;
  target[0] = clampInt(targets[0], 0, MAX_REPS);
  actual[0] = 0;
  fromServer = false;
}

// Start the input screen for the one set we're working on (step `idx`).
void startInput() {
  state = S_INPUT;
  inputSince = millis();
  armPot();
}

// Guest / offline-fallback session. `input` = this is the 2nd tap of the pair.
void startSession(const char* name, const int* targets, bool input) {
  strncpy(userName, name, sizeof(userName) - 1);
  userName[sizeof(userName) - 1] = '\0';
  loadDefaults(targets);
  idx = 0;
  if (input) {
    startInput();
  } else {
    state = S_PREVIEW; previewSince = millis();
  }
  dirty = true;
  Monitor.print("Session started for ");
  Monitor.println(name);
}

// Called from the Linux side (python/main.py) after a card tap.
//   "UNKNOWN"                card isn't registered on the website
//   "NOPLAN;name"            registered, but no exercises assigned yet
//   "ALLDONE;name"           every exercise is already logged today
//   "OK;name;exercise|kind|dosageId|firstSet|sets|target;..."
//        kind: s = strength (target reps), c = cardio (target minutes), m = mobility
//        Only exercises still due in the current round are sent; the station uses the first.
// Runs via provide_safe, i.e. from loop() context, so it can touch the session state.
String loadPlan(String msg) {
  if (state != S_LOADING) return "ignored";       // answer arrived late (fallback already ran)
  if (msg.startsWith("NOPLAN;") || msg.startsWith("ALLDONE;")) {
    bool done = msg.startsWith("ALLDONE;");
    strncpy(userName, msg.c_str() + (done ? 8 : 7), sizeof(userName) - 1);
    userName[sizeof(userName) - 1] = '\0';
    noPlan = !done;
    allDone = done;
    closePair(lastUid);                            // nothing to log, so no 2nd tap is pending
    state = S_UNKNOWN; unknownSince = millis(); dirty = true;
    return "ok";
  }
  if (!msg.startsWith("OK;")) {                    // "UNKNOWN" or garbled
    if (msg.startsWith("UNKNOWN")) closePair(lastUid);   // unregistered card: nothing to log
    state = S_UNKNOWN; unknownSince = millis(); dirty = true;
    return msg.startsWith("UNKNOWN") ? "ok" : "bad";
  }

  String name = fieldAt(msg, ';', 1);
  int items = countFields(msg, ';');
  int n = 0;
  bool anyValid = false;
  for (int k = 2; k < items && n < MAX_STEPS; k++) {
    String item = fieldAt(msg, ';', k);
    String ex = fieldAt(item, '|', 0);
    char kind = fieldAt(item, '|', 1).charAt(0);
    int id = fieldAt(item, '|', 2).toInt();
    int first = fieldAt(item, '|', 3).toInt();
    int sets = fieldAt(item, '|', 4).toInt();
    int tgt = fieldAt(item, '|', 5).toInt();
    if (ex.length() == 0 || id <= 0 || (kind != 's' && kind != 'c' && kind != 'm')) continue;
    if (first < 1) first = 1;
    if (sets < 1) sets = 1;
    anyValid = true;
    // Two-tap flow: one tap-pair = one set. python/main.py only sends the exercises still due
    // in the current round, so the first item holds the next set to do. A patient can do the
    // plan more than once a day: in a later round the set number keeps counting up (3, 4, ...
    // for a 2-set exercise) so earlier rounds aren't overwritten.
    strncpy(exName[0], ex.c_str(), 16); exName[0][16] = '\0';
    exKind[0] = kind;
    dosageId[0] = id;
    setNo[0] = first;             // the exact set number the server wants logged next
    setIdx[0] = (first - 1) % sets + 1;   // shown as "Set x/sets" (set 3 of a 2-set exercise = 1/2)
    setsOf[0] = sets;
    target[0] = clampInt(tgt, 0, maxForKind(kind));
    actual[0] = (kind == 'm') ? 1 : 0;             // mobility starts as "done"
    n = 1;
    break;                        // only the first exercise/set matters for this tap-pair
  }
  if (n == 0) {
    if (anyValid) {               // the plan has exercises, but they're all finished today
      strncpy(userName, name.c_str(), sizeof(userName) - 1);
      userName[sizeof(userName) - 1] = '\0';
      allDone = true;
    }
    closePair(lastUid);
    state = S_UNKNOWN; unknownSince = millis(); dirty = true;
    return anyValid ? "ok" : "empty";
  }
  strncpy(userName, name.c_str(), sizeof(userName) - 1);
  userName[sizeof(userName) - 1] = '\0';
  numSteps = 1;
  fromServer = true;
  idx = 0;
  if (inputTap) {
    startInput();                 // 2nd tap of the pair: go straight to entering reps
  } else {
    state = S_PREVIEW; previewSince = millis();   // 1st tap: show the set, no input yet
  }
  dirty = true;
  return "ok";
}

// Send the workout to the Linux side, which POSTs it and answers with save_result.
// One string: "UID;name;dosageId:set:value:seconds,..." (seconds = setSeconds, -1 = unknown)
void sendSave() {
  String msg = String(lastUid) + ";" + userName + ";";
  for (int i = 0; i < numSteps; i++) {
    if (i) msg += ",";
    msg += dosageId[i]; msg += ":"; msg += setNo[i]; msg += ":"; msg += actual[i];
    msg += ":"; msg += setSeconds;
  }
  state = S_SAVING;
  savingSince = millis();
  Bridge.notify("save_workout", msg);
}

// Called from the Linux side once the server answered: "OK" or "FAIL;reason".
String saveDone(String msg) {
  if (state != S_SAVING) return "ignored";         // too late: already timed out
  if (msg == "OK") {
    saveResult = SAVE_OK;
    state = S_DONE;
    Monitor.println("Workout saved.");
  } else {
    String reason = msg.startsWith("FAIL;") ? msg.substring(5) : msg;
    strncpy(saveError, reason.c_str(), sizeof(saveError) - 1);
    saveError[sizeof(saveError) - 1] = '\0';
    state = S_SAVE_FAILED;
    Monitor.print("Save failed: ");
    Monitor.println(saveError);
  }
  dirty = true;
  return "ok";
}

void goToScan() {
  state = S_SCAN;
  idx = 0;
  initReader();               // re-init reader (helps if it got stuck)
}

// Finish the preview: the patient has seen the set, go back to idle so they can do it.
// This card's open pair is kept, so its next tap enters input (other cards can tap in between).
void endPreview() {
  Monitor.println("Preview done - back to idle. Tap again to log this set.");
  goToScan();
}

// Save the one set the input screen is showing (B1 on S_INPUT).
void confirmInput() {
  printSummary();
  if (fromServer) { sendSave(); return; }
  // Guest or offline-fallback session: not tied to a plan on the website, so not saved
  saveResult = lastUid[0] ? SAVE_OFFLINE : SAVE_GUEST;
  state = S_DONE;
  Monitor.println("Not saved (guest / offline session).");
}

// ---------- RFID ----------
// Only the card's ID (UID) is read – no data blocks – so a read is ~10 ms.
unsigned long lastReaderInit = 0;
const unsigned long READER_REINIT_MS = 3000;   // cheap RC522 clones can "doze off"

void initReader() {
  rfid.PCD_Init();
  rfid.PCD_SetAntennaGain(rfid.RxGain_max);    // strongest antenna = longer range
  lastReaderInit = millis();
}

void uidToText(const MFRC522::Uid &u, char* out) {
  const char hex[] = "0123456789ABCDEF";
  int p = 0;
  for (byte i = 0; i < u.size && i < 7; i++) {
    if (i) out[p++] = ' ';
    out[p++] = hex[u.uidByte[i] >> 4];
    out[p++] = hex[u.uidByte[i] & 0x0F];
  }
  out[p] = '\0';
}

int findUser(const MFRC522::Uid &u) {
  for (int k = 0; k < NUM_USERS; k++) {
    if (USERS[k].uidLen != u.size) continue;
    bool match = true;
    for (byte i = 0; i < u.size; i++) {
      if (USERS[k].uid[i] != u.uidByte[i]) { match = false; break; }
    }
    if (match) return k;
  }
  return -1;
}

// Returns true if a card was read and handled
bool checkCard() {
  // Re-wake the reader every few seconds while waiting for a card
  if (millis() - lastReaderInit > READER_REINIT_MS) initReader();
  if (!rfid.PICC_IsNewCardPresent()) return false;
  if (!rfid.PICC_ReadCardSerial()) return false;

  uidToText(rfid.uid, lastUid);
  Monitor.print("Card UID: ");
  Monitor.println(lastUid);

  // Decide which tap this is: the 2nd tap of a pair (enter reps) if the SAME card was
  // previewed within the last 10 minutes; otherwise it's a 1st tap (preview).
  // Other cards may have tapped in between: each card has its own open pair.
  unsigned long now = millis();
  int pair = findPair(lastUid, now);
  inputTap = pair >= 0;
  if (inputTap) {
    setSeconds = (long)((now - pairs[pair].since) / 1000UL);   // set time: 1st tap -> this 2nd tap
    Monitor.print("Second tap within window - input mode. Set took ");
    Monitor.print(setSeconds);
    Monitor.println(" s.");
  } else {
    openPair(lastUid, now);     // remember this card so its next tap enters input
    setSeconds = -1;
    Monitor.println("First tap - preview mode.");
  }

  // Ask the Linux side to fetch this patient's plan from the server; it answers by calling
  // load_plan. If nothing arrives in PLAN_WAIT_MS, loop() falls back to USERS[].
  pendingUser = findUser(rfid.uid);
  noPlan = false;
  allDone = false;
  state = S_LOADING;
  loadingSince = millis();
  Bridge.notify("card_tap", String(lastUid));

  rfid.PICC_HaltA();
  rfid.PCD_StopCrypto1();
  return true;
}

// ---------- Drawing ----------
int targetsMet() {
  int n = 0;
  for (int i = 0; i < numSteps; i++) if (actual[i] >= target[i]) n++;
  return n;
}

void lcdSet(int i) {
  lcd.print("Set ");
  lcd.print(setIdx[i]);
  lcd.print("/");
  lcd.print(setsOf[i]);
}

// Second LCD line while entering a step (fits 16 chars)
void lcdStepLine(int i) {
  if (exKind[i] == 's') {
    lcdSet(i);
    if (potLive) { lcd.print(" Reps:"); lcd.print(actual[i]); }
    else lcd.print(" Use knob");
  } else if (exKind[i] == 'c') {
    lcd.print("Minutes: ");
    if (potLive) lcd.print(actual[i]);
    else lcd.print("knob");
  } else {
    lcd.print(actual[i] ? "Done. Knob=skip" : "Skipped Knob=do");
  }
}

// Second LCD line on the preview screen: shows the prescribed target for this set
void lcdPreviewLine(int i) {
  if (exKind[i] == 's') {
    lcdSet(i);
    lcd.print(" ");
    lcd.print(target[i]);
    lcd.print(" reps");
  } else if (exKind[i] == 'c') {
    lcd.print(target[i]);
    lcd.print(" min cardio");
  } else {
    lcd.print("Mobility: do it");
  }
}

void drawLCD() {
  lcd.clear();
  lcd.setCursor(0, 0);
  switch (state) {
    case S_SCAN:
      lcd.print("Scan your card");
      lcd.setCursor(0, 1);
      lcd.print("B1 = guest");
      break;
    case S_LOADING:
      lcd.print("Loading plan...");
      break;
    case S_UNKNOWN:
      lcd.print(allDone ? "All done today!" : noPlan ? "No plan yet for" : "Unknown card");
      lcd.setCursor(0, 1);
      lcd.print(allDone || noPlan ? userName : lastUid);
      break;
    case S_PREVIEW:
      lcd.print(exName[idx]);
      lcd.setCursor(0, 1);
      lcdPreviewLine(idx);
      break;
    case S_INPUT:
      lcd.print(exName[idx]);
      lcd.setCursor(0, 1);
      lcdStepLine(idx);
      break;
    case S_SAVING:
      lcd.print("Saving...");
      lcd.setCursor(0, 1);
      lcd.print(userName);
      break;
    case S_SAVE_FAILED:
      lcd.print("Save failed!");
      lcd.setCursor(0, 1);
      lcd.print("B1=retry B2=drop");
      break;
    case S_DONE:
      if (saveResult == SAVE_OK) { lcd.print("Saved, "); lcd.print(userName); }
      else if (saveResult == SAVE_GUEST) lcd.print("Guest: not saved");
      else lcd.print("Offline: unsaved");
      lcd.setCursor(0, 1);
      lcd.print("Scan/B1 = new");
      break;
  }
}

// OLED 1 is only drawn if it answered on the I2C bus at startup,
// so a missing/miswired screen can't freeze the whole sketch.
#if USE_OLED
bool oled1Ok = false;

bool i2cFound(uint8_t addr) {
  Wire.beginTransmission(addr);
  return Wire.endTransmission() == 0;
}

void drawOLED1() {
  if (!oled1Ok) return;
  char setTime[8];
  fmtDuration(setSeconds, setTime);
  oled1.firstPage();
  do {
    oled1.setFont(u8g2_font_7x13B_tr);
    switch (state) {
      case S_SCAN:
        oled1.drawStr(0, 14, "WELCOME");
        oled1.setFont(u8g2_font_6x10_tr);
        oled1.drawStr(0, 36, "Tap your card on");
        oled1.drawStr(0, 48, "the reader");
        break;
      case S_LOADING:
        oled1.drawStr(0, 30, "LOADING...");
        break;
      case S_UNKNOWN:
        if (allDone) {
          oled1.drawStr(0, 14, "ALL DONE");
          oled1.setFont(u8g2_font_6x10_tr);
          oled1.drawStr(0, 36, "Every set is logged");
          oled1.drawStr(0, 48, "for today. Nice!");
          break;
        }
        oled1.drawStr(0, 14, "UNKNOWN CARD");
        oled1.setFont(u8g2_font_6x10_tr);
        oled1.drawStr(0, 36, "Not registered.");
        oled1.drawStr(0, 48, "UID on main screen");
        break;
      case S_PREVIEW:
        oled1.drawStr(0, 14, "NEXT SET");
        if (exKind[idx] == 'm') {
          oled1.setFont(u8g2_font_6x10_tr);
          oled1.drawStr(0, 34, "Mobility - do it,");
          oled1.drawStr(0, 46, "then tap again");
          oled1.drawStr(0, 58, "to log it.");
        } else {
          oled1.setFont(u8g2_font_6x10_tr);
          oled1.drawStr(0, 30, exKind[idx] == 'c' ? "Target minutes:" : "Target reps:");
          oled1.setFont(u8g2_font_logisoso32_tn);
          oled1.setCursor(0, 64);
          oled1.print(target[idx]);
        }
        break;
      case S_INPUT:
        if (exKind[idx] == 'm') {
          oled1.drawStr(0, 14, "MOBILITY");
          oled1.setFont(u8g2_font_6x10_tr);
          oled1.drawStr(0, 36, "B1 = done.");
          oled1.drawStr(0, 48, "Turn knob = skip");
          if (setSeconds >= 0) { oled1.drawStr(0, 62, "Set time"); oled1.drawStr(54, 62, setTime); }
        } else {
          oled1.drawStr(0, 14, exKind[idx] == 'c' ? "TARGET MINUTES" : "TARGET REPS");
          oled1.setFont(u8g2_font_logisoso32_tn);
          oled1.setCursor(0, 58);
          oled1.print(target[idx]);
          if (setSeconds >= 0) {          // right-hand side: how long the set took
            oled1.setFont(u8g2_font_6x10_tr);
            oled1.drawStr(76, 36, "SET TIME");
            oled1.setFont(u8g2_font_7x13B_tr);
            oled1.drawStr(76, 54, setTime);
          }
        }
        break;
      case S_SAVING:
        oled1.drawStr(0, 30, "SAVING...");
        break;
      case S_SAVE_FAILED:
        oled1.drawStr(0, 14, "SAVE FAILED");
        oled1.setFont(u8g2_font_6x10_tr);
        oled1.drawStr(0, 32, saveError);
        oled1.drawStr(0, 48, "B1 retry  B2 drop");
        break;
      case S_DONE:
        oled1.drawStr(0, 30, saveResult == SAVE_OK ? "SAVED" : "NOT SAVED");
        oled1.setFont(u8g2_font_6x10_tr);
        oled1.drawStr(0, 50, saveResult == SAVE_OK ? userName
                             : saveResult == SAVE_GUEST ? "Guest session" : "Server was offline");
        if (saveResult == SAVE_OK && setSeconds >= 0) {
          oled1.drawStr(0, 62, "Set time");
          oled1.drawStr(54, 62, setTime);
        }
        break;
    }
  } while (oled1.nextPage());
}

void drawOLED2() {
  oled2.firstPage();
  do {
    oled2.setFont(u8g2_font_7x13B_tr);
    switch (state) {
      case S_SCAN:
        oled2.drawStr(0, 30, "READY");
        break;
      case S_LOADING:
        oled2.drawStr(0, 30, "PLEASE WAIT");
        break;
      case S_UNKNOWN:
        oled2.drawStr(0, 14, allDone ? "SEE YOU NEXT TIME" : "CARD UID");
        oled2.setFont(u8g2_font_6x10_tr);
        oled2.drawStr(0, 36, allDone ? userName : lastUid);
        break;
      case S_PREVIEW:
        oled2.drawStr(0, 14, "YOUR SET");
        oled2.setFont(u8g2_font_6x10_tr);
        oled2.drawStr(0, 34, exName[idx]);
        oled2.drawStr(0, 48, "Go do it, then");
        oled2.drawStr(0, 60, "tap your card again");
        break;
      case S_INPUT: {
        bool mob = exKind[idx] == 'm';
        oled2.drawStr(0, 14, mob ? "STATUS" : exKind[idx] == 'c' ? "MINUTES DONE" : "REPS DONE");
        if (mob) {
          oled2.drawStr(0, 44, actual[idx] ? "DONE" : "SKIP");
        } else {
          oled2.setFont(u8g2_font_logisoso32_tn);
          oled2.setCursor(0, 52);
          oled2.print(actual[idx]);
        }
        // progress bar
        oled2.drawFrame(66, 20, 60, 12);
        int tgt = target[idx] > 0 ? target[idx] : 1;
        int w = (int)((long)clampInt(actual[idx], 0, tgt) * 56 / tgt);
        if (w > 0) oled2.drawBox(68, 22, w, 8);
        oled2.setFont(u8g2_font_6x10_tr);
        oled2.setCursor(66, 46);
        oled2.print("Set ");
        oled2.print(setIdx[idx]);
        oled2.print("/");
        oled2.print(setsOf[idx]);
        oled2.setCursor(66, 60);
        oled2.print(mob ? "B1 = save" : actual[idx] >= target[idx] ? "Goal met" : "Keep going");
        break;
      }
      case S_SAVING:
      case S_SAVE_FAILED:
      case S_DONE:
        oled2.drawStr(0, 14, state == S_DONE ? "COMPLETE" : "SUMMARY");
        oled2.setFont(u8g2_font_6x10_tr);
        oled2.setCursor(0, 36);
        oled2.print(exName[idx]);
        oled2.setCursor(0, 50);
        oled2.print("User: ");
        oled2.print(userName);
        break;
    }
  } while (oled2.nextPage());
}
#else
void drawOLED1() {}
void drawOLED2() {}
#endif

void redrawAll() {
  drawLCD();
  drawOLED1();
  drawOLED2();
}

void printSummary() {
  Monitor.print("--- Workout summary: ");
  Monitor.print(userName);
  Monitor.println(" ---");
  for (int i = 0; i < numSteps; i++) {
    Monitor.print(exName[i]);
    Monitor.print(" set ");
    Monitor.print(setIdx[i]);
    Monitor.print(": ");
    Monitor.print(actual[i]);
    Monitor.print("/");
    Monitor.print(target[i]);
    Monitor.print("  set time ");
    Monitor.print(setSeconds);
    Monitor.println(" s");
  }
  Monitor.print("Goals met: ");
  Monitor.print(targetsMet());
  Monitor.print("/");
  Monitor.println(numSteps);
}

// ---------- Setup ----------
void setup() {
  pinMode(PIN_B1, INPUT_PULLUP);
  pinMode(PIN_B2, INPUT_PULLUP);
  analogReadResolution(10);     // 0..1023, pot powered from 3.3V

  // Show progress on the LCD so a hang during startup is visible
  lcd.begin(16, 2);
  lcd.print("Booting...");

  bool bridgeOk = Bridge.begin();
  lcd.setCursor(0, 1);
  lcd.print(bridgeOk ? "Bridge ok" : "Bridge FAILED");
  Monitor.begin();

#if USE_OLED
  Wire.begin();
  if (i2cFound(0x3C)) {
    oled1Ok = true;
  } else if (i2cFound(0x3D)) {
    oled1.setI2CAddress(0x3D * 2);
    oled1Ok = true;
  }
  if (oled1Ok) oled1.begin();
  else {
    Monitor.println("OLED 1 not found on header SDA/SCL - check wiring.");
    lcd.print("OLED1 not found");
    delay(2000);
  }
  oled2.begin();
#endif

  SPI.begin();
  initReader();
  delay(50);

  calibratePotStartup();         // learn the pot's real end-to-end travel

  loadDefaults(defaultTarget);   // fill the step arrays with something sensible
  bool bound = Bridge.provide_safe("load_plan", loadPlan);
  bool boundSave = Bridge.provide_safe("save_result", saveDone);
  if (!bound || !boundSave) {
    Monitor.println("Could not register load_plan/save_result - server link will not work.");
    lcd.clear();
    lcd.print(bound ? "save_result fail" : "load_plan failed");
    delay(2000);
  }

  Monitor.println("Workout tracker ready. Scan a card.");
  redrawAll();
}

// ---------- Loop ----------
void loop() {
  unsigned long now = millis();
  bool p1 = pressed(b1);
  bool p2 = pressed(b2);

  switch (state) {
    case S_SCAN:
      if (checkCard()) dirty = true;
      // Guest (no card): B1 starts a preview. There's no card to re-tap, so from the
      // guest preview B1 moves on to input (see S_PREVIEW below).
      else if (p1) { lastUid[0] = '\0'; inputTap = false; setSeconds = -1;   // other cards' pairs stay open
                     startSession("Guest", defaultTarget, false); }
      break;

    case S_LOADING:
      // load_plan() moves us on when the server answers; otherwise fall back after a timeout
      if (now - loadingSince > PLAN_WAIT_MS) {
        if (pendingUser >= 0) {
          Monitor.println("Server did not answer - using offline user list (will not be saved).");
          startSession(USERS[pendingUser].name, USERS[pendingUser].target, inputTap);
        } else {
          Monitor.println("Server did not answer and card not in offline list.");
          state = S_UNKNOWN; unknownSince = now;
        }
        dirty = true;
      }
      break;

    case S_UNKNOWN:
      if (checkCard()) dirty = true;                       // try another card
      else if (p1 || p2 || now - unknownSince > UNKNOWN_SHOW_MS) { goToScan(); dirty = true; }
      break;

    case S_PREVIEW:
      // 1st tap of the pair: show the set, then go back to idle (B1 or 30 s) so the patient
      // can do it and tap again to log. A guest has no card to re-tap, so B1 goes to input.
      if (checkCard()) { dirty = true; }
      else if (p1) {
        if (fromServer || lastUid[0]) { endPreview(); }    // real card: idle, re-tap to log
        else { startInput(); }                             // guest: straight to input
        dirty = true;
      } else if (now - previewSince > PREVIEW_IDLE_MS) {
        endPreview(); dirty = true;                        // 30 s with no press
      }
      break;

    case S_SAVING:
      // save_result() moves us on when the server answers; no answer at all counts as a failure
      if (now - savingSince > SAVE_WAIT_MS) {
        strncpy(saveError, "No answer", sizeof(saveError));
        state = S_SAVE_FAILED;
        Monitor.println("Save failed: no answer from the Linux side.");
        dirty = true;
      }
      break;

    case S_SAVE_FAILED:
      if (p1) { sendSave(); dirty = true; }                // retry (the server ignores duplicates)
      else if (p2) { Monitor.println("Workout discarded."); closePair(lastUid); goToScan(); dirty = true; }
      break;

    case S_DONE:
      if (checkCard()) dirty = true;                       // next person taps in
      else if (p1) { goToScan(); dirty = true; }
      break;

    case S_INPUT:
      if (now - lastPotRead >= 20) {
        lastPotRead = now;
        int raw = readPot();
        if (exKind[idx] == 'm') {
          // Mobility: done by default; a clear turn of the knob switches done <-> skipped
          if (abs(raw - potBase) > TOGGLE_MARGIN) { actual[idx] = actual[idx] ? 0 : 1; potBase = raw; dirty = true; inputSince = now; }
        } else {
          // Strength / cardio: the knob sets reps / minutes
          if (!potLive && abs(raw - potBase) > PICKUP_MARGIN) { potLive = true; dirty = true; inputSince = now; }
          if (potLive) {
            int r = potToValue(raw, actual[idx], maxForKind(exKind[idx]));
            if (r != actual[idx]) { actual[idx] = r; dirty = true; inputSince = now; }   // turning the knob keeps the screen alive
          }
        }
      }
      if (p1) {                                            // save this set
        closePair(lastUid);                                // pair is done; next tap is a fresh preview
        confirmInput();
        dirty = true;
      } else if (now - inputSince > INPUT_IDLE_MS) {       // 30 s without touching the knob or B1: idle, nothing saved
        Monitor.println("Input timed out - not saved.");
        closePair(lastUid);
        goToScan();
        dirty = true;
      }
      break;
  }

  if (dirty) {
    // Clear the flag BEFORE drawing: a plan arriving from the server can change the state while
    // we are mid-redraw (the LCD clear has a delay in it), and that must trigger another redraw.
    dirty = false;
    redrawAll();
  }
}
