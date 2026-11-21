#ifndef IDLE_FACE_H
#define IDLE_FACE_H
#include <Arduino.h>
#include "config_loader.h"  // so config.h overrides take effect

// Automatic faces:
//   - "thinking" while the robot is doing something (audio, camera, moves...)
//   - "calm" when the activity ends
//   - "sleepy" after STACKCHAN_IDLE_SLEEP_MS without any activity
// A face set explicitly through /face is kept until the robot falls asleep.
#ifndef STACKCHAN_AUTO_FACE_ENABLED
#define STACKCHAN_AUTO_FACE_ENABLED 1
#endif
#ifndef STACKCHAN_IDLE_SLEEP_MS
#define STACKCHAN_IDLE_SLEEP_MS 60000UL
#endif

#ifndef STACKCHAN_DEEP_SLEEP_MS
#define STACKCHAN_DEEP_SLEEP_MS 300000UL   // 5 min: look ahead, stop moving
#endif

// Call from HTTP handlers. busyMs > 0 shows "thinking" for at least that long.
void noteActivity(uint32_t busyMs = 0);
// Deep sleep (after STACKCHAN_DEEP_SLEEP_MS without commands): head centred,
// no idle moves. Only a face change from voice (mic), touch, playback or a
// host command wakes it; gestures, cards and shakes do not.
bool isDeepSleep();
// For the status page: time since the last noteActivity().
uint32_t msSinceActivity();
// Call from loop().
void updateIdleFace();

// Gentle random head movement while idle: after STACKCHAN_IDLE_WANDER_MS
// without activity, one slow move, then a random 15-60 s pause, and so on
// (also while asleep). Tilt stays well below the 80 degree hard cap.
#ifndef STACKCHAN_IDLE_WANDER_ENABLED
#define STACKCHAN_IDLE_WANDER_ENABLED 1
#endif
#ifndef STACKCHAN_IDLE_WANDER_MS
#define STACKCHAN_IDLE_WANDER_MS 30000UL
#endif

#endif
