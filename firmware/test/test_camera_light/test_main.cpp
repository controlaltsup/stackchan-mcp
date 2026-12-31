#include <unity.h>

#include <vector>

#include "camera_light.h"

using namespace camera_light;

void setUp() {}
void tearDown() {}

// A room: the sensor walks towards what it aims at, limited by the longest exposure.
struct Room {
    double light;  // brightness per exposure line
    int burnt = 0;
    double mean = 20;
    int frames = 0;

    Fitter run() {
        Fitter fitter;
        for (; frames < 60; frames++) {
            const double aim = 90.0 - 20.0 * fitter.dimmer;
            const double reach = light * EXPOSURE_LINES[fitter.longer];
            const double goal = reach < aim ? reach : aim;
            mean += (goal - mean) * 0.4;
            const int white = fitter.dimmer ? 0 : burnt;
            if (fitter.feed({(int)mean, white}) == Step::READY) return fitter;
        }
        return fitter;
    }
};

void test_good_light_changes_nothing() {
    Room room{1.0};
    const Fitter f = room.run();
    TEST_ASSERT_EQUAL(0, f.longer);
    TEST_ASSERT_EQUAL(0, f.dimmer);
    TEST_ASSERT_LESS_THAN(20, room.frames);
}

void test_evening_gets_a_longer_exposure() {
    Room room{40.0 / 480};  // Leti gave 35 of 255 on 26-dic
    const Fitter f = room.run();
    TEST_ASSERT_EQUAL(1, f.longer);  // about 80
    TEST_ASSERT_GREATER_OR_EQUAL(65, (int)room.mean);
}

void test_dark_room_stops_at_the_limit() {
    Room room{0.005};
    const Fitter f = room.run();
    TEST_ASSERT_EQUAL(MAX_LONGER, f.longer);
    TEST_ASSERT_LESS_THAN(40, room.frames);
}

void test_burnt_photo_aims_lower_but_a_window_at_night_does_not() {
    Fitter f;
    Step step = Step::WAIT;
    for (int i = 0; i <= WINDOW; i++) step = f.feed({150, 30});
    TEST_ASSERT_TRUE(step == Step::DIMMER);
    Fitter window;
    for (int i = 0; i <= WINDOW; i++) step = window.feed({90, 30});
    TEST_ASSERT_TRUE(step == Step::READY);
}

void test_waits_while_it_moves() {
    Fitter f;
    for (int mean = 10; mean < 200; mean += 5) TEST_ASSERT_TRUE(f.feed({mean, 0}) == Step::WAIT);
}

void test_measure() {
    std::vector<uint8_t> white(320 * 240 * 2, 0xFF), black(320 * 240 * 2, 0x00);
    TEST_ASSERT_GREATER_THAN(245, measure(white.data(), white.size()).mean);
    TEST_ASSERT_EQUAL(100, measure(white.data(), white.size()).burnt);
    TEST_ASSERT_EQUAL(0, measure(black.data(), black.size()).mean);
    std::vector<uint8_t> green(3200);
    for (size_t i = 0; i < green.size(); i += 2) { green[i] = 0x07; green[i + 1] = 0xE0; }
    TEST_ASSERT_INT_WITHIN(3, 147, measure(green.data(), green.size()).mean);
    TEST_ASSERT_EQUAL(0, measure(nullptr, 0).mean);
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_good_light_changes_nothing);
    RUN_TEST(test_evening_gets_a_longer_exposure);
    RUN_TEST(test_dark_room_stops_at_the_limit);
    RUN_TEST(test_burnt_photo_aims_lower_but_a_window_at_night_does_not);
    RUN_TEST(test_waits_while_it_moves);
    RUN_TEST(test_measure);
    return UNITY_END();
}
