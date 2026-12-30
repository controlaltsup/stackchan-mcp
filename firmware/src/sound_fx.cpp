#include "sound_fx.h"
#include <Arduino.h>
#include <math.h>
#include "playback_service.h"

static constexpr uint32_t FX_SAMPLE_RATE = 24000;  // same as the PCM stream path
static constexpr uint32_t FX_LENGTH_MS = 90;
// Silence in front of every effect: the amplifier pops/crackles if the sound
// starts right as the speaker powers up (19-dic: boot "pi, pi" crackled; the
// PC already pads its voice lines the same way).
static constexpr size_t FX_LEAD_SAMPLES = FX_SAMPLE_RATE * 150 / 1000;

// calloc so the lead is zero; effects write after it.
static int16_t* allocFx(size_t samples) {
    return static_cast<int16_t*>(calloc(FX_LEAD_SAMPLES + samples, sizeof(int16_t)));
}

static bool playPcmBuffer(int16_t* pcm, size_t samples, const char* tag) {
    // pcm comes from allocFx(): FX_LEAD_SAMPLES of silence, then `samples`.
    const PcmPlaybackResult r = startPcmPlayback(reinterpret_cast<uint8_t*>(pcm),
                                                 (FX_LEAD_SAMPLES + samples) * sizeof(int16_t),
                                                 String(tag) + String(millis()), true);
    if (r == PCM_PLAYBACK_OK || r == PCM_PLAYBACK_QUEUED || r == PCM_PLAYBACK_SPEAKER_FAILED) {
        return r != PCM_PLAYBACK_SPEAKER_FAILED;  // buffer now owned by playback
    }
    free(pcm);
    return false;
}

bool playHelloChime() {
    // Two sine notes (E5 then A5) with soft attack and decay.
    static constexpr float NOTE_HZ[2] = {659.25f, 880.0f};
    static constexpr uint32_t NOTE_MS = 170;
    const size_t perNote = FX_SAMPLE_RATE * NOTE_MS / 1000;
    const size_t samples = perNote * 2;
    int16_t* buf = allocFx(samples);
    if (!buf) return false;
    int16_t* pcm = buf + FX_LEAD_SAMPLES;
    for (size_t i = 0; i < samples; ++i) {
        const size_t n = i / perNote;
        const size_t k = i % perNote;
        const float t = (float)k / FX_SAMPLE_RATE;
        const float attack = k < 240 ? (float)k / 240.0f : 1.0f;    // 10 ms
        const float decay = expf(-t / 0.09f);
        const float v = sinf(2.0f * (float)M_PI * NOTE_HZ[n] * t) * attack * decay * 9000.0f;
        pcm[i] = (int16_t)v;
    }
    return playPcmBuffer(buf, samples, "hello-chime-");
}

// The "love" call of Owly-Bot (github.com/vilaksh01/Owly-Bot,
// firmware/src/hal/owl_voice.cpp, (c) 2026 Sumit (vilaksh01), Apache-2.0; licence in
// firmware/licenses/Owly-Bot-LICENSE.txt), made here at our sample rate and softer.
bool playOwlHoot() {
    struct Hoot { uint16_t atMs, ms; float from, to, level; };
    static constexpr Hoot HOOTS[2] = {{0, 200, 640.0f, 660.0f, 0.9f}, {280, 360, 660.0f, 620.0f, 1.0f}};
    static constexpr uint32_t TOTAL_MS = 660;
    static constexpr float PEAK = 4500.0f;  // half of the hello chime
    const size_t samples = FX_SAMPLE_RATE * TOTAL_MS / 1000;
    int16_t* buf = allocFx(samples);
    if (!buf) return false;
    int16_t* pcm = buf + FX_LEAD_SAMPLES;
    uint32_t noise = 0x1234;
    for (const Hoot& hoot : HOOTS) {
        const size_t start = FX_SAMPLE_RATE * hoot.atMs / 1000;
        const size_t length = FX_SAMPLE_RATE * hoot.ms / 1000;
        float phase = 0.0f, breath = 0.0f;
        for (size_t n = 0; n < length && start + n < samples; ++n) {
            const float p = (float)n / length, t = (float)n / FX_SAMPLE_RATE;
            const float hz = (hoot.from + (hoot.to - hoot.from) * p) * (1.0f + 0.008f * sinf(2.0f * (float)M_PI * 7.0f * t));
            phase += 2.0f * (float)M_PI * hz / FX_SAMPLE_RATE;
            // Swells in and dies away, like breath through a hollow.
            float env = fminf(1.0f, p / 0.18f) * fminf(1.0f, (1.0f - p) / 0.45f);
            env *= env * (3.0f - 2.0f * env);
            noise = noise * 1103515245u + 12345u;
            breath += 0.12f * ((int)(noise >> 16 & 255) / 128.0f - 1.0f - breath);
            const float wave = sinf(phase) + 0.2f * sinf(2.0f * phase) + 0.05f * sinf(3.0f * phase) + 0.16f * breath;
            pcm[start + n] = (int16_t)(wave / 1.4f * env * hoot.level * PEAK);
        }
    }
    return playPcmBuffer(buf, samples, "owl-hoot-");
}

// A purr is a train of small thumps, about 26 a second, out and in with the
// breath. The robot's speaker gives nothing under some 200 Hz, so each thump is
// a short rumble that it can play.
bool playCatPurr() {
    struct Breath { uint16_t atMs, ms; float thumps, hz, level; };
    static constexpr Breath BREATHS[2] = {{0, 760, 25.0f, 270.0f, 1.0f}, {800, 600, 28.0f, 330.0f, 0.7f}};
    static constexpr uint32_t TOTAL_MS = 1400;
    static constexpr float PEAK = 4500.0f;  // like the hoot
    const size_t samples = FX_SAMPLE_RATE * TOTAL_MS / 1000;
    int16_t* buf = allocFx(samples);
    if (!buf) return false;
    int16_t* pcm = buf + FX_LEAD_SAMPLES;
    uint32_t noise = 0x4321;
    float rumble = 0.0f;
    for (const Breath& b : BREATHS) {
        const size_t start = FX_SAMPLE_RATE * b.atMs / 1000;
        const size_t length = FX_SAMPLE_RATE * b.ms / 1000;
        const float fade = expf(-1.0f / (0.011f * FX_SAMPLE_RATE));  // of each thump
        float beat = 0.0f, thump = 0.0f, rise = 0.0f, phase = 0.0f;
        for (size_t n = 0; n < length && start + n < samples; ++n) {
            const float p = (float)n / length;
            float env = fminf(1.0f, p / 0.25f) * fminf(1.0f, (1.0f - p) / 0.35f);
            env *= env * (3.0f - 2.0f * env);
            beat += b.thumps / FX_SAMPLE_RATE;
            if (n == 0 || beat >= 1.0f) {
                beat -= n ? 1.0f : 0.0f;
                noise = noise * 1103515245u + 12345u;
                thump = 0.8f + 0.2f * (noise >> 16 & 255) / 255.0f;  // no two alike
            }
            thump *= fade;
            rise += 0.02f * (thump - rise);  // no click at the start of a thump
            phase += b.hz / FX_SAMPLE_RATE;
            if (phase >= 1.0f) phase -= 1.0f;
            noise = noise * 1103515245u + 12345u;
            rumble += 0.10f * ((int)(noise >> 16 & 255) / 128.0f - 1.0f - rumble);
            const float wave = 0.65f * sinf(2.0f * (float)M_PI * phase) + 1.6f * rumble;
            pcm[start + n] = (int16_t)(fmaxf(-1.0f, fminf(1.0f, wave * rise * 1.3f)) * env * b.level * PEAK);
        }
    }
    return playPcmBuffer(buf, samples, "cat-purr-");
}

bool playAlarmBeep() {
    static constexpr uint32_t BEEP_MS = 90, GAP_MS = 60;
    const size_t beep = FX_SAMPLE_RATE * BEEP_MS / 1000;
    const size_t period = FX_SAMPLE_RATE * (BEEP_MS + GAP_MS) / 1000;
    const size_t samples = period * 3;
    int16_t* buf = allocFx(samples);
    if (!buf) return false;
    int16_t* pcm = buf + FX_LEAD_SAMPLES;
    for (size_t i = 0; i < samples; ++i) {
        const size_t k = i % period;
        float v = 0.0f;
        if (k < beep) {
            const float t = (float)k / FX_SAMPLE_RATE;
            const float env = k < 120 ? (float)k / 120.0f : (k > beep - 120 ? (float)(beep - k) / 120.0f : 1.0f);
            v = sinf(2.0f * (float)M_PI * 1046.5f * t) * env * 9000.0f;
        }
        pcm[i] = (int16_t)v;
    }
    return playPcmBuffer(buf, samples, "alarm-beep-");
}

bool playCameraClick() {
    const size_t samples = FX_SAMPLE_RATE * FX_LENGTH_MS / 1000;
    int16_t* buf = allocFx(samples);
    if (!buf) return false;
    int16_t* pcm = buf + FX_LEAD_SAMPLES;

    // Two quick decaying noise bursts (shutter open + close).
    uint32_t rng = 0x12345678u;
    const size_t secondStart = FX_SAMPLE_RATE * 45 / 1000;
    for (size_t i = 0; i < samples; ++i) {
        rng = rng * 1664525u + 1013904223u;
        const float noise = ((int32_t)(rng >> 16) - 32768) / 32768.0f;
        const size_t t1 = i;
        const float env1 = expf(-(float)t1 / (FX_SAMPLE_RATE * 0.004f));
        float env2 = 0.0f;
        if (i >= secondStart) {
            env2 = 0.7f * expf(-(float)(i - secondStart) / (FX_SAMPLE_RATE * 0.005f));
        }
        float v = noise * (env1 + env2) * 14000.0f;
        if (v > 32767.0f) v = 32767.0f;
        if (v < -32768.0f) v = -32768.0f;
        pcm[i] = (int16_t)v;
    }

    return playPcmBuffer(buf, samples, "camera-click-");
}
