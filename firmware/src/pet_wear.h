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

// ── The scarf (30-dic): knitted, round the neck, with its knot and fringes ──

// A knitted piece, one pixel column at a time: lighter above, darker below and a
// row of little v stitches. `half` is half its thickness, `k` how lit it is.
template <class C>
void knitColumn(C& c, int px, int mid, int half, uint32_t wool, float k, int stitch) {
    const int top = mid - half, tall = 2 * half + 1;
    c.fillRect(px, top, 1, tall, rgb(darker(wool, k)));
    c.fillRect(px, top, 1, 3, rgb(darker(wool, fminf(1.0f, k * 1.12f))));
    c.fillRect(px, top + tall - 4, 1, 4, rgb(darker(wool, k * 0.72f)));
    const uint16_t seam = rgb(darker(wool, k * 0.74f));
    const int in = ((stitch % 8) + 8) % 8, v = in < 4 ? in : 7 - in;  // 0 1 2 3 3 2 1 0
    for (int y = top + 3 + v; y < top + tall - 4; y += 6) c.drawPixel(px, y, seam);
}

// A band that hangs like a smile from one side of the neck to the other.
template <class C>
void knitBand(C& c, int x, int mid, int reach, int sag, int half, uint32_t wool, float k, bool striped) {
    for (int dx = -reach; dx <= reach; dx++) {
        const float t = (float)dx / reach, side = fabsf(t);
        const int y = mid - (int)(sag * t * t);
        // Round ends that go into the shade, behind the head.
        const float close = side > 0.92f ? sqrtf(1.0f - (side - 0.92f) * (side - 0.92f) / 0.0066f) : 1.0f;
        const int h = (int)(half * (1.0f - 0.22f * side) * (close > 0.35f ? close : 0.35f));
        const float lit = side > 0.72f ? 1.0f - (side - 0.72f) * 1.7f : 1.0f;
        const bool white = striped && (((dx + 402) / 10) % 4) == 0;
        knitColumn(c, x + dx, y, h, white ? WHITE : wool, k * lit, dx);
    }
}

// An end that hangs from (x, y), leaning by `lean`, with its fringe.
template <class C>
void knitEnd(C& c, int x, int y, int wide, int tall, int lean, uint32_t wool, float k, bool striped) {
    for (int row = 0; row < tall; row++) {
        const int left = x + lean * row / tall, up = tall - row;
        const bool white = striped && up <= 14 && up > 7;
        const uint32_t tone = white ? WHITE : wool;
        c.fillRect(left, y + row, wide, 1, rgb(darker(tone, k)));
        c.fillRect(left, y + row, 2, 1, rgb(darker(tone, fminf(1.0f, k * 1.12f))));
        c.fillRect(left + wide - 3, y + row, 3, 1, rgb(darker(tone, k * 0.72f)));
        const uint16_t seam = rgb(darker(tone, k * 0.74f));
        for (int i = 2; i < wide - 3; i++) {
            const int in = i % 8, v = in < 4 ? in : 7 - in;
            if ((row + 6 - v) % 6 == 0) c.drawPixel(left + i, y + row, seam);
        }
    }
    for (int i = 2; i < wide - 1; i += 5) {  // the fringe
        const int fx = x + lean + i;
        c.drawWideLine(fx, y + tall, fx + lean / 5 + (i % 2 ? 1 : 0), y + tall + 7, 1, rgb(darker(striped ? WHITE : wool, k * 0.95f)));
    }
}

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
            knitEnd(c, x + 58, n - 4, 23, 36, 14, colour, 0.72f, true);  // the end behind
            knitBand(c, x, n, 112, 18, 13, colour, 1.0f, true);
            knitEnd(c, x + 41, n + 2, 25, 35, -4, colour, 0.95f, true);
            for (int i = -14; i <= 14; ++i)  // the knot
                knitColumn(c, x + 57 + i, n - 4, (int)(15 * sqrtf(1.0f - i * i / 260.0f)), colour, 0.9f - abs(i) * 0.012f, i);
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
