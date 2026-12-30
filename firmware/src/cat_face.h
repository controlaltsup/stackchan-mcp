// The cat faces (30-dic): ears, big slit eyes, a nose, whiskers and an omega
// mouth. The drawings are our own. The moods, their timing and the pose come
// from owl::Face (owl_face.h), so both styles do the same things at the same
// moments; only the picture is different.
//
// Canvas C must provide the M5Canvas calls used below. Colours are RGB565.
#pragma once

#include "owl_face.h"

namespace cat {

using owl::ink;
using owl::shade;
using owl::Eye;
using owl::Face;

static const uint32_t MOUTH = 0x5A1626, TONGUE = 0xFF8FA0;
static const float SIZE = 0.77f;  // of an owl's eye

static inline uint32_t mixed(uint32_t a, uint32_t b, float k) {  // k of a over b
    return shade(a, k) + shade(b, 1 - k);
}

// An upright ellipse with soft sides, `under` being the colour around it.
template <class C>
static void oval(C& c, int cx, int cy, int rx, int ry, uint32_t colour, uint32_t under) {
    for (int row = -ry; row <= ry; row++) {
        const float t = row / (ry + 0.5f), half = (rx + 0.5f) * sqrtf(1 - t * t);
        const int full = (int)half;
        const uint16_t edge = ink(mixed(colour, under, half - full));
        if (full) c.drawFastHLine(cx - full, cy + row, 2 * full, ink(colour));
        c.drawPixel(cx - full - 1, cy + row, edge);
        c.drawPixel(cx + full, cy + row, edge);
    }
}

template <class C>
static void drawEye(C& c, const Face& f, int side, int x, int y, const Eye& eye) {
    const uint16_t white = ink(owl::EYE_WHITE), signal = ink(f.signal);
    // Shut: the same curves as the owl's, a little smaller. A yawn squeezes them shut.
    if (eye.open < (f.mood == owl::YAWN ? 0.5f : 0.25f)) {
        if (eye.shut > 0) c.fillArc(x, y + 20, 34, 41, 215, 325, white);
        else c.fillArc(x, y - 18, 34, 41, 35, 145, white);
        return;
    }
    const int r = (int)(eye.r * SIZE);
    c.fillSmoothCircle(x, y, r, white);
    const int ix = x + (int)(f.lookX * 8), iy = y + (int)(f.lookY * 7);
    if (eye.spiral) {
        for (int k = 0; k < 3; k++) {
            const int from = (int)((f.age / 3 + k * 110) % 360);
            c.fillArc(x, y, 7 + k * 11, 12 + k * 11, from, from + 260, signal);
        }
    } else if (eye.heart) {
        c.fillSmoothCircle(x - 11, y - 7, 13, signal);
        c.fillSmoothCircle(x + 11, y - 7, 13, signal);
        c.fillTriangle(x - 23, y - 1, x + 23, y - 1, x, y + 26, signal);
    } else {
        const int iris = r - 11;
        c.fillSmoothCircle(ix, iy, iris, signal);
        // A slit that opens with the mood: thin when cross, round when it wants something.
        int wide = 11;
        switch (f.mood) {
            case owl::ANGRY: case owl::GRUMPY: wide = 6; break;
            case owl::SURPRISED: wide = 25; break;
            case owl::SAD: case owl::LOW_BATTERY: wide = 23; break;
            case owl::CURIOUS: case owl::PLAYFUL: wide = 18; break;
            default: break;
        }
        if (wide > iris - 5) wide = iris - 5;
        oval(c, ix, iy, wide, iris - 6, owl::PUPIL, f.signal);
        c.fillSmoothCircle(ix + 8, iy - 12, 6, (uint16_t)0xFFFF);
        c.fillSmoothCircle(ix - 6, iy + 12, 3, (uint16_t)0xFFFF);
    }
    const int lid = (int)((1 - eye.open) * (r + 2));
    if (lid > 0) {
        c.fillRect(x - r - 1, y - r - 1, 2 * r + 3, lid + 7, (uint16_t)0);
        c.fillRect(x - r - 1, y + r + 1 - lid - 6, 2 * r + 3, lid + 7, (uint16_t)0);
    }
    if (eye.cutIn || eye.cutOut) {
        const int in = x - side * (r + 2), out = x + side * (r + 2), top = y - r - 2;
        const int yIn = top + (int)(eye.cutIn * SIZE), yOut = top + (int)(eye.cutOut * SIZE);
        c.fillTriangle(in, top - 4, out, top - 4, out, yOut, (uint16_t)0);
        c.fillTriangle(in, top - 4, out, yOut, in, yIn, (uint16_t)0);
        c.drawWideLine(in, yIn, out, yOut, 4, white);
    }
}

// How the ears are held: how far the tip goes out and down from upright.
static void earPose(const Face& f, int side, int* out, int* down) {
    *out = *down = 0;
    switch (f.mood) {
        case owl::ANGRY: *out = 40, *down = 30; break;  // flat back
        case owl::GRUMPY: *out = 32, *down = 22; break;
        case owl::SAD: case owl::LOW_BATTERY: *out = 42, *down = 44; break;  // hanging
        case owl::HOT: *out = 32, *down = 26; break;
        case owl::ASLEEP: case owl::YAWN: case owl::CHARGING: *out = 14, *down = 12; break;
        case owl::DIZZY: *out = side * 12, *down = side < 0 ? 4 : 16; break;
        case owl::SURPRISED: *out = -8; break;
        case owl::SIDE_EYE: *out = 14, *down = 8; break;
        case owl::CURIOUS: if (side > 0) *out = 30, *down = 20; break;  // one ear cocked
        default: {  // the ear on the side of a wink dips with it
            const Eye& eye = side < 0 ? f.left : f.right;
            const Eye& other = side < 0 ? f.right : f.left;
            if (eye.open < 0.25f && other.open >= 0.25f) *out = 14, *down = 9;
        }
    }
}

template <class C>
static void drawEar(C& c, const Face& f, int side) {
    int out, down;
    earPose(f, side, &out, &down);
    const int x = 160 + f.shake, y = f.y;
    const int ax = x + side * (114 + out / 2), ay = y - 22 + down / 4;// outer foot
    const int bx = x + side * 50, by = y - 45;                 // inner foot
    const int tx = x + side * (100 + out), ty = y - 71 + down;  // tip
    const uint16_t fur = ink(owl::EYE_WHITE);
    c.drawWideLine(bx, by, ax, ay, 7, (uint16_t)0);  // a gap between the ear and the eye
    c.fillTriangle(ax, ay, bx, by, tx, ty, fur);
    c.drawWideLine(ax, ay, tx, ty, 4, fur);
    c.drawWideLine(tx, ty, bx, by, 4, fur);
    c.drawWideLine(bx, by, ax, ay, 4, fur);
    // The inside: the same triangle, smaller, towards its middle.
    const int mx = (ax + bx + tx) / 3, my = (ay + by + ty) / 3;
    auto near = [](int v, int m) { return m + (v - m) * 11 / 20; };
    c.fillTriangle(near(ax, mx), near(ay, my), near(bx, mx), near(by, my), near(tx, mx), near(ty, my), ink(f.signal));
}

template <class C>
static void drawMuzzle(C& c, const Face& f) {
    const int x = 160 + f.shake, y = f.y + 46;
    const uint16_t white = ink(owl::EYE_WHITE), signal = ink(f.signal);
    // Whiskers: up when cross or surprised, down when low.
    int tilt = 0;
    switch (f.mood) {
        case owl::ANGRY: case owl::SURPRISED: case owl::PLAYFUL: tilt = -10; break;
        case owl::SAD: case owl::LOW_BATTERY: case owl::HOT: case owl::ASLEEP: tilt = 12; break;
        default: break;
    }
    for (int side = -1; side <= 1; side += 2) {
        for (int i = -1; i <= 1; i++) {
            c.drawWideLine(x + side * 66, y + 18 + i * 6, x + side * (i ? 128 : 138), y + 18 + i * 15 + tilt, 1, white);
        }
    }
    // The mouth: two curves, open in the middle when it talks, yawns or pants.
    const int my = y + 16;
    const bool low = f.mood == owl::SAD || f.mood == owl::LOW_BATTERY;
    if (low) {
        c.fillArc(x, my + 20, 14, 18, 215, 325, white);
    } else {
        c.fillArc(x - 13, my, 11, 15, 10, 180, white);
        c.fillArc(x + 13, my, 11, 15, 0, 170, white);
    }
    if (f.gape > 2) {
        const int tall = f.mood == owl::YAWN ? f.gape * 3 / 2 : f.gape + 3, wide = f.mood == owl::YAWN ? 18 : 13;
        const int cy = my + 7 + tall / 2;
        oval(c, x, cy, wide, tall / 2 + 5, owl::EYE_WHITE, 0);
        oval(c, x, cy, wide - 3, tall / 2 + 2, MOUTH, owl::EYE_WHITE);
        if (f.mood == owl::YAWN && tall > 8) {
            for (int side = -1; side <= 1; side += 2) {
                c.fillTriangle(x + side * 12, my + 5, x + side * 5, my + 5, x + side * 8, my + 13, white);
            }
        }
        if (tall > 6) oval(c, x, cy + tall / 2 - 1, wide - 6, 3, TONGUE, MOUTH);
    }
    if (f.mood == owl::ANGRY) {  // fangs
        for (int side = -1; side <= 1; side += 2) {
            c.fillTriangle(x + side * 17, my + 13, x + side * 7, my + 13, x + side * 12, my + 24, white);
        }
    }
    if (f.mood == owl::PLAYFUL || f.mood == owl::HOT) {  // the tongue out
        const int len = f.mood == owl::HOT ? 8 + f.gape : 10;
        c.fillRoundRect(x - 8, my + 9, 16, len + 8, 8, ink(TONGUE));
        c.fillRect(x, my + 10, 1, len - 2, ink(shade(TONGUE, 0.7f)));
    }
    // The nose, over it all.
    c.drawWideLine(x, y + 8, x, my, 1, white);
    c.fillSmoothCircle(x - 7, y, 6, signal);
    c.fillSmoothCircle(x + 7, y, 6, signal);
    c.fillRect(x - 7, y - 6, 15, 10, signal);
    c.fillTriangle(x - 12, y + 3, x + 12, y + 3, x, y + 13, signal);
}

// The owl's extras, in the places the ears and whiskers leave free.
template <class C>
static void drawExtras(C& c, const Face& f) {
    const uint32_t age = f.age;
    const uint16_t white = ink(owl::EYE_WHITE);
    switch (f.mood) {
        case owl::GROOVE:  // same headphones and notes
            owl::drawExtras(c, f);
            break;
        case owl::HOT: {  // a drop of sweat
            const int fall = (int)(age / 14 % 40);
            c.fillSmoothCircle(300, 66 + fall, 7, white);
            c.fillTriangle(293, 64 + fall, 307, 64 + fall, 300, 48 + fall, white);
            break;
        }
        case owl::CHARGING: {
            const float k = 0.8f + 0.1f * sinf((age % 3600000u) / 160.0f);
            const int bx = 280, by = 154;
            const uint16_t green = ink(owl::GO_GREEN);
            c.fillTriangle(bx + (int)(10 * k), by, bx - (int)(12 * k), by + (int)(34 * k), bx + (int)(2 * k), by + (int)(34 * k), green);
            c.fillTriangle(bx + (int)(2 * k), by + (int)(28 * k), bx + (int)(18 * k), by + (int)(28 * k), bx - (int)(4 * k), by + (int)(66 * k), green);
            break;
        }
        case owl::LOW_BATTERY: {
            const uint16_t col = ink(f.signal);
            c.drawRoundRect(258, 170, 46, 24, 5, col);
            c.drawRoundRect(259, 171, 44, 22, 4, col);
            c.fillRect(304, 177, 4, 10, col);
            if (age / 450 % 2 == 0) c.fillRect(263, 175, 9, 14, col);
            break;
        }
        case owl::FULL: {
            if (age >= 3600) break;
            static const int16_t AT[5][2] = {{24, 96}, {60, 172}, {160, 20}, {252, 176}, {298, 92}};
            for (int i = 0; i < 5; i++) {
                const int phase = (int)((age / 140 + i * 3) % 12);
                if (phase > 6 || (i == 2 && f.drop)) continue;  // a hat is there
                const int size = 4 + (phase < 3 ? phase : 6 - phase) * 3, sx = AT[i][0], sy = AT[i][1];
                const uint16_t spark = i % 2 ? ink(owl::GO_GREEN) : white;
                c.drawWideLine(sx - size, sy, sx + size, sy, 2, spark);
                c.drawWideLine(sx, sy - size, sx, sy + size, 2, spark);
            }
            break;
        }
        case owl::ASLEEP:  // between the ears, or beside the face when there is a hat
            if (age <= 1400) break;
            for (int i = 0; i < 3; i++) {
                const float rise = fmodf(((age - 1400) % 2400) / 2400.0f + i / 3.0f, 1.0f), size = 9 + rise * 10;
                const int zx = (f.drop ? 244 : 128) + (int)(rise * 50), z = (int)size;
                const int zy = (f.drop ? 196 : 50) - (int)(rise * 44);
                const uint16_t grey = ink(owl::GREY);
                c.drawWideLine(zx, zy, zx + z, zy, 2, grey);
                c.drawWideLine(zx + z, zy, zx, zy + z, 2, grey);
                c.drawWideLine(zx, zy + z, zx + z, zy + z, 2, grey);
            }
            break;
        default: break;
    }
}

template <class C>
static void draw(C& c, const Face& f) {
    c.fillScreen((uint16_t)0);
    cat::drawEye(c, f, -1, 100 + f.shake, f.y + 10, f.left);
    cat::drawEye(c, f, 1, 220 + f.shake, f.y + 10, f.right);
    cat::drawEar(c, f, -1);
    cat::drawEar(c, f, 1);
    cat::drawMuzzle(c, f);
    cat::drawExtras(c, f);
}

}  // namespace cat
