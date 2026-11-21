#include "idle_face.h"
#include "music_player.h"  // SR_MUSIC_BUSY() (false in the normal build)
#include <string.h>
#include "face_service.h"
#include "playback_service.h"
#include "pcm_stream_service.h"
#include "camera_service.h"
#include "servo_service.h"

static uint32_t s_lastActivityMs = 0;
static uint32_t s_busyUntilMs = 0;
static bool s_busyPulse = false;      // true while s_busyUntilMs is meaningful
static uint32_t s_seenRevision = 0;
static bool s_autoThinking = false;
static bool s_started = false;
static uint32_t s_nextWanderMs = 0;
static bool s_deepSleep = false;

bool isDeepSleep() { return s_deepSleep; }
uint32_t msSinceActivity() { return s_lastActivityMs ? millis() - s_lastActivityMs : millis(); }

static void wakeFromDeepSleep() {
    if (!s_deepSleep) return;
    s_deepSleep = false;
    Serial.println("[IDLE] Waking up from deep sleep");
}

// Idle wander: small, slow moves. Pitch 10-45 degrees, far from the 80 cap.
static constexpr float WANDER_YAW_MAX = 35.0f;
static constexpr float WANDER_PITCH_MIN = 10.0f;
static constexpr float WANDER_PITCH_MAX = 45.0f;
static constexpr int WANDER_SPEED_PCT = 15;

static void updateIdleWander(uint32_t now, bool busy) {
#if STACKCHAN_IDLE_WANDER_ENABLED
    const uint32_t idleMs = now - s_lastActivityMs;
    if (busy || s_deepSleep || idleMs < STACKCHAN_IDLE_WANDER_MS) {
        s_nextWanderMs = 0;
        return;
    }
    // Keeps going while asleep too (a slow "dozing" move now and then).
    if (s_nextWanderMs != 0 && (int32_t)(now - s_nextWanderMs) < 0) return;
    if (servoBusyRecently(1500)) {   // someone else moved the head just now
        s_nextWanderMs = now + 2000;
        return;
    }
    const float yaw = (float)random(-(long)WANDER_YAW_MAX, (long)WANDER_YAW_MAX + 1);
    float pitch = (float)random((long)WANDER_PITCH_MIN, (long)WANDER_PITCH_MAX + 1);
    if (pitch > 80.0f) pitch = 80.0f;  // belt and braces; servoMove also caps
    servoMove(yaw, pitch, WANDER_SPEED_PCT);
    // One gentle move, then a random pause of 15-60 s before the next one.
    s_nextWanderMs = now + (uint32_t)random(15000, 60001);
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

void noteActivity(uint32_t busyMs) {
#if STACKCHAN_AUTO_FACE_ENABLED
    const uint32_t now = millis();
    s_lastActivityMs = now;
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
                      isCameraSessionActive() || s_busyPulse || SR_MUSIC_BUSY();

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
        servoHome(15);  // look straight ahead, then stay still
        Serial.println("[IDLE] Deep sleep");
    }
#endif
}
