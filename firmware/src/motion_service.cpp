#include "motion_service.h"
#include <M5Unified.h>
#include <math.h>
#include "camera_service.h"
#include "face_service.h"
#include "idle_face.h"
#include "pet_service.h"
#include "servo_service.h"
#include "touch_service.h"
#include "reminder_service.h"

static constexpr float SHAKE_THRESHOLD_G = 0.7f;      // |accel| deviation from 1 g
static constexpr uint8_t SHAKE_PEAKS = 3;             // peaks needed...
static constexpr uint32_t SHAKE_WINDOW_MS = 1200;     // ...within this window
static constexpr uint32_t PEAK_DEBOUNCE_MS = 120;
static constexpr uint32_t POUTY_HOLD_MS = 3000;
static constexpr uint32_t SHAKE_COOLDOWN_MS = 4000;
static constexpr uint32_t SERVO_QUIET_MS = 1500;      // ignore our own head moves

static bool s_ready = false;
static uint32_t s_peakTimes[SHAKE_PEAKS] = {};
static uint8_t s_peakIdx = 0;
static uint32_t s_lastPeakMs = 0;
static uint32_t s_poutyUntilMs = 0;
static uint32_t s_poutyRevision = 0;
static bool s_poutyActive = false;
static uint32_t s_cooldownUntilMs = 0;

// Lift and tilt (17-dic). The IMU sits in the CoreS3, i.e. in the head, so the
// "rest" direction of gravity is measured again after every head move.
static constexpr float LIFT_MIN_G = 0.18f;           // |accel| above 1 g...
static constexpr uint8_t LIFT_SAMPLES = 2;           // ...on this many samples in a row
static constexpr uint32_t LIFT_HOLD_MS = 2500;       // happy face this long
static constexpr uint32_t LIFT_COOLDOWN_MS = 6000;
static constexpr float TILT_ON_DEG = 30.0f;          // tilted when this far from rest...
static constexpr uint32_t TILT_ON_MS = 800;          // ...for this long
static constexpr float TILT_OFF_DEG = 15.0f;         // level again below this
static constexpr uint32_t TILT_OFF_MS = 500;
static constexpr uint32_t TILT_ACCEPT_MS = 20000;    // held tilted this long: new rest
static constexpr uint32_t REST_SETTLE_MS = 1500;     // still this long before (re)measuring rest
static constexpr uint32_t SERVO_SETTLE_MS = 2000;    // head quiet this long before measuring rest

static uint8_t s_liftCount = 0;
static bool s_liftCooldownSet = false;   // millis() wrap-safe: no cooldown until set
static uint32_t s_liftCooldownUntilMs = 0;
static bool s_shakeCooldownSet = false;
static bool s_tempFaceActive = false;    // lift or tilt face shown by us
static bool s_petTilted = false;         // the owl or the cat shows it too (pet_service)
static uint32_t s_tempFaceRevision = 0;
static uint32_t s_tempFaceUntilMs = 0;   // 0: until level again (tilt)
static bool s_restValid = false;
static float s_rest[3] = {0, 0, 1};
static float s_g[3] = {0, 0, 1};         // low-pass gravity direction
static bool s_gValid = false;
static uint32_t s_stillSinceMs = 0;
static bool s_tilted = false;
static uint32_t s_tiltCandidateMs = 0;
static uint32_t s_levelCandidateMs = 0;
static uint32_t s_tiltStartMs = 0;

static void showTempFace(WhaleFace face, uint32_t holdMs, uint32_t now) {
    noteActivity();
    setWhaleFace(face);
    s_tempFaceRevision = getFaceCommandRevision();
    s_tempFaceActive = true;
    s_tempFaceUntilMs = holdMs ? now + holdMs : 0;
}

static void endTempFace() {
    if (!s_tempFaceActive) return;
    s_tempFaceActive = false;
    if (s_petTilted) petLevelAgain();
    s_petTilted = false;
    if (getFaceCommandRevision() == s_tempFaceRevision) setWhaleFace(WHALE_CALM);
}

static float angleDeg(const float a[3], const float b[3]) {
    float d = a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
    if (d > 1.0f) d = 1.0f;
    if (d < -1.0f) d = -1.0f;
    return acosf(d) * 57.29578f;
}

// Lift and tilt; called with each fresh IMU sample while the head is quiet.
static void finishTempFaceIfDue(uint32_t now) {
    if (s_tempFaceActive && s_tempFaceUntilMs != 0 && (int32_t)(now - s_tempFaceUntilMs) >= 0) {
        endTempFace();
    }
}

static void updateLiftTilt(uint32_t now, float ax, float ay, float az, float mag) {
    const float dev = mag - 1.0f;

    // Lift: a short push above 1 g that is not a shake.
    if (dev > LIFT_MIN_G && dev < SHAKE_THRESHOLD_G) {
        if (++s_liftCount >= LIFT_SAMPLES &&
            (!s_liftCooldownSet || (int32_t)(now - s_liftCooldownUntilMs) >= 0) &&
            (!s_shakeCooldownSet || (int32_t)(now - s_cooldownUntilMs) >= 0) && !s_tilted) {
            Serial.println("[MOTION] Lifted -> happy");
            const bool dozing = strcmp(getCurrentFaceName(), "sleepy") == 0;
            showTempFace(WHALE_HAPPY, LIFT_HOLD_MS, now);
            petLifted(dozing);
            s_liftCooldownUntilMs = now + LIFT_COOLDOWN_MS;
            s_liftCooldownSet = true;
            s_liftCount = 0;
        }
    } else {
        s_liftCount = 0;
    }

    // Gravity direction (only from calm samples, low-pass filtered).
    const bool calm = fabsf(dev) < 0.08f;
    if (!calm) {
        s_stillSinceMs = 0;
        return;
    }
    const float g[3] = {ax / mag, ay / mag, az / mag};
    if (!s_gValid) {
        for (int i = 0; i < 3; ++i) s_g[i] = g[i];
        s_gValid = true;
    } else {
        for (int i = 0; i < 3; ++i) s_g[i] = s_g[i] * 0.7f + g[i] * 0.3f;
        const float n = sqrtf(s_g[0] * s_g[0] + s_g[1] * s_g[1] + s_g[2] * s_g[2]);
        if (n > 0.01f) for (int i = 0; i < 3; ++i) s_g[i] /= n;
    }
    if (s_stillSinceMs == 0) s_stillSinceMs = now;

    if (!s_restValid) {
        if (now - s_stillSinceMs >= REST_SETTLE_MS) {
            for (int i = 0; i < 3; ++i) s_rest[i] = s_g[i];
            s_restValid = true;
        }
        return;
    }

    const float angle = angleDeg(s_g, s_rest);
    if (!s_tilted) {
        if (angle > TILT_ON_DEG) {
            if (s_tiltCandidateMs == 0) s_tiltCandidateMs = now;
            if (now - s_tiltCandidateMs >= TILT_ON_MS) {
                s_tilted = true;
                s_tiltStartMs = now;
                s_levelCandidateMs = 0;
                Serial.printf("[MOTION] Tilted %.0f deg -> dizzy\n", angle);
                showTempFace(WHALE_DIZZY, 0, now);
                petTilted(TILT_ACCEPT_MS + REST_SETTLE_MS);
                s_petTilted = true;
            }
        } else {
            s_tiltCandidateMs = 0;
            // Slow drift while level: follow it.
            if (angle < 5.0f) for (int i = 0; i < 3; ++i) s_rest[i] = s_rest[i] * 0.98f + s_g[i] * 0.02f;
        }
        return;
    }
    if (angle < TILT_OFF_DEG) {
        if (s_levelCandidateMs == 0) s_levelCandidateMs = now;
        if (now - s_levelCandidateMs >= TILT_OFF_MS) {
            s_tilted = false;
            s_tiltCandidateMs = 0;
            Serial.println("[MOTION] Level again -> calm");
            endTempFace();
        }
        return;
    }
    s_levelCandidateMs = 0;
    if (now - s_tiltStartMs >= TILT_ACCEPT_MS && now - s_stillSinceMs >= REST_SETTLE_MS) {
        // Left like this on purpose (a slope, a shelf): this is the new rest.
        for (int i = 0; i < 3; ++i) s_rest[i] = s_g[i];
        s_tilted = false;
        s_tiltCandidateMs = 0;
        Serial.println("[MOTION] Tilt held 20 s: new rest position");
        endTempFace();
    }
}

// The head moved (or the IMU could not be read): rest must be measured again.
static void forgetRest() {
    s_restValid = false;
    s_stillSinceMs = 0;
    s_tiltCandidateMs = 0;
    s_liftCount = 0;
    if (s_tilted) {
        s_tilted = false;
        endTempFace();
    }
}

void initMotionService() {
#if STACKCHAN_SHAKE_POUTY_ENABLED
    s_ready = M5.Imu.isEnabled();
    Serial.printf("[MOTION] IMU %s\n", s_ready ? "ready (shake -> pouty)" : "not available");
#endif
}

static void finishPoutyIfDue(uint32_t now) {
    if (!s_poutyActive || (int32_t)(now - s_poutyUntilMs) < 0) return;
    s_poutyActive = false;
    // Only restore if nobody else changed the face meanwhile.
    if (getFaceCommandRevision() == s_poutyRevision) {
        setWhaleFace(WHALE_CALM);
    }
}

bool bodyMovedRecently(uint32_t windowMs) {
#if STACKCHAN_SHAKE_POUTY_ENABLED
    return s_lastPeakMs != 0 && millis() - s_lastPeakMs < windowMs;
#else
    (void)windowMs;
    return false;
#endif
}

void updateMotionService() {
#if STACKCHAN_SHAKE_POUTY_ENABLED
    if (!s_ready) return;
    const uint32_t now = millis();
    finishPoutyIfDue(now);
    finishTempFaceIfDue(now);

    // The IMU sits on the internal I2C bus, which the camera owns during a
    // burst session; and our own servo moves shake the body too.
    // Deep sleep (5 min idle) still reacts since 17-dic: lifting a resting
    // robot is the usual case. Sleep mode (/sleep) does not.
    if (isSleepMode() || isCameraSessionActive() || servoBusyRecently(SERVO_QUIET_MS)) {
        s_peakIdx = 0;
        forgetRest();
        return;
    }
    if (!M5.Imu.update()) return;
    float ax = 0, ay = 0, az = 0;
    if (!M5.Imu.getAccel(&ax, &ay, &az)) return;

    const float mag = sqrtf(ax * ax + ay * ay + az * az);
    if (mag < 0.05f) return;  // no data
    // Rest is only measured once the head has been quiet for a while; a
    // touch on the head moves it a little too.
    if (servoBusyRecently(SERVO_SETTLE_MS) || touchContactRecently(1500)) {
        if (s_restValid) forgetRest();
    } else {
        updateLiftTilt(now, ax, ay, az, mag);
    }

    const float dev = fabsf(mag - 1.0f);
    if (dev < SHAKE_THRESHOLD_G || now - s_lastPeakMs < PEAK_DEBOUNCE_MS) return;
    s_lastPeakMs = now;

    // Keep the last SHAKE_PEAKS peak times; a shake is that many inside the window.
    s_peakTimes[s_peakIdx % SHAKE_PEAKS] = now;
    ++s_peakIdx;
    if (s_peakIdx < SHAKE_PEAKS) return;
    const uint32_t oldest = s_peakTimes[s_peakIdx % SHAKE_PEAKS];
    if (now - oldest > SHAKE_WINDOW_MS || (s_shakeCooldownSet && (int32_t)(now - s_cooldownUntilMs) < 0)) return;

    if (stopAlarm("shake")) {  // shaking stops a ringing reminder; no pouty face
        s_cooldownUntilMs = now + SHAKE_COOLDOWN_MS;
        s_shakeCooldownSet = true;
        s_peakIdx = 0;
        return;
    }
    Serial.println("[MOTION] Shake detected -> pouty");
    noteActivity();
    s_tempFaceActive = false;  // the pouty face takes over
    s_petTilted = false;
    petShaken();
    s_liftCount = 0;
    setWhaleFace(WHALE_POUTY);
    s_poutyRevision = getFaceCommandRevision();
    s_poutyActive = true;
    s_poutyUntilMs = now + POUTY_HOLD_MS;
    s_cooldownUntilMs = now + SHAKE_COOLDOWN_MS;
    s_shakeCooldownSet = true;
    s_peakIdx = 0;
#endif
}
