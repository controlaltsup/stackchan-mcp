#include "audio_volume.h"
#include <M5Unified.h>
#include <Preferences.h>
#include "config_loader.h"

static volatile uint8_t s_volume = SPEAKER_VOLUME;

static uint8_t clampVolume(int v) {
    if (v < AUDIO_VOLUME_MIN) v = AUDIO_VOLUME_MIN;
    if (v > 255) v = 255;
    return (uint8_t)v;
}

void initAudioVolume() {
    Preferences prefs;
    if (prefs.begin("audio", true)) {
        s_volume = clampVolume(prefs.getUChar("vol", SPEAKER_VOLUME));
        prefs.end();
    }
    Serial.printf("[AUDIO] Volume %u (%d %%)\n", (unsigned)s_volume, getAudioVolumePct());
}

uint8_t getAudioVolume() {
    return s_volume;
}

int getAudioVolumePct() {
    return ((int)s_volume * 100 + 127) / 255;
}

void setAudioVolume(int volume) {
    const uint8_t v = clampVolume(volume);
    M5.Speaker.setVolume(v);
    if (v == s_volume) return;
    s_volume = v;
    Preferences prefs;
    if (prefs.begin("audio", false)) {
        prefs.putUChar("vol", v);
        prefs.end();
    }
}

int32_t audioStreamGainQ8() {
    const int32_t g = ((int32_t)s_volume * 256 + SPEAKER_VOLUME / 2) / SPEAKER_VOLUME;
    return g > 256 ? 256 : g;
}
