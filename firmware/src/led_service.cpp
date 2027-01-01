#include "led_service.h"
#include <M5StackChan.h>
#include "camera_service.h"
#include "dance_service.h"
#include "mic_service.h"
#include <M5Unified.h>
#include "idle_face.h"
#include "time_service.h"
#include <Preferences.h>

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
// Rest light (31-dic, chosen by the person): from 8 to 23, idle LEDs show the
// base colours at this percent instead of going dark. Asleep, in the quiet
// hours (23-8) and on low battery they are dark as before. 0: always dark.
#ifndef STACKCHAN_LED_REST_PCT
#define STACKCHAN_LED_REST_PCT 20
#endif
static bool s_outputOn = true;   // false: LEDs resting or dark (idle or sleep), base kept
static bool s_restLit = false;   // while s_outputOn is false: the rest light was drawn
static bool s_sleepLeds = false; // sleep mode: dark until wake

// Own colour of this robot (sent by the PC, saved in NVS "ledown").
static uint8_t s_own[3] = {};
static bool s_hasOwn = false;
static bool s_ownLoaded = false;

static void loadOwnColour() {
    if (s_ownLoaded) return;
    s_ownLoaded = true;
    Preferences prefs;
    if (!prefs.begin("ledown", true)) return;
    const uint32_t v = prefs.getUInt("rgb", 0xFFFFFFFFu);
    prefs.end();
    if (v == 0xFFFFFFFFu) return;
    s_own[0] = (uint8_t)(v >> 16);
    s_own[1] = (uint8_t)(v >> 8);
    s_own[2] = (uint8_t)v;
    s_hasOwn = s_own[0] || s_own[1] || s_own[2];
}

bool getLedOwnColour(uint8_t rgb[3]) {
    loadOwnColour();
    if (!s_hasOwn) return false;
    memcpy(rgb, s_own, 3);
    return true;
}

void setLedOwnColour(uint8_t r, uint8_t g, uint8_t b) {
    loadOwnColour();
    const bool same = s_hasOwn && s_own[0] == r && s_own[1] == g && s_own[2] == b;
    s_own[0] = r;
    s_own[1] = g;
    s_own[2] = b;
    s_hasOwn = r || g || b;
    if (same) return;  // the PC sends it often: write the flash only on a change
    Preferences prefs;
    if (prefs.begin("ledown", false)) {
        prefs.putUInt("rgb", ((uint32_t)r << 16) | ((uint32_t)g << 8) | b);
        prefs.end();
    }
}

// Name of this robot (sent by the PC with the own colour, NVS "ledown").
static char s_robotName[24] = "";
static bool s_nameLoaded = false;

const char* getRobotName() {
    if (!s_nameLoaded) {
        s_nameLoaded = true;
        Preferences prefs;
        if (prefs.begin("ledown", true)) {
            if (prefs.isKey("name")) prefs.getString("name", s_robotName, sizeof(s_robotName));
            prefs.end();
        }
    }
    return s_robotName[0] ? s_robotName : "Stack-chan";
}

void setRobotName(const char* name) {
    if (!name || !name[0] || strlen(name) >= sizeof(s_robotName)) return;
    if (strcmp(getRobotName(), name) == 0) return;  // write the flash only on a change
    strlcpy(s_robotName, name, sizeof(s_robotName));
    Preferences prefs;
    if (prefs.begin("ledown", false)) {
        prefs.putString("name", s_robotName);
        prefs.end();
    }
}

static uint8_t dimmed(uint8_t v) {
    return (uint8_t)((uint16_t)v * s_ledPct / 100);
}

// A phone notice blinks: nobody else writes the LEDs until it ends. What the
// others wanted is kept in their own state and shown by endNotice().
static bool s_noticeOn = false;

static void showDark() {
    if (!s_noticeOn) M5StackChan.showRgbColor(0, 0, 0);
}

static void showAll(uint8_t r, uint8_t g, uint8_t b) {
    if (s_noticeOn) return;
    M5StackChan.showRgbColor(dimmed(r), dimmed(g), dimmed(b));
}

static void setOne(int index, uint8_t r, uint8_t g, uint8_t b) {
    if (s_noticeOn) return;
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

// Animated effect (breathe / wave / rainbow / random), drawn by
// updateLedEffect() every ANIM_STEP_MS while no glow is showing. It does not
// change s_base: when it ends the base colours come back.
enum LedAnim : uint8_t { ANIM_NONE, ANIM_BREATHE, ANIM_WAVE, ANIM_RAINBOW, ANIM_RANDOM };
static constexpr uint32_t ANIM_STEP_MS = 40;
static LedAnim s_anim = ANIM_NONE;

static uint32_t s_batReadMs = 0;
static bool s_batLow = false;
static uint32_t s_batPulseMs = 0;
static bool s_batPulseOn = false;
static uint32_t s_hostMs = 0;  // last colour or effect asked for: the beat lights wait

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
    s_hostMs = millis();
    s_anim = ANIM_NONE;  // and over any animation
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

// What the LEDs show while s_outputOn is false: the rest light or nothing.
static bool restLightWanted() {
    return STACKCHAN_LED_REST_PCT > 0 && !s_sleepLeds && !s_batLow && !isQuietHours();
}

static void showRest() {
    s_restLit = restLightWanted();
    if (!s_restLit) {
        showDark();
        return;
    }
    // The LED driver keeps 5-6 bits per channel (below 8 is off): with a low
    // overall brightness the rest light is raised so the colour still shows.
    uint32_t top = 0;
    for (const auto& c : s_base) top = max(top, (uint32_t)max(c[0], max(c[1], c[2])));
    uint32_t pct = STACKCHAN_LED_REST_PCT;
    if (top && s_ledPct) pct = min((uint32_t)100, max(pct, (160000 + top * s_ledPct - 1) / (top * s_ledPct)));
    const auto soft = [pct](uint8_t v) { return (uint8_t)(v * pct / 100); };
    if (s_baseUniform) {
        showAll(soft(s_base[0][0]), soft(s_base[0][1]), soft(s_base[0][2]));
        return;
    }
    if (s_noticeOn) return;
    for (int i = 0; i < LED_COUNT; ++i) setOne(i, soft(s_base[i][0]), soft(s_base[i][1]), soft(s_base[i][2]));
    M5StackChan.refreshRgb();
}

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
// Both glow in the robot's own colour once the PC has sent it.
void startLedPetEffect() {
    if (isQuietHours()) return;
    uint8_t c[3] = {255, 64, 160};  // pink until the PC sends the own colour
    getLedOwnColour(c);
    startLedFlash(c[0], c[1], c[2], 2000, 1500);  // 2 s + 1.5 s fade
}

void startLedEventFlash() {
    if (isQuietHours()) return;
    uint8_t c[3] = {0, 80, 255};  // blue until the PC sends the own colour
    getLedOwnColour(c);
    startLedFlash(c[0], c[1], c[2], 1000, 300);  // 1 s + 0.3 s fade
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
        s_outputOn = false;
        showRest();  // asleep: dark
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
    s_anim = ANIM_NONE;
    s_hostMs = millis();
    s_outputOn = true;
    for (int i = 0; i < LED_COUNT; ++i) {
        // 0-5 left and 6-11 right: each side gets the whole rainbow.
        hueToRgb((i % 6) * 60, s_base[i][0], s_base[i][1], s_base[i][2]);
    }
    s_baseUniform = false;
    showBase();
    return true;
}

// ---- animated effects -------------------------------------------------------

static uint8_t s_animRgb[3] = {};
static bool s_animCycleColours = false;  // a new colour at every cycle
static uint32_t s_animPeriodMs = 2000;
static uint32_t s_animStartMs = 0;
static uint32_t s_animDurationMs = 0;    // 0: no end
static uint32_t s_animLastStepMs = 0;
static uint32_t s_animCycle = 0;         // cycle number the colour belongs to
// "random": the effect being shown now and when it changes.
static LedAnim s_rndSub = ANIM_BREATHE;
static uint32_t s_rndSubStartMs = 0;
static uint32_t s_rndSubLenMs = 0;
static bool s_rndFixed = false;  // "random" with a colour: effects change, colour stays

static uint32_t animDefaultPeriod(LedAnim a) {
    switch (a) {
        case ANIM_BREATHE: return 2400;  // one breath (up and down)
        case ANIM_WAVE:    return 1200;  // one pass along the 6 LEDs of a side
        default:           return 3000;  // one turn of the rainbow
    }
}

static bool animKeepsLedsOn() { return s_anim != ANIM_NONE && s_animDurationMs != 0; }

// A bright colour with a random hue, different enough from the last one.
static void randomColour(uint8_t rgb[3]) {
    static int lastHue = -1000;
    int hue = 0;
    for (int tries = 0; tries < 6; ++tries) {
        hue = (int)(esp_random() % 360);
        int d = abs(hue - lastHue) % 360;
        if (d > 180) d = 360 - d;
        if (d >= 60) break;
    }
    lastHue = hue;
    hueToRgb(hue, rgb[0], rgb[1], rgb[2]);
}

static const char* animName(LedAnim a) {
    switch (a) {
        case ANIM_BREATHE: return "breathe";
        case ANIM_WAVE:    return "wave";
        case ANIM_RAINBOW: return "rainbow";
        case ANIM_RANDOM:  return "random";
        default:           return "";
    }
}

const char* getLedAnimationName() { return animName(s_anim); }

static void pickRandomSub(uint32_t now) {
    static const LedAnim subs[] = {ANIM_BREATHE, ANIM_WAVE, ANIM_RAINBOW};
    const uint32_t count = s_rndFixed ? 2 : 3;  // one colour: no rainbow
    LedAnim next = s_rndSub;
    while (next == s_rndSub) next = subs[esp_random() % count];
    s_rndSub = next;
    s_rndSubStartMs = now;
    s_rndSubLenMs = 5000 + esp_random() % 3000;  // 5-8 s each
    if (!s_rndFixed) randomColour(s_animRgb);
    s_animCycle = 0;
}

bool setLedAnimation(const char* name, bool hasColour, uint8_t r, uint8_t g, uint8_t b,
                     uint32_t periodMs, uint32_t durationMs, const char** error) {
    LedAnim a;
    if (!name || !*name || !strcmp(name, "none") || !strcmp(name, "off")) a = ANIM_NONE;
    else if (!strcmp(name, "breathe")) a = ANIM_BREATHE;
    else if (!strcmp(name, "wave")) a = ANIM_WAVE;
    else if (!strcmp(name, "rainbow")) a = ANIM_RAINBOW;
    else if (!strcmp(name, "random")) a = ANIM_RANDOM;
    else {
        if (error) *error = "effect must be breathe, wave, rainbow, random or none";
        return false;
    }
    if (isCameraSessionActive()) {
        if (error) *error = "camera session active; try again in a moment";
        return false;
    }
    const uint32_t now = millis();
    const bool wasShowing = s_anim != ANIM_NONE || s_fxActive;
    s_hostMs = now;
    s_fxActive = false;
    if (a == ANIM_NONE) {
        const bool was = wasShowing;
        s_anim = ANIM_NONE;
        if (was && s_outputOn) showBase();
        return true;
    }
    s_anim = a;
    s_animPeriodMs = periodMs ? constrain(periodMs, (uint32_t)300, (uint32_t)20000) : animDefaultPeriod(a);
    s_animDurationMs = durationMs > 600000UL ? 600000UL : durationMs;
    s_animStartMs = now;
    s_animLastStepMs = 0;
    s_animCycle = 0;
    s_animCycleColours = false;
    if (hasColour && (r || g || b)) {
        s_animRgb[0] = r;
        s_animRgb[1] = g;
        s_animRgb[2] = b;
    } else if (!hasColour && (s_base[0][0] || s_base[0][1] || s_base[0][2]) && s_baseUniform) {
        memcpy(s_animRgb, s_base[0], 3);  // the colour already showing
    } else if (!(a == ANIM_RANDOM && !hasColour) && getLedOwnColour(s_animRgb)) {
        // LEDs off: breathe/wave in the robot's own colour
    } else {
        s_animCycleColours = true;
        randomColour(s_animRgb);
    }
    if (a == ANIM_RANDOM) {
        // A colour asked for (the PC sends the own colour): only the effect
        // changes. No colour (the "Aleatorio" button): changing colours.
        s_rndFixed = hasColour && (r || g || b);
        s_rndSub = ANIM_NONE;
        pickRandomSub(now);
    }
    if (!s_sleepLeds) s_outputOn = true;  // an effect is activity
    return true;
}

// 0-255 level for a 0..1 position in a breath: smooth up and down, never
// quite off (cosine curve, minimum ~4 %).
static uint8_t breathLevel(uint32_t t, uint32_t period) {
    const float ph = (float)(t % period) / (float)period;
    const float v = 0.5f - 0.5f * cosf(ph * 2.0f * (float)PI);
    return (uint8_t)(10 + v * 245);
}

static uint8_t scale8(uint8_t v, uint8_t level) { return (uint8_t)((uint16_t)v * level / 255); }

static void drawAnimation(LedAnim a, uint32_t t, uint32_t period) {
    // A new colour each cycle (breathe: at the dark point; wave: each pass).
    if (s_animCycleColours && a != ANIM_RAINBOW) {
        const uint32_t cycle = t / period;
        if (cycle != s_animCycle) {
            s_animCycle = cycle;
            randomColour(s_animRgb);
        }
    }
    if (a == ANIM_BREATHE) {
        const uint8_t lv = breathLevel(t, period);
        showAll(scale8(s_animRgb[0], lv), scale8(s_animRgb[1], lv), scale8(s_animRgb[2], lv));
        return;
    }
    for (int i = 0; i < LED_COUNT; ++i) {
        const int j = i % 6;  // 0-5 left and 6-11 right move together
        uint8_t r, g, b;
        if (a == ANIM_WAVE) {
            // Head position 0..6 along the side; LEDs just behind it are
            // bright and fade out over ~2.5 LEDs, the next ones light up.
            const float head = (float)(t % period) * 6.0f / (float)period;
            float d = head - (float)j;
            if (d < 0) d += 6.0f;
            float lv = 1.0f - d / 2.5f;
            if (lv < 0) lv = 0;
            const uint8_t level = (uint8_t)(lv * lv * 255);
            r = scale8(s_animRgb[0], level);
            g = scale8(s_animRgb[1], level);
            b = scale8(s_animRgb[2], level);
        } else {  // rainbow turning along each side
            hueToRgb((int)(j * 60 + (t % period) * 360 / period), r, g, b);
        }
        setOne(i, r, g, b);
    }
    M5StackChan.refreshRgb();
}

// Called from updateLedEffect() when the LEDs are on and no glow is showing.
static void stepAnimation(uint32_t now) {
    if (s_anim == ANIM_NONE) return;
    if (s_animDurationMs && now - s_animStartMs >= s_animDurationMs) {
        s_anim = ANIM_NONE;
        showBase();
        return;
    }
    if (s_animLastStepMs && now - s_animLastStepMs < ANIM_STEP_MS) return;
    s_animLastStepMs = now;
    if (s_anim == ANIM_RANDOM) {
        if (now - s_rndSubStartMs >= s_rndSubLenMs) pickRandomSub(now);
        // Random mode changes the colour each cycle too ("cambiando colores"),
        // unless it was started with one colour.
        s_animCycleColours = !s_rndFixed;
        drawAnimation(s_rndSub, now - s_rndSubStartMs, animDefaultPeriod(s_rndSub));
        return;
    }
    drawAnimation(s_anim, now - s_animStartMs, s_animPeriodMs);
}

// ---- heartbeat ----------------------------------------------------------------

static constexpr uint32_t HEART_STEP_MS = 60;
static constexpr uint32_t HEART_PERIOD_MS = 1800;  // calm (owner, 25-dic)
static constexpr uint32_t HEART_SECOND_MS = 450;  // the second, weaker beat
static bool s_heartOn = false;
static uint32_t s_heartStartMs = 0;
static uint32_t s_heartStepMs = 0;
static int s_heartLevel = -1;  // last one drawn
static uint8_t s_heartRgb[3] = {};
static bool s_heartRestore = false;  // over, but the LEDs still show it

// 0-255, t ms after a beat: quick rise, slower fall.
static uint32_t beatLevel(uint32_t t) {
    if (t < 130) return t * 255 / 130;
    if (t < 540) return (540 - t) * 255 / 410;
    return 0;
}

static void stepHeartbeat(uint32_t now) {
    if (now - s_heartStepMs < HEART_STEP_MS) return;
    s_heartStepMs = now;
    const uint32_t t = (now - s_heartStartMs) % HEART_PERIOD_MS;
    const uint32_t second = t < HEART_SECOND_MS ? 0 : beatLevel(t - HEART_SECOND_MS) * 7 / 10;
    const int level = (int)max((uint32_t)12, max(beatLevel(t), second));
    if (level == s_heartLevel) return;  // resting: no I2C traffic
    s_heartLevel = level;
    showAll(scale8(s_heartRgb[0], level), scale8(s_heartRgb[1], level), scale8(s_heartRgb[2], level));
}

static void restoreAfterHeartbeat() {
    if (!s_heartRestore || isCameraSessionActive()) return;  // tried again from loop()
    s_heartRestore = false;
    if (s_outputOn) showBase();  // an animation goes on from its next step
    else showRest();
}

void setLedHeartbeat(bool on, uint8_t r, uint8_t g, uint8_t b) {
    if (on == s_heartOn || (on && isQuietHours())) return;
    s_heartOn = on;
    if (on) {
        s_heartRgb[0] = r;
        s_heartRgb[1] = g;
        s_heartRgb[2] = b;
        s_heartStartMs = millis();
        s_heartStepMs = 0;
        s_heartLevel = -1;
        s_heartRestore = false;
        return;
    }
    s_heartRestore = true;
    restoreAfterHeartbeat();
}

// ---- beat of the music ------------------------------------------------------------

static constexpr uint32_t BEAT_WAIT_MS = 10000;  // after a colour or effect asked for
static constexpr float BEAT_FLOOR = 0.08f;       // between beats: dim, not off
static int8_t s_beatOn = -1;     // -1: not read from NVS yet
static bool s_beatShowing = false;
static bool s_beatRestore = false;  // over, but the LEDs still show it
static int s_beatLevel = -1;     // last one drawn

bool isBeatLightsEnabled() {
    if (s_beatOn < 0) {
        s_beatOn = 1;
        Preferences prefs;
        if (prefs.begin("ledbeat", true)) {
            s_beatOn = prefs.getUChar("on", 1) ? 1 : 0;
            prefs.end();
        }
    }
    return s_beatOn == 1;
}

void setBeatLightsEnabled(bool on) {
    if (isBeatLightsEnabled() == on) return;
    s_beatOn = on ? 1 : 0;
    Preferences prefs;
    if (prefs.begin("ledbeat", false)) {
        prefs.putUChar("on", (uint8_t)s_beatOn);
        prefs.end();
    }
}

bool isBeatShowing() { return s_beatShowing; }

// True while the beat has the LEDs.
static bool stepBeat(uint32_t now) {
    // An effect dark because nobody is around leaves the LEDs free until somebody is.
    const bool effect = s_anim != ANIM_NONE && (s_outputOn || msSinceActivity() < STACKCHAN_LED_IDLE_OFF_MS);
    const float pulse = isBeatLightsEnabled() ? roomBeatPulse(now) : -1.0f;
    const bool wanted = pulse >= 0.0f && !s_sleepLeds && !s_fxActive && !effect &&
                        s_baseUniform && !s_batLow && !isDancing() &&
                        (s_hostMs == 0 || now - s_hostMs > BEAT_WAIT_MS) && !isQuietHours();
    if (!wanted) {
        if (s_beatShowing) {
            s_beatShowing = false;
            s_beatRestore = !s_fxActive && !(effect && s_outputOn);
        }
        if (s_beatRestore) {
            s_beatRestore = false;
            if (s_outputOn) showBase();
            else showRest();
        }
        return false;
    }
    if (!s_beatShowing) {
        s_beatShowing = true;
        s_beatLevel = -1;
        s_batPulseOn = false;
    }
    const int level = (int)((BEAT_FLOOR + (1.0f - BEAT_FLOOR) * pulse) * 255.0f);
    if (abs(level - s_beatLevel) < 4) return true;  // no I2C traffic for nothing
    s_beatLevel = level;
    uint8_t c[3] = {0, 80, 255};  // blue until the PC sends the own colour
    if (s_base[0][0] || s_base[0][1] || s_base[0][2]) memcpy(c, s_base[0], 3);
    else getLedOwnColour(c);
    showAll(scale8(c[0], level), scale8(c[1], level), scale8(c[2], level));
    return true;
}

// Once, at boot: until the PC sends a colour (it may be off), the base is the
// robot's own colour instead of black.
static void seedBase() {
    static bool done = false;
    if (done) return;
    done = true;
    uint8_t c[3];
    if (s_hostMs != 0 || !getLedOwnColour(c)) return;
    for (auto& led : s_base) memcpy(led, c, 3);
}

void ledBootRainbow(uint32_t durationMs) {
    seedBase();
    if (isCameraSessionActive() || durationMs < 3) return;
    uint8_t own[3];
    const bool hasOwn = getLedOwnColour(own);  // own colour known: a sweep in it
    const uint32_t start = millis();
    while (true) {
        const uint32_t t = millis() - start;
        if (t >= durationMs) break;
        // A rainbow that turns around the 12 LEDs and fades out at the end.
        const uint32_t fadeFrom = durationMs * 2 / 3;
        const uint32_t level = t < fadeFrom ? 100 : 100 - (t - fadeFrom) * 100 / (durationMs - fadeFrom);
        for (int i = 0; i < LED_COUNT; ++i) {
            uint8_t r, g, b;
            if (hasOwn) {
                // A light that runs along each side, the LEDs behind it fading.
                const float head = (float)(t % 750) * 6.0f / 750.0f;
                float d = head - (float)(i % 6);
                if (d < 0) d += 6.0f;
                float lv = 1.0f - d / 2.5f;
                if (lv < 0) lv = 0;
                const uint8_t k = (uint8_t)(lv * lv * 255);
                r = scale8(own[0], k);
                g = scale8(own[1], k);
                b = scale8(own[2], k);
            } else {
                hueToRgb((int)(i * 30 + t * 360 / 1000), r, g, b);
            }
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
        if (s_outputOn || s_restLit) {
            s_outputOn = false;
            showRest();  // asleep: dark
        }
        return;
    }
#if STACKCHAN_LED_IDLE_OFF_MS > 0
    const bool idle = msSinceActivity() >= STACKCHAN_LED_IDLE_OFF_MS;
    if (s_outputOn && idle && !s_fxActive && !animKeepsLedsOn()) {
        s_outputOn = false;
        s_batPulseOn = false;
        showRest();
    } else if (!s_outputOn && !idle) {
        s_outputOn = true;
        s_batPulseOn = false;
        showBase();
    } else if (!s_outputOn && s_restLit != restLightWanted()) {
        showRest();  // 23:00, 8:00 or the battery changed while idle
    }
#endif
}

static void updateBatteryPulse(uint32_t now) {
    readBattery(now);
    if (s_outputOn) return;  // only while dark
    if (!s_batLow) {
        if (s_batPulseOn) {
            showRest();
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
        showDark();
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

// ---- phone notice --------------------------------------------------------------

static constexpr uint32_t NOTICE_BLINK_MS = 500;  // on, and the same off
static uint8_t s_noticeRgb[3] = {};
static uint32_t s_noticeStartMs = 0;
static uint32_t s_noticeMs = 0;
static int8_t s_noticeLit = -1;  // last one drawn; -1: none yet
static char s_morse[160] = "";     // the notice is this Morse message; "": it just blinks
static uint32_t s_morseDotMs = 120;

void startLedNotice(uint8_t r, uint8_t g, uint8_t b, uint32_t durationMs) {
    if (s_heartOn) return;  // updating: its heartbeat stays
    if (!durationMs && !s_noticeOn) return;
    s_morse[0] = '\0';  // a phone notice takes the place of a Morse message
    s_noticeRgb[0] = r;
    s_noticeRgb[1] = g;
    s_noticeRgb[2] = b;
    s_noticeStartMs = millis();
    s_noticeMs = durationMs;
    s_noticeLit = -1;
    s_noticeOn = true;  // drawn, and ended, by updateLedEffect()
}

// ---- Morse (1-ene) --------------------------------------------------------------
// In units of one dot: dot 1, dash 3, 1 dark after each. ' ' and '/' add 2 dark
// ones, so 3 between letters and 7 between words (" / ").

static constexpr uint32_t MORSE_EDGE = 5;  // dark before and after, to tell it apart

static uint32_t morseUnits(const char* code) {
    uint32_t n = 2 * MORSE_EDGE;
    for (; *code; ++code) n += *code == '-' ? 4 : 2;
    return n;
}

static bool morseLit(const char* code, uint32_t unit) {
    if (unit < MORSE_EDGE) return false;
    unit -= MORSE_EDGE;
    for (; *code; ++code) {
        const uint32_t on = *code == '-' ? 3 : *code == '.' ? 1 : 0;
        const uint32_t all = on ? on + 1 : 2;
        if (unit < all) return unit < on;
        unit -= all;
    }
    return false;
}

uint32_t startLedMorse(const char* code, uint32_t dotMs, uint8_t r, uint8_t g, uint8_t b) {
    if (!code[0]) {
        if (s_noticeOn && s_morse[0]) s_noticeMs = 0;  // updateLedEffect() ends it
        return 0;
    }
    if (strlen(code) >= sizeof(s_morse) || isCameraSessionActive() || s_sleepLeds || s_heartOn ||
        (s_noticeOn && !s_morse[0])) {
        return 0;
    }
    strlcpy(s_morse, code, sizeof(s_morse));
    s_morseDotMs = constrain(dotMs, (uint32_t)80, (uint32_t)400);
    s_noticeRgb[0] = r;
    s_noticeRgb[1] = g;
    s_noticeRgb[2] = b;
    s_noticeStartMs = millis();
    s_noticeMs = morseUnits(s_morse) * s_morseDotMs;
    s_noticeLit = -1;
    s_noticeOn = true;
    return s_noticeMs;
}

bool isLedMorseOn() { return s_noticeOn && s_morse[0]; }

static void endNotice(uint32_t now) {
    s_noticeOn = false;
    s_beatLevel = -1;  // the beat draws again
    s_batPulseOn = false;
    if (!s_outputOn) showRest();
    else if (s_fxActive && now - s_fxStartMs < s_fxHoldMs) showAll(s_fx[0], s_fx[1], s_fx[2]);
    else showBase();  // an animation or a fade goes on from its next step
}

// True while the notice has the LEDs.
static bool stepNotice(uint32_t now) {
    if (!s_noticeOn) return false;
    const uint32_t t = now - s_noticeStartMs;
    if (s_heartOn || t >= s_noticeMs || (s_morse[0] && s_sleepLeds)) {  // no Morse while asleep
        endNotice(now);
        return false;
    }
    const int8_t lit = s_morse[0] ? morseLit(s_morse, t / s_morseDotMs) : t / NOTICE_BLINK_MS % 2 == 0;
    if (lit != s_noticeLit) {  // only the changes go over the I2C bus
        s_noticeLit = lit;
        if (lit) M5StackChan.showRgbColor(dimmed(s_noticeRgb[0]), dimmed(s_noticeRgb[1]), dimmed(s_noticeRgb[2]));
        else M5StackChan.showRgbColor(0, 0, 0);
    }
    return true;
}

static uint8_t mix(uint8_t from, uint8_t to, uint32_t k, uint32_t n) {
    return (uint8_t)((from * (n - k) + to * k) / n);
}

void updateLedEffect() {
    // The camera owns the internal bus: pause the glow (keep it active) so
    // it fades back to the base colour after the session instead of
    // leaving the LEDs stuck on the glow colour.
    seedBase();
    if (isCameraSessionActive()) return;
    const uint32_t now = millis();
    if (stepNotice(now)) return;
    if (s_heartOn) {
        stepHeartbeat(now);
        return;
    }
    restoreAfterHeartbeat();
    readBattery(now);
    if (stepBeat(now)) return;
    updateIdleGate(now);
    updateBatteryPulse(now);
    if (!s_outputOn) {  // resting or dark (idle or sleep): never fade a glow back in
        s_fxActive = false;
        return;
    }
    if (!s_fxActive) {
        stepAnimation(now);
        return;
    }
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
    if (s_beatShowing) return;  // the next beat takes it up
    // Show the base colours again at the new level (a running glow picks it
    // up on its next fade step). The camera owns the bus during a session:
    // then the new level shows on the next LED write.
    if (isCameraSessionActive()) return;
    if (!s_outputOn) {
        if (s_restLit) showRest();
        return;
    }
    if (s_fxActive || s_anim != ANIM_NONE) return;
    showBase();
}
