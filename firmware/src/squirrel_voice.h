// The voice of the squirrel (31-dic): the "kuk kuk" barks, the chatter and the
// long "quaa" of a squirrel, made on the robot, no audio files. The calls are our
// own; each cry is drawn by renderMew (pet_voice.h), with the same loudness limit
// as the owl and the cat. No Arduino here: the same code makes the samples on the PC.
#pragma once

#include "pet_voice.h"

namespace pet {

struct SquirrelCall {
    Mew cries[7];
    uint8_t count;
};
inline const SquirrelCall& squirrelCall(Call call) {
    // {at, ms, pitch, mouth, level, wobble, wobbleHz, flutter, flutterHz, hiss}
    static const SquirrelCall CALLS[(int)Call::COUNT] = {
        /* hello: kuk, kuk, kuk-ii */
        {{{0, 70, {1000, 1350, 850}, {0.4f, 1.0f, 0.3f}, 1.04f, 0, 0, 0, 0, 0.14f},
          {130, 70, {1050, 1400, 900}, {0.4f, 1.0f, 0.3f}, 1.1f, 0, 0, 0, 0, 0.14f},
          {270, 190, {1100, 1700, 1350}, {0.4f, 1.0f, 0.4f}, 1.17f, 0.015f, 20, 0, 0, 0.08f}}, 3},
        /* playful: a quick climbing chatter */
        {{{0, 55, {1100, 1400, 1100}, {0.3f, 0.9f, 0.3f}, 0.98f, 0, 0, 0, 0, 0.12f},
          {80, 55, {1200, 1500, 1200}, {0.3f, 0.9f, 0.3f}, 1.04f, 0, 0, 0, 0, 0.12f},
          {160, 55, {1300, 1620, 1300}, {0.3f, 0.9f, 0.3f}, 1.04f, 0, 0, 0, 0, 0.12f},
          {240, 55, {1400, 1750, 1400}, {0.3f, 0.9f, 0.3f}, 1.1f, 0, 0, 0, 0, 0.12f},
          {320, 55, {1500, 1880, 1500}, {0.3f, 0.9f, 0.3f}, 1.1f, 0, 0, 0, 0, 0.12f},
          {420, 240, {1600, 2100, 1500}, {0.4f, 1.0f, 0.3f}, 1.17f, 0.03f, 24, 0.4f, 24, 0.06f}}, 6},
        /* curious: two small kuks and a question */
        {{{0, 60, {900, 1100, 900}, {0.2f, 0.7f, 0.2f}, 0.91f, 0, 0, 0, 0, 0.14f},
          {130, 60, {900, 1100, 900}, {0.2f, 0.7f, 0.2f}, 0.91f, 0, 0, 0, 0, 0.14f},
          {290, 240, {1000, 1250, 1900}, {0.2f, 0.7f, 0.9f}, 1.1f, 0, 0, 0, 0, 0.06f}}, 3},
        /* angry: the alarm, hard kuks and a rough quaa */
        {{{0, 60, {1300, 1500, 800}, {0.8f, 1.0f, 0.5f}, 1.3f, 0, 0, 0, 0, 0.35f},
          {100, 60, {1300, 1500, 800}, {0.8f, 1.0f, 0.5f}, 1.3f, 0, 0, 0, 0, 0.35f},
          {200, 60, {1300, 1500, 800}, {0.8f, 1.0f, 0.5f}, 1.3f, 0, 0, 0, 0, 0.35f},
          {300, 60, {1300, 1500, 800}, {0.8f, 1.0f, 0.5f}, 1.3f, 0, 0, 0, 0, 0.35f},
          {420, 460, {1250, 1450, 800}, {0.7f, 1.0f, 0.5f}, 1.3f, 0.03f, 37, 0.45f, 45, 0.28f}}, 5},
        /* grumpy: teeth chattering, low */
        {{{0, 620, {560, 640, 460}, {0.2f, 0.5f, 0.1f}, 1.3f, 0.02f, 9, 0.95f, 21, 0.22f}}, 1},
        /* dizzy: a quaa that sways and falls */
        {{{0, 880, {1500, 1300, 700}, {0.4f, 0.9f, 0.2f}, 1.1f, 0.11f, 5, 0.25f, 10, 0.06f}}, 1},
        /* love: soft muk-muk-muk, as the kits do */
        {{{0, 110, {480, 600, 460}, {0, 0.35f, 0}, 1.1f, 0, 0, 0, 0, 0.1f},
          {160, 110, {500, 620, 480}, {0, 0.35f, 0}, 1.1f, 0, 0, 0, 0, 0.1f},
          {320, 110, {520, 650, 500}, {0, 0.35f, 0}, 1.17f, 0, 0, 0, 0, 0.1f},
          {500, 320, {560, 760, 540}, {0, 0.45f, 0}, 1.17f, 0.015f, 8, 0.3f, 16, 0.06f}}, 4},
    };
    return CALLS[(int)call < (int)Call::COUNT ? (int)call : 0];
}

inline size_t squirrelCallSamples(Call call) {
    const SquirrelCall& c = squirrelCall(call);
    int end = 0;
    for (int i = 0; i < c.count; ++i) {
        if (c.cries[i].atMs + c.cries[i].ms > end) end = c.cries[i].atMs + c.cries[i].ms;
    }
    return voiceSamples(end + 20);
}

// Writes the call into pcm (zeroed, squirrelCallSamples() long).
inline void renderSquirrelCall(Call call, int16_t* pcm, size_t samples) {
    const SquirrelCall& c = squirrelCall(call);
    for (int i = 0; i < c.count; ++i) renderMew(c.cries[i], pcm, samples);
}

}  // namespace pet
