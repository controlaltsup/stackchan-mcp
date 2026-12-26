#include "idle_face.h"
#include "music_player.h"  // isMusicPlaying()
#include <string.h>
#include "face_service.h"
#include "playback_service.h"
#include "pcm_stream_service.h"
#include "camera_service.h"
#include "servo_service.h"
#include <M5Unified.h>
#include "brightness_service.h"
#include "led_service.h"
#include "time_service.h"
#include "video_service.h"
#include <Preferences.h>

static uint32_t s_lastActivityMs = 0;
static uint32_t s_busyUntilMs = 0;
static bool s_busyPulse = false;      // true while s_busyUntilMs is meaningful
static uint32_t s_seenRevision = 0;
static bool s_autoThinking = false;
static bool s_started = false;
static uint32_t s_nextWanderMs = 0;
static bool s_deepSleep = false;

// Sleep mode (17-dic, POST /sleep): screen and LEDs off, head glides home,
// no idle moves or motion reactions, until a touch, a command or /sleep wake.
static bool s_sleepMode = false;
static WhaleFace s_faceBeforeSleep = WHALE_CALM;
bool isDeepSleep() { return s_deepSleep; }
bool isSleepMode() { return s_sleepMode; }
uint32_t msSinceActivity() { return s_lastActivityMs ? millis() - s_lastActivityMs : millis(); }

static void wakeFromDeepSleep() {
    if (!s_deepSleep) return;
    s_deepSleep = false;
    Serial.println("[IDLE] Waking up from deep sleep");
}

// Night mode (17-dic): quiet hours (23-8) and a minute without activity.
bool isNightMode() {
    return !s_sleepMode && isQuietHours() && msSinceActivity() >= STACKCHAN_IDLE_SLEEP_MS;
}

// Idle wander: small, slow moves, far from the 80 degree cap. How lively and
// how often is the standby setting (17-dic, POST /standby, saved in NVS).
// Always a slow glide (servoGlideTo): the servos must never turn fast.
struct WanderLevel { float yawMax, pitchMin, pitchMax; uint32_t gapMinMs, gapMaxMs; };
// off, calm, normal, lively
static const WanderLevel kLevels[4] = {
    {0, 0, 0, 0, 0},
    {20.0f, 15.0f, 35.0f, 30000, 90000},
    {35.0f, 10.0f, 45.0f, 15000, 60000},
    {40.0f, 10.0f, 55.0f,  8000, 25000},
};
// Pace: the gaps above are multiplied by this (slow, normal, fast).
static const float kPace[3] = {1.6f, 1.0f, 0.6f};
static const char* const kLevelNames[4] = {"off", "calm", "normal", "lively"};
static const char* const kPaceNames[3] = {"slow", "normal", "fast"};
static uint8_t s_standbyLevel = 2;
static uint8_t s_standbyPace = 1;
static bool s_standbyLoaded = false;

static void loadStandby() {
    if (s_standbyLoaded) return;
    s_standbyLoaded = true;
    Preferences prefs;
    if (prefs.begin("standby", true)) {  // fails harmlessly on first boot
        const uint8_t l = prefs.getUChar("level", 2);
        const uint8_t p = prefs.getUChar("pace", 1);
        prefs.end();
        if (l < 4) s_standbyLevel = l;
        if (p < 3) s_standbyPace = p;
    }
}

const char* getStandbyLevelName() { loadStandby(); return kLevelNames[s_standbyLevel]; }
const char* getStandbyPaceName() { loadStandby(); return kPaceNames[s_standbyPace]; }

bool setStandby(const char* level, const char* pace) {
    loadStandby();
    int l = -1, p = -1;
    for (int i = 0; level && i < 4; ++i) if (strcmp(level, kLevelNames[i]) == 0) l = i;
    for (int i = 0; pace && i < 3; ++i) if (strcmp(pace, kPaceNames[i]) == 0) p = i;
    if ((level && *level && l < 0) || (pace && *pace && p < 0)) return false;
    if (l >= 0) s_standbyLevel = (uint8_t)l;
    if (p >= 0) s_standbyPace = (uint8_t)p;
    Preferences prefs;
    if (prefs.begin("standby", false)) {
        prefs.putUChar("level", s_standbyLevel);
        prefs.putUChar("pace", s_standbyPace);
        prefs.end();
    }
    s_nextWanderMs = 0;  // the new rhythm starts with the next pause
    Serial.printf("[IDLE] Standby level=%s pace=%s\n", kLevelNames[s_standbyLevel], kPaceNames[s_standbyPace]);
    return true;
}

static void updateIdleWander(uint32_t now, bool busy) {
#if STACKCHAN_IDLE_WANDER_ENABLED
    const uint32_t idleMs = now - s_lastActivityMs;
    loadStandby();
    if (busy || s_deepSleep || idleMs < STACKCHAN_IDLE_WANDER_MS || s_standbyLevel == 0 ||
        isNightMode()) {  // night mode: the head stays still
        s_nextWanderMs = 0;
        return;
    }
    const WanderLevel& lv = kLevels[s_standbyLevel];
    // Keeps going while asleep too (a slow "dozing" move now and then).
    if (s_nextWanderMs != 0 && (int32_t)(now - s_nextWanderMs) < 0) return;
    if (servoBusyRecently(1500)) {   // someone else moved the head just now
        s_nextWanderMs = now + 2000;
        return;
    }
    const float yaw = (float)random(-(long)lv.yawMax, (long)lv.yawMax + 1);
    float pitch = (float)random((long)lv.pitchMin, (long)lv.pitchMax + 1);
    if (pitch > 80.0f) pitch = 80.0f;  // belt and braces; servoMove also caps
    servoGlideTo(yaw, pitch);  // slow from any pose (the /status buttons can leave it far)
    // One gentle move, then a random pause before the next one.
    const float k = kPace[s_standbyPace];
    s_nextWanderMs = now + (uint32_t)random((long)(lv.gapMinMs * k), (long)(lv.gapMaxMs * k) + 1);
#else
    (void)now; (void)busy;
#endif
}

static bool faceIs(const char* name) {
    return strcmp(getCurrentFaceName(), name) == 0;
}

// Our own face changes bump the revision too; remember it so they are not
// mistaken for outside activity.
static void setAutoFace(WhaleFace face) {
    setWhaleFace(face);
    s_seenRevision = getFaceCommandRevision();
}

void enterSleepMode() {
    if (s_sleepMode) return;
    stopVideo("sleep");
    WhaleFace current = WHALE_CALM;
    if (whaleFaceFromName(getCurrentFaceName(), &current)) {
        // Automatic or short-lived faces come back as calm.
        // (happy/sad are also the short touch and lift faces.)
        s_faceBeforeSleep = (current == WHALE_SLEEPY || current == WHALE_THINKING ||
                             current == WHALE_POUTY || current == WHALE_DIZZY ||
                             current == WHALE_HAPPY || current == WHALE_SAD) ? WHALE_CALM : current;
    }
    s_sleepMode = true;
    setAutoFace(WHALE_SLEEPY);
    refreshBacklight();  // 0 while asleep (not saved): the stored level comes back on wake
    setLedSleep(true);
    servoGlideHome();
    Serial.println("[IDLE] Sleep mode on");
}

void exitSleepMode(const char* reason) {
    if (!s_sleepMode) return;
    s_sleepMode = false;
    refreshBacklight();
    setLedSleep(false);
    setAutoFace(s_faceBeforeSleep);
    s_lastActivityMs = millis();
    s_deepSleep = false;
    s_nextWanderMs = 0;
    Serial.printf("[IDLE] Sleep mode off (%s)\n", reason ? reason : "?");
}

void noteActivity(uint32_t busyMs) {
#if STACKCHAN_AUTO_FACE_ENABLED
    const uint32_t now = millis();
    s_lastActivityMs = now;
    if (s_sleepMode) return;  // asleep: read-only requests keep the face
    wakeFromDeepSleep();
    if (busyMs > 0) {
        const uint32_t until = now + busyMs;
        if (!s_busyPulse || (int32_t)(until - s_busyUntilMs) > 0) {
            s_busyUntilMs = until;
        }
        s_busyPulse = true;
    }
    if (faceIs("sleepy")) {
        setAutoFace(WHALE_CALM);
    }
#else
    (void)busyMs;
#endif
}

void updateIdleFace() {
#if STACKCHAN_AUTO_FACE_ENABLED
    const uint32_t now = millis();
    if (!s_started) {
        s_started = true;
        s_lastActivityMs = now;
        s_seenRevision = getFaceCommandRevision();
    }
    if (s_sleepMode) {
        // Asleep: no automatic faces or idle moves. Commands that wake the
        // robot call exitSleepMode() themselves.
        s_seenRevision = getFaceCommandRevision();
        s_autoThinking = false;
        s_busyPulse = false;
        return;
    }

    // Any face command from elsewhere (playback, mic, touch, /face) is activity,
    // and that owner now decides the face: drop our pending "thinking" pulse so
    // we do not flip its face back.
    const uint32_t revision = getFaceCommandRevision();
    if (revision != s_seenRevision) {
        s_seenRevision = revision;
        s_lastActivityMs = now;
        s_autoThinking = false;
        s_busyPulse = false;
        wakeFromDeepSleep();
    }

    if (s_busyPulse && (int32_t)(s_busyUntilMs - now) <= 0) {
        s_busyPulse = false;  // expired; avoids millis() wrap-around surprises
    }

    const bool busy = isPlaybackActive() || isPcmStreamActive() ||
                      isCameraSessionActive() || s_busyPulse || isMusicPlaying();

    updateIdleWander(now, busy);

    if (busy) {
        s_lastActivityMs = now;
        if (!s_autoThinking && (faceIs("calm") || faceIs("sleepy"))) {
            setAutoFace(WHALE_THINKING);
            s_autoThinking = true;
        }
        return;
    }

    if (s_autoThinking) {
        s_autoThinking = false;
        if (faceIs("thinking")) setAutoFace(WHALE_CALM);
    }

    const uint32_t idleMs = now - s_lastActivityMs;
    if (idleMs >= STACKCHAN_IDLE_SLEEP_MS && !faceIs("sleepy")) {
        setAutoFace(WHALE_SLEEPY);
    }
    if (!s_deepSleep && idleMs >= STACKCHAN_DEEP_SLEEP_MS) {
        s_deepSleep = true;
        servoGlideHome();  // look straight ahead, then stay still
        Serial.println("[IDLE] Deep sleep");
    }
#endif
}
