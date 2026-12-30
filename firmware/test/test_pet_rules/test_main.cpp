#include <unity.h>

#include <vector>

#include "pet_rules.h"
#include "pet_voice.h"

void setUp() {}
void tearDown() {}

void test_levels() {
    TEST_ASSERT_EQUAL(1, pet::levelOf(0));
    TEST_ASSERT_EQUAL(1, pet::levelOf(11));
    TEST_ASSERT_EQUAL(2, pet::levelOf(12));
    TEST_ASSERT_EQUAL(3, pet::levelOf(48));
    TEST_ASSERT_EQUAL(5, pet::levelOf(192));
    TEST_ASSERT_EQUAL(pet::LEVEL_MAX, pet::levelOf(0xFFFFFFFFu));
}

void test_clothes() {
    TEST_ASSERT_EQUAL(pet::WEAR_SCARF, pet::wearFromId("bufanda"));
    TEST_ASSERT_EQUAL(-1, pet::wearFromId("botas"));
    TEST_ASSERT_EQUAL(-1, pet::wearFromId(nullptr));
    TEST_ASSERT_EQUAL(pet::WEAR_BOW, pet::earnedAt(2));
    TEST_ASSERT_EQUAL(pet::WEAR_NONE, pet::earnedAt(1));
    TEST_ASSERT_EQUAL(pet::WEAR_NONE, pet::earnedAt(4));
}

void test_hunger_and_churus() {
    pet::Food f;
    f.at = 1000000;
    f.full = 50;
    TEST_ASSERT_EQUAL(50, pet::fullness(f, 1000000));
    TEST_ASSERT_EQUAL(44, pet::fullness(f, 1000000 + 3600));
    TEST_ASSERT_EQUAL(0, pet::fullness(f, 1000000 + 86400));
    TEST_ASSERT_EQUAL(50, pet::fullness(f, 0));  // no clock
    TEST_ASSERT_TRUE(pet::eat(&f, 1000000));
    TEST_ASSERT_TRUE(pet::eat(&f, 1000000));
    TEST_ASSERT_EQUAL(100, f.full);
    TEST_ASSERT_FALSE(pet::eat(&f, 1000000));
    TEST_ASSERT_TRUE(pet::eat(&f, 1000000 + 7200));
}

void test_missed_you() {
    TEST_ASSERT_FALSE(pet::missedYou(0, 1800000000));  // the first time ever
    TEST_ASSERT_FALSE(pet::missedYou(1800000000, 1800000000 + 80000));
    TEST_ASSERT_TRUE(pet::missedYou(1800000000, 1800000000 + 86400));
    TEST_ASSERT_FALSE(pet::missedYou(1800000000, 1700000000));  // clock went back
}

void test_temper() {
    pet::Temper t;
    TEST_ASSERT_FALSE(pet::shakenAgain(&t, 0));  // the first one, even at millis() 0
    TEST_ASSERT_TRUE(pet::shakenAgain(&t, 14000));
    TEST_ASSERT_FALSE(pet::shakenAgain(&t, 14000 + 15000));
    t.shakenMs = 0xFFFFFFF0u;  // millis() starts again
    TEST_ASSERT_TRUE(pet::shakenAgain(&t, 1000));
    TEST_ASSERT_FALSE(pet::wokenBadly(&t, 5000, false));
    TEST_ASSERT_TRUE(pet::wokenBadly(&t, 305000, false));
    TEST_ASSERT_FALSE(pet::wokenBadly(&t, 305000 + 600000, false));
    TEST_ASSERT_TRUE(pet::wokenBadly(&t, 5000000, true));
}

void test_calls() {
    TEST_ASSERT_EQUAL(0, (int)pet::callSamples(true, pet::Call::LOVE));  // the purr is another
    for (int cat = 0; cat < 2; ++cat) {
        for (int i = 0; i < (int)pet::Call::COUNT; ++i) {
            const size_t n = pet::callSamples(cat, (pet::Call)i);
            if (!n) continue;
            TEST_ASSERT_TRUE(n < pet::VOICE_RATE);  // under a second
            std::vector<int16_t> pcm(n);
            pet::renderCall(cat, (pet::Call)i, pcm.data(), n);
            int peak = 0;
            for (int16_t v : pcm) peak = v > peak ? v : -v > peak ? -v : peak;
            TEST_ASSERT_TRUE(peak > 2000 && peak <= 4500);  // heard, and soft
            TEST_ASSERT_TRUE(pcm[0] > -50 && pcm[0] < 50 && pcm[n - 1] == 0);  // no clicks
        }
    }
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_temper);
    RUN_TEST(test_calls);
    RUN_TEST(test_levels);
    RUN_TEST(test_clothes);
    RUN_TEST(test_hunger_and_churus);
    RUN_TEST(test_missed_you);
    return UNITY_END();
}
