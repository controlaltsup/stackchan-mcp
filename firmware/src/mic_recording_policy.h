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

// Has the person started talking? (26-dic) It used to take 4 loud frames in a row
// (0.1 s each): one soft syllable started the count again, and an order said
// without touching the head was often never recorded. Now 3 of the last 6 in a
// quiet room, 4 of 6 in a noisy one (dishes, TV).
class SpeechStartDetector {
public:
    void reset() { recent_ = 0; needed_ = 4; }

    // roomRms: usual level of the room, 0 = not known yet.
    void addFrame(float rms, float roomRms, float maxRms) {
        const float level = threshold(roomRms, maxRms);
        needed_ = level < maxRms ? 3 : 4;
        recent_ = ((recent_ << 1) | (rms > level ? 1 : 0)) & 0x3F;
    }

    // Lower than maxRms (the old fixed level) only in a quiet room.
    static float threshold(float roomRms, float maxRms) {
        if (roomRms <= 0.0f) return maxRms;
        const float level = roomRms * 4.0f > MIN_RMS ? roomRms * 4.0f : MIN_RMS;
        return level < maxRms ? level : maxRms;
    }

    bool maybe() const { return recent_ != 0; }

    // Someone seems to be talking right now (not a knock half a second ago).
    bool talking() const { return recent_ & 1; }

    bool started() const {
        int loud = 0;
        for (uint8_t bits = recent_; bits; bits >>= 1) loud += bits & 1;
        return loud >= needed_;
    }

private:
    static constexpr float MIN_RMS = 0.0065f;
    uint8_t recent_ = 0;  // last 6 frames, 1 = loud
    uint8_t needed_ = 4;
};

inline bool canReplaceWithTouch(MicState state, RecordingSource source) {
    return state == MIC_IDLE || state == MIC_TRIGGERING ||
           (state == MIC_RECORDING && source == RecordingSource::VOICE);
}
