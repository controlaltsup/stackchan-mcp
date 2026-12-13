#include "led_service.h"
#include <M5StackChan.h>
#include "camera_service.h"

static constexpr int LED_COUNT = 12;

// Overall LED brightness, in percent of the requested colour. Changed at run
// time with POST /brightness (brightness_service, saved in NVS). Only the
// output is scaled: /led and /status.json still report the asked colour.
#ifndef STACKCHAN_LED_BRIGHTNESS_PCT
#define STACKCHAN_LED_BRIGHTNESS_PCT 100
#endif
static uint8_t s_ledPct = STACKCHAN_LED_BRIGHTNESS_PCT;

static uint8_t dimmed(uint8_t v) {
    return (uint8_t)((uint16_t)v * s_ledPct / 100);
}

static void showAll(uint8_t r, uint8_t g, uint8_t b) {
    M5StackChan.showRgbColor(dimmed(r), dimmed(g), dimmed(b));
}

static void setOne(int index, uint8_t r, uint8_t g, uint8_t b) {
    M5StackChan.setRgbColor(static_cast<uint8_t>(index), dimmed(r), dimmed(g), dimmed(b));
}

// Colours last set through setLedColor() (/led, voice commands): the pet
// glow fades back to these.
static uint8_t s_base[LED_COUNT][3] = {};
static bool s_baseUniform = true;

// Temporary glow (petting, cards, gestures): one colour for s_fxHoldMs,
// then a fade back to the base colours. A newer glow replaces an older one.
static constexpr uint32_t FX_STEP_MS = 30;
static bool s_fxActive = false;
static uint8_t s_fx[3] = {};
static uint32_t s_fxHoldMs = 0;
static uint32_t s_fxFadeMs = 1;
static uint32_t s_fxStartMs = 0;
static uint32_t s_fxLastStepMs = 0;

bool setLedColor(int index, uint8_t r, uint8_t g, uint8_t b, const char** error) {
    // The camera owns the internal I2C bus during a burst session; the IO
    // expander that drives the LEDs lives on that same bus.
    if (isCameraSessionActive()) {
        if (error) *error = "camera session active; try again in a moment";
        return false;
    }
    if (index >= LED_COUNT) {
        if (error) *error = "index must be -1 (all) or 0-11";
        return false;
    }
    s_fxActive = false;  // a new colour wins over any glow
    if (index < 0) {
        for (auto& c : s_base) {
            c[0] = r;
            c[1] = g;
            c[2] = b;
        }
        s_baseUniform = true;
        showAll(r, g, b);
    } else {
        s_base[index][0] = r;
        s_base[index][1] = g;
        s_base[index][2] = b;
        s_baseUniform = false;
        setOne(index, r, g, b);
        M5StackChan.refreshRgb();
    }
    return true;
}

static uint32_t s_fxId = 0;  // identifies the glow currently showing

uint32_t startLedFlash(uint8_t r, uint8_t g, uint8_t b, uint32_t holdMs, uint32_t fadeMs) {
    if (isCameraSessionActive()) return 0;
    const uint32_t now = millis();
    // The same colour already showing just restarts its hold (no I2C write;
    // the IO expander shares the internal bus).
    const bool sameShowing = s_fxActive && now - s_fxStartMs < s_fxHoldMs &&
                             s_fx[0] == r && s_fx[1] == g && s_fx[2] == b;
    s_fx[0] = r;
    s_fx[1] = g;
    s_fx[2] = b;
    s_fxHoldMs = holdMs;
    s_fxFadeMs = fadeMs ? fadeMs : 1;
    s_fxActive = true;
    s_fxStartMs = now;
    s_fxLastStepMs = now;
    if (!sameShowing) showAll(r, g, b);
    if (++s_fxId == 0) s_fxId = 1;
    return s_fxId;
}

void endLedFlash(uint32_t id) {
    if (!s_fxActive || (id != 0 && id != s_fxId)) return;  // another glow took over
    const uint32_t now = millis();
    if (now - s_fxStartMs < s_fxHoldMs) {
        s_fxStartMs = now - s_fxHoldMs;  // skip the rest of the hold: fade now
        s_fxLastStepMs = 0;
    }
}

void startLedPetEffect() {
    startLedFlash(255, 64, 160, 2000, 1500);  // pink, 2 s + 1.5 s fade
}

void startLedEventFlash() {
    startLedFlash(0, 80, 255, 1000, 300);  // blue, 1 s + 0.3 s fade
}

void getLedState(uint8_t rgb[3], bool& uniform, bool& effectActive, uint8_t effectRgb[3]) {
    for (int i = 0; i < 3; ++i) {
        rgb[i] = s_base[0][i];
        effectRgb[i] = s_fx[i];
    }
    uniform = s_baseUniform;
    effectActive = s_fxActive;
}

static uint8_t mix(uint8_t from, uint8_t to, uint32_t k, uint32_t n) {
    return (uint8_t)((from * (n - k) + to * k) / n);
}

void updateLedEffect() {
    if (!s_fxActive) return;
    // The camera owns the internal bus: pause the glow (keep it active) so
    // it fades back to the base colour after the session instead of
    // leaving the LEDs stuck on the glow colour.
    if (isCameraSessionActive()) return;
    const uint32_t now = millis();
    const uint32_t elapsed = now - s_fxStartMs;
    if (elapsed < s_fxHoldMs) return;  // the colour was written once at start
    if (now - s_fxLastStepMs < FX_STEP_MS) return;
    s_fxLastStepMs = now;
    const uint32_t n = s_fxFadeMs;
    const uint32_t k = elapsed - s_fxHoldMs >= n ? n : elapsed - s_fxHoldMs;
    if (s_baseUniform) {
        showAll(mix(s_fx[0], s_base[0][0], k, n), mix(s_fx[1], s_base[0][1], k, n),
                                 mix(s_fx[2], s_base[0][2], k, n));
    } else {
        for (int i = 0; i < LED_COUNT; ++i) {
            setOne(i, mix(s_fx[0], s_base[i][0], k, n), mix(s_fx[1], s_base[i][1], k, n),
                                    mix(s_fx[2], s_base[i][2], k, n));
        }
        M5StackChan.refreshRgb();
    }
    if (k >= n) s_fxActive = false;  // back on the base colours
}

uint8_t getLedBrightnessPct() { return s_ledPct; }

void setLedBrightnessPct(uint8_t pct) {
    if (pct > 100) pct = 100;
    s_ledPct = pct;
    // Show the base colours again at the new level (a running glow picks it
    // up on its next fade step). The camera owns the bus during a session:
    // then the new level shows on the next LED write.
    if (isCameraSessionActive() || s_fxActive) return;
    if (s_baseUniform) {
        showAll(s_base[0][0], s_base[0][1], s_base[0][2]);
    } else {
        for (int i = 0; i < LED_COUNT; ++i) setOne(i, s_base[i][0], s_base[i][1], s_base[i][2]);
        M5StackChan.refreshRgb();
    }
}
