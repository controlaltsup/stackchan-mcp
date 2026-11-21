#include "sound_fx.h"
#include <Arduino.h>
#include <math.h>
#include "playback_service.h"

static constexpr uint32_t FX_SAMPLE_RATE = 24000;  // same as the PCM stream path
static constexpr uint32_t FX_LENGTH_MS = 90;

bool playCameraClick() {
    const size_t samples = FX_SAMPLE_RATE * FX_LENGTH_MS / 1000;
    int16_t* pcm = static_cast<int16_t*>(malloc(samples * sizeof(int16_t)));
    if (!pcm) return false;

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

    const PcmPlaybackResult r = startPcmPlayback(reinterpret_cast<uint8_t*>(pcm),
                                                 samples * sizeof(int16_t),
                                                 String("camera-click-") + String(millis()), true);
    if (r == PCM_PLAYBACK_OK || r == PCM_PLAYBACK_QUEUED || r == PCM_PLAYBACK_SPEAKER_FAILED) {
        return r != PCM_PLAYBACK_SPEAKER_FAILED;  // buffer now owned by playback
    }
    free(pcm);
    return false;
}
