#pragma once
// The texts of the screen that are not a phone notice: the strip under the face
// (subtitles, pomodoro, Morse) and the full-screen messages. All of them in the
// letters and the size chosen in /status (person, 1-ene). Only drawing.
#include <M5GFX.h>
#include <string.h>

#include "phone_letters.h"
#include "text_wrap.h"

namespace screen {

// Width of one character, for wrap::words().
struct CharWidth {
    LovyanGFX& c;
    int operator()(const char* p, size_t n) const {
        char one[8] = "";
        if (n < sizeof(one)) memcpy(one, p, n);
        return (int)c.textWidth(one);
    }
};

// Transparent letters, in the middle of a line of `lineH` pixels. Returns where they end.
inline int drawLine(LovyanGFX& c, const char* text, size_t len, int x, int y, int lineH) {
    char line[256];
    if (len >= sizeof(line)) len = sizeof(line) - 1;
    memcpy(line, text, len);
    line[len] = '\0';
    c.drawString(line, x, y + (lineH - (int)c.fontHeight()) / 2);
    return x + (int)c.textWidth(line);
}

// ── Strip under the face ───────────────────────────────────────────────────

// Morse signs drawn by hand, `px` the letter height: in the fonts a dot and a
// dash look too much alike. A dash is three times as wide as a dot.
struct Morse {
    int dot, gap, px;
    explicit Morse(int height) : dot(height * 3 / 10 | 1), gap(height / 5 < 2 ? 2 : height / 5), px(height) {}
    int operator()(const char* p, size_t = 1) const {
        return *p == '.' ? dot + gap : *p == '-' ? 3 * dot + gap : *p == '/' ? px / 2 + gap : px / 2;
    }
    void draw(LovyanGFX& c, const char* code, int len, int x, int y, int lineH, uint16_t ink) const {
        const int mid = y + lineH / 2, thick = dot * 3 / 5 < 2 ? 2 : dot * 3 / 5;
        for (int i = 0; i < len; ++i) {
            if (code[i] == '.') c.fillSmoothCircle(x + dot / 2, mid, dot / 2, ink);
            else if (code[i] == '-') c.fillRect(x, mid - thick / 2, 3 * dot, thick, ink);
            else if (code[i] == '/') c.drawLine(x, mid + px / 3, x + px / 2, mid - px / 3, ink);
            x += (*this)(code + i);
        }
    }
};

static constexpr int STRIP_LINES = 3;        // of letters
static constexpr int STRIP_CODE_LINES = 4;   // of Morse
static constexpr int STRIP_MAX_HEIGHT = 116; // the face stays in sight above
static constexpr int STRIP_MIN_PX = 12;

// `text` in white on black, into `strip` (made here, as tall as it needs). The
// letters get smaller if it does not fit. A Morse message is "text\ncode".
// `strip` has no buffer if there is no memory.
inline void drawStrip(M5Canvas& strip, int width, const char* text, int font, int px) {
    if (!strip.createSprite(width, 1)) return;  // to measure
    strip.setTextDatum(textdatum_t::top_left);
    const char* br = strchr(text, '\n');
    const char* code = br && br[1] && br[1 + strspn(br + 1, ".-/ ")] == '\0' ? br + 1 : nullptr;

    wrap::Line lines[STRIP_LINES], codeLines[STRIP_CODE_LINES];
    char words[256];  // without the code
    size_t len = code ? (size_t)(br - text) : strlen(text);
    if (len >= sizeof(words)) len = sizeof(words) - 1;
    memcpy(words, text, len);
    words[len] = '\0';
    int count, codeCount = 0, lineH, codeH = 0, height, now = px;
    while (true) {
        const phone::Letters letters = phone::letters<>(font, text, now);
        strip.setFont(letters.font);
        strip.setTextSize(letters.scale);
        lineH = now + now / 8;
        const wrap::Result r = wrap::words(words, width - 12, CharWidth{strip}, lines, STRIP_LINES);
        count = r.count;
        bool cut = r.cut;
        if (code) {
            // 5 % bigger than the letters (person, 1-ene).
            codeH = (now * 105 + 99) / 100;
            const wrap::Result c = wrap::words(code, width - 12, Morse(codeH), codeLines, STRIP_CODE_LINES);
            codeCount = c.count;
            cut = cut || c.cut;
        }
        height = count * lineH + codeCount * codeH;
        if (height < 2 * lineH) height = 2 * lineH;
        height += 8;
        if (now <= STRIP_MIN_PX || (!cut && height <= STRIP_MAX_HEIGHT)) break;
        --now;
    }
    if (strip.createSprite(width, height)) {
        strip.fillScreen(TFT_BLACK);
        strip.setTextColor(TFT_WHITE);
        for (int i = 0; i < count; ++i) drawLine(strip, words + lines[i].start, lines[i].len, 6, 4 + i * lineH, lineH);
        for (int i = 0; i < codeCount; ++i) {
            Morse(codeH).draw(strip, code + codeLines[i].start, codeLines[i].len, 6, 4 + count * lineH + i * codeH, codeH, TFT_WHITE);
        }
    }
    strip.setTextSize(1);
    strip.setFont(&fonts::Font0);  // the letters may be unloaded later
}

// Mean width of a letter of a Spanish sentence, in percent of 8 px: the PC
// cuts the subtitles into pieces with it.
inline int letterWidthPct(M5Canvas& c, int font, int px) {
    static const char SAMPLE[] = "Hola, esta es una frase normal para medir las letras";
    const phone::Letters letters = phone::letters<>(font, SAMPLE, px);
    c.setFont(letters.font);
    c.setTextSize(letters.scale);
    const int pct = (int)c.textWidth(SAMPLE) * 100 / (8 * (int)(sizeof(SAMPLE) - 1));
    c.setTextSize(1);
    c.setFont(&fonts::Font0);
    return pct;
}

// ── Full screen ────────────────────────────────────────────────────────────

struct Page {
    const char* title = "";
    const char* body = "";
    const char* footer = "";
    bool retro = false;   // a terminal: green on black, with "> " and a cursor
    int cursorX = 0, cursorY = 0, cursorH = 0;  // out: where the cursor goes
};

static constexpr int PAGE_LINES = 14;
static constexpr int PAGE_MIN_PX = 14;

inline int countChars(const char* s) {
    int n = 0;
    for (; *s; ++s) n += ((uint8_t)*s & 0xC0) != 0x80;
    return n;
}

// Draws the page on `c` (a sprite as big as the screen, or the screen itself).
// `px`: the letter height; a short body is twice as big. Everything gets
// smaller if it does not fit.
inline void drawPage(LovyanGFX& c, Page& p, int font, int px) {
    const uint32_t back = p.retro ? c.color888(0, 0, 0) : c.color888(0, 0, 128);
    const uint32_t ink = p.retro ? c.color888(0x33, 0xFF, 0x33) : c.color888(255, 255, 255);
    const uint32_t dim = p.retro ? c.color888(0x1A, 0x99, 0x1A) : c.color888(255, 255, 0);
    c.fillScreen(back);
    c.setTextDatum(textdatum_t::top_left);
    c.setTextWrap(false, false);
    char all[768];  // the letters must have every character
    snprintf(all, sizeof(all), "%s%s%s", p.title, p.body, p.footer);
    const auto size = [&](int height) {
        const phone::Letters letters = phone::letters<1>(font, all, height);
        c.setFont(letters.font);
        c.setTextSize(letters.scale);
    };

    const bool oneLine = !strchr(p.body, '\n');
    const bool prompt = p.retro && oneLine;  // a listing goes without "> "
    const int width = c.width() - 18;
    const int big = oneLine && countChars(p.body) <= (p.retro ? 8 : 12) ? 2 : 1;
    // Below a short body of a terminal there may be a progress bar (y 126).
    const int bottom = *p.footer ? 190 : p.retro && oneLine && big == 1 && countChars(p.body) <= 16 ? 124 : c.height() - 4;
    wrap::Line head[2], lines[PAGE_LINES];

    int titlePx = px, indent = 0;
    wrap::Result t;
    while (true) {
        size(titlePx);
        indent = p.retro ? (int)c.textWidth("> ") : 0;
        t = wrap::words(p.title, width - indent, CharWidth{c}, head, 2);
        if (titlePx <= PAGE_MIN_PX || (!t.cut && !t.broken && t.count * titlePx <= 52)) break;
        --titlePx;
    }
    const int titleH = titlePx + titlePx / 8;
    c.setTextColor(dim);
    if (p.retro) drawLine(c, "> ", 2, 16, 18, titleH);
    for (int i = 0; i < t.count; ++i) drawLine(c, p.title + head[i].start, head[i].len, 16 + indent, 18 + i * titleH, titleH);

    const int top = 80;
    int bodyPx = big * px > 56 ? 56 : big * px, bodyH;
    wrap::Result r;
    while (true) {
        size(bodyPx);
        indent = prompt ? (int)c.textWidth("> ") : 0;
        bodyH = bodyPx + bodyPx / 8;
        r = wrap::words(p.body, width - indent - (p.retro ? bodyPx / 2 + 2 : 0), CharWidth{c}, lines, PAGE_LINES);
        const bool fits = !r.cut && !r.broken && top + r.count * bodyH <= bottom && (big == 1 || r.count <= 1);
        if (bodyPx <= PAGE_MIN_PX || fits) break;
        --bodyPx;
    }
    c.setTextColor(ink);
    if (prompt) drawLine(c, "> ", 2, 16, top, bodyH);
    int endX = 16 + indent;
    for (int i = 0; i < r.count; ++i) {
        endX = drawLine(c, p.body + lines[i].start, lines[i].len, 16 + indent, top + i * bodyH, bodyH);
    }
    p.cursorX = endX + 4;
    p.cursorY = top + (r.count > 0 ? r.count - 1 : 0) * bodyH + 2;
    p.cursorH = bodyPx;
    if (p.retro) c.fillRect(p.cursorX, p.cursorY, p.cursorH / 2, p.cursorH - 2, ink);

    if (*p.footer) {
        int footPx = px > 30 ? 30 : px;
        for (size(footPx); footPx > PAGE_MIN_PX && (int)c.textWidth(p.footer) > width; size(--footPx)) {}
        c.setTextColor(dim);
        drawLine(c, p.footer, strlen(p.footer), 16, 194, footPx + footPx / 8);
    }
    c.setTextWrap(true, false);
    c.setTextSize(1);
    c.setFont(&fonts::Font0);
}

}  // namespace screen
