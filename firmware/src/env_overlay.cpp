#include "env_overlay.h"
#include <Arduino.h>
#include <math.h>
#include <string.h>
#include "camera_service.h"
#include "dht_service.h"
#include "env_service.h"
#include "face_service.h"
#include "idle_face.h"
#include "mic_service.h"
#include "pcm_stream_service.h"
#include "playback_service.h"
#include "servo_service.h"

static constexpr uint32_t OVERLAY_SHOW_MS = 2000;  // same as card/gesture style, 2 s
static constexpr uint32_t BLOCKED_RETRY_MS = 4000;
static uint32_t s_nextMs = 0;

static bool blocked() {
    return isDeepSleep() || isCameraSessionActive() || isFaceOverlayActive() || isPlaybackActive() ||
           isPcmStreamActive() || strcmp(getMicStateName(), "idle") != 0 || servoBusyRecently(3000);
}

void updateEnvOverlay() {
#if STACKCHAN_ENV_OVERLAY_MS > 0
    const uint32_t now = millis();
    if (s_nextMs == 0) s_nextMs = now + STACKCHAN_ENV_OVERLAY_MS;
    if ((int32_t)(now - s_nextMs) < 0) return;
    if (blocked()) {
        s_nextMs = now + BLOCKED_RETRY_MS;
        return;
    }
    s_nextMs = now + STACKCHAN_ENV_OVERLAY_MS;

    char body[96] = "";
    float t = NAN, h = NAN, p = NAN;
    if (isEnvAvailable() && readEnv(t, h, p) && !isnan(t)) {
        if (!isnan(h)) snprintf(body, sizeof(body), "%.1f\xC2\xB0" "C %.0f%%", t, h);
        else snprintf(body, sizeof(body), "%.1f\xC2\xB0" "C", t);
    }
    // AM2302: only its cached reading once found (never the pin search here).
    float at = NAN, ah = NAN;
    if (dhtPin() >= 0 && readDht(at, ah)) {
        const size_t len = strlen(body);
        snprintf(body + len, sizeof(body) - len, "%s%.1f\xC2\xB0" "C %.0f%%", len ? "\nAM2302 " : "", at, ah);
    }
    if (!body[0]) return;  // no sensor or the read failed
    showTextOverlay("Ambiente", body, OVERLAY_SHOW_MS);
#endif
}
