// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Sumit (vilaksh01)
//
// The owl faces (30-dic): two big eyes and a beak, 23 moods. Ported from
// Owly-Bot (github.com/vilaksh01/Owly-Bot, firmware/src/ui/owl_face.cpp and
// core/owl_mind.*; licence in firmware/licenses/Owly-Bot-LICENSE.txt).
// Changes from the original: header only and free of Arduino/M5 includes so it
// can be drawn and checked on a PC; the signal colour is a member (David blue,
// Leti pink); the beak also moves while the robot talks; eyes do not follow
// the motion sensor and the groove does not follow the microphone; moods that
// are held repeat their gesture; and update() tells whether the picture
// changed, so the LCD (which shares its bus with the SD card) is only written
// when needed. `drop` lowers the eyes to make room for a hat (pet_wear.h).
//
// Canvas C must provide the M5Canvas calls used below. Colours are RGB565.
#pragma once

#include <math.h>
#include <stdint.h>

namespace owl {

enum Mood : uint8_t {
    AWAKE, WINK_LEFT, HAPPY, BLINK_TWICE, SURPRISED, WINK_RIGHT, ASLEEP,
    ANGRY, SAD, FOCUSED, SIDE_EYE, DIZZY, LOVE, YAWN, CURIOUS, LOOKING,
    PLAYFUL, GRUMPY, HOT, GROOVE, CHARGING, LOW_BATTERY, FULL, MOODS
};

static const uint32_t EYE_WHITE = 0xF4F2EC, RIM = 0x17171C, PUPIL = 0x141418;
static const uint32_t GO_GREEN = 0x32D74B, GREY = 0x8A8A94;
static const uint32_t SIGNAL_RED = 0xF0342B;   // the original colour
static const uint32_t SIGNAL_BLUE = 0x1E9BFF;  // David
static const uint32_t SIGNAL_PINK = 0xFF4FA3;  // Leti
static const uint32_t YAWN_MS = 2600;

struct Eye {
    float open = 1;             // 1 wide, 0 shut
    int shut = -1;              // the line a shut eye draws: 1 a happy arch, -1 a sleeping curve
    int r = 60, iris = 30, pupil = 17;
    int cutIn = 0, cutOut = 0;  // how far a slanting lid comes down, by the beak and outside
    bool heart = false, spiral = false;
};

static inline float minf(float a, float b) { return a < b ? a : b; }
static inline float clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

// The same colour, dimmer.
static inline uint32_t shade(uint32_t rgb, float k) {
    k = clampf(k, 0.0f, 1.0f);
    return (uint32_t)((rgb >> 16 & 255) * k) << 16 | (uint32_t)((rgb >> 8 & 255) * k) << 8 | (uint32_t)((rgb & 255) * k);
}
static inline uint16_t ink(uint32_t rgb) {
    return (uint16_t)(((rgb >> 8) & 0xF800) | ((rgb >> 5) & 0x07E0) | ((rgb >> 3) & 0x001F));
}
// A blink that starts at `from` and takes 160 ms: 1 before and after, 0 half way.
static inline float blinkCurve(uint32_t age, uint32_t from) {
    return age < from || age > from + 160 ? 1.0f : fabsf((age - from) / 80.0f - 1);
}

struct Face {
    // ── what the robot wants to show ──
    Mood mood = AWAKE;
    uint32_t signal = SIGNAL_RED;
    bool talking = false;
    int drop = 0;  // pixels the eyes come down

    // ── animation state (driven by update()) ──
    uint32_t moodAt = 0, lastMs = 0, aimAt = 0, blinkAt = 0, nextMouthMs = 0;
    bool started = false, wasTalking = false, mouthOpen = false;
    float easeX = 0, easeY = 0, aimX = 0, aimY = 0;
    int talkGape = 0;
    uint32_t seed = 12345, signature = 0;

    // ── how the face is held now ──
    Eye left, right;
    float lookX = 0, lookY = 0;
    int y = 76, shake = 0, gape = 0;  // gape: how far the beak is open
    uint32_t age = 0;                 // of the mood, wrapped for the ones that repeat

    int rnd(int lo, int hi) {  // inclusive
        seed = seed * 1103515245u + 12345u;
        return lo + (int)((seed >> 8) % (uint32_t)(hi - lo + 1));
    }

    // Holds the pose for `now`. True when the picture differs from the last one.
    bool update(Mood wanted, uint32_t now) {
        if (!started) {
            started = true;
            moodAt = lastMs = now;
            aimAt = now + 900;
            blinkAt = now + 2000;
            mood = wanted;
        }
        if (wanted != mood) {
            mood = wanted;
            moodAt = now;
        }
        const float dt = minf((now - lastMs) / 1000.0f, 0.2f);
        lastMs = now;
        // Glances, and blinks every few seconds.
        if ((int32_t)(now - aimAt) >= 0) {
            aimAt = now + rnd(900, 3200);
            aimX = rnd(-100, 100) / 100.0f;
            aimY = rnd(-60, 60) / 100.0f;
        }
        const float k = minf(1.0f, dt * 7);
        easeX += (aimX * 0.7f - easeX) * k;
        easeY += (aimY * 0.7f - easeY) * k;
        if ((int32_t)(now - blinkAt) > 160) blinkAt = now + rnd(2000, 6000);
        const float blink = (int32_t)(now - blinkAt) >= 0 ? blinkCurve(now - blinkAt, 0) : 1.0f;
        // Talking opens and closes the beak every 180 ms.
        if (talking) {
            if (!wasTalking || (int32_t)(now - nextMouthMs) >= 0) {
                nextMouthMs = now + 180;
                mouthOpen = !mouthOpen;
                talkGape = mouthOpen ? rnd(7, 13) : rnd(0, 2);
            }
        } else {
            talkGape = 0;
            mouthOpen = false;
        }
        wasTalking = talking;

        age = now - moodAt;
        const uint32_t again = repeatMs(mood);
        if (again) age %= again;
        left = Eye();
        right = Eye();
        left.open = right.open = blink;
        lookX = easeX;
        lookY = easeY;
        y = 76 + drop;
        shake = gape = 0;
        hold(blink);
        if (talking) gape = talkGape;

        const uint32_t s = sign();
        const bool changed = s != signature;
        signature = s;
        return changed;
    }

private:
    // Moods whose gesture ends start it again, so a face that is kept stays alive.
    static uint32_t repeatMs(Mood m) {
        switch (m) {
            case WINK_LEFT: case WINK_RIGHT: return 2600;
            case BLINK_TWICE: return 2200;
            case YAWN: return 4200;
            case SIDE_EYE: return 2400;
            case PLAYFUL: return 3600;
            case GRUMPY: return 3600;
            case FULL: return 5600;
            default: return 0;
        }
    }

    void hold(float blink) {
        const float a = (float)(age % 3600000u);
        switch (mood) {
            case WINK_LEFT:
            case WINK_RIGHT: {
                Eye& winking = mood == WINK_LEFT ? left : right;
                left.open = right.open = 1;
                winking.open = age < 120 ? 1 - age / 120.0f : age < 650 ? 0 : minf(1.0f, (age - 650) / 120.0f);
                winking.shut = 1;
                lookX = lookY = 0;  // a wink is meant for you
                break;
            }
            case HAPPY:
                left.open = right.open = 0, left.shut = right.shut = 1;
                y += (int)(sinf(a / 130.0f) * 4);
                break;
            case BLINK_TWICE:
                left.open = right.open = minf(blinkCurve(age, 80), blinkCurve(age, 340));
                break;
            case SURPRISED:
                left.open = right.open = 1;
                left.r = right.r = 64, left.iris = right.iris = 36, left.pupil = right.pupil = 24;
                lookX = lookY = 0, gape = 6;
                break;
            case ASLEEP:
                left.open = right.open = age < 1400 ? 1 - age / 1400.0f : 0;
                y += (int)(sinf(a / 600.0f) * 3);  // breathing
                break;
            case ANGRY:
                left.open = right.open = 1;
                left.cutIn = right.cutIn = 66, left.cutOut = right.cutOut = 16;
                left.iris = right.iris = 25, left.pupil = right.pupil = 13;
                lookX = 0, lookY = 0.7f;
                shake = age < 1200 ? (age / 45 % 2 ? 3 : -3) : 0;
                break;
            case SAD:
                tired();
                y += 4;
                break;
            case FOCUSED:
                left.cutIn = right.cutIn = 40, left.cutOut = right.cutOut = 34;
                lookX = fabsf(fmodf(a / 900.0f, 4) - 2) - 1, lookY = 0.7f;  // reading along
                break;
            case SIDE_EYE:
                left.cutIn = right.cutIn = left.cutOut = right.cutOut = 52;
                lookX = age < 1200 ? 1.2f : -1.2f, lookY = 0.1f;
                break;
            case DIZZY:
                left.spiral = right.spiral = true, left.open = right.open = 1;
                shake = (int)(sinf(a / 110.0f) * 7);
                break;
            case LOVE:
                left.heart = right.heart = true, lookX = lookY = 0;
                left.open = right.open = 1;
                y += (int)(sinf(a / 140.0f) * 3);
                break;
            case YAWN: {
                const float wide = sinf(3.14159265f * minf(1.0f, age / (float)YAWN_MS));
                left.open = right.open = 1 - 0.85f * wide;
                if (left.open < 0.25f) left.open = right.open = 0.25f;
                gape = (int)(12 * wide);
                break;
            }
            case CURIOUS:
                left.r = 66, left.iris = 33, right.r = 50, right.iris = 25, right.pupil = 14;
                break;
            case LOOKING:
                lookX = sinf(a / 420.0f) * 1.2f, lookY = 0;
                break;
            case PLAYFUL:  // bouncing, one wink and then the other
                y += (int)(-fabsf(sinf(a / 140.0f)) * 10 + 5);
                lookX = sinf(a / 190.0f), gape = 5;
                if (age > 900 && age < 1500) left.open = 0, left.shut = 1;
                if (age > 2000 && age < 2600) right.open = 0, right.shut = 1;
                break;
            case GRUMPY:  // one eye, grudgingly
                left.cutIn = 62, left.cutOut = 40;
                right.open = age < 1800 ? 0 : 1, right.cutIn = 62, right.cutOut = 40;
                lookX = -0.9f, lookY = 0.3f;
                break;
            case HOT:
                left.cutIn = right.cutIn = 42, left.cutOut = right.cutOut = 50;
                gape = (int)(7 + sinf(a / 90.0f) * 4);  // panting
                break;
            case GROOVE:  // eyes shut in a smile, nodding to the music
                left.open = right.open = 0, left.shut = right.shut = 1;
                y += (int)(sinf(a / 166.0f) * 5);
                shake = (int)(sinf(a / 332.0f) * 3);
                break;
            case CHARGING:  // taking a drink: sleepy, content
                left.open = right.open = blink < 0.4f ? blink : 0.4f;
                y += (int)(sinf(a / 700.0f) * 2);
                gape = 3;
                break;
            case LOW_BATTERY:  // tired and a little cold
                tired();
                left.open = right.open = blink < 0.75f ? blink : 0.75f;
                y += 5;
                shake = age < 1800 ? (age / 60 % 2 ? 1 : -1) : 0;
                break;
            case FULL:  // full up, and pleased about it
                left.open = right.open = 0, left.shut = right.shut = 1;
                y += (int)(-fabsf(sinf(a / 150.0f)) * 5);
                gape = age % 1400 < 300 ? 8 : 0;  // a small burp
                break;
            default: break;
        }
    }
    void tired() {
        left.cutIn = right.cutIn = 14, left.cutOut = right.cutOut = 58;
        left.pupil = right.pupil = 22, lookY = 0.8f, lookX *= 0.3f;
    }
    // Everything the drawing depends on, as one number.
    uint32_t sign() const {
        uint32_t h = 2166136261u;
        auto add = [&h](int v) { h = (h ^ (uint32_t)v) * 16777619u; };
        add(mood); add((int)signal); add(y); add(shake); add(gape);
        const Eye* eyes[2] = {&left, &right};
        for (const Eye* e : eyes) {
            add((int)(e->open * 64)); add(e->shut); add(e->r); add(e->iris); add(e->pupil);
            add(e->cutIn); add(e->cutOut);
        }
        add((int)(lookX * 16)); add((int)(lookY * 14));
        switch (mood) {  // the extras move by themselves
            case ASLEEP: add((int)(age / 200)); break;
            case DIZZY: case HOT: case CHARGING: add((int)(age / 60)); break;
            case GROOVE: add((int)(age / 100)); break;
            case LOW_BATTERY: add((int)(age / 450)); break;
            case FULL: add((int)(age / 140)); break;
            default: break;
        }
        return h;
    }
};

// A hooked beak seen from the front: round at the top, sides that draw in to a
// point, and the right half in shade. Drawn a row at a time.
template <class C>
static void beakShape(C& c, int cx, int top, int wide, int tall, uint32_t colour) {
    for (int row = 0; row < tall; row++) {
        const float t = (row + 0.5f) / tall;
        float half = wide / 2.0f;
        if (t < 0.22f) half *= sqrtf(1 - (0.22f - t) * (0.22f - t) / 0.0484f);
        else half *= 1 - powf((t - 0.22f) / 0.78f, 1.7f);
        const int full = (int)half;
        const float edge = half - full;
        for (int side = -1; side <= 1; side += 2) {
            const uint32_t tone = side < 0 ? colour : shade(colour, 0.72f);
            if (full) c.drawFastHLine(side < 0 ? cx - full : cx, top + row, full, ink(tone));
            c.drawPixel(side < 0 ? cx - full - 1 : cx + full, top + row, ink(shade(tone, edge)));
        }
    }
}

template <class C>
static void drawEye(C& c, const Face& f, int side, int x, int y, const Eye& eye) {
    const uint16_t white = ink(EYE_WHITE), signal = ink(f.signal), black = 0;
    if (eye.open < 0.25f) {  // shut: a curved lid, so it still reads as an eye
        if (eye.shut > 0) c.fillArc(x, y + 20, 42, 50, 220, 320, white);
        else c.fillArc(x, y - 20, 42, 50, 40, 140, white);
        return;
    }
    const int r = eye.r;
    c.fillSmoothCircle(x, y, r, ink(RIM));
    c.fillSmoothCircle(x, y, r - 8, white);
    const int ix = x + (int)(f.lookX * 16), iy = y + (int)(f.lookY * 14);
    if (eye.spiral) {  // rings that turn
        for (int k = 0; k < 3; k++) {
            const int from = (int)((f.age / 3 + k * 110) % 360);
            c.fillArc(x, y, 9 + k * 13, 15 + k * 13, from, from + 260, signal);
        }
    } else if (eye.heart) {
        c.fillSmoothCircle(ix - 10, iy - 6, 12, signal);
        c.fillSmoothCircle(ix + 10, iy - 6, 12, signal);
        c.fillTriangle(ix - 21, iy - 1, ix + 21, iy - 1, ix, iy + 23, signal);
    } else {
        c.fillSmoothCircle(ix, iy, eye.iris, signal);
        c.fillSmoothCircle(ix, iy, eye.pupil, ink(PUPIL));
        c.fillSmoothCircle(ix + eye.pupil / 2, iy - eye.pupil / 2 - 2, 6, (uint16_t)0xFFFF);
    }
    const int lid = (int)((1 - eye.open) * (r + 2));  // lids come from above and below
    if (lid > 0) {
        c.fillRect(x - r - 1, y - r - 1, 2 * r + 2, lid + 9, black);
        c.fillRect(x - r - 1, y + r + 1 - lid - 8, 2 * r + 2, lid + 9, black);
    }
    if (eye.cutIn || eye.cutOut) {  // a slanting lid with a heavy brow along it
        const int in = x - side * (r + 2), out = x + side * (r + 2), top = y - r - 2;
        const int yIn = top + eye.cutIn, yOut = top + eye.cutOut;
        c.fillTriangle(in, top - 12, out, top - 12, out, yOut, black);
        c.fillTriangle(in, top - 12, out, yOut, in, yIn, black);
        c.drawWideLine(in, yIn, out, yOut, 5, white);
    } else {  // the tuft at the outer corner
        c.fillTriangle(x + side * (r + 2), y - r - 6, x + side * (r / 3), y - r + 4, x + side * (r - 8), y - r + 26,
                       black);
    }
}

template <class C>
static void drawExtras(C& c, const Face& f) {
    const uint32_t age = f.age;
    const uint16_t white = ink(EYE_WHITE);
    switch (f.mood) {
        case HOT: {  // a drop of sweat
            const int fall = (int)(age / 14 % 46);
            c.fillSmoothCircle(302, 36 + fall, 7, white);
            c.fillTriangle(295, 34 + fall, 309, 34 + fall, 302, 18 + fall, white);
            break;
        }
        case GROOVE: {  // headphones, and notes drifting off
            const uint16_t cups = ink(shade(f.signal, 0.85f)), band = ink(shade(f.signal, 0.6f));
            for (int side = -1; side <= 1; side += 2) {
                const int cx = 160 + side * 148 + f.shake;
                c.drawWideLine(cx - side * 2, f.y - 24, cx - side * 14, -6, 7, band);
                c.fillRoundRect(cx - 13, f.y - 26, 26, 64, 11, cups);
                c.fillRoundRect(cx - 7, f.y - 18, 14, 48, 7, ink(shade(f.signal, 0.45f)));
            }
            for (int i = 0; i < 2; i++) {
                const float rise = fmodf((age % 2000) / 2000.0f + i * 0.5f, 1.0f);
                const int nx = 248 + (int)(sinf(rise * 7 + i) * 9) + i * 22, ny = 130 - (int)(rise * 112);
                const uint16_t colour = ink(shade(f.signal, 1.0f - rise * 0.7f));
                c.fillSmoothCircle(nx, ny, 6, colour);
                c.drawWideLine(nx + 5, ny, nx + 5, ny - 22, 3, colour);
                c.drawWideLine(nx + 5, ny - 22, nx + 15, ny - 13, 3, colour);
            }
            break;
        }
        case CHARGING: {  // a bolt that pulses
            const float k = 1 + 0.12f * sinf((age % 3600000u) / 160.0f);
            const int bx = 274, by = 14;
            const uint16_t green = ink(GO_GREEN);
            c.fillTriangle(bx + (int)(10 * k), by, bx - (int)(12 * k), by + (int)(34 * k), bx + (int)(2 * k), by + (int)(34 * k), green);
            c.fillTriangle(bx + (int)(2 * k), by + (int)(28 * k), bx + (int)(18 * k), by + (int)(28 * k), bx - (int)(4 * k), by + (int)(66 * k), green);
            break;
        }
        case LOW_BATTERY: {  // a sliver left, blinking
            const uint16_t col = ink(f.signal);
            c.drawRoundRect(256, 10, 46, 24, 5, col);
            c.drawRoundRect(257, 11, 44, 22, 4, col);
            c.fillRect(302, 17, 4, 10, col);
            if (age / 450 % 2 == 0) c.fillRect(261, 15, 9, 14, col);
            break;
        }
        case FULL:  // sparkles that come and go
            if (age >= 3600) break;
            for (int i = 0; i < 5; i++) {
                const int phase = (int)((age / 140 + i * 3) % 12);
                if (phase > 6) continue;
                const int size = 4 + (phase < 3 ? phase : 6 - phase) * 3;
                const int sx = 30 + i * 62 + (i % 2) * 14, sy = i % 2 ? 150 : 24 + i * 5;
                const uint16_t spark = i % 2 ? ink(GO_GREEN) : white;
                c.drawWideLine(sx - size, sy, sx + size, sy, 2, spark);
                c.drawWideLine(sx, sy - size, sx, sy + size, 2, spark);
            }
            break;
        case ASLEEP:  // Zs that drift up and away, one after another
            if (age <= 1400) break;
            for (int i = 0; i < 3; i++) {
                const float rise = fmodf(((age - 1400) % 2400) / 2400.0f + i / 3.0f, 1.0f), size = 12 + rise * 12;
                const int zx = 190 + (int)(rise * 90), zy = 46 - (int)(rise * 42), z = (int)size;
                const uint16_t grey = ink(GREY);
                c.drawWideLine(zx, zy, zx + z, zy, 2, grey);
                c.drawWideLine(zx + z, zy, zx, zy + z, 2, grey);
                c.drawWideLine(zx, zy + z, zx + z, zy + z, 2, grey);
            }
            break;
        default: break;
    }
}

// The pose of the last update(), on a 320x240 canvas. The face takes the top
// 160 rows or so: the subtitles go below.
template <class C>
static void draw(C& c, const Face& f) {
    c.fillScreen((uint16_t)0);
    drawEye(c, f, -1, 92 + f.shake, f.y, f.left);
    drawEye(c, f, 1, 228 + f.shake, f.y, f.right);
    if (f.gape > 0) {
        beakShape(c, 160 + f.shake, f.y + 16, 30, 38, f.signal);
        beakShape(c, 160 + f.shake, f.y + 52 + f.gape, 18, 12, shade(f.signal, 0.8f));
    } else {
        beakShape(c, 160 + f.shake, f.y + 16, 30, 48, f.signal);
    }
    drawExtras(c, f);
}

}  // namespace owl
