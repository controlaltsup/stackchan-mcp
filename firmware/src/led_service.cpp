#include "led_service.h"
#include <M5StackChan.h>
#include "camera_service.h"
#include <M5Unified.h>
#include "idle_face.h"
#include "time_service.h"

static constexpr int LED_COUNT = 12;

// Overall LED brightness, in percent of the requested colour. Changed at run
// time with POST /brightness (brightness_service, saved in NVS). Only the
// output is scaled: /led and /status.json still report the asked colour.
#ifndef STACKCHAN_LED_BRIGHTNESS_PCT
#define STACKCHAN_LED_BRIGHTNESS_PCT 100
#endif
static uint8_t s_ledPct = STACKCHAN_LED_BRIGHTNESS_PCT;

// LEDs off when nobody is interacting (17-dic): after this long without
// activity (and no glow running) the LEDs go dark; the colours set with /led
// are kept and come back with the next activity. 0 keeps them always on.
#ifndef STACKCHAN_LED_IDLE_OFF_MS
#define STACKCHAN_LED_IDLE_OFF_MS 60000UL
#endif
static bool s_outputOn = true;   // false: LEDs dark (idle or sleep), base kept
static bool s_sleepLeds = false; // sleep mode: dark until wake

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
    const bool wasDark = !s_outputOn;
    s_outputOn = true;   // a host colour is activity: show it now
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
        if (wasDark) {
            for (int i = 0; i < LED_COUNT; ++i) setOne(i, s_base[i][0], s_base[i][1], s_base[i][2]);
        } else {
            setOne(index, r, g, b);
        }
        M5StackChan.refreshRgb();
    }
    return true;
}

static uint32_t s_fxId = 0;  // identifies the glow currently showing

uint32_t startLedFlash(uint8_t r, uint8_t g, uint8_t b, uint32_t holdMs, uint32_t fadeMs) {
    if (isCameraSessionActive() || s_sleepLeds) return 0;  // asleep: no glows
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
    s_outputOn = true;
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

// Touch and card glows are "notifications": not during quiet hours (23-8).
void startLedPetEffect() {
    if (isQuietHours()) return;
    startLedFlash(255, 64, 160, 2000, 1500);  // pink, 2 s + 1.5 s fade
}

void startLedEventFlash() {
    if (isQuietHours()) return;
    startLedFlash(0, 80, 255, 1000, 300);  // blue, 1 s + 0.3 s fade
}

static void showBase() {
    if (s_baseUniform) {
        showAll(s_base[0][0], s_base[0][1], s_base[0][2]);
    } else {
        for (int i = 0; i < LED_COUNT; ++i) setOne(i, s_base[i][0], s_base[i][1], s_base[i][2]);
        M5StackChan.refreshRgb();
    }
}

void setLedSleep(bool sleeping) {
    s_sleepLeds = sleeping;
    if (sleeping) s_fxActive = false;
    if (isCameraSessionActive()) return;  // applied by updateLedEffect() later
    if (sleeping) {
        if (s_outputOn) M5StackChan.showRgbColor(0, 0, 0);
        s_outputOn = false;
    } else if (!s_outputOn) {
        s_outputOn = true;
        showBase();
    }
}

// HSV hue (0-359) at full saturation/value to RGB.
static void hueToRgb(int hue, uint8_t& r, uint8_t& g, uint8_t& b) {
    hue %= 360;
    const int sector = hue / 60;
    const uint8_t x = (uint8_t)((hue % 60) * 255 / 60);
    switch (sector) {
        case 0: r = 255; g = x; b = 0; break;
        case 1: r = 255 - x; g = 255; b = 0; break;
        case 2: r = 0; g = 255; b = x; break;
        case 3: r = 0; g = 255 - x; b = 255; break;
        case 4: r = x; g = 0; b = 255; break;
        default: r = 255; g = 0; b = 255 - x; break;
    }
}

bool setLedRainbow(const char** error) {
    if (isCameraSessionActive()) {
        if (error) *error = "camera session active; try again in a moment";
        return false;
    }
    s_fxActive = false;
    s_outputOn = true;
    for (int i = 0; i < LED_COUNT; ++i) {
        // 0-5 left and 6-11 right: each side gets the whole rainbow.
        hueToRgb((i % 6) * 60, s_base[i][0], s_base[i][1], s_base[i][2]);
    }
    s_baseUniform = false;
    showBase();
    return true;
}

void ledBootRainbow(uint32_t durationMs) {
    if (isCameraSessionActive() || durationMs < 3) return;
    const uint32_t start = millis();
    while (true) {
        const uint32_t t = millis() - start;
        if (t >= durationMs) break;
        // A rainbow that turns around the 12 LEDs and fades out at the end.
        const uint32_t fadeFrom = durationMs * 2 / 3;
        const uint32_t level = t < fadeFrom ? 100 : 100 - (t - fadeFrom) * 100 / (durationMs - fadeFrom);
        for (int i = 0; i < LED_COUNT; ++i) {
            uint8_t r, g, b;
            hueToRgb((int)(i * 30 + t * 360 / 1000), r, g, b);
            setOne(i, (uint8_t)(r * level / 100 / 3), (uint8_t)(g * level / 100 / 3), (uint8_t)(b * level / 100 / 3));
        }
        M5StackChan.refreshRgb();
        delay(30);
    }
    s_outputOn = true;
    showBase();
}

// Low battery: a short dim red pulse every 5 s while the LEDs are dark,
// also at night and in sleep mode. Battery read every 30 s.
static constexpr uint32_t BAT_READ_MS = 30000;
static constexpr uint32_t BAT_PULSE_EVERY_MS = 5000;
static constexpr uint32_t BAT_PULSE_ON_MS = 400;
static uint32_t s_batReadMs = 0;
static bool s_batLow = false;
static uint32_t s_batPulseMs = 0;
static bool s_batPulseOn = false;

bool isBatteryLow() { return s_batLow; }
bool isLedOutputOn() { return s_outputOn; }

static void readBattery(uint32_t now) {
    if (s_batReadMs != 0 && now - s_batReadMs < BAT_READ_MS) return;
    s_batReadMs = now;
    const int mv = M5.Power.getBatteryVoltage();
    const int level = M5.Power.getBatteryLevel();
    const int vbus = M5.Power.getVBUSVoltage();
    // Battery present (mv > 3000), 15 % or less, and not on USB power.
    s_batLow = mv > 3000 && level >= 0 && level <= 15 && vbus < 4000;
}

static void updateIdleGate(uint32_t now) {
    (void)now;
    if (s_sleepLeds) {
        if (s_outputOn) {
            M5StackChan.showRgbColor(0, 0, 0);
            s_outputOn = false;
        }
        return;
    }
#if STACKCHAN_LED_IDLE_OFF_MS > 0
    const bool idle = msSinceActivity() >= STACKCHAN_LED_IDLE_OFF_MS;
    if (s_outputOn && idle && !s_fxActive) {
        M5StackChan.showRgbColor(0, 0, 0);
        s_outputOn = false;
        s_batPulseOn = false;
    } else if (!s_outputOn && !idle) {
        s_outputOn = true;
        s_batPulseOn = false;
        showBase();
    }
#endif
}

static void updateBatteryPulse(uint32_t now) {
    readBattery(now);
    if (s_outputOn) return;  // only while dark
    if (!s_batLow) {
        if (s_batPulseOn) {
            M5StackChan.showRgbColor(0, 0, 0);
            s_batPulseOn = false;
        }
        return;
    }
    if (!s_batPulseOn && now - s_batPulseMs >= BAT_PULSE_EVERY_MS) {
        s_batPulseMs = now;
        s_batPulseOn = true;
        M5StackChan.showRgbColor(40, 0, 0);  // dim red, not scaled by led_pct
    } else if (s_batPulseOn && now - s_batPulseMs >= BAT_PULSE_ON_MS) {
        s_batPulseOn = false;
        M5StackChan.showRgbColor(0, 0, 0);
    }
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
    // The camera owns the internal bus: pause the glow (keep it active) so
    // it fades back to the base colour after the session instead of
    // leaving the LEDs stuck on the glow colour.
    if (isCameraSessionActive()) return;
    const uint32_t now = millis();
    updateIdleGate(now);
    updateBatteryPulse(now);
    if (!s_outputOn) {  // dark (idle or sleep): never fade a glow back in
        s_fxActive = false;
        return;
    }
    if (!s_fxActive) return;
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
    if (isCameraSessionActive() || s_fxActive || !s_outputOn) return;
    showBase();
}
