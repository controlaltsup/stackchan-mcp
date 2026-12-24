#include "env_overlay.h"
#include <Arduino.h>
#include <math.h>
#include <string.h>
#include "camera_service.h"
#include "dht_service.h"
#include "env_history.h"
#include "env_service.h"
#include "face_service.h"
#include "idle_face.h"
#include "mic_service.h"
#include "pcm_stream_service.h"
#include "playback_service.h"
#include "servo_service.h"

static constexpr uint32_t OVERLAY_SHOW_MS = 4000;  // up to 4 lines: T/H, pressure, gas, AM2302
static constexpr uint32_t BLOCKED_RETRY_MS = 4000;
static uint32_t s_nextMs = 0;

static bool blocked() {
#if STACKCHAN_ENV_OVERLAY_SCREEN
    // Only matters when the box is drawn: never cover another overlay, and
    // keep the old "not while asleep" behaviour.
    if (isDeepSleep() || isFaceOverlayActive()) return true;
#endif
    // The sensors share buses and time with these, so the reading waits.
    return isCameraSessionActive() || isPlaybackActive() || isPcmStreamActive() ||
           strcmp(getMicStateName(), "idle") != 0 || servoBusyRecently(3000);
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

    char body[160] = "";
    float t = NAN, h = NAN, p = NAN;
    float gasForHistory = NAN;  // ENV Pro gas, for the 24 h chart
    if (isEnvAvailable() && readEnv(t, h, p)) {
        size_t len = 0;
        if (!isnan(t) && !isnan(h)) len = snprintf(body, sizeof(body), "%.1f\xC2\xB0" "C  %.0f%%", t, h);
        else if (!isnan(t)) len = snprintf(body, sizeof(body), "%.1f\xC2\xB0" "C", t);
        if (!isnan(p) && len < sizeof(body)) {
            len += snprintf(body + len, sizeof(body) - len, "%s%.1f hPa", len ? "\n" : "", p);
        }
        // ENV Pro gas resistance (last value, refreshed once a minute).
        float gas = NAN;
        uint32_t gasAge = 0;
        // Only a fresh value (under 3 min) goes into the 24 h history.
        if (envGasResistance(gas, gasAge) && !isnan(gas) && gasAge < 180000) gasForHistory = gas;
        if (envGasResistance(gas, gasAge) && !isnan(gas) && len < sizeof(body)) {
            len += snprintf(body + len, sizeof(body) - len, "%sGas %.1f k\xCE\xA9", len ? "\n" : "", gas / 1000.0f);
        }
        if (len >= sizeof(body)) body[sizeof(body) - 1] = '\0';
    }
    // AM2302: only its cached reading once found (never the pin search here).
    float at = NAN, ah = NAN;
    if (dhtPin() >= 0 && readDht(at, ah)) {
        const size_t len = strlen(body);
        snprintf(body + len, sizeof(body) - len, "%s%.1f\xC2\xB0" "C %.0f%%", len ? "\nAM2302 " : "", at, ah);
    }
    // 24 h chart on /status: the ENV unit first, the AM2302 if it is the only one.
    if (!isnan(t)) envHistoryOffer(t, h, p, gasForHistory);
    else if (!isEnvAvailable() && !isnan(at)) envHistoryOffer(at, ah, NAN);
    if (!body[0]) return;  // no sensor or the read failed
#if STACKCHAN_ENV_OVERLAY_SCREEN
    showTextOverlay("Ambiente", body, OVERLAY_SHOW_MS);
#else
    (void)OVERLAY_SHOW_MS;  // values stay in the env/AM2302 caches for /status
#endif
#endif
}
