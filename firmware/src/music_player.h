#pragma once
#include <Arduino.h>

// MP3/WAV player for files on the SD card (root and /music), in both
// firmwares.
//
// Decodes with libhelix (bundled with arduino-esp32 3.x; the normal build
// pulls pschatzmann/arduino-libhelix pinned in platformio.ini),
// downmixes to mono, resamples to 24 kHz and queues 0.5 s chunks gaplessly
// into M5.Speaker on its own channel, streaming from SD (never the whole
// file in RAM). While music plays the microphone is off, so voice commands
// (and the normal build's sound-triggered recordings) cannot be heard: stop it
// with a tap on the head sensor or over HTTP. Any voice playback from Claude
// (PCM/WAV/stream) stops the music first.
struct MusicStatus {
    bool playing = false;
    String path;
    int index = -1;
    int count = 0;
    uint8_t volume = 0;
};

// path empty: play all .mp3 files (root, then /music) in order. A folder
// path plays the .mp3 files of that folder; a file path plays one .mp3.
bool musicPlay(const String& path = String());
// Plays one .wav file (PCM 16-bit, mono or stereo, 8..48 kHz, at most
// WAV_MAX_BYTES) through the PCM voice path, resampled to 24 kHz mono.
// Stops the music first. loop() task only. False with a reason in err.
static constexpr size_t WAV_MAX_BYTES = 2 * 1024 * 1024;
bool sdPlayWav(const String& path, String& err);
bool musicNext();
void musicStop();  // loop() task only
// From any task: stop the music before using the speaker. On the loop task
// it stops right away; from another task it asks loop() and waits up to
// waitMs. True when the music is off.
bool musicYieldSpeaker(uint32_t waitMs = 500);
void musicVolumeStep(int dir);  // +1 louder, -1 quieter
void musicSetVolume(uint8_t volume);  // 0..255: sets the single volume (audio_volume.h)
bool isMusicPlaying();
MusicStatus getMusicStatus();
// Call from loop().
void updateMusic();
