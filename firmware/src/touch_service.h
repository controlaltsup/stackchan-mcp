#pragma once

#include <stdint.h>

struct TouchRuntimeStatus {
    bool available = false;
    bool suspended = false;
    bool pettingActive = false;
    uint8_t intensities[3] = {0, 0, 0};
    const char* lastEvent = "none";
    uint32_t lastEventMs = 0;
    uint32_t petCount = 0;
    uint32_t suppressedPetCount = 0;
    uint32_t recordRequestCount = 0;
    uint32_t recordStartFailureCount = 0;
    uint32_t resumeFailureCount = 0;
    uint8_t sensitivity = 3;       // of the sensor: 0 (most) to 7 (least)
    uint32_t lastTouchMs = 0;      // how long the last touch was
    uint32_t tooLongCount = 0;     // presses too long to be a person who wants to talk
};

// M5StackChan.begin() initializes the driver. This probe records whether the
// Si12T is actually reachable on the shared internal I2C bus.
bool initTouchService();

// Consume one-shot touch events after M5StackChan.update().
void updateTouchService();

// The CoreS3 camera shares GPIO 11/12 with the internal I2C bus. Snapshot code
// must suspend touch before taking the bus and resume it on every exit path.
void suspendTouchService();
bool resumeTouchService();

TouchRuntimeStatus getTouchRuntimeStatus();

// 0 (most sensitive) to 7; 3 is the factory one. Saved on the robot.
bool setTouchSensitivity(int level);

// True while the head is touched or within windowMs after (stroking moves the
// head a little, which the IMU must not read as a lift or tilt).
bool touchContactRecently(uint32_t windowMs);
