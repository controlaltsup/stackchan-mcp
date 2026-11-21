#pragma once
#include "config_loader.h"  // so config.h overrides take effect

// Every STACKCHAN_ENV_OVERLAY_MS, show temperature and humidity for ~2.5 s
// ("Ambiente": ENV III values, plus the AM2302 on a second line when both
// exist). Skipped in deep sleep, during camera/preview/overlays, audio
// playback, PCM streams, mic recording and right after servo moves; when
// blocked it retries a few seconds later. It is not activity: it never
// wakes the robot or resets the sleep timers. 0 disables it.
#ifndef STACKCHAN_ENV_OVERLAY_MS
#define STACKCHAN_ENV_OVERLAY_MS 60000UL
#endif

// Call from loop().
void updateEnvOverlay();
