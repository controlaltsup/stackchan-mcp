#pragma once

#include "recording_store.h"

enum MicState {
    MIC_IDLE = 0,
    MIC_TRIGGERING,
    MIC_RECORDING,
    MIC_SENDING
};

// When has the person stopped talking? (25-dic) A fixed level never came in a
// room with some noise, so recordings ran to their 8 s limit. The level now
// follows the room (before the recording) and the voice (loudest frames of it).
class SpeechEndDetector {
public:
    // roomRms: usual level just before the recording, 0 = not known (the mic was
    // just switched on): then the quietest frame of the recording is used.
    void begin(float roomRms) {
        roomRms_ = roomRms;
        quietest_ = 1.0f;
        for (float& v : top_) v = 0.0f;
        loudFrames_ = 0;
        quiet_ = false;
        quietSinceMs_ = 0;
    }

    void addFrame(float rms, uint32_t nowMs, float minRms) {
        // Third loudest frame, so a knock or the finger itself does not count.
        if (rms > top_[0]) {
            top_[2] = top_[1]; top_[1] = top_[0]; top_[0] = rms;
        } else if (rms > top_[1]) {
            top_[2] = top_[1]; top_[1] = rms;
        } else if (rms > top_[2]) {
            top_[2] = rms;
        }
        if (rms > 0.0001f && rms < quietest_) quietest_ = rms;
        if (rms < threshold(minRms)) {
            loudFrames_ = 0;
            if (!quiet_) {
                quiet_ = true;
                quietSinceMs_ = nowMs;
            }
        } else if (++loudFrames_ >= 2) {
            quiet_ = false;  // a single loud frame is a knock, not talk
        }
    }

    // Quiet below this. Never under minRms (the old fixed level), and never
    // over 40 % of the voice, or soft syllables would end the recording.
    float threshold(float minRms) const {
        const float voice = top_[2];
        float level = (roomRms_ > 0.0f ? roomRms_ : quietest_) * 1.7f;
        if (level < voice * 0.12f) level = voice * 0.12f;
        if (level > voice * 0.4f) level = voice * 0.4f;
        return level > minRms ? level : minRms;
    }

    // Not on a loud frame: it may be the first of the next word.
    bool ended(uint32_t nowMs, uint32_t holdMs) const {
        return quiet_ && loudFrames_ == 0 && nowMs - quietSinceMs_ >= holdMs;
    }

private:
    float roomRms_ = 0.0f;
    float quietest_ = 1.0f;
    float top_[3] = {0.0f, 0.0f, 0.0f};
    uint8_t loudFrames_ = 0;
    bool quiet_ = false;
    uint32_t quietSinceMs_ = 0;
};

inline bool canReplaceWithTouch(MicState state, RecordingSource source) {
    return state == MIC_IDLE || state == MIC_TRIGGERING ||
           (state == MIC_RECORDING && source == RecordingSource::VOICE);
}
