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
