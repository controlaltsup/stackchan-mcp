#include "led_service.h"
#include <M5StackChan.h>
#include "camera_service.h"

static constexpr int LED_COUNT = 12;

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
    if (index < 0) {
        M5StackChan.showRgbColor(r, g, b);
    } else {
        M5StackChan.setRgbColor(static_cast<uint8_t>(index), r, g, b);
        M5StackChan.refreshRgb();
    }
    return true;
}
