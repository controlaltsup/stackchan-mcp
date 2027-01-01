// face_service.cpp
// Face on the LCD. Default: Stack-chan's own face (eyes, mouth, blinking,
// stickers) ported from the official M5Stack StackChan firmware, see
// avatar_face.h. With STACKCHAN_FACE_GIF=1 the old pixel-art GIF faces of
// stackchan-mcp come back instead.

#include "face_service.h"
#include "text_wrap.h"
#include "phone_letters.h"
#include "config_loader.h"  // so config.h can set STACKCHAN_FACE_GIF
#ifndef STACKCHAN_FACE_GIF
#define STACKCHAN_FACE_GIF 0
#endif
#if STACKCHAN_FACE_GIF
#include "gif_assets.h"
#include <AnimatedGIF.h>
#else
#include "avatar_face.h"
#include "owl_face.h"
#include "cat_face.h"
#include "otter_mini_face.h"
#include "squirrel_face.h"
#include "phone_banner.h"
#include "dance_service.h"
#include "jpeg_progressive.h"
#include "led_service.h"
#include "music_player.h"
#include "pet_service.h"
#include "pet_wear.h"
#include "pcm_stream_service.h"
#include "playback_service.h"
#endif
#include "idle_face.h"
#include "time_service.h"
#include <M5Unified.h>
#include <Preferences.h>
#include <SPIFFS.h>
#include <algorithm>
#include <atomic>
#include <string.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

// ── Engine state ───────────────────────────────────────────────────────────
// gif_changed = "draw the whole face again" (kept its old name for both styles).
static volatile bool  gif_changed        = false;
#if STACKCHAN_FACE_GIF
static AnimatedGIF gif;
static const uint8_t* current_gif_data   = nullptr;
static size_t         current_gif_len    = 0;
static int            gif_src_width      = 0;
static int            gif_src_height     = 0;
#endif
static SemaphoreHandle_t display_mutex    = nullptr;

// The HTTP server runs on the Arduino loop task while GIF rendering runs on
// core 1. A short preview gate and display mutex keep both from drawing at
// once, then force the newest face state to be redrawn when the preview ends.
static std::atomic<bool>     camera_preview_active{false};
static std::atomic<uint32_t> camera_preview_until_ms{0};
// Overlay id (23-dic): bumped by every overlay/preview, so a card can keep
// its own overlay on screen (extendOverlay) but never someone else's.
static std::atomic<uint32_t> overlay_gen{0};
// Boot splash: the face (and overlays) stay off until the Wi-Fi phase is over.
static std::atomic<bool>     boot_splash_active{true};
static std::atomic<uint32_t> boot_splash_release_ms{0};  // 0 = not released yet

static bool bootSplashHolding() {
    if (!boot_splash_active.load()) return false;
    const uint32_t release = boot_splash_release_ms.load();
    if (release != 0 && (int32_t)(millis() - release) >= 0) {
        boot_splash_active.store(false);
        gif_changed = true;  // draw the current face from scratch
        return false;
    }
    return true;
}

void endBootSplash(uint32_t delayMs) {
    if (!boot_splash_active.load() || boot_splash_release_ms.load() != 0) return;
    const uint32_t release = millis() + delayMs;
    boot_splash_release_ms.store(release ? release : 1);
}

// ── Face tracking ──────────────────────────────────────────────────────────
// Caption strip at the bottom of the face (17-dic): subtitles of what the
// robot says, or else a status line (pomodoro countdown). Written from the
// loop, read by the face task: guarded by a spinlock.
// Width of one character, for wrap::words().
template <typename Canvas>
struct CharWidth {
    Canvas& canvas;
    int operator()(const char* p, size_t n) const {
        char one[8] = "";
        if (n < sizeof(one)) memcpy(one, p, n);
        return (int)canvas.textWidth(one);
    }
};

static portMUX_TYPE s_captionMux = portMUX_INITIALIZER_UNLOCKED;
static char s_subtitle[192] = "";
static uint32_t s_subtitleUntilMs = 0;
static char s_statusLine[48] = "";
static volatile bool s_captionChanged = false;
static volatile uint8_t s_subtitleSizePct = 0;  // 0: not read from NVS yet

static uint8_t clampSubtitleSize(int pct) {
    if (pct < SUBTITLE_SIZE_MIN) return SUBTITLE_SIZE_MIN;
    if (pct > SUBTITLE_SIZE_MAX) return SUBTITLE_SIZE_MAX;
    return (uint8_t)pct;
}

uint8_t getSubtitleSizePct() {
    if (s_subtitleSizePct == 0) {
        uint8_t pct = SUBTITLE_SIZE_DEFAULT;
        Preferences prefs;
        if (prefs.begin("subs", true)) {
            pct = prefs.getUChar("size", SUBTITLE_SIZE_DEFAULT);
            prefs.end();
        }
        s_subtitleSizePct = clampSubtitleSize(pct);
    }
    return s_subtitleSizePct;
}

uint8_t setSubtitleSizePct(int pct) {
    const uint8_t kept = clampSubtitleSize(pct);
    s_subtitleSizePct = kept;
    Preferences prefs;
    if (prefs.begin("subs", false)) {
        prefs.putUChar("size", kept);
        prefs.end();
    }
    s_captionChanged = true;  // redraw the strip at the new size
    return kept;
}

// strlcpy that never leaves half a UTF-8 character (á, ñ…) at the end.
static void copyUtf8Text(char* dst, const char* src, size_t size) {
    strlcpy(dst, src ? src : "", size);
    const size_t len = strlen(dst);
    if (len + 1 < size) return;  // not cut
    size_t i = len;
    while (i > 0 && ((uint8_t)dst[i - 1] & 0xC0) == 0x80) --i;
    if (i > 0 && ((uint8_t)dst[i - 1] & 0xC0) == 0xC0) {
        const uint8_t lead = (uint8_t)dst[i - 1];
        const size_t need = lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : 2;
        if (len - (i - 1) < need) dst[i - 1] = '\0';
    }
}

void showSubtitle(const char* text, uint32_t durationMs) {
    char clean[sizeof(s_subtitle)];
    copyUtf8Text(clean, text, sizeof(clean));
    portENTER_CRITICAL(&s_captionMux);
    strlcpy(s_subtitle, clean, sizeof(s_subtitle));
    s_subtitleUntilMs = millis() + durationMs;
    if (s_subtitleUntilMs == 0) s_subtitleUntilMs = 1;
    portEXIT_CRITICAL(&s_captionMux);
    s_captionChanged = true;
}

// The phone notice: NOTICE_MARK + icon (as a digit) + text, so that it travels to the
// face task as one more caption.
static constexpr char NOTICE_MARK = '\x01';
static constexpr size_t CAPTION_SIZE = 332;  // the longest: a phone notice
static char s_notice[CAPTION_SIZE] = "";
static uint32_t s_noticeUntilMs = 0;
static volatile uint8_t s_phoneSizePct = 0;  // 0: not read from NVS yet

static uint8_t clampPhoneSize(int pct) {
    return pct < PHONE_SIZE_MIN ? PHONE_SIZE_MIN : pct > PHONE_SIZE_MAX ? PHONE_SIZE_MAX : (uint8_t)pct;
}

uint8_t getPhoneSizePct() {
    if (s_phoneSizePct == 0) {
        uint8_t pct = PHONE_SIZE_DEFAULT;
        Preferences prefs;
        if (prefs.begin("phone", true)) {
            pct = prefs.getUChar("size", PHONE_SIZE_DEFAULT);
            prefs.end();
        }
        s_phoneSizePct = clampPhoneSize(pct);
    }
    return s_phoneSizePct;
}

uint8_t setPhoneSizePct(int pct) {
    const uint8_t kept = clampPhoneSize(pct);
    s_phoneSizePct = kept;
    Preferences prefs;
    if (prefs.begin("phone", false)) {
        prefs.putUChar("size", kept);
        prefs.end();
    }
    s_captionChanged = true;  // redraw the notice at the new size
    return kept;
}

static volatile int8_t s_phoneFont = -1;  // -1: not read from NVS yet

static int phoneFont() {
    if (s_phoneFont < 0) {
        uint8_t font = phone::FONT_DEFAULT;
        Preferences prefs;
        if (prefs.begin("phone", true)) {
            font = prefs.getUChar("font", phone::FONT_DEFAULT);
            prefs.end();
        }
        s_phoneFont = font < phone::FONT_COUNT ? (int8_t)font : (int8_t)phone::FONT_DEFAULT;
    }
    return s_phoneFont;
}

const char* getPhoneFontName() { return phone::FONT_NAMES[phoneFont()]; }

bool setPhoneFont(const char* name) {
    const int font = phone::fontFromName(name);
    if (font < 0) return false;
    s_phoneFont = (int8_t)font;
    Preferences prefs;
    if (prefs.begin("phone", false)) {
        prefs.putUChar("font", (uint8_t)font);
        prefs.end();
    }
    s_captionChanged = true;
    return true;
}

void showPhoneNotice(const char* text, phone::Icon icon, uint32_t durationMs) {
    char clean[sizeof(s_notice)] = "";
    if (text[0]) {
        clean[0] = NOTICE_MARK;
        clean[1] = (char)('0' + icon);
        copyUtf8Text(clean + 2, text, sizeof(clean) - 2);
    }
    portENTER_CRITICAL(&s_captionMux);
    strlcpy(s_notice, clean, sizeof(s_notice));
    s_noticeUntilMs = millis() + durationMs;
    portEXIT_CRITICAL(&s_captionMux);
    s_captionChanged = true;
}

bool isPhoneNoticeShowing() {
    portENTER_CRITICAL(&s_captionMux);
    const bool showing = s_notice[0] && (int32_t)(millis() - s_noticeUntilMs) < 0;
    portEXIT_CRITICAL(&s_captionMux);
    return showing;
}

void setFaceStatusLine(const char* text) {
    char clean[sizeof(s_statusLine)];
    copyUtf8Text(clean, text, sizeof(clean));
    portENTER_CRITICAL(&s_captionMux);
    const bool same = strcmp(s_statusLine, clean) == 0;
    if (!same) strlcpy(s_statusLine, clean, sizeof(s_statusLine));
    portEXIT_CRITICAL(&s_captionMux);
    if (!same) s_captionChanged = true;
}

// Copy of what the strip should show now ("" = nothing).
static void currentCaption(char* out, size_t outLen) {
    portENTER_CRITICAL(&s_captionMux);
    const bool sub = s_subtitle[0] && s_subtitleUntilMs &&
                     (int32_t)(millis() - s_subtitleUntilMs) < 0;
    if (s_notice[0] && (int32_t)(millis() - s_noticeUntilMs) >= 0) s_notice[0] = '\0';
    strlcpy(out, s_notice[0] ? s_notice : sub ? s_subtitle : s_statusLine, outLen);
    portEXIT_CRITICAL(&s_captionMux);
}

static volatile WhaleFace currentFace = WHALE_CALM;
static volatile bool      isTalking   = false;
static volatile bool      isListening = false;  // recording what the person says
static volatile uint8_t   s_faceStyle = FACE_STYLE_OFFICIAL;
static volatile bool      s_faceRadioOn = false;
static std::atomic<uint8_t>  s_momentFace{WHALE_CALM};
static std::atomic<uint32_t> s_momentUntilMs{0};  // 0: none
static std::atomic<bool>     s_momentBoth{false};  // not only for the owl
static std::atomic<uint32_t> s_claudeUntilMs{0};   // 0: not working
static volatile bool         s_clockOn = true;
static volatile uint8_t      s_clockSizePct = CLOCK_SIZE_DEFAULT;

static uint8_t clampClockSize(int pct) {
    return pct < CLOCK_SIZE_MIN ? CLOCK_SIZE_MIN : pct > CLOCK_SIZE_MAX ? CLOCK_SIZE_MAX : (uint8_t)pct;
}

FaceStyle getFaceStyle() { return (FaceStyle)s_faceStyle; }
const char* getFaceStyleName() {
    const uint8_t style = s_faceStyle;
    return style == FACE_STYLE_SQUIRREL ? "squirrel" : style == FACE_STYLE_OTTER ? "otter" : style == FACE_STYLE_CAT ? "cat" : style == FACE_STYLE_OWL ? "owl" : "official";
}

static void loadFaceStyle() {
    Preferences prefs;
    if (!prefs.begin("face", true)) return;  // nothing saved yet
    const uint8_t style = prefs.getUChar("style", FACE_STYLE_OFFICIAL);
    if (style <= FACE_STYLE_SQUIRREL) s_faceStyle = style;
    s_clockOn = prefs.getUChar("clock", 1) != 0;
    s_clockSizePct = clampClockSize(prefs.getUChar("clockSize", CLOCK_SIZE_DEFAULT));
    prefs.end();
}

void setFaceStyle(FaceStyle style) {
    if (s_faceStyle == style) return;
    s_faceStyle = style;  // the face task notices the change by itself
    Preferences prefs;
    if (prefs.begin("face", false)) {
        prefs.putUChar("style", style);
        prefs.end();
    }
}

void showFaceMoment(WhaleFace face, uint32_t durationMs, bool bothStyles) {
    if (s_faceStyle == FACE_STYLE_OFFICIAL && !bothStyles) return;
    const uint32_t until = millis() + durationMs;
    s_momentFace.store(face);
    s_momentBoth.store(bothStyles);
    s_momentUntilMs.store(until ? until : 1);
}

void setFaceClock(bool on) {
    if (s_clockOn == on) return;
    s_clockOn = on;  // the face task notices the change by itself
    Preferences prefs;
    if (prefs.begin("face", false)) {
        prefs.putUChar("clock", on ? 1 : 0);
        prefs.end();
    }
}
bool isFaceClockOn() { return s_clockOn; }

uint8_t getFaceClockSizePct() { return s_clockSizePct; }
uint8_t setFaceClockSizePct(int pct) {
    const uint8_t kept = clampClockSize(pct);
    if (s_clockSizePct == kept) return kept;
    s_clockSizePct = kept;  // the face task notices the change by itself
    Preferences prefs;
    if (prefs.begin("face", false)) {
        prefs.putUChar("clockSize", kept);
        prefs.end();
    }
    return kept;
}

bool isClaudeWorking() {
    const uint32_t until = s_claudeUntilMs.load();
    if (!until) return false;
    if ((int32_t)(millis() - until) < 0) return true;
    uint32_t expected = until;  // over: forget it, or it comes back when millis() wraps
    s_claudeUntilMs.compare_exchange_strong(expected, 0);
    return false;
}

void setClaudeWorking(uint32_t durationMs, bool done) {
    const bool was = isClaudeWorking();
    const uint32_t until = millis() + durationMs;
    s_claudeUntilMs.store(durationMs == 0 ? 0 : (until ? until : 1));
    const WhaleFace face = currentFace;
    if (durationMs == 0 && done && was && (face == WHALE_CALM || face == WHALE_SLEEPY) &&
        !isSleepMode() && !isQuietHours()) {
        showFaceMoment(WHALE_HAPPY, 4000, true);
    }
}

void setFaceRadioOn(bool on) { s_faceRadioOn = on; }

// The closest face of the official style for the ones only the owl has.
static WhaleFace officialFace(WhaleFace face) {
    switch (face) {
        case WHALE_WINK_LEFT:
        case WHALE_WINK_RIGHT:
        case WHALE_PLAYFUL:
        case WHALE_GROOVE:
        case WHALE_FULL:     return WHALE_HAPPY;
        case WHALE_YAWN:
        case WHALE_CHARGING: return WHALE_SLEEPY;
        case WHALE_GRUMPY:   return WHALE_POUTY;
        case WHALE_HOT:      return WHALE_THINKING;
        case WHALE_LOW:      return WHALE_SAD;
        case WHALE_BLINK:
        case WHALE_SURPRISED:
        case WHALE_CURIOUS:
        case WHALE_LOOKING:  return WHALE_CALM;
        default:             return face;
    }
}
static uint32_t  faceCommandRevision = 0;

#if STACKCHAN_FACE_GIF
// ── GIF asset table ────────────────────────────────────────────────────────
struct GifAsset { const uint8_t* data; size_t len; };

static const GifAsset GIF_ASSETS[] = {
    { face_gif_calm,    face_gif_calm_len    },  // WHALE_CALM    = 0
    { face_gif_thinking,face_gif_thinking_len},  // WHALE_THINKING = 1
    { face_gif_happy,   face_gif_happy_len   },  // WHALE_HAPPY   = 2
    { face_gif_sleepy,  face_gif_sleepy_len  },  // WHALE_SLEEPY  = 3
    { face_gif_shy,     face_gif_shy_len     },  // WHALE_SHY     = 4
    { face_gif_smug,    face_gif_smug_len    },  // WHALE_SMUG    = 5
    { face_gif_pouty,   face_gif_pouty_len   },  // WHALE_POUTY   = 6
};
static const int NUM_GIF_ASSETS = 7;

// ── GIFDraw callback ───────────────────────────────────────────────────────
// Called once per scanline of each frame.
// pDraw->iX, iY: frame's top-left offset on the canvas
// pDraw->y:      current scanline index within this frame (0 = frame top)
// pDraw->iWidth: pixel width of this frame
// pDraw->pPalette: uint16_t* RGB565 LE palette (256 entries max)
// pDraw->pPixels: uint8_t* palette indices for this scanline
//
// GIF is 192x192 — display 1:1, centered on the 320x240 screen.
// Color note: ILI9342 (CoreS3 LCD) is configured in BGR mode via MADCTL.
// M5GFX::pushImage(uint16_t*, _swapBytes=false) passes data straight to SPI
// as swap565_t (big-endian on wire). ILI9342 then interprets the incoming
// 16-bit word as [B4..B0][G5..G0][R4..R0] due to BGR mode. To compensate,
// we swap the R and B fields of the RGB565_LE palette value before buffering.
// Formula: color = ((c & 0x1F) << 11) | (c & 0x07E0) | (c >> 11)
// Scale factor: 240 / 192 = 1.25 — fills screen height nicely.
// We use fixed-point: scale_num=5, scale_den=4 (= 1.25x).
#define SCALE_NUM 5
#define SCALE_DEN 4

#endif  // STACKCHAN_FACE_GIF

static bool previewDeadlineReached(uint32_t now, uint32_t deadline) {
    return static_cast<int32_t>(now - deadline) >= 0;
}

static bool takeDisplay(TickType_t timeout) {
    return display_mutex == nullptr || xSemaphoreTake(display_mutex, timeout) == pdTRUE;
}

static void releaseDisplay() {
    if (display_mutex != nullptr) {
        xSemaphoreGive(display_mutex);
    }
}

void dismissOverlay() {
    if (camera_preview_active.load()) camera_preview_until_ms.store(millis());
}

bool isFaceOverlayActive() {
    return camera_preview_active.load();
}

bool lockDisplayBus(uint32_t timeoutMs) {
    if (!takeDisplay(pdMS_TO_TICKS(timeoutMs))) return false;
    M5.Display.waitDMA();  // the LCD transfer must be over before SPI is reused
    return true;
}

void unlockDisplayBus() {
    releaseDisplay();
}

#if STACKCHAN_FACE_GIF
static void GIFDraw(GIFDRAW* pDraw) {
    int srcW = pDraw->iWidth;
    int srcH = gif_src_height;

    // Scaled dimensions
    int dstW = srcW * SCALE_NUM / SCALE_DEN;
    int dstH = srcH * SCALE_NUM / SCALE_DEN;

    // Center on display
    int xOff = (320 - dstW) / 2;
    if (xOff < 0) xOff = 0;
    int yOff = (240 - dstH) / 2;
    if (yOff < 0) yOff = 0;

    // Source scanline Y
    int srcY = pDraw->iY + pDraw->y;

    uint8_t*  src     = pDraw->pPixels;
    uint16_t* palette = pDraw->pPalette;
    bool      hasTrans = (pDraw->ucHasTransparency != 0);
    uint8_t   transIdx = pDraw->ucTransparent;

    // Build scaled output line (nearest neighbor)
    uint16_t lineBuf[320];
    int outW = (dstW <= 320) ? dstW : 320;

    for (int dx = 0; dx < outW; dx++) {
        int sx = dx * SCALE_DEN / SCALE_NUM;  // reverse map to source
        if (sx >= srcW) sx = srcW - 1;
        uint8_t idx = src[sx];
        if (hasTrans && idx == transIdx) {
            lineBuf[dx] = 0x0000;
        } else {
            lineBuf[dx] = palette[idx];
        }
    }

    // Each source scanline maps to SCALE_NUM/SCALE_DEN destination rows
    // Write multiple rows for this source line
    int destY_start = yOff + srcY * SCALE_NUM / SCALE_DEN;
    int destY_end   = yOff + (srcY + 1) * SCALE_NUM / SCALE_DEN;

    M5.Display.setSwapBytes(true);
    for (int dy = destY_start; dy < destY_end && dy < 240; dy++) {
        if (dy >= 0) {
            M5.Display.pushImage(xOff, dy, outW, 1, lineBuf);
        }
    }
    M5.Display.setSwapBytes(false);
}
#endif  // STACKCHAN_FACE_GIF

#if STACKCHAN_FACE_GIF
// ── Animation task ─────────────────────────────────────────────────────────
static void faceTask(void* param) {
    // GIF_PALETTE_RGB565_LE: palette entries are standard little-endian RGB565.
    // The GIFDraw callback applies an R5<->B5 swap to compensate for ILI9342 BGR mode.
    gif.begin(GIF_PALETTE_RGB565_LE);

    while (true) {
        if (bootSplashHolding()) {  // Wi-Fi toast / portal own the screen
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        if (camera_preview_active.load()) {
            const uint32_t deadline = camera_preview_until_ms.load();
            if (!previewDeadlineReached(millis(), deadline)) {
                vTaskDelay(pdMS_TO_TICKS(25));
                continue;
            }

            camera_preview_active.store(false);
            gif_changed = true;
        }

        if (gif_changed) {
            gif.close();

            if (!takeDisplay(portMAX_DELAY)) {
                vTaskDelay(pdMS_TO_TICKS(25));
                continue;
            }

            // A preview may have started while this task was waiting for the
            // display. Leave the GIF closed and retry after the preview.
            if (camera_preview_active.load()) {
                releaseDisplay();
                continue;
            }

            M5.Display.fillScreen(TFT_BLACK);

            if (current_gif_data != nullptr) {
                // openFLASH is the correct call for PROGMEM / flash-resident data.
                int ok = gif.openFLASH((uint8_t*)current_gif_data,
                                       (int)current_gif_len,
                                       GIFDraw);
                if (ok) {
                    gif_src_width  = gif.getCanvasWidth();
                    gif_src_height = gif.getCanvasHeight();
                    Serial.printf("[FACE] GIF opened: %dx%d\n",
                                  gif_src_width, gif_src_height);
                } else {
                    Serial.printf("[FACE] GIF open failed (err %d)\n",
                                  gif.getLastError());
                }
            }
            gif_changed = false;
            releaseDisplay();
        }

        if (current_gif_data != nullptr) {
            if (!takeDisplay(portMAX_DELAY)) {
                vTaskDelay(pdMS_TO_TICKS(25));
                continue;
            }

            // Recheck after acquiring the display so a camera preview cannot
            // be immediately overwritten by a GIF frame.
            if (camera_preview_active.load()) {
                releaseDisplay();
                continue;
            }

            // Draw the frame without sleeping inside playFrame(), then wait for
            // the frame delay with the display lock released. playFrame(true)
            // slept while holding the lock, so other lock users (SD card on
            // the same SPI bus, Wi-Fi screens) almost never got it.
            int frameDelayMs = 0;
            const uint32_t frameStart = millis();
            int frameResult = gif.playFrame(false, &frameDelayMs);
            if (frameResult == 0) {
                // End of animation — reset to loop.
                gif.reset();
            }
            releaseDisplay();
            const int32_t remaining = frameDelayMs - (int32_t)(millis() - frameStart);
            vTaskDelay(pdMS_TO_TICKS(remaining > 10 ? remaining : 10));
        } else {
            vTaskDelay(pdMS_TO_TICKS(50));
        }
    }
}
#else
// ── Stack-chan face task ───────────────────────────────────────────────────
// Draws into a full-screen sprite in PSRAM and pushes it only when something
// changed (blink, breathing, glance, mouth, sticker): a few times a second.
static void applyFaceToAvatar(avatar::Face& f, WhaleFace face, bool talking) {
    using avatar::Deco;
    using avatar::Emotion;
    f.talking = talking;
    f.mouthTilt = 0;
    face = officialFace(face);
    // Speaking keeps the face it was given (so the duo dialogue can speak
    // happy, angry, sad...) and only adds the moving mouth. "thinking" is the
    // automatic busy face, so while talking it becomes plain calm eyes.
    if (talking && face == WHALE_THINKING) face = WHALE_CALM;
    switch (face) {
        case WHALE_THINKING: f.setEmotion(Emotion::Doubt);   f.setDeco(Deco::Sweat); break;
        case WHALE_HAPPY:    f.setEmotion(Emotion::Happy);   f.setDeco(Deco::Heart); break;
        case WHALE_SLEEPY:   f.setEmotion(Emotion::Sleepy);  f.setDeco(Deco::None);  break;
        case WHALE_SHY:      f.setEmotion(Emotion::Happy);   f.setDeco(Deco::Shy);   break;
        case WHALE_SMUG:     f.setEmotion(Emotion::Doubt);   f.setDeco(Deco::None);  f.mouthTilt = -60; break;
        case WHALE_POUTY:    f.setEmotion(Emotion::Angry);   f.setDeco(Deco::Angry); break;
        case WHALE_SAD:      f.setEmotion(Emotion::Sad);     f.setDeco(Deco::None);  break;
        case WHALE_DIZZY:    f.setEmotion(Emotion::Neutral); f.setDeco(Deco::Dizzy); break;
        case WHALE_CALM:
        default:             f.setEmotion(Emotion::Neutral); f.setDeco(Deco::None);  break;
    }
}

// ── Owl style (30-dic) ─────────────────────────────────────────────────────
// Owl mood for each WhaleFace, in the order of the enum.
static const owl::Mood OWL_MOOD[WHALE_FACE_COUNT] = {
    owl::AWAKE, owl::FOCUSED, owl::HAPPY, owl::ASLEEP, owl::LOVE, owl::SIDE_EYE,
    owl::ANGRY, owl::SAD, owl::DIZZY,
    owl::WINK_LEFT, owl::WINK_RIGHT, owl::BLINK_TWICE, owl::SURPRISED, owl::YAWN,
    owl::CURIOUS, owl::LOOKING, owl::PLAYFUL, owl::GRUMPY, owl::HOT, owl::GROOVE,
    owl::CHARGING, owl::LOW_BATTERY, owl::FULL,
};

// What the owl shows for the current face and what the robot is doing.
// Face task only.
static owl::Mood owlMoodFor(WhaleFace wanted, bool talking, uint32_t now, bool restart) {
    static uint32_t nextIdleMs = 0, idleUntilMs = 0;
    static uint8_t idleTurn = 0;
    static uint32_t sleepySinceMs = 0;
    if (restart) {  // back from the official style: forget the old times
        nextIdleMs = idleUntilMs = sleepySinceMs = 0;
        s_momentUntilMs.store(0);
    }
    if (wanted != WHALE_SLEEPY) sleepySinceMs = 0;

    const uint32_t until = s_momentUntilMs.load();
    if (until) {
        if ((int32_t)(now - until) >= 0) {
            uint32_t expected = until;
            s_momentUntilMs.compare_exchange_strong(expected, 0);
        } else if (!isListening) {
            return OWL_MOOD[s_momentFace.load()];
        }
    }
    if (wanted == WHALE_THINKING) {  // the automatic "busy" face
        if (isMusicPlaying() || (s_faceRadioOn && isPcmStreamActive())) return owl::GROOVE;
        if (talking) return owl::AWAKE;
        return isListening ? owl::CURIOUS : owl::FOCUSED;
    }
    if (wanted == WHALE_HAPPY && isDancing()) return owl::PLAYFUL;
    if (wanted == WHALE_SLEEPY && !isSleepMode()) {  // a yawn, then asleep
        if (sleepySinceMs == 0) sleepySinceMs = now ? now : 1;
        if (now - sleepySinceMs < owl::YAWN_MS) return owl::YAWN;
    }
    if (wanted == WHALE_CALM && !talking) {  // a gesture now and then
        static const struct { owl::Mood mood; uint16_t ms; } IDLE[] = {
            {owl::WINK_LEFT, 900}, {owl::LOOKING, 3200}, {owl::BLINK_TWICE, 700},
            {owl::CURIOUS, 2200}, {owl::WINK_RIGHT, 900},
        };
        static const uint8_t IDLE_COUNT = sizeof(IDLE) / sizeof(IDLE[0]);
        if (nextIdleMs == 0) nextIdleMs = now + 6000;
        if ((int32_t)(now - nextIdleMs) >= 0) {
            idleTurn = (uint8_t)((idleTurn + 1) % IDLE_COUNT);
            idleUntilMs = now + IDLE[idleTurn].ms;
            nextIdleMs = idleUntilMs + 6000 + esp_random() % 9000;
        }
        if (idleUntilMs) {
            if ((int32_t)(now - idleUntilMs) < 0) return IDLE[idleTurn].mood;
            idleUntilMs = 0;
        }
    } else {
        nextIdleMs = idleUntilMs = 0;
    }
    return OWL_MOOD[wanted];
}

// Red in the original drawings: blue on David, pink on Leti (the owner's rule).
static uint32_t owlSignal() {
    const char* name = getRobotName();
    if (strcmp(name, "David") == 0) return owl::SIGNAL_BLUE;
    if (strcmp(name, "Leti") == 0) return owl::SIGNAL_PINK;
    return owl::SIGNAL_RED;
}

// The face to draw for `current`: a resting one looks focused while Claude works,
// and a moment for both styles covers it (the owl shows its moments by itself).
static WhaleFace faceToDraw(WhaleFace current, bool talking, uint32_t now, bool isOwl) {
    if (!isOwl) {
        const uint32_t until = s_momentUntilMs.load();
        if (until && (int32_t)(now - until) >= 0) {
            uint32_t expected = until;
            s_momentUntilMs.compare_exchange_strong(expected, 0);
        } else if (until && s_momentBoth.load() && !isListening) {
            return (WhaleFace)s_momentFace.load();
        }
    }
    if (!talking && (current == WHALE_CALM || current == WHALE_SLEEPY) && isClaudeWorking() &&
        !isSleepMode() && !isQuietHours()) {
        return WHALE_THINKING;
    }
    return current;
}

// What goes over the face: clothes, a churu, the clock.
struct FaceExtras {
    uint8_t wear = pet::WEAR_NONE;
    int churu = -1;    // 0-60 while it eats
    int minute = -1;   // of the day; -1: no clock
    int clockPx = 0, clockFont = 0;
    bool operator!=(const FaceExtras& o) const {
        return wear != o.wear || churu != o.churu || minute != o.minute || clockPx != o.clockPx || clockFont != o.clockFont;
    }
};

static FaceExtras currentExtras() {
    FaceExtras x;
    x.wear = petWearNow();
    const float t = petChuruProgress();
    if (t >= 0.0f) x.churu = (int)(t * 60.0f);
    int h, m;
    if (s_clockOn && localClock(&h, &m)) x.minute = h * 60 + m;
    x.clockPx = 16 * s_clockSizePct / 100;
    x.clockFont = phoneFont();
    return x;
}

static void drawExtras(M5Canvas& canvas, const FaceExtras& x, const avatar::Face& face, const owl::Face& owlFace,
                       bool isOwl, uint8_t style, bool caption) {
    // The other animals wear their hats a little lower than the owl, between the ears.
    const int brim = style == FACE_STYLE_CAT ? 46 : style == FACE_STYLE_OTTER ? 46 : style == FACE_STYLE_SQUIRREL ? 46 : 52;
    // The squirrel's face hangs lower: so do its neck and its mouth.
    const bool isSquirrel = style == FACE_STYLE_SQUIRREL;
    const pet::Place place = isOwl ? pet::Place{160 + owlFace.shake, owlFace.y - brim, isSquirrel ? 198 : 186}
                                   : pet::Place{160, 72 + avatar::mapRange(face.breath, -100, 100, -16, 16), 190};
    // With headphones on there is no room for a hat.
    const bool phones = isOwl && owlFace.mood == owl::GROOVE;
    if (!(phones && pet::onHead(x.wear))) pet::drawWear(canvas, x.wear, place, owlSignal());
    if (x.churu >= 0) pet::drawChuru(canvas, place.x, isOwl ? owlFace.y + (isSquirrel ? 72 + squirrel::lower(owlFace) : style == FACE_STYLE_OWL ? 56 : 68) : 146, x.churu / 60.0f);
    if (x.minute >= 0 && !caption) {
        char text[8];
        snprintf(text, sizeof(text), "%02d:%02d", x.minute / 60, x.minute % 60);
        const phone::Letters letters = phone::letters(x.clockFont, text, x.clockPx);
        canvas.setFont(letters.font);
        canvas.setTextSize(letters.scale);
        canvas.setTextColor(canvas.color565(0x9A, 0x9A, 0xA4));
        // A big one makes room for the hanging end of the scarf (right of the middle).
        const int half = canvas.textWidth(text) / 2;
        const int cx = x.wear == pet::WEAR_SCARF ? min<int>(canvas.width() / 2, place.x + 30 - half) : canvas.width() / 2;
        canvas.setTextDatum(textdatum_t::baseline_center);
        canvas.drawString(text, cx, canvas.height() - 4 - x.clockPx / 10);
        canvas.setTextSize(1);
        canvas.setTextDatum(textdatum_t::top_left);
        canvas.setFont(&fonts::Font0);
    }
}

// The strip at the bottom: a phone notice, a subtitle or the status line. Drawn
// once per text into `strip`, which is then copied under every picture, so a
// long text does not slow the face down. No memory: no strip.
static void drawCaption(M5Canvas& strip, int width, const char* caption) {
    // The height depends on the text: measure on a tiny sprite as wide as the screen.
    if (!strip.createSprite(width, 1)) return;
    strip.setTextDatum(textdatum_t::top_left);
    if (caption[0] == NOTICE_MARK && caption[1]) {
        const phone::Icon icon = (phone::Icon)(caption[1] - '0');
        const char* text = caption + 2;
        const int px = 16 * getPhoneSizePct() / 100;
        const phone::Letters letters = phone::letters(phoneFont(), text, px);
        strip.setFont(letters.font);
        const phone::Layout layout = phone::fitNotice(strip, text, px, letters.scale);
        if (strip.createSprite(width, layout.height)) {
            const uint32_t rgb = owlSignal();
            phone::drawNotice(strip, layout, text, icon,
                              strip.color565((rgb >> 16) & 0xFF, (rgb >> 8) & 0xFF, rgb & 0xFF),
                              (uint16_t)TFT_WHITE, (uint16_t)TFT_BLACK);
        }
    } else {
        // White on black. 16 px font scaled by the size chosen in /status (19-dic;
        // default 105 %). The PC sends long sentences in pieces of about two
        // lines; a third one is for words that no longer fit in them.
        const float scale = getSubtitleSizePct() / 100.0f;
        const int lineH = (int)(16.0f * scale + 0.99f);
        strip.setFont(&fonts::efontJA_16);  // accents, ñ, ¿ ¡
        strip.setTextSize(scale);
        wrap::Line lines[5];  // five for a Morse message: the text, and its code below
        const int count = wrap::words(caption, width - 12, CharWidth<M5Canvas>{strip}, lines,
                                      strchr(caption, '\n') ? 5 : 3).count;
        if (strip.createSprite(width, (count > 2 ? count : 2) * lineH + 8)) {
            strip.fillScreen(TFT_BLACK);
            strip.setTextColor(TFT_WHITE, TFT_BLACK);
            strip.setTextWrap(false, false);
            for (int i = 0; i < count; ++i) {
                strip.setCursor(6, 4 + i * lineH);
                strip.write((const uint8_t*)caption + lines[i].start, lines[i].len);
            }
        }
    }
    strip.setTextSize(1);
    strip.setFont(&fonts::Font0);  // the notice letters may be unloaded later
}

static void faceTask(void* param) {
    (void)param;
    static avatar::Face face;
    static owl::Face owlFace;
    owlFace.seed = (uint32_t)esp_random() | 1u;
    uint8_t shownStyle = s_faceStyle;
    uint32_t owlFrameMs = 0;
    face.seed = (uint32_t)esp_random() | 1u;
    M5Canvas canvas(&M5.Display);
    canvas.setColorDepth(16);
    canvas.setPsram(true);
    if (canvas.createSprite(M5.Display.width(), M5.Display.height()) == nullptr) {
        Serial.println("[FACE] No memory for the face sprite; face disabled");
        vTaskDelete(nullptr);
        return;
    }
    WhaleFace shownFace = WHALE_CALM;
    bool shownTalking = false;
    bool first = true;
    char caption[CAPTION_SIZE] = "";
    char shownCaption[CAPTION_SIZE] = "";
    M5Canvas strip(&canvas);  // the caption already drawn
    strip.setColorDepth(16);
    strip.setPsram(true);
    FaceExtras shownExtras;
    getSubtitleSizePct();  // read the saved sizes once, before drawing
    getPhoneSizePct();
    phoneFont();

    while (true) {
        if (bootSplashHolding()) {  // Wi-Fi toast / portal own the screen
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        if (camera_preview_active.load()) {
            const uint32_t deadline = camera_preview_until_ms.load();
            if (!previewDeadlineReached(millis(), deadline)) {
                vTaskDelay(pdMS_TO_TICKS(25));
                continue;
            }
            camera_preview_active.store(false);
            gif_changed = true;
        }

        const uint8_t style = s_faceStyle;
        const bool talking = isTalking || isPlaybackActive() || isPcmStreamActive();
        const WhaleFace wanted = faceToDraw(currentFace, talking, millis(), style != FACE_STYLE_OFFICIAL);
        bool dirty = false;
        if (style != shownStyle) {
            shownStyle = style;
            owlFace.started = false;  // its timers stood still
            dirty = true;
        }
        const bool isCat = style == FACE_STYLE_CAT;
        const bool isOtter = style == FACE_STYLE_OTTER;
        const bool isSquirrel = style == FACE_STYLE_SQUIRREL;
        // The cat, the otter and the squirrel are the owl with another drawing.
        const bool isOwl = isCat || isOtter || isSquirrel || style == FACE_STYLE_OWL;
        if (first || wanted != shownFace || talking != shownTalking) {
            applyFaceToAvatar(face, wanted, talking);
            shownFace = wanted;
            shownTalking = talking;
            first = false;
            dirty = true;
        }
        if (gif_changed) {
            gif_changed = false;
            dirty = true;
        }
        const FaceExtras extras = currentExtras();
        if (extras != shownExtras) {
            shownExtras = extras;
            dirty = true;
        }
        if (!isOwl) {
            if (face.tick(millis())) dirty = true;
        } else {
            // The owl moves all the time: 15 pictures a second at most, and few
            // while there is sound, because the LCD shares its bus with the SD
            // card and its core with the audio. Only changes are drawn.
            const uint32_t now = millis();
            const uint32_t every = isSleepMode() ? 1000
                                 : (talking || isMusicPlaying()) ? 180
                                 : wanted == WHALE_SLEEPY ? 200
                                 : wanted == WHALE_THINKING ? 120 : 66;
            if (dirty || now - owlFrameMs >= every) {
                owlFrameMs = now;
                owlFace.talking = talking;
                owlFace.signal = owlSignal();
                owlFace.drop = pet::onHead(extras.wear) ? 22 : 0;
                if (owlFace.update(owlMoodFor(wanted, talking, now, !owlFace.started), now)) dirty = true;
            }
        }
        currentCaption(caption, sizeof(caption));
        if (s_captionChanged || strcmp(caption, shownCaption) != 0) {
            s_captionChanged = false;
            strlcpy(shownCaption, caption, sizeof(shownCaption));
            strip.deleteSprite();
            if (shownCaption[0]) drawCaption(strip, canvas.width(), shownCaption);
            dirty = true;
        }

        if (dirty) {
            if (isSquirrel) squirrel::draw(canvas, owlFace);
            else if (isOtter) otter_mini::draw(canvas, owlFace);
            else if (isCat) cat::draw(canvas, owlFace);
            else if (isOwl) owl::draw(canvas, owlFace);
            else avatar::draw(canvas, face, canvas.width(), canvas.height());
            drawExtras(canvas, shownExtras, face, owlFace, isOwl, style, strip.getBuffer() != nullptr);
            if (strip.getBuffer()) strip.pushSprite(0, canvas.height() - strip.height());
            if (takeDisplay(pdMS_TO_TICKS(200))) {
                // A preview may have started while this task was waiting.
                if (!camera_preview_active.load()) {
                    canvas.pushSprite(&M5.Display, 0, 0);
                    M5.Display.waitDMA();
                } else {
                    gif_changed = true;
                }
                releaseDisplay();
            } else {
                gif_changed = true;  // try again next round
            }
        }
        vTaskDelay(pdMS_TO_TICKS(33));
    }
}
#endif  // STACKCHAN_FACE_GIF

// ── Internal helpers ───────────────────────────────────────────────────────
static void switchToFace(WhaleFace face) {
    if (face < 0 || face >= WHALE_FACE_COUNT) face = WHALE_CALM;
    currentFace      = face;
#if STACKCHAN_FACE_GIF
    WhaleFace gifFace = officialFace(face);
    if (gifFace == WHALE_SAD) gifFace = WHALE_POUTY;        // no GIF for these two
    if (gifFace == WHALE_DIZZY) gifFace = WHALE_THINKING;
    current_gif_data = GIF_ASSETS[gifFace].data;
    current_gif_len  = GIF_ASSETS[gifFace].len;
    gif_changed      = true;
#endif
    // The Stack-chan face task notices the change by itself.
}

// ── Public API ─────────────────────────────────────────────────────────────

void initFace() {
    // SPIFFS is used by other services (http_server, etc.) — mount it here.
#if STACKCHAN_SR_ENABLED
    // partitions_sr.csv has two data/spiffs partitions; the ESP-SR "model"
    // one comes first. Mount ours by label so format-on-fail can never hit
    // (and erase) the speech models.
    if (!SPIFFS.begin(true, "/spiffs", 10, "spiffs")) {
#else
    if (!SPIFFS.begin(true)) {
#endif
        Serial.println("[FACE] SPIFFS mount failed!");
    } else {
        Serial.println("[FACE] SPIFFS mounted");
    }

    // Set the initial face before starting the task.
#if STACKCHAN_FACE_GIF
    current_gif_data = GIF_ASSETS[WHALE_CALM].data;
    current_gif_len  = GIF_ASSETS[WHALE_CALM].len;
#endif
    gif_changed      = true;
    currentFace      = WHALE_CALM;
    loadFaceStyle();

    display_mutex = xSemaphoreCreateMutex();
    if (display_mutex == nullptr) {
        Serial.println("[FACE] Display mutex allocation failed; camera preview disabled");
    }

    // Spawn animation task on core 1 (core 0 handles WiFi/BT).
    xTaskCreatePinnedToCore(faceTask, "face_gif", 8192, nullptr, 1, nullptr, 1);

#if STACKCHAN_FACE_GIF
    Serial.println("[FACE] GIF face service started");
#else
    Serial.println("[FACE] Stack-chan face service started");
#endif
    Serial.printf("[FACE] Free heap: %u  Free PSRAM: %u\n",
                  ESP.getFreeHeap(), ESP.getFreePsram());
}

void setFaceExpression(FaceExpression expr) {
    WhaleFace target;

    switch (expr) {
        case FACE_IDLE:
            target    = WHALE_CALM;
            isTalking = false;
            break;
        case FACE_LISTENING:
            target    = WHALE_THINKING;
            isTalking = false;
            break;
        case FACE_PLAYING:
            // Auto-face: any activity (including speaking) shows "thinking".
            target    = WHALE_THINKING;
            isTalking = true;
            break;
        case FACE_THINKING:
            target    = WHALE_THINKING;
            isTalking = false;
            break;
        case FACE_HAPPY:
            target    = WHALE_HAPPY;
            isTalking = false;
            break;
        default:
            target    = WHALE_CALM;
            isTalking = false;
            break;
    }

    isListening = expr == FACE_LISTENING;
    ++faceCommandRevision;
    if (target != currentFace) {
        switchToFace(target);
    }
}

void setMouthOpen(float ratio) {
    // Lip sync disabled for AnimatedGIF faces — pixel art has no mouth
    // animation, and switching GIFs causes visible flicker (close + open + redraw).
    // Keep the function signature for API compatibility.
    (void)ratio;
}

void setWhaleFace(WhaleFace face) {
    isTalking = false;
    isListening = false;
    ++faceCommandRevision;
    switchToFace(face);
}

const char* getCurrentFaceName() {
    return whaleFaceName(currentFace);
}

uint32_t getFaceCommandRevision() {
    return faceCommandRevision;
}

// UTF-8 characters (not bytes), so "20.9°C 62%" counts as 10.
static size_t utf8Chars(const char* s) {
    size_t n = 0;
    for (; s && *s; ++s) {
        if (((uint8_t)*s & 0xC0) != 0x80) ++n;
    }
    return n;
}

// Prints `text` from x, y in the current font, going on to the next line by
// whole words. The cursor stays after the last one.
static void printWords(const char* text, int x, int y) {
    if (!text) text = "";
    wrap::Line lines[12];
    const int count = wrap::words(text, M5.Display.width() - x - 2, CharWidth<M5GFX>{M5.Display}, lines, 12).count;
    M5.Display.setTextWrap(false, false);
    M5.Display.setCursor(x, y);
    for (int i = 0; i < count; ++i) {
        M5.Display.setCursor(x, y + i * M5.Display.fontHeight());
        M5.Display.write((const uint8_t*)text + lines[i].start, lines[i].len);
    }
    M5.Display.setTextWrap(true, false);
}

// The same after a "> ", with the next lines under the first word.
static void printPrompt(const char* text, int x, int y) {
    M5.Display.setCursor(x, y);
    M5.Display.print("> ");
    printWords(text, x + M5.Display.textWidth("> "), y);
}

// The one overlay style (NFC/RFID cards, gestures, Ambiente, voice; the boot
// banner has its own terminal look): navy background, yellow title, white body; a short single-line
// body is drawn twice as large. Caller holds the display lock.
static void drawOverlay(const char* title, const char* body) {
    M5.Display.fillScreen(TFT_NAVY);
    M5.Display.setTextColor(TFT_WHITE, TFT_NAVY);
    M5.Display.setTextWrap(true, false);
    M5.Display.setFont(&fonts::efontJA_24);  // covers accents, ñ and °
    M5.Display.setTextSize(1);
    M5.Display.setTextDatum(textdatum_t::top_left);
    M5.Display.setTextColor(TFT_YELLOW, TFT_NAVY);
    printWords(title, 16, 20);
    M5.Display.setTextColor(TFT_WHITE, TFT_NAVY);
    const bool big = body && !strchr(body, '\n') && utf8Chars(body) <= 12;
    M5.Display.setTextSize(big ? 2 : 1);
    printWords(body, 16, 80);
    M5.Display.setTextSize(1);
}

bool showTextOverlay(const char* title, const char* body, uint32_t durationMs) {
    if (display_mutex == nullptr || bootSplashHolding()) {
        return false;
    }
    // Setting the flag first makes the face task let go of the display.
    const bool wasActive = camera_preview_active.load();
    overlay_gen.fetch_add(1);
    camera_preview_until_ms.store(millis() + durationMs);
    camera_preview_active.store(true);
    if (!takeDisplay(pdMS_TO_TICKS(1000))) {
        // Do not end a preview/overlay that was already on screen.
        if (!wasActive) {
            camera_preview_active.store(false);
            gif_changed = true;
        }
        return false;
    }
    camera_preview_until_ms.store(millis() + durationMs);  // full time after the wait
    drawOverlay(title, body);
    M5.Display.setFont(&fonts::Font0);
    releaseDisplay();
    return true;
}

// Retro overlay (23-dic): the boot banner's PC terminal look (black
// background, phosphor-green text, "> " prompts, block cursor) for cards
// and the SD card listing. Caller holds the display lock.
static void drawRetroOverlay(const char* title, const char* body) {
    const uint16_t green = M5.Display.color565(0x33, 0xFF, 0x33);
    const uint16_t dimGreen = M5.Display.color565(0x1A, 0x99, 0x1A);
    M5.Display.fillScreen(TFT_BLACK);
    M5.Display.setTextWrap(true, false);
    M5.Display.setFont(&fonts::efontJA_24);  // covers accents, ñ and °
    M5.Display.setTextDatum(textdatum_t::top_left);
    M5.Display.setTextSize(1);
    M5.Display.setTextColor(dimGreen, TFT_BLACK);
    printPrompt(title, 16, 20);
    const bool big = body && !strchr(body, '\n') && utf8Chars(body) <= 8;
    M5.Display.setTextColor(green, TFT_BLACK);
    M5.Display.setTextSize(big ? 2 : 1);
    // One-line body as a prompt; a listing (SD card) without the prefix, so
    // its 24-character lines do not wrap.
    if (body && strchr(body, '\n')) printWords(body, 16, 80);
    else printPrompt(body, 16, 80);
    const int cursorX = M5.Display.getCursorX() + 4;
    const int cursorY = M5.Display.getCursorY();
    const int cursorH = M5.Display.fontHeight();
    M5.Display.fillRect(cursorX, cursorY + 2, cursorH / 2, cursorH - 4, green);
    M5.Display.setTextSize(1);
}

uint32_t showRetroOverlay(const char* title, const char* body, uint32_t durationMs) {
    if (display_mutex == nullptr || bootSplashHolding()) {
        return 0;
    }
    uint32_t id = overlay_gen.fetch_add(1) + 1;
    if (id == 0) id = overlay_gen.fetch_add(1) + 1;  // 0 means "none"
    const bool wasActive = camera_preview_active.load();
    camera_preview_until_ms.store(millis() + durationMs);
    camera_preview_active.store(true);
    if (!takeDisplay(pdMS_TO_TICKS(1000))) {
        if (!wasActive) {
            camera_preview_active.store(false);
            gif_changed = true;
        }
        return 0;
    }
    camera_preview_until_ms.store(millis() + durationMs);  // full time after the wait
    drawRetroOverlay(title, body);
    M5.Display.setFont(&fonts::Font0);
    releaseDisplay();
    return id;
}

bool extendOverlay(uint32_t id, uint32_t durationMs) {
    if (id == 0 || !camera_preview_active.load() || overlay_gen.load() != id) return false;
    const uint32_t until = millis() + durationMs;
    if ((int32_t)(until - camera_preview_until_ms.load()) > 0) camera_preview_until_ms.store(until);
    return true;
}

bool drawOverlayProgress(uint32_t id, int percent) {
    if (id == 0 || !camera_preview_active.load() || overlay_gen.load() != id) return false;
    if (!takeDisplay(pdMS_TO_TICKS(20))) return false;
    // Someone else may have drawn while this waited for the display.
    const bool mine = camera_preview_active.load() && overlay_gen.load() == id;
    if (mine) {
        percent = constrain(percent, 0, 100);
        const uint16_t green = M5.Display.color565(0x33, 0xFF, 0x33);
        const uint16_t dimGreen = M5.Display.color565(0x1A, 0x99, 0x1A);
        // 20 blocks of 5 %, like a terminal: 12 px each and 2 px apart.
        M5.Display.drawRect(16, 126, 288, 28, dimGreen);
        for (int i = 0; i < 20; ++i) {
            M5.Display.fillRect(21 + i * 14, 131, 12, 18, percent >= (i + 1) * 5 ? green : TFT_BLACK);
        }
        char text[8];
        snprintf(text, sizeof(text), "%3d %%", percent);
        M5.Display.setFont(&fonts::efontJA_24);
        M5.Display.setTextDatum(textdatum_t::top_left);
        M5.Display.setTextSize(1);
        M5.Display.setTextColor(green, TFT_BLACK);  // the background erases the old number
        M5.Display.setCursor(16, 168);
        M5.Display.print(text);
        M5.Display.setFont(&fonts::Font0);
    }
    releaseDisplay();
    return mine;
}

size_t photoSparePsram() {
    static constexpr size_t PSRAM_KEEP = 3 * 1024 * 1024;
    const size_t freePsram = ESP.getFreePsram();
    return freePsram > PSRAM_KEEP ? freePsram - PSRAM_KEEP : 0;
}

// Reads width, height and kind of JPEG from the frame header (SOF marker).
static bool jpegSize(const uint8_t* d, size_t len, uint16_t* w, uint16_t* h, bool* progressive) {
    if (len < 4 || d[0] != 0xFF || d[1] != 0xD8) return false;
    size_t i = 2;
    while (i + 9 <= len) {
        if (d[i] != 0xFF) return false;
        const uint8_t m = d[i + 1];
        if (m == 0xFF) {  // fill byte before a marker
            i++;
            continue;
        }
        if (m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC) {
            *h = (d[i + 5] << 8) | d[i + 6];
            *w = (d[i + 7] << 8) | d[i + 8];
            *progressive = m == 0xC2;
            return *w > 0 && *h > 0;
        }
        i += 2 + ((d[i + 2] << 8) | d[i + 3]);
    }
    return false;
}

bool isProgressiveJpeg(const uint8_t* jpegData, size_t jpegLen) {
    uint16_t w, h;
    bool progressive = false;
    return jpegSize(jpegData, jpegLen, &w, &h, &progressive) && progressive;
}

bool showJpegFullScreen(const uint8_t* jpegData, size_t jpegLen, uint32_t durationMs) {
    if (jpegData == nullptr || jpegLen == 0 || display_mutex == nullptr || bootSplashHolding()) {
        return false;
    }
    const int32_t sw = M5.Display.width();
    const int32_t sh = M5.Display.height();
    uint16_t w = 0;
    uint16_t h = 0;
    bool progressive = false;
    const bool sizeKnown = jpegSize(jpegData, jpegLen, &w, &h, &progressive);
    // M5GFX cannot read progressive JPEGs: decode those here first, already at
    // screen size, while the previous picture stays on the screen.
    uint16_t* photo = nullptr;
    if (progressive) {
        photo = static_cast<uint16_t*>(ps_malloc(sw * sh * sizeof(uint16_t)));
        if (!photo) return false;
        const uint32_t start = millis();
        const bool ok = decodeProgressiveJpeg(jpegData, jpegLen, photo, sw, sh, photoSparePsram(), ps_malloc);
        Serial.printf("[FACE] progressive JPEG %ux%u %s in %u ms\n", w, h, ok ? "decoded" : "not readable or too large",
                      (unsigned)(millis() - start));
        if (!ok) {
            free(photo);
            return false;
        }
    }
    overlay_gen.fetch_add(1);
    // Long enough for a slow decode; the real time starts once it is drawn.
    camera_preview_until_ms.store(millis() + durationMs + 30000);
    camera_preview_active.store(true);
    if (!takeDisplay(pdMS_TO_TICKS(2000))) {
        camera_preview_active.store(false);
        gif_changed = true;
        free(photo);
        return false;
    }
    if (photo) {
        M5.Display.pushImage(0, 0, sw, sh, reinterpret_cast<const lgfx::rgb565_t*>(photo));
        camera_preview_until_ms.store(millis() + durationMs);
        releaseDisplay();
        free(photo);
        return true;
    }
    M5.Display.fillScreen(TFT_BLACK);
    // Fill the whole screen without distorting the photo (owner, 23-dic): scale
    // so both axes cover it and crop what is left over. The crop is centred
    // sideways; on tall photos 1/3 comes off the top and 2/3 off the bottom,
    // because heads are usually in the upper half.
    float zoom = 0.0f;  // 0 = fit inside the screen (only if the size is unreadable)
    int32_t offX = 0;
    int32_t offY = 0;
    if (sizeKnown) {
        zoom = std::max(static_cast<float>(sw) / w, static_cast<float>(sh) / h);
        // The decoder halves big photos first and drops the last odd pixels:
        // one pixel of margin keeps a black line off the edge.
        if (zoom <= 0.5f) zoom = std::max((sw + 1.0f) / w, (sh + 1.0f) / h);
        offX = static_cast<int32_t>((w * zoom - sw) / 2);
        offY = static_cast<int32_t>((h * zoom - sh) / 3);
    }
    const bool drawn = M5.Display.drawJpg(jpegData, static_cast<uint32_t>(jpegLen), 0, 0,
                                          sw, sh, offX, offY, zoom, zoom);
    camera_preview_until_ms.store(millis() + durationMs);
    releaseDisplay();
    if (!drawn) {
        camera_preview_active.store(false);
        gif_changed = true;
        return false;
    }
    return true;
}

uint32_t holdScreen(uint32_t durationMs) {
    if (display_mutex == nullptr || bootSplashHolding()) return 0;
    uint32_t id = overlay_gen.fetch_add(1) + 1;
    if (id == 0) id = overlay_gen.fetch_add(1) + 1;  // 0 means "none"
    camera_preview_until_ms.store(millis() + durationMs);
    camera_preview_active.store(true);
    return id;
}

uint32_t currentScreenId() { return overlay_gen.load(); }

bool ownsScreen(uint32_t id) {
    return id != 0 && camera_preview_active.load() && overlay_gen.load() == id &&
           !previewDeadlineReached(millis(), camera_preview_until_ms.load());
}

void releaseScreen(uint32_t id) {
    // Whoever takes the screen changes the id first and the deadline later: if
    // the deadline moved since it was read here, it is theirs and stays.
    uint32_t until = camera_preview_until_ms.load();
    if (ownsScreen(id)) camera_preview_until_ms.compare_exchange_strong(until, millis());
}

bool showColourScreen(uint8_t r, uint8_t g, uint8_t b, uint32_t durationMs) {
    if (display_mutex == nullptr || bootSplashHolding()) {
        return false;
    }
    const bool wasActive = camera_preview_active.load();
    overlay_gen.fetch_add(1);
    camera_preview_until_ms.store(millis() + durationMs);
    camera_preview_active.store(true);
    if (!takeDisplay(pdMS_TO_TICKS(1000))) {
        if (!wasActive) {
            camera_preview_active.store(false);
            gif_changed = true;
        }
        return false;
    }
    camera_preview_until_ms.store(millis() + durationMs);
    M5.Display.fillScreen(M5.Display.color565(r, g, b));
    releaseDisplay();
    return true;
}

void showBootBanner(const char* title, const char* body, const char* footer, uint32_t durationMs) {
    // Boot splash phase: the face task is not drawing yet; take the lock
    // anyway so nothing else can draw meanwhile.
    if (!takeDisplay(pdMS_TO_TICKS(1000))) return;
    // PC terminal look: black background, phosphor-green text, block cursor.
    const uint16_t green = M5.Display.color565(0x33, 0xFF, 0x33);
    const uint16_t dimGreen = M5.Display.color565(0x1A, 0x99, 0x1A);
    M5.Display.fillScreen(TFT_BLACK);
    M5.Display.setTextWrap(true, false);
    M5.Display.setFont(&fonts::efontJA_24);  // covers accents, ñ and °
    M5.Display.setTextDatum(textdatum_t::top_left);
    M5.Display.setTextSize(1);
    M5.Display.setTextColor(dimGreen, TFT_BLACK);
    M5.Display.setCursor(16, 20);
    M5.Display.print("> ");
    M5.Display.print(title ? title : "");
    const bool big = body && !strchr(body, '\n') && utf8Chars(body) <= 8;
    M5.Display.setTextColor(green, TFT_BLACK);
    M5.Display.setTextSize(big ? 2 : 1);
    M5.Display.setCursor(16, 80);
    M5.Display.print("> ");
    M5.Display.print(body ? body : "");
    // Block cursor right after the text, like a shell prompt.
    const int cursorX = M5.Display.getCursorX() + 4;
    const int cursorY = M5.Display.getCursorY();
    const int cursorH = M5.Display.fontHeight();
    M5.Display.setTextSize(1);
    if (footer && *footer) {
        M5.Display.setTextColor(dimGreen, TFT_BLACK);
        M5.Display.setCursor(16, 196);
        M5.Display.print(footer);
    }
    M5.Display.setFont(&fonts::Font0);
    // Blink the cursor while the banner is shown.
    const uint32_t start = millis();
    bool on = true;
    while (millis() - start < durationMs) {
        M5.Display.fillRect(cursorX, cursorY + 2, cursorH / 2, cursorH - 4, on ? green : TFT_BLACK);
        on = !on;
        const uint32_t left = durationMs - (millis() - start);
        delay(left < 400 ? left : 400);
    }
    releaseDisplay();
}

bool showCameraPreview(const uint8_t* jpegData, size_t jpegLen, uint32_t durationMs) {
    if (jpegData == nullptr || jpegLen == 0 || display_mutex == nullptr || bootSplashHolding()) {
        return false;
    }

    overlay_gen.fetch_add(1);

    camera_preview_until_ms.store(millis() + durationMs);
    camera_preview_active.store(true);

    if (!takeDisplay(pdMS_TO_TICKS(2000))) {
        camera_preview_active.store(false);
        gif_changed = true;
        Serial.println("[FACE] Camera preview timed out waiting for display");
        return false;
    }

    const bool drawn = M5.Display.drawJpg(
        jpegData,
        static_cast<uint32_t>(jpegLen),
        0,
        0,
        M5.Display.width(),
        M5.Display.height());
    releaseDisplay();

    if (!drawn) {
        camera_preview_active.store(false);
        gif_changed = true;
        Serial.println("[FACE] Camera preview JPEG decode failed");
        return false;
    }

    Serial.printf("[FACE] Camera preview shown for %u ms\n", (unsigned)durationMs);
    return true;
}
