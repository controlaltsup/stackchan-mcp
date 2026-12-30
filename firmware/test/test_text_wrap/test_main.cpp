#include <unity.h>

#include <string>

#include "text_wrap.h"

void setUp() {}
void tearDown() {}

// Every character is 1 wide. Lines joined with '|'.
static std::string split(const char* text, int width, int maxLines, wrap::Result* result = nullptr) {
    wrap::Line lines[8];
    const wrap::Result r = wrap::words(text, width, [](const char*, size_t) { return 1; }, lines, maxLines);
    if (result) *result = r;
    std::string out;
    for (int i = 0; i < r.count; ++i) out += (i ? "|" : "") + std::string(text + lines[i].start, lines[i].len);
    return out;
}

void test_whole_words_go_to_the_next_line() {
    TEST_ASSERT_EQUAL_STRING("uno dos|tres|cuatro", split("uno dos tres cuatro", 8, 3).c_str());
    TEST_ASSERT_EQUAL_STRING("uno dos|tres", split("uno dos  tres", 7, 3).c_str());
    TEST_ASSERT_EQUAL_STRING("mañana ñu", split("mañana ñu", 9, 3).c_str());
}

void test_what_fits_is_not_touched() {
    TEST_ASSERT_EQUAL_STRING("  X | O |", split("  X | O |", 9, 3).c_str());
    TEST_ASSERT_EQUAL_STRING("a||b", split("a\n\nb", 9, 3).c_str());
    TEST_ASSERT_EQUAL_STRING("a", split("a\n", 9, 3).c_str());
    TEST_ASSERT_EQUAL_STRING("", split("", 9, 3).c_str());
}

void test_long_words_and_too_much_text() {
    wrap::Result r;
    TEST_ASSERT_EQUAL_STRING("abcde|fgh", split("abcdefgh", 5, 3, &r).c_str());
    TEST_ASSERT_TRUE(r.broken);
    TEST_ASSERT_FALSE(r.cut);
    TEST_ASSERT_EQUAL_STRING("uno|dos", split("uno dos tres", 3, 2, &r).c_str());
    TEST_ASSERT_TRUE(r.cut);
    TEST_ASSERT_EQUAL_STRING("a|b", split("ab", 0, 3).c_str());
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_whole_words_go_to_the_next_line);
    RUN_TEST(test_what_fits_is_not_touched);
    RUN_TEST(test_long_words_and_too_much_text);
    return UNITY_END();
}
