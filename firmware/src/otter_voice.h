// The voice of the otter (31-dic): squeaks, whistles and chuckles made on the
// robot, no audio files. The calls are our own; each cry is drawn by renderMew
// (pet_voice.h), with the same loudness limit as the owl and the cat.
// No Arduino here: the same code makes the samples on the PC.
#pragma once

#include "pet_voice.h"

namespace pet {

struct OtterCall {
    Mew cries[5];
    uint8_t count;
};
inline const OtterCall& otterCall(Call call) {
    // {at, ms, pitch, mouth, level, wobble, wobbleHz, flutter, flutterHz, hiss}
    static const OtterCall CALLS[(int)Call::COUNT] = {
        /* hello: two rising squeaks */
        {{{0, 150, {1050, 1500, 1350}, {0.2f, 0.9f, 0.5f}, 0.65f, 0, 0, 0, 0, 0.03f},
          {210, 280, {1200, 1950, 1450}, {0.2f, 1.0f, 0.3f}, 0.8f, 0.012f, 14, 0, 0, 0.03f}}, 2},
        /* playful: a run of chirps */
        {{{0, 90, {1100, 1500, 1300}, {0.2f, 0.8f, 0.4f}, 0.6f, 0, 0, 0, 0, 0.03f},
          {120, 90, {1250, 1700, 1450}, {0.2f, 0.8f, 0.4f}, 0.65f, 0, 0, 0, 0, 0.03f},
          {240, 90, {1400, 1900, 1600}, {0.2f, 0.8f, 0.4f}, 0.7f, 0, 0, 0, 0, 0.03f},
          {380, 260, {1500, 2200, 1700}, {0.3f, 1.0f, 0.4f}, 0.75f, 0.03f, 18, 0, 0, 0.03f}}, 4},
        /* curious: one question */
        {{{0, 130, {1000, 1080, 1050}, {0.1f, 0.4f, 0.2f}, 0.55f, 0, 0, 0, 0, 0.04f},
          {190, 300, {1050, 1250, 2000}, {0.1f, 0.6f, 0.9f}, 0.7f, 0, 0, 0, 0, 0.03f}}, 2},
        /* angry: a huff and a rough scream */
        {{{0, 170, {500, 500, 500}, {1, 1, 1}, 0.8f, 0, 0, 0, 0, 0.9f},
          {210, 480, {1150, 1500, 1000}, {0.7f, 1.0f, 0.6f}, 0.9f, 0.04f, 33, 0.55f, 41, 0.22f}}, 2},
        /* grumpy: a low chatter */
        {{{0, 640, {520, 620, 430}, {0.2f, 0.7f, 0.1f}, 0.95f, 0.03f, 11, 0.85f, 15, 0.12f}}, 1},
        /* dizzy: a whistle that sways down */
        {{{0, 900, {1700, 1450, 900}, {0.3f, 0.7f, 0.1f}, 0.7f, 0.1f, 6, 0, 0, 0.03f}}, 1},
        /* love: soft chuckles */
        {{{0, 130, {640, 760, 660}, {0.1f, 0.5f, 0.1f}, 0.7f, 0, 0, 0, 0, 0.1f},
          {170, 130, {680, 800, 690}, {0.1f, 0.5f, 0.1f}, 0.75f, 0, 0, 0, 0, 0.1f},
          {340, 130, {700, 830, 700}, {0.1f, 0.5f, 0.1f}, 0.75f, 0, 0, 0, 0, 0.1f},
          {520, 420, {760, 980, 700}, {0.1f, 0.6f, 0.1f}, 0.75f, 0.02f, 9, 0.35f, 19, 0.06f}}, 4},
    };
    return CALLS[(int)call < (int)Call::COUNT ? (int)call : 0];
}

inline size_t otterCallSamples(Call call) {
    const OtterCall& c = otterCall(call);
    int end = 0;
    for (int i = 0; i < c.count; ++i) {
        if (c.cries[i].atMs + c.cries[i].ms > end) end = c.cries[i].atMs + c.cries[i].ms;
    }
    return voiceSamples(end + 20);
}

// Writes the call into pcm (zeroed, otterCallSamples() long).
inline void renderOtterCall(Call call, int16_t* pcm, size_t samples) {
    const OtterCall& c = otterCall(call);
    for (int i = 0; i < c.count; ++i) renderMew(c.cries[i], pcm, samples);
}

}  // namespace pet
