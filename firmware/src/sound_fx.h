#ifndef SOUND_FX_H
#define SOUND_FX_H
// Short camera-shutter "click", synthesized in firmware (no audio files).
// Played through the normal PCM path, so it respects the mic/speaker handover.
// Returns false if the speaker is busy (e.g. while speaking).
bool playCameraClick();
// Short rising "hello" chime (two soft notes, ~0.35 s) for the end of boot.
bool playHelloChime();
// Alarm: three short beeps (~0.45 s) for reminders and pomodoro.
bool playAlarmBeep();
// Two soft low hoots (~0.65 s) when the owl is stroked.
bool playOwlHoot();
// One soft purr, out and in (~1.4 s), when the cat is stroked.
bool playCatPurr();
#endif
