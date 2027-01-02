#pragma once
// Phone notice at the bottom of the face (30-dic): an icon and the text in big
// letters. The text goes on to the next line by whole words, and the letters get
// smaller until it fits in three lines without covering the face; only then is
// the end cut with "…". Only drawing, no Arduino: Canvas is an M5Canvas with the
// font already set.
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "phone_notice.h"
#include "text_wrap.h"

namespace phone {

static constexpr int MAX_LINES = 3;
static constexpr int MAX_HEIGHT = 90;  // the face stays in sight above
static constexpr int MIN_PX = 16;

template <typename Canvas>
void drawHandset(Canvas& c, int x, int y, int s, uint16_t colour) {
    const int cx = x + s * 88 / 100, cy = y + s * 12 / 100;  // centre of the curve
    const int in = s * 56 / 100, out = s * 80 / 100, mid = (in + out) / 2;
    const int r = s * 13 / 100 < 2 ? 2 : s * 13 / 100;
    c.fillArc(cx, cy, in, out, 92, 178, colour);
    // Ear and mouth pieces, turned towards the centre.
    c.drawWideLine(cx - mid - r / 2, cy + r / 2, cx - mid + s * 14 / 100, cy + s * 14 / 100, r, colour);
    c.drawWideLine(cx - r / 2, cy + mid + r / 2, cx - s * 14 / 100, cy + mid - s * 14 / 100, r, colour);
}

// Two banknotes, one behind the other.
template <typename Canvas>
void drawBills(Canvas& c, int x, int y, int s) {
    const uint16_t back = c.color565(0x1B, 0x8A, 0x4B), front = c.color565(0x3D, 0xD6, 0x7A);
    const uint16_t ink = c.color565(0x0C, 0x4F, 0x29);
    const int w = s * 84 / 100, h = s * 48 / 100, r = s / 12 < 2 ? 2 : s / 12;
    c.fillRoundRect(x + s - w, y + s * 14 / 100, w, h, r, back);
    c.fillRoundRect(x - 1, y + s * 34 / 100 - 1, w + 2, h + 2, r, (uint16_t)0);
    c.fillRoundRect(x, y + s * 34 / 100, w, h, r, front);
    const int cx = x + w / 2, cy = y + s * 34 / 100 + h / 2;
    c.fillSmoothCircle(cx, cy, h * 30 / 100, ink);
    c.fillSmoothCircle(x + w * 13 / 100, cy, s / 20 < 1 ? 1 : s / 20, ink);
    c.fillSmoothCircle(x + w * 87 / 100, cy, s / 20 < 1 ? 1 : s / 20, ink);
}

// White envelope with a red flap.
template <typename Canvas>
void drawEnvelope(Canvas& c, int x, int y, int s) {
    const uint16_t paper = c.color565(0xF6, 0xF3, 0xEE), red = c.color565(0xF0, 0x34, 0x2B);
    const int h = s * 70 / 100, top = y + (s - h) / 2;
    const int r = s / 10 < 2 ? 2 : s / 10, pen = s / 16 < 1 ? 1 : s / 16;
    c.fillRoundRect(x, top, s, h, r, paper);
    c.drawWideLine(x + pen + 1, top + pen + 1, x + s / 2, top + h * 58 / 100, pen, red);
    c.drawWideLine(x + s - pen - 2, top + pen + 1, x + s / 2, top + h * 58 / 100, pen, red);
}

// Blue paper plane going up to the right: two wings and the fold between them.
template <typename Canvas>
void drawPlane(Canvas& c, int x, int y, int s) {
    const uint16_t wing = c.color565(0x5C, 0xC8, 0xFA), fold = c.color565(0x1B, 0x7F, 0xBD);
    const auto px = [&](int v) { return x + s * v / 100; };
    const auto py = [&](int v) { return y + s * v / 100; };
    c.fillTriangle(px(98), py(8), px(34), py(60), px(42), py(92), fold);
    c.fillTriangle(px(98), py(8), px(42), py(92), px(56), py(72), fold);
    c.fillTriangle(px(98), py(8), px(2), py(46), px(34), py(60), wing);
    c.fillTriangle(px(98), py(8), px(48), py(66), px(80), py(88), wing);
}

// Claude's orange burst: twelve uneven rays from the middle.
template <typename Canvas>
void drawBurst(Canvas& c, int x, int y, int s) {
    static const int8_t RAYS[12][2] = {  // ends, in percent of the side from the middle
        {3, -48}, {25, -39}, {42, -25}, {48, -3}, {42, 20}, {27, 41},
        {2, 48}, {-23, 40}, {-41, 27}, {-48, 3}, {-43, -21}, {-24, -42}};
    const uint16_t orange = c.color565(0xD9, 0x77, 0x57);
    const float cx = x + s / 2.0f, cy = y + s / 2.0f;
    for (const auto& ray : RAYS) {
        c.drawWedgeLine(cx, cy, cx + s * ray[0] / 100.0f, cy + s * ray[1] / 100.0f, s * 0.055f, s * 0.035f, orange);
    }
}

// Cardboard parcel seen from a corner, with its tape.
template <typename Canvas>
void drawParcel(Canvas& c, int x, int y, int s) {
    const uint16_t top = c.color565(0xD9, 0xA0, 0x66), left = c.color565(0xB0, 0x74, 0x3C);
    const uint16_t right = c.color565(0x8A, 0x56, 0x2A), tape = c.color565(0xF3, 0xDD, 0xB0);
    const auto quad = [&](int x0, int y0, int x1, int y1, int x2, int y2, int x3, int y3, uint16_t colour) {
        const auto px = [&](int v) { return x + s * v / 100; };
        const auto py = [&](int v) { return y + s * v / 100; };
        c.fillTriangle(px(x0), py(y0), px(x1), py(y1), px(x2), py(y2), colour);
        c.fillTriangle(px(x0), py(y0), px(x2), py(y2), px(x3), py(y3), colour);
    };
    quad(50, 4, 96, 25, 50, 46, 4, 25, top);
    quad(4, 25, 50, 46, 50, 98, 4, 77, left);
    quad(50, 46, 96, 25, 96, 77, 50, 98, right);
    quad(21, 17, 33, 12, 79, 33, 67, 38, tape);
    quad(67, 38, 79, 33, 79, 53, 67, 58, tape);
}

template <typename Canvas>
void drawBell(Canvas& c, int x, int y, int s, uint16_t colour) {
    const int cx = x + s / 2, r = s * 27 / 100;
    const int shoulder = y + s * 40 / 100, rim = y + s * 74 / 100;
    c.fillSmoothCircle(cx, y + s * 10 / 100, s * 7 / 100 < 1 ? 1 : s * 7 / 100, colour);
    c.fillSmoothCircle(cx, shoulder, r, colour);
    c.fillRect(cx - r, shoulder, 2 * r + 1, rim - shoulder, colour);
    c.fillTriangle(cx - r, shoulder + s / 10, cx - r, rim, cx - s * 40 / 100, rim, colour);
    c.fillTriangle(cx + r, shoulder + s / 10, cx + r, rim, cx + s * 40 / 100, rim, colour);
    c.fillRoundRect(cx - s * 42 / 100, rim - 1, s * 84 / 100 + 1, s * 9 / 100 < 2 ? 2 : s * 9 / 100, 1, colour);
    c.fillSmoothCircle(cx, y + s * 90 / 100, s * 8 / 100 < 1 ? 1 : s * 8 / 100, colour);
}

template <typename Canvas>
void drawIcon(Canvas& c, Icon icon, int x, int y, int s, uint16_t own) {
    switch (icon) {
        case ICON_CALL:     drawHandset(c, x, y, s, c.color565(0xF0, 0x34, 0x2B)); break;
        case ICON_WHATSAPP: drawHandset(c, x, y, s, c.color565(0x25, 0xD3, 0x66)); break;
        case ICON_BANK:     drawBills(c, x, y, s); break;
        case ICON_MAIL:     drawEnvelope(c, x, y, s); break;
        case ICON_TELEGRAM: drawPlane(c, x, y, s); break;
        case ICON_CLAUDE:   drawBurst(c, x, y, s); break;
        case ICON_AMAZON:   drawParcel(c, x, y, s); break;
        default:            drawBell(c, x, y, s, own); break;
    }
}

struct Layout {
    wrap::Line lines[MAX_LINES];
    int count = 0;
    bool cut = false;
    int px = 0;      // letter height that fits
    int lineH = 0;
    int icon = 0;    // side of the icon
    int textX = 0;
    int height = 0;  // of the whole strip
};

// `px`: the letter height asked for; `scale`: its text size in this font.
template <typename Canvas>
Layout fitNotice(Canvas& c, const char* text, int px, float scale) {
    Layout l;
    for (l.px = px;; l.px -= l.px / 12 < 1 ? 1 : l.px / 12) {
        if (l.px < MIN_PX) l.px = MIN_PX;
        c.setTextSize(scale * l.px / px);
        l.lineH = l.px + l.px / 8;
        l.icon = l.px + l.px / 4 < 30 ? 30 : l.px + l.px / 4;
        l.textX = 8 + l.icon + 8;
        const wrap::Result r = wrap::words(text, c.width() - l.textX - 6, [&](const char* p, size_t n) {
            char one[8] = "";
            if (n < sizeof(one)) memcpy(one, p, n);
            return (int)c.textWidth(one);
        }, l.lines, MAX_LINES);
        l.count = r.count;
        l.cut = r.cut;
        const int body = l.count * l.lineH;
        l.height = (body > l.icon ? body : l.icon) + 12;
        if (l.px <= MIN_PX || (!r.cut && !r.broken && l.height <= MAX_HEIGHT)) return l;
    }
}

// Draws it at the bottom of `c`, with the text size left by fitNotice().
template <typename Canvas>
void drawNotice(Canvas& c, const Layout& l, const char* text, Icon icon, uint16_t own, uint16_t ink, uint16_t back) {
    const int y = c.height() - l.height;
    c.fillRect(0, y, c.width(), l.height, back);
    drawIcon(c, icon, 8, y + (l.height - l.icon) / 2, l.icon, own);
    c.setTextColor(ink);
    const int lineTop = y + (l.height - l.count * l.lineH) / 2 + (l.lineH - (int)c.fontHeight()) / 2;
    for (int i = 0; i < l.count; ++i) {
        char line[256];
        size_t n = l.lines[i].len;
        if (n > sizeof(line) - 4) n = sizeof(line) - 4;
        memcpy(line, text + l.lines[i].start, n);
        line[n] = '\0';
        if (l.cut && i == l.count - 1) {
            strcpy(line + n, "…");
            while (n > 0 && (int)c.textWidth(line) > c.width() - l.textX - 6) {
                do { --n; } while (n > 0 && ((uint8_t)line[n] & 0xC0) == 0x80);
                strcpy(line + n, "…");
            }
        }
        c.drawString(line, l.textX, lineTop + i * l.lineH);
    }
}

}  // namespace phone
