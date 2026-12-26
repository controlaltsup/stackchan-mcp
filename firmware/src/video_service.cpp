#include "video_service.h"

#include <ArduinoJson.h>
#include <M5Unified.h>
#include <atomic>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "camera_service.h"
#include "dance_service.h"
#include "face_service.h"
#include "mic_service.h"
#include "music_player.h"
#include "ota_service.h"
#include "playback_service.h"

static constexpr size_t VIDEO_MAX_BYTES = 4 * 1024 * 1024;
static constexpr int VIDEO_WIDTH = 320;
static constexpr int VIDEO_HEIGHT = 240;
static constexpr uint32_t VIDEO_MAX_MS = 10 * 60 * 1000;  // repeats included
static constexpr int VIDEO_MAX_FRAMES = 1800;
static constexpr int VIDEO_MAX_FPS = 30;
static constexpr int VIDEO_MAX_LOOPS = 20;
static constexpr uint32_t VIDEO_TASK_STACK = 8192;
static constexpr uint32_t VIDEO_MARGIN_MS = 3000;  // screen kept past the expected end

struct Clip {
    uint8_t* data = nullptr;
    size_t size = 0;
    uint32_t* offsets = nullptr;  // frame i is [offsets[i], offsets[i + 1])
    int frames = 0;
    VideoRequest request;
    uint32_t screenId = 0;
};

// Timings of the last video; written by its task, read by GET /video/status.
struct Stats {
    int frames;
    int loops;
    int fps;
    bool direct;
    uint32_t bytes;
    uint32_t shown;
    uint32_t skipped;
    uint32_t failed;
    uint32_t elapsedMs;
    uint32_t decodeUs;     // sums; the status divides by `shown`
    uint32_t pushUs;
    uint32_t worstFrameUs;
    const char* end;
};

static Clip s_clip;  // filled by loop(); the task owns it while s_playing
static size_t s_received = 0;
static const char* s_refused = "no video received";
static std::atomic<bool> s_playing{false};
static std::atomic<bool> s_stop{false};
static Stats s_stats = {};
static portMUX_TYPE s_statsMux = portMUX_INITIALIZER_UNLOCKED;

static void freeClip() {
    free(s_clip.data);
    free(s_clip.offsets);
    s_clip = Clip();
}

static void saveStats(const Stats& stats) {
    portENTER_CRITICAL(&s_statsMux);
    s_stats = stats;
    portEXIT_CRITICAL(&s_statsMux);
}

// ── Splitting the clip into pictures ───────────────────────────────────────

// Length of the JPEG at the start of `d` (up to and including its end marker),
// or 0 if it is not a whole baseline picture of the size of the screen: M5GFX
// decodes without a pause, and a camera photo would trip the watchdog.
static size_t jpegLength(const uint8_t* d, size_t len) {
    if (len < 4 || d[0] != 0xFF || d[1] != 0xD8) return 0;
    size_t i = 2;
    bool fits = false;
    // Header segments carry their length: an FFD9 inside one is not the end.
    while (i + 4 <= len) {
        if (d[i] != 0xFF) return 0;
        const uint8_t marker = d[i + 1];
        if (marker == 0xFF) {
            ++i;
            continue;
        }
        const size_t segment = (d[i + 2] << 8) | d[i + 3];
        if (segment < 2) return 0;
        if (marker == 0xC0 && i + 9 <= len) {  // SOF0: height, then width
            fits = ((d[i + 5] << 8) | d[i + 6]) == VIDEO_HEIGHT && ((d[i + 7] << 8) | d[i + 8]) == VIDEO_WIDTH;
        }
        i += 2 + segment;
        if (marker == 0xDA) break;  // the picture data follows
    }
    if (!fits) return 0;
    for (; i + 2 <= len; ++i) {
        if (d[i] == 0xFF && d[i + 1] == 0xD9) return i + 2;
    }
    return 0;
}

static bool indexFrames(Clip& clip) {
    clip.offsets = static_cast<uint32_t*>(ps_malloc((VIDEO_MAX_FRAMES + 1) * sizeof(uint32_t)));
    if (!clip.offsets) return false;
    size_t at = 0;
    while (at < clip.size && clip.frames < VIDEO_MAX_FRAMES) {
        const size_t len = jpegLength(clip.data + at, clip.size - at);
        if (len == 0) break;
        clip.offsets[clip.frames++] = at;
        at += len;
    }
    clip.offsets[clip.frames] = at;
    return clip.frames > 0 && at == clip.size;
}

// ── Playing ────────────────────────────────────────────────────────────────

static bool drawFrame(LovyanGFX& target, const uint8_t* jpg, size_t len) {
    return target.drawJpg(jpg, static_cast<uint32_t>(len), 0, 0, VIDEO_WIDTH, VIDEO_HEIGHT);
}

static void videoTask(void*) {
    Stats stats = {};
    stats.frames = s_clip.frames;
    stats.loops = s_clip.request.loops;
    stats.fps = s_clip.request.fps;
    stats.direct = s_clip.request.direct;
    stats.bytes = s_clip.size;
    stats.end = "playing";
    saveStats(stats);

    M5Canvas canvas(&M5.Display);
    if (!stats.direct) {
        canvas.setColorDepth(16);
        canvas.setPsram(true);
        if (!canvas.createSprite(M5.Display.width(), M5.Display.height())) stats.end = "no memory";
    }

    const uint32_t total = static_cast<uint32_t>(s_clip.frames) * s_clip.request.loops;
    const int64_t period = 1000000LL / s_clip.request.fps;
    const int64_t start = esp_timer_get_time();
    uint32_t next = 0;
    if (strcmp(stats.end, "playing") == 0) {
        stats.end = "finished";
        while (next < total) {
            if (s_stop.load()) {
                stats.end = "stopped";
                break;
            }
            if (!ownsScreen(s_clip.screenId)) {
                stats.end = "screen taken";
                break;
            }
            const int64_t early = next * period - (esp_timer_get_time() - start);
            if (early > 1000) {
                vTaskDelay(pdMS_TO_TICKS(early / 1000));
                continue;
            }
            // Behind by a whole picture or more: jump to the one due now.
            const uint32_t due = static_cast<uint32_t>((esp_timer_get_time() - start) / period);
            if (due > next) {
                const uint32_t jump = min(due, total - 1) - next;
                stats.skipped += jump;
                next += jump;
            }

            const int frame = next % s_clip.frames;
            const uint8_t* jpg = s_clip.data + s_clip.offsets[frame];
            const size_t len = s_clip.offsets[frame + 1] - s_clip.offsets[frame];
            bool ok = true;
            const int64_t t0 = esp_timer_get_time();
            if (!stats.direct) ok = drawFrame(canvas, jpg, len);
            const int64_t t1 = esp_timer_get_time();
            int64_t t2 = t1;
            if (ok && lockDisplayBus(200)) {
                t2 = esp_timer_get_time();  // the wait for the bus is not drawing time
                if (ownsScreen(s_clip.screenId)) {
                    if (stats.direct) {
                        ok = drawFrame(M5.Display, jpg, len);
                    } else {
                        canvas.pushSprite(&M5.Display, 0, 0);
                    }
                    M5.Display.waitDMA();
                }
                unlockDisplayBus();
            } else {
                ok = false;
            }
            const int64_t t3 = esp_timer_get_time();
            if (ok) {
                ++stats.shown;
                stats.decodeUs += t1 - t0;
                stats.pushUs += t3 - t2;
                stats.worstFrameUs = max<uint32_t>(stats.worstFrameUs, t3 - t0);
            } else {
                ++stats.failed;
            }
            stats.elapsedMs = (esp_timer_get_time() - start) / 1000;
            saveStats(stats);
            ++next;
            vTaskDelay(1);  // the other tasks of this core always get a turn
        }
        // The last picture stays for its own time too.
        const int64_t left = total * period - (esp_timer_get_time() - start);
        if (next >= total && left > 0) vTaskDelay(pdMS_TO_TICKS(left / 1000));
    }
    stats.elapsedMs = (esp_timer_get_time() - start) / 1000;
    saveStats(stats);
    canvas.deleteSprite();
    releaseScreen(s_clip.screenId);
    Serial.printf("[VIDEO] %s: %u of %u pictures shown, %u skipped, %u failed, %u ms\n", stats.end,
                  (unsigned)stats.shown, (unsigned)total, (unsigned)stats.skipped, (unsigned)stats.failed,
                  (unsigned)stats.elapsedMs);
    freeClip();
    s_playing.store(false);  // last: from here loop() may fill s_clip again
    vTaskDelete(nullptr);
}

// ── HTTP ───────────────────────────────────────────────────────────────────

static const char* refuseReason(const VideoRequest& request) {
    if (s_playing.load()) return "a video is already playing";
    if (isOtaActive()) return "updating the firmware";
    if (isPlaybackBusy() || isPlaybackActive() || isMicRecordingActive() || isCameraSessionActive() ||
        isMusicPlaying() || isDancing()) {  // the upload holds up loop(), which feeds these
        return "busy";
    }
    if (request.size == 0) return "no video";
    if (request.size > VIDEO_MAX_BYTES || request.size > photoSparePsram()) return "the video does not fit";
    return nullptr;
}

void videoRaw(VideoRawStatus status, const VideoRequest& request, const uint8_t* data, size_t size) {
    switch (status) {
        case VIDEO_RAW_START:
            s_received = 0;
            s_refused = refuseReason(request);
            if (s_refused) return;
            freeClip();  // one that arrived whole but was never started
            s_clip.data = static_cast<uint8_t*>(ps_malloc(request.size));
            if (!s_clip.data) {
                s_refused = "no memory";
                return;
            }
            s_clip.size = request.size;
            s_clip.request = request;
            s_clip.request.fps = constrain(request.fps, 1, VIDEO_MAX_FPS);
            s_clip.request.loops = constrain(request.loops, 1, VIDEO_MAX_LOOPS);
            return;
        case VIDEO_RAW_WRITE:
            if (s_refused) return;  // read and dropped
            if (size > s_clip.size - s_received) {
                s_refused = "more data than announced";
                freeClip();
                return;
            }
            memcpy(s_clip.data + s_received, data, size);
            s_received += size;
            return;
        case VIDEO_RAW_END:
            return;  // videoStart() follows
        case VIDEO_RAW_ABORTED:
            if (!s_refused) freeClip();
            s_refused = "no video received";
            return;
    }
}

static int fail(int status, const char* error, String& body) {
    if (!s_playing.load()) freeClip();
    s_refused = "no video received";
    JsonDocument doc;
    doc["success"] = false;
    doc["error"] = error;
    serializeJson(doc, body);
    return status;
}

bool videoReceived() { return !s_refused && s_clip.data && s_received == s_clip.size; }

int videoStart(String& body) {
    if (s_refused) return fail(409, s_refused, body);
    if (s_received != s_clip.size) return fail(400, "the video arrived incomplete", body);
    if (!indexFrames(s_clip)) return fail(400, "not a sequence of whole 320x240 baseline JPEG pictures", body);

    const uint32_t durationMs = static_cast<uint32_t>(s_clip.frames) * s_clip.request.loops * 1000 /
                                s_clip.request.fps;
    if (durationMs > VIDEO_MAX_MS) return fail(400, "more than 10 minutes with its repeats", body);
    s_clip.screenId = holdScreen(durationMs + VIDEO_MARGIN_MS);
    if (s_clip.screenId == 0) return fail(503, "screen busy", body);

    JsonDocument doc;
    doc["success"] = true;
    doc["frames"] = s_clip.frames;
    doc["duration_ms"] = durationMs;
    serializeJson(doc, body);

    s_refused = "no video received";
    s_stop.store(false);
    s_playing.store(true);
    // Core 0: the face, loop() and its services run on core 1.
    if (xTaskCreatePinnedToCore(videoTask, "video", VIDEO_TASK_STACK, nullptr, 1, nullptr, 0) != pdPASS) {
        releaseScreen(s_clip.screenId);
        s_playing.store(false);
        return fail(503, "no memory", body);
    }
    return 200;
}

void videoStatus(String& body) {
    portENTER_CRITICAL(&s_statsMux);
    const Stats stats = s_stats;
    portEXIT_CRITICAL(&s_statsMux);
    JsonDocument doc;
    doc["success"] = true;
    doc["playing"] = s_playing.load();
    doc["max_bytes"] = min(VIDEO_MAX_BYTES, photoSparePsram());
    if (stats.end) {
        JsonObject last = doc["last"].to<JsonObject>();
        last["end"] = stats.end;
        last["mode"] = stats.direct ? "direct" : "sprite";
        last["fps_asked"] = stats.fps;
        last["frames"] = stats.frames;
        last["loops"] = stats.loops;
        last["bytes"] = stats.bytes;
        last["shown"] = stats.shown;
        last["skipped"] = stats.skipped;
        last["failed"] = stats.failed;
        last["elapsed_ms"] = stats.elapsedMs;
        if (stats.elapsedMs) last["fps_shown"] = stats.shown * 1000.0f / stats.elapsedMs;
        if (stats.shown) {
            last["decode_ms"] = stats.decodeUs / 1000.0f / stats.shown;
            last["push_ms"] = stats.pushUs / 1000.0f / stats.shown;
            last["worst_ms"] = stats.worstFrameUs / 1000.0f;
        }
    }
    serializeJson(doc, body);
}

bool stopVideo(const char* why) {
    if (!s_playing.load()) return false;
    Serial.printf("[VIDEO] stop (%s)\n", why);
    s_stop.store(true);
    return true;
}

bool isVideoPlaying() { return s_playing.load(); }
