#include <unity.h>
#include <vector>
#include "env_hours.h"

void setUp() {}
void tearDown() {}

static const uint32_t H0 = 500000;  // an hour, in hours since 1970

static EnvHour rec(uint32_t hour, uint16_t t = 2215) {
    EnvHourBuilder b;
    EnvHour out;
    const uint16_t v[ENV_CHANNELS] = {t, 500, 10083, 0};
    b.add(hour * 3600, v, 0, out);
    b.seal(out);
    return out;
}

static void test_summary_of_an_hour() {
    EnvHourBuilder b;
    EnvHour out;
    const uint16_t a[] = {(uint16_t)(ENV_T_OFFSET - 15), 500, 10080, 0}, c[] = {(uint16_t)(ENV_T_OFFSET + 25), 0, 10090, 700};
    TEST_ASSERT_FALSE(b.add(H0 * 3600 + 10, a, 0, out));
    TEST_ASSERT_FALSE(b.add(H0 * 3600 + 11, a, 0, out));  // same sample tried again
    TEST_ASSERT_FALSE(b.add(H0 * 3600 + 250, c, 0, out));
    TEST_ASSERT_TRUE(b.add((H0 + 1) * 3600, a, 0, out));
    TEST_ASSERT_EQUAL_UINT32(H0, out.hour);
    TEST_ASSERT_EQUAL_INT(5, (int)out.v[ENV_T].avg - ENV_T_OFFSET);
    TEST_ASSERT_EQUAL_INT(-15, (int)out.v[ENV_T].lo - ENV_T_OFFSET);
    TEST_ASSERT_EQUAL_INT(25, (int)out.v[ENV_T].hi - ENV_T_OFFSET);
    TEST_ASSERT_EQUAL_UINT16(500, out.v[ENV_H].avg);  // the missing value does not count
    TEST_ASSERT_EQUAL_UINT16(700, out.v[ENV_G].lo);
    TEST_ASSERT_EQUAL_UINT32(H0 + 1, b.hour);
}

static void test_saved_hours_are_not_repeated() {
    EnvHourBuilder b;
    EnvHour out;
    const uint16_t v[] = {2200, 500, 10080, 0};
    TEST_ASSERT_FALSE(b.add(H0 * 3600 + 10, v, H0, out));
    TEST_ASSERT_EQUAL_UINT32(0, b.hour);
    b.add((H0 + 1) * 3600, v, H0, out);
    TEST_ASSERT_FALSE(b.finish(H0 + 1, out));
    TEST_ASSERT_TRUE(b.finish(H0 + 2, out));
    TEST_ASSERT_EQUAL_UINT32(H0 + 1, out.hour);
}

static void test_broken_repeated_and_unordered_records() {
    std::vector<uint8_t> f;
    auto put = [&](const EnvHour& r, size_t n = sizeof(EnvHour)) { f.insert(f.end(), (const uint8_t*)&r, (const uint8_t*)&r + n); };
    put(rec(H0 + 2));
    put(rec(H0 + 3), 13);  // power cut
    put(rec(H0 + 3));
    put(rec(H0 + 3));
    put(rec(H0));
    put(rec(H0 + 99));  // in the future
    EnvHour out[10];
    size_t n = envHoursParse(f.data(), f.size(), H0 + 5, out, 0, 10);
    TEST_ASSERT_EQUAL_UINT32(4, n);
    n = envHoursTidy(out, n);
    TEST_ASSERT_EQUAL_UINT32(3, n);
    TEST_ASSERT_EQUAL_UINT32(H0, out[0].hour);
    TEST_ASSERT_EQUAL_UINT32(H0 + 3, out[2].hour);
}

static void test_full_keeps_the_newest() {
    std::vector<EnvHour> f;
    for (int i = 0; i < 100; i++) f.push_back(rec(H0 + i));
    EnvHour out[20];
    const size_t n = envHoursParse((const uint8_t*)f.data(), f.size() * 32, H0 + 200, out, 0, 20);
    TEST_ASSERT_TRUE(n > 15 && n <= 20);
    TEST_ASSERT_EQUAL_UINT32(H0 + 99, out[n - 1].hour);
    TEST_ASSERT_EQUAL_UINT32(H0 + 100 - n, out[0].hour);
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_summary_of_an_hour);
    RUN_TEST(test_saved_hours_are_not_repeated);
    RUN_TEST(test_broken_repeated_and_unordered_records);
    RUN_TEST(test_full_keeps_the_newest);
    return UNITY_END();
}
