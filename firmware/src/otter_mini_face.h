// The plain otter (31-dic), closer to the owl: two big round eyes on black, a
// broad nose on a pale muzzle, small round ears and whiskers. No head. The drawings are
// our own; the moods, their timing and the pose come from owl::Face (owl_face.h).
//
// Canvas C must provide the M5Canvas calls used below. Colours are RGB565.
#pragma once

#include "otter_face.h"

namespace otter_mini {

using cat::oval;
using owl::Eye;
using owl::Face;
using owl::ink;
using owl::shade;

static const float SIZE = 0.8f;  // of an owl's eye

template <class C>
static void drawEar(C& c, const Face& f, int side) {
    int out = 0, down = 0;
    switch (f.mood) {
        case owl::ANGRY: case owl::GRUMPY: out = 14, down = 22; break;
        case owl::SAD: case owl::LOW_BATTERY: out = 13, down = 0; break;
        case owl::HOT: out = 10, down = 4; break;
        case owl::ASLEEP: case owl::YAWN: case owl::CHARGING: out = 3, down = 5; break;
        case owl::SURPRISED: out = 2, down = -6; break;
        case owl::DIZZY: out = side < 0 ? 0 : 6, down = side < 0 ? -4 : 9; break;
        case owl::CURIOUS: out = side < 0 ? 3 : 0, down = side < 0 ? -5 : 7; break;
        default: {
            const Eye& eye = side < 0 ? f.left : f.right;
            const Eye& other = side < 0 ? f.right : f.left;
            if (eye.open < 0.25f && other.open >= 0.25f) down = 6;
        }
    }
    const int x = 160 + f.shake + side * (122 + out), y = f.y - 43 + down;
    // A round ear, open towards the face.
    const int from = side < 0 ? 115 : 205;
    c.fillSmoothCircle(x, y, 11, ink(f.signal));
    c.fillArc(x, y, 11, 17, from, from + 220, ink(owl::EYE_WHITE));
}

template <class C>
static void drawEye(C& c, const Face& f, int side, int x, int y, const Eye& eye) {
    const uint16_t white = ink(owl::EYE_WHITE), signal = ink(f.signal), black = 0;
    if (eye.open < (f.mood == owl::YAWN ? 0.5f : 0.25f)) {  // shut
        if (eye.shut > 0) c.fillArc(x, y + 20, 38, 46, 217, 323, white);
        else c.fillArc(x, y - 18, 38, 46, 37, 143, white);
        return;
    }
    const int r = (int)(eye.r * SIZE), R = r + 4;
    c.fillSmoothCircle(x, y, R, black);  // clear of the ear
    c.fillSmoothCircle(x, y, r, white);
    const int ix = x + (int)(f.lookX * 13), iy = y + (int)(f.lookY * 11);
    if (eye.spiral) {
        for (int k = 0; k < 3; k++) {
            const int from = (int)((f.age / 3 + k * 110) % 360);
            c.fillArc(x, y, 8 + k * 12, 14 + k * 12, from, from + 260, signal);
        }
    } else if (eye.heart) {
        c.fillSmoothCircle(x - 11, y - 7, 13, signal);
        c.fillSmoothCircle(x + 11, y - 7, 13, signal);
        c.fillTriangle(x - 23, y - 1, x + 23, y - 1, x, y + 26, signal);
    } else {
        c.fillSmoothCircle(ix, iy, eye.iris, signal);
        c.fillSmoothCircle(ix, iy, eye.pupil, ink(owl::PUPIL));
        c.fillSmoothCircle(ix + eye.pupil / 2, iy - eye.pupil / 2 - 2, 6, (uint16_t)0xFFFF);
    }
    const int lid = (int)((1 - eye.open) * R);
    if (lid > 0) {
        for (int row = 0; row < lid + 3; row++) {  // only over the eye, not the ear
            const int w = (int)sqrtf((float)(R * R - (R - row) * (R - row))) + 1;
            c.drawFastHLine(x - w, y - R + row, 2 * w + 1, black);
            c.drawFastHLine(x - w, y + R - row, 2 * w + 1, black);
        }
    }
    if (eye.cutIn || eye.cutOut) {
        const int in = x - side * (r + 2), out = x + side * (r + 2), top = y - r - 2;
        const int yIn = top + (int)(eye.cutIn * SIZE), yOut = top + (int)(eye.cutOut * SIZE);
        for (int dx = -R; dx <= R; dx++) {  // only over the eye, not the ear
            const int rim = y - (int)sqrtf((float)(R * R - dx * dx)) - 1;
            const int brow = yIn + (yOut - yIn) * (side * dx + R) / (2 * R);
            if (brow > rim) c.fillRect(x + dx, rim, 1, brow - rim, black);
        }
        c.drawWideLine(in, yIn, out, yOut, 4, white);
    }
}

template <class C>
static void drawMuzzle(C& c, const Face& f) {
    const int x = 160 + f.shake, y = f.y + 58;
    const uint16_t white = ink(owl::EYE_WHITE), signal = ink(f.signal);
    int tilt = 0;
    switch (f.mood) {
        case owl::ANGRY: case owl::SURPRISED: case owl::PLAYFUL: tilt = -8; break;
        case owl::SAD: case owl::LOW_BATTERY: case owl::HOT: case owl::ASLEEP: tilt = 9; break;
        default: break;
    }
    for (int side = -1; side <= 1; side += 2) {  // two whiskers
        c.drawWideLine(x + side * 40, y + 8, x + side * 104, y + 3 + tilt, 1, white);
        c.drawWideLine(x + side * 40, y + 15, x + side * 98, y + 22 + tilt, 1, white);
    }
    // The muzzle: two pale cushions, with a dark edge that parts them from the eyes.
    const int my = y + 9, tall = f.gape > 2 ? (f.mood == owl::YAWN ? f.gape * 3 / 2 : f.gape + 3) : 0;
    const uint32_t pad = owl::EYE_WHITE;
    const uint16_t line = ink(owl::PUPIL);
    for (int side = -1; side <= 1; side += 2) oval(c, x + side * 25, y + 9, 32, 24, 0, 0);
    for (int side = -1; side <= 1; side += 2) oval(c, x + side * 25, y + 9, 28, 20, pad, 0);
    if (tall) oval(c, x, my + 7 + tall / 2, (f.mood == owl::YAWN ? 17 : 12) + 4, tall / 2 + 8, pad, 0);  // the chin
    for (int side = -1; side <= 1; side += 2) oval(c, x + side * 25, y + 9, 26, 18, pad, pad);  // cleans the chin's edge
    c.fillRect(x - 20, y - 4, 41, 30, white);
    if (tall) {
        const int wide = f.mood == owl::YAWN ? 17 : 12, cy = my + 7 + tall / 2;
        oval(c, x, cy, wide, tall / 2 + 4, cat::MOUTH, pad);
        if (tall > 6) oval(c, x, cy + tall / 2 - 1, wide - 4, 4, cat::TONGUE, cat::MOUTH);
    }
    if (f.mood == owl::SAD || f.mood == owl::LOW_BATTERY) {
        c.fillArc(x, my + 21, 13, 16, 215, 325, line);
    } else {
        c.fillArc(x - 11, my + 1, 9, 12, 10, 180, line);
        c.fillArc(x + 11, my + 1, 9, 12, 0, 170, line);
    }
    if (f.mood == owl::PLAYFUL || f.mood == owl::HOT) {
        const int len = 8 + (f.mood == owl::HOT ? f.gape : 0);
        c.fillRoundRect(x - 8, my + 9, 16, len + 8, 8, ink(cat::TONGUE));
    }
    // The nose: broad and round, what makes it an otter.
    c.fillRoundRect(x - 26, y - 18, 52, 26, 13, (uint16_t)0);
    c.fillRoundRect(x - 23, y - 15, 46, 20, 10, signal);
    c.fillTriangle(x - 16, y + 2, x + 16, y + 2, x, y + 12, signal);
    c.fillRoundRect(x - 14, y - 11, 14, 5, 2, white);
}

template <class C>
static void drawExtras(C& c, const Face& f) {
    const uint32_t age = f.age;
    const int x = 160 + f.shake;
    switch (f.mood) {
        case owl::ASLEEP: {  // afloat: one wave
            const float slow = (age / 200 % 1000) * 0.1f;
            for (int px = 30; px < 290; px++) {
                c.fillRect(px, f.y + 95 + (int)(sinf(px / 13.0f + slow) * 4), 1, 5, ink(f.signal));
            }
            if (age <= 1400) break;
            for (int i = 0; i < 3; i++) {
                const float rise = fmodf(((age - 1400) % 2400) / 2400.0f + i / 3.0f, 1.0f);
                const int z = 9 + (int)(rise * 10), zy = (f.drop ? f.y + 44 : 50) - (int)(rise * 44);
                const int zx = (f.drop ? 262 : 138) + (int)(rise * 34);
                const uint16_t grey = ink(owl::GREY);
                c.drawWideLine(zx, zy, zx + z, zy, 2, grey);
                c.drawWideLine(zx + z, zy, zx, zy + z, 2, grey);
                c.drawWideLine(zx, zy + z, zx + z, zy + z, 2, grey);
            }
            break;
        }
        case owl::PLAYFUL: {  // its stone, from side to side
            const float t = (age % 1200) / 600.0f, k = t < 1 ? t : 2 - t;
            const int sx = x - 44 + (int)(k * 88), sy = f.y + 112 - (int)(k * (1 - k) * 40);
            oval(c, sx, sy, 13, 9, otter::STONE, 0);
            c.fillRoundRect(sx - 6, sy - 5, 7, 3, 1, ink(owl::EYE_WHITE));
            break;
        }
        default:
            cat::drawExtras(c, f);
    }
}

template <class C>
static void draw(C& c, const Face& f) {
    const int x = 160 + f.shake;
    c.fillScreen((uint16_t)0);
    otter_mini::drawEar(c, f, -1);
    otter_mini::drawEar(c, f, 1);
    otter_mini::drawEye(c, f, -1, x - 66, f.y + 2, f.left);
    otter_mini::drawEye(c, f, 1, x + 66, f.y + 2, f.right);
    otter_mini::drawMuzzle(c, f);
    otter_mini::drawExtras(c, f);
}

}  // namespace otter_mini
