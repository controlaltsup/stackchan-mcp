#include "brightness_service.h"
#include <M5Unified.h>
#include <Preferences.h>
#include "config_loader.h"
#include "led_service.h"
#include "idle_face.h"

static constexpr const char* NVS_NS = "brightness";
static uint8_t s_display = DISPLAY_BRIGHTNESS;

static void save(const char* key, uint8_t value) {
    Preferences prefs;
    if (!prefs.begin(NVS_NS, false)) {
        Serial.println("[BRIGHT] NVS open failed; value not saved");
        return;
    }
    prefs.putUChar(key, value);
    prefs.end();
}

void initBrightness() {
    Preferences prefs;
    // Read-only open fails harmlessly on first boot (namespace not created yet).
    if (prefs.begin(NVS_NS, true)) {
        s_display = prefs.getUChar("display", DISPLAY_BRIGHTNESS);
        const uint8_t led = prefs.getUChar("led", getLedBrightnessPct());
        prefs.end();
        setLedBrightnessPct(led);
    }
    M5.Display.setBrightness(s_display);
    Serial.printf("[BRIGHT] display=%u led=%u%%\n", s_display, getLedBrightnessPct());
}

uint8_t getDisplayBrightness() { return s_display; }

void setDisplayBrightness(uint8_t value) {
    s_display = value;
    refreshBacklight();  // asleep: stays dark; camera session: applied after it
    save("display", value);
}

void setLedBrightness(uint8_t pct) {
    if (pct > 100) pct = 100;
    setLedBrightnessPct(pct);
    save("led", pct);
}
