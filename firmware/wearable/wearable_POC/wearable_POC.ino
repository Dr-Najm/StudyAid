/*
 * StudyAid POC Firmware v6
 * Hardware: M5StickC PLUS2 + Elechouse PN532 V3 (I2C on G32/G33)
 *
 * Button mapping:
 *   BtnA (front) : Cycle menu / cycle parameters / exit sleeping state / back to home
 *   BtnB (side)  : Confirm / Select / cycle option values
 *
 * Wiring:
 *   PN532 SDA -> G32  PN532 SCL -> G33
 *   PN532 VCC -> 3.3V  PN532 GND -> GND
 *   Set PN532 mode switch to I2C
 *
 * WiFi: SSID=StudyAid  Password=studyaid123  IP=192.168.4.1
 *
 * Version history:
 *   v1 - initial POC
 *   v2 - revised state model, new UX, audio state feedback
 *   v3 - revised focus score, screen layout, sleeping exit via BtnA
 *   v4 - WiFi AP, web dashboard, session history (declaration order bug)
 *   v5 - settings screen, reset, web settings tab, fixed declaration ordering
 *   v6 - rest tag, back navigation, home NFC auto-start, settings fixes,
 *         optional calibration, rest logging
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

// ─── Subjects + Rest slot ──────────────────────────────────────────────────
#define NUM_SUBJECTS 5
#define REST_SLOT    5   // index 5 = Rest tag in registration list
const char* subjects[NUM_SUBJECTS] = {
  "Mathematics", "Physics", "Chemistry", "Biology", "English"
};

// ─── IMU States ────────────────────────────────────────────────────────────
enum IMUState { STATE_ACTIVE, STATE_READING, STATE_WARNING, STATE_SLEEPING };
const char*    stateNames[]     = { "Active", "Reading", "Warning!", "Sleeping!" };
const char*    stateColorsHex[] = { "#4CAF50","#00BCD4","#FF9800","#F44336" };
const uint16_t lcdStateColors[] = { GREEN, CYAN, ORANGE, RED };

// ─── App Screens ───────────────────────────────────────────────────────────
enum AppScreen {
  SCREEN_HOME,
  SCREEN_START_SESSION,
  SCREEN_REGISTER_TAG,
  SCREEN_CALIBRATE,
  SCREEN_SETTINGS,
  SCREEN_CONFIRM_RESET
};

// ─── NFC Tag Registry ──────────────────────────────────────────────────────
#define MAX_TAGS 10
#define TAG_TYPE_SUBJECT 0
#define TAG_TYPE_REST    1
struct NFCTag {
  uint8_t uid[7];
  uint8_t uidLen;
  uint8_t subjectIndex;  // subject index or REST_SLOT
  uint8_t tagType;       // TAG_TYPE_SUBJECT or TAG_TYPE_REST
  bool    registered;
};

// ─── Session Record ────────────────────────────────────────────────────────
#define MAX_HISTORY 20
struct SessionRecord {
  uint32_t timestamp;
  uint8_t  subjectIndex;
  uint32_t durationMs;
  uint32_t restTimeMs;
  uint8_t  restBreaks;
  int16_t  focusScore;
  uint8_t  warningCount;
  uint8_t  sleepingCount;
  int8_t   recoveryBonus;
  int8_t   streakBonus;
  int8_t   durationBonus;
};

// ─── Timeline Entry ────────────────────────────────────────────────────────
#define MAX_TIMELINE_ENTRIES 200
struct TimelineEntry {
  unsigned long timestamp;
  uint8_t       state;
};

// ─── Distraction Log ───────────────────────────────────────────────────────
#define MAX_DISTRACTION_LOG 50
struct DistractionEntry {
  unsigned long timestamp;
  uint8_t       type;
  int           scoreImpact;
};

// ─── Settings ──────────────────────────────────────────────────────────────
struct Settings {
  uint8_t warningTrigger;
  uint8_t sleepTrigger;
  uint8_t sleepBuzzInterval;
  uint8_t distrThreshold;
  uint8_t deepFocusInterval;
  uint8_t imuSensitivity;
  uint8_t restDuration;
};

const char* settingLabels[] = {
  "Warning trigger",
  "Sleep trigger",
  "Sleep buzz",
  "Distraction",
  "Focus interval",
  "IMU sensitivity",
  "Rest duration"
};

const char* settingOptions[7][3] = {
  { "Short (30s)",   "Medium (60s)",  "Long (120s)"  },
  { "Short (15s)",   "Medium (30s)",  "Long (60s)"   },
  { "Short (2s)",    "Medium (5s)",   "Long (10s)"   },
  { "Short (15s)",   "Medium (30s)",  "Long (60s)"   },
  { "Short (5min)",  "Medium (10min)","Long (25min)" },
  { "Low (0.15)",    "Medium (0.30)", "High (0.50)"  },
  { "Short (5min)",  "Medium (10min)","Long (15min)" }
};

const unsigned long warningTriggerVals[]    = { 30000,   60000,   120000  };
const unsigned long sleepTriggerVals[]      = { 15000,   30000,   60000   };
const unsigned long sleepBuzzIntervalVals[] = { 2000,    5000,    10000   };
const unsigned long distrThresholdVals[]    = { 15000,   30000,   60000   };
const unsigned long deepFocusIntervalVals[] = { 300000,  600000,  1500000 };
const float         imuSensitivityVals[]    = { 0.15f,   0.30f,   0.50f   };
const unsigned long restDurationVals[]      = { 300000,  600000,  900000  };

// ─── Global Variables ──────────────────────────────────────────────────────

// Hardware
Adafruit_PN532 nfc(PN532_SDA, PN532_SCL);
Preferences    prefs;
AsyncWebServer server(80);

// Runtime settings
Settings settings = { 1, 1, 1, 1, 1, 1, 1 };
unsigned long WARNING_TRIGGER_MS       = 60000;
unsigned long SLEEPING_TRIGGER_MS      = 30000;
unsigned long SLEEPING_BUZZ_INTERVAL   = 5000;
unsigned long DISTRACTION_THRESHOLD_MS = 30000;
unsigned long DEEP_FOCUS_INTERVAL_MS   = 600000;
unsigned long REST_DURATION_MS         = 600000;
float         calMagnitudeThresholdHigh= 0.30f;
float         calMagnitudeThresholdLow = 0.08f;
bool          calibrated               = false;

// Screen
AppScreen currentScreen    = SCREEN_HOME;
int       homeMenuIdx      = 0;
int       subjectSelectIdx = 0;   // 0-5 (5=Rest slot)
int       settingsParamIdx = 0;   // 0-8 (7 params + 2 resets)
int       confirmResetType = 0;

// Session
bool          sessionActive      = false;
bool          sessionPaused      = false;  // resting
int           currentSubject     = -1;
unsigned long sessionStartTime   = 0;
unsigned long pauseStartTime     = 0;
unsigned long totalPausedMs      = 0;      // accumulated pause time
unsigned long totalRestMs        = 0;      // total rest time this session
int           restBreakCount     = 0;
unsigned long restTimerStart     = 0;      // when current rest started
bool          restTimerExpired   = false;  // rest time ran out, waiting for tap
unsigned long lastRestBuzz       = 0;

// Focus score
int           focusScore         = 100;
int           warningCount       = 0;
int           sleepingCount      = 0;
int           recoveryBonus      = 0;
int           streakBonus        = 0;
int           durationBonus      = 0;
int           streakBonusEarned  = 0;
int           distractionCount   = 0;
unsigned long streakStartTime    = 0;

// IMU
IMUState      currentState       = STATE_READING;
IMUState      lastState          = STATE_READING;
unsigned long lastMovementTime   = 0;
unsigned long warningStartTime   = 0;
bool          inWarning          = false;
unsigned long lastSleepingBuzz   = 0;
bool          flashState         = false;

// IMU window
#define IMU_WINDOW_SIZE 15
float magWindow[IMU_WINDOW_SIZE]   = {0};
float pitchWindow[IMU_WINDOW_SIZE] = {0};
int   imuWindowIdx  = 0;
bool  imuWindowFull = false;

// Timeline
TimelineEntry timeline[MAX_TIMELINE_ENTRIES];
int           timelineCount = 0;

// Distraction log
DistractionEntry distractionLog[MAX_DISTRACTION_LOG];
int              distractionLogCount = 0;

// History
SessionRecord sessionHistory[MAX_HISTORY];
int           historyCount = 0;

// NFC
NFCTag tagRegistry[MAX_TAGS];
int    tagCount    = 0;
bool   hasRestTag  = false;

// Notification
char          notificationMsg[32] = "";
unsigned long notificationStart   = 0;
bool          notificationActive  = false;

// Timing
unsigned long lastStateSample    = 0;
unsigned long lastDisplayRefresh = 0;
#define DISPLAY_REFRESH_MS       500
#define CALIBRATION_DURATION_MS  20000
#define NOTIFICATION_DURATION_MS 2000

// ─── Apply Settings ────────────────────────────────────────────────────────
void applySettings() {
  WARNING_TRIGGER_MS       = warningTriggerVals   [settings.warningTrigger];
  SLEEPING_TRIGGER_MS      = sleepTriggerVals     [settings.sleepTrigger];
  SLEEPING_BUZZ_INTERVAL   = sleepBuzzIntervalVals[settings.sleepBuzzInterval];
  DISTRACTION_THRESHOLD_MS = distrThresholdVals   [settings.distrThreshold];
  DEEP_FOCUS_INTERVAL_MS   = deepFocusIntervalVals[settings.deepFocusInterval];
  REST_DURATION_MS         = restDurationVals     [settings.restDuration];
  // Only apply IMU sensitivity if not calibrated
  if (!calibrated) {
    calMagnitudeThresholdHigh = imuSensitivityVals[settings.imuSensitivity];
  }
}

// ─── NVS ───────────────────────────────────────────────────────────────────
void saveSettingsToNVS() {
  prefs.putBytes("settings", &settings, sizeof(Settings));
}

void loadSettingsFromNVS() {
  if (prefs.isKey("settings")) {
    prefs.getBytes("settings", &settings, sizeof(Settings));
    settings.warningTrigger    = constrain(settings.warningTrigger,    0, 2);
    settings.sleepTrigger      = constrain(settings.sleepTrigger,      0, 2);
    settings.sleepBuzzInterval = constrain(settings.sleepBuzzInterval, 0, 2);
    settings.distrThreshold    = constrain(settings.distrThreshold,    0, 2);
    settings.deepFocusInterval = constrain(settings.deepFocusInterval, 0, 2);
    settings.imuSensitivity    = constrain(settings.imuSensitivity,    0, 2);
    settings.restDuration      = constrain(settings.restDuration,      0, 2);
  }
  applySettings();
}

void loadHistoryFromNVS() {
  historyCount = constrain(prefs.getInt("histCount", 0), 0, MAX_HISTORY);
  for (int i = 0; i < historyCount; i++) {
    char key[16]; sprintf(key, "sess%d", i);
    prefs.getBytes(key, &sessionHistory[i], sizeof(SessionRecord));
  }
}

void saveHistoryToNVS() {
  prefs.putInt("histCount", historyCount);
  for (int i = 0; i < historyCount; i++) {
    char key[16]; sprintf(key, "sess%d", i);
    prefs.putBytes(key, &sessionHistory[i], sizeof(SessionRecord));
  }
}

void clearHistoryNVS() {
  historyCount = 0;
  prefs.putInt("histCount", 0);
  for (int i = 0; i < MAX_HISTORY; i++) {
    char key[16]; sprintf(key, "sess%d", i);
    prefs.remove(key);
  }
}

void clearAllNVS() {
  prefs.clear();
  delay(500);
  ESP.restart();
}

void appendSessionRecord(SessionRecord& rec) {
  if (historyCount < MAX_HISTORY) {
    sessionHistory[historyCount++] = rec;
  } else {
    memmove(sessionHistory, sessionHistory+1,
            (MAX_HISTORY-1)*sizeof(SessionRecord));
    sessionHistory[MAX_HISTORY-1] = rec;
  }
  saveHistoryToNVS();
}

void saveTagsToNVS() {
  prefs.putInt("tagCount", tagCount);
  for (int i = 0; i < tagCount; i++) {
    char key[16]; sprintf(key, "tag%d", i);
    prefs.putBytes(key, &tagRegistry[i], sizeof(NFCTag));
  }
}

void loadTagsFromNVS() {
  tagCount  = prefs.getInt("tagCount", 0);
  hasRestTag= false;
  for (int i = 0; i < tagCount; i++) {
    char key[16]; sprintf(key, "tag%d", i);
    prefs.getBytes(key, &tagRegistry[i], sizeof(NFCTag));
    if (tagRegistry[i].tagType == TAG_TYPE_REST) hasRestTag = true;
  }
}

// ─── Timeline & Log ────────────────────────────────────────────────────────
void addTimelineEntry(IMUState s) {
  if (!sessionActive) return;
  if (timelineCount >= MAX_TIMELINE_ENTRIES) {
    memmove(timeline, timeline+1, (MAX_TIMELINE_ENTRIES-1)*sizeof(TimelineEntry));
    timelineCount = MAX_TIMELINE_ENTRIES-1;
  }
  timeline[timelineCount].timestamp = millis() - sessionStartTime - totalPausedMs;
  timeline[timelineCount].state     = (uint8_t)s;
  timelineCount++;
}

void addDistractionEntry(uint8_t type, int impact) {
  if (!sessionActive || distractionLogCount >= MAX_DISTRACTION_LOG) return;
  distractionLog[distractionLogCount].timestamp   = millis() - sessionStartTime - totalPausedMs;
  distractionLog[distractionLogCount].type        = type;
  distractionLog[distractionLogCount].scoreImpact = impact;
  distractionLogCount++;
}

// ─── Helpers ───────────────────────────────────────────────────────────────
void showNotification(const char* msg) {
  strncpy(notificationMsg, msg, sizeof(notificationMsg)-1);
  notificationStart  = millis();
  notificationActive = true;
}

String formatTime(unsigned long ms) {
  unsigned long s=ms/1000, m=s/60, h=m/60;
  s%=60; m%=60;
  char buf[12];
  if (h>0) sprintf(buf,"%02lu:%02lu:%02lu",h,m,s);
  else     sprintf(buf,"%02lu:%02lu",m,s);
  return String(buf);
}

unsigned long getActiveSessionMs() {
  if (!sessionActive) return 0;
  unsigned long raw = millis() - sessionStartTime;
  unsigned long paused = totalPausedMs;
  if (sessionPaused) paused += millis() - pauseStartTime;
  return raw - paused;
}

// ─── Buzzer ────────────────────────────────────────────────────────────────
void beep(int freq, int durationMs) {
  ledcAttach(BUZZER_PIN, freq, 8);
  ledcWrite(BUZZER_PIN, 128);
  delay(durationMs);
  ledcWrite(BUZZER_PIN, 0);
  ledcDetach(BUZZER_PIN);
}
void buzz_nfcScanned()    { beep(1200,80); }
void buzz_tagRegistered() { beep(1000,100); delay(60); beep(1300,150); }
void buzz_sessionStart()  { beep(800,120); delay(60); beep(1000,120); delay(60); beep(1200,180); }
void buzz_sessionEnd()    { beep(1200,120); delay(60); beep(1000,120); delay(60); beep(800,180); }
void buzz_calibration()   { beep(800,120); delay(60); beep(1000,120); delay(60); beep(1200,180); }
void buzz_warning()       { beep(600,200); delay(100); beep(800,200); delay(100); beep(1000,200); }
void buzz_sleeping()      { beep(400,500); delay(200); beep(400,500); }
void buzz_recovery()      { beep(800,120); delay(60); beep(1000,120); delay(60); beep(1200,180); }
void buzz_streakBonus()   { beep(1000,100); delay(60); beep(1200,100); delay(60); beep(1400,200); }
void buzz_restStart()     { beep(800,200); delay(100); beep(600,300); }
void buzz_restEnd()       { beep(600,200); delay(100); beep(800,200); delay(100); beep(1000,300); }
void buzz_restExpired()   { beep(400,500); delay(200); beep(400,500); }
void buzz_error()         { beep(400,400); }
void buzz_confirm()       { beep(1000,80); delay(40); beep(1000,80); }

// ─── Focus Score ───────────────────────────────────────────────────────────
void recalcFocusScore() {
  if (!sessionActive) return;
  durationBonus = min((int)(getActiveSessionMs()/600000), 20);
  streakBonus   = streakBonusEarned * 5;
  focusScore    = constrain(
    100 - (warningCount*3) - (sleepingCount*8)
        + recoveryBonus + streakBonus + durationBonus,
    0, 120);
}

// ─── IMU ───────────────────────────────────────────────────────────────────
float getRawMag() {
  float ax,ay,az;
  M5.Imu.getAccel(&ax,&ay,&az);
  return abs(sqrt(ax*ax+ay*ay+az*az)-1.0f);
}

void updateIMUWindow() {
  float ax,ay,az;
  M5.Imu.getAccel(&ax,&ay,&az);
  magWindow[imuWindowIdx]   = abs(sqrt(ax*ax+ay*ay+az*az)-1.0f);
  pitchWindow[imuWindowIdx] = atan2(ay,az)*180.0/PI;
  imuWindowIdx = (imuWindowIdx+1) % IMU_WINDOW_SIZE;
  if (imuWindowIdx==0) imuWindowFull=true;
}

float getSmoothedMag() {
  int count = imuWindowFull ? IMU_WINDOW_SIZE : max(imuWindowIdx,1);
  float peak=0, sum=0;
  for (int i=0;i<count;i++) { if(magWindow[i]>peak) peak=magWindow[i]; sum+=magWindow[i]; }
  return (peak*0.6f)+((sum/count)*0.4f);
}

IMUState detectRawState() {
  return (getSmoothedMag()>calMagnitudeThresholdHigh) ? STATE_ACTIVE : STATE_READING;
}

// ─── Recovery ──────────────────────────────────────────────────────────────
void handleRecovery() {
  bool quick = inWarning && (millis()-warningStartTime)<=10000;
  inWarning=false; warningStartTime=0;
  lastMovementTime=millis(); streakStartTime=millis();
  if (currentState==STATE_WARNING||currentState==STATE_SLEEPING) {
    buzz_recovery();
    addTimelineEntry(STATE_READING);
    currentState=STATE_READING;
    if (quick) { recoveryBonus+=2; recalcFocusScore(); showNotification("+2 Recovery Bonus!"); }
  }
}

// ─── Rest Tag Handling ─────────────────────────────────────────────────────
void startRest() {
  sessionPaused    = true;
  pauseStartTime   = millis();
  restTimerStart   = millis();
  restTimerExpired = false;
  restBreakCount++;
  buzz_restStart();
  showNotification("Resting...");
  Serial.printf("[REST] Break #%d started\n", restBreakCount);
}

void endRest() {
  unsigned long thisPause = millis() - pauseStartTime;
  totalPausedMs += thisPause;
  totalRestMs   += thisPause;
  sessionPaused    = false;
  restTimerExpired = false;
  lastMovementTime = millis();
  streakStartTime  = millis();
  buzz_restEnd();
  showNotification("Welcome back!");
  Serial.printf("[REST] Break ended. Total rest: %s\n", formatTime(totalRestMs).c_str());
}

// ─── State Machine ─────────────────────────────────────────────────────────
void updateIMUState() {
  updateIMUWindow();
  float mag    = getSmoothedMag();
  bool  moving = (mag > calMagnitudeThresholdHigh);

  static unsigned long lastMagLog=0;
  if (millis()-lastMagLog>=2000) {
    lastMagLog=millis();
    Serial.printf("[IMU] mag=%.3f state=%s\n", mag, stateNames[currentState]);
  }

  if (moving) {
    lastMovementTime=millis();
    if (inWarning||currentState==STATE_WARNING||currentState==STATE_SLEEPING) {
      handleRecovery(); return;
    }
  }

  IMUState newState;
  unsigned long noMov = millis()-lastMovementTime;
  if (noMov>=WARNING_TRIGGER_MS) {
    if (!inWarning) { inWarning=true; warningStartTime=millis(); }
    newState = (millis()-warningStartTime>=SLEEPING_TRIGGER_MS)
      ? STATE_SLEEPING : STATE_WARNING;
  } else {
    inWarning=false; newState=detectRawState();
  }

  if (newState!=currentState) {
    Serial.printf("[STATE] %s -> %s\n", stateNames[currentState], stateNames[newState]);
    lastState=currentState; currentState=newState;
    addTimelineEntry(newState);
    if (newState==STATE_WARNING) {
      warningCount++; distractionCount++; streakStartTime=millis();
      buzz_warning(); addDistractionEntry(0,-3); recalcFocusScore();
    } else if (newState==STATE_SLEEPING) {
      sleepingCount++; distractionCount++; streakStartTime=millis();
      lastSleepingBuzz=millis(); buzz_sleeping();
      addDistractionEntry(1,-8); recalcFocusScore();
    }
  }

  if (currentState==STATE_ACTIVE||currentState==STATE_READING) {
    if (millis()-streakStartTime>=DEEP_FOCUS_INTERVAL_MS) {
      streakBonusEarned++; streakStartTime=millis();
      recalcFocusScore(); buzz_streakBonus(); showNotification("+5 Focus Streak!");
    }
  }
  recalcFocusScore();
}

// ─── NFC ───────────────────────────────────────────────────────────────────
bool uidMatch(uint8_t* a,uint8_t la,uint8_t* b,uint8_t lb) {
  if (la!=lb) return false;
  for (int i=0;i<la;i++) if(a[i]!=b[i]) return false;
  return true;
}

int findTag(uint8_t* uid,uint8_t uidLen) {
  for (int i=0;i<tagCount;i++)
    if (tagRegistry[i].registered &&
        uidMatch(uid,uidLen,tagRegistry[i].uid,tagRegistry[i].uidLen))
      return i;
  return -1;
}

bool scanNFC(uint8_t* uid,uint8_t* uidLen,int timeoutMs=200) {
  uint8_t len=0;
  bool found=nfc.readPassiveTargetID(PN532_MIFARE_ISO14443A,uid,&len,timeoutMs);
  *uidLen=len; return found;
}

void handleNFCDuringSession() {
  uint8_t uid[7]; uint8_t uidLen=0;
  if (!scanNFC(uid,&uidLen,100)) return;
  buzz_nfcScanned();
  int idx=findTag(uid,uidLen);
  if (idx<0) return;

  // Rest tag
  if (tagRegistry[idx].tagType==TAG_TYPE_REST) {
    if (!sessionPaused) {
      startRest();
    } else {
      endRest();
    }
    return;
  }

  // Subject tag — ignore if resting
  if (sessionPaused) return;

  int newSubject=tagRegistry[idx].subjectIndex;
  if (newSubject!=currentSubject) {
    currentSubject=newSubject;
    showNotification("Subject changed!");
    Serial.printf("[NFC] Subject -> %s\n", subjects[newSubject]);
  }
}

// NFC scan on home screen (no session) - auto start
void checkNFCOnHome() {
  if (sessionActive) return;
  if (currentScreen!=SCREEN_HOME && currentScreen!=SCREEN_START_SESSION) return;
  uint8_t uid[7]; uint8_t uidLen=0;
  if (!scanNFC(uid,&uidLen,100)) return;
  buzz_nfcScanned();
  int idx=findTag(uid,uidLen);
  if (idx<0) return;
  if (tagRegistry[idx].tagType==TAG_TYPE_SUBJECT) {
    extern void startSession(int);
    startSession(tagRegistry[idx].subjectIndex);
    currentScreen=SCREEN_HOME; homeMenuIdx=0;
    Serial.printf("[NFC] Auto-start: %s\n", subjects[tagRegistry[idx].subjectIndex]);
  }
}

// ─── Register Tag ──────────────────────────────────────────────────────────
void registerTagFlow(int slotIndex) {
  // slotIndex 0-4 = subject, 5 = Rest
  bool isRest = (slotIndex == REST_SLOT);

  if (isRest && hasRestTag) {
    M5.Lcd.fillScreen(BLACK); M5.Lcd.setCursor(0,30);
    M5.Lcd.println("Rest tag already\nregistered!\nClear All to reset.");
    buzz_error(); delay(2500); return;
  }
  if (tagCount>=MAX_TAGS) {
    M5.Lcd.fillScreen(BLACK); M5.Lcd.setCursor(0,30);
    M5.Lcd.println("Registry full!"); buzz_error(); delay(2000); return;
  }

  M5.Lcd.fillScreen(BLACK);
  M5.Lcd.setCursor(0,10); M5.Lcd.println("Register Tag");
  M5.Lcd.setCursor(0,30);
  M5.Lcd.printf("Type: %s\n\nTap tag...(5s)",
    isRest ? "REST" : subjects[slotIndex]);

  uint8_t uid[7]; uint8_t uidLen=0;
  if (scanNFC(uid,&uidLen,5000)) {
    buzz_nfcScanned();
    int ex=findTag(uid,uidLen);
    if (ex>=0) {
      M5.Lcd.fillScreen(BLACK); M5.Lcd.setCursor(0,30);
      M5.Lcd.printf("Already registered!\n%s",
        tagRegistry[ex].tagType==TAG_TYPE_REST
          ? "REST" : subjects[tagRegistry[ex].subjectIndex]);
      buzz_error(); delay(2000); return;
    }
    memcpy(tagRegistry[tagCount].uid,uid,uidLen);
    tagRegistry[tagCount].uidLen       = uidLen;
    tagRegistry[tagCount].subjectIndex = slotIndex;
    tagRegistry[tagCount].tagType      = isRest ? TAG_TYPE_REST : TAG_TYPE_SUBJECT;
    tagRegistry[tagCount].registered   = true;
    if (isRest) hasRestTag=true;
    tagCount++;
    saveTagsToNVS();
    buzz_tagRegistered();
    M5.Lcd.fillScreen(BLACK); M5.Lcd.setCursor(0,30);
    M5.Lcd.printf("Registered!\n%s\nTags: %d",
      isRest ? "REST tag" : subjects[slotIndex], tagCount);
    delay(2500);
  } else {
    M5.Lcd.fillScreen(BLACK); M5.Lcd.setCursor(0,40);
    M5.Lcd.println("No tag detected."); buzz_error(); delay(1500);
  }
}

// ─── Calibration ───────────────────────────────────────────────────────────
void runCalibration() {
  buzz_calibration();
  M5.Lcd.fillScreen(BLACK);
  M5.Lcd.setCursor(0,10); M5.Lcd.println("Calibrating...");
  M5.Lcd.setCursor(0,30); M5.Lcd.println("Move naturally 20s.\nWrite, read, gesture.");

  unsigned long start=millis();
  float maxMag=0,sumMag=0; int samples=0;
  while (millis()-start<CALIBRATION_DURATION_MS) {
    float mag=getRawMag();
    if (mag>maxMag) maxMag=mag;
    sumMag+=mag; samples++;
    int remaining=(CALIBRATION_DURATION_MS-(millis()-start))/1000;
    M5.Lcd.fillRect(80,100,80,16,BLACK);
    M5.Lcd.setTextSize(2); M5.Lcd.setCursor(90,100);
    M5.Lcd.printf("%ds",remaining);
    delay(250); M5.update();
  }
  M5.Lcd.setTextSize(1);
  float avgMag=sumMag/samples;
  calMagnitudeThresholdHigh=constrain(avgMag*0.7f,0.15f,1.5f);
  calMagnitudeThresholdLow =constrain(avgMag*0.2f,0.05f,0.3f);
  calibrated=true;
  prefs.putFloat("cal_high",calMagnitudeThresholdHigh);
  prefs.putFloat("cal_low", calMagnitudeThresholdLow);
  prefs.putBool("calibrated",true);
  buzz_calibration();
  M5.Lcd.fillScreen(BLACK); M5.Lcd.setCursor(0,30);
  M5.Lcd.printf("Done!\nHigh: %.3f\nLow:  %.3f",
    calMagnitudeThresholdHigh,calMagnitudeThresholdLow);
  delay(2000);
}

// ─── Session ───────────────────────────────────────────────────────────────
void startSession(int subjectIndex) {
  sessionActive    = true;
  sessionPaused    = false;
  currentSubject   = subjectIndex;
  sessionStartTime = millis();
  streakStartTime  = millis();
  lastMovementTime = millis();
  totalPausedMs    = 0;
  totalRestMs      = 0;
  restBreakCount   = 0;
  restTimerExpired = false;
  focusScore=100; warningCount=0; sleepingCount=0;
  recoveryBonus=0; streakBonus=0; durationBonus=0;
  streakBonusEarned=0; distractionCount=0;
  currentState=STATE_READING; lastState=STATE_READING;
  inWarning=false; warningStartTime=0; lastSleepingBuzz=0;
  timelineCount=0; distractionLogCount=0;
  addTimelineEntry(STATE_READING);
  buzz_sessionStart();
  Serial.printf("[SESSION] Started: %s\n",subjects[subjectIndex]);
}

void endSession() {
  if (!sessionActive) return;
  if (sessionPaused) endRest(); // end any active rest first
  recalcFocusScore();
  unsigned long elapsed=getActiveSessionMs();
  buzz_sessionEnd();

  SessionRecord rec;
  rec.timestamp    =(uint32_t)(millis()/1000);
  rec.subjectIndex =currentSubject;
  rec.durationMs   =(uint32_t)elapsed;
  rec.restTimeMs   =(uint32_t)totalRestMs;
  rec.restBreaks   =(uint8_t)restBreakCount;
  rec.focusScore   =(int16_t)focusScore;
  rec.warningCount =(uint8_t)warningCount;
  rec.sleepingCount=(uint8_t)sleepingCount;
  rec.recoveryBonus=(int8_t)recoveryBonus;
  rec.streakBonus  =(int8_t)streakBonus;
  rec.durationBonus=(int8_t)durationBonus;
  appendSessionRecord(rec);

  Serial.println("[SESSION] ===== SUMMARY =====");
  Serial.printf("Subject: %s | Duration: %s | Score: %d\n",
    subjects[currentSubject],formatTime(elapsed).c_str(),focusScore);
  Serial.printf("Rest breaks: %d | Rest time: %s\n",
    restBreakCount,formatTime(totalRestMs).c_str());

  M5.Lcd.fillScreen(BLACK);
  M5.Lcd.setCursor(0,10); M5.Lcd.println("Session Complete");
  M5.Lcd.setCursor(0,28);
  M5.Lcd.printf("%s\n%s\n",subjects[currentSubject],formatTime(elapsed).c_str());
  M5.Lcd.setTextSize(3); M5.Lcd.setTextColor(GREEN,BLACK);
  M5.Lcd.printf(" %d\n",focusScore);
  M5.Lcd.setTextSize(1); M5.Lcd.setTextColor(WHITE,BLACK);
  M5.Lcd.printf("W:-%d S:-%d R:+%d\n",warningCount*3,sleepingCount*8,recoveryBonus);
  M5.Lcd.printf("Streak:+%d Dur:+%d\n",streakBonus,durationBonus);
  M5.Lcd.printf("Rest: %dx %s\n",restBreakCount,formatTime(totalRestMs).c_str());
  delay(4000);

  sessionActive=false; currentSubject=-1;
  currentScreen=SCREEN_HOME; homeMenuIdx=0;
  notificationActive=false;
}

// ─── Display Helpers ───────────────────────────────────────────────────────
void clearDisplay() { M5.Lcd.fillScreen(BLACK); M5.Lcd.setTextColor(WHITE,BLACK); }

void drawHeader(const char* t,uint16_t c=DARKGREY) {
  M5.Lcd.fillRect(0,0,240,20,c);
  M5.Lcd.setTextColor(BLACK,c); M5.Lcd.setTextSize(1);
  M5.Lcd.setCursor(4,6); M5.Lcd.print(t);
  M5.Lcd.setTextColor(WHITE,BLACK);
}

void drawFooter(const char* l,const char* r) {
  M5.Lcd.fillRect(0,118,240,16,DARKGREY);
  M5.Lcd.setTextColor(WHITE,DARKGREY); M5.Lcd.setTextSize(1);
  M5.Lcd.setCursor(2,121); M5.Lcd.print(l);
  M5.Lcd.setCursor(240-strlen(r)*6-2,121); M5.Lcd.print(r);
  M5.Lcd.setTextColor(WHITE,BLACK);
}

void drawProgressBar(int x,int y,int w,int h,float pct,uint16_t color) {
  M5.Lcd.drawRect(x,y,w,h,DARKGREY);
  int f=constrain((int)(pct*(w-2)),0,w-2);
  if (f>0) M5.Lcd.fillRect(x+1,y+1,f,h-2,color);
  if (f<w-2) M5.Lcd.fillRect(x+1+f,y+1,w-2-f,h-2,BLACK);
}

// ─── Screen Renderers ──────────────────────────────────────────────────────
void renderRestScreen() {
  clearDisplay();
  M5.Lcd.fillRect(0,0,240,20,NAVY);
  M5.Lcd.setTextColor(WHITE,NAVY); M5.Lcd.setTextSize(1);
  M5.Lcd.setCursor(4,6);
  M5.Lcd.printf("Resting | %s",subjects[currentSubject]);
  M5.Lcd.setTextColor(WHITE,BLACK);
  M5.Lcd.setCursor(0,28); M5.Lcd.setTextSize(1);

  unsigned long elapsed    = millis()-restTimerStart;
  unsigned long remaining  = (elapsed>=REST_DURATION_MS) ? 0 : REST_DURATION_MS-elapsed;
  float pct = min((float)elapsed/REST_DURATION_MS,1.0f);

  if (!restTimerExpired) {
    M5.Lcd.println("Rest time remaining:");
    M5.Lcd.setTextSize(2);
    M5.Lcd.printf(" %s\n",formatTime(remaining).c_str());
    M5.Lcd.setTextSize(1);
    drawProgressBar(0,70,240,10,pct,NAVY);
    M5.Lcd.setCursor(0,88);
    M5.Lcd.printf("Break #%d\n",restBreakCount);
    M5.Lcd.printf("Total rest: %s\n",formatTime(totalRestMs+(millis()-pauseStartTime)).c_str());
    M5.Lcd.setCursor(0,108);
    M5.Lcd.setTextColor(DARKGREY,BLACK);
    M5.Lcd.println("Tap REST tag to resume");
  } else {
    // Timer expired
    uint16_t fc=flashState?ORANGE:DARKGREY;
    M5.Lcd.fillRect(0,28,240,30,fc);
    M5.Lcd.setTextColor(BLACK,fc); M5.Lcd.setTextSize(2);
    M5.Lcd.setCursor(4,36); M5.Lcd.println("Rest Over!");
    M5.Lcd.setTextColor(WHITE,BLACK); M5.Lcd.setTextSize(1);
    M5.Lcd.setCursor(0,68);
    M5.Lcd.println("Tap REST tag to resume\nsession.");
    M5.Lcd.printf("\nBreak #%d done\n",restBreakCount);
  }
  M5.Lcd.setTextColor(WHITE,BLACK);
}

void renderSessionOverlay() {
  if (currentState==STATE_WARNING) {
    M5.Lcd.fillScreen(ORANGE);
    M5.Lcd.setTextColor(BLACK,ORANGE);
    M5.Lcd.setTextSize(2); M5.Lcd.setCursor(10,10); M5.Lcd.println("! WARNING !");
    M5.Lcd.setTextSize(1); M5.Lcd.setCursor(0,50);
    int rem=max(0,(int)((SLEEPING_TRIGGER_MS-(millis()-warningStartTime))/1000));
    M5.Lcd.printf("Move now!\nSleeping in: %ds\nScore: -3",rem);
    M5.Lcd.setCursor(0,118); M5.Lcd.print("[A] I'm awake!");
    return;
  }
  if (currentState==STATE_SLEEPING) {
    uint16_t fc=flashState?RED:MAROON;
    M5.Lcd.fillScreen(BLACK); M5.Lcd.fillRect(0,0,240,30,fc);
    M5.Lcd.setTextColor(WHITE,fc);
    M5.Lcd.setTextSize(2); M5.Lcd.setCursor(10,8); M5.Lcd.println("!! SLEEPING !!");
    M5.Lcd.setTextColor(WHITE,BLACK);
    M5.Lcd.setTextSize(1); M5.Lcd.setCursor(0,40);
    M5.Lcd.printf("Wake up!\nMove or press [A].\nScore: -%d",sleepingCount*8);
    M5.Lcd.setTextColor(DARKGREY,BLACK); M5.Lcd.setCursor(0,118);
    M5.Lcd.print("[A] Wake up!");
    M5.Lcd.setTextColor(WHITE,BLACK);
  }
}

void renderHome() {
  // Resting overlay
  if (sessionActive && sessionPaused) { renderRestScreen(); return; }
  // Warning/sleeping overlay
  if (sessionActive&&(currentState==STATE_WARNING||currentState==STATE_SLEEPING)) {
    renderSessionOverlay(); return;
  }

  clearDisplay();
  uint16_t hc=sessionActive?lcdStateColors[currentState]:DARKGREY;
  drawHeader(sessionActive
    ?(String("StudyAid | ")+stateNames[currentState]).c_str()
    :"StudyAid", hc);
  M5.Lcd.setCursor(0,24); M5.Lcd.setTextSize(1);

  if (sessionActive) {
    unsigned long elapsed  = getActiveSessionMs();
    unsigned long streakMs = millis()-streakStartTime;
    float streakPct=min((float)streakMs/DEEP_FOCUS_INTERVAL_MS,1.0f);
    M5.Lcd.printf("%s\n",subjects[currentSubject]);
    M5.Lcd.printf("Time: %s\n",formatTime(elapsed).c_str());
    M5.Lcd.printf("Score: %d  |  Dist: %d\n",focusScore,distractionCount);
    M5.Lcd.setTextColor(DARKGREY,BLACK);
    M5.Lcd.printf("W:-%d S:-%d R:+%d D:+%d\n",
      warningCount*3,sleepingCount*8,recoveryBonus,durationBonus);
    M5.Lcd.setTextColor(WHITE,BLACK);
    M5.Lcd.print("Streak:");
    drawProgressBar(58,82,110,8,streakPct,GREEN);
    M5.Lcd.setCursor(172,82); M5.Lcd.printf("x%d",streakBonusEarned);
    if (restBreakCount>0) {
      M5.Lcd.setTextColor(NAVY==BLACK?CYAN:CYAN,BLACK);
      M5.Lcd.setCursor(0,93);
      M5.Lcd.printf("Rest: %dx %s",restBreakCount,formatTime(totalRestMs).c_str());
      M5.Lcd.setTextColor(WHITE,BLACK);
    }
    if (notificationActive) {
      if (millis()-notificationStart<NOTIFICATION_DURATION_MS) {
        M5.Lcd.setTextColor(YELLOW,BLACK); M5.Lcd.setCursor(0,103);
        M5.Lcd.printf(">> %s",notificationMsg);
        M5.Lcd.setTextColor(WHITE,BLACK);
      } else { notificationActive=false; }
    }
    M5.Lcd.setTextColor(DARKGREY,BLACK); M5.Lcd.setCursor(0,113);
    M5.Lcd.print("WiFi: " WIFI_IP);
    M5.Lcd.setTextColor(WHITE,BLACK);
    drawFooter("[A] -","[B] End Session");
  } else {
    if (!calibrated) {
      M5.Lcd.setTextColor(ORANGE,BLACK); M5.Lcd.println("! Not calibrated");
      M5.Lcd.setTextColor(WHITE,BLACK);
    }
    M5.Lcd.println("No session\n");
    M5.Lcd.setTextColor(DARKGREY,BLACK);
    M5.Lcd.println("WiFi: " WIFI_IP "\n");
    M5.Lcd.setTextColor(WHITE,BLACK);
    const char* opts[]={"Start Session","Register Tag","Calibrate","Settings"};
    for (int i=0;i<4;i++) {
      M5.Lcd.setTextColor(i==homeMenuIdx?BLACK:DARKGREY,
                          i==homeMenuIdx?WHITE:BLACK);
      M5.Lcd.printf(" > %s\n",opts[i]);
    }
    M5.Lcd.setTextColor(WHITE,BLACK);
    drawFooter("[A] Cycle","[B] Select");
  }
}

void renderStartSession() {
  clearDisplay(); drawHeader("Start Session",NAVY);
  M5.Lcd.setTextSize(1); M5.Lcd.setCursor(0,26);
  M5.Lcd.println("Select subject:\n");
  for (int i=0;i<NUM_SUBJECTS;i++) {
    M5.Lcd.setTextColor(i==subjectSelectIdx?BLACK:WHITE,
                        i==subjectSelectIdx?WHITE:BLACK);
    M5.Lcd.printf(" %s\n",subjects[i]);
  }
  M5.Lcd.setTextColor(WHITE,BLACK);
  drawFooter("[A] Cycle / Back","[B] Start");
}

void renderRegisterTag() {
  clearDisplay(); drawHeader("Register NFC Tag",NAVY);
  M5.Lcd.setTextSize(1); M5.Lcd.setCursor(0,26);
  M5.Lcd.printf("Tags: %d/%d\n\n",tagCount,MAX_TAGS);
  // 5 subjects + Rest slot
  for (int i=0;i<=NUM_SUBJECTS;i++) {
    bool sel=(i==subjectSelectIdx);
    M5.Lcd.setTextColor(sel?BLACK:WHITE, sel?WHITE:BLACK);
    if (i<NUM_SUBJECTS)
      M5.Lcd.printf(" %s\n",subjects[i]);
    else {
      M5.Lcd.setTextColor(sel?BLACK:CYAN, sel?CYAN:BLACK);
      M5.Lcd.printf(" REST tag%s\n", hasRestTag?" (registered)":"");
    }
  }
  M5.Lcd.setTextColor(WHITE,BLACK);
  drawFooter("[A] Cycle / Back","[B] Scan");
}

void renderCalibrate() {
  clearDisplay(); drawHeader("Calibrate IMU",NAVY);
  M5.Lcd.setTextSize(1); M5.Lcd.setCursor(0,26);
  if (calibrated) {
    M5.Lcd.setTextColor(GREEN,BLACK); M5.Lcd.println("Calibrated\n");
    M5.Lcd.setTextColor(WHITE,BLACK);
    M5.Lcd.printf("High: %.3f\nLow:  %.3f\n",
      calMagnitudeThresholdHigh,calMagnitudeThresholdLow);
  } else {
    M5.Lcd.setTextColor(ORANGE,BLACK); M5.Lcd.println("Not calibrated\n");
    M5.Lcd.setTextColor(WHITE,BLACK);
    M5.Lcd.printf("Using IMU sensitivity\nsetting: %s\n",
      settingOptions[5][settings.imuSensitivity]);
  }
  M5.Lcd.println("\n[B] Start 20s calibration\n[A] Back to Home");
  drawFooter("[A] Back","[B] Calibrate");
}

void renderSettings() {
  clearDisplay(); drawHeader("Settings",NAVY);
  M5.Lcd.setTextSize(1); M5.Lcd.setCursor(0,22);

  // All 7 params + 2 resets = 9 items, show all
  for (int i=0;i<9;i++) {
    bool sel=(i==settingsParamIdx);
    if (i<7) {
      uint8_t val=0;
      switch(i){
        case 0: val=settings.warningTrigger;    break;
        case 1: val=settings.sleepTrigger;      break;
        case 2: val=settings.sleepBuzzInterval; break;
        case 3: val=settings.distrThreshold;    break;
        case 4: val=settings.deepFocusInterval; break;
        case 5: val=settings.imuSensitivity;    break;
        case 6: val=settings.restDuration;      break;
      }
      M5.Lcd.setTextColor(sel?BLACK:WHITE, sel?WHITE:BLACK);
      M5.Lcd.printf(" %-16s[%s]\n",
        settingLabels[i], val==0?"S":(val==1?"M":"L"));
    } else if (i==7) {
      M5.Lcd.setTextColor(sel?BLACK:ORANGE, sel?ORANGE:BLACK);
      M5.Lcd.println(" > Clear History");
    } else {
      M5.Lcd.setTextColor(sel?BLACK:RED, sel?RED:BLACK);
      M5.Lcd.println(" > Clear All Data");
    }
  }
  M5.Lcd.setTextColor(WHITE,BLACK);

  // Detail line for selected param
  if (settingsParamIdx<7) {
    uint8_t val=0;
    switch(settingsParamIdx){
      case 0: val=settings.warningTrigger;    break;
      case 1: val=settings.sleepTrigger;      break;
      case 2: val=settings.sleepBuzzInterval; break;
      case 3: val=settings.distrThreshold;    break;
      case 4: val=settings.deepFocusInterval; break;
      case 5: val=settings.imuSensitivity;    break;
      case 6: val=settings.restDuration;      break;
    }
    M5.Lcd.setTextColor(CYAN,BLACK); M5.Lcd.setCursor(0,111);
    M5.Lcd.printf("<%s>",settingOptions[settingsParamIdx][val]);
    M5.Lcd.setTextColor(WHITE,BLACK);
  }
  drawFooter("[A] Nav / Back","[B] Change");
}

void renderConfirmReset() {
  clearDisplay();
  uint16_t hc=(confirmResetType==1)?RED:ORANGE;
  drawHeader(confirmResetType==1?"Clear All Data?":"Clear History?",hc);
  M5.Lcd.setTextSize(1); M5.Lcd.setCursor(0,30);
  if (confirmResetType==1) {
    M5.Lcd.println("Erases:\n- Session history\n- Calibration\n- NFC tags\n- Settings\n\nDevice restarts.");
  } else {
    M5.Lcd.println("Erases all saved\nsession history.\n\nCalibration and\ntags kept.");
  }
  drawFooter("[A] Cancel","[B] Confirm");
}

void renderCurrentScreen() {
  flashState=!flashState;
  switch(currentScreen) {
    case SCREEN_HOME:          renderHome();          break;
    case SCREEN_START_SESSION: renderStartSession();  break;
    case SCREEN_REGISTER_TAG:  renderRegisterTag();   break;
    case SCREEN_CALIBRATE:     renderCalibrate();     break;
    case SCREEN_SETTINGS:      renderSettings();      break;
    case SCREEN_CONFIRM_RESET: renderConfirmReset();  break;
  }
}

// ─── Button Handlers ───────────────────────────────────────────────────────
void handleBtnA() {
  // Wake from sleeping/warning
  if (sessionActive&&!sessionPaused&&
      (currentState==STATE_SLEEPING||currentState==STATE_WARNING)) {
    handleRecovery(); lastDisplayRefresh=0; return;
  }

  switch(currentScreen) {
    case SCREEN_HOME:
      if (!sessionActive) homeMenuIdx=(homeMenuIdx+1)%4;
      break;

    case SCREEN_START_SESSION:
      // Cycle subjects; wrap past last = back to Home
      subjectSelectIdx++;
      if (subjectSelectIdx>=NUM_SUBJECTS) {
        subjectSelectIdx=0; currentScreen=SCREEN_HOME;
      }
      break;

    case SCREEN_REGISTER_TAG:
      // Cycle subjects + REST slot; wrap = back to Home
      subjectSelectIdx++;
      if (subjectSelectIdx>NUM_SUBJECTS) {
        subjectSelectIdx=0; currentScreen=SCREEN_HOME;
      }
      break;

    case SCREEN_CALIBRATE:
      currentScreen=SCREEN_HOME; break;

    case SCREEN_SETTINGS:
      // Cycle params; wrap past last = back to Home
      settingsParamIdx++;
      if (settingsParamIdx>=9) {
        settingsParamIdx=0; currentScreen=SCREEN_HOME;
      }
      break;

    case SCREEN_CONFIRM_RESET:
      currentScreen=SCREEN_SETTINGS; break;
  }
  lastDisplayRefresh=0;
}

void handleBtnB() {
  // Block during warning/sleeping (not resting)
  if (sessionActive&&!sessionPaused&&
      (currentState==STATE_SLEEPING||currentState==STATE_WARNING)) return;

  switch(currentScreen) {
    case SCREEN_HOME:
      if (sessionActive) {
        endSession();
      } else {
        switch(homeMenuIdx) {
          case 0: currentScreen=SCREEN_START_SESSION; subjectSelectIdx=0; break;
          case 1: currentScreen=SCREEN_REGISTER_TAG;  subjectSelectIdx=0; break;
          case 2: currentScreen=SCREEN_CALIBRATE;     break;
          case 3: currentScreen=SCREEN_SETTINGS; settingsParamIdx=0; break;
        }
        homeMenuIdx=0;
      }
      break;

    case SCREEN_START_SESSION:
      if (!sessionActive) {
        startSession(subjectSelectIdx);
        currentScreen=SCREEN_HOME; homeMenuIdx=0;
      }
      break;

    case SCREEN_REGISTER_TAG:
      registerTagFlow(subjectSelectIdx); break;

    case SCREEN_CALIBRATE:
      runCalibration(); currentScreen=SCREEN_HOME; break;

    case SCREEN_SETTINGS:
      if (settingsParamIdx<7) {
        uint8_t* val=nullptr;
        switch(settingsParamIdx){
          case 0: val=&settings.warningTrigger;    break;
          case 1: val=&settings.sleepTrigger;      break;
          case 2: val=&settings.sleepBuzzInterval; break;
          case 3: val=&settings.distrThreshold;    break;
          case 4: val=&settings.deepFocusInterval; break;
          case 5: val=&settings.imuSensitivity;    break;
          case 6: val=&settings.restDuration;      break;
        }
        *val=(*val+1)%3;
        applySettings();
        saveSettingsToNVS();
        buzz_confirm();
      } else if (settingsParamIdx==7) {
        confirmResetType=0; currentScreen=SCREEN_CONFIRM_RESET;
      } else {
        confirmResetType=1; currentScreen=SCREEN_CONFIRM_RESET;
      }
      break;

    case SCREEN_CONFIRM_RESET:
      if (confirmResetType==0) {
        clearHistoryNVS();
        historyCount=0;
        currentScreen=SCREEN_HOME;
        showNotification("History cleared!");
        buzz_confirm();
      } else {
        clearAllNVS();
      }
      break;
  }
  lastDisplayRefresh=0;
}

// ─── Web Server ────────────────────────────────────────────────────────────
void setupWebServer() {
  server.on("/", HTTP_GET, [](AsyncWebServerRequest* req) {
    req->send(200,"text/html",getDashboardHTML());
  });

  server.on("/data", HTTP_GET, [](AsyncWebServerRequest* req) {
    StaticJsonDocument<2048> doc;
    doc["sessionActive"]    = sessionActive;
    doc["sessionPaused"]    = sessionPaused;
    doc["state"]            = sessionPaused ? "Resting" : stateNames[currentState];
    doc["stateColor"]       = sessionPaused ? "#3F51B5" : stateColorsHex[currentState];
    doc["focusScore"]       = focusScore;
    doc["distractionCount"] = distractionCount;
    doc["warningCount"]     = warningCount;
    doc["sleepingCount"]    = sleepingCount;
    doc["recoveryBonus"]    = recoveryBonus;
    doc["streakBonus"]      = streakBonus;
    doc["durationBonus"]    = durationBonus;
    doc["streakBonusEarned"]= streakBonusEarned;
    doc["restBreakCount"]   = restBreakCount;
    doc["totalRestMs"]      = totalRestMs + (sessionPaused ? millis()-pauseStartTime : 0);
    if (sessionActive) {
      unsigned long el=getActiveSessionMs();
      unsigned long st=millis()-streakStartTime;
      doc["subject"]         = subjects[currentSubject];
      doc["elapsedMs"]       = el;
      doc["elapsedStr"]      = formatTime(el);
      doc["streakPct"]       = min((float)st/DEEP_FOCUS_INTERVAL_MS,1.0f);
      doc["warningSecsLeft"] = inWarning
        ? max(0,(int)((SLEEPING_TRIGGER_MS-(millis()-warningStartTime))/1000)) : -1;
      if (sessionPaused) {
        unsigned long restEl=millis()-restTimerStart;
        unsigned long restRem=(restEl>=REST_DURATION_MS)?0:REST_DURATION_MS-restEl;
        doc["restSecsLeft"]  = (int)(restRem/1000);
        doc["restTimerExpired"]=restTimerExpired;
      }
    }
    JsonArray tl=doc.createNestedArray("timeline");
    for (int i=0;i<timelineCount;i++) {
      JsonObject e=tl.createNestedObject();
      e["t"]=timeline[i].timestamp; e["s"]=timeline[i].state;
    }
    JsonArray dl=doc.createNestedArray("distractions");
    for (int i=0;i<distractionLogCount;i++) {
      JsonObject e=dl.createNestedObject();
      e["t"]=distractionLog[i].timestamp;
      e["type"]=distractionLog[i].type;
      e["impact"]=distractionLog[i].scoreImpact;
    }
    String out; serializeJson(doc,out);
    req->send(200,"application/json",out);
  });

  server.on("/history", HTTP_GET, [](AsyncWebServerRequest* req) {
    StaticJsonDocument<4096> doc;
    JsonArray arr=doc.createNestedArray("sessions");
    for (int i=0;i<historyCount;i++) {
      JsonObject s=arr.createNestedObject();
      s["subject"]      = subjects[sessionHistory[i].subjectIndex];
      s["durationMs"]   = sessionHistory[i].durationMs;
      s["durationStr"]  = formatTime(sessionHistory[i].durationMs);
      s["restTimeMs"]   = sessionHistory[i].restTimeMs;
      s["restTimeStr"]  = formatTime(sessionHistory[i].restTimeMs);
      s["restBreaks"]   = sessionHistory[i].restBreaks;
      s["focusScore"]   = sessionHistory[i].focusScore;
      s["warningCount"] = sessionHistory[i].warningCount;
      s["sleepingCount"]= sessionHistory[i].sleepingCount;
      s["recoveryBonus"]= sessionHistory[i].recoveryBonus;
      s["streakBonus"]  = sessionHistory[i].streakBonus;
      s["durationBonus"]= sessionHistory[i].durationBonus;
    }
    String out; serializeJson(doc,out);
    req->send(200,"application/json",out);
  });

  server.on("/settings", HTTP_GET, [](AsyncWebServerRequest* req) {
    StaticJsonDocument<256> doc;
    doc["warningTrigger"]   = settings.warningTrigger;
    doc["sleepTrigger"]     = settings.sleepTrigger;
    doc["sleepBuzzInterval"]= settings.sleepBuzzInterval;
    doc["distrThreshold"]   = settings.distrThreshold;
    doc["deepFocusInterval"]= settings.deepFocusInterval;
    doc["imuSensitivity"]   = settings.imuSensitivity;
    doc["restDuration"]     = settings.restDuration;
    String out; serializeJson(doc,out);
    req->send(200,"application/json",out);
  });

  server.on("/settings", HTTP_POST,
    [](AsyncWebServerRequest* req){},nullptr,
    [](AsyncWebServerRequest* req,uint8_t* data,size_t len,size_t,size_t){
      StaticJsonDocument<256> doc;
      if (deserializeJson(doc,data,len)==DeserializationError::Ok) {
        settings.warningTrigger    = constrain((int)doc["warningTrigger"],   0,2);
        settings.sleepTrigger      = constrain((int)doc["sleepTrigger"],     0,2);
        settings.sleepBuzzInterval = constrain((int)doc["sleepBuzzInterval"],0,2);
        settings.distrThreshold    = constrain((int)doc["distrThreshold"],   0,2);
        settings.deepFocusInterval = constrain((int)doc["deepFocusInterval"],0,2);
        settings.imuSensitivity    = constrain((int)doc["imuSensitivity"],   0,2);
        settings.restDuration      = constrain((int)doc["restDuration"],     0,2);
        applySettings(); saveSettingsToNVS();
        req->send(200,"application/json","{\"ok\":true}");
      } else {
        req->send(400,"application/json","{\"error\":\"invalid json\"}");
      }
    }
  );

  server.on("/reset/history", HTTP_POST, [](AsyncWebServerRequest* req) {
    clearHistoryNVS(); historyCount=0;
    req->send(200,"application/json","{\"ok\":true}");
  });

  server.on("/reset/all", HTTP_POST, [](AsyncWebServerRequest* req) {
    req->send(200,"application/json","{\"ok\":true}");
    delay(300); clearAllNVS();
  });

  server.begin();
}

// ─── Dashboard HTML ────────────────────────────────────────────────────────
String getDashboardHTML() {
  return R"rawhtml(
<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width,initial-scale=1.0">
<title>StudyAid Dashboard</title>
<style>
*{box-sizing:border-box;margin:0;padding:0}
body{font-family:-apple-system,BlinkMacSystemFont,'Segoe UI',sans-serif;background:#f5f5f5;color:#333}
.header{background:#fff;border-bottom:2px solid #e0e0e0;padding:14px 24px;display:flex;align-items:center;justify-content:space-between}
.header h1{font-size:20px;font-weight:700}
.state-badge{padding:5px 14px;border-radius:20px;font-size:12px;font-weight:600;color:#fff;transition:background .3s}
.tabs{display:flex;background:#fff;border-bottom:1px solid #e0e0e0}
.tab{padding:11px 20px;cursor:pointer;font-size:13px;font-weight:500;color:#666;border-bottom:3px solid transparent}
.tab.active{color:#1976D2;border-bottom-color:#1976D2}
.page{display:none;padding:16px;max-width:900px;margin:0 auto}
.page.active{display:block}
.cards{display:grid;grid-template-columns:repeat(3,1fr);gap:14px;margin-bottom:16px}
.card{background:#fff;border-radius:10px;padding:16px;box-shadow:0 1px 4px rgba(0,0,0,.08)}
.card .label{font-size:11px;color:#888;text-transform:uppercase;letter-spacing:.5px;margin-bottom:6px}
.card .value{font-size:32px;font-weight:700;line-height:1}
.card .sub{font-size:11px;color:#aaa;margin-top:3px}
.green{color:#4CAF50}.yellow{color:#FF9800}.red{color:#F44336}
.section{background:#fff;border-radius:10px;padding:16px;box-shadow:0 1px 4px rgba(0,0,0,.08);margin-bottom:16px}
.section h3{font-size:12px;font-weight:600;color:#555;text-transform:uppercase;letter-spacing:.5px;margin-bottom:12px}
.score-bar{display:flex;height:26px;border-radius:5px;overflow:hidden;margin-bottom:8px}
.score-bar div{display:flex;align-items:center;justify-content:center;font-size:10px;font-weight:600;color:#fff;min-width:0;overflow:hidden;transition:width .5s}
.bar-base{background:#4CAF50}.bar-warn{background:#FF9800}.bar-sleep{background:#F44336}
.bar-recovery{background:#2196F3}.bar-streak{background:#9C27B0}.bar-duration{background:#00BCD4}
.legend{display:flex;flex-wrap:wrap;gap:8px;margin-top:6px}
.legend-item{display:flex;align-items:center;gap:4px;font-size:11px;color:#666}
.legend-dot{width:8px;height:8px;border-radius:50%}
.streak-track{background:#e0e0e0;border-radius:4px;height:8px;overflow:hidden;margin:6px 0}
.streak-fill{background:#9C27B0;height:100%;border-radius:4px;transition:width .5s}
.rest-bar-track{background:#e0e0e0;border-radius:4px;height:8px;overflow:hidden;margin:6px 0}
.rest-bar-fill{background:#3F51B5;height:100%;border-radius:4px;transition:width .5s}
.rest-card{background:#E8EAF6;border:1px solid #3F51B5;border-radius:10px;padding:12px;margin-bottom:16px;text-align:center}
.rest-card h3{color:#3F51B5;font-size:14px;margin-bottom:8px}
.rest-timer{font-size:32px;font-weight:700;color:#3F51B5}
table{width:100%;border-collapse:collapse;font-size:12px}
th{text-align:left;padding:8px 10px;font-size:11px;color:#888;text-transform:uppercase;border-bottom:2px solid #f0f0f0}
td{padding:8px 10px;border-bottom:1px solid #f5f5f5}
tr:hover td{background:#fafafa}
.badge{display:inline-block;padding:2px 7px;border-radius:8px;font-size:10px;font-weight:600}
.badge-warn{background:#FFF3E0;color:#E65100}.badge-sleep{background:#FFEBEE;color:#B71C1C}
.no-session{text-align:center;padding:32px;color:#aaa}
.chart-wrap{position:relative;height:180px}
canvas.chart{width:100%!important;height:180px!important}
.timeline-canvas{width:100%;height:50px;border-radius:4px;background:#f9f9f9;display:block}
.refresh-dot{width:7px;height:7px;border-radius:50%;background:#4CAF50;display:inline-block;margin-right:5px;animation:pulse 2s infinite}
@keyframes pulse{0%,100%{opacity:1}50%{opacity:.3}}
.setting-row{display:flex;align-items:center;justify-content:space-between;padding:10px 0;border-bottom:1px solid #f5f5f5}
.setting-label{font-size:13px;font-weight:500}
.setting-options{display:flex;gap:6px}
.opt-btn{padding:4px 10px;border-radius:12px;font-size:11px;font-weight:600;cursor:pointer;border:1.5px solid #e0e0e0;background:#fff;color:#666}
.opt-btn.active{background:#1976D2;color:#fff;border-color:#1976D2}
.save-btn{display:block;width:100%;padding:10px;background:#1976D2;color:#fff;border:none;border-radius:8px;font-size:14px;font-weight:600;cursor:pointer;margin-top:14px}
.reset-section{margin-top:16px;padding-top:16px;border-top:2px solid #f0f0f0;display:flex;gap:10px;flex-wrap:wrap}
.reset-btn{padding:8px 18px;border-radius:8px;font-size:13px;font-weight:600;cursor:pointer;border:none}
.reset-hist{background:#FFF3E0;color:#E65100}.reset-all{background:#FFEBEE;color:#B71C1C}
@media(max-width:600px){.cards{grid-template-columns:1fr 1fr}.card .value{font-size:26px}}
</style>
</head>
<body>
<div class="header">
  <div>
    <h1>📚 StudyAid</h1>
    <div style="font-size:11px;color:#aaa;margin-top:1px">
      <span class="refresh-dot"></span>Live Dashboard
    </div>
  </div>
  <div id="stateBadge" class="state-badge" style="background:#9E9E9E">--</div>
</div>
<div class="tabs">
  <div class="tab active" onclick="switchTab('live')">Live Session</div>
  <div class="tab" onclick="switchTab('history')">History</div>
  <div class="tab" onclick="switchTab('settings')">Settings</div>
</div>

<!-- LIVE -->
<div id="pageLive" class="page active">
  <div id="noSession" class="section no-session" style="display:none">
    <div style="font-size:40px;margin-bottom:8px">⏸️</div>
    <div>No active session</div>
    <div style="font-size:12px;margin-top:4px;color:#bbb">Start a session on the device or tap a registered NFC tag</div>
  </div>
  <div id="restCard" class="rest-card" style="display:none">
    <h3>🛋️ Resting</h3>
    <div class="rest-timer" id="restTimer">--</div>
    <div style="font-size:12px;color:#3F51B5;margin-top:4px" id="restStatus"></div>
    <div class="rest-bar-track"><div class="rest-bar-fill" id="restBarFill" style="width:0%"></div></div>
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
        <div class="value" style="font-size:26px" id="sessionTime">--</div>
        <div class="sub" id="subjectName"></div>
      </div>
      <div class="card">
        <div class="label">Distractions</div>
        <div class="value" id="distrCount">--</div>
        <div class="sub" id="distrBreakdown"></div>
      </div>
    </div>
    <div class="cards" style="grid-template-columns:1fr 1fr">
      <div class="card">
        <div class="label">Rest Breaks</div>
        <div class="value" style="font-size:28px" id="restBreaks">0</div>
        <div class="sub" id="restTotal"></div>
      </div>
      <div class="card">
        <div class="label">Focus Streak</div>
        <div class="value" style="font-size:28px" id="streakCount">0x</div>
        <div class="sub" id="streakLabel"></div>
      </div>
    </div>
    <div class="section">
      <h3>Score Breakdown</h3>
      <div class="score-bar" id="scoreBar"></div>
      <div class="legend">
        <div class="legend-item"><div class="legend-dot" style="background:#4CAF50"></div>Base</div>
        <div class="legend-item"><div class="legend-dot" style="background:#FF9800"></div>Warning</div>
        <div class="legend-item"><div class="legend-dot" style="background:#F44336"></div>Sleeping</div>
        <div class="legend-item"><div class="legend-dot" style="background:#2196F3"></div>Recovery</div>
        <div class="legend-item"><div class="legend-dot" style="background:#9C27B0"></div>Streak</div>
        <div class="legend-item"><div class="legend-dot" style="background:#00BCD4"></div>Duration</div>
      </div>
    </div>
    <div class="section">
      <h3>Streak Progress — Next +5</h3>
      <div class="streak-track"><div class="streak-fill" id="streakFill" style="width:0%"></div></div>
    </div>
    <div class="section">
      <h3>State Timeline</h3>
      <canvas class="timeline-canvas" id="timelineCanvas"></canvas>
      <div class="legend" style="margin-top:8px">
        <div class="legend-item"><div class="legend-dot" style="background:#4CAF50"></div>Active</div>
        <div class="legend-item"><div class="legend-dot" style="background:#00BCD4"></div>Reading</div>
        <div class="legend-item"><div class="legend-dot" style="background:#FF9800"></div>Warning</div>
        <div class="legend-item"><div class="legend-dot" style="background:#F44336"></div>Sleeping</div>
      </div>
    </div>
    <div class="section">
      <h3>Distraction Log</h3>
      <table><thead><tr><th>Time</th><th>Type</th><th>Impact</th></tr></thead>
      <tbody id="distrTable"></tbody></table>
    </div>
  </div>
</div>

<!-- HISTORY -->
<div id="pageHistory" class="page">
  <div class="section">
    <h3>Past Sessions</h3>
    <table><thead><tr><th>#</th><th>Subject</th><th>Duration</th><th>Score</th><th>Warn</th><th>Sleep</th><th>Rest</th></tr></thead>
    <tbody id="historyTable"></tbody></table>
  </div>
  <div class="section">
    <h3>Study Time by Subject (minutes)</h3>
    <div class="chart-wrap"><canvas class="chart" id="subjectChart"></canvas></div>
  </div>
  <div class="section">
    <h3>Focus Score Trend</h3>
    <div class="chart-wrap"><canvas class="chart" id="scoreChart"></canvas></div>
  </div>
</div>

<!-- SETTINGS -->
<div id="pageSettings" class="page">
  <div class="section">
    <h3>Parameters</h3>
    <div id="settingsRows"></div>
    <button class="save-btn" onclick="saveSettings()">Save Settings</button>
  </div>
  <div class="section">
    <h3>Reset</h3>
    <div class="reset-section">
      <button class="reset-btn reset-hist" onclick="resetHistory()">Clear Session History</button>
      <button class="reset-btn reset-all"  onclick="resetAll()">Clear All Data</button>
    </div>
    <div style="font-size:11px;color:#aaa;margin-top:10px">
      Clear All erases history, calibration, tags and settings. Device restarts.
    </div>
  </div>
</div>

<script>
const stateColorMap=['#4CAF50','#00BCD4','#FF9800','#F44336'];

function switchTab(t){
  document.querySelectorAll('.tab').forEach((el,i)=>
    el.classList.toggle('active',['live','history','settings'][i]===t));
  ['pageLive','pageHistory','pageSettings'].forEach((id,i)=>
    document.getElementById(id).classList.toggle('active',['live','history','settings'][i]===t));
  if(t==='history') loadHistory();
  if(t==='settings') loadSettings();
}

function msToStr(ms){
  let s=Math.floor(ms/1000),m=Math.floor(s/60),h=Math.floor(m/60);
  s%=60;m%=60;
  return h>0
    ?`${String(h).padStart(2,'0')}:${String(m).padStart(2,'0')}:${String(s).padStart(2,'0')}`
    :`${String(m).padStart(2,'0')}:${String(s).padStart(2,'0')}`;
}

function scoreClass(s){return s>=80?'green':s>=50?'yellow':'red'}

let prevScore=null;
async function fetchLive(){
  try{
    const d=await(await fetch('/data')).json();
    const badge=document.getElementById('stateBadge');
    badge.textContent=d.state; badge.style.background=d.stateColor;

    if(!d.sessionActive){
      document.getElementById('noSession').style.display='block';
      document.getElementById('sessionContent').style.display='none';
      document.getElementById('restCard').style.display='none';
      return;
    }
    document.getElementById('noSession').style.display='none';

    // Rest card
    const restCard=document.getElementById('restCard');
    if(d.sessionPaused){
      restCard.style.display='block';
      const expired=d.restTimerExpired;
      const secsLeft=d.restSecsLeft||0;
      document.getElementById('restTimer').textContent=
        expired?'Time\'s up!':msToStr(secsLeft*1000);
      document.getElementById('restStatus').textContent=
        expired?'Tap REST tag to resume':'Tap REST tag to resume early';
      // Progress bar fills as rest time passes
      const totalRestSecs=(d.totalRestMs||0)/1000;
      document.getElementById('restBarFill').style.width=
        expired?'100%':Math.round((1-secsLeft/(secsLeft+totalRestSecs))*100)+'%';
    } else {
      restCard.style.display='none';
    }

    document.getElementById('sessionContent').style.display='block';

    // Score
    const sc=document.getElementById('focusScore');
    sc.textContent=d.focusScore; sc.className='value '+scoreClass(d.focusScore);
    if(prevScore!==null&&d.focusScore!==prevScore){
      const diff=d.focusScore-prevScore;
      document.getElementById('scoreChange').textContent=(diff>0?'+':'')+diff+' pts';
    }
    prevScore=d.focusScore;

    document.getElementById('sessionTime').textContent=d.elapsedStr||'--';
    document.getElementById('subjectName').textContent=d.subject||'';
    document.getElementById('distrCount').textContent=d.distractionCount;
    document.getElementById('distrBreakdown').textContent=
      `Warn: ${d.warningCount}  Sleep: ${d.sleepingCount}`;

    // Rest info
    document.getElementById('restBreaks').textContent=d.restBreakCount||0;
    document.getElementById('restTotal').textContent=
      d.totalRestMs?msToStr(d.totalRestMs):'No rest yet';

    // Streak
    document.getElementById('streakCount').textContent=(d.streakBonusEarned||0)+'x';
    const pct=Math.round((d.streakPct||0)*100);
    document.getElementById('streakLabel').textContent=pct+'% to next +5';
    document.getElementById('streakFill').style.width=pct+'%';

    // Score bar
    const total=120,base=Math.max(0,100-d.warningCount*3-d.sleepingCount*8);
    const wW=Math.min(d.warningCount*3,50),sW=Math.min(d.sleepingCount*8,50);
    const rW=d.recoveryBonus,stW=d.streakBonus,dW=d.durationBonus;
    document.getElementById('scoreBar').innerHTML=`
      <div class="bar-base"     style="width:${base/total*100}%">${base>10?'Base':''}</div>
      ${wW?`<div class="bar-warn"     style="width:${wW/total*100}%">${wW>5?'-'+wW:''}</div>`:''}
      ${sW?`<div class="bar-sleep"    style="width:${sW/total*100}%">${sW>5?'-'+sW:''}</div>`:''}
      ${rW?`<div class="bar-recovery" style="width:${rW/total*100}%">${rW>3?'+'+rW:''}</div>`:''}
      ${stW?`<div class="bar-streak"  style="width:${stW/total*100}%">${stW>3?'+'+stW:''}</div>`:''}
      ${dW?`<div class="bar-duration" style="width:${dW/total*100}%">${dW>3?'+'+dW:''}</div>`:''}`;

    drawTimeline(d.timeline,d.elapsedMs);

    const tbody=document.getElementById('distrTable');
    tbody.innerHTML='';
    if(!d.distractions?.length){
      tbody.innerHTML='<tr><td colspan="3" style="color:#aaa;text-align:center">None yet</td></tr>';
    } else {
      d.distractions.slice().reverse().forEach(e=>{
        const tr=document.createElement('tr');
        tr.innerHTML=`<td>${msToStr(e.t)}</td>
          <td><span class="badge ${e.type===0?'badge-warn':'badge-sleep'}">${e.type===0?'Warning':'Sleeping'}</span></td>
          <td style="color:#F44336">${e.impact}</td>`;
        tbody.appendChild(tr);
      });
    }
  }catch(e){console.warn(e)}
}

function drawTimeline(entries,totalMs){
  const canvas=document.getElementById('timelineCanvas');
  if(!canvas||!entries||entries.length<1) return;
  const ctx=canvas.getContext('2d');
  const W=canvas.offsetWidth,H=canvas.offsetHeight;
  canvas.width=W*devicePixelRatio; canvas.height=H*devicePixelRatio;
  ctx.scale(devicePixelRatio,devicePixelRatio);
  const dur=totalMs||1;
  ctx.clearRect(0,0,W,H);
  for(let i=0;i<entries.length-1;i++){
    ctx.fillStyle=stateColorMap[entries[i].s]||'#9E9E9E';
    ctx.fillRect(entries[i].t/dur*W,3,Math.max((entries[i+1].t-entries[i].t)/dur*W,2),H-6);
  }
  if(entries.length>0){
    const last=entries[entries.length-1];
    ctx.fillStyle=stateColorMap[last.s]||'#9E9E9E';
    ctx.fillRect(last.t/dur*W,3,W-last.t/dur*W,H-6);
  }
}

// ── Canvas Charts ─────────────────────────────────────────────────────────
if(!CanvasRenderingContext2D.prototype.roundRect){
  CanvasRenderingContext2D.prototype.roundRect=function(x,y,w,h,r){
    this.beginPath();this.moveTo(x+r,y);this.lineTo(x+w-r,y);
    this.arcTo(x+w,y,x+w,y+r,r);this.lineTo(x+w,y+h-r);
    this.arcTo(x+w,y+h,x+w-r,y+h,r);this.lineTo(x+r,y+h);
    this.arcTo(x,y+h,x,y+h-r,r);this.lineTo(x,y+r);
    this.arcTo(x,y,x+r,y,r);this.closePath();return this;
  };
}

function drawBarChart(id,labels,data,colors){
  const canvas=document.getElementById(id);
  if(!canvas||!data.length) return;
  const ctx=canvas.getContext('2d');
  const W=canvas.offsetWidth,H=canvas.offsetHeight;
  canvas.width=W*devicePixelRatio; canvas.height=H*devicePixelRatio;
  ctx.scale(devicePixelRatio,devicePixelRatio);
  ctx.clearRect(0,0,W,H);
  const max=Math.max(...data,1);
  const pad={top:10,right:10,bottom:30,left:40};
  const chartW=W-pad.left-pad.right,chartH=H-pad.top-pad.bottom;
  const gap=chartW/data.length,barW=Math.max(gap*0.6,4);
  ctx.strokeStyle='#e0e0e0';ctx.lineWidth=1;
  ctx.beginPath();ctx.moveTo(pad.left,pad.top);ctx.lineTo(pad.left,pad.top+chartH);ctx.stroke();
  data.forEach((v,i)=>{
    const x=pad.left+gap*i+(gap-barW)/2,barH=v/max*chartH,y=pad.top+chartH-barH;
    ctx.fillStyle=colors[i%colors.length];
    ctx.roundRect(x,y,barW,barH,3);ctx.fill();
    ctx.fillStyle='#666';ctx.font='10px sans-serif';ctx.textAlign='center';
    ctx.fillText(labels[i].substring(0,6),x+barW/2,H-pad.bottom+14);
    if(barH>14){ctx.fillStyle='#fff';ctx.font='bold 10px sans-serif';ctx.fillText(v,x+barW/2,y+12);}
  });
  ctx.fillStyle='#999';ctx.font='9px sans-serif';ctx.textAlign='right';
  [0,0.5,1].forEach(f=>{
    const y=pad.top+chartH*(1-f);
    ctx.fillText(Math.round(max*f),pad.left-4,y+3);
    ctx.strokeStyle='#f0f0f0';ctx.lineWidth=1;
    ctx.beginPath();ctx.moveTo(pad.left,y);ctx.lineTo(W-pad.right,y);ctx.stroke();
  });
}

function drawLineChart(id,labels,data){
  const canvas=document.getElementById(id);
  if(!canvas||data.length<2) return;
  const ctx=canvas.getContext('2d');
  const W=canvas.offsetWidth,H=canvas.offsetHeight;
  canvas.width=W*devicePixelRatio; canvas.height=H*devicePixelRatio;
  ctx.scale(devicePixelRatio,devicePixelRatio);
  ctx.clearRect(0,0,W,H);
  const max=120,min=0;
  const pad={top:10,right:10,bottom:30,left:40};
  const chartW=W-pad.left-pad.right,chartH=H-pad.top-pad.bottom;
  const xStep=chartW/(data.length-1),yScale=chartH/(max-min);
  const px=i=>pad.left+i*xStep,py=v=>pad.top+chartH-(v-min)*yScale;
  [0,50,80,120].forEach(v=>{
    ctx.strokeStyle=v===0?'#e0e0e0':'#f5f5f5';ctx.lineWidth=1;
    ctx.beginPath();ctx.moveTo(pad.left,py(v));ctx.lineTo(W-pad.right,py(v));ctx.stroke();
    ctx.fillStyle='#999';ctx.font='9px sans-serif';ctx.textAlign='right';
    ctx.fillText(v,pad.left-4,py(v)+3);
  });
  ctx.beginPath();ctx.moveTo(px(0),py(data[0]));
  data.forEach((v,i)=>{if(i>0)ctx.lineTo(px(i),py(v));});
  ctx.lineTo(px(data.length-1),py(min));ctx.lineTo(px(0),py(min));ctx.closePath();
  ctx.fillStyle='rgba(25,118,210,.08)';ctx.fill();
  ctx.beginPath();ctx.moveTo(px(0),py(data[0]));
  data.forEach((v,i)=>{if(i>0)ctx.lineTo(px(i),py(v));});
  ctx.strokeStyle='#1976D2';ctx.lineWidth=2;ctx.stroke();
  data.forEach((v,i)=>{
    ctx.beginPath();ctx.arc(px(i),py(v),4,0,Math.PI*2);
    ctx.fillStyle='#1976D2';ctx.fill();
    ctx.fillStyle='#666';ctx.font='9px sans-serif';ctx.textAlign='center';
    ctx.fillText(labels[i],px(i),H-pad.bottom+12);
  });
}

// ── History ────────────────────────────────────────────────────────────────
async function loadHistory(){
  try{
    const d=await(await fetch('/history')).json();
    const sessions=d.sessions||[];
    const tbody=document.getElementById('historyTable');
    tbody.innerHTML='';
    if(!sessions.length){
      tbody.innerHTML='<tr><td colspan="7" style="color:#aaa;text-align:center">No sessions yet</td></tr>';
    } else {
      sessions.slice().reverse().forEach((s,i)=>{
        const sc=s.focusScore>=80?'#4CAF50':s.focusScore>=50?'#FF9800':'#F44336';
        const tr=document.createElement('tr');
        tr.innerHTML=`<td>${sessions.length-i}</td><td>${s.subject}</td>
          <td>${s.durationStr}</td>
          <td style="color:${sc};font-weight:700">${s.focusScore}</td>
          <td>${s.warningCount}</td><td>${s.sleepingCount}</td>
          <td>${s.restBreaks}x ${s.restTimeStr}</td>`;
        tbody.appendChild(tr);
      });
    }
    const totals={};
    sessions.forEach(s=>totals[s.subject]=(totals[s.subject]||0)+s.durationMs/60000);
    const sLabels=Object.keys(totals),sData=sLabels.map(k=>Math.round(totals[k]));
    drawBarChart('subjectChart',sLabels,sData,['#4CAF50','#2196F3','#FF9800','#9C27B0','#00BCD4']);
    const scLabels=sessions.map((_,i)=>`#${i+1}`),scData=sessions.map(s=>s.focusScore);
    drawLineChart('scoreChart',scLabels,scData);
  }catch(e){console.warn(e)}
}

// ── Settings ───────────────────────────────────────────────────────────────
const PARAM_DEFS=[
  {key:'warningTrigger',   label:'Warning Trigger',     opts:['Short (30s)','Medium (60s)','Long (120s)']},
  {key:'sleepTrigger',     label:'Sleep Trigger',        opts:['Short (15s)','Medium (30s)','Long (60s)']},
  {key:'sleepBuzzInterval',label:'Sleep Buzz Interval',  opts:['Short (2s)','Medium (5s)','Long (10s)']},
  {key:'distrThreshold',   label:'Distraction Threshold',opts:['Short (15s)','Medium (30s)','Long (60s)']},
  {key:'deepFocusInterval',label:'Focus Interval',       opts:['Short (5min)','Medium (10min)','Long (25min)']},
  {key:'imuSensitivity',   label:'IMU Sensitivity',      opts:['Low (0.15)','Medium (0.30)','High (0.50)']},
  {key:'restDuration',     label:'Rest Duration',         opts:['Short (5min)','Medium (10min)','Long (15min)']},
];
let currentSettings={};

async function loadSettings(){
  try{
    currentSettings=await(await fetch('/settings')).json();
    const container=document.getElementById('settingsRows');
    container.innerHTML='';
    PARAM_DEFS.forEach(p=>{
      const val=currentSettings[p.key]??1;
      const row=document.createElement('div');
      row.className='setting-row';
      row.innerHTML=`<div class="setting-label">${p.label}</div>
        <div class="setting-options">
          ${p.opts.map((o,i)=>`<button class="opt-btn${val===i?' active':''}"
            onclick="setSetting('${p.key}',${i},this)">${o}</button>`).join('')}
        </div>`;
      container.appendChild(row);
    });
  }catch(e){console.warn(e)}
}

function setSetting(key,val,btn){
  currentSettings[key]=val;
  btn.parentElement.querySelectorAll('.opt-btn').forEach((b,i)=>b.classList.toggle('active',i===val));
}

async function saveSettings(){
  try{
    const r=await fetch('/settings',{method:'POST',
      headers:{'Content-Type':'application/json'},body:JSON.stringify(currentSettings)});
    if((await r.json()).ok) alert('Settings saved!');
  }catch(e){alert('Save failed')}
}

async function resetHistory(){
  if(!confirm('Clear all session history? Cannot be undone.')) return;
  await fetch('/reset/history',{method:'POST'});
  alert('History cleared.'); loadHistory();
}

async function resetAll(){
  if(!confirm('Clear ALL data? Device will restart.')) return;
  await fetch('/reset/all',{method:'POST'});
  alert('All data cleared. Device is restarting...');
}

// Boot
fetchLive();
setInterval(fetchLive,2000);
</script>
</body>
</html>
)rawhtml";
}

// ─── Setup ─────────────────────────────────────────────────────────────────
void setup() {
  auto cfg=M5.config(); M5.begin(cfg);
  Serial.begin(115200);
  Serial.println("[BOOT] StudyAid POC v6 starting...");

  M5.Lcd.setRotation(3); clearDisplay();
  M5.Lcd.setTextSize(2); M5.Lcd.setCursor(30,30); M5.Lcd.println("StudyAid");
  M5.Lcd.setTextSize(1); M5.Lcd.setCursor(70,58); M5.Lcd.println("POC v6");
  delay(1000);

  prefs.begin("studyaid",false);
  loadSettingsFromNVS();
  loadTagsFromNVS();
  loadHistoryFromNVS();

  calibrated=prefs.getBool("calibrated",false);
  if (calibrated) {
    calMagnitudeThresholdHigh=prefs.getFloat("cal_high",0.3f);
    calMagnitudeThresholdLow =prefs.getFloat("cal_low", 0.08f);
    Serial.printf("[CAL] Loaded: High=%.3f\n",calMagnitudeThresholdHigh);
  } else {
    Serial.printf("[CAL] Not calibrated, using sensitivity setting: %.2f\n",
      calMagnitudeThresholdHigh);
  }

  M5.Lcd.setCursor(0,80); M5.Lcd.println("Starting WiFi...");
  WiFi.softAP(WIFI_SSID,WIFI_PASSWORD);
  WiFi.softAPConfig(IPAddress(192,168,4,1),IPAddress(192,168,4,1),IPAddress(255,255,255,0));
  M5.Lcd.setTextColor(GREEN,BLACK);
  M5.Lcd.printf("WiFi: %s\nIP: %s\n",WIFI_SSID,WIFI_IP);
  M5.Lcd.setTextColor(WHITE,BLACK);
  setupWebServer();

  Wire.begin(PN532_SDA,PN532_SCL); nfc.begin();
  M5.Lcd.println("Init NFC...");
  uint32_t vd=nfc.getFirmwareVersion();
  if (!vd) {
    M5.Lcd.setTextColor(RED,BLACK); M5.Lcd.println("PN532 not found!");
    buzz_error(); while(1) delay(100);
  }
  nfc.SAMConfig();
  M5.Lcd.setTextColor(GREEN,BLACK); M5.Lcd.println("NFC OK!");
  M5.Lcd.setTextColor(WHITE,BLACK);

  M5.Imu.init();
  lastMovementTime=millis();
  buzz_calibration();
  delay(1500);
  Serial.println("[BOOT] Ready.");
  currentScreen=SCREEN_HOME;
}

// ─── Main Loop ─────────────────────────────────────────────────────────────
void loop() {
  M5.update();
  if (M5.BtnA.wasPressed()) handleBtnA();
  if (M5.BtnB.wasPressed()) handleBtnB();

  if (sessionActive) {
    if (!sessionPaused) {
      // IMU monitoring only when not resting
      if (millis()-lastStateSample>=200) {
        lastStateSample=millis(); updateIMUState();
      }
      if (currentState==STATE_SLEEPING&&millis()-lastSleepingBuzz>=SLEEPING_BUZZ_INTERVAL) {
        lastSleepingBuzz=millis(); buzz_sleeping();
      }
    } else {
      // Rest timer check
      unsigned long restElapsed=millis()-restTimerStart;
      if (!restTimerExpired && restElapsed>=REST_DURATION_MS) {
        restTimerExpired=true;
        lastRestBuzz=millis();
        buzz_restExpired();
        Serial.println("[REST] Timer expired, waiting for tap");
      }
      // Repeat buzz while expired
      if (restTimerExpired && millis()-lastRestBuzz>=3000) {
        lastRestBuzz=millis(); buzz_restExpired();
      }
    }
    handleNFCDuringSession();
  } else {
    if (millis()-lastStateSample>=200) {
      lastStateSample=millis(); updateIMUWindow();
    }
    checkNFCOnHome();
  }

  if (millis()-lastDisplayRefresh>=DISPLAY_REFRESH_MS) {
    lastDisplayRefresh=millis(); renderCurrentScreen();
  }
}
