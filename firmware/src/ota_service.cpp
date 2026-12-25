#include "ota_service.h"

#include <ArduinoJson.h>
#include <Update.h>
#include <esp_ota_ops.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <mbedtls/md.h>
#include <mbedtls/sha256.h>
#include <mbedtls/version.h>

#include "camera_service.h"
#include "config_loader.h"
#include "dance_service.h"
#include "env_history.h"
#include "face_service.h"
#include "idle_face.h"
#include "led_service.h"
#include "mic_service.h"
#include "music_player.h"
#include "playback_service.h"

#if !defined(STACKCHAN_USE_PUBLIC_CONFIG) && __has_include("ota_key.inc")
#include "ota_key.inc"
#endif
#ifndef STACKCHAN_OTA_KEY
#define STACKCHAN_OTA_KEY ""
#endif

#if MBEDTLS_VERSION_MAJOR >= 3  // the voice build uses a newer core
#define mbedtls_sha256_starts_ret mbedtls_sha256_starts
#define mbedtls_sha256_update_ret mbedtls_sha256_update
#define mbedtls_sha256_finish_ret mbedtls_sha256_finish
#endif

static constexpr size_t OTA_KEY_MIN_CHARS = 16;
static constexpr uint32_t OTA_NONCE_MS = 60000;      // a nonce is good for one minute
static constexpr uint32_t OTA_SILENCE_MS = 45000;    // no data for this long: give up
static constexpr uint32_t OTA_RESTART_MS = 1000;     // lets the reply reach the PC
static constexpr uint32_t OTA_OVERLAY_MS = 180000;   // renewed while data arrives
static constexpr uint32_t OTA_TRIAL_MIN_MS = 90000;  // a firmware that crashes before this is not kept
static constexpr uint64_t OTA_TRIAL_MS = 240000;     // no contact by then: go back

enum class OtaState { IDLE, RECEIVING, RESTARTING };

static OtaState s_state = OtaState::IDLE;
static uint32_t s_stateMs = 0;
static String s_nonce;
static uint32_t s_nonceMs = 0;
static size_t s_size = 0;
static size_t s_received = 0;
static bool s_pieceOk = false;  // the piece on its way starts where the last one ended
static uint32_t s_overlayId = 0;    // the "do not switch me off" message
static int s_shownPercent = -1;     // last percent drawn under it
static uint8_t s_expected[32];
static mbedtls_sha256_context s_sha;
static bool s_shaOpen = false;
static String s_error;
static bool s_trial = false;
static esp_timer_handle_t s_trialTimer = nullptr;

// Arduino marks a new image as good before setup() runs unless this returns
// true; the trial below decides instead.
extern "C" bool verifyRollbackLater() { return true; }

static bool otaEnabled() { return sizeof(STACKCHAN_OTA_KEY) - 1 >= OTA_KEY_MIN_CHARS; }

static void setState(OtaState state) {
    s_state = state;
    s_stateMs = millis();
}

static String toHex(const uint8_t* data, size_t size) {
    String out;
    out.reserve(size * 2);
    char pair[3];
    for (size_t i = 0; i < size; i++) {
        snprintf(pair, sizeof(pair), "%02x", data[i]);
        out += pair;
    }
    return out;
}

static int hexDigit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

static bool fromHex(const String& text, uint8_t (&out)[32]) {
    if (text.length() != 64) return false;
    for (size_t i = 0; i < 32; i++) {
        const int hi = hexDigit(text[i * 2]);
        const int lo = hexDigit(text[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = (uint8_t)(hi << 4 | lo);
    }
    return true;
}

static bool sameBytes(const uint8_t* a, const uint8_t* b, size_t size) {
    uint8_t diff = 0;  // constant time
    for (size_t i = 0; i < size; i++) diff |= a[i] ^ b[i];
    return diff == 0;
}

static int fail(int status, const char* error, String& body) {
    Serial.printf("[OTA] Refused: %s\n", error);
    JsonDocument doc;
    doc["success"] = false;
    doc["error"] = error;
    serializeJson(doc, body);
    return status;
}

static void closeSha() {
    if (s_shaOpen) mbedtls_sha256_free(&s_sha);
    s_shaOpen = false;
}

static void abandon(const char* error) {
    Serial.printf("[OTA] Abandoned after %u of %u bytes: %s\n", (unsigned)s_received, (unsigned)s_size,
                  error);
    if (Update.isRunning()) Update.abort();
    closeSha();
    s_error = error;
    setState(OtaState::IDLE);
    dismissOverlay();
    setLedHeartbeat(false);
}

// ── Trial of a freshly installed firmware ──────────────────────────────────

static void trialExpired(void*) {
    // Runs even if setup() or loop() is stuck. The image is still pending, so
    // this restart makes the bootloader return to the previous one.
    esp_restart();
}

void initOtaGuard() {
    esp_ota_img_states_t state;
    if (esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) != ESP_OK ||
        state != ESP_OTA_IMG_PENDING_VERIFY) {
        return;
    }
    s_trial = true;
    esp_timer_create_args_t args = {};
    args.callback = trialExpired;
    args.name = "ota_trial";
    if (esp_timer_create(&args, &s_trialTimer) == ESP_OK) {
        esp_timer_start_once(s_trialTimer, OTA_TRIAL_MS * 1000ULL);
    }
    Serial.println("[OTA] New firmware on trial");
}

static void passTrial() {
    if (!s_trial || millis() < OTA_TRIAL_MIN_MS) return;
    if (esp_ota_mark_app_valid_cancel_rollback() != ESP_OK) return;
    s_trial = false;
    if (s_trialTimer) {
        esp_timer_stop(s_trialTimer);
        esp_timer_delete(s_trialTimer);
        s_trialTimer = nullptr;
    }
    Serial.println("[OTA] New firmware confirmed");
}

// ── HTTP ───────────────────────────────────────────────────────────────────

int otaStatus(String& body) {
    passTrial();
    const esp_partition_t* running = esp_ota_get_running_partition();
    const esp_partition_t* next = esp_ota_get_next_update_partition(nullptr);
    JsonDocument doc;
    doc["success"] = true;
    doc["enabled"] = otaEnabled();
    doc["app_sha256"] = toHex(esp_ota_get_app_description()->app_elf_sha256, 32);
    doc["slot"] = running ? running->label : "";
    doc["max_size"] = next && next != running ? next->size : 0;
    doc["on_trial"] = s_trial;
    doc["uptime_ms"] = millis();
    doc["last_error"] = s_error;
    doc["receiving"] = s_state == OtaState::RECEIVING;
    doc["restarting"] = s_state == OtaState::RESTARTING;
    doc["received"] = s_received;
    if (otaEnabled() && s_state == OtaState::IDLE) {
        uint8_t random[16];
        esp_fill_random(random, sizeof(random));
        s_nonce = toHex(random, sizeof(random));
        s_nonceMs = millis();
        doc["nonce"] = s_nonce;
    }
    serializeJson(doc, body);
    return 200;
}

// Moves the bar on the screen; if the display is busy, the next data tries again.
static void showProgress() {
    const int percent = s_size ? (int)((uint64_t)s_received * 100 / s_size) : 0;
    if (percent == s_shownPercent) return;
    extendOverlay(s_overlayId, OTA_OVERLAY_MS);
    if (drawOverlayProgress(s_overlayId, percent)) s_shownPercent = percent;
}

int otaBegin(const String& request, String& body) {
    if (!otaEnabled()) return fail(403, "updates are off: this firmware was built without a key", body);
    if (s_state != OtaState::IDLE) return fail(409, "an update is already in progress", body);

    JsonDocument doc;
    if (deserializeJson(doc, request) != DeserializationError::Ok) return fail(400, "json parse error", body);
    const size_t size = doc["size"] | 0u;
    const String sha = doc["sha256"] | "";
    const String nonce = doc["nonce"] | "";
    const String auth = doc["auth"] | "";

    const bool nonceOk = s_nonce.length() && nonce == s_nonce && millis() - s_nonceMs < OTA_NONCE_MS;
    s_nonce = "";  // one use, right or wrong
    if (!nonceOk) return fail(401, "nonce expired", body);
    uint8_t given[32];
    uint8_t expected[32];
    const String message = "stackchan-ota:" + nonce + ":" + String((unsigned)size) + ":" + sha;
    if (!fromHex(auth, given) ||
        mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256),
                        reinterpret_cast<const uint8_t*>(STACKCHAN_OTA_KEY), sizeof(STACKCHAN_OTA_KEY) - 1,
                        reinterpret_cast<const uint8_t*>(message.c_str()), message.length(), expected) != 0 ||
        !sameBytes(given, expected, sizeof(expected))) {
        return fail(401, "wrong key", body);
    }
    if (!fromHex(sha, s_expected)) return fail(400, "bad sha256", body);
    if (s_trial) return fail(409, "the current firmware is still on trial", body);
    const esp_partition_t* next = esp_ota_get_next_update_partition(nullptr);
    if (!next || next == esp_ota_get_running_partition()) return fail(409, "no second firmware slot", body);
    if (size == 0 || size > next->size) return fail(413, "the firmware does not fit", body);
    if (isPlaybackBusy() || isPlaybackActive() || isMicRecordingActive() || isCameraSessionActive() ||
        isDancing()) {
        return fail(409, "busy", body);
    }
    musicStop();
    if (!Update.begin(size)) return fail(500, Update.errorString(), body);
    mbedtls_sha256_init(&s_sha);
    s_shaOpen = true;
    if (mbedtls_sha256_starts_ret(&s_sha, 0) != 0) {
        abandon("sha256 failed");
        return fail(500, s_error.c_str(), body);
    }

    s_size = size;
    s_received = 0;
    s_error = "";
    s_pieceOk = false;
    setState(OtaState::RECEIVING);
    if (isSleepMode()) exitSleepMode("update");
    noteActivity(0);
    s_overlayId = showRetroOverlay("Actualizando", "No me apagues", OTA_OVERLAY_MS);
    s_shownPercent = -1;
    showProgress();
    // The robots run the same firmware: the PC says whose colour it is.
    const JsonVariantConst led = doc["led"];
    setLedHeartbeat(true, led[0] | 0, led[1] | 0, led[2] | 255);
    Serial.printf("[OTA] Ready for %u bytes in %s\n", (unsigned)size, next->label);
    body = "{\"success\":true}";
    return 200;
}

void otaRaw(OtaRawStatus status, long offset, uint8_t* data, size_t size) {
    switch (status) {
        case OTA_RAW_START:
            s_pieceOk = s_state == OtaState::RECEIVING && offset >= 0 && (size_t)offset == s_received;
            return;
        case OTA_RAW_WRITE:
            if (!s_pieceOk || s_state != OtaState::RECEIVING) return;  // read and dropped
            if (size > s_size - s_received) {
                abandon("more data than announced");
                return;
            }
            if (mbedtls_sha256_update_ret(&s_sha, data, size) != 0) {
                abandon("sha256 failed");
                return;
            }
            if (Update.write(data, size) != size) {
                abandon(Update.errorString());
                return;
            }
            s_received += size;
            s_stateMs = millis();
            showProgress();
            updateLedEffect();  // loop() waits while a piece arrives
            return;
        case OTA_RAW_END:
            return;  // otaPieceDone() follows
        case OTA_RAW_ABORTED:
            // What arrived is good: the PC goes on from s_received.
            Serial.printf("[OTA] Connection cut at %u bytes\n", (unsigned)s_received);
            return;
    }
}

int otaPieceDone(String& body) {
    if (s_state != OtaState::RECEIVING) {
        return fail(410, s_error.length() ? s_error.c_str() : "call /ota/begin first", body);
    }
    if (!s_pieceOk) return fail(409, "wrong offset", body);
    s_pieceOk = false;
    if (s_received < s_size) {
        body = "{\"success\":true,\"received\":" + String((unsigned)s_received) + "}";
        return 200;
    }
    uint8_t actual[32];
    const bool hashed = mbedtls_sha256_finish_ret(&s_sha, actual) == 0;
    closeSha();
    if (!hashed || !sameBytes(actual, s_expected, sizeof(actual))) {
        abandon("the firmware arrived damaged");
        return fail(400, s_error.c_str(), body);
    }
    // Only here does the new image become bootable.
    if (!Update.end()) {
        abandon(Update.errorString());
        return fail(500, s_error.c_str(), body);
    }
    Serial.printf("[OTA] %u bytes verified, restarting\n", (unsigned)s_received);
    setState(OtaState::RESTARTING);
    body = "{\"success\":true,\"restarting\":true}";
    return 200;
}

bool isOtaActive() { return s_state != OtaState::IDLE; }

void serviceOta() {
    const uint32_t elapsed = millis() - s_stateMs;
    if (s_state == OtaState::RESTARTING && elapsed >= OTA_RESTART_MS) {
        setLedHeartbeat(false);  // the LEDs keep their last colour across a restart
        envHistoryFlushNow();    // the last minutes of the 24 h history
        ESP.restart();
    }
    if (s_state == OtaState::RECEIVING && elapsed >= OTA_SILENCE_MS) abandon("the firmware stopped arriving");
}
