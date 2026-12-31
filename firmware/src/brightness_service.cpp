#include "brightness_service.h"
#include <M5Unified.h>
#include <Preferences.h>
#include <math.h>
#include "config_loader.h"
#include "camera_service.h"
#include "face_service.h"
#include "led_service.h"
#include "idle_face.h"
#include "reminder_service.h"
#include "time_service.h"

static constexpr const char* NVS_NS = "brightness";
static uint8_t s_display = DISPLAY_BRIGHTNESS;

// Night mode: the screen goes down to at most this level.
#ifndef STACKCHAN_NIGHT_BRIGHTNESS
#define STACKCHAN_NIGHT_BRIGHTNESS 12
#endif
// Auto-dim: in a dark room the screen goes down to this share of the saved
// level (never off), in a bright room it uses the saved level. 18-dic: the
// person found 0.25 too dark (65 -> 24) and wants it to adapt every minute.
static constexpr float AUTO_MIN_FACTOR = 0.6f;
static constexpr float AUTO_BRIGHT_COUNTS = 800.0f;  // raw CH0 counts = "bright"
static constexpr uint32_t ALS_READ_MS = 60000;    // look at the room once a minute
static constexpr uint8_t ALS_ADDR = 0x23;            // LTR-553ALS on the CoreS3
static constexpr uint32_t ALS_FREQ = 400000;

static bool s_autoDim = true;
static bool s_alsReady = false;
static int s_ambient = -1;
static float s_factor = 1.0f;     // auto-dim factor, smoothed
static uint32_t s_alsReadMs = 0;
static int s_applied = -1;        // backlight last written
static bool s_dirty = true;
static bool s_lastNight = false;

static void save(const char* key, uint8_t value) {
    Preferences prefs;
    if (!prefs.begin(NVS_NS, false)) {
        Serial.println("[BRIGHT] NVS open failed; value not saved");
        return;
    }
    prefs.putUChar(key, value);
    prefs.end();
}

static void initLightSensor() {
    // ALS_CONTR (0x80) = 0x01: active, gain 1x. ALS_MEAS_RATE (0x85) = 0x03:
    // 100 ms integration, a new value every 500 ms.
    s_alsReady = M5.In_I2C.scanID(ALS_ADDR, ALS_FREQ) &&
                 M5.In_I2C.writeRegister8(ALS_ADDR, 0x80, 0x01, ALS_FREQ) &&
                 M5.In_I2C.writeRegister8(ALS_ADDR, 0x85, 0x03, ALS_FREQ);
    Serial.printf("[BRIGHT] Light sensor LTR-553 %s\n", s_alsReady ? "ready" : "not found");
}

void initBrightness() {
    Preferences prefs;
    // Read-only open fails harmlessly on first boot (namespace not created yet).
    if (prefs.begin(NVS_NS, true)) {
        s_display = prefs.getUChar("display", DISPLAY_BRIGHTNESS);
        const uint8_t led = prefs.getUChar("led", getLedBrightnessPct());
        s_autoDim = prefs.getUChar("auto", 1) != 0;
        prefs.end();
        setLedBrightnessPct(led);
    }
    M5.Display.setBrightness(s_display);
    s_applied = s_display;
    initLightSensor();
    Serial.printf("[BRIGHT] display=%u led=%u%% auto=%s\n", s_display, getLedBrightnessPct(),
                  s_autoDim ? "on" : "off");
}

uint8_t getDisplayBrightness() { return s_display; }
bool isAutoDimEnabled() { return s_autoDim; }
bool isLightSensorReady() { return s_alsReady; }
int getAmbientLight() { return s_ambient; }
uint8_t getAppliedBacklight() { return s_applied < 0 ? 0 : (uint8_t)s_applied; }

void setDisplayBrightness(uint8_t value) {
    s_display = value;
    save("display", value);
    refreshBacklight();
    updateBacklight();
}

void setLedBrightness(uint8_t pct) {
    if (pct > 100) pct = 100;
    setLedBrightnessPct(pct);
    save("led", pct);
}

void setAutoDim(bool enabled) {
    s_autoDim = enabled;
    s_alsReadMs = 0;  // look at the room right away
    save("auto", enabled ? 1 : 0);
    refreshBacklight();
    updateBacklight();
}

void refreshBacklight() { s_dirty = true; }

static void readLight(uint32_t now) {
    if (!s_alsReady || (s_alsReadMs != 0 && now - s_alsReadMs < ALS_READ_MS)) return;
    s_alsReadMs = now;
    // ALS_DATA_CH1 (0x88-0x89) then CH0 (0x8A-0x8B), read in one go.
    uint8_t d[4] = {};
    if (!M5.In_I2C.readRegister(ALS_ADDR, 0x88, d, 4, ALS_FREQ)) return;
    const int ch0 = d[2] | (d[3] << 8);  // visible + infrared
    s_ambient = ch0;
    float target = AUTO_MIN_FACTOR + (1.0f - AUTO_MIN_FACTOR) *
                   (log10f(1.0f + (float)ch0) / log10f(1.0f + AUTO_BRIGHT_COUNTS));
    if (target > 1.0f) target = 1.0f;
    if (target < AUTO_MIN_FACTOR) target = AUTO_MIN_FACTOR;
    // Once a minute: take the new level straight away (a 0.6 smoothing would
    // need several minutes to catch up) and apply it on this update.
    if (fabsf(target - s_factor) > 0.02f) {
        s_factor = target;
        s_dirty = true;
    }
    Serial.printf("[BRIGHT] light %d -> factor %.2f\n", ch0, s_factor);
}

void updateBacklight() {
    // The AXP2101 (backlight) and the light sensor sit on the internal I2C
    // bus, which the camera owns during a session.
    if (isCameraSessionActive()) return;
    const uint32_t now = millis();
    if (s_autoDim) readLight(now);

    // A phone notice is seen at the normal level, also at night and asleep; then
    // the screen goes back to what it had (31-dic, asked by the person).
    const bool notice = isPhoneNoticeShowing();
    int target;
    if (isSleepMode() && !notice) {
        target = 0;
    } else {
        target = s_display;
        if (s_autoDim && s_alsReady && s_ambient >= 0) {
            target = (int)lroundf(s_display * s_factor);
            const int floorLevel = s_display < 8 ? s_display : 8;  // never black while awake,
            if (target < floorLevel) target = floorLevel;          // never above the saved level
        }
        // An alarm in quiet hours keeps the night level (card readable, not glaring).
        const bool night = !notice && (isNightMode() || (isQuietHours() && isAlarmRinging()));
        if (night != s_lastNight) {  // night mode started or ended: apply now
            s_lastNight = night;
            s_dirty = true;
        }
        if (night && target > STACKCHAN_NIGHT_BRIGHTNESS) target = STACKCHAN_NIGHT_BRIGHTNESS;
    }
    // Small auto-dim steps wait until they add up (no flicker).
    const int diff = target > s_applied ? target - s_applied : s_applied - target;
    const int minStep = s_display < 60 ? 2 : 6;
    if (!s_dirty && diff < minStep && target != 0 && s_applied != 0) return;
    s_dirty = false;
    if (target == s_applied) return;
    M5.Display.setBrightness((uint8_t)target);
    s_applied = target;
}
