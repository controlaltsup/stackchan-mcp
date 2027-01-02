#include <unity.h>

#include "phone_notice.h"

void setUp() {}
void tearDown() {}

static phone::Notice n;

void test_app_and_sender() {
    TEST_ASSERT_TRUE(phone::parse("WhatsApp\nAna \"la\" Núñez", &n));
    TEST_ASSERT_EQUAL_STRING("WhatsApp", n.app);
    TEST_ASSERT_EQUAL_STRING("Ana \"la\" Núñez", n.from);
    TEST_ASSERT_EQUAL(phone::ICON_WHATSAPP, n.icon);
}

void test_call_and_crlf() {
    TEST_ASSERT_TRUE(phone::parse("llamada\r\nMamá\r\nmore", &n));
    TEST_ASSERT_EQUAL(phone::ICON_CALL, n.icon);
    TEST_ASSERT_EQUAL_STRING("Mamá", n.from);
}

void test_the_message_goes_apart() {
    char out[40];
    TEST_ASSERT_TRUE(phone::parse("WhatsApp\r\nAna\r\nHola \xF0\x9F\x98\x80\r\n\r\n¿vienes?\n", &n));
    TEST_ASSERT_EQUAL_STRING("Ana", n.from);
    TEST_ASSERT_EQUAL_STRING("Hola ¿vienes?", n.text);
    phone::joinNotice(n, out, sizeof(out));
    TEST_ASSERT_EQUAL_STRING("WhatsApp: Ana", out);  // not on the screen
    TEST_ASSERT_TRUE(phone::parse("Gmail\n\nthe message", &n));
    TEST_ASSERT_EQUAL_STRING("the message", n.text);
    TEST_ASSERT_TRUE(phone::parse("Gmail\nAna", &n));
    TEST_ASSERT_EQUAL_STRING("", n.text);
    static char body[3000];
    strcpy(body, "Gmail\nAna\n");
    for (int i = 0; i < 1200; ++i) strcat(body, "ñ");
    TEST_ASSERT_TRUE(phone::parse(body, &n));
    TEST_ASSERT_EQUAL(400, strlen(n.text));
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
    for (int i = 0; i < 190; ++i) strcat(body, "ñ");
    TEST_ASSERT_TRUE(phone::parse(body, &n));
    TEST_ASSERT_EQUAL(160, strlen(n.from));
}

void test_icon_from_the_first_word() {
    TEST_ASSERT_EQUAL(phone::ICON_BANK, phone::iconFor("BANCO: cargo"));
    TEST_ASSERT_EQUAL(phone::ICON_MAIL, phone::iconFor("Gmail"));
    TEST_ASSERT_EQUAL(phone::ICON_MAIL, phone::iconFor("correo de Ana"));
    TEST_ASSERT_EQUAL(phone::ICON_WHATSAPP, phone::iconFor("whatsapp"));
    TEST_ASSERT_EQUAL(phone::ICON_TELEGRAM, phone::iconFor("TELEGRAM: Ana"));
    TEST_ASSERT_EQUAL(phone::ICON_OTHER, phone::iconFor("Mi banco"));
    TEST_ASSERT_EQUAL(phone::ICON_OTHER, phone::iconFor("Ba"));
}

void test_light_colours() {
    uint8_t c[3] = {1, 2, 3};
    TEST_ASSERT_FALSE(phone::lightFor(phone::ICON_OTHER, c));
    TEST_ASSERT_EQUAL(1, c[0]);  // left as it was
    TEST_ASSERT_TRUE(phone::lightFor(phone::iconFor("Llamada"), c));
    TEST_ASSERT_TRUE(c[0] == 255 && c[1] == 0 && c[2] == 0);
    TEST_ASSERT_TRUE(phone::lightFor(phone::iconFor("Gmail"), c));
    TEST_ASSERT_TRUE(c[0] == 255 && c[1] == 255 && c[2] == 255);
    TEST_ASSERT_TRUE(phone::lightFor(phone::iconFor("telegram"), c));
    TEST_ASSERT_TRUE(c[2] == 255 && c[0] == 0);
    TEST_ASSERT_EQUAL(phone::ICON_CLAUDE, phone::iconFor("Claude"));
    TEST_ASSERT_TRUE(phone::lightFor(phone::ICON_CLAUDE, c));
    TEST_ASSERT_EQUAL(phone::ICON_AMAZON, phone::iconFor("amazon: pedido"));
    TEST_ASSERT_TRUE(phone::lightFor(phone::iconFor("Amazon"), c));
    TEST_ASSERT_TRUE(c[0] > c[1] && c[1] > c[2] && c[0] < 128);
}

void test_speak_names() {
    TEST_ASSERT_EQUAL(phone::SPEAK_NO, phone::speakFromName("no"));
    TEST_ASSERT_EQUAL(phone::SPEAK_ALL, phone::speakFromName("all"));
    TEST_ASSERT_EQUAL(-1, phone::speakFromName(""));
}

void test_join() {
    char out[40];
    TEST_ASSERT_TRUE(phone::parse("Banco:\nPago", &n));
    phone::joinNotice(n, out, sizeof(out));
    TEST_ASSERT_EQUAL_STRING("Banco: Pago", out);
    TEST_ASSERT_TRUE(phone::parse("Banco\n5,20 €", &n));
    TEST_ASSERT_EQUAL_STRING("5,20 €", n.from);
    TEST_ASSERT_TRUE(phone::parse("Gmail\nAna", &n));
    phone::joinNotice(n, out, sizeof(out));
    TEST_ASSERT_EQUAL_STRING("Gmail: Ana", out);
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_app_and_sender);
    RUN_TEST(test_icon_from_the_first_word);
    RUN_TEST(test_light_colours);
    RUN_TEST(test_speak_names);
    RUN_TEST(test_join);
    RUN_TEST(test_call_and_crlf);
    RUN_TEST(test_the_message_goes_apart);
    RUN_TEST(test_missing_parts);
    RUN_TEST(test_emoji_and_broken_bytes);
    RUN_TEST(test_long_name_is_cut_between_characters);
    return UNITY_END();
}
