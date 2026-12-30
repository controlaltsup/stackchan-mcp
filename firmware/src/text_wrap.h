#pragma once
// Splits a text into screen lines without cutting words (30-dic): notices from
// the phone, subtitles and messages. No Arduino here: tested on the PC.
#include <stddef.h>
#include <stdint.h>

namespace wrap {

struct Line {
    uint16_t start = 0;
    uint16_t len = 0;
};

struct Result {
    int count = 0;
    bool cut = false;     // there was more text than lines
    bool broken = false;  // a word longer than a whole line was split
};

inline size_t charBytes(const char* p) {
    size_t n = 1;
    while (((uint8_t)p[n] & 0xC0) == 0x80) ++n;
    return n;
}

// `width(p, n)`: pixels of the character of n bytes at p. Lines that fit stay
// as they are, spaces included; '\n' always ends one.
template <typename Width>
Result words(const char* text, int maxWidth, Width width, Line* out, int maxLines) {
    Result r;
    size_t p = 0;
    while (text[p]) {
        if (r.count == maxLines) {
            r.cut = true;
            break;
        }
        const size_t start = p;
        size_t q = p, end = p, next = p;
        size_t wordEnd = 0, afterSpaces = 0;  // where the last whole word ended
        bool inked = false;
        int w = 0;
        while (true) {
            if (!text[q]) { end = next = q; break; }
            if (text[q] == '\n') { end = q; next = q + 1; break; }
            const size_t n = charBytes(text + q);
            w += width(text + q, n);
            if (text[q] == ' ') {
                if (inked && text[q - 1] != ' ') wordEnd = q;
                if (wordEnd) afterSpaces = q + 1;
            } else {
                if (w > maxWidth && q > start) {
                    if (wordEnd) {
                        end = wordEnd;
                        next = afterSpaces;
                    } else {
                        end = next = q;
                        r.broken = true;
                    }
                    break;
                }
                inked = true;
            }
            q += n;
        }
        out[r.count].start = (uint16_t)start;
        out[r.count].len = (uint16_t)(end - start);
        ++r.count;
        p = next;
    }
    return r;
}

}  // namespace wrap
