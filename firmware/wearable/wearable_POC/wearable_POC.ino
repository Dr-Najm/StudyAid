/*
 * StudyAid POC Firmware v4
 * Hardware: M5StickC PLUS2 + Elechouse PN532 V3 (I2C on G32/G33)
 *
 * Button mapping:
 *   BtnA (front) : Cycle menu / cycle subjects / exit sleeping state
 *   BtnB (side)  : Confirm / Select / Enter screen
 *
 * Wiring:
 *   PN532 SDA -> G32
 *   PN532 SCL -> G33
 *   PN532 VCC -> 3.3V
 *   PN532 GND -> GND
 *   Set PN532 mode switch to I2C
 *
 * WiFi:
 *   SSID: StudyAid
 *   Password: studyaid123
 *   Dashboard: http://192.168.4.1
 *
 * Version history:
 *   v1 - initial POC
 *   v2 - revised state model, new UX, audio state feedback
 *   v3 - revised focus score, screen layout, sleeping exit via BtnA
 *   v4 - WiFi AP, web dashboard, session history storage
 */

#include <M5StickCPlus2.h>
#include <Wire.h>
#include <Adafruit_PN532.h>
#include <Preferences.h>
#include <WiFi.h>
#include <ESPAsyncWebServer.h>
#include <ArduinoJson.h>

// ─── Pin Definitions ───────────────────────────────────────────────────────
#define PN532_SDA  32
#define PN532_SCL  33
#define BUZZER_PIN 2

// ─── WiFi ──────────────────────────────────────────────────────────────────
#define WIFI_SSID     "StudyAid"
#define WIFI_PASSWORD "studyaid123"
#define WIFI_IP       "192.168.4.1"

AsyncWebServer server(80);

// ─── Timing Constants ──────────────────────────────────────────────────────
#define CALIBRATION_DURATION_MS  20000
#define DEEP_FOCUS_INTERVAL_MS   600000
#define WARNING_TRIGGER_MS       60000
#define SLEEPING_TRIGGER_MS      30000
#define QUICK_RECOVERY_MS        10000
#define STATE_SAMPLE_INTERVAL_MS 200
#define DISPLAY_REFRESH_MS       500
#define NOTIFICATION_DURATION_MS 2000

// ─── IMU Rolling Window ────────────────────────────────────────────────────
#define IMU_WINDOW_SIZE 15
float magWindow[IMU_WINDOW_SIZE]   = {0};
float pitchWindow[IMU_WINDOW_SIZE] = {0};
int   imuWindowIdx  = 0;
bool  imuWindowFull = false;

// ─── Subjects ──────────────────────────────────────────────────────────────
#define NUM_SUBJECTS 5
const char* subjects[NUM_SUBJECTS] = {
  "Mathematics", "Physics", "Chemistry", "Biology", "English"
};

// ─── IMU States ────────────────────────────────────────────────────────────
enum IMUState {
  STATE_ACTIVE, STATE_READING, STATE_WARNING, STATE_SLEEPING
};
const char* stateNames[]  = { "Active", "Reading", "Warning!", "Sleeping!" };
const char* stateColors[] = { "#4CAF50", "#00BCD4", "#FF9800", "#F44336" };
const uint16_t lcdStateColors[] = { GREEN, CYAN, ORANGE, RED };

// ─── App Screens ───────────────────────────────────────────────────────────
enum AppScreen {
  SCREEN_HOME, SCREEN_START_SESSION, SCREEN_REGISTER_TAG, SCREEN_CALIBRATE
};

// ─── NFC Tag Registry ──────────────────────────────────────────────────────
#define MAX_TAGS 10
struct NFCTag {
  uint8_t uid[7];
  uint8_t uidLen;
  uint8_t subjectIndex;
  bool    registered;
};

// ─── State Timeline (RAM, current session only) ────────────────────────────
#define MAX_TIMELINE_ENTRIES 200
struct TimelineEntry {
  unsigned long timestamp; // ms from session start
  uint8_t       state;
};
TimelineEntry timeline[MAX_TIMELINE_ENTRIES];
int           timelineCount = 0;

void addTimelineEntry(IMUState s) {
  if (!sessionActive) return;
  if (timelineCount >= MAX_TIMELINE_ENTRIES) {
    // Shift left to make room
    memmove(timeline, timeline + 1,
            (MAX_TIMELINE_ENTRIES - 1) * sizeof(TimelineEntry));
    timelineCount = MAX_TIMELINE_ENTRIES - 1;
  }
  timeline[timelineCount].timestamp = millis() - sessionStartTime;
  timeline[timelineCount].state     = (uint8_t)s;
  timelineCount++;
}

// ─── Distraction Log (RAM, current session only) ───────────────────────────
#define MAX_DISTRACTION_LOG 50
struct DistractionEntry {
  unsigned long timestamp;
  uint8_t       type;       // 0=Warning, 1=Sleeping
  int           scoreImpact;
};
DistractionEntry distractionLog[MAX_DISTRACTION_LOG];
int              distractionLogCount = 0;

void addDistractionEntry(uint8_t type, int impact) {
  if (distractionLogCount >= MAX_DISTRACTION_LOG) return;
  distractionLog[distractionLogCount].timestamp   = millis() - sessionStartTime;
  distractionLog[distractionLogCount].type        = type;
  distractionLog[distractionLogCount].scoreImpact = impact;
  distractionLogCount++;
}

// ─── Session History (NVS) ─────────────────────────────────────────────────
#define MAX_HISTORY 20
struct SessionRecord {
  uint32_t timestamp;    // unix-ish (ms since boot, good enough for POC)
  uint8_t  subjectIndex;
  uint32_t durationMs;
  int16_t  focusScore;
  uint8_t  warningCount;
  uint8_t  sleepingCount;
  int8_t   recoveryBonus;
  int8_t   streakBonus;
  int8_t   durationBonus;
};
SessionRecord sessionHistory[MAX_HISTORY];
int           historyCount = 0;

void loadHistoryFromNVS(Preferences& p) {
  historyCount = p.getInt("histCount", 0);
  historyCount = constrain(historyCount, 0, MAX_HISTORY);
  for (int i = 0; i < historyCount; i++) {
    char key[16];
    sprintf(key, "sess%d", i);
    p.getBytes(key, &sessionHistory[i], sizeof(SessionRecord));
  }
  Serial.printf("[HIST] Loaded %d sessions\n", historyCount);
}

void saveHistoryToNVS(Preferences& p) {
  p.putInt("histCount", historyCount);
  for (int i = 0; i < historyCount; i++) {
    char key[16];
    sprintf(key, "sess%d", i);
    p.putBytes(key, &sessionHistory[i], sizeof(SessionRecord));
  }
  Serial.printf("[HIST] Saved %d sessions\n", historyCount);
}

void appendSessionToHistory(Preferences& p, SessionRecord& rec) {
  if (historyCount < MAX_HISTORY) {
    sessionHistory[historyCount++] = rec;
  } else {
    // Rolling: shift left, append at end
    memmove(sessionHistory, sessionHistory + 1,
            (MAX_HISTORY - 1) * sizeof(SessionRecord));
    sessionHistory[MAX_HISTORY - 1] = rec;
  }
  saveHistoryToNVS(p);
}

// ─── Global State ──────────────────────────────────────────────────────────
Adafruit_PN532 nfc(PN532_SDA, PN532_SCL);
Preferences    prefs;

AppScreen currentScreen    = SCREEN_HOME;
int       homeMenuIdx      = 0;
int       subjectSelectIdx = 0;

bool          sessionActive      = false;
int           currentSubject     = -1;
unsigned long sessionStartTime   = 0;

int           focusScore         = 100;
int           warningCount       = 0;
int           sleepingCount      = 0;
int           recoveryBonus      = 0;
int           streakBonus        = 0;
int           durationBonus      = 0;
int           streakBonusEarned  = 0;
int           distractionCount   = 0;

unsigned long streakStartTime    = 0;
unsigned long lastMovementTime   = 0;
unsigned long warningStartTime   = 0;
bool          inWarning          = false;
unsigned long lastSleepingBuzz   = 0;
bool          flashState         = false;

IMUState      currentState       = STATE_READING;
IMUState      lastState          = STATE_READING;
float calMagnitudeThresholdHigh  = 0.3f;
float calMagnitudeThresholdLow   = 0.08f;
float calPitchThreshold          = 15.0f;
bool  calibrated                 = false;

unsigned long lastStateSample    = 0;
unsigned long lastDisplayRefresh = 0;

char          notificationMsg[32] = "";
unsigned long notificationStart   = 0;
bool          notificationActive  = false;

NFCTag tagRegistry[MAX_TAGS];
int    tagCount = 0;

// ─── Helpers ───────────────────────────────────────────────────────────────
void showNotification(const char* msg) {
  strncpy(notificationMsg, msg, sizeof(notificationMsg) - 1);
  notificationStart  = millis();
  notificationActive = true;
  Serial.printf("[NOTIFY] %s\n", msg);
}

String formatTime(unsigned long ms) {
  unsigned long secs = ms / 1000;
  unsigned long mins = secs / 60;
  unsigned long hrs  = mins / 60;
  secs = secs % 60; mins = mins % 60;
  char buf[12];
  if (hrs > 0) sprintf(buf, "%02lu:%02lu:%02lu", hrs, mins, secs);
  else         sprintf(buf, "%02lu:%02lu", mins, secs);
  return String(buf);
}

// ─── Focus Score ───────────────────────────────────────────────────────────
void recalcFocusScore() {
  if (!sessionActive) return;
  unsigned long sessionMs = millis() - sessionStartTime;
  durationBonus = min((int)(sessionMs / 600000), 20);
  streakBonus   = streakBonusEarned * 5;
  focusScore    = 100
    - (warningCount  * 3)
    - (sleepingCount * 8)
    + recoveryBonus
    + streakBonus
    + durationBonus;
  focusScore = constrain(focusScore, 0, 120);
}

// ─── Buzzer ────────────────────────────────────────────────────────────────
void beep(int freq, int durationMs) {
  ledcAttach(BUZZER_PIN, freq, 8);
  ledcWrite(BUZZER_PIN, 128);
  delay(durationMs);
  ledcWrite(BUZZER_PIN, 0);
  ledcDetach(BUZZER_PIN);
}
void buzz_nfcScanned()    { beep(1200, 80); }
void buzz_tagRegistered() { beep(1000,100); delay(60); beep(1300,150); }
void buzz_sessionStart()  { beep(800,120); delay(60); beep(1000,120); delay(60); beep(1200,180); }
void buzz_sessionEnd()    { beep(1200,120); delay(60); beep(1000,120); delay(60); beep(800,180); }
void buzz_calibration()   { beep(800,120); delay(60); beep(1000,120); delay(60); beep(1200,180); }
void buzz_warning()       { beep(600,200); delay(100); beep(800,200); delay(100); beep(1000,200); }
void buzz_sleeping()      { beep(400,500); delay(200); beep(400,500); }
void buzz_recovery()      { beep(800,120); delay(60); beep(1000,120); delay(60); beep(1200,180); }
void buzz_streakBonus()   { beep(1000,100); delay(60); beep(1200,100); delay(60); beep(1400,200); }
void buzz_error()         { beep(400,400); }

// ─── Display ───────────────────────────────────────────────────────────────
void clearDisplay() {
  M5.Lcd.fillScreen(BLACK);
  M5.Lcd.setTextColor(WHITE, BLACK);
}

void drawHeader(const char* title, uint16_t color = DARKGREY) {
  M5.Lcd.fillRect(0, 0, 240, 20, color);
  M5.Lcd.setTextColor(BLACK, color);
  M5.Lcd.setTextSize(1);
  M5.Lcd.setCursor(4, 6);
  M5.Lcd.print(title);
  M5.Lcd.setTextColor(WHITE, BLACK);
}

void drawFooter(const char* left, const char* right) {
  M5.Lcd.fillRect(0, 118, 240, 16, DARKGREY);
  M5.Lcd.setTextColor(WHITE, DARKGREY);
  M5.Lcd.setTextSize(1);
  M5.Lcd.setCursor(2, 121);
  M5.Lcd.print(left);
  M5.Lcd.setCursor(240 - strlen(right)*6 - 2, 121);
  M5.Lcd.print(right);
  M5.Lcd.setTextColor(WHITE, BLACK);
}

void drawProgressBar(int x, int y, int w, int h, float pct, uint16_t fillColor) {
  M5.Lcd.drawRect(x, y, w, h, DARKGREY);
  int filled = constrain((int)(pct * (w-2)), 0, w-2);
  if (filled > 0) M5.Lcd.fillRect(x+1, y+1, filled, h-2, fillColor);
  if (filled < w-2) M5.Lcd.fillRect(x+1+filled, y+1, w-2-filled, h-2, BLACK);
}

// ─── IMU ───────────────────────────────────────────────────────────────────
float getRawMag() {
  float ax, ay, az;
  M5.Imu.getAccel(&ax, &ay, &az);
  return abs(sqrt(ax*ax + ay*ay + az*az) - 1.0f);
}

float getRawPitch() {
  float ax, ay, az;
  M5.Imu.getAccel(&ax, &ay, &az);
  return atan2(ay, az) * 180.0 / PI;
}

void updateIMUWindow() {
  magWindow[imuWindowIdx]   = getRawMag();
  pitchWindow[imuWindowIdx] = getRawPitch();
  imuWindowIdx = (imuWindowIdx + 1) % IMU_WINDOW_SIZE;
  if (imuWindowIdx == 0) imuWindowFull = true;
}

float getSmoothedMag() {
  int count = imuWindowFull ? IMU_WINDOW_SIZE : max(imuWindowIdx, 1);
  float peak = 0, sum = 0;
  for (int i = 0; i < count; i++) {
    if (magWindow[i] > peak) peak = magWindow[i];
    sum += magWindow[i];
  }
  return (peak * 0.6f) + ((sum / count) * 0.4f);
}

float getSmoothedPitch() {
  int count = imuWindowFull ? IMU_WINDOW_SIZE : max(imuWindowIdx, 1);
  float sum = 0;
  for (int i = 0; i < count; i++) sum += pitchWindow[i];
  return sum / count;
}

IMUState detectRawState() {
  return (getSmoothedMag() > calMagnitudeThresholdHigh)
    ? STATE_ACTIVE : STATE_READING;
}

// ─── Recovery ──────────────────────────────────────────────────────────────
void handleRecovery() {
  bool quickRecovery = inWarning &&
    (millis() - warningStartTime) <= QUICK_RECOVERY_MS;
  inWarning        = false;
  warningStartTime = 0;
  lastMovementTime = millis();
  streakStartTime  = millis();

  if (currentState == STATE_WARNING || currentState == STATE_SLEEPING) {
    buzz_recovery();
    addTimelineEntry(STATE_READING);
    currentState = STATE_READING;
    Serial.println("[STATE] Recovered");
    if (quickRecovery) {
      recoveryBonus += 2;
      recalcFocusScore();
      showNotification("+2 Recovery Bonus!");
    }
  }
}

// ─── State Machine ─────────────────────────────────────────────────────────
void updateIMUState() {
  updateIMUWindow();
  float mag    = getSmoothedMag();
  bool  moving = (mag > calMagnitudeThresholdHigh);

  static unsigned long lastMagLog = 0;
  if (millis() - lastMagLog >= 2000) {
    lastMagLog = millis();
    Serial.printf("[IMU] mag=%.3f state=%s\n", mag, stateNames[currentState]);
  }

  if (moving) {
    lastMovementTime = millis();
    if (inWarning || currentState == STATE_WARNING ||
        currentState == STATE_SLEEPING) {
      handleRecovery();
      return;
    }
  }

  IMUState newState;
  unsigned long noMovementMs = millis() - lastMovementTime;

  if (noMovementMs >= WARNING_TRIGGER_MS) {
    if (!inWarning) {
      inWarning        = true;
      warningStartTime = millis();
    }
    newState = (millis() - warningStartTime >= SLEEPING_TRIGGER_MS)
      ? STATE_SLEEPING : STATE_WARNING;
  } else {
    inWarning = false;
    newState  = detectRawState();
  }

  if (newState != currentState) {
    Serial.printf("[STATE] %s -> %s\n", stateNames[currentState], stateNames[newState]);
    lastState    = currentState;
    currentState = newState;
    addTimelineEntry(newState);

    if (newState == STATE_WARNING) {
      warningCount++;
      distractionCount++;
      streakStartTime = millis();
      buzz_warning();
      addDistractionEntry(0, -3);
      recalcFocusScore();
    } else if (newState == STATE_SLEEPING) {
      sleepingCount++;
      distractionCount++;
      streakStartTime  = millis();
      lastSleepingBuzz = millis();
      buzz_sleeping();
      addDistractionEntry(1, -8);
      recalcFocusScore();
    }
  }

  // Streak check
  if (currentState == STATE_ACTIVE || currentState == STATE_READING) {
    if (millis() - streakStartTime >= DEEP_FOCUS_INTERVAL_MS) {
      streakBonusEarned++;
      streakStartTime = millis();
      recalcFocusScore();
      buzz_streakBonus();
      showNotification("+5 Focus Streak!");
    }
  }

  recalcFocusScore();
}

// ─── NFC ───────────────────────────────────────────────────────────────────
bool uidMatch(uint8_t* a, uint8_t lenA, uint8_t* b, uint8_t lenB) {
  if (lenA != lenB) return false;
  for (int i = 0; i < lenA; i++) if (a[i] != b[i]) return false;
  return true;
}

int findTag(uint8_t* uid, uint8_t uidLen) {
  for (int i = 0; i < tagCount; i++)
    if (tagRegistry[i].registered &&
        uidMatch(uid, uidLen, tagRegistry[i].uid, tagRegistry[i].uidLen))
      return i;
  return -1;
}

void saveTagsToNVS() {
  prefs.putInt("tagCount", tagCount);
  for (int i = 0; i < tagCount; i++) {
    char key[16]; sprintf(key, "tag%d", i);
    prefs.putBytes(key, &tagRegistry[i], sizeof(NFCTag));
  }
}

void loadTagsFromNVS() {
  tagCount = prefs.getInt("tagCount", 0);
  for (int i = 0; i < tagCount; i++) {
    char key[16]; sprintf(key, "tag%d", i);
    prefs.getBytes(key, &tagRegistry[i], sizeof(NFCTag));
  }
  Serial.printf("[NFC] Loaded %d tags\n", tagCount);
}

bool scanNFC(uint8_t* uid, uint8_t* uidLen, int timeoutMs = 200) {
  uint8_t len = 0;
  bool found = nfc.readPassiveTargetID(PN532_MIFARE_ISO14443A, uid, &len, timeoutMs);
  *uidLen = len;
  return found;
}

void handleNFCDuringSession() {
  uint8_t uid[7]; uint8_t uidLen = 0;
  if (!scanNFC(uid, &uidLen, 100)) return;
  buzz_nfcScanned();
  int tagIdx = findTag(uid, uidLen);
  if (tagIdx < 0) return;
  int newSubject = tagRegistry[tagIdx].subjectIndex;
  if (newSubject != currentSubject) {
    currentSubject = newSubject;
    showNotification("Subject changed!");
  }
}

void checkNFCForSessionStart() {
  if (sessionActive || currentScreen != SCREEN_START_SESSION) return;
  uint8_t uid[7]; uint8_t uidLen = 0;
  if (!scanNFC(uid, &uidLen, 100)) return;
  buzz_nfcScanned();
  int tagIdx = findTag(uid, uidLen);
  if (tagIdx >= 0) {
    void startSession(int);
    startSession(tagRegistry[tagIdx].subjectIndex);
    currentScreen = SCREEN_HOME;
    homeMenuIdx   = 0;
  }
}

// ─── Register Tag ──────────────────────────────────────────────────────────
void registerTagFlow(int subjectIndex) {
  if (tagCount >= MAX_TAGS) {
    clearDisplay(); drawHeader("Register Tag", RED);
    M5.Lcd.setCursor(0,30); M5.Lcd.println("Registry full!");
    buzz_error(); delay(2000); return;
  }
  clearDisplay(); drawHeader("Register Tag", NAVY);
  M5.Lcd.setTextSize(1); M5.Lcd.setCursor(0,26);
  M5.Lcd.printf("Subject: %s\n\n", subjects[subjectIndex]);
  M5.Lcd.println("Tap NFC tag...\n(5 seconds)");

  uint8_t uid[7]; uint8_t uidLen = 0;
  if (scanNFC(uid, &uidLen, 5000)) {
    buzz_nfcScanned();
    int existing = findTag(uid, uidLen);
    if (existing >= 0) {
      clearDisplay(); drawHeader("Already Registered", ORANGE);
      M5.Lcd.setCursor(0,30);
      M5.Lcd.printf("Belongs to:\n%s", subjects[tagRegistry[existing].subjectIndex]);
      buzz_error(); delay(2000); return;
    }
    memcpy(tagRegistry[tagCount].uid, uid, uidLen);
    tagRegistry[tagCount].uidLen       = uidLen;
    tagRegistry[tagCount].subjectIndex = subjectIndex;
    tagRegistry[tagCount].registered   = true;
    tagCount++;
    saveTagsToNVS();
    buzz_tagRegistered();
    clearDisplay(); drawHeader("Tag Registered!", GREEN);
    M5.Lcd.setTextSize(1); M5.Lcd.setCursor(0,26);
    M5.Lcd.printf("Subject: %s\nTags: %d\n", subjects[subjectIndex], tagCount);
    delay(2500);
  } else {
    clearDisplay(); drawHeader("No Tag Detected", RED);
    M5.Lcd.setCursor(0,40); M5.Lcd.println("Try again.");
    buzz_error(); delay(1500);
  }
}

// ─── Calibration ───────────────────────────────────────────────────────────
void runCalibration() {
  buzz_calibration();
  clearDisplay(); drawHeader("Calibrating...", NAVY);
  M5.Lcd.setTextSize(1); M5.Lcd.setCursor(0,26);
  M5.Lcd.println("Move naturally 20s.\nWrite, read, gesture.");

  unsigned long start = millis();
  float maxMag = 0, sumMag = 0; int samples = 0;
  while (millis() - start < CALIBRATION_DURATION_MS) {
    float mag = getRawMag();
    if (mag > maxMag) maxMag = mag;
    sumMag += mag; samples++;
    int remaining = (CALIBRATION_DURATION_MS - (millis()-start)) / 1000;
    M5.Lcd.fillRect(80,100,80,16,BLACK);
    M5.Lcd.setTextSize(2); M5.Lcd.setCursor(90,100);
    M5.Lcd.printf("%ds", remaining);
    delay(250); M5.update();
  }

  float avgMag = sumMag / samples;
  calMagnitudeThresholdHigh = constrain(avgMag * 0.7f, 0.15f, 1.5f);
  calMagnitudeThresholdLow  = constrain(avgMag * 0.2f, 0.05f, 0.3f);
  calibrated = true;
  prefs.putFloat("cal_high", calMagnitudeThresholdHigh);
  prefs.putFloat("cal_low",  calMagnitudeThresholdLow);
  prefs.putBool("calibrated", true);
  buzz_calibration();

  clearDisplay(); drawHeader("Calibration Done", GREEN);
  M5.Lcd.setCursor(0,30);
  M5.Lcd.printf("High: %.3f\nLow:  %.3f\n", calMagnitudeThresholdHigh, calMagnitudeThresholdLow);
  delay(2000);
}

// ─── Session ───────────────────────────────────────────────────────────────
void startSession(int subjectIndex) {
  sessionActive     = true;
  currentSubject    = subjectIndex;
  sessionStartTime  = millis();
  streakStartTime   = millis();
  lastMovementTime  = millis();
  focusScore        = 100;
  warningCount      = 0; sleepingCount  = 0;
  recoveryBonus     = 0; streakBonus    = 0;
  durationBonus     = 0; streakBonusEarned = 0;
  distractionCount  = 0;
  currentState      = STATE_READING;
  lastState         = STATE_READING;
  inWarning         = false;
  warningStartTime  = 0;
  lastSleepingBuzz  = 0;
  timelineCount     = 0;
  distractionLogCount = 0;
  addTimelineEntry(STATE_READING);
  buzz_sessionStart();
  Serial.printf("[SESSION] Started: %s\n", subjects[subjectIndex]);
}

void endSession() {
  if (!sessionActive) return;
  recalcFocusScore();
  unsigned long elapsed = millis() - sessionStartTime;
  buzz_sessionEnd();

  // Save to history
  SessionRecord rec;
  rec.timestamp    = (uint32_t)(millis() / 1000);
  rec.subjectIndex = currentSubject;
  rec.durationMs   = (uint32_t)elapsed;
  rec.focusScore   = (int16_t)focusScore;
  rec.warningCount = (uint8_t)warningCount;
  rec.sleepingCount= (uint8_t)sleepingCount;
  rec.recoveryBonus= (int8_t)recoveryBonus;
  rec.streakBonus  = (int8_t)streakBonus;
  rec.durationBonus= (int8_t)durationBonus;
  appendSessionToHistory(prefs, rec);

  Serial.println("[SESSION] ===== SUMMARY =====");
  Serial.printf("Subject: %s | Duration: %s | Score: %d\n",
    subjects[currentSubject], formatTime(elapsed).c_str(), focusScore);
  Serial.println("[SESSION] ====================");

  // Show summary on device
  clearDisplay(); drawHeader("Session Complete", NAVY);
  M5.Lcd.setTextSize(1); M5.Lcd.setCursor(0,22);
  M5.Lcd.printf("Subject:  %s\n", subjects[currentSubject]);
  M5.Lcd.printf("Duration: %s\n\n", formatTime(elapsed).c_str());
  M5.Lcd.setTextSize(3); M5.Lcd.setTextColor(GREEN, BLACK);
  M5.Lcd.printf(" %d\n", focusScore);
  M5.Lcd.setTextSize(1); M5.Lcd.setTextColor(WHITE, BLACK);
  M5.Lcd.printf("Warn:-%d  Sleep:-%d\n", warningCount*3, sleepingCount*8);
  M5.Lcd.printf("Streak:+%d  Dur:+%d\n", streakBonus, durationBonus);
  if (recoveryBonus > 0) {
    M5.Lcd.setTextColor(YELLOW, BLACK);
    M5.Lcd.printf("Recovery: +%d\n", recoveryBonus);
    M5.Lcd.setTextColor(WHITE, BLACK);
  }
  delay(4000);

  sessionActive      = false;
  currentSubject     = -1;
  currentScreen      = SCREEN_HOME;
  homeMenuIdx        = 0;
  notificationActive = false;
}

// ─── Web Server JSON Endpoints ─────────────────────────────────────────────
void setupWebServer() {
  // Serve dashboard HTML
  server.on("/", HTTP_GET, [](AsyncWebServerRequest* req) {
    req->send(200, "text/html", getDashboardHTML());
  });

  // Live session data
  server.on("/data", HTTP_GET, [](AsyncWebServerRequest* req) {
    StaticJsonDocument<2048> doc;
    doc["sessionActive"] = sessionActive;
    doc["state"]         = stateNames[currentState];
    doc["stateColor"]    = stateColors[currentState];
    doc["focusScore"]    = focusScore;
    doc["distractionCount"] = distractionCount;
    doc["warningCount"]  = warningCount;
    doc["sleepingCount"] = sleepingCount;
    doc["recoveryBonus"] = recoveryBonus;
    doc["streakBonus"]   = streakBonus;
    doc["durationBonus"] = durationBonus;
    doc["streakBonusEarned"] = streakBonusEarned;

    if (sessionActive) {
      unsigned long elapsed = millis() - sessionStartTime;
      unsigned long streakMs = millis() - streakStartTime;
      doc["subject"]     = subjects[currentSubject];
      doc["elapsedMs"]   = elapsed;
      doc["elapsedStr"]  = formatTime(elapsed);
      doc["streakPct"]   = min((float)streakMs / DEEP_FOCUS_INTERVAL_MS, 1.0f);
      doc["warningSecsLeft"] = inWarning
        ? max(0, (int)((SLEEPING_TRIGGER_MS - (millis() - warningStartTime)) / 1000))
        : -1;
    }

    // Timeline
    JsonArray tl = doc.createNestedArray("timeline");
    for (int i = 0; i < timelineCount; i++) {
      JsonObject e = tl.createNestedObject();
      e["t"] = timeline[i].timestamp;
      e["s"] = timeline[i].state;
    }

    // Distraction log
    JsonArray dl = doc.createNestedArray("distractions");
    for (int i = 0; i < distractionLogCount; i++) {
      JsonObject e = dl.createNestedObject();
      e["t"]      = distractionLog[i].timestamp;
      e["type"]   = distractionLog[i].type;
      e["impact"] = distractionLog[i].scoreImpact;
    }

    String out;
    serializeJson(doc, out);
    req->send(200, "application/json", out);
  });

  // Session history
  server.on("/history", HTTP_GET, [](AsyncWebServerRequest* req) {
    StaticJsonDocument<4096> doc;
    JsonArray arr = doc.createNestedArray("sessions");
    for (int i = 0; i < historyCount; i++) {
      JsonObject s = arr.createNestedObject();
      s["subject"]      = subjects[sessionHistory[i].subjectIndex];
      s["durationMs"]   = sessionHistory[i].durationMs;
      s["durationStr"]  = formatTime(sessionHistory[i].durationMs);
      s["focusScore"]   = sessionHistory[i].focusScore;
      s["warningCount"] = sessionHistory[i].warningCount;
      s["sleepingCount"]= sessionHistory[i].sleepingCount;
      s["recoveryBonus"]= sessionHistory[i].recoveryBonus;
      s["streakBonus"]  = sessionHistory[i].streakBonus;
      s["durationBonus"]= sessionHistory[i].durationBonus;
      s["index"]        = i;
    }
    String out;
    serializeJson(doc, out);
    req->send(200, "application/json", out);
  });

  server.begin();
  Serial.println("[WIFI] Web server started");
}

// ─── Dashboard HTML ────────────────────────────────────────────────────────
String getDashboardHTML() {
  return R"rawhtml(
<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1.0">
<title>StudyAid Dashboard</title>
<style>
  * { box-sizing: border-box; margin: 0; padding: 0; }
  body { font-family: -apple-system, BlinkMacSystemFont, 'Segoe UI', sans-serif;
         background: #f5f5f5; color: #333; }
  .header { background: #fff; border-bottom: 2px solid #e0e0e0; padding: 16px 24px;
            display: flex; align-items: center; justify-content: space-between; }
  .header h1 { font-size: 22px; font-weight: 700; color: #1a1a1a; }
  .header .state-badge { padding: 6px 16px; border-radius: 20px; font-size: 13px;
                         font-weight: 600; color: #fff; }
  .tabs { display: flex; background: #fff; border-bottom: 1px solid #e0e0e0; }
  .tab { padding: 12px 24px; cursor: pointer; font-size: 14px; font-weight: 500;
         color: #666; border-bottom: 3px solid transparent; transition: all 0.2s; }
  .tab.active { color: #1976D2; border-bottom-color: #1976D2; }
  .page { display: none; padding: 20px; max-width: 900px; margin: 0 auto; }
  .page.active { display: block; }
  .cards { display: grid; grid-template-columns: repeat(3, 1fr); gap: 16px;
           margin-bottom: 20px; }
  .card { background: #fff; border-radius: 12px; padding: 20px;
          box-shadow: 0 1px 4px rgba(0,0,0,0.08); }
  .card .label { font-size: 12px; color: #888; text-transform: uppercase;
                 letter-spacing: 0.5px; margin-bottom: 8px; }
  .card .value { font-size: 36px; font-weight: 700; line-height: 1; }
  .card .sub { font-size: 12px; color: #aaa; margin-top: 4px; }
  .score-green  { color: #4CAF50; }
  .score-yellow { color: #FF9800; }
  .score-red    { color: #F44336; }
  .section { background: #fff; border-radius: 12px; padding: 20px;
             box-shadow: 0 1px 4px rgba(0,0,0,0.08); margin-bottom: 20px; }
  .section h3 { font-size: 14px; font-weight: 600; color: #555;
                text-transform: uppercase; letter-spacing: 0.5px; margin-bottom: 16px; }
  .score-bar { display: flex; height: 28px; border-radius: 6px; overflow: hidden;
               margin-bottom: 8px; }
  .score-bar div { display: flex; align-items: center; justify-content: center;
                   font-size: 11px; font-weight: 600; color: #fff;
                   transition: width 0.5s; min-width: 0; overflow: hidden; }
  .bar-base     { background: #4CAF50; }
  .bar-warn     { background: #FF9800; }
  .bar-sleep    { background: #F44336; }
  .bar-recovery { background: #2196F3; }
  .bar-streak   { background: #9C27B0; }
  .bar-duration { background: #00BCD4; }
  .score-legend { display: flex; flex-wrap: wrap; gap: 10px; margin-top: 8px; }
  .legend-item { display: flex; align-items: center; gap: 5px;
                 font-size: 12px; color: #666; }
  .legend-dot { width: 10px; height: 10px; border-radius: 50%; }
  .timeline-wrap { overflow-x: auto; }
  .timeline-canvas { width: 100%; height: 60px; border-radius: 6px;
                     display: block; background: #f9f9f9; }
  .streak-bar-wrap { margin: 8px 0; }
  .streak-track { background: #e0e0e0; border-radius: 4px; height: 10px; overflow: hidden; }
  .streak-fill  { background: #9C27B0; height: 100%; border-radius: 4px;
                  transition: width 0.5s; }
  .streak-label { font-size: 12px; color: #888; margin-top: 4px; }
  table { width: 100%; border-collapse: collapse; font-size: 13px; }
  th { text-align: left; padding: 10px 12px; font-size: 12px; color: #888;
       text-transform: uppercase; letter-spacing: 0.5px;
       border-bottom: 2px solid #f0f0f0; }
  td { padding: 10px 12px; border-bottom: 1px solid #f5f5f5; }
  tr:hover td { background: #fafafa; }
  .badge { display: inline-block; padding: 2px 8px; border-radius: 10px;
           font-size: 11px; font-weight: 600; }
  .badge-warn    { background: #FFF3E0; color: #E65100; }
  .badge-sleep   { background: #FFEBEE; color: #B71C1C; }
  .no-session { text-align: center; padding: 40px; color: #aaa; }
  .no-session .icon { font-size: 48px; margin-bottom: 12px; }
  .chart-wrap { position: relative; height: 200px; }
  canvas.chart { width: 100% !important; height: 200px !important; }
  .refresh-dot { width: 8px; height: 8px; border-radius: 50%;
                 background: #4CAF50; display: inline-block; margin-right: 6px;
                 animation: pulse 2s infinite; }
  @keyframes pulse { 0%,100%{opacity:1} 50%{opacity:0.3} }
  @media(max-width:600px){
    .cards{grid-template-columns:1fr 1fr;}
    .card .value{font-size:28px;}
  }
</style>
</head>
<body>

<div class="header">
  <div>
    <h1>📚 StudyAid</h1>
    <div style="font-size:12px;color:#aaa;margin-top:2px;">
      <span class="refresh-dot"></span>Live Dashboard
    </div>
  </div>
  <div id="stateBadge" class="state-badge" style="background:#9E9E9E">--</div>
</div>

<div class="tabs">
  <div class="tab active" onclick="switchTab('live')">Live Session</div>
  <div class="tab" onclick="switchTab('history')">Session History</div>
</div>

<!-- LIVE PAGE -->
<div id="pageLive" class="page active">
  <div id="noSession" class="section no-session" style="display:none">
    <div class="icon">⏸️</div>
    <div>No active session</div>
    <div style="font-size:13px;margin-top:4px;color:#bbb">Start a session on the device</div>
  </div>

  <div id="sessionContent">
    <div class="cards">
      <div class="card">
        <div class="label">Focus Score</div>
        <div class="value" id="focusScore">--</div>
        <div class="sub" id="scoreChange"></div>
      </div>
      <div class="card">
        <div class="label">Session Time</div>
        <div class="value" style="font-size:28px" id="sessionTime">--</div>
        <div class="sub" id="subjectName"></div>
      </div>
      <div class="card">
        <div class="label">Distractions</div>
        <div class="value" id="distrCount">--</div>
        <div class="sub" id="distrBreakdown"></div>
      </div>
    </div>

    <div class="section">
      <h3>Score Breakdown</h3>
      <div class="score-bar" id="scoreBar"></div>
      <div class="score-legend">
        <div class="legend-item"><div class="legend-dot" style="background:#4CAF50"></div>Base</div>
        <div class="legend-item"><div class="legend-dot" style="background:#FF9800"></div>Warning</div>
        <div class="legend-item"><div class="legend-dot" style="background:#F44336"></div>Sleeping</div>
        <div class="legend-item"><div class="legend-dot" style="background:#2196F3"></div>Recovery</div>
        <div class="legend-item"><div class="legend-dot" style="background:#9C27B0"></div>Streak</div>
        <div class="legend-item"><div class="legend-dot" style="background:#00BCD4"></div>Duration</div>
      </div>
    </div>

    <div class="section">
      <h3>Focus Streak — Next +5 Bonus</h3>
      <div class="streak-bar-wrap">
        <div class="streak-track"><div class="streak-fill" id="streakFill" style="width:0%"></div></div>
        <div class="streak-label" id="streakLabel">Streak progress</div>
      </div>
    </div>

    <div class="section">
      <h3>State Timeline</h3>
      <div class="timeline-wrap">
        <canvas class="timeline-canvas" id="timelineCanvas"></canvas>
      </div>
      <div class="score-legend" style="margin-top:10px">
        <div class="legend-item"><div class="legend-dot" style="background:#4CAF50"></div>Active</div>
        <div class="legend-item"><div class="legend-dot" style="background:#00BCD4"></div>Reading</div>
        <div class="legend-item"><div class="legend-dot" style="background:#FF9800"></div>Warning</div>
        <div class="legend-item"><div class="legend-dot" style="background:#F44336"></div>Sleeping</div>
      </div>
    </div>

    <div class="section">
      <h3>Distraction Log</h3>
      <table>
        <thead>
          <tr><th>Time</th><th>Type</th><th>Score Impact</th></tr>
        </thead>
        <tbody id="distrTable"></tbody>
      </table>
    </div>
  </div>
</div>

<!-- HISTORY PAGE -->
<div id="pageHistory" class="page">
  <div class="section">
    <h3>Past Sessions</h3>
    <table>
      <thead>
        <tr><th>#</th><th>Subject</th><th>Duration</th><th>Score</th>
            <th>Warnings</th><th>Sleeping</th></tr>
      </thead>
      <tbody id="historyTable"></tbody>
    </table>
  </div>

  <div class="section">
    <h3>Study Time by Subject</h3>
    <div class="chart-wrap">
      <canvas class="chart" id="subjectChart"></canvas>
    </div>
  </div>

  <div class="section">
    <h3>Focus Score Trend</h3>
    <div class="chart-wrap">
      <canvas class="chart" id="scoreChart"></canvas>
    </div>
  </div>
</div>

<script>
// ── Tab switching ──────────────────────────────────────────────────────────
function switchTab(tab) {
  document.querySelectorAll('.tab').forEach((t,i)=>{
    t.classList.toggle('active', (i===0&&tab==='live')||(i===1&&tab==='history'));
  });
  document.getElementById('pageLive').classList.toggle('active', tab==='live');
  document.getElementById('pageHistory').classList.toggle('active', tab==='history');
  if (tab === 'history') loadHistory();
}

// ── Colour helpers ─────────────────────────────────────────────────────────
const stateColorMap = ['#4CAF50','#00BCD4','#FF9800','#F44336'];

function scoreColor(s) {
  if (s >= 80) return 'score-green';
  if (s >= 50) return 'score-yellow';
  return 'score-red';
}

function msToStr(ms) {
  let s = Math.floor(ms/1000), m = Math.floor(s/60), h = Math.floor(m/60);
  s%=60; m%=60;
  return h>0
    ? `${String(h).padStart(2,'0')}:${String(m).padStart(2,'0')}:${String(s).padStart(2,'0')}`
    : `${String(m).padStart(2,'0')}:${String(s).padStart(2,'0')}`;
}

// ── Live data update ───────────────────────────────────────────────────────
let prevScore = null;

async function fetchLive() {
  try {
    const r = await fetch('/data');
    const d = await r.json();

    // State badge
    const badge = document.getElementById('stateBadge');
    badge.textContent = d.state;
    badge.style.background = d.stateColor;

    if (!d.sessionActive) {
      document.getElementById('noSession').style.display = 'block';
      document.getElementById('sessionContent').style.display = 'none';
      return;
    }
    document.getElementById('noSession').style.display = 'none';
    document.getElementById('sessionContent').style.display = 'block';

    // Score card
    const scoreEl = document.getElementById('focusScore');
    scoreEl.textContent = d.focusScore;
    scoreEl.className = 'value ' + scoreColor(d.focusScore);
    if (prevScore !== null && d.focusScore !== prevScore) {
      const diff = d.focusScore - prevScore;
      document.getElementById('scoreChange').textContent =
        (diff>0?'+':'')+diff+' from last update';
    }
    prevScore = d.focusScore;

    // Session time + subject
    document.getElementById('sessionTime').textContent = d.elapsedStr || '--';
    document.getElementById('subjectName').textContent = d.subject || '';

    // Distractions
    document.getElementById('distrCount').textContent = d.distractionCount;
    document.getElementById('distrBreakdown').textContent =
      `Warn: ${d.warningCount}  Sleep: ${d.sleepingCount}`;

    // Score breakdown bar
    const total = 120;
    const base  = Math.max(0, 100 - d.warningCount*3 - d.sleepingCount*8);
    const warnW = Math.min(d.warningCount*3, 50);
    const sleepW= Math.min(d.sleepingCount*8, 50);
    const recW  = d.recoveryBonus;
    const strW  = d.streakBonus;
    const durW  = d.durationBonus;
    document.getElementById('scoreBar').innerHTML = `
      <div class="bar-base"     style="width:${base/total*100}%">${base>8?'Base':''}</div>
      ${warnW>0?`<div class="bar-warn"  style="width:${warnW/total*100}%">${warnW>5?'-'+warnW:''}</div>`:''}
      ${sleepW>0?`<div class="bar-sleep" style="width:${sleepW/total*100}%">${sleepW>5?'-'+sleepW:''}</div>`:''}
      ${recW>0?`<div class="bar-recovery" style="width:${recW/total*100}%">${recW>3?'+'+recW:''}</div>`:''}
      ${strW>0?`<div class="bar-streak"   style="width:${strW/total*100}%">${strW>3?'+'+strW:''}</div>`:''}
      ${durW>0?`<div class="bar-duration" style="width:${durW/total*100}%">${durW>3?'+'+durW:''}</div>`:''}
    `;

    // Streak bar
    const pct = Math.round((d.streakPct||0)*100);
    document.getElementById('streakFill').style.width = pct+'%';
    document.getElementById('streakLabel').textContent =
      `${pct}% to next +5 bonus  (${d.streakBonusEarned}x earned this session)`;

    // Timeline canvas
    drawTimeline(d.timeline, d.elapsedMs);

    // Distraction table
    const tbody = document.getElementById('distrTable');
    tbody.innerHTML = '';
    if (!d.distractions || d.distractions.length === 0) {
      tbody.innerHTML = '<tr><td colspan="3" style="color:#aaa;text-align:center">No distractions yet</td></tr>';
    } else {
      d.distractions.slice().reverse().forEach(e => {
        const tr = document.createElement('tr');
        tr.innerHTML = `
          <td>${msToStr(e.t)}</td>
          <td><span class="badge ${e.type===0?'badge-warn':'badge-sleep'}">
            ${e.type===0?'Warning':'Sleeping'}</span></td>
          <td style="color:#F44336">${e.impact}</td>`;
        tbody.appendChild(tr);
      });
    }

  } catch(e) { console.warn('Fetch error:', e); }
}

// ── Timeline canvas ────────────────────────────────────────────────────────
function drawTimeline(entries, totalMs) {
  const canvas = document.getElementById('timelineCanvas');
  if (!canvas || !entries || entries.length < 2) return;
  const ctx = canvas.getContext('2d');
  canvas.width  = canvas.offsetWidth * window.devicePixelRatio;
  canvas.height = canvas.offsetHeight * window.devicePixelRatio;
  ctx.scale(window.devicePixelRatio, window.devicePixelRatio);
  const W = canvas.offsetWidth, H = canvas.offsetHeight;
  ctx.clearRect(0, 0, W, H);

  const duration = totalMs || 1;
  for (let i = 0; i < entries.length - 1; i++) {
    const x1 = (entries[i].t   / duration) * W;
    const x2 = (entries[i+1].t / duration) * W;
    ctx.fillStyle = stateColorMap[entries[i].s] || '#9E9E9E';
    ctx.fillRect(x1, 4, Math.max(x2-x1, 2), H-8);
  }
  // Last segment to end
  const last = entries[entries.length-1];
  const x1 = (last.t / duration) * W;
  ctx.fillStyle = stateColorMap[last.s] || '#9E9E9E';
  ctx.fillRect(x1, 4, W-x1, H-8);
}

// ── History ────────────────────────────────────────────────────────────────
let subjectChartInst = null, scoreChartInst = null;

async function loadHistory() {
  try {
    const r = await fetch('/history');
    const d = await r.json();
    const sessions = d.sessions || [];

    // Table
    const tbody = document.getElementById('historyTable');
    tbody.innerHTML = '';
    if (sessions.length === 0) {
      tbody.innerHTML = '<tr><td colspan="6" style="color:#aaa;text-align:center">No sessions recorded yet</td></tr>';
    } else {
      sessions.slice().reverse().forEach((s, i) => {
        const sc = s.focusScore >= 80 ? '#4CAF50' : s.focusScore >= 50 ? '#FF9800' : '#F44336';
        const tr = document.createElement('tr');
        tr.innerHTML = `
          <td>${sessions.length - i}</td>
          <td>${s.subject}</td>
          <td>${s.durationStr}</td>
          <td style="color:${sc};font-weight:700">${s.focusScore}</td>
          <td>${s.warningCount}</td>
          <td>${s.sleepingCount}</td>`;
        tbody.appendChild(tr);
      });
    }

    // Subject bar chart
    const subjectTotals = {};
    sessions.forEach(s => {
      subjectTotals[s.subject] = (subjectTotals[s.subject]||0) + s.durationMs/60000;
    });
    const subLabels = Object.keys(subjectTotals);
    const subData   = subLabels.map(k => Math.round(subjectTotals[k]));

    if (subjectChartInst) subjectChartInst.destroy();
    subjectChartInst = new Chart(
      document.getElementById('subjectChart').getContext('2d'), {
      type: 'bar',
      data: {
        labels: subLabels,
        datasets: [{
          label: 'Minutes studied',
          data: subData,
          backgroundColor: ['#4CAF50','#2196F3','#FF9800','#9C27B0','#00BCD4'],
          borderRadius: 6,
        }]
      },
      options: {
        responsive: true, maintainAspectRatio: false,
        plugins: { legend: { display: false } },
        scales: { y: { beginAtZero: true,
          title: { display: true, text: 'Minutes' } } }
      }
    });

    // Score trend line chart
    const scoreLabels = sessions.map((_,i) => `Session ${i+1}`);
    const scoreData   = sessions.map(s => s.focusScore);
    if (scoreChartInst) scoreChartInst.destroy();
    scoreChartInst = new Chart(
      document.getElementById('scoreChart').getContext('2d'), {
      type: 'line',
      data: {
        labels: scoreLabels,
        datasets: [{
          label: 'Focus Score',
          data: scoreData,
          borderColor: '#1976D2',
          backgroundColor: 'rgba(25,118,210,0.08)',
          borderWidth: 2,
          pointRadius: 5,
          pointBackgroundColor: '#1976D2',
          tension: 0.3,
          fill: true,
        }]
      },
      options: {
        responsive: true, maintainAspectRatio: false,
        plugins: { legend: { display: false } },
        scales: {
          y: { min: 0, max: 120,
               title: { display: true, text: 'Focus Score' } }
        }
      }
    });

  } catch(e) { console.warn('History fetch error:', e); }
}

// ── Chart.js from CDN ──────────────────────────────────────────────────────
const chartScript = document.createElement('script');
chartScript.src = 'https://cdnjs.cloudflare.com/ajax/libs/Chart.js/4.4.0/chart.umd.min.js';
chartScript.onload = () => { fetchLive(); setInterval(fetchLive, 2000); };
document.head.appendChild(chartScript);
</script>
</body>
</html>
)rawhtml";
}

// ─── Screen Renderers ──────────────────────────────────────────────────────
void renderSessionOverlay() {
  if (currentState == STATE_WARNING) {
    clearDisplay();
    M5.Lcd.fillRect(0, 0, 240, 134, ORANGE);
    M5.Lcd.setTextColor(BLACK, ORANGE);
    M5.Lcd.setTextSize(2); M5.Lcd.setCursor(10, 10);
    M5.Lcd.println("! WARNING !");
    M5.Lcd.setTextSize(1); M5.Lcd.setCursor(0, 50);
    M5.Lcd.println("Move to stay focused!");
    unsigned long warningMs = millis() - warningStartTime;
    int remaining = max(0, (int)((SLEEPING_TRIGGER_MS - warningMs) / 1000));
    M5.Lcd.printf("Sleeping in: %ds\n", remaining);
    M5.Lcd.setCursor(0, 90); M5.Lcd.println("Score: -3 applied");
    M5.Lcd.setCursor(0, 118); M5.Lcd.print("[A] I'm awake!");
    return;
  }
  if (currentState == STATE_SLEEPING) {
    clearDisplay();
    uint16_t fc = flashState ? RED : MAROON;
    M5.Lcd.fillRect(0, 0, 240, 30, fc);
    M5.Lcd.setTextColor(WHITE, fc);
    M5.Lcd.setTextSize(2); M5.Lcd.setCursor(10, 8);
    M5.Lcd.println("!! SLEEPING !!");
    M5.Lcd.setTextColor(WHITE, BLACK);
    M5.Lcd.setTextSize(1); M5.Lcd.setCursor(0, 40);
    M5.Lcd.println("Wake up!");
    M5.Lcd.println("Move or press [A].");
    M5.Lcd.setTextColor(RED, BLACK); M5.Lcd.setCursor(0, 85);
    M5.Lcd.printf("Score: -%d applied\n", sleepingCount * 8);
    M5.Lcd.setTextColor(DARKGREY, BLACK); M5.Lcd.setCursor(0, 118);
    M5.Lcd.print("[A] Wake up!");
    M5.Lcd.setTextColor(WHITE, BLACK);
    return;
  }
}

void renderHome() {
  if (sessionActive &&
      (currentState == STATE_WARNING || currentState == STATE_SLEEPING)) {
    renderSessionOverlay(); return;
  }
  clearDisplay();
  uint16_t hColor = sessionActive ? lcdStateColors[currentState] : DARKGREY;
  M5.Lcd.fillRect(0, 0, 240, 20, hColor);
  M5.Lcd.setTextColor(BLACK, hColor);
  M5.Lcd.setTextSize(1); M5.Lcd.setCursor(4, 6);
  M5.Lcd.print(sessionActive
    ? (String("StudyAid  |  ") + stateNames[currentState]).c_str()
    : "StudyAid");
  M5.Lcd.setTextColor(WHITE, BLACK);
  M5.Lcd.setCursor(0, 24); M5.Lcd.setTextSize(1);

  if (sessionActive) {
    unsigned long elapsed  = millis() - sessionStartTime;
    unsigned long streakMs = millis() - streakStartTime;
    float streakPct = min((float)streakMs / DEEP_FOCUS_INTERVAL_MS, 1.0f);

    M5.Lcd.printf("%s\n", subjects[currentSubject]);
    M5.Lcd.printf("Time: %s\n", formatTime(elapsed).c_str());
    M5.Lcd.printf("Score: %d  |  Dist: %d\n", focusScore, distractionCount);
    M5.Lcd.setTextColor(DARKGREY, BLACK);
    M5.Lcd.printf("W:-%d S:-%d R:+%d D:+%d\n",
      warningCount*3, sleepingCount*8, recoveryBonus, durationBonus);
    M5.Lcd.setTextColor(WHITE, BLACK);
    M5.Lcd.print("Streak:");
    drawProgressBar(58, 82, 110, 8, streakPct, GREEN);
    M5.Lcd.setCursor(172, 82); M5.Lcd.printf("x%d", streakBonusEarned);

    // Notification
    if (notificationActive) {
      if (millis() - notificationStart < NOTIFICATION_DURATION_MS) {
        M5.Lcd.setTextColor(YELLOW, BLACK);
        M5.Lcd.setCursor(0, 95);
        M5.Lcd.printf(">> %s", notificationMsg);
        M5.Lcd.setTextColor(WHITE, BLACK);
      } else {
        notificationActive = false;
      }
    }

    // WiFi indicator
    M5.Lcd.setTextColor(DARKGREY, BLACK);
    M5.Lcd.setCursor(0, 108);
    M5.Lcd.print("WiFi: " WIFI_IP);
    M5.Lcd.setTextColor(WHITE, BLACK);
    drawFooter("[A] Menu", "[B] End Session");

  } else {
    if (!calibrated) {
      M5.Lcd.setTextColor(ORANGE, BLACK);
      M5.Lcd.println("! Calibration needed");
      M5.Lcd.setTextColor(WHITE, BLACK);
    }
    M5.Lcd.println("No active session\n");
    M5.Lcd.setTextColor(DARKGREY, BLACK);
    M5.Lcd.println("WiFi: " WIFI_IP);
    M5.Lcd.setTextColor(WHITE, BLACK);
    M5.Lcd.println("");
    const char* opts[] = { "Start Session", "Register Tag", "Calibrate" };
    for (int i = 0; i < 3; i++) {
      M5.Lcd.setTextColor(i == homeMenuIdx ? BLACK : DARKGREY,
                          i == homeMenuIdx ? WHITE : BLACK);
      M5.Lcd.printf(" > %s\n", opts[i]);
    }
    M5.Lcd.setTextColor(WHITE, BLACK);
    drawFooter("[A] Cycle", "[B] Select");
  }
}

void renderStartSession() {
  clearDisplay(); drawHeader("Start Session", NAVY);
  M5.Lcd.setTextSize(1); M5.Lcd.setCursor(0, 26);
  M5.Lcd.println("Select subject:\n");
  for (int i = 0; i < NUM_SUBJECTS; i++) {
    M5.Lcd.setTextColor(i==subjectSelectIdx ? BLACK : WHITE,
                        i==subjectSelectIdx ? WHITE : BLACK);
    M5.Lcd.printf(" %s\n", subjects[i]);
  }
  M5.Lcd.setTextColor(WHITE, BLACK);
  drawFooter("[A] Cycle", "[B] Start");
}

void renderRegisterTag() {
  clearDisplay(); drawHeader("Register NFC Tag", NAVY);
  M5.Lcd.setTextSize(1); M5.Lcd.setCursor(0, 26);
  M5.Lcd.printf("Tags: %d/%d\n\n", tagCount, MAX_TAGS);
  for (int i = 0; i < NUM_SUBJECTS; i++) {
    M5.Lcd.setTextColor(i==subjectSelectIdx ? BLACK : WHITE,
                        i==subjectSelectIdx ? WHITE : BLACK);
    M5.Lcd.printf(" %s\n", subjects[i]);
  }
  M5.Lcd.setTextColor(WHITE, BLACK);
  drawFooter("[A] Cycle", "[B] Scan");
}

void renderCalibrate() {
  clearDisplay(); drawHeader("Calibrate IMU", NAVY);
  M5.Lcd.setTextSize(1); M5.Lcd.setCursor(0, 26);
  if (calibrated) {
    M5.Lcd.setTextColor(GREEN, BLACK); M5.Lcd.println("Calibrated\n");
    M5.Lcd.setTextColor(WHITE, BLACK);
    M5.Lcd.printf("High: %.3f\nLow:  %.3f\n",
      calMagnitudeThresholdHigh, calMagnitudeThresholdLow);
  } else {
    M5.Lcd.setTextColor(ORANGE, BLACK); M5.Lcd.println("Not calibrated\n");
    M5.Lcd.setTextColor(WHITE, BLACK);
  }
  M5.Lcd.println("\nPress [B] to start\n20s calibration.");
  drawFooter("[A] Back", "[B] Start");
}

void renderCurrentScreen() {
  flashState = !flashState;
  switch (currentScreen) {
    case SCREEN_HOME:          renderHome();          break;
    case SCREEN_START_SESSION: renderStartSession();  break;
    case SCREEN_REGISTER_TAG:  renderRegisterTag();   break;
    case SCREEN_CALIBRATE:     renderCalibrate();     break;
  }
}

// ─── Button Handlers ───────────────────────────────────────────────────────
void handleBtnA() {
  if (sessionActive &&
      (currentState == STATE_SLEEPING || currentState == STATE_WARNING)) {
    handleRecovery(); lastDisplayRefresh = 0; return;
  }
  switch (currentScreen) {
    case SCREEN_HOME:
      if (!sessionActive) homeMenuIdx = (homeMenuIdx + 1) % 3;
      break;
    case SCREEN_START_SESSION:
      subjectSelectIdx = (subjectSelectIdx + 1) % NUM_SUBJECTS; break;
    case SCREEN_REGISTER_TAG:
      subjectSelectIdx = (subjectSelectIdx + 1) % NUM_SUBJECTS; break;
    case SCREEN_CALIBRATE:
      currentScreen = SCREEN_HOME; break;
  }
  lastDisplayRefresh = 0;
}

void handleBtnB() {
  if (sessionActive &&
      (currentState == STATE_SLEEPING || currentState == STATE_WARNING)) return;
  switch (currentScreen) {
    case SCREEN_HOME:
      if (sessionActive) {
        endSession();
      } else {
        switch (homeMenuIdx) {
          case 0: currentScreen = SCREEN_START_SESSION; subjectSelectIdx=0; break;
          case 1: currentScreen = SCREEN_REGISTER_TAG;  subjectSelectIdx=0; break;
          case 2: currentScreen = SCREEN_CALIBRATE; break;
        }
        homeMenuIdx = 0;
      }
      break;
    case SCREEN_START_SESSION:
      if (!sessionActive) { startSession(subjectSelectIdx); currentScreen=SCREEN_HOME; }
      break;
    case SCREEN_REGISTER_TAG:
      registerTagFlow(subjectSelectIdx); break;
    case SCREEN_CALIBRATE:
      runCalibration(); currentScreen=SCREEN_HOME; break;
  }
  lastDisplayRefresh = 0;
}

// ─── Setup ─────────────────────────────────────────────────────────────────
void setup() {
  auto cfg = M5.config();
  M5.begin(cfg);
  Serial.begin(115200);
  Serial.println("[BOOT] StudyAid POC v4 starting...");

  M5.Lcd.setRotation(3);
  clearDisplay();
  M5.Lcd.setTextSize(2); M5.Lcd.setCursor(30, 30); M5.Lcd.println("StudyAid");
  M5.Lcd.setTextSize(1); M5.Lcd.setCursor(70, 58); M5.Lcd.println("POC v4");
  delay(1000);

  prefs.begin("studyaid", false);

  // Load calibration
  calibrated = prefs.getBool("calibrated", false);
  if (calibrated) {
    calMagnitudeThresholdHigh = prefs.getFloat("cal_high", 0.3f);
    calMagnitudeThresholdLow  = prefs.getFloat("cal_low",  0.08f);
  }

  loadTagsFromNVS();
  loadHistoryFromNVS(prefs);

  // WiFi AP
  M5.Lcd.setCursor(0, 80); M5.Lcd.setTextSize(1);
  M5.Lcd.println("Starting WiFi AP...");
  WiFi.softAP(WIFI_SSID, WIFI_PASSWORD);
  WiFi.softAPConfig(
    IPAddress(192,168,4,1),
    IPAddress(192,168,4,1),
    IPAddress(255,255,255,0)
  );
  Serial.printf("[WIFI] AP: %s  IP: %s\n", WIFI_SSID, WIFI_IP);
  M5.Lcd.setTextColor(GREEN, BLACK);
  M5.Lcd.printf("WiFi: %s\n", WIFI_SSID);
  M5.Lcd.printf("IP: %s\n", WIFI_IP);
  M5.Lcd.setTextColor(WHITE, BLACK);

  setupWebServer();

  // NFC
  Wire.begin(PN532_SDA, PN532_SCL);
  nfc.begin();
  M5.Lcd.println("Init NFC...");
  uint32_t versiondata = nfc.getFirmwareVersion();
  if (!versiondata) {
    M5.Lcd.setTextColor(RED, BLACK); M5.Lcd.println("PN532 not found!");
    buzz_error(); while (1) delay(100);
  }
  nfc.SAMConfig();
  M5.Lcd.setTextColor(GREEN, BLACK); M5.Lcd.println("NFC OK!");
  M5.Lcd.setTextColor(WHITE, BLACK);

  M5.Imu.init();
  lastMovementTime = millis();
  buzz_calibration();
  delay(1500);

  Serial.println("[BOOT] Ready.");
  currentScreen = SCREEN_HOME;
}

// ─── Main Loop ─────────────────────────────────────────────────────────────
void loop() {
  M5.update();

  if (M5.BtnA.wasPressed()) handleBtnA();
  if (M5.BtnB.wasPressed()) handleBtnB();

  if (sessionActive) {
    if (millis() - lastStateSample >= STATE_SAMPLE_INTERVAL_MS) {
      lastStateSample = millis();
      updateIMUState();
    }
    if (currentState == STATE_SLEEPING &&
        millis() - lastSleepingBuzz >= 3000) {
      lastSleepingBuzz = millis();
      buzz_sleeping();
    }
  } else {
    if (millis() - lastStateSample >= STATE_SAMPLE_INTERVAL_MS) {
      lastStateSample = millis();
      updateIMUWindow();
    }
  }

  if (sessionActive) handleNFCDuringSession();
  else               checkNFCForSessionStart();

  if (millis() - lastDisplayRefresh >= DISPLAY_REFRESH_MS) {
    lastDisplayRefresh = millis();
    renderCurrentScreen();
  }
}
