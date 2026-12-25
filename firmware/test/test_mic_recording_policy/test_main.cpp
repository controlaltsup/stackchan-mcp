#include <string.h>
#include <unity.h>

#include "mic_recording_policy.h"

void test_idle_accepts_touch_regardless_of_previous_source() {
    TEST_ASSERT_TRUE(canReplaceWithTouch(MIC_IDLE, RecordingSource::VOICE));
    TEST_ASSERT_TRUE(canReplaceWithTouch(MIC_IDLE, RecordingSource::TOUCH));
    TEST_ASSERT_TRUE(canReplaceWithTouch(MIC_IDLE, RecordingSource::NONE));
}

void test_touch_replaces_ambient_trigger() {
    TEST_ASSERT_TRUE(canReplaceWithTouch(MIC_TRIGGERING, RecordingSource::VOICE));
    TEST_ASSERT_TRUE(canReplaceWithTouch(MIC_TRIGGERING, RecordingSource::TOUCH));
}

void test_touch_takes_over_ambient_recording() {
    TEST_ASSERT_TRUE(canReplaceWithTouch(MIC_RECORDING, RecordingSource::VOICE));
}

void test_second_touch_does_not_truncate_touch_recording() {
    TEST_ASSERT_FALSE(canReplaceWithTouch(MIC_RECORDING, RecordingSource::TOUCH));
}

void test_unknown_recording_source_is_not_replaced() {
    TEST_ASSERT_FALSE(canReplaceWithTouch(MIC_RECORDING, RecordingSource::NONE));
}

void test_sending_is_not_interrupted() {
    TEST_ASSERT_FALSE(canReplaceWithTouch(MIC_SENDING, RecordingSource::VOICE));
    TEST_ASSERT_FALSE(canReplaceWithTouch(MIC_SENDING, RecordingSource::TOUCH));
}

// Recording time in ms with 100 ms frames: `voice` true = loud frame.
static uint32_t recordMs(const char* frames, float noise, int triggerFrames) {
    SpeechEndDetector d;
    d.begin(noise);
    for (int i = 0; i < triggerFrames; ++i) d.addFrame(0.03f, 1000, 0.002f);
    for (uint32_t i = 0; i < 80; ++i) {
        const bool loud = i < strlen(frames) && frames[i] == '#';
        const uint32_t now = 1100 + i * 100;
        d.addFrame(loud ? 0.03f : noise, now, 0.002f);
        if (d.ended(now, 1500)) return (i + 1) * 100;
    }
    return 8000;
}

void test_short_answer_in_noise_ends_soon() {
    TEST_ASSERT_LESS_OR_EQUAL_UINT32(1900, recordMs("##", 0.005f, 4));
}

void test_quiet_room_ends_soon() {
    TEST_ASSERT_LESS_OR_EQUAL_UINT32(2100, recordMs("####", 0.0005f, 4));
}

void test_resuming_after_a_long_pause_goes_on() {
    // 1.5 s of pause and then more talk: not cut on its first frame.
    TEST_ASSERT_GREATER_THAN_UINT32(2500, recordMs("#####...............#####", 0.005f, 4));
}

void test_a_knock_in_the_pause_does_not_restart_the_count() {
    TEST_ASSERT_LESS_OR_EQUAL_UINT32(2300, recordMs("#####.....#", 0.005f, 4));
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_idle_accepts_touch_regardless_of_previous_source);
    RUN_TEST(test_touch_replaces_ambient_trigger);
    RUN_TEST(test_touch_takes_over_ambient_recording);
    RUN_TEST(test_second_touch_does_not_truncate_touch_recording);
    RUN_TEST(test_unknown_recording_source_is_not_replaced);
    RUN_TEST(test_sending_is_not_interrupted);
    RUN_TEST(test_short_answer_in_noise_ends_soon);
    RUN_TEST(test_quiet_room_ends_soon);
    RUN_TEST(test_resuming_after_a_long_pause_goes_on);
    RUN_TEST(test_a_knock_in_the_pause_does_not_restart_the_count);
    return UNITY_END();
}
