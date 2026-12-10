#pragma once
#include "config_loader.h"  // so config.h overrides take effect

// Every STACKCHAN_ENV_OVERLAY_MS, read the ENV unit and the AM2302 so the
// status page (/status) and /status.json always have fresh values. The
// "Ambiente" box on the LCD (temperature, humidity, pressure, gas) is off;
// set STACKCHAN_ENV_OVERLAY_SCREEN to 1 in config.h to show it again for 4 s
// after each reading. Skipped during camera sessions, audio playback, PCM
// streams, mic recording and right after servo moves (with the box on, also
// in deep sleep and while another overlay is up); when
// blocked it retries a few seconds later. It is not activity: it never
// wakes the robot or resets the sleep timers. 0 disables it.
#ifndef STACKCHAN_ENV_OVERLAY_MS
#define STACKCHAN_ENV_OVERLAY_MS 60000UL
#endif

#ifndef STACKCHAN_ENV_OVERLAY_SCREEN
#define STACKCHAN_ENV_OVERLAY_SCREEN 0
#endif

// Call from loop().
void updateEnvOverlay();
