#pragma once
#include <stdint.h>

// One volume for everything the robot plays: Claude's voice, the web radio,
// SD music and sounds (24-dic, single slider in /status). Saved in NVS
// ("audio"/"vol"), default SPEAKER_VOLUME.
// - M5.Speaker paths (WAV/PCM playback, SD music, sound effects) use it as
//   the speaker volume.
// - The raw I2S stream path (UDP/TCP voice and radio from the PC) scales its
//   samples by audioStreamGainQ8(): unity at SPEAKER_VOLUME, quieter below,
//   never louder (it would clip).
static constexpr uint8_t AUDIO_VOLUME_MIN = 13;  // ~5 %: never fully silent

void initAudioVolume();          // setup(), before the first sound
uint8_t getAudioVolume();        // 13..255
int getAudioVolumePct();         // 5..100
// Clamps to AUDIO_VOLUME_MIN..255, applies it to M5.Speaker and saves it
// (only when it changed). HTTP handlers (loop task) and the ESP-SR
// voice orders call it; NVS and Speaker.setVolume are fine from any task.
void setAudioVolume(int volume);
int32_t audioStreamGainQ8();     // 0..256, 256 = unchanged
