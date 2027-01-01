#pragma once
// The letters of every text on the screen (30-dic, only the phone notices
// then): which ones there are and loading them.
#include <M5GFX.h>
#include <string.h>

#include "phone_fonts.h"

namespace phone {

// Names used by POST /extras {"font":...}, saved by index: add new ones at the end.
static constexpr const char* const FONT_NAMES[] = {"normal", "redonda", "comic", "elegante", "retro"};
static constexpr int FONT_COUNT = sizeof(FONT_NAMES) / sizeof(FONT_NAMES[0]);
static constexpr int FONT_DEFAULT = 1;

// Index of a name, or -1.
inline int fontFromName(const char* name) {
    for (int i = 0; i < FONT_COUNT; ++i) {
        if (strcmp(name, FONT_NAMES[i]) == 0) return i;
    }
    return -1;
}

struct Letters {
    const lgfx::IFont* font;
    float scale;  // text size for the asked height
};

// Letters `index` at `px` pixels. Names with characters they lack (Greek,
// Japanese...) and a failed load use the normal ones. USER: 0 the face task, 1
// who draws straight on the screen with its lock taken; each has its own copy.
template <int USER = 0>
inline Letters letters(int index, const char* text, int px) {
    static lgfx::VLWfont loaded;
    static lgfx::PointerWrapper data;
    static int current = 0;  // 0: none
    static const struct { const uint8_t* data; uint32_t size; } FILES[] = {
        {nullptr, 0},
        {PHONE_FONT_ROUND, sizeof(PHONE_FONT_ROUND)},
        {PHONE_FONT_COMIC, sizeof(PHONE_FONT_COMIC)},
        {PHONE_FONT_ELEGANT, sizeof(PHONE_FONT_ELEGANT)},
        {PHONE_FONT_RETRO, sizeof(PHONE_FONT_RETRO)},
    };
    static_assert(sizeof(FILES) / sizeof(FILES[0]) == FONT_COUNT, "one file per name");
    // Dots, not curves: the size below, never squeezed.
    const Letters normal = px < 16 ? Letters{&fonts::efontJA_12, px / 12.0f}
                         : px < 24 ? Letters{&fonts::efontJA_16, px / 16.0f} : Letters{&fonts::efontJA_24, px / 24.0f};
    if (index <= 0 || index >= FONT_COUNT) return normal;
    if (current != index) {
        loaded.unloadFont();
        data.set(FILES[index].data, FILES[index].size);
        current = loaded.loadFont(&data) ? index : 0;
        if (!current) return normal;
    }
    for (const uint8_t* p = (const uint8_t*)text; *p;) {
        uint16_t code = *p, unused;
        if (p[0] >= 0xE0 && p[1] && p[2]) {
            code = (uint16_t)((p[0] & 0x0F) << 12 | (p[1] & 0x3F) << 6 | (p[2] & 0x3F));
            p += 3;
        } else if (p[0] >= 0xC0 && p[1]) {
            code = (uint16_t)((p[0] & 0x1F) << 6 | (p[1] & 0x3F));
            p += 2;
        } else {
            ++p;
        }
        if (code > 0x20 && !loaded.getUnicodeIndex(code, &unused)) return normal;
    }
    return {&loaded, px / 28.0f};  // drawn for 28 px, the default size
}

}  // namespace phone
