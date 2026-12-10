#pragma once
// Stack-chan's own face: two round eyes with an eyelid, a mouth that opens
// when it talks, blinking, breathing, small glances and the little stickers
// (heart, anger mark, sweat drop, blush, dizzy swirls).
//
// Ported from the official M5Stack StackChan firmware
// (github.com/m5stack/StackChan, firmware/main/stackchan/avatar and
// modifiers; MIT, (c) 2026 M5Stack Technology CO LTD). The original draws
// with LVGL; this version draws the same shapes with plain fill calls so it
// works on an M5Canvas. Sizes, positions, colours and timings are the
// original ones.
//
// Header only and free of Arduino/M5 includes so it can be built and checked
// on a PC too. Canvas C must provide:
//   fillScreen(uint16_t), fillCircle(x, y, r, uint16_t),
//   fillTriangle(x0, y0, x1, y1, x2, y2, uint16_t),
//   fillRoundRect(x, y, w, h, r, uint16_t), drawPixel(x, y, uint16_t)
// Colours are RGB565.

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include "avatar_decorators.h"

namespace avatar {

enum class Emotion : uint8_t { Neutral, Happy, Angry, Sad, Doubt, Sleepy };
enum class Deco : uint8_t { None, Heart, Angry, Sweat, Shy, Dizzy };

static inline uint16_t rgb565(uint8_t r, uint8_t g, uint8_t b) {
    return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}
static inline int mapRange(int v, int inMin, int inMax, int outMin, int outMax) {
    if (v < inMin) v = inMin;
    if (v > inMax) v = inMax;
    return outMin + (v - inMin) * (outMax - outMin) / (inMax - inMin);
}

struct Face {
    // ── what the robot wants to show ──
    Emotion emotion = Emotion::Neutral;
    Deco deco = Deco::None;
    bool talking = false;
    int mouthTilt = 0;     // extra mouth rotation, 0.1 degree units (smug face)
    float lipSync = -1.0f; // 0..1 from audio level, <0 = not used

    // ── animation state (driven by tick()) ──
    int eyeWeight = 100, eyeRot = 0;  // from the emotion
    bool blinkClosed = false;
    uint32_t nextBlinkMs = 0;
    int lookX = 0, lookY = 0;  // -100..100
    int mouthY = 0, mouthRot = 0, mouthWeight = 0;
    uint32_t nextIdleMs = 0;
    bool mouthOpen = false;
    uint32_t nextMouthMs = 0;
    int breath = 0;  // -16..16 (position units)
    uint32_t breathStartMs = 0, nextBreathMs = 0;
    int decoFrame = 0;
    uint32_t nextDecoMs = 0;
    bool decoRestart = true;
    bool wasTalking = false;
    uint32_t seed = 12345;

    int rnd(int lo, int hi) {  // inclusive
        seed = seed * 1103515245u + 12345u;
        return lo + (int)((seed >> 8) % (uint32_t)(hi - lo + 1));
    }

    void setEmotion(Emotion e) {
        emotion = e;
        switch (e) {
            case Emotion::Neutral: eyeWeight = 100; eyeRot = 0; break;
            case Emotion::Happy:   eyeWeight = 72;  eyeRot = 1550; break;
            case Emotion::Angry:   eyeWeight = 70;  eyeRot = 450; break;
            case Emotion::Sad:     eyeWeight = 70;  eyeRot = -400; break;
            case Emotion::Doubt:   eyeWeight = 75;  eyeRot = 0; break;
            case Emotion::Sleepy:  eyeWeight = 35;  eyeRot = -50; break;
        }
    }
    void setDeco(Deco d) {
        if (d != deco) { deco = d; decoFrame = 0; decoRestart = true; }
    }

    // Advances the animations. Returns true when the picture changed.
    bool tick(uint32_t now) {
        bool dirty = false;
        if (breathStartMs == 0) breathStartMs = now ? now : 1;
        // Blink (BlinkModifier: open 5200 ms + 0..500 ms jitter, closed 200 ms).
        // Sleepy blinks slower.
        if (nextBlinkMs == 0) nextBlinkMs = now + 5200;
        if ((int32_t)(now - nextBlinkMs) >= 0) {
            blinkClosed = !blinkClosed;
            nextBlinkMs = now + (blinkClosed ? 200 : (emotion == Emotion::Sleepy ? 7000 : 5200) + rnd(0, 500));
            dirty = true;
        }
        // Breathing (BreathModifier: 16 units, 6600 ms cycle, updated every 600 ms).
        if ((int32_t)(now - nextBreathMs) >= 0) {
            nextBreathMs = now + 600;
            const float phase = (float)((now - breathStartMs) % 6600u) / 6600.0f;
            const int b = (int)(sinf(phase * 6.2831853f) * 16.0f);
            if (b != breath) { breath = b; dirty = true; }
        }
        // Idle micro expressions (IdleExpressionModifier, every 2-6 s).
        if (nextIdleMs == 0) nextIdleMs = now + 500;
        if ((int32_t)(now - nextIdleMs) >= 0) {
            nextIdleMs = now + rnd(2000, 6000);
            const int a = rnd(0, 100);
            if (a < 70) {
                lookX = rnd(-20, 20);
                lookY = rnd(-15, 15);
                mouthY = rnd(0, 10);
            } else if (a < 80) {
                mouthRot = rnd(-30, 30);
            } else {
                lookX = lookY = mouthY = mouthRot = 0;
            }
            dirty = true;
        }
        // Mouth: talking (SpeakingModifier: toggles every 180 ms, open 40-80,
        // closed 0-20), or the audio level when lip sync is fed.
        int mw = 0;
        if (lipSync >= 0.0f) {
            mw = (int)(lipSync * 100.0f);
        } else if (talking) {
            if (!wasTalking) nextMouthMs = now;  // no stale timestamps (millis wrap)
            if ((int32_t)(now - nextMouthMs) >= 0) {
                nextMouthMs = now + 180;
                mouthOpen = !mouthOpen;
                mouthWeight = mouthOpen ? rnd(40, 80) : rnd(0, 20);
                dirty = true;
            }
            mw = mouthWeight;
        }
        wasTalking = talking && lipSync < 0.0f;
        if (mw < 0) mw = 0;
        if (mw > 100) mw = 100;
        if (mw != mouthWeight) { mouthWeight = mw; dirty = true; }
        // Stickers.
        if (decoRestart) { nextDecoMs = now; decoRestart = false; }
        if (deco != Deco::None && (int32_t)(now - nextDecoMs) >= 0) {
            const uint32_t step = deco == Deco::Sweat ? 700 : (deco == Deco::Dizzy ? 100 : 500);
            nextDecoMs = now + step;
            decoFrame++;
            if (deco != Deco::Shy) dirty = true;
        }
        return dirty;
    }
};

// Fills a rectangle (centre cx,cy; half sizes hw,hh; offset oy along its
// own y axis) rotated by rot (0.1 degree, clockwise on screen) around px,py.
template <class C>
static void fillRotRect(C& c, float px, float py, float ox, float oy, float hw, float hh, int rot, uint16_t col) {
    const float t = rot * 0.0017453293f;  // 0.1 deg -> rad
    const float cs = cosf(t), sn = sinf(t);
    float x[4], y[4];
    const float dx[4] = {-hw, hw, hw, -hw};
    const float dy[4] = {-hh, -hh, hh, hh};
    for (int i = 0; i < 4; ++i) {
        const float lx = ox + dx[i], ly = oy + dy[i];
        x[i] = px + lx * cs - ly * sn;
        y[i] = py + lx * sn + ly * cs;
    }
    c.fillTriangle(lroundf(x[0]), lroundf(y[0]), lroundf(x[1]), lroundf(y[1]), lroundf(x[2]), lroundf(y[2]), col);
    c.fillTriangle(lroundf(x[0]), lroundf(y[0]), lroundf(x[2]), lroundf(y[2]), lroundf(x[3]), lroundf(y[3]), col);
}

// Draws an alpha mask centred on (cx,cy), recoloured, rotated by rot
// (0.1 degree), blended over black.
template <class C>
static void drawMask(C& c, const uint8_t* mask, int w, int h, int cx, int cy, int rot, uint8_t r, uint8_t g, uint8_t b) {
    const float t = -rot * 0.0017453293f;  // inverse rotation for sampling
    const float cs = cosf(t), sn = sinf(t);
    const int R = (int)ceilf(sqrtf((float)(w * w + h * h)) / 2.0f) + 1;
    for (int yy = -R; yy <= R; ++yy) {
        for (int xx = -R; xx <= R; ++xx) {
            const float sx = xx * cs - yy * sn + w / 2.0f;
            const float sy = xx * sn + yy * cs + h / 2.0f;
            const int ix = (int)floorf(sx), iy = (int)floorf(sy);
            if (ix < 0 || iy < 0 || ix >= w || iy >= h) continue;
            const uint8_t a = mask[iy * w + ix];
            if (a < 16) continue;
            c.drawPixel(cx + xx, cy + yy, rgb565(r * a / 255, g * a / 255, b * a / 255));
        }
    }
}

// Screen 320x240, everything relative to the centre like the LVGL original.
template <class C>
static void draw(C& c, const Face& f, int screenW = 320, int screenH = 240) {
    const uint16_t FG = 0xFFFF, BG = 0x0000;
    const int CX = screenW / 2, CY = screenH / 2;
    c.fillScreen(BG);
    const int by = mapRange(f.breath, -100, 100, -16, 16);  // breathing moves the whole face

    // Eyes (DefaultEyes): 20 px circles at (-70,-16) / (70,-16), moved
    // +-16 px by the look position, eyelid = background square raised by
    // weight% of the eye, the whole eye rotated by the emotion.
    const int d = mapRange(0, -100, 100, 8, 32);
    const int weight = f.blinkClosed ? 25 : f.eyeWeight;
    for (int side = 0; side < 2 && f.deco != Deco::Dizzy; ++side) {  // dizzy: swirls replace the eyes
        const bool left = side == 0;
        const int ex = CX + (left ? -70 : 70) + mapRange(f.lookX, -100, 100, -16, 16);
        const int ey = CY - 16 + mapRange(f.lookY, -100, 100, -16, 16) + by;
        c.fillCircle(ex, ey, d / 2, FG);
        const float lidY = -(float)mapRange(weight, 0, 100, 0, d);
        const int rot = left ? f.eyeRot : -f.eyeRot;
        // a little wider than the eye so no white edge survives rounding
        fillRotRect(c, (float)ex, (float)ey, 0.0f, lidY, d / 2.0f + 1, d / 2.0f, rot, BG);
    }

    // Mouth (DefaultMouth): 90x6 line when closed, up to 60x50 with
    // rounded corners when open, at (0,26).
    {
        const int mw = mapRange(f.mouthWeight, 0, 100, 90, 60);
        const int mh = mapRange(f.mouthWeight, 0, 100, 6, 50);
        const int mr = mapRange(f.mouthWeight, 0, 100, 0, 16);
        const int mx = CX;
        const int my = CY + 26 + mapRange(f.mouthY, -100, 100, -16, 16) + by;
        const int rot = f.mouthRot + f.mouthTilt;
        if (rot == 0 || f.mouthWeight > 30) {
            c.fillRoundRect(mx - mw / 2, my - mh / 2, mw, mh, mr, FG);
        } else {
            fillRotRect(c, (float)mx, (float)my, 0.0f, 0.0f, mw / 2.0f, mh / 2.0f, rot, FG);
        }
    }

    // Stickers (decorators), same places and colours as the original.
    switch (f.deco) {
        case Deco::Heart: {  // red heart top right, rocks 15/20 deg every 500 ms
            const int rot = (f.decoFrame & 1) ? 200 : 150;
            drawMask(c, DECO_HEART, DECO_HEART_W, DECO_HEART_H, CX + 108, CY - 70, rot, 0xE1, 0x32, 0x32);
            break;
        }
        case Deco::Angry: {  // orange anger mark top right
            const int rot = (f.decoFrame & 1) ? 200 : 150;
            drawMask(c, DECO_ANGRY, DECO_ANGRY_W, DECO_ANGRY_H, CX + 108, CY - 70, rot, 0xFD, 0xB0, 0x34);
            break;
        }
        case Deco::Sweat: {  // blue drop top left sliding down, then hidden
            static const int Y[5] = {-72, -68, -62, -58, 0};
            const int fy = Y[f.decoFrame % 5];
            if (fy != 0) drawMask(c, DECO_SWEAT, DECO_SWEAT_W, DECO_SWEAT_H, CX - 116, CY + fy, 0, 0x75, 0xE1, 0xFF);
            break;
        }
        case Deco::Shy:  // pink blush under both eyes
            drawMask(c, DECO_SHY, DECO_SHY_W, DECO_SHY_H, CX - 108, CY + 28 + by, 0, 0xF7, 0xA5, 0x9E);
            drawMask(c, DECO_SHY, DECO_SHY_W, DECO_SHY_H, CX + 108, CY + 28 + by, 0, 0xF7, 0xA5, 0x9E);
            break;
        case Deco::Dizzy: {  // white swirls over the eyes, turning 30 deg per step
            const int rot = -((f.decoFrame % 12) * 300);
            drawMask(c, DECO_DIZZY, DECO_DIZZY_W, DECO_DIZZY_H, CX - 70, CY - 16 + by, rot, 0xFF, 0xFF, 0xFF);
            drawMask(c, DECO_DIZZY, DECO_DIZZY_W, DECO_DIZZY_H, CX + 70, CY - 16 + by, (rot + 450) % 3600, 0xFF, 0xFF, 0xFF);
            break;
        }
        default: break;
    }
}

}  // namespace avatar
