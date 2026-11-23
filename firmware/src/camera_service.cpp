#include "camera_service.h"
#include "music_player.h"
#include "grove_bus.h"
#include "pcm_stream_service.h"
#include "playback_service.h"
#include "touch_service.h"
#include "esp_camera.h"
#include "driver/gpio.h"
#include "img_converters.h"
#include <M5Unified.h>
#include <Arduino.h>

// ── CoreS3 GC0308 Camera Pin Configuration ─────────
// From M5CoreS3 library (GC0308.cpp)
#define CAM_PIN_PWDN    -1
#define CAM_PIN_RESET   -1
#define CAM_PIN_XCLK     2   // GPIO 2 generates XCLK for GC0308
#define CAM_PIN_SIOD    12   // I2C SDA (shared with system I2C)
#define CAM_PIN_SIOC    11   // I2C SCL (shared with system I2C)
#define CAM_PIN_D0      39
#define CAM_PIN_D1      40
#define CAM_PIN_D2      41
#define CAM_PIN_D3      42
#define CAM_PIN_D4      15
#define CAM_PIN_D5      16
#define CAM_PIN_D6      48
#define CAM_PIN_D7      47
#define CAM_PIN_VSYNC   46
#define CAM_PIN_HREF    38
#define CAM_PIN_PCLK    45

static bool cameraReady = false;
static bool cameraSessionActive = false;
static uint32_t cameraSessionDeadlineMs = 0;
static uint32_t cameraSessionTimeoutMs = 0;

static constexpr uint32_t CAMERA_SESSION_MIN_TIMEOUT_MS = 1000;
static constexpr uint32_t CAMERA_SESSION_MAX_TIMEOUT_MS = 15000;

static uint32_t clampSessionTimeout(uint32_t timeoutMs) {
    if (timeoutMs < CAMERA_SESSION_MIN_TIMEOUT_MS) return CAMERA_SESSION_MIN_TIMEOUT_MS;
    if (timeoutMs > CAMERA_SESSION_MAX_TIMEOUT_MS) return CAMERA_SESSION_MAX_TIMEOUT_MS;
    return timeoutMs;
}

static bool deadlineReached(uint32_t now, uint32_t deadline) {
    return (int32_t)(now - deadline) >= 0;
}

static void refreshCameraSessionDeadline() {
    if (cameraSessionActive) {
        cameraSessionDeadlineMs = millis() + cameraSessionTimeoutMs;
    }
}

static int s_lastCameraError = 0;

int lastCameraError() { return s_lastCameraError; }

// Last captured JPEG, copied to PSRAM for GET /status/last-photo.jpg. Only
// touched from the loop task (captureJpeg and the HTTP handlers run there).
static uint8_t* s_lastPhoto = nullptr;
static size_t s_lastPhotoLen = 0;
static size_t s_lastPhotoCap = 0;
static uint32_t s_lastPhotoMs = 0;
static uint32_t s_lastPhotoSeq = 0;

static void keepLastPhoto(const uint8_t* jpg, size_t len) {
    if (!jpg || len == 0 || len > 512 * 1024) return;
    if (len > s_lastPhotoCap) {
        uint8_t* bigger = (uint8_t*)heap_caps_malloc(len, MALLOC_CAP_SPIRAM);
        if (!bigger) return;  // keep the previous photo
        heap_caps_free(s_lastPhoto);
        s_lastPhoto = bigger;
        s_lastPhotoCap = len;
    }
    memcpy(s_lastPhoto, jpg, len);
    s_lastPhotoLen = len;
    s_lastPhotoMs = millis();
    // Random start per boot: the page caches by ?seq=, which must not repeat.
    s_lastPhotoSeq = s_lastPhotoSeq ? s_lastPhotoSeq + 1 : (esp_random() & 0xFFFFFF) + 1;
}

const uint8_t* lastPhoto(size_t* len, uint32_t* ageMs, uint32_t* seq) {
    if (len) *len = s_lastPhotoLen;
    if (ageMs) *ageMs = s_lastPhotoLen ? millis() - s_lastPhotoMs : 0;
    if (seq) *seq = s_lastPhotoSeq;
    return s_lastPhotoLen ? s_lastPhoto : nullptr;
}

// ESP-SR leaves too little contiguous internal DMA RAM for the camera's DMA
// buffer (up to 32 KB even with the frame in PSRAM). The voice build holds
// one block, taken after Wi-Fi is up and before ESP-SR starts, and gives it
// to esp_camera_init. Never take it before Wi-Fi: the driver then fails.
#if STACKCHAN_SR_ENABLED
static constexpr size_t CAMERA_DMA_RESERVE = 32 * 1024;
#else
static constexpr size_t CAMERA_DMA_RESERVE = 0;
#endif
static void* s_camDmaReserve = nullptr;

void reserveCameraDma() {
    if (CAMERA_DMA_RESERVE && !s_camDmaReserve) {
        s_camDmaReserve = heap_caps_malloc(CAMERA_DMA_RESERVE, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
        Serial.printf("[CAM] DMA reserve %s\n", s_camDmaReserve ? "held" : "FAILED");
    }
}

static bool initCamera() {
    camera_config_t config;
    memset(&config, 0, sizeof(config));

    config.pin_pwdn     = CAM_PIN_PWDN;
    config.pin_reset    = CAM_PIN_RESET;
    config.pin_xclk     = CAM_PIN_XCLK;
    config.pin_sccb_sda = CAM_PIN_SIOD;
    config.pin_sccb_scl = CAM_PIN_SIOC;
    config.pin_d0       = CAM_PIN_D0;
    config.pin_d1       = CAM_PIN_D1;
    config.pin_d2       = CAM_PIN_D2;
    config.pin_d3       = CAM_PIN_D3;
    config.pin_d4       = CAM_PIN_D4;
    config.pin_d5       = CAM_PIN_D5;
    config.pin_d6       = CAM_PIN_D6;
    config.pin_d7       = CAM_PIN_D7;
    config.pin_vsync    = CAM_PIN_VSYNC;
    config.pin_href     = CAM_PIN_HREF;
    config.pin_pclk     = CAM_PIN_PCLK;

    config.xclk_freq_hz = 20000000;  // 20MHz
    config.ledc_timer   = LEDC_TIMER_0;
    config.ledc_channel = LEDC_CHANNEL_0;

    // GC0308 does NOT support hardware JPEG
    // Must capture RGB565 and convert with frame2jpg()
    config.pixel_format = PIXFORMAT_RGB565;
    config.frame_size   = FRAMESIZE_QVGA;  // 320x240
    config.jpeg_quality = 0;               // Not used for RGB565
    config.fb_count     = 1;               // Single buffer to save RAM
    config.fb_location  = CAMERA_FB_IN_PSRAM;
    config.grab_mode    = CAMERA_GRAB_WHEN_EMPTY;

    // XCLK is G2 (Grove port A SDA): release Ex_I2C there first, or the pad
    // stays open-drain and the 20 MHz clock barely toggles.
    groveBusInvalidate();
    const bool hadReserve = s_camDmaReserve != nullptr;
    free(s_camDmaReserve);
    s_camDmaReserve = nullptr;
    Serial.printf("[CAM] Init: internal DMA largest block %u B\n",
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    esp_err_t err = esp_camera_init(&config);
    s_lastCameraError = (int)err;
    if (err != ESP_OK) {
        Serial.printf("[CAM] Init failed: 0x%x\n", err);
        if (hadReserve) reserveCameraDma();
        cameraReady = false;
        return false;
    }

    gpio_set_direction((gpio_num_t)CAM_PIN_XCLK, GPIO_MODE_OUTPUT);  // push-pull, keeps the LEDC route
    cameraReady = true;
    Serial.println("[CAM] GC0308 ready (QVGA 320x240)");
    return true;
}

static void deinitCamera() {
    if (cameraReady) {
        esp_camera_deinit();
        cameraReady = false;
        reserveCameraDma();  // voice build only
        groveBusInvalidate();  // XCLK was on G2 (Grove port A SDA)
        Serial.println("[CAM] Deinitialized");
    }
}

static bool acquireCameraBus() {
    suspendTouchService();
    const bool busReleased = M5.In_I2C.release();
    if (!busReleased) {
        Serial.println("[CAM] Internal I2C release failed; camera start aborted");
        if (!resumeTouchService()) {
            Serial.println("[CAM] Internal I2C also failed to recover after release failure");
        }
        return false;
    }

    if (initCamera()) {
        return true;
    }

    if (!resumeTouchService()) {
        Serial.println("[CAM] Internal I2C/touch recovery failed after camera init failure");
    }
    return false;
}

static bool releaseCameraBus() {
    deinitCamera();
    const bool touchRestored = resumeTouchService();
    if (!touchRestored) {
        Serial.println("[CAM] Internal I2C/touch recovery failed after camera stop");
    }
    return touchRestored;
}

static bool audioPlaybackOwnsRuntime() {
    musicYieldSpeaker(2000);  // voice/camera win over SD music; still playing -> busy
    return isPlaybackActive() || isPcmStreamActive() || M5.Speaker.isPlaying() || isMusicPlaying();
}

bool startCameraSession(uint32_t idleTimeoutMs) {
    if (audioPlaybackOwnsRuntime()) {
        Serial.println("[CAM] Burst session rejected while audio playback is active");
        return false;
    }
    cameraSessionTimeoutMs = clampSessionTimeout(idleTimeoutMs);
    if (cameraSessionActive) {
        refreshCameraSessionDeadline();
        return true;
    }

    if (!acquireCameraBus()) {
        return false;
    }

    cameraSessionActive = true;
    refreshCameraSessionDeadline();
    Serial.printf("[CAM] Burst session started (idle timeout %u ms)\n",
                  (unsigned)cameraSessionTimeoutMs);
    return true;
}

bool stopCameraSession() {
    if (!cameraSessionActive) {
        return true;
    }

    cameraSessionActive = false;
    cameraSessionDeadlineMs = 0;
    cameraSessionTimeoutMs = 0;
    const bool restored = releaseCameraBus();
    Serial.println(restored ? "[CAM] Burst session stopped" : "[CAM] Burst session stop failed");
    return restored;
}

void updateCameraService() {
    if (cameraSessionActive && deadlineReached(millis(), cameraSessionDeadlineMs)) {
        Serial.println("[CAM] Burst session idle timeout; restoring touch");
        stopCameraSession();
    }
}

bool isCameraSessionActive() {
    return cameraSessionActive;
}

uint32_t cameraSessionIdleTimeoutMs() {
    if (!cameraSessionActive) {
        return 0;
    }
    const uint32_t now = millis();
    if (deadlineReached(now, cameraSessionDeadlineMs)) {
        return 0;
    }
    return cameraSessionDeadlineMs - now;
}

bool captureJpeg(uint8_t** outBuf, size_t* outLen, int quality) {
    if (!outBuf || !outLen) {
        return false;
    }
    *outBuf = nullptr;
    *outLen = 0;
    s_lastCameraError = 0;

    if (audioPlaybackOwnsRuntime()) {
        Serial.println("[CAM] Snapshot rejected while audio playback is active");
        return false;
    }

    const bool ownsCamera = !cameraSessionActive;
    if (ownsCamera && !acquireCameraBus()) {
        return false;
    }
    if (!cameraReady) {
        return false;
    }
    refreshCameraSessionDeadline();

    bool captureOk = false;
    // With CAMERA_GRAB_WHEN_EMPTY, the driver captures one frame immediately
    // after esp_camera_fb_return(). Discard it to force a fresh capture.
    camera_fb_t* stale = esp_camera_fb_get();
    if (!stale) {
        Serial.println("[CAM] Stale flush failed");
    } else {
        esp_camera_fb_return(stale);

        camera_fb_t* fb = esp_camera_fb_get();
        if (!fb) {
            Serial.println("[CAM] Capture failed");
            s_lastCameraError = ESP_FAIL;
        } else {
            captureOk = frame2jpg(fb, quality, outBuf, outLen);
            esp_camera_fb_return(fb);
            if (!captureOk) {
                Serial.println("[CAM] JPEG conversion failed");
            }
        }
    }

    const bool touchRestored = ownsCamera ? releaseCameraBus() : true;

    if (!captureOk || !touchRestored) {
        if (*outBuf) {
            free(*outBuf);
            *outBuf = nullptr;
        }
        *outLen = 0;
        if (!touchRestored) {
            Serial.println("[CAM] Snapshot rejected because internal I2C/touch did not recover");
        }
        return false;
    }

    keepLastPhoto(*outBuf, *outLen);
    Serial.printf("[CAM] Captured JPEG: %u bytes\n", (unsigned)*outLen);
    return true;
}
