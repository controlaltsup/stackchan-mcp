#ifndef SOUND_FX_H
#define SOUND_FX_H
#include <stdint.h>
// Short camera-shutter "click", synthesized in firmware (no audio files).
// Played through the normal PCM path, so it respects the mic/speaker handover.
// Returns false if the speaker is busy (e.g. while speaking).
bool playCameraClick();
// Short rising "hello" chime (two soft notes, ~0.35 s) for the end of boot.
bool playHelloChime();
// Alarm: three short beeps (~0.45 s) for reminders and pomodoro.
bool playAlarmBeep();
// A soft call of the owl, the cat, the otter or the squirrel (`style`: FaceStyle), up to ~0.9 s (pet_voice.h).
namespace pet { enum class Call : uint8_t; }
bool playPetCall(uint8_t style, pet::Call call);
// A track of plain tones, for the beeps of the dances: all of it is one single
// sound (the speaker needs a whole second between two), silent in between.
// Voice, alarms and the camera cut it short (yieldToneTrack() in playback_service.h).
struct ToneNote {
    uint32_t atMs;            // from the start of the track
    uint16_t fromHz, toHz;    // different: a whistle that slides from one to the other
    uint16_t ms;
    uint8_t level;            // percent
};
static constexpr uint32_t TONE_TRACK_LEAD_MS = 150;  // silence before the track (sound_fx.cpp)
bool prepareToneTrack(const ToneNote* notes, int count);  // renders it; false: no memory or too long
bool startToneTrack();      // plays the prepared one; false (and it is gone) if the speaker is busy
void stopToneTrack();       // drops the prepared one, and ends the one playing (loop() only)
// One soft purr, out and in (~1.4 s), when the cat is stroked.
bool playCatPurr();
#endif
