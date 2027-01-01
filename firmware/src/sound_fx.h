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
// One soft purr, out and in (~1.4 s), when the cat is stroked.
bool playCatPurr();
#endif
