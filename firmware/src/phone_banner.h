#pragma once
// Phone notice at the bottom of the face (30-dic): a telephone receiver in the
// robot's colour and "WhatsApp: Ana". Big letters, on one line if they fit or
// else the app above and the name below, cut with "…". Only drawing, no
// Arduino: Canvas is an M5Canvas with the font already set.
#include <stdint.h>
#include <stdio.h>
#include <string.h>

namespace phone {

// Classic handset inside a square of side `s`.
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

// Bytes of `text` that fit in maxWidth with whole characters; its width in *width.
template <typename Canvas>
size_t bytesThatFit(Canvas& c, const char* text, int maxWidth, int* width) {
    size_t used = 0;
    int total = 0;
    while (text[used]) {
        size_t n = 1;
        while (((uint8_t)text[used + n] & 0xC0) == 0x80) ++n;
        char one[8] = "";
        if (n >= sizeof(one)) break;
        memcpy(one, text + used, n);
        total += c.textWidth(one);
        if (total > maxWidth) break;
        used += n;
        *width = total;
    }
    return used;
}

template <typename Canvas>
void drawLine(Canvas& c, const char* text, int x, int y, int maxWidth) {
    char line[112];
    int width = 0;
    size_t n = bytesThatFit(c, text, maxWidth, &width);
    const bool cut = text[n] != '\0';
    if (cut) n = bytesThatFit(c, text, maxWidth - c.textWidth("…"), &width);
    snprintf(line, sizeof(line), "%.*s%s", (int)n, text, cut ? "…" : "");
    c.drawString(line, x, y);
}

// `px`: letter height in pixels. Returns the height of the strip.
template <typename Canvas>
int drawBanner(Canvas& c, const char* app, const char* from, int px, uint16_t colour, uint16_t ink, uint16_t back) {
    const int lineH = px + px / 8;
    const int icon = px + px / 4;
    const int textX = 8 + icon + 8;
    const int maxWidth = c.width() - textX - 6;
    char one[112];
    snprintf(one, sizeof(one), from[0] ? "%s: %s" : "%s", app, from);
    int width = 0;
    const bool two = from[0] && one[bytesThatFit(c, one, maxWidth, &width)] != '\0';
    const int h = (two ? 2 * lineH : icon) + 12;
    const int y = c.height() - h;
    c.fillRect(0, y, c.width(), h, back);
    drawHandset(c, 8, y + (h - icon) / 2, icon, colour);
    c.setTextColor(ink);
    const int tall = c.fontHeight();
    if (two) {
        drawLine(c, app, textX, y + 6 + (lineH - tall) / 2, maxWidth);
        drawLine(c, from, textX, y + 6 + lineH + (lineH - tall) / 2, maxWidth);
    } else {
        drawLine(c, one, textX, y + (h - tall) / 2, maxWidth);
    }
    return h;
}

}  // namespace phone
