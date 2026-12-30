// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Sumit (vilaksh01)
//
// Finds the beat of the music in the room in microphone samples (30-dic).
// The two bands and the "how much louder than just before" number per 16 ms come
// from Owly-Bot (github.com/vilaksh01/Owly-Bot, firmware/src/core/beat.cpp;
// licence in firmware/licenses/Owly-Bot-LICENSE.txt).
// Changes from the original: here the sound arrives in blocks of 100 ms and late,
// so single beats would light up late. Instead the last seconds of that number are
// compared with themselves to find a tempo that repeats (a voice has none), and
// the lights follow the beats that are about to come. Only that number per 16 ms
// is kept: the sound cannot be recovered from it.
// No Arduino here: tested on the PC.
#pragma once

#include <math.h>
#include <stddef.h>
#include <stdint.h>

class BeatFollower {
public:
    static constexpr int RATE = 16000;
    static constexpr int FRAME = 256;       // 16 ms
    static constexpr int HISTORY = 384;     // 6.1 s
    static constexpr int MIN_LAG = 20;      // 320 ms, 188 beats a minute
    static constexpr int MAX_LAG = 62;      // 992 ms, 60 beats a minute
    static constexpr float FRAME_MS = 1000.0f * FRAME / RATE;

    void reset() { *this = BeatFollower(); }

    // `endMs`: when the last of these samples sounded.
    void feed(const int16_t* pcm, size_t count, uint32_t endMs) {
        for (size_t i = 0; i < count; ++i) {
            const float x = pcm[i];
            dc_ += (x - dc_) * 0.004f;  // the microphone's offset
            const float v = x - dc_;
            low_ += (v - low_) * 0.1f;  // below about 270 Hz: drums and bass
            const float high = v - low_;
            eLow_ += low_ * low_;
            eHigh_ += high * high;
            if (++fill_ == FRAME) frame();
        }
        lastMs_ = endMs - (uint32_t)(fill_ * 1000 / RATE);
        if (sinceLook_ >= 62) {  // once a second
            sinceLook_ = 0;
            look();
        }
    }

    // True while there is a tempo that keeps repeating.
    bool locked() const { return locked_; }
    float bpm() const { return locked_ ? 60000.0f / (lag_ * FRAME_MS) : 0; }
    float strength() const { return strength_; }

    // 1 at a beat, falling to 0 before the next one.
    float pulse(uint32_t now) const {
        if (!locked_) return 0;
        const float every = lag_ * FRAME_MS;
        float age = fmodf((float)(int32_t)(now - beatMs_), every);
        if (age < 0) age += every;
        return expf(-age / 140.0f);
    }

private:
    void frame() {
        const float low = sqrtf(eLow_ / FRAME), high = sqrtf(eHigh_ / FRAME);
        fill_ = 0;
        eLow_ = eHigh_ = 0;
        level_ += (low + high - level_) * 0.03f;
        const float up = (low > prevLow_ ? low - prevLow_ : 0) + 0.5f * (high > prevHigh_ ? high - prevHigh_ : 0);
        prevLow_ = low;
        prevHigh_ = high;
        // Relative to the level, so the volume does not matter; one bang does not rule.
        const float n = level_ < QUIET ? 0 : up / (level_ + 20);
        novelty_[next_] = n > 1.5f ? 1.5f : n;
        next_ = (next_ + 1) % HISTORY;
        if (count_ < HISTORY) ++count_;
        ++sinceLook_;
    }

    float at(int i) const { return line_[i]; }  // 0: the oldest

    void look() {
        if (count_ < HISTORY) return;
        for (int i = 0; i < HISTORY; ++i) line_[i] = novelty_[(next_ + i) % HISTORY];
        float mean = 0;
        for (float n : novelty_) mean += n;
        mean /= HISTORY;
        float same = 0;
        for (float n : novelty_) same += (n - mean) * (n - mean);
        float best = 0;
        int bestLag = 0;
        float r[MAX_LAG + 2] = {};
        if (level_ >= QUIET && same > 0.01f) {
            for (int lag = MIN_LAG - 1; lag <= MAX_LAG + 1; ++lag) {
                // The next beat and the one after it must both fit. Of the tempos
                // that fit (one, one and a half, two beats), the ones near 120 a
                // minute are what a foot would follow.
                float two = match(2 * lag, mean);
                for (int near = 2 * lag - 1; near <= 2 * lag + 1; near += 2) {
                    const float m = match(near, mean);
                    if (m > two) two = m;
                }
                const float far = log2f(lag / 31.0f);
                r[lag] = 0.5f * (match(lag, mean) + two) / same * expf(-0.9f * far * far);
            }
            for (int lag = MIN_LAG; lag <= MAX_LAG; ++lag) {
                if (r[lag] > best && r[lag] >= r[lag - 1] && r[lag] >= r[lag + 1]) {
                    best = r[lag];
                    bestLag = lag;
                }
            }
        }
        strength_ = best;
        // The music may be over while most of what is kept is still music.
        float lately = 0;
        for (int i = HISTORY - 125; i < HISTORY; ++i) lately += line_[i];
        const bool over = lately / 125 < 0.3f * mean;
        const bool good = !over && bestLag && best >= (locked_ ? HOLD : NEEDED);
        if (!good) {
            steady_ = 0;
            if (locked_ && ++missed_ >= (over ? 2 : 3)) locked_ = false;
            return;
        }
        // Half, double or 3/2 of the tempo is the same music.
        const bool same_tempo = lastLag_ && related(bestLag, lastLag_);
        steady_ = same_tempo ? steady_ + 1 : 1;
        lastLag_ = bestLag;
        if (steady_ < STEADY && !locked_) return;
        if (locked_ && !same_tempo) {  // another song
            if (++missed_ >= 3) locked_ = false;
            return;
        }
        missed_ = 0;
        locked_ = true;
        // Between two frames: the top of the curve through the three points.
        const float a = r[bestLag - 1], b = r[bestLag], c = r[bestLag + 1];
        const float bend = a - 2 * b + c;
        lag_ = bestLag + (bend < -1e-6f ? 0.5f * (a - c) / bend : 0);
        // Where in that time the beats fall, over the last 4 s.
        float bins[MAX_LAG + 2] = {};
        const int n = (int)(lag_ + 0.5f);
        for (int i = HISTORY - 256; i < HISTORY; ++i) {
            const float back = fmodf((float)(HISTORY - 1 - i), lag_);
            bins[(int)back % (n ? n : 1)] += at(i);
        }
        int top = 0;
        float most = -1;
        for (int i = 0; i < n; ++i) {
            const float v = bins[i] + 0.5f * (bins[(i + 1) % n] + bins[(i + n - 1) % n]);
            if (v > most) {
                most = v;
                top = i;
            }
        }
        beatMs_ = lastMs_ - (uint32_t)((top + 0.5f) * FRAME_MS);
    }

    float match(int lag, float mean) const {
        float sum = 0;
        for (int i = lag; i < HISTORY; ++i) sum += (at(i) - mean) * (at(i - lag) - mean);
        return sum * HISTORY / (HISTORY - lag);
    }

    static bool related(int a, int b) {
        static const float RATIO[] = {1.0f, 2.0f, 0.5f, 1.5f, 0.6667f};
        for (float k : RATIO) {
            if (fabsf(a - b * k) <= 1.0f + 0.02f * a) return true;
        }
        return false;
    }

    static constexpr float QUIET = 45;     // of 32768: room noise only, nothing to follow
    static constexpr float NEEDED = 0.27f; // how alike the seconds must be to start
    static constexpr float HOLD = 0.18f;   // and to go on
    static constexpr int STEADY = 4;       // seconds in a row with the same tempo

    float dc_ = 0, low_ = 0, eLow_ = 0, eHigh_ = 0, prevLow_ = 0, prevHigh_ = 0, level_ = 0;
    int fill_ = 0, next_ = 0, count_ = 0, sinceLook_ = 0;
    float novelty_[HISTORY] = {};
    float line_[HISTORY] = {};  // the same, oldest first
    float strength_ = 0, lag_ = 0;
    int steady_ = 0, missed_ = 0, lastLag_ = 0;
    bool locked_ = false;
    uint32_t lastMs_ = 0, beatMs_ = 0;
};
