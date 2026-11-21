#pragma once
#include <Arduino.h>

// MP3 player for files on the SD card (root and /music). Only built with
// STACKCHAN_SR_ENABLED.
//
// Decodes with libhelix (bundled with arduino-esp32 3.x, no legacy I2S),
// downmixes to mono, resamples to 24 kHz and queues 0.5 s chunks gaplessly
// into M5.Speaker on its own channel, streaming from SD (never the whole
// file in RAM). While music plays the microphone is off, so voice commands
// cannot be heard: stop it with a tap on the head sensor or over HTTP.
// Any voice playback from Claude (PCM/WAV/stream) stops the music first.
// True while SD music still owns the speaker (always false in the normal
// build). Used in the voice/camera busy checks after musicYieldSpeaker().
#if STACKCHAN_SR_ENABLED
#define SR_MUSIC_BUSY() isMusicPlaying()
#else
#define SR_MUSIC_BUSY() false
#endif

#if STACKCHAN_SR_ENABLED
struct MusicStatus {
    bool playing = false;
    String path;
    int index = -1;
    int count = 0;
    uint8_t volume = 0;
};

// path empty: play all .mp3 files (root, then /music) in order.
bool musicPlay(const String& path = String());
bool musicNext();
void musicStop();  // loop() task only
// From any task: stop the music before using the speaker. On the loop task
// it stops right away; from another task it asks loop() and waits up to
// waitMs. True when the music is off.
bool musicYieldSpeaker(uint32_t waitMs = 500);
void musicVolumeStep(int dir);  // +1 louder, -1 quieter
bool isMusicPlaying();
MusicStatus getMusicStatus();
// Call from loop().
void updateMusic();
#endif
