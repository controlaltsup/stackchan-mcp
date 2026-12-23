#ifndef SERVO_SERVICE_H
#define SERVO_SERVICE_H

#include <Arduino.h>

/**
 * Stack-chan Servo Control Service
 * Uses SCServo (SCSCL) bus servos via UART1 (GPIO 6 TX, GPIO 7 RX)
 * Yaw servo: ID 1, ±128 degrees
 * Pitch servo: ID 2, 10-80 degrees (M5Stack recommends 5-85; 5 deg margin)
 */

struct ServoFeedback {
    bool ok = false;
    int position = -1;
    int speed = -1;
    int load = -1;
    int voltage = -1;
    int temperature = -1;
    int moving = -1;
    int current = -1;
};

struct ServoStatus {
    bool ready = false;
    bool lastCommandOk = false;
    int lastYawRaw = -1;
    int lastPitchRaw = -1;
    int lastYawResult = 0;
    int lastPitchResult = 0;
    unsigned long lastCommandMs = 0;
    bool gestureActive = false;
    const char* gestureName = "none";
    ServoFeedback yaw;
    ServoFeedback pitch;
};

// Initialize servo UART and set home position
bool initServo();

// Returns true if servo initialized successfully
bool isServoReady();

// Move head to position (degrees)
// yawDeg: -128 to 128 (left/right)
// pitchDeg: clamped to 10..80 (up); yawDeg: clamped to -128..128
// speedPct: 0-100 (movement speed, 100=fastest)
bool servoMove(float yawDeg, float pitchDeg, int speedPct = 50);

// Return to home position (center)
bool servoHome(int speedPct = 50);

// Slow eased glide (~20 deg/s, like the boot glide), starting from the measured
// position. Angles are clamped as in servoMove(). Used by POST /move {"glide":true}.
bool servoGlideTo(float yawDeg, float pitchDeg);

// The same glide to the home pose. Used by sleep mode and POST /home.
bool servoGlideHome();

// Nod "yes" gesture. limited=true: skipped (returns false) if any gesture
// started less than STACKCHAN_GESTURE_MIN_GAP_MS (20 s) ago ("calm head").
bool servoNod(bool limited = false);

// Shake "no" gesture (same limited rule as servoNod).
bool servoShake(bool limited = false);

// Advance any active non-blocking gesture. Call from loop().
void updateServoGesture();

// True while a gesture runs or within windowMs of the last servo command.
bool servoBusyRecently(uint32_t windowMs);

// Read current servo feedback for diagnostics
ServoStatus getServoStatus();

#endif
