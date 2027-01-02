#include "camera_service.h"
#include "camera_light.h"
#include "music_player.h"
#include "mic_service.h"
#include "grove_bus.h"
#include "pcm_stream_service.h"
#include "playback_service.h"
#include "touch_service.h"
#include "esp_camera.h"
#include "driver/gpio.h"
#include "img_converters.h"
#include <M5Unified.h>
#include <Arduino.h>
#include <Preferences.h>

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
static void applyCameraTune();  // GC0308 tuning, defined below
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

// A boot-time internal DMA reserve for the camera is disabled in both
// builds: in the voice build ESP-SR then ran internal RAM out while starting
// (Wi-Fi PHY esp_timer_create -> ESP_ERR_NO_MEM abort, boot loop), and a
// reserve taken before Wi-Fi broke the Wi-Fi driver. The camera allocates
// its DMA buffer on demand; a failure shows "Camera failed 0x101".
static constexpr size_t CAMERA_DMA_RESERVE = 0;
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
#if STACKCHAN_SR_ENABLED
    // Voice build: ESP-SR leaves ~20 KB of internal RAM, too little for the
    // driver's 32 KB internal DMA bounce buffer. PSRAM DMA mode makes the
    // GDMA write the frame straight into the PSRAM frame buffer; what stays
    // internal is ~6-8 KB (cam_task 4 KB stack + TCB, cam_obj, 40 DMA
    // descriptors, queues, interrupts, SCCB driver).
    //
    // Leave Wi-Fi its share of DMA-capable internal RAM (it allocates at
    // runtime and aborts on ESP_ERR_NO_MEM): refuse the camera when too
    // little is left. MALLOC_CAP_INTERNAL alone would also count the RTC
    // fast-memory heap, which Wi-Fi and DMA cannot use.
    static constexpr uint32_t CAM_INTERNAL_CAPS = MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA;
    static constexpr size_t CAMERA_MIN_INTERNAL_FREE = 12 * 1024;  // camera takes ~6.5 KB (robot log)
    static constexpr size_t CAMERA_MIN_INTERNAL_BLOCK = 6 * 1024;  // cam_task 4 KB stack + TCB
    if (heap_caps_get_free_size(CAM_INTERNAL_CAPS) < CAMERA_MIN_INTERNAL_FREE ||
        heap_caps_get_largest_free_block(CAM_INTERNAL_CAPS) < CAMERA_MIN_INTERNAL_BLOCK) {
        Serial.printf("[CAM] Init skipped: internal DMA free %u B, largest block %u B\n",
                      (unsigned)heap_caps_get_free_size(CAM_INTERNAL_CAPS),
                      (unsigned)heap_caps_get_largest_free_block(CAM_INTERNAL_CAPS));
        s_lastCameraError = (int)ESP_ERR_NO_MEM;
        if (hadReserve) reserveCameraDma();
        cameraReady = false;
        return false;
    }
    // Only sets the mode flag (the camera is not initialized here), so its
    // ESP_ERR_INVALID_STATE return is expected. The driver's cache
    // invalidation relies on the 32-byte data cache line of this sdkconfig
    // (frame buffer = 16-aligned alloc + 16); a 64-byte line would break it.
    esp_camera_set_psram_mode(true);
    // Half the pixel clock: without DMA burst into PSRAM, and with ESP-SR,
    // Wi-Fi and the display sharing PSRAM, 20 MHz risks camera FIFO
    // overruns (torn frames that the driver cannot detect in this mode).
    config.xclk_freq_hz = 10000000;
#endif
    Serial.printf("[CAM] Init: internal DMA largest block %u B, internal free %u B\n",
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL),
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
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
    applyCameraTune();
#if STACKCHAN_SR_ENABLED
    Serial.printf("[CAM] After init: internal DMA free %u B, largest block %u B\n",
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA));
#endif
    Serial.println("[CAM] GC0308 ready (QVGA 320x240)");
    return true;
}

// ── GC0308 tuning (tanda 3) ─────────────────────────
static int8_t s_camContrast = 0;
static int8_t s_camExposure = 0;
static bool s_camTuneLoaded = false;

static int clampTune(int v) { return v < -2 ? -2 : (v > 2 ? 2 : v); }

static void loadCameraTune() {
    if (s_camTuneLoaded) return;
    s_camTuneLoaded = true;
    Preferences prefs;
    if (prefs.begin("camtune", true)) {  // fails harmlessly before the first save
        s_camContrast = (int8_t)clampTune(prefs.getChar("contrast", 0));
        s_camExposure = (int8_t)clampTune(prefs.getChar("exposure", 0));
        prefs.end();
    }
}

// Writes the registers over SCCB; only while the camera is initialized (it
// owns the internal I2C bus then).
static void applyCameraTune() {
    loadCameraTune();
    sensor_t* s = esp_camera_sensor_get();
    if (!s || !s->set_reg || s->id.PID != GC0308_PID) return;
    int err = s->set_reg(s, 0xfe, 0xff, 0x00);                        // page 0
    err |= s->set_reg(s, 0xb3, 0xff, 0x40 + 0x10 * s_camContrast);     // CONTRAST
    err |= s->set_reg(s, 0xd3, 0xff, 0x48 + 0x08 * s_camExposure);     // AEC_TARGET_Y
    Serial.printf("[CAM] Tune contrast=%d exposure=%d%s\n", s_camContrast, s_camExposure,
                  err ? " (write failed)" : "");
}

void getCameraTune(int* contrast, int* exposure) {
    loadCameraTune();
    if (contrast) *contrast = s_camContrast;
    if (exposure) *exposure = s_camExposure;
}

bool setCameraTune(int contrast, int exposure) {
    if (contrast < -2 || contrast > 2 || exposure < -2 || exposure > 2) return false;
    loadCameraTune();
    s_camContrast = (int8_t)contrast;
    s_camExposure = (int8_t)exposure;
    Preferences prefs;
    if (prefs.begin("camtune", false)) {
        prefs.putChar("contrast", s_camContrast);
        prefs.putChar("exposure", s_camExposure);
        prefs.end();
    }
    if (cameraReady) applyCameraTune();  // camera on now: takes effect at once
    return true;
}

static void deinitCamera() {
    if (cameraReady) {
        esp_camera_deinit();
        cameraReady = false;
        reserveCameraDma();  // no-op while CAMERA_DMA_RESERVE is 0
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
    yieldToneTrack();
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

// ── Fitting the exposure to the light (31-dic) ──────
static constexpr uint32_t FIT_LIGHT_MAX_MS = 4000;
static CameraLightResult s_lastLight;

CameraLightResult lastCameraLight() { return s_lastLight; }

// Discards frames while the exposure settles and adjusts it. False only if the
// camera gives no frame (each try waits 4 s: do not try again); with any other
// problem the photo is taken with what there is. The registers go back to the
// saved tuning by themselves the next time the camera starts.
static bool fitCameraToLight() {
    sensor_t* s = esp_camera_sensor_get();
    if (!s || !s->set_reg || s->id.PID != GC0308_PID) return true;
    camera_light::Fitter fitter;
    CameraLightResult result;
    const uint32_t start = millis();
    bool adjusted = false;
    bool gotFrame = true;
    while (millis() - start < FIT_LIGHT_MAX_MS) {
        camera_fb_t* fb = esp_camera_fb_get();
        if (!fb) {
            gotFrame = false;
            break;
        }
        const camera_light::Brightness now = camera_light::measure(fb->buf, fb->len);
        esp_camera_fb_return(fb);
        result.frames++;
        result.meanAfter = now.mean;
        if (!adjusted) result.meanBefore = now.mean;
        const camera_light::Step step = fitter.feed(now);
        if (step == camera_light::Step::READY) break;
        if (step == camera_light::Step::WAIT) continue;
        adjusted = true;
        int err = s->set_reg(s, 0xfe, 0xff, 0x00);  // page 0
        if (step == camera_light::Step::LONGER) {
            const uint16_t lines = camera_light::EXPOSURE_LINES[fitter.longer];
            err |= s->set_reg(s, 0xea, 0xff, lines >> 8);    // exposure level 4
            err |= s->set_reg(s, 0xeb, 0xff, lines & 0xff);
            err |= s->set_reg(s, 0xec, 0xff, 0x30);          // allow up to level 4
        } else {
            err |= s->set_reg(s, 0xd3, 0xff,                 // AEC_TARGET_Y
                              0x48 + 0x08 * s_camExposure - 0x10 * fitter.dimmer);
        }
        if (err) {
            Serial.println("[CAM] Light: register write failed");
            break;
        }
    }
    result.ms = millis() - start;
    result.longer = fitter.longer;
    result.dimmer = fitter.dimmer;
    s_lastLight = result;
    Serial.printf("[CAM] Light: %d -> %d, longer %d, dimmer %d (%d frames, %u ms)\n",
                  result.meanBefore, result.meanAfter, result.longer, result.dimmer,
                  result.frames, (unsigned)result.ms);
    return gotFrame;
}

bool captureJpeg(uint8_t** outBuf, size_t* outLen, int quality, bool fitLight) {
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
#if STACKCHAN_SR_ENABLED
    // A capture blocks loop() (up to ~8 s if the camera stalls); the mic is
    // read from loop(), so a recording in progress would get a gap.
    if (isMicRecordingActive()) {
        Serial.println("[CAM] Snapshot rejected while the microphone is recording");
        return false;
    }
#endif

    const bool ownsCamera = !cameraSessionActive;
    if (ownsCamera && !acquireCameraBus()) {
        return false;
    }
    if (!cameraReady) {
        return false;
    }
    refreshCameraSessionDeadline();

    bool cameraAlive = true;
    if (fitLight) s_lastLight = CameraLightResult();
    const bool fitting = fitLight && ownsCamera;
    if (fitting) {
        // Counts as a burst session meanwhile: the other tasks (sound stream,
        // LEDs) keep off the I2C bus the camera is using.
        cameraSessionActive = true;
        cameraAlive = fitCameraToLight();
    }

    bool captureOk = false;
    // With CAMERA_GRAB_WHEN_EMPTY, the driver captures one frame immediately
    // after esp_camera_fb_return(). Discard it to force a fresh capture.
    camera_fb_t* stale = cameraAlive ? esp_camera_fb_get() : nullptr;
    if (!stale) {
        Serial.println("[CAM] Stale flush failed");
        s_lastCameraError = ESP_ERR_TIMEOUT;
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

    if (fitting) cameraSessionActive = false;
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
