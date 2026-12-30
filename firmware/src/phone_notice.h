#pragma once
// Phone notices (30-dic): what the Android phone sends to POST /phone.
// Plain text so a name with quotes cannot break it: first line the app (or
// "Llamada"), second line who it is from. No Arduino here: tested on the PC.
#include <ctype.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace phone {

struct Notice {
    char app[33] = "";
    char from[65] = "";
    bool call = false;
};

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
        const bool drop = n == 4 || (c == 0xE2 && !(c1 == 0x80 && c2 >= 0x90 && c2 <= 0xA6)) ||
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

// False if there is no app name. Lines after the second are ignored.
inline bool parse(const char* body, Notice* out) {
    *out = Notice();
    const char* end = body + strcspn(body, "\r\n");
    cleanLine(body, (size_t)(end - body), out->app, sizeof(out->app));
    if (!out->app[0]) return false;
    // One line break only: an empty sender must not pick up a later line.
    if (*end == '\r') ++end;
    if (*end == '\n') ++end;
    cleanLine(end, strcspn(end, "\r\n"), out->from, sizeof(out->from));
    // "WhatsApp / WhatsApp" (Android's group summary): the name once is enough.
    if (sameIgnoringCase(out->app, out->from)) out->from[0] = '\0';
    out->call = sameIgnoringCase(out->app, "Llamada");
    return true;
}

}  // namespace phone
