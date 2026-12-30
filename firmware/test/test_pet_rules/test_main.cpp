#include <unity.h>

#include "pet_rules.h"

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

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_levels);
    RUN_TEST(test_clothes);
    RUN_TEST(test_hunger_and_churus);
    RUN_TEST(test_missed_you);
    return UNITY_END();
}
