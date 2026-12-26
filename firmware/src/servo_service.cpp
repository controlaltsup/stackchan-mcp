#include "servo_service.h"
#include <Arduino.h>
#include <math.h>
#include <M5StackChan.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

// StackChan-BSP uses 0.1 degree units for motion commands.
// Limits (docs.m5stack.com/en/arduino/stackchan/servo + StackChan-BSP):
//   X / yaw   (servo id 1): -1280..1280 -> -128..+128 deg, no restriction
//   Y / pitch (servo id 2):     0..900  ->    0..90  deg, but M5Stack
//     recommends 5..85 deg ("extreme angles may cause servo stall and
//     permanent damage"). We keep 5 deg extra margin: 10..80 deg.
// The angle used by /move and stackchan_move is the same degree scale.
static constexpr float YAW_MIN_DEG = -128.0f;
static constexpr float YAW_MAX_DEG = 128.0f;
static constexpr float PITCH_MIN_DEG = 10.0f;
// Hard cap: never tilt above 80 degrees.
static constexpr float PITCH_MAX_DEG = 80.0f;
// "Home" pose: BSP goHome() goes to Y=0, outside the safe range, so we never
// call it; home is X=0 with the lowest safe tilt.
static constexpr int HOME_YAW_BSP = 0;
static constexpr int HOME_PITCH_BSP = (int)(PITCH_MIN_DEG * 10.0f);
// Every Motion.move/moveY in this file uses these caps (nod: 30 -> 10 deg).
static_assert(PITCH_MAX_DEG <= 80.0f, "tilt must never exceed 80 degrees");
static_assert(PITCH_MIN_DEG >= 10.0f, "tilt must stay 5 deg inside the 5-85 doc range");
static_assert(YAW_MAX_DEG <= 128.0f && YAW_MIN_DEG >= -128.0f,
              "yaw must stay inside the StackChan-BSP limits");

// Boot homing: a slow eased glide from wherever the head is to home, run by
// a small task (setup() keeps going meanwhile). The head follows a
// smoothstep path at about 20 deg/s on average (30 deg/s at most), between
// 1.5 and 7 s, with targets every 40 ms. Before, one spring move (critically
// damped, k=16) went home in ~1 s whatever the distance: up to ~150 deg/s
// right after power-on.
static constexpr float BOOT_GLIDE_DEG_PER_S = 20.0f;
static constexpr uint32_t BOOT_GLIDE_MIN_MS = 1500;
static constexpr uint32_t BOOT_GLIDE_MAX_MS = 7000;
static constexpr uint32_t BOOT_GLIDE_STEP_MS = 40;
// Spring stiffness used to follow the 40 ms targets (stiff enough to track,
// the path itself is what keeps it slow).
static constexpr int BOOT_TRACK_SPEED_BSP = 700;
static constexpr int GLIDE_IN_PLACE_BSP = 30;      // 3 deg
static constexpr int GESTURE_FAR_YAW_BSP = 150;    // 15 deg
static constexpr int GESTURE_FAR_PITCH_BSP = 300;  // 30 deg above home
static SemaphoreHandle_t s_glideLock = nullptr;
static volatile bool s_bootGlideActive = false;
static volatile bool s_bootGlideCancel = false;
// Path to follow after the glide (servoFollowPath), nullptr for a plain glide.
static volatile ServoPathFn s_pathFn = nullptr;
static constexpr uint32_t PATH_MAX_STEP_MS = 60;  // a late step advances the path this much at most
static bool servoReady = false;
static bool lastCommandOk = false;
static int lastYawAngle = 0;
static int lastPitchAngle = 0;
static int lastSpeed = 0;
static unsigned long lastCommandMs = 0;

// StackChan-BSP 1.1.x hides a failed position read: it answers with the last
// commanded angle (0/0 at boot), which looks like a real pose. The linker flag
// -Wl,--wrap=_ZN5SCSCL7ReadPosEi (platformio.ini) sends the BSP's raw reads
// through here, so the raw value (-1 = no answer) tells them apart.
static constexpr int YAW_SERVO_ID = 1;
static constexpr int PITCH_SERVO_ID = 2;
static constexpr int RAW_POS_MAX = 1000;  // as in the BSP
static int s_rawPos[3] = {-1, -1, -1};
static bool s_rawPosSeen = false;  // false in a build without the flag

// Weak: a build without the flag links too, and never calls the wrapper.
extern "C" int __real__ZN5SCSCL7ReadPosEi(void* bus, int id) __attribute__((weak));
extern "C" int __wrap__ZN5SCSCL7ReadPosEi(void* bus, int id) {
    const int raw = __real__ZN5SCSCL7ReadPosEi(bus, id);
    s_rawPosSeen = true;
    if (id == YAW_SERVO_ID || id == PITCH_SERVO_ID) s_rawPos[id] = raw;
    return raw;
}

// Where the head really is (0.1 degree units). False if a servo did not answer:
// a move from a guessed start could whip the head. A yaw at +/-1280 or a pitch
// at 900 is not trusted either; a pitch of 0 is real (the head resting down).
static bool readHeadAngles(int& yaw, int& pitch) {
    s_rawPos[YAW_SERVO_ID] = s_rawPos[PITCH_SERVO_ID] = -1;
    yaw = M5StackChan.Motion.getCurrentYawAngle();
    pitch = M5StackChan.Motion.getCurrentPitchAngle();
    if (s_rawPosSeen) {
        for (int id : {YAW_SERVO_ID, PITCH_SERVO_ID}) {
            if (s_rawPos[id] < 0 || s_rawPos[id] > RAW_POS_MAX) return false;
        }
    }
    return yaw > -1280 && yaw < 1280 && pitch >= 0 && pitch < 900;
}

enum GestureKind {
    GESTURE_NONE = 0,
    GESTURE_NOD,
    GESTURE_SHAKE,
};

static GestureKind activeGesture = GESTURE_NONE;
static uint8_t gestureStep = 0;
static bool gestureAfterGlide = false;  // first glide home, then the gesture
static unsigned long nextGestureStepMs = 0;
// "Calm head" (17-dic): a limited gesture (dialogue lines, autopilot, petting)
// is skipped if any gesture started less than this long ago. Direct commands,
// dances and chain effects are not limited (they ask for a gesture on purpose).
#ifndef STACKCHAN_GESTURE_MIN_GAP_MS
#define STACKCHAN_GESTURE_MIN_GAP_MS 20000UL
#endif
static unsigned long s_lastGestureStartMs = 0;
static uint32_t s_gestureSkips = 0;

bool isServoReady() { return servoReady; }

bool servoBusyRecently(uint32_t windowMs) {
    return s_bootGlideActive || activeGesture != GESTURE_NONE || (lastCommandMs != 0 && millis() - lastCommandMs < windowMs);
}

static float clampf(float v, float lo, float hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static int degToBspAngle(float deg) {
    return (int)roundf(deg * 10.0f);
}

static int speedToBspSpeed(int speedPct) {
    if (speedPct < 0) speedPct = 0;
    if (speedPct > 100) speedPct = 100;
    return speedPct * 10;
}

static void noteCommand(int yawAngle, int pitchAngle, int speed) {
    lastCommandOk = true;
    lastYawAngle = yawAngle;
    lastPitchAngle = pitchAngle;
    lastSpeed = speed;
    lastCommandMs = millis();
}

static const char* gestureName() {
    switch (activeGesture) {
        case GESTURE_NOD: return "nod";
        case GESTURE_SHAKE: return "shake";
        default: return "none";
    }
}

// Any other servo command ends the boot glide first. Under the lock, so the
// glide task can never send one more step after the new command.
static void cancelBootGlide() {
    if (!s_bootGlideActive || s_glideLock == nullptr) return;
    xSemaphoreTake(s_glideLock, portMAX_DELAY);
    s_bootGlideCancel = true;
    xSemaphoreGive(s_glideLock);
}

static bool startGesture(GestureKind gesture, bool limited) {
    if (!servoReady || activeGesture != GESTURE_NONE) return false;
    const unsigned long now = millis();
    if (limited && s_lastGestureStartMs != 0 && now - s_lastGestureStartMs < STACKCHAN_GESTURE_MIN_GAP_MS) {
        ++s_gestureSkips;
        Serial.printf("[SERVO] Gesture skipped (calm head, %lu ms since the last one)\n",
                      now - s_lastGestureStartMs);
        return false;
    }
    // Gestures are quick and end at home. From a pose far from it (buttons in
    // /status, a dance) glide home first, so they never start with a big swing.
    // Before the first command the pose is unknown: glide too.
    // During a dance the pose is always changing: glide as well.
    const bool far = isServoPathActive() || lastCommandMs == 0 || abs(lastYawAngle - HOME_YAW_BSP) > GESTURE_FAR_YAW_BSP ||
                     abs(lastPitchAngle - HOME_PITCH_BSP) > GESTURE_FAR_PITCH_BSP;
    if (far) {
        if (!servoGlideHome()) return false;
    } else {
        cancelBootGlide();
    }
    gestureAfterGlide = far;
    s_lastGestureStartMs = now;
    activeGesture = gesture;
    gestureStep = 0;
    nextGestureStepMs = 0;
    return true;
}

static void cancelGesture() {
    cancelBootGlide();
    gestureAfterGlide = false;
    activeGesture = GESTURE_NONE;
    gestureStep = 0;
    nextGestureStepMs = 0;
}

static bool startGlide(int yaw0, int pitch0, int yaw1, int pitch1, ServoPathFn pathFn = nullptr);

struct BootGlide {
    int yaw0, pitch0;  // start, BSP 0.1 degree units
    int yaw1, pitch1;  // end
    uint32_t durationMs;
};
static BootGlide s_glide;

static void bootGlideTask(void* arg) {
    (void)arg;
    const uint32_t start = millis();
    const float dy = (float)(s_glide.yaw1 - s_glide.yaw0);
    const float dp = (float)(s_glide.pitch1 - s_glide.pitch0);
    const ServoPathFn pathFn = s_pathFn;
    bool onPath = false;  // the glide is over, following pathFn
    uint32_t pathMs = 0;
    uint32_t lastStepMs = start;
    while (true) {
        const uint32_t stepMs = millis();
        const uint32_t elapsed = stepMs - start;
        float t = (float)elapsed / (float)s_glide.durationMs;
        if (t > 1.0f) t = 1.0f;
        const float e = t * t * (3.0f - 2.0f * t);  // smoothstep: soft start and stop
        int yaw = s_glide.yaw0 + (int)lroundf(dy * e);
        int pitch = s_glide.pitch0 + (int)lroundf(dp * e);
        // Never above 80 deg, except while still coming down from a measured
        // start that was already higher (the path only goes down from there).
        const int pitchCap = s_glide.pitch0 > (int)(PITCH_MAX_DEG * 10.0f) ? s_glide.pitch0 : (int)(PITCH_MAX_DEG * 10.0f);
        if (pitch > pitchCap) pitch = pitchCap;
        if (t >= 1.0f) {  // exact target on the last step
            yaw = s_glide.yaw1;
            pitch = s_glide.pitch1;
        }
        bool last = t >= 1.0f;
        if (last && pathFn) {
            if (onPath) pathMs += min(stepMs - lastStepMs, PATH_MAX_STEP_MS);
            onPath = true;
            float yawDeg = 0.0f;
            float pitchDeg = PITCH_MIN_DEG;
            last = !pathFn(pathMs, yawDeg, pitchDeg);
            yaw = degToBspAngle(clampf(yawDeg, YAW_MIN_DEG, YAW_MAX_DEG));
            pitch = degToBspAngle(clampf(pitchDeg, PITCH_MIN_DEG, PITCH_MAX_DEG));
        }
        lastStepMs = stepMs;
        xSemaphoreTake(s_glideLock, portMAX_DELAY);
        const bool cancelled = s_bootGlideCancel;
        if (!cancelled) {
            M5StackChan.Motion.move(yaw, pitch, BOOT_TRACK_SPEED_BSP);
            noteCommand(yaw, pitch, BOOT_TRACK_SPEED_BSP);
        }
        if (cancelled || last) {
            // Back to normal: torque off again once the head is at rest.
            M5StackChan.Motion.setAutoTorqueReleaseEnabled(true);
            s_bootGlideActive = false;
            xSemaphoreGive(s_glideLock);
            break;
        }
        xSemaphoreGive(s_glideLock);
        vTaskDelay(pdMS_TO_TICKS(BOOT_GLIDE_STEP_MS));
    }
    Serial.printf("[SERVO] Glide %s after %lu ms\n", s_bootGlideCancel ? "interrupted" : "done",
                  (unsigned long)(millis() - start));
    vTaskDelete(nullptr);
}

bool initServo() {
    // M5StackChan.begin() performs the official hardware initialization,
    // including servo VM_EN power control through the IO expander.
    M5StackChan.Motion.setAutoTorqueReleaseEnabled(true);
    // Read where the head really is (works with torque off). Right after
    // power-on the servos can take a moment to answer, so keep asking for up
    // to ~1 s before giving up.
    int yaw0 = 0;
    int pitch0 = 0;
    bool readOk = readHeadAngles(yaw0, pitch0);
    for (int retry = 0; retry < 10 && !readOk; ++retry) {
        delay(100);
        readOk = readHeadAngles(yaw0, pitch0);
    }
    servoReady = true;
    if (!readOk) {
        // Unknown pose: do not move at boot. The BSP's own start value came
        // from the same failed read, so any move now could whip the head to a
        // limit at full speed. Instead every later command first re-reads
        // the real angle (auto sync), so it starts from where the head is.
        M5StackChan.Motion.setAutoAngleSyncEnabled(true);
        Serial.printf("[SERVO] Ready via StackChan-BSP Motion; position read failed (yaw=%d pitch=%d): "
                      "no boot move, later moves start from a fresh reading\n", yaw0, pitch0);
        return true;
    }
    if (!startGlide(yaw0, pitch0, HOME_YAW_BSP, HOME_PITCH_BSP)) {  // no task: one slow spring move as before
        M5StackChan.Motion.setAutoTorqueReleaseEnabled(true);
        M5StackChan.Motion.move(HOME_YAW_BSP, HOME_PITCH_BSP, 100);
        noteCommand(HOME_YAW_BSP, HOME_PITCH_BSP, 100);
        Serial.printf("[SERVO] Ready via StackChan-BSP Motion; no glide task, slow spring home from yaw=%d pitch=%d\n",
                      yaw0, pitch0);
        return true;
    }
    Serial.printf("[SERVO] Ready via StackChan-BSP Motion; gliding home from yaw=%d pitch=%d in %lu ms\n",
                  yaw0, pitch0, (unsigned long)s_glide.durationMs);
    return true;
}

// Shared by the boot glide and servoGlideTo(): start the eased glide from
// (yaw0, pitch0) to (yaw1, pitch1), BSP 0.1 degree units. False if no task started.
static bool startGlide(int yaw0, int pitch0, int yaw1, int pitch1, ServoPathFn pathFn) {
    // The glide starts exactly where the head is: this first move resyncs the
    // BSP animation with the measured angle (no jump). Torque stays on for the
    // whole glide (no sag at the slow ends of the path).
    // If it is where the last command left it, start from that command: the
    // resync reads the servo again unchecked, and a failed read would jerk it.
    const bool inPlace = lastCommandMs != 0 && abs(yaw0 - lastYawAngle) <= GLIDE_IN_PLACE_BSP &&
                         abs(pitch0 - lastPitchAngle) <= GLIDE_IN_PLACE_BSP;
    if (inPlace) {
        yaw0 = lastYawAngle;
        pitch0 = lastPitchAngle;
    }
    M5StackChan.Motion.setAutoTorqueReleaseEnabled(false);
    M5StackChan.Motion.setAutoAngleSyncEnabled(!inPlace);
    M5StackChan.Motion.move(yaw0, pitch0, BOOT_TRACK_SPEED_BSP);
    M5StackChan.Motion.setAutoAngleSyncEnabled(false);
    noteCommand(yaw0, pitch0, BOOT_TRACK_SPEED_BSP);

    const float dist = fmaxf(fabsf((float)(yaw1 - yaw0)), fabsf((float)(pitch1 - pitch0))) / 10.0f;
    uint32_t ms = (uint32_t)(dist / BOOT_GLIDE_DEG_PER_S * 1000.0f);
    if (ms < BOOT_GLIDE_MIN_MS) ms = BOOT_GLIDE_MIN_MS;
    if (ms > BOOT_GLIDE_MAX_MS) ms = BOOT_GLIDE_MAX_MS;
    s_glide = {yaw0, pitch0, yaw1, pitch1, ms};

    if (s_glideLock == nullptr) s_glideLock = xSemaphoreCreateMutex();
    s_bootGlideCancel = false;
    s_pathFn = pathFn;
    s_bootGlideActive = s_glideLock != nullptr &&
                        xTaskCreatePinnedToCore(bootGlideTask, "servo_glide", 3072, nullptr, 2, nullptr, 1) == pdPASS;
    return s_bootGlideActive;
}

bool servoGlideHome() {
    return servoGlideTo(HOME_YAW_BSP / 10.0f, HOME_PITCH_BSP / 10.0f);
}

bool isServoPathActive() { return s_bootGlideActive && !s_bootGlideCancel && s_pathFn != nullptr; }

bool servoStop() {
    cancelGesture();
    // A cancelled glide sends no more steps; wait (<= ~60 ms) for its task to end.
    for (int i = 0; i < 6 && s_bootGlideActive; ++i) delay(10);
    return !s_bootGlideActive;
}

static bool glideThenFollow(float yawDeg, float pitchDeg, ServoPathFn pathFn);

bool servoGlideTo(float yawDeg, float pitchDeg) {
    return glideThenFollow(yawDeg, pitchDeg, nullptr);
}

bool servoFollowPath(float startYawDeg, float startPitchDeg, ServoPathFn fn, uint32_t* glideMs) {
    if (fn == nullptr || !glideThenFollow(startYawDeg, startPitchDeg, fn)) return false;
    if (glideMs) *glideMs = s_glide.durationMs;
    return true;
}

static bool glideThenFollow(float yawDeg, float pitchDeg, ServoPathFn pathFn) {
    if (!servoReady || !isfinite(yawDeg) || !isfinite(pitchDeg)) return false;
    const int yaw1 = degToBspAngle(clampf(yawDeg, YAW_MIN_DEG, YAW_MAX_DEG));
    const int pitch1 = degToBspAngle(clampf(pitchDeg, PITCH_MIN_DEG, PITCH_MAX_DEG));
    if (pathFn == nullptr && s_pathFn == nullptr && s_bootGlideActive && !s_bootGlideCancel && s_glide.yaw1 == yaw1 && s_glide.pitch1 == pitch1) {
        // Already on its way there; a gesture waiting for this glide is off.
        gestureAfterGlide = false;
        activeGesture = GESTURE_NONE;
        gestureStep = 0;
        nextGestureStepMs = 0;
        return true;
    }
    if (!servoStop()) {
        Serial.println("[SERVO] Glide skipped: previous glide still ending");
        return false;
    }
    int yaw0 = 0;
    int pitch0 = 0;
    bool readOk = readHeadAngles(yaw0, pitch0);
    for (int retry = 0; retry < 3 && !readOk; ++retry) {
        delay(5);
        readOk = readHeadAngles(yaw0, pitch0);
    }
    if (!readOk) {
        // Read failed: any move from a guessed start could whip the head,
        // so do not move at all (like initServo()).
        Serial.printf("[SERVO] Glide skipped: position read failed (yaw=%d pitch=%d)\n", yaw0, pitch0);
        return false;
    }
    if (!startGlide(yaw0, pitch0, yaw1, pitch1, pathFn)) {
        // No task: stay where we are rather than a fast spring move.
        M5StackChan.Motion.setAutoTorqueReleaseEnabled(true);
        Serial.println("[SERVO] Glide skipped: no glide task");
        return false;
    }
    Serial.printf("[SERVO] Gliding from yaw=%d pitch=%d to yaw=%d pitch=%d in %lu ms\n", yaw0, pitch0,
                  yaw1, pitch1, (unsigned long)s_glide.durationMs);
    return true;
}

bool servoMove(float yawDeg, float pitchDeg, int speedPct) {
    if (!servoReady) return false;
    if (!isfinite(yawDeg) || !isfinite(pitchDeg)) {
        Serial.println("[SERVO] Move rejected: non-finite angle");
        return false;
    }
    cancelGesture();

    yawDeg = clampf(yawDeg, YAW_MIN_DEG, YAW_MAX_DEG);
    pitchDeg = clampf(pitchDeg, PITCH_MIN_DEG, PITCH_MAX_DEG);

    int yawAngle = degToBspAngle(yawDeg);
    int pitchAngle = degToBspAngle(pitchDeg);
    int speed = speedToBspSpeed(speedPct);

    M5StackChan.Motion.move(yawAngle, pitchAngle, speed);
    noteCommand(yawAngle, pitchAngle, speed);

    Serial.printf("[SERVO] Move yaw=%.1f pitch=%.1f speed=%d%% (bsp: %d,%d speed=%d)\n",
                  yawDeg, pitchDeg, speedPct, yawAngle, pitchAngle, speed);
    return true;
}

bool servoHome(int speedPct) {
    if (!servoReady) return false;
    cancelGesture();
    int speed = speedToBspSpeed(speedPct);
    M5StackChan.Motion.move(HOME_YAW_BSP, HOME_PITCH_BSP, speed);
    noteCommand(HOME_YAW_BSP, HOME_PITCH_BSP, speed);
    Serial.println("[SERVO] Home");
    return true;
}

bool servoNod(bool limited) {
    if (!startGesture(GESTURE_NOD, limited)) return false;
    Serial.println("[SERVO] Nod");
    return true;
}

bool servoShake(bool limited) {
    if (!startGesture(GESTURE_SHAKE, limited)) return false;
    Serial.println("[SERVO] Shake");
    return true;
}

void updateServoGesture() {
    if (!servoReady || activeGesture == GESTURE_NONE) return;
    if (gestureAfterGlide) {
        if (s_bootGlideActive) return;
        gestureAfterGlide = false;
    }

    unsigned long now = millis();
    if (nextGestureStepMs != 0 && now < nextGestureStepMs) return;

    if (activeGesture == GESTURE_NOD) {
        switch (gestureStep) {
            case 0:
                M5StackChan.Motion.moveY(300, 500);
                nextGestureStepMs = now + 350;
                break;
            case 1:
                M5StackChan.Motion.moveY(HOME_PITCH_BSP, 600);  // lowest safe tilt (10 deg)
                nextGestureStepMs = now + 350;
                break;
            case 2:
                M5StackChan.Motion.moveY(300, 500);
                nextGestureStepMs = now + 350;
                break;
            case 3:
                M5StackChan.Motion.move(HOME_YAW_BSP, HOME_PITCH_BSP, 500);
                noteCommand(HOME_YAW_BSP, HOME_PITCH_BSP, 500);
                activeGesture = GESTURE_NONE;
                nextGestureStepMs = 0;
                break;
        }
    } else if (activeGesture == GESTURE_SHAKE) {
        switch (gestureStep) {
            case 0:
                M5StackChan.Motion.moveX(-400, 600);
                nextGestureStepMs = now + 300;
                break;
            case 1:
                M5StackChan.Motion.moveX(400, 600);
                nextGestureStepMs = now + 300;
                break;
            case 2:
                M5StackChan.Motion.moveX(-400, 600);
                nextGestureStepMs = now + 300;
                break;
            case 3:
                M5StackChan.Motion.move(HOME_YAW_BSP, HOME_PITCH_BSP, 500);
                noteCommand(HOME_YAW_BSP, HOME_PITCH_BSP, 500);
                activeGesture = GESTURE_NONE;
                nextGestureStepMs = 0;
                break;
        }
    }
    gestureStep++;
}

ServoStatus getServoStatus() {
    ServoStatus status;
    status.ready = servoReady;
    status.lastCommandOk = lastCommandOk;
    status.lastYawRaw = lastYawAngle;
    status.lastPitchRaw = lastPitchAngle;
    status.lastYawResult = 1;
    status.lastPitchResult = 1;
    status.lastCommandMs = lastCommandMs;
    status.gestureActive = activeGesture != GESTURE_NONE;
    status.gestureName = gestureName();

    if (servoReady && s_bootGlideActive) {
        // The glide task owns the servo UART: report the last step instead
        // of reading (no lock between the loop and the task).
        status.yaw.ok = true;
        status.yaw.position = lastYawAngle;
        status.yaw.moving = 1;
        status.yaw.speed = lastSpeed;
        status.pitch.ok = true;
        status.pitch.position = lastPitchAngle;
        status.pitch.moving = 1;
        status.pitch.speed = lastSpeed;
    } else if (servoReady) {
        status.yaw.ok = true;
        status.yaw.position = M5StackChan.Motion.getCurrentYawAngle();
        status.yaw.moving = M5StackChan.Motion.isYawMoving() ? 1 : 0;
        status.yaw.speed = lastSpeed;

        status.pitch.ok = true;
        status.pitch.position = M5StackChan.Motion.getCurrentPitchAngle();
        status.pitch.moving = M5StackChan.Motion.isPitchMoving() ? 1 : 0;
        status.pitch.speed = lastSpeed;
    }

    return status;
}
