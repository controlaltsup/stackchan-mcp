#include "motion_service.h"
#include <M5Unified.h>
#include <math.h>
#include "camera_service.h"
#include "face_service.h"
#include "idle_face.h"
#include "servo_service.h"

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

    // The IMU sits on the internal I2C bus, which the camera owns during a
    // burst session; and our own servo moves shake the body too.
    if (isDeepSleep() || isCameraSessionActive() || servoBusyRecently(SERVO_QUIET_MS)) {
        s_peakIdx = 0;
        return;
    }
    if (!M5.Imu.update()) return;
    float ax = 0, ay = 0, az = 0;
    if (!M5.Imu.getAccel(&ax, &ay, &az)) return;

    const float dev = fabsf(sqrtf(ax * ax + ay * ay + az * az) - 1.0f);
    if (dev < SHAKE_THRESHOLD_G || now - s_lastPeakMs < PEAK_DEBOUNCE_MS) return;
    s_lastPeakMs = now;

    // Keep the last SHAKE_PEAKS peak times; a shake is that many inside the window.
    s_peakTimes[s_peakIdx % SHAKE_PEAKS] = now;
    ++s_peakIdx;
    if (s_peakIdx < SHAKE_PEAKS) return;
    const uint32_t oldest = s_peakTimes[s_peakIdx % SHAKE_PEAKS];
    if (now - oldest > SHAKE_WINDOW_MS || (int32_t)(now - s_cooldownUntilMs) < 0) return;

    Serial.println("[MOTION] Shake detected -> pouty");
    noteActivity();
    setWhaleFace(WHALE_POUTY);
    s_poutyRevision = getFaceCommandRevision();
    s_poutyActive = true;
    s_poutyUntilMs = now + POUTY_HOLD_MS;
    s_cooldownUntilMs = now + SHAKE_COOLDOWN_MS;
    s_peakIdx = 0;
#endif
}
