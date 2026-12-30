#include <unity.h>

#include "phone_notice.h"

void setUp() {}
void tearDown() {}

static phone::Notice n;

void test_app_and_sender() {
    TEST_ASSERT_TRUE(phone::parse("WhatsApp\nAna \"la\" Núñez", &n));
    TEST_ASSERT_EQUAL_STRING("WhatsApp", n.app);
    TEST_ASSERT_EQUAL_STRING("Ana \"la\" Núñez", n.from);
    TEST_ASSERT_FALSE(n.call);
}

void test_call_and_crlf() {
    TEST_ASSERT_TRUE(phone::parse("llamada\r\nMamá\r\nmore", &n));
    TEST_ASSERT_TRUE(n.call);
    TEST_ASSERT_EQUAL_STRING("Mamá", n.from);
}

void test_missing_parts() {
    TEST_ASSERT_FALSE(phone::parse("", &n));
    TEST_ASSERT_FALSE(phone::parse("   \nAna", &n));
    TEST_ASSERT_TRUE(phone::parse("Gmail\n\nthe message", &n));
    TEST_ASSERT_EQUAL_STRING("", n.from);
    TEST_ASSERT_TRUE(phone::parse("Gmail", &n));
    TEST_ASSERT_EQUAL_STRING("", n.from);
    TEST_ASSERT_TRUE(phone::parse("WhatsApp\nwhatsapp", &n));
    TEST_ASSERT_EQUAL_STRING("", n.from);
}

void test_emoji_and_broken_bytes() {
    TEST_ASSERT_TRUE(phone::parse("Gmail\n🦉 Ana ❤️\u200d  B…\xC3", &n));
    TEST_ASSERT_EQUAL_STRING("Ana B…", n.from);
}

void test_long_name_is_cut_between_characters() {
    char body[400] = "Gmail\n";
    for (int i = 0; i < 100; ++i) strcat(body, "ñ");
    TEST_ASSERT_TRUE(phone::parse(body, &n));
    TEST_ASSERT_EQUAL(64, strlen(n.from));
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_app_and_sender);
    RUN_TEST(test_call_and_crlf);
    RUN_TEST(test_missing_parts);
    RUN_TEST(test_emoji_and_broken_bytes);
    RUN_TEST(test_long_name_is_cut_between_characters);
    return UNITY_END();
}
