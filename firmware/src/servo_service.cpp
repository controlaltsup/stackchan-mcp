#include "servo_service.h"
#include <Arduino.h>
#include <math.h>
#include <M5StackChan.h>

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

// Boot homing speed on the BSP 0..1000 scale (spring stiffness; 0 = slowest).
static constexpr int BOOT_HOME_SPEED_BSP = 100;
static bool servoReady = false;
static bool lastCommandOk = false;
static int lastYawAngle = 0;
static int lastPitchAngle = 0;
static int lastSpeed = 0;
static unsigned long lastCommandMs = 0;

enum GestureKind {
    GESTURE_NONE = 0,
    GESTURE_NOD,
    GESTURE_SHAKE,
};

static GestureKind activeGesture = GESTURE_NONE;
static uint8_t gestureStep = 0;
static unsigned long nextGestureStepMs = 0;

bool isServoReady() { return servoReady; }

bool servoBusyRecently(uint32_t windowMs) {
    return activeGesture != GESTURE_NONE || (lastCommandMs != 0 && millis() - lastCommandMs < windowMs);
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

static bool startGesture(GestureKind gesture) {
    if (!servoReady || activeGesture != GESTURE_NONE) return false;
    activeGesture = gesture;
    gestureStep = 0;
    nextGestureStepMs = 0;
    return true;
}

static void cancelGesture() {
    activeGesture = GESTURE_NONE;
    gestureStep = 0;
    nextGestureStepMs = 0;
}

bool initServo() {
    // M5StackChan.begin() performs the official hardware initialization,
    // including servo VM_EN power control through the IO expander.
    M5StackChan.Motion.setAutoTorqueReleaseEnabled(true);
    // Gentle boot homing. The BSP drives each servo through a software spring
    // animation (50 Hz); "speed" 0..1000 only sets the spring stiffness
    // (0 = slowest, never "max" as on raw SCS servos). 100 glides home in
    // ~1.5 s in the background without blocking setup().
    // Read where the head really is (0.1 degree units; works with torque off,
    // a failed read comes back clamped to the servo limit).
    // A failed UART read comes back as exactly the BSP limit (yaw +/-1280,
    // pitch 0 or 900), which would make the glide start at 0 degrees tilt.
    auto plausible = [](int yaw, int pitch) {
        return yaw > -1280 && yaw < 1280 && pitch > 0 && pitch < 900;
    };
    int yaw0 = M5StackChan.Motion.getCurrentYawAngle();
    int pitch0 = M5StackChan.Motion.getCurrentPitchAngle();
    for (int retry = 0; retry < 2 && !plausible(yaw0, pitch0); ++retry) {
        delay(20);
        yaw0 = M5StackChan.Motion.getCurrentYawAngle();
        pitch0 = M5StackChan.Motion.getCurrentPitchAngle();
    }
    const bool readOk = plausible(yaw0, pitch0);
    // With a good reading, let this first move start its animation from the
    // measured angle (no jump). The target is always home (inside 10..80
    // degrees), so the glide stays between the current pose and home.
    // Without one, keep the start the BSP took at init and just move home.
    M5StackChan.Motion.setAutoAngleSyncEnabled(readOk);
    M5StackChan.Motion.move(HOME_YAW_BSP, HOME_PITCH_BSP, BOOT_HOME_SPEED_BSP);
    M5StackChan.Motion.setAutoAngleSyncEnabled(false);
    noteCommand(HOME_YAW_BSP, HOME_PITCH_BSP, BOOT_HOME_SPEED_BSP);
    servoReady = true;
    Serial.printf("[SERVO] Ready via StackChan-BSP Motion; gliding home from yaw=%d pitch=%d (%s) speed=%d\n",
                  yaw0, pitch0, readOk ? "measured" : "read failed, init start", BOOT_HOME_SPEED_BSP);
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

bool servoNod() {
    if (!startGesture(GESTURE_NOD)) return false;
    Serial.println("[SERVO] Nod");
    return true;
}

bool servoShake() {
    if (!startGesture(GESTURE_SHAKE)) return false;
    Serial.println("[SERVO] Shake");
    return true;
}

void updateServoGesture() {
    if (!servoReady || activeGesture == GESTURE_NONE) return;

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

    if (servoReady) {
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
