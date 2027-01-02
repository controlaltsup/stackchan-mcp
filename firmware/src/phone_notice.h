#pragma once
// Phone notices (30-dic): what the Android phone sends to POST /phone.
// Plain text so a name with quotes cannot break it: first line the app (or
// "Llamada"), second line who it is from, and from the third on the message, which
// is only said out loud, never shown. No Arduino here: tested on the PC.
#include <ctype.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

namespace phone {

// What the first word says (30-dic, chosen by the person): a red telephone for
// "Llamada", banknotes for "Banco", an envelope for "Gmail" and "Correo", a green
// telephone for "WhatsApp", a paper plane for "Telegram",
// an orange burst for "Claude", a parcel for "Amazon" and a bell for the rest. Capitals do not matter.
enum Icon : uint8_t { ICON_OTHER = 0, ICON_CALL, ICON_BANK, ICON_MAIL, ICON_WHATSAPP, ICON_TELEGRAM, ICON_CLAUDE, ICON_AMAZON };

struct Notice {
    char app[161] = "";
    char from[161] = "";
    char text[401] = "";
    Icon icon = ICON_OTHER;
};

inline bool startsWithIgnoringCase(const char* text, const char* prefix) {
    while (*prefix) {
        if (tolower((unsigned char)*text++) != tolower((unsigned char)*prefix++)) return false;
    }
    return true;
}

inline Icon iconFor(const char* text) {
    if (startsWithIgnoringCase(text, "llamada")) return ICON_CALL;
    if (startsWithIgnoringCase(text, "banco")) return ICON_BANK;
    if (startsWithIgnoringCase(text, "gmail") || startsWithIgnoringCase(text, "correo")) return ICON_MAIL;
    if (startsWithIgnoringCase(text, "whatsapp")) return ICON_WHATSAPP;
    if (startsWithIgnoringCase(text, "telegram")) return ICON_TELEGRAM;
    if (startsWithIgnoringCase(text, "claude")) return ICON_CLAUDE;
    if (startsWithIgnoringCase(text, "amazon")) return ICON_AMAZON;
    return ICON_OTHER;
}

// Colour of the lights while the notice shows (31-dic, chosen by the person).
// False: none of its own, the robot's colour then.
inline bool lightFor(Icon icon, uint8_t rgb[3]) {
    uint32_t v;
    switch (icon) {
        case ICON_CALL:     v = 0xFF0000; break;
        case ICON_BANK:     v = 0xFFB400; break;  // yellow on these LEDs
        case ICON_TELEGRAM: v = 0x0050FF; break;
        case ICON_MAIL:     v = 0xFFFFFF; break;
        case ICON_WHATSAPP: v = 0x00FF20; break;
        case ICON_CLAUDE:   v = 0xFF4800; break;  // orange
        case ICON_AMAZON:   v = 0x5A2A0A; break;  // brown: a weak orange, far from Claude's
        default: return false;
    }
    rgb[0] = (uint8_t)(v >> 16);
    rgb[1] = (uint8_t)(v >> 8);
    rgb[2] = (uint8_t)v;
    return true;
}

// What the PC says out loud (8 to 23): nothing, "Tienes un WhatsApp", or also
// who it is from and the message.
enum Speak : uint8_t { SPEAK_NO = 0, SPEAK_APP, SPEAK_ALL };
static const char* const SPEAK_NAMES[3] = {"no", "app", "all"};

inline int speakFromName(const char* name) {
    for (int i = 0; i < 3; ++i) {
        if (strcmp(name, SPEAK_NAMES[i]) == 0) return i;
    }
    return -1;
}

// "app: from", or only the app.
inline void joinNotice(const Notice& n, char* out, size_t size) {
    const size_t len = strlen(n.app);
    const bool colon = len > 0 && n.app[len - 1] == ':';
    snprintf(out, size, n.from[0] ? (colon ? "%s %s" : "%s: %s") : "%s", n.app, n.from);
}

// Copies one line without control characters, emoji or half characters (the
// screen font has no emoji), and without spaces at the ends or repeated.
inline void cleanLine(const char* src, size_t len, char* dst, size_t size) {
    size_t out = 0;
    bool space = false;
    for (size_t i = 0; i < len;) {
        const uint8_t c = (uint8_t)src[i];
        const size_t n = c < 0x80 ? 1 : c >= 0xC2 && c < 0xE0 ? 2 : c >= 0xE0 && c < 0xF0 ? 3 : c >= 0xF0 && c < 0xF5 ? 4 : 0;
        bool good = n != 0 && i + n <= len;
        for (size_t k = 1; good && k < n; ++k) good = ((uint8_t)src[i + k] & 0xC0) == 0x80;
        if (!good) {  // broken byte
            ++i;
            continue;
        }
        const uint8_t c1 = n > 1 ? (uint8_t)src[i + 1] : 0;
        const uint8_t c2 = n > 2 ? (uint8_t)src[i + 2] : 0;
        const bool blank = c <= 0x20 || c == 0x7F || (c == 0xC2 && c1 <= 0xA0);
        // 4 bytes: emoji. E2 80 (not dashes, quotes, dots) and E2 81-AF: invisible
        // marks, arrows and symbols. EF B8: emoji variation marks. EF BB BF: BOM.
        const bool euro = c == 0xE2 && c1 == 0x82 && c2 == 0xAC;
        const bool drop = n == 4 || (c == 0xE2 && !euro && !(c1 == 0x80 && c2 >= 0x90 && c2 <= 0xA6)) ||
                          (c == 0xEF && (c1 == 0xB8 || c1 == 0xBB));
        if (blank) {
            space = out > 0;
        } else if (!drop) {
            if (out + (space ? 1 : 0) + n >= size) break;
            if (space) dst[out++] = ' ';
            space = false;
            memcpy(dst + out, src + i, n);
            out += n;
        }
        i += n;
    }
    dst[out] = '\0';
}

inline bool sameIgnoringCase(const char* a, const char* b) {
    while (*a && *b) {
        if (tolower((unsigned char)*a++) != tolower((unsigned char)*b++)) return false;
    }
    return *a == *b;
}

// False if there is no app name. The lines after the second are one text.
inline bool parse(const char* body, Notice* out) {
    *out = Notice();
    const char* end = body + strcspn(body, "\r\n");
    cleanLine(body, (size_t)(end - body), out->app, sizeof(out->app));
    if (!out->app[0]) return false;
    // One line break only: an empty sender must not pick up a later line.
    if (*end == '\r') ++end;
    if (*end == '\n') ++end;
    const size_t fromLen = strcspn(end, "\r\n");
    cleanLine(end, fromLen, out->from, sizeof(out->from));
    end += fromLen;
    cleanLine(end, strlen(end), out->text, sizeof(out->text));
    // "WhatsApp / WhatsApp" (Android's group summary): the name once is enough.
    if (sameIgnoringCase(out->app, out->from)) out->from[0] = '\0';
    out->icon = iconFor(out->app);
    return true;
}

}  // namespace phone
