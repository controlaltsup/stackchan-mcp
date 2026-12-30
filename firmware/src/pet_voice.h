// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Sumit (vilaksh01)
//
// The voice of the pet (30-dic): short calls made on the robot, no audio files.
// The owl's calls (pitch, times and timbre) come from Owly-Bot
// (github.com/vilaksh01/Owly-Bot, firmware/src/hal/owl_voice.cpp; licence in
// firmware/licenses/Owly-Bot-LICENSE.txt). Changes from the original: our sample
// rate, softer, and no echoes. The cat's calls are our own.
// No Arduino here: the same code makes the samples on the PC.
#pragma once

#include <math.h>
#include <stddef.h>
#include <stdint.h>

namespace pet {

enum class Call : uint8_t { HELLO, PLAYFUL, CURIOUS, ANGRY, GRUMPY, DIZZY, LOVE, COUNT };

constexpr uint32_t VOICE_RATE = 24000;
constexpr float VOICE_PEAK = 4500.0f;  // half of the hello chime
constexpr float VOICE_PI = 3.14159265f;

struct Hoot {
    uint16_t atMs, ms;
    float from, to, level, warble;
};
struct OwlCall {
    Hoot hoots[3];
    uint8_t count;
};
inline const OwlCall& owlCall(Call call) {
    static const OwlCall CALLS[(int)Call::COUNT] = {
        /* hello   */ {{{0, 120, 600, 620, 0.75f, 0}, {210, 280, 690, 760, 1.0f, 0.006f}}, 2},
        /* playful */ {{{0, 90, 620, 700, 0.75f, 0}, {150, 90, 700, 800, 0.88f, 0}, {300, 240, 800, 920, 1.0f, 0.01f}}, 3},
        /* curious */ {{{0, 320, 560, 830, 0.9f, 0.004f}}, 1},
        /* angry   */ {{{0, 90, 500, 440, 0.9f, 0.02f}, {140, 90, 500, 440, 0.9f, 0.02f}, {280, 190, 520, 420, 1.0f, 0.03f}}, 3},
        /* grumpy  */ {{{0, 560, 520, 390, 0.9f, 0.012f}}, 1},
        /* dizzy   */ {{{0, 760, 700, 560, 0.9f, 0.09f}}, 1},
        /* love    */ {{{0, 200, 640, 660, 0.9f, 0.008f}, {280, 360, 660, 620, 1.0f, 0.008f}}, 2},
    };
    return CALLS[(int)call < (int)Call::COUNT ? (int)call : 0];
}

// One cry of the cat. Pitch and mouth (0 closed "u", 1 open "a") go start, middle, end.
struct Mew {
    uint16_t atMs, ms;
    float hz[3], mouth[3];
    float level;
    float wobble, wobbleHz;    // of the pitch
    float flutter, flutterHz;  // of the loudness: a trill or a growl
    float hiss;                // 0 voice, 1 only breath
};
struct CatCall {
    Mew mews[2];
    uint8_t count;
};
// LOVE is the purr (playCatPurr): it has no cry.
inline const CatCall& catCall(Call call) {
    static const CatCall CALLS[(int)Call::COUNT] = {
        /* hello   */ {{{0, 560, {520, 690, 470}, {0.1f, 1.0f, 0.2f}, 1.0f, 0.004f, 6, 0, 0, 0.03f}}, 1},
        /* playful */ {{{0, 260, {430, 520, 680}, {0.2f, 0.4f, 0.6f}, 0.8f, 0, 0, 0.75f, 27, 0.04f},
                        {290, 240, {640, 800, 700}, {0.3f, 0.9f, 0.4f}, 1.0f, 0, 0, 0, 0, 0.03f}}, 2},
        /* curious */ {{{0, 400, {480, 560, 830}, {0.1f, 0.7f, 0.6f}, 0.9f, 0, 0, 0, 0, 0.03f}}, 1},
        /* angry   */ {{{0, 620, {400, 400, 400}, {1, 1, 1}, 1.0f, 0, 0, 0.12f, 31, 1.0f}}, 1},
        /* grumpy  */ {{{0, 680, {330, 390, 270}, {0.2f, 0.6f, 0.1f}, 1.0f, 0.01f, 6, 0.6f, 24, 0.08f}}, 1},
        /* dizzy   */ {{{0, 900, {640, 610, 430}, {0.2f, 1.0f, 0.2f}, 0.95f, 0.07f, 5, 0, 0, 0.03f}}, 1},
        /* love    */ {{}, 0},
    };
    return CALLS[(int)call < (int)Call::COUNT ? (int)call : 0];
}

inline size_t voiceSamples(uint32_t ms) { return (size_t)VOICE_RATE * ms / 1000; }

// How many samples the call needs; 0 if there is no such call.
inline size_t callSamples(bool cat, Call call) {
    uint32_t end = 0;
    if (cat) {
        const CatCall& c = catCall(call);
        for (int i = 0; i < c.count; ++i) {
            if (c.mews[i].atMs + c.mews[i].ms > (int)end) end = c.mews[i].atMs + c.mews[i].ms;
        }
    } else {
        const OwlCall& c = owlCall(call);
        for (int i = 0; i < c.count; ++i) {
            if (c.hoots[i].atMs + c.hoots[i].ms > (int)end) end = c.hoots[i].atMs + c.hoots[i].ms;
        }
    }
    return end ? voiceSamples(end + 20) : 0;
}

inline float breathNoise(uint32_t* seed) {
    *seed = *seed * 1103515245u + 12345u;
    return (int)(*seed >> 16 & 255) / 128.0f - 1.0f;
}
// Swells in and dies away, like breath through a hollow.
inline float swell(float p, float in, float out) {
    const float env = fminf(1.0f, p / in) * fminf(1.0f, (1.0f - p) / out);
    return env * env * (3.0f - 2.0f * env);
}

inline void renderHoot(const Hoot& h, int16_t* pcm, size_t samples) {
    const size_t start = voiceSamples(h.atMs), length = voiceSamples(h.ms);
    float phase = 0.0f, breath = 0.0f;
    uint32_t noise = 0x1234;
    for (size_t n = 0; n < length && start + n < samples; ++n) {
        const float p = (float)n / length, t = (float)n / VOICE_RATE;
        const float hz = (h.from + (h.to - h.from) * p) * (1.0f + h.warble * sinf(2.0f * VOICE_PI * 7.0f * t));
        phase += 2.0f * VOICE_PI * hz / VOICE_RATE;
        if (phase > 2.0f * VOICE_PI) phase -= 2.0f * VOICE_PI;
        breath += 0.12f * (breathNoise(&noise) - breath);
        const float wave = sinf(phase) + 0.2f * sinf(2.0f * phase) + 0.05f * sinf(3.0f * phase) + 0.16f * breath;
        pcm[start + n] = (int16_t)(wave / 1.4f * swell(p, 0.18f, 0.45f) * h.level * VOICE_PEAK);
    }
}

// Start, middle and end joined by a curve.
inline float glide(const float v[3], float p) {
    const float a = v[0] + (v[1] - v[0]) * p, b = v[1] + (v[2] - v[1]) * p;
    return a + (b - a) * p + (v[1] - (v[0] + 2 * v[1] + v[2]) / 4) * 4 * p * (1 - p);
}

inline void renderMew(const Mew& m, int16_t* pcm, size_t samples) {
    constexpr int HARMONICS = 8;
    const size_t start = voiceSamples(m.atMs), length = voiceSamples(m.ms);
    float gain[HARMONICS] = {}, phase = 0.0f, hz = m.hz[0], low = 0.0f, beat = 1.0f;
    uint32_t noise = 0x5EED;
    for (size_t n = 0; n < length && start + n < samples; ++n) {
        const float p = (float)n / length;
        if (n % 32 == 0) {  // slow things: the pitch, the mouth and the flutter
            const float t = (float)n / VOICE_RATE;
            hz = glide(m.hz, p) * (1.0f + m.wobble * sinf(2.0f * VOICE_PI * m.wobbleHz * t));
            beat = 1.0f - m.flutter * (0.5f + 0.5f * sinf(2.0f * VOICE_PI * m.flutterHz * t));
            // Two resonances of the throat: they open up with the mouth.
            const float open = glide(m.mouth, p);
            const float f1 = 450.0f + 750.0f * open, f2 = 2100.0f - 300.0f * open;
            float sum = 0.0f;
            for (int k = 0; k < HARMONICS; ++k) {
                const float f = hz * (k + 1), a = (f - f1) / 420.0f, b = (f - f2) / 500.0f;
                gain[k] = (1.0f / (1.0f + a * a) + (0.25f + 0.3f * open) / (1.0f + b * b)) / (1.0f + 0.25f * k);
                sum += gain[k] * gain[k];
            }
            sum = 1.0f / sqrtf(sum > 0.01f ? sum : 0.01f);
            for (float& g : gain) g *= sum;
        }
        phase += 2.0f * VOICE_PI * hz / VOICE_RATE;
        if (phase > 2.0f * VOICE_PI) phase -= 2.0f * VOICE_PI;
        // The harmonics from one sine and one cosine: sin((k+1)x) = 2 cos(x) sin(kx) - sin((k-1)x).
        const float twice = 2.0f * cosf(phase);
        float before = 0.0f, now = sinf(phase), voice = 0.0f;
        for (int k = 0; k < HARMONICS; ++k) {
            voice += gain[k] * now;
            const float next = twice * now - before;
            before = now;
            now = next;
        }
        const float white = breathNoise(&noise);
        low += 0.35f * (white - low);
        const float wave = 0.5f * voice * (1.0f - m.hiss) + (white - low) * m.hiss;
        const float loud = fmaxf(-1.0f, fminf(1.0f, wave)) * beat * swell(p, 0.16f, 0.4f) * m.level;
        pcm[start + n] = (int16_t)(loud * VOICE_PEAK);
    }
}

// Writes the call into pcm (zeroed, callSamples() long).
inline void renderCall(bool cat, Call call, int16_t* pcm, size_t samples) {
    if (cat) {
        const CatCall& c = catCall(call);
        for (int i = 0; i < c.count; ++i) renderMew(c.mews[i], pcm, samples);
    } else {
        const OwlCall& c = owlCall(call);
        for (int i = 0; i < c.count; ++i) renderHoot(c.hoots[i], pcm, samples);
    }
}

}  // namespace pet
