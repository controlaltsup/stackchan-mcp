// The otter faces (31-dic): a round brown head with small ears, a pale muzzle
// with a big nose, whiskers, and paws that come up for some moods. The drawings
// are our own. The moods, their timing and the pose come from owl::Face
// (owl_face.h), as with the cat; only the picture is different.
//
// Canvas C must provide the M5Canvas calls used below. Colours are RGB565.
#pragma once

#include "cat_face.h"

namespace otter {

using cat::oval;
using owl::Eye;
using owl::Face;
using owl::ink;
using owl::shade;

static const uint32_t FUR = 0x84532F, FUR_DARK = 0x5E381E, PALE = 0xF3DFC3, LINE = 0x24130A;
static const uint32_t STONE = 0x9AA3AD, SHELL = 0xF7B58C;
static const float SIZE = 0.56f;  // of an owl's eye
static const int EYE_X = 62, MUZZLE = 48;  // from the middle of the face

// The head: an egg lying on its side, flatter than an ellipse.
template <class C>
static void drawHead(C& c, int x, int y) {
    const int rx = 118, ry = 76;
    for (int row = -ry; row <= ry; row++) {
        const float t = row / (ry + 0.5f), half = rx * powf(1 - powf(fabsf(t), 2.5f), 0.4f);
        const int full = (int)half;
        const uint16_t edge = ink(shade(FUR, half - full));
        c.drawFastHLine(x - full, y + row, 2 * full + 1, ink(FUR));
        c.drawPixel(x - full - 1, y + row, edge);
        c.drawPixel(x + full + 1, y + row, edge);
    }
}

// Small round ears, low on the sides: they rise and fall with the mood.
template <class C>
static void drawEar(C& c, const Face& f, int side) {
    int out = 0, down = 0;
    switch (f.mood) {
        case owl::ANGRY: case owl::GRUMPY: out = 5, down = 12; break;
        case owl::SAD: case owl::LOW_BATTERY: out = 8, down = 22; break;
        case owl::HOT: out = 7, down = 14; break;
        case owl::ASLEEP: case owl::YAWN: case owl::CHARGING: out = 3, down = 7; break;
        case owl::SURPRISED: out = -3, down = -7; break;
        case owl::DIZZY: down = side < 0 ? -4 : 12; break;
        case owl::CURIOUS: down = side < 0 ? -6 : 10; break;
        default: {
            const Eye& eye = side < 0 ? f.left : f.right;
            const Eye& other = side < 0 ? f.right : f.left;
            if (eye.open < 0.25f && other.open >= 0.25f) down = 7;
        }
    }
    const int x = 160 + f.shake + side * (98 + out), y = f.y - 38 + down;
    c.fillSmoothCircle(x, y, 20, ink(FUR));
    c.fillSmoothCircle(x + side * 2, y - 1, 12, ink(f.signal));
}

template <class C>
static void drawEye(C& c, const Face& f, int side, int x, int y, const Eye& eye, uint32_t coat = FUR) {
    const uint16_t fur = ink(coat), line = ink(LINE), signal = ink(f.signal);
    if (eye.open < (f.mood == owl::YAWN ? 0.5f : 0.25f)) {  // shut
        if (eye.shut > 0) c.fillArc(x, y + 16, 25, 31, 208, 332, line);
        else c.fillArc(x, y - 12, 25, 31, 28, 152, line);
        return;
    }
    const int r = (int)(eye.r * SIZE);
    c.fillSmoothCircle(x, y, r + 3, line);
    c.fillSmoothCircle(x, y, r, ink(owl::EYE_WHITE));
    const int ix = x + (int)(f.lookX * 6), iy = y + (int)(f.lookY * 5);
    if (eye.spiral) {
        for (int k = 0; k < 3; k++) {
            const int from = (int)((f.age / 3 + k * 110) % 360);
            c.fillArc(x, y, 5 + k * 9, 9 + k * 9, from, from + 260, signal);
        }
    } else if (eye.heart) {
        c.fillSmoothCircle(x - 9, y - 6, 10, signal);
        c.fillSmoothCircle(x + 9, y - 6, 10, signal);
        c.fillTriangle(x - 18, y - 1, x + 18, y - 1, x, y + 21, signal);
    } else {
        // Shiny button eyes: a wide round pupil in a ring of colour.
        const int iris = r - 7;
        int pupil = iris - 8;
        switch (f.mood) {
            case owl::ANGRY: case owl::GRUMPY: pupil = iris - 12; break;
            case owl::SURPRISED: pupil = iris - 14; break;
            case owl::SAD: case owl::LOW_BATTERY: case owl::PLAYFUL: pupil = iris - 5; break;
            default: break;
        }
        c.fillSmoothCircle(ix, iy, iris, signal);
        c.fillSmoothCircle(ix, iy, pupil, ink(owl::PUPIL));
        c.fillSmoothCircle(ix + 6, iy - 8, 6, (uint16_t)0xFFFF);
        c.fillSmoothCircle(ix - 6, iy + 7, 3, (uint16_t)0xFFFF);
    }
    // Lids of fur, with a dark edge.
    const int R = r + 4, lid = (int)((1 - eye.open) * R);
    if (lid > 0) {
        for (int row = 0; row < lid + 3; row++) {  // only over the eye
            const int w = (int)sqrtf((float)(R * R - (R - row) * (R - row))) + 2;
            c.drawFastHLine(x - w, y - R + row, 2 * w + 1, fur);
            c.drawFastHLine(x - w, y + R - row, 2 * w + 1, fur);
        }
        const int half = (int)sqrtf((float)(R * R - (R - lid - 3) * (R - lid - 3)));
        c.drawWideLine(x - half, y - R + lid + 3, x + half, y - R + lid + 3, 2, line);
        c.drawWideLine(x - half, y + R - lid - 3, x + half, y + R - lid - 3, 2, line);
    }
    if (eye.cutIn || eye.cutOut) {
        const int in = x - side * R, out = x + side * R, top = y - R;
        const int yIn = top + (int)(eye.cutIn * SIZE), yOut = top + (int)(eye.cutOut * SIZE);
        for (int dx = -R; dx <= R; dx++) {  // only over the eye, never outside the head
            const int rim = y - (int)sqrtf((float)(R * R - dx * dx)) - 2, half = side * dx + R;
            const int brow = yIn + (yOut - yIn) * half / (2 * R);
            if (brow > rim) c.fillRect(x + dx, rim, 1, brow - rim, fur);
        }
        c.drawWideLine(in, yIn, out, yOut, 3, line);
    }
}

template <class C>
static void drawMuzzle(C& c, const Face& f) {
    const int x = 160 + f.shake, y = f.y + MUZZLE;
    const uint16_t line = ink(LINE), white = ink(owl::EYE_WHITE);
    // Whiskers: up when cross or surprised, down when low.
    int tilt = 0;
    switch (f.mood) {
        case owl::ANGRY: case owl::SURPRISED: case owl::PLAYFUL: tilt = -10; break;
        case owl::SAD: case owl::LOW_BATTERY: case owl::HOT: case owl::ASLEEP: tilt = 12; break;
        default: break;
    }
    for (int side = -1; side <= 1; side += 2) {
        for (int i = -1; i <= 1; i++) {
            c.drawWideLine(x + side * 56, y + 8 + i * 7, x + side * (i ? 134 : 144), y + 8 + i * 17 + tilt, 1, white);
        }
    }
    // The chin drops with the mouth; the two cheeks go over it.
    const bool low = f.mood == owl::SAD || f.mood == owl::LOW_BATTERY;
    const int my = y + 14, tall = f.gape > 2 ? (f.mood == owl::YAWN ? f.gape * 3 / 2 : f.gape + 3) : 0;
    oval(c, x, y + 24, 36, 15 + tall / 3, PALE, FUR);
    oval(c, x - 29, y + 9, 35, 25, PALE, FUR);
    oval(c, x + 29, y + 9, 35, 25, PALE, FUR);
    c.fillRect(x - 24, y - 8, 49, 34, ink(PALE));
    // Again a little smaller, to clean the soft edges where they overlap.
    oval(c, x, y + 24, 33, 12 + tall / 3, PALE, PALE);
    oval(c, x - 29, y + 9, 32, 22, PALE, PALE);
    oval(c, x + 29, y + 9, 32, 22, PALE, PALE);
    for (int side = -1; side <= 1; side += 2) {  // where the whiskers grow
        c.fillSmoothCircle(x + side * 40, y + 4, 2, ink(FUR));
        c.fillSmoothCircle(x + side * 50, y + 11, 2, ink(FUR));
        c.fillSmoothCircle(x + side * 39, y + 16, 2, ink(FUR));
    }
    if (tall) {
        const int wide = f.mood == owl::YAWN ? 17 : 12, cy = my + 7 + tall / 2;
        oval(c, x, cy, wide, tall / 2 + 5, LINE, PALE);
        oval(c, x, cy, wide - 3, tall / 2 + 2, cat::MOUTH, LINE);
        if (tall > 6) oval(c, x, cy + tall / 2 - 1, wide - 6, 3, cat::TONGUE, cat::MOUTH);
    }
    if (low) {
        c.fillArc(x, my + 20, 14, 18, 215, 325, line);
    } else {
        c.fillArc(x - 13, my, 11, 15, 10, 180, line);
        c.fillArc(x + 13, my, 11, 15, 0, 170, line);
    }
    if (f.mood == owl::ANGRY) {  // small teeth
        for (int side = -1; side <= 1; side += 2) {
            c.fillTriangle(x + side * 18, my + 13, x + side * 8, my + 13, x + side * 13, my + 23, line);
            c.fillTriangle(x + side * 16, my + 13, x + side * 10, my + 13, x + side * 13, my + 19, white);
        }
    }
    if (f.mood == owl::PLAYFUL || f.mood == owl::HOT) {  // the tongue out
        const int len = f.mood == owl::HOT ? 8 + f.gape : 8;
        c.fillRoundRect(x - 8, my + 9, 16, len + 8, 8, ink(cat::TONGUE));
        c.fillRect(x, my + 10, 1, len - 2, ink(shade(cat::TONGUE, 0.7f)));
    }
    // The nose: broad, in the robot's colour.
    c.drawWideLine(x, y + 4, x, my, 1, line);
    c.fillRoundRect(x - 23, y - 18, 46, 21, 10, line);
    c.fillTriangle(x - 17, y - 1, x + 17, y - 1, x, y + 11, line);
    c.fillRoundRect(x - 20, y - 15, 40, 15, 7, ink(f.signal));
    c.fillTriangle(x - 13, y - 1, x + 13, y - 1, x, y + 7, ink(f.signal));
    c.fillRoundRect(x - 13, y - 12, 13, 5, 2, white);
}

template <class C>
static void drawPaw(C& c, int x, int y, uint32_t coat = FUR_DARK) {
    oval(c, x, y, 16, 18, LINE, FUR);
    oval(c, x, y, 14, 16, coat, LINE);
    for (int i = -1; i <= 1; i++) c.drawWideLine(x + i * 6, y - 13, x + i * 6, y - 6, 1, ink(LINE));
}

template <class C>
static void drawExtras(C& c, const Face& f) {
    const uint32_t age = f.age;
    const int x = 160 + f.shake;
    switch (f.mood) {
        case owl::ASLEEP: {  // afloat, as otters sleep, and the Zs beside the face
            const float slow = (age / 200 % 1000) * 0.1f;
            const uint16_t water = ink(shade(f.signal, 0.55f)), foam = ink(f.signal);
            for (int px = 14; px < 306; px++) {
                const int top = f.y + 80 + (int)(sinf(px / 13.0f + slow) * 4);
                c.fillRect(px, top, 1, f.y + 104 - top, water);
                c.fillRect(px, top, 1, 4, foam);
            }
            if (age <= 1400) break;
            for (int i = 0; i < 3; i++) {
                const float rise = fmodf(((age - 1400) % 2400) / 2400.0f + i / 3.0f, 1.0f);
                const int z = 8 + (int)(rise * 9), zx = 285 + (int)(rise * 14), zy = f.y + 16 - (int)(rise * 74);
                const uint16_t grey = ink(owl::GREY);
                c.drawWideLine(zx, zy, zx + z, zy, 2, grey);
                c.drawWideLine(zx + z, zy, zx, zy + z, 2, grey);
                c.drawWideLine(zx, zy + z, zx + z, zy + z, 2, grey);
            }
            break;
        }
        case owl::SURPRISED: case owl::LOVE:  // paws on the cheeks
            drawPaw(c, x - 88, f.y + 58);
            drawPaw(c, x + 88, f.y + 58);
            break;
        case owl::PLAYFUL: {  // tossing its favourite stone from paw to paw
            const float t = (age % 1200) / 600.0f, k = t < 1 ? t : 2 - t;
            const int sx = x - 34 + (int)(k * 68), sy = f.y + 98 - (int)(k * (1 - k) * 48);
            drawPaw(c, x - 44, f.y + 94);
            drawPaw(c, x + 44, f.y + 94);
            oval(c, sx, sy, 14, 10, LINE, FUR);
            oval(c, sx, sy, 12, 8, STONE, LINE);
            c.fillRoundRect(sx - 6, sy - 5, 7, 3, 1, ink(owl::EYE_WHITE));
            break;
        }
        case owl::FULL: {  // the clam it has just had
            const int sy = f.y + 96;
            oval(c, x, sy, 25, 15, LINE, 0);
            oval(c, x, sy, 23, 13, SHELL, LINE);
            for (int i = -2; i <= 2; i++) c.drawWideLine(x + i * 3, sy + 11, x + i * 9, sy - 8 + abs(i) * 2, 1, ink(shade(SHELL, 0.7f)));
            drawPaw(c, x - 32, sy);
            drawPaw(c, x + 32, sy);
            cat::drawExtras(c, f);
            break;
        }
        default:
            cat::drawExtras(c, f);  // headphones, sweat, bolt and battery, as the cat's
    }
}

template <class C>
static void draw(C& c, const Face& f) {
    const int x = 160 + f.shake;
    c.fillScreen((uint16_t)0);
    otter::drawEar(c, f, -1);
    otter::drawEar(c, f, 1);
    otter::drawHead(c, x, f.y + 16);
    otter::drawEye(c, f, -1, x - EYE_X, f.y - 4, f.left);
    otter::drawEye(c, f, 1, x + EYE_X, f.y - 4, f.right);
    otter::drawMuzzle(c, f);
    otter::drawExtras(c, f);
}

}  // namespace otter
