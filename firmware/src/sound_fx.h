#ifndef SOUND_FX_H
#define SOUND_FX_H
// Short camera-shutter "click", synthesized in firmware (no audio files).
// Played through the normal PCM path, so it respects the mic/speaker handover.
// Returns false if the speaker is busy (e.g. while speaking).
bool playCameraClick();
#endif
