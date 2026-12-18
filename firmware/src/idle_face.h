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
// no idle moves. A face change from voice (mic), touch, playback or a host
// command wakes it, and since 17-dic also lifting, tilting or shaking the
// robot (motion_service); gestures and cards do not.
bool isDeepSleep();
// Sleep mode (POST /sleep, stackchan_sleep): screen and LEDs off, head glides
// home, no idle moves or motion reactions. A touch on the head, an action
// command (speak, move, face, LED, gesture, music) or POST /sleep wake ends it
// and brings back the brightness, LEDs and face it had before.
bool isSleepMode();
void enterSleepMode();
void exitSleepMode(const char* reason);
// Night mode (17-dic): quiet hours 23-8 (time_service) and STACKCHAN_IDLE_SLEEP_MS
// without activity: sleepy face (as usual after 1 min), dim screen
// (brightness_service), no idle moves, LED notifications off. Any activity
// ends it until the next idle minute.
bool isNightMode();
// Standby behaviour (POST /standby, saved in NVS): level off/calm/normal/
// lively (how far and how often the head moves while idle) and pace
// slow/normal/fast. Unknown names: false, nothing changed. nullptr/"" keeps.
bool setStandby(const char* level, const char* pace);
const char* getStandbyLevelName();
const char* getStandbyPaceName();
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
