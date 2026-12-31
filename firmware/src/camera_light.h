#pragma once

// Fitting the camera to the light before a photo (person asked 31-dic). Pure
// logic, no hardware: camera_service.cpp feeds it the brightness of each
// discarded frame and does what it answers with the GC0308's registers.
//
// The sensor's own auto exposure needs several frames to settle, and its limit
// (480 lines) leaves photos dark in the evening. So: wait until it settles;
// still dark -> allow a longer exposure and wait again; burnt -> aim lower.

#include <stddef.h>
#include <stdint.h>

namespace camera_light {

constexpr int DARK_MEAN = 70;       // below this the photo looks dark (0-255)
constexpr int BRIGHT_MEAN = 110;    // a bright window in a dark room is not "too much light"
constexpr int BURNT_PERCENT = 10;   // pixels at (almost) pure white
constexpr int SETTLED_DIFF = 2;     // brightness change over WINDOW frames
constexpr int WINDOW = 4;           // frames compared to see that it has settled
constexpr int MAX_DIMMER = 2;
// Longest exposure allowed, in sensor lines. The first is the driver's own.
constexpr uint16_t EXPOSURE_LINES[] = {480, 960, 1920};
constexpr int MAX_LONGER = sizeof(EXPOSURE_LINES) / sizeof(EXPOSURE_LINES[0]) - 1;

struct Brightness {
    int mean = 0;   // 0-255
    int burnt = 0;  // percent
};

// Every 16th pixel of an RGB565 frame as the camera gives it (high byte first).
inline Brightness measure(const uint8_t* rgb565, size_t len) {
    uint32_t sum = 0, burnt = 0, count = 0;
    for (size_t i = 0; i + 1 < len; i += 32) {
        const uint32_t hi = rgb565[i], lo = rgb565[i + 1];
        const uint32_t r = hi & 0xF8;
        const uint32_t g = ((hi & 0x07) << 5) | ((lo & 0xE0) >> 3);
        const uint32_t b = (lo & 0x1F) << 3;
        const uint32_t y = (r * 77 + g * 150 + b * 29) >> 8;
        sum += y;
        if (y >= 240) burnt++;
        count++;
    }
    Brightness out;
    if (count) {
        out.mean = (int)(sum / count);
        out.burnt = (int)(burnt * 100 / count);
    }
    return out;
}

enum class Step { WAIT, LONGER, DIMMER, READY };

class Fitter {
public:
    int longer = 0;  // index in EXPOSURE_LINES
    int dimmer = 0;  // steps down of the brightness it aims at

    // One more frame seen. LONGER and DIMMER have already been counted.
    Step feed(const Brightness& now) {
        const int before = seen_[count_ % WINDOW];
        seen_[count_ % WINDOW] = now.mean;
        count_++;
        if (count_ <= WINDOW) return Step::WAIT;
        const int diff = now.mean > before ? now.mean - before : before - now.mean;
        if (diff > SETTLED_DIFF) return Step::WAIT;
        if (now.mean < DARK_MEAN && dimmer == 0 && longer < MAX_LONGER) {
            longer++;
            count_ = 0;
            return Step::LONGER;
        }
        if (now.mean > BRIGHT_MEAN && now.burnt >= BURNT_PERCENT && dimmer < MAX_DIMMER) {
            dimmer++;
            count_ = 0;
            return Step::DIMMER;
        }
        return Step::READY;
    }

private:
    int seen_[WINDOW] = {};
    int count_ = 0;
};

}  // namespace camera_light
