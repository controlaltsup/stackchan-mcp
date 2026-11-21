#ifndef MOTION_SERVICE_H
#define MOTION_SERVICE_H
#include <Arduino.h>
#include "config_loader.h"  // so config.h overrides take effect

// Shake detection with the CoreS3 IMU (BMI270): shaking the robot shows the
// "pouty" face for a few seconds, then it goes back to calm.
#ifndef STACKCHAN_SHAKE_POUTY_ENABLED
#define STACKCHAN_SHAKE_POUTY_ENABLED 1
#endif

void initMotionService();
void updateMotionService();  // call from loop()
// True if the IMU saw a strong jolt within windowMs (used to ignore body noise).
bool bodyMovedRecently(uint32_t windowMs);

#endif
