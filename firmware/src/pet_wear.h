// The clothes and the churu of the pet (30-dic), drawn over either face style on
// a 320x240 canvas. The idea of clothes that are earned is Owly-Bot's; these
// drawings are our own. Free of Arduino/M5 includes so they can be drawn on a PC.
#pragma once

#include <math.h>
#include <stdint.h>

#include "pet_rules.h"

namespace pet {

inline uint16_t rgb(uint32_t c) {
    return (uint16_t)(((c >> 8) & 0xF800) | ((c >> 5) & 0x07E0) | ((c >> 3) & 0x001F));
}
inline uint32_t darker(uint32_t c, float k) {
    return (uint32_t)((c >> 16 & 255) * k) << 16 | (uint32_t)((c >> 8 & 255) * k) << 8 | (uint32_t)((c & 255) * k);
}
inline bool onHead(uint8_t w) { return w == WEAR_BEANIE || w == WEAR_PARTY || w == WEAR_CROWN; }

// Where things go in each style: the middle of the hat's edge and the neck.
struct Place {
    int x;       // middle of the face
    int brim;    // y of the lower edge of a hat
    int neck;    // y of the middle of a scarf or bow tie
};

constexpr uint32_t WHITE = 0xF4F2EC, GOLD = 0xFFC531;

template <class C>
void drawWear(C& c, uint8_t wear, const Place& p, uint32_t colour) {
    const uint16_t main = rgb(colour), deep = rgb(darker(colour, 0.6f)), white = rgb(WHITE);
    const int x = p.x, b = p.brim, n = p.neck;
    switch (wear) {
        case WEAR_BEANIE:  // a wool hat with its pompom
            c.fillRoundRect(x - 44, b - 34, 88, 34, 17, main);
            for (int i = -2; i <= 2; ++i) c.fillRect(x + i * 17 - 1, b - 30, 2, 20, deep);
            c.fillRoundRect(x - 50, b - 12, 100, 15, 7, white);
            c.fillSmoothCircle(x, b - 36, 9, white);
            break;
        case WEAR_PARTY:  // a cone with dots
            c.fillTriangle(x - 30, b, x + 30, b, x + 4, b - 44, main);
            c.fillSmoothCircle(x - 9, b - 10, 4, rgb(GOLD));
            c.fillSmoothCircle(x + 10, b - 15, 4, rgb(GOLD));
            c.fillSmoothCircle(x + 1, b - 27, 3, rgb(GOLD));
            c.fillSmoothCircle(x + 4, b - 42, 6, white);
            break;
        case WEAR_CROWN:
            c.fillTriangle(x - 36, b - 6, x - 38, b - 36, x - 12, b - 6, rgb(GOLD));
            c.fillTriangle(x - 20, b - 6, x, b - 42, x + 20, b - 6, rgb(GOLD));
            c.fillTriangle(x + 36, b - 6, x + 38, b - 36, x + 12, b - 6, rgb(GOLD));
            c.fillRoundRect(x - 36, b - 14, 73, 14, 3, rgb(GOLD));
            for (int i = -1; i <= 1; ++i) c.fillSmoothCircle(x + i * 22, b - 7, 4, main);
            break;
        case WEAR_SCARF:  // round the neck, with one end hanging
            c.fillRoundRect(x + 34, n - 2, 26, 38, 5, deep);
            c.fillRect(x + 34, n + 22, 26, 5, white);
            c.fillRoundRect(x - 80, n - 12, 160, 24, 12, main);
            for (int i = -2; i <= 2; ++i) c.fillRect(x + i * 28 - 5, n - 11, 9, 22, white);
            break;
        case WEAR_BOW:
            c.fillTriangle(x - 36, n - 17, x - 36, n + 17, x + 2, n, main);
            c.fillTriangle(x + 36, n - 17, x + 36, n + 17, x - 2, n, main);
            c.fillRoundRect(x - 8, n - 9, 16, 18, 5, deep);
            break;
        default: break;
    }
}

// A churu held out to the mouth at (x, y); `t` goes from 0 to 1 while it is eaten.
template <class C>
void drawChuru(C& c, int x, int y, float t) {
    const float in = t < 0.2f ? t / 0.2f : 1;
    const int left = (int)(70 * (1 - (t > 0.3f ? (t - 0.3f) / 0.7f : 0) * 0.75f));  // it gets shorter
    const int tip = x + 14 + (int)((1 - in) * 150);
    const int end = tip + 10 + left;
    c.fillTriangle(tip, y, tip + 14, y - 6, tip + 14, y + 6, rgb(0xF2C6A0));  // the cream
    c.fillRoundRect(tip + 10, y - 9, left, 18, 3, rgb(0xE8483F));
    if (left > 34) c.fillRect(tip + 20, y - 4, left - 22, 8, rgb(WHITE));
    c.fillRect(end - 4, y - 9, 4, 18, rgb(0x9C2B25));
}

}  // namespace pet
