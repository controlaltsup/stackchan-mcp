#pragma once

#include <stddef.h>
#include <stdint.h>

#include "face_names.h"
#include "phone_notice.h"

// Expression types (state-based, used by mic/audio services)
enum FaceExpression {
    FACE_IDLE      = 0,  // Default (calm or sleepy based on time)
    FACE_LISTENING = 1,  // Listening to mic
    FACE_PLAYING   = 2,  // Speaking (happy/open mouth)
    FACE_THINKING  = 3,  // Processing
    FACE_HAPPY     = 4,  // Happy
};

void initFace();
void setFaceExpression(FaceExpression expr);
void setMouthOpen(float ratio);  // 0.0~1.0 for lip sync
void setWhaleFace(WhaleFace face);  // Direct face control
const char* getCurrentFaceName();

// Which set of faces is drawn (30-dic, chosen in /status, saved in NVS
// "face"/"style"): Stack-chan's own, the owl's (owl_face.h), the cat's
// (cat_face.h), the otter's (otter_face.h) or the squirrel's (squirrel_face.h); all
// three have the owl's moods and timing. The names used
// by /face, the dances, the touch sensor... are the same for all.
enum FaceStyle : uint8_t { FACE_STYLE_OFFICIAL = 0, FACE_STYLE_OWL = 1, FACE_STYLE_CAT = 2, FACE_STYLE_OTTER = 3,
                           FACE_STYLE_SQUIRREL = 4 };
FaceStyle getFaceStyle();
void setFaceStyle(FaceStyle style);
const char* getFaceStyleName();  // "official", "owl", "cat", "otter" or "squirrel"
// Animal styles only: shows `face` for durationMs over whatever face is set (the
// cable was plugged in, the battery is low...) without changing it.
// bothStyles: also with the official faces (30-dic, the pet).
void showFaceMoment(WhaleFace face, uint32_t durationMs, bool bothStyles = false);
// Claude is working on the PC (30-dic): the resting faces look focused for
// durationMs (the PC renews it); 0 ends it, happy for a moment if `done`.
// Faces set by anything else win. Not asleep nor at night (23-8).
void setClaudeWorking(uint32_t durationMs, bool done);
bool isClaudeWorking();
// Clock under the face (30-dic, chosen in /status, NVS "face"/"clock"), in the
// letters of the phone notices. Its size in percent of 16 px (NVS "face"/"clockSize").
static constexpr uint8_t CLOCK_SIZE_MIN = 100;
static constexpr uint8_t CLOCK_SIZE_MAX = 250;
static constexpr uint8_t CLOCK_SIZE_DEFAULT = 100;
uint8_t getFaceClockSizePct();
uint8_t setFaceClockSizePct(int pct);  // clamps, saves, redraws; returns the value kept
void setFaceClock(bool on);
bool isFaceClockOn();
// The PC plays a web radio through this robot (status_service.cpp).
void setFaceRadioOn(bool on);
// Advances on every face command, including a same-face reassertion. This lets
// temporary effects avoid restoring over a newer owner's explicit command.
uint32_t getFaceCommandRevision();

// Temporarily replace the animated face with the exact JPEG returned by the
// camera endpoint. The latest requested face is redrawn after the preview.
bool showCameraPreview(const uint8_t* jpegData, size_t jpegLen,
                       uint32_t durationMs = 6000);

// Caption strip under the face (17-dic; Stack-chan face only, not the GIF
// faces). A subtitle shows for durationMs; otherwise the status line (e.g.
// the pomodoro countdown, "" for none) is shown.
void showSubtitle(const char* text, uint32_t durationMs);
void setFaceStatusLine(const char* text);
// Subtitle letter size in percent of the 16 px font (80-150, 19-dic; set
// from /status). Saved in NVS "subs"/"size"; the strip grows to fit 2 lines.
static constexpr uint8_t SUBTITLE_SIZE_MIN = 80;
static constexpr uint8_t SUBTITLE_SIZE_MAX = 150;
static constexpr uint8_t SUBTITLE_SIZE_DEFAULT = 105;
uint8_t getSubtitleSizePct();
uint8_t setSubtitleSizePct(int pct);  // clamps, saves, redraws; returns the value kept

// Notice from the phone (30-dic): an icon and the text at the bottom of the
// face, before any subtitle. An empty text takes it away. Its letter size
// is chosen in /status, in percent of 16 px like the subtitles (NVS "phone"/"size").
void showPhoneNotice(const char* text, phone::Icon icon, uint32_t durationMs);
bool isPhoneNoticeShowing();  // the screen lights up for it even asleep
static constexpr uint8_t PHONE_SIZE_MIN = 100;
static constexpr uint8_t PHONE_SIZE_MAX = 250;
static constexpr uint8_t PHONE_SIZE_DEFAULT = 175;
uint8_t getPhoneSizePct();
uint8_t setPhoneSizePct(int pct);  // clamps, saves, redraws; returns the value kept
// Its letters: normal, redonda, comic, elegante, retro (NVS "phone"/"font").
const char* getPhoneFontName();
bool setPhoneFont(const char* name);  // false: no such letters

// Temporarily show a short message (title + body, UTF-8) over the face, then
// redraw the face. Uses the same gate as the camera preview.
bool showTextOverlay(const char* title, const char* body, uint32_t durationMs = 2500);
// Same, in the retro terminal look of the boot banner (23-dic; cards and
// the SD listing). Returns an overlay id (0 = not shown) for extendOverlay().
uint32_t showRetroOverlay(const char* title, const char* body, uint32_t durationMs = 2500);
// Keep overlay `id` on screen at least durationMs more; false (and nothing
// done) if it already ended or another overlay replaced it.
bool extendOverlay(uint32_t id, uint32_t durationMs);
// Progress bar (0-100) under a one-line retro overlay, only while that overlay
// is still the one on screen. False: not drawn (display busy or overlay gone).
bool drawOverlayProgress(uint32_t id, int percent);
// Whole screen in one colour for durationMs (robots finding each other by camera).
// Like showCameraPreview, but a photo of any size fills the screen: scaled
// without distortion, and what does not fit is cropped.
// Baseline and progressive JPEG.
bool showJpegFullScreen(const uint8_t* jpegData, size_t jpegLen, uint32_t durationMs);
bool isProgressiveJpeg(const uint8_t* jpegData, size_t jpegLen);
// PSRAM a photo may use: what is free now minus 3 MB kept for voice, music and camera.
size_t photoSparePsram();
// Hands the whole screen to someone who draws by themselves (video_service):
// the face and its overlays stay off for up to durationMs. Returns an id
// (0 = not available). Before each drawing, under lockDisplayBus(), ask
// ownsScreen(id): it is false once the time is over or something else (a card,
// a message, a photo) took the screen.
uint32_t holdScreen(uint32_t durationMs);
bool ownsScreen(uint32_t id);
uint32_t currentScreenId();  // id of what was put on the screen last
void releaseScreen(uint32_t id);  // the face comes back, unless someone else has the screen
bool showColourScreen(uint8_t r, uint8_t g, uint8_t b, uint32_t durationMs);
// Boot only (before Wi-Fi): show title/body in the overlay style plus a
// small footer line for durationMs, blocking. Stays on screen afterwards
// until the Wi-Fi toast replaces it.
void showBootBanner(const char* title, const char* body, const char* footer, uint32_t durationMs);

// Boot: the face animation, overlays and camera previews stay off until
// endBootSplash() is called (after the "WiFi OK!" toast); they start
// delayMs later. The Wi-Fi portal never calls it (the portal owns the
// screen until the restart).
void endBootSplash(uint32_t delayMs);

// End the current overlay/preview now (the face comes back).
void dismissOverlay();

// True while a camera preview or text overlay is on screen.
bool isFaceOverlayActive();

// The SD card shares the LCD's SPI bus (SCK 36, MOSI 37, MISO 35 = LCD D/C).
// Hold this lock around every SD access so the face task never draws at the
// same time. False if the display stayed busy for timeoutMs.
bool lockDisplayBus(uint32_t timeoutMs);
void unlockDisplayBus();
