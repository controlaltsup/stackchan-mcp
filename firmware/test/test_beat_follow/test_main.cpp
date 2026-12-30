#include <initializer_list>
#include <math.h>
#include <unity.h>

#include "beat_follow.h"

void setUp() {}
void tearDown() {}

static BeatFollower beat;
static uint32_t seed;
static float noise() {
    seed = seed * 1103515245u + 12345u;
    return (int)(seed >> 16 & 1023) / 512.0f - 1.0f;
}

// `seconds` of drums every `everyMs` (0: at random moments), in blocks of 100 ms.
static void play(float everyMs, int seconds, uint32_t startMs) {
    float next = 0, hit = 1e9f;
    int16_t block[1600];
    for (int b = 0; b < seconds * 10; ++b) {
        for (int i = 0; i < 1600; ++i) {
            const float ms = b * 100 + i / 16.0f;
            if (ms >= next) {
                hit = 0;
                next += everyMs > 0 ? everyMs : 260 + (noise() + 1) * 300;
            }
            hit += 1;
            const float t = hit / 16000.0f;
            block[i] = (int16_t)(2000 * sinf(2 * 3.14159f * 70 * t) * expf(-t * 18) + noise() * 20);
        }
        beat.feed(block, 1600, startMs + (b + 1) * 100);
    }
}

void test_follows_a_steady_beat() {
    for (float bpm : {90.0f, 120.0f, 140.0f}) {
        beat.reset();
        seed = 7;
        const float every = 60000.0f / bpm;
        play(every, 14, 0xFFFFF000u);  // the clock goes round on the way
        TEST_ASSERT_TRUE(beat.locked());
        TEST_ASSERT_FLOAT_WITHIN(2.0f, bpm, beat.bpm());
        const uint32_t nextBeat = 0xFFFFF000u + (uint32_t)(ceilf(14000 / every) * every);
        TEST_ASSERT_TRUE(beat.pulse(nextBeat + 25) > 0.7f);
        TEST_ASSERT_TRUE(beat.pulse(nextBeat + (uint32_t)(every * 0.8f)) < 0.2f);
    }
}

void test_noise_without_a_beat_does_not_count() {
    for (uint32_t s = 1; s < 8; ++s) {
        beat.reset();
        seed = s;
        play(0, 30, 0);
        TEST_ASSERT_FALSE(beat.locked());
    }
}

void test_stops_soon_after_the_music() {
    beat.reset();
    seed = 7;
    play(500, 14, 0);
    TEST_ASSERT_TRUE(beat.locked());
    int16_t quiet[1600] = {};
    for (int b = 0; b < 90; ++b) beat.feed(quiet, 1600, 14000 + (b + 1) * 100);
    TEST_ASSERT_FALSE(beat.locked());
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_follows_a_steady_beat);
    RUN_TEST(test_noise_without_a_beat_does_not_count);
    RUN_TEST(test_stops_soon_after_the_music);
    return UNITY_END();
}
