// The squirrel (31-dic): the owl's big eyes on black, with two small tufted
// ears, a little nose and two big front teeth. Our own drawing; the eyes, the
// moods, their timing and the pose are the owl's (owl_face.h) and the extras
// the cat's (cat_face.h). Canvas C must provide the M5Canvas calls used below.
#pragma once

#include "cat_face.h"

namespace squirrel {

using owl::Face;
using cat::oval;
using owl::ink;
static const uint32_t FUR = 0xC4602A, NUT = 0xD9A05B, CAP = 0x7A4A22, LINE = 0x24130A;

// How much lower than the owl's the eyes are: room for the ears. Less with a hat,
// which already lowers the face, so that the subtitles leave the teeth in sight.
static inline int lower(const Face& f) { return f.drop ? 4 : 16; }

template <class C>
static void drawEar(C& c, const Face& f, int side) {
    int out = 0, down = 0;
    switch (f.mood) {
        case owl::ANGRY: case owl::GRUMPY: out = 20, down = 6; break;
        case owl::SAD: case owl::LOW_BATTERY: out = 30, down = 24; break;
        case owl::HOT: out = 22, down = 12; break;
        case owl::ASLEEP: case owl::YAWN: case owl::CHARGING: out = 12, down = 6; break;
        case owl::DIZZY: out = side * 8, down = side < 0 ? 0 : 8; break;
        case owl::CURIOUS: if (side > 0) out = 20, down = 10; break;
        default: {  // the ear on the side of a wink dips with it
            const owl::Eye& eye = side < 0 ? f.left : f.right;
            const owl::Eye& other = side < 0 ? f.right : f.left;
            if (eye.open < 0.25f && other.open >= 0.25f) out = 10, down = 8;
        }
    }
    const int x = 160 + f.shake, y = f.y + lower(f);
    const int ax = x + side * 126, ay = y - 38, bx = x + side * 86, by = y - 61;
    const int tx = x + side * (122 + out), ty = y - 77 + down;
    const uint16_t fur = ink(FUR);
    for (int i = 0; i < 2; i++) c.drawWideLine(tx, ty, tx + side * (2 + i * 8 + out / 6), ty - 12 + i * 3 + down / 4, 2, fur);
    c.fillTriangle(ax, ay, bx, by, tx, ty, fur);
    c.drawWideLine(ax, ay, tx, ty, 5, fur);
    c.drawWideLine(tx, ty, bx, by, 5, fur);
    c.drawWideLine(ax, ay, bx, by, 5, fur);
}

template <class C>
static void drawMouth(C& c, const Face& f) {
    const int x = 160 + f.shake, y = f.y + lower(f) + 40;
    const uint16_t white = ink(owl::EYE_WHITE), signal = ink(f.signal), shadow = ink(owl::shade(f.signal, 0.72f));
    // The nose, with its right half in shade, as the owl's beak.
    for (int row = 0; row < 20; row++) {
        const float t = (row + 0.5f) / 20;
        const int half = (int)(17 * (t < 0.35f ? sqrtf(1 - (0.35f - t) * (0.35f - t) / 0.1225f) : 1 - powf((t - 0.35f) / 0.65f, 1.6f)));
        c.drawFastHLine(x - half, y + row, half, signal);
        c.drawFastHLine(x, y + row, half, shadow);
    }
    if (f.mood == owl::SAD || f.mood == owl::LOW_BATTERY) {
        c.fillArc(x, y + 48, 15, 20, 215, 325, white);
        return;
    }
    // Two front teeth; a gap opens under the nose as it talks, and they grow in anger.
    const int top = y + 25 + f.gape / 2, tall = f.mood == owl::ANGRY ? 30 : 22;
    c.fillRoundRect(x - 14, top, 13, tall, 4, white);
    c.fillRoundRect(x + 1, top, 13, tall, 4, white);
    c.fillRect(x - 14, top, 13, 5, white);
    c.fillRect(x + 1, top, 13, 5, white);
    if (f.gape > 2) cat::oval(c, x, top + tall + 4 + f.gape / 2, 9, 2 + f.gape / 3, cat::TONGUE, 0);
}

template <class C>
static void drawAcorn(C& c, int x, int y) {
    oval(c, x, y + 3, 12, 15, LINE, 0);
    oval(c, x, y + 3, 10, 13, NUT, LINE);
    c.fillTriangle(x - 4, y + 14, x + 4, y + 14, x, y + 21, ink(NUT));
    c.drawWideLine(x, y - 9, x + 2, y - 17, 2, ink(CAP));
    c.fillRoundRect(x - 15, y - 13, 30, 13, 6, ink(LINE));
    c.fillRoundRect(x - 13, y - 11, 26, 9, 4, ink(CAP));
    c.fillRoundRect(x - 6, y + 2, 3, 8, 1, ink(owl::EYE_WHITE));
}

template <class C>
static void draw(C& c, const Face& f) {
    c.fillScreen((uint16_t)0);
    owl::drawEye(c, f, -1, 92 + f.shake, f.y + lower(f), f.left);
    owl::drawEye(c, f, 1, 228 + f.shake, f.y + lower(f), f.right);
    squirrel::drawEar(c, f, -1);
    squirrel::drawEar(c, f, 1);
    squirrel::drawMouth(c, f);
    if (f.mood == owl::PLAYFUL || f.mood == owl::FULL) {  // its acorn
        const float t = (f.age % 1200) / 600.0f, k = t < 1 ? t : 2 - t;
        const bool toss = f.mood == owl::PLAYFUL;
        squirrel::drawAcorn(c, 160 + (toss ? (int)(k * 60) - 30 : 0), f.y - f.drop + 122 - (toss ? (int)(k * (1 - k) * 40) : 0));
    }
    cat::drawExtras(c, f);
}

}  // namespace squirrel
