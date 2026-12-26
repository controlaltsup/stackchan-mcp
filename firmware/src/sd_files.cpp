#include "sd_files.h"

#include <ArduinoJson.h>

#include "camera_service.h"
#include "dance_service.h"
#include "mic_service.h"
#include "music_player.h"
#include "ota_service.h"
#include "pcm_stream_service.h"
#include "playback_service.h"
#include "sd_service.h"

static constexpr uint32_t UPLOAD_SILENCE_MS = 180000;          // nobody continues it: drop it
static constexpr uint32_t UPLOAD_MAX_BYTES = 200u * 1024 * 1024;
static constexpr size_t NAME_MAX_BYTES = 120;
static constexpr int WRITE_TRIES = 3;                          // the display bus may be busy
static const char* PART_NAME = "/.subida.part";

static String s_id;          // empty: no upload in progress
static String s_dir;
static String s_name;
static uint32_t s_size = 0;
static uint32_t s_received = 0;
static uint32_t s_lastMs = 0;
static uint8_t* s_buf = nullptr;
static size_t s_bufLen = 0;
static bool s_pieceSeen = false;    // the raw handler ran for this request
static bool s_pieceTooBig = false;
static String s_pieceId;
static long s_pieceOffset = -1;
static String s_doneId;      // last finished upload, for a reply lost on the way
static String s_donePath;

static int fail(int status, const char* error, String& body) {
    JsonDocument doc;
    doc["success"] = false;
    doc["error"] = error;
    if (s_id.length()) doc["received"] = s_received;
    serializeJson(doc, body);
    return status;
}

static const char* busyReason() {
    if (isOtaActive()) return "update";
    if (isMusicPlaying() || isPlaybackBusy() || isPlaybackActive() || isPcmStreamActive()) return "sound";
    if (isMicRecordingActive()) return "mic";
    if (isCameraSessionActive()) return "camera";
    if (isDancing()) return "dance";
    return "";
}

static int failBusy(const char* reason, String& body) {
    JsonDocument doc;
    doc["success"] = false;
    doc["error"] = "busy";
    doc["busy"] = reason;
    serializeJson(doc, body);
    return 409;
}

// Normalizes the path. False unless it is a file name inside /fotos or /music.
static bool managedPath(String& path) {
    if (!sdCleanPath(path)) return false;
    if (!path.startsWith("/fotos/") && !path.startsWith("/music/")) return false;
    return !path.endsWith("/") && path.indexOf("/.") < 0;
}

static void endUpload(bool removePart) {
    if (removePart && s_dir.length()) sdRemoveFile(s_dir + PART_NAME);
    free(s_buf);
    s_buf = nullptr;
    s_bufLen = 0;
    s_id = "";
}

int sdFileRead(String path, uint32_t offset, uint8_t** data, size_t* len, uint32_t* total, String& body) {
    *data = nullptr;
    *len = 0;
    if (!managedPath(path)) return fail(403, "forbidden", body);
    const char* busy = busyReason();
    if (*busy) return failBusy(busy, body);
    if (!sdAvailable()) return fail(503, "no_card", body);
    uint8_t* buf = (uint8_t*)ps_malloc(SD_PIECE_BYTES);
    if (!buf) return fail(503, "memory", body);
    const int got = sdReadAt(path, offset, buf, SD_PIECE_BYTES, total);
    if (got < 0) {
        free(buf);
        return fail(got == SD_READ_BUSY ? 503 : 404, got == SD_READ_BUSY ? "sd_busy" : "not_found", body);
    }
    *data = buf;
    *len = (size_t)got;
    return 200;
}

int sdFileDelete(const String& request, String& body) {
    JsonDocument doc;
    if (deserializeJson(doc, request) != DeserializationError::Ok) return fail(400, "bad_request", body);
    String path = doc["path"] | "";
    if (!managedPath(path)) return fail(403, "forbidden", body);
    if (isOtaActive()) return failBusy("update", body);
    // The card's file system does not notice that a file is open, so the song
    // that plays must not be deleted. Any folder can be played.
    if (isMusicPlaying()) return failBusy("sound", body);
    if (!sdAvailable()) return fail(503, "no_card", body);
    if (!sdIsFile(path)) return fail(404, "not_found", body);
    if (!sdRemoveFile(path)) return fail(500, "delete_failed", body);
    Serial.printf("[SDFILES] Deleted %s\n", path.c_str());
    body = "{\"success\":true}";
    return 200;
}

int sdUploadBegin(const String& request, String& body) {
    JsonDocument doc;
    if (deserializeJson(doc, request) != DeserializationError::Ok) return fail(400, "bad_request", body);
    const String name = doc["name"] | "";
    const uint32_t size = doc["size"] | 0u;
    if (name.isEmpty() || name.length() > NAME_MAX_BYTES || name[0] == '.' || name[0] == ' ') {
        return fail(400, "bad_name", body);
    }
    for (size_t i = 0; i < name.length(); i++) {
        const uint8_t c = (uint8_t)name[i];
        if (c < 0x20 || c == 0x7F || strchr("/\\:*?\"<>|", c)) return fail(400, "bad_name", body);
    }
    String lower = name;
    lower.toLowerCase();
    const char* dir = lower.endsWith(".mp3") ? "/music"
                      : (lower.endsWith(".jpg") || lower.endsWith(".jpeg")) ? "/fotos" : nullptr;
    if (!dir) return fail(415, "bad_type", body);
    if (size == 0 || size > UPLOAD_MAX_BYTES) return fail(413, "bad_size", body);
    if (s_id.length()) return fail(409, "other_upload", body);
    const char* busy = busyReason();
    if (*busy) return failBusy(busy, body);
    if (!sdAvailable()) return fail(503, "no_card", body);
    if (!sdMakeDir(dir)) return fail(503, "sd_busy", body);
    s_buf = (uint8_t*)ps_malloc(SD_PIECE_BYTES);
    if (!s_buf) return fail(503, "memory", body);
    s_bufLen = 0;
    s_dir = dir;
    s_name = name;
    s_size = size;
    s_received = 0;
    s_lastMs = millis();
    char id[17];
    snprintf(id, sizeof(id), "%08x%08x", (unsigned)esp_random(), (unsigned)esp_random());
    s_id = id;
    Serial.printf("[SDFILES] Upload of %s/%s, %u bytes\n", dir, name.c_str(), (unsigned)size);
    JsonDocument out;
    out["success"] = true;
    out["id"] = s_id;
    out["piece"] = SD_PIECE_BYTES;
    serializeJson(out, body);
    return 200;
}

void sdUploadRaw(SdUploadRawStatus status, const String& id, long offset, const uint8_t* data, size_t size) {
    switch (status) {
        case SD_UPLOAD_RAW_START:
            s_pieceSeen = true;
            s_pieceTooBig = false;
            s_pieceId = id;
            s_pieceOffset = offset;
            s_bufLen = 0;
            return;
        case SD_UPLOAD_RAW_WRITE:
            if (!s_buf || s_pieceTooBig) return;  // read and dropped
            if (size > SD_PIECE_BYTES - s_bufLen) {
                s_pieceTooBig = true;
                return;
            }
            memcpy(s_buf + s_bufLen, data, size);
            s_bufLen += size;
            return;
        case SD_UPLOAD_RAW_END:
            return;  // sdUploadPieceDone() follows
        case SD_UPLOAD_RAW_ABORTED:
            s_pieceSeen = false;  // nothing was written: the page sends it again
            s_bufLen = 0;
            return;
    }
}

static int doneReply(String& body) {
    JsonDocument out;
    out["success"] = true;
    out["done"] = true;
    out["path"] = s_donePath;
    serializeJson(out, body);
    return 200;
}

int sdUploadPieceDone(String& body) {
    const bool seen = s_pieceSeen;
    s_pieceSeen = false;
    if (!seen || s_pieceId.isEmpty()) return fail(400, "bad_request", body);
    if (s_pieceId == s_doneId) return doneReply(body);
    if (s_pieceId != s_id) return fail(410, "gone", body);
    s_lastMs = millis();
    if (s_pieceTooBig || s_bufLen == 0) return fail(400, "bad_piece", body);
    if (s_pieceOffset < 0 || (uint32_t)s_pieceOffset != s_received) return fail(409, "offset", body);
    if (s_bufLen > s_size - s_received) return fail(400, "bad_piece", body);
    const char* busy = busyReason();
    if (*busy) return failBusy(busy, body);

    const String part = s_dir + PART_NAME;
    bool written = false;
    for (int i = 0; i < WRITE_TRIES && !written; i++) {
        written = sdWriteAt(part, s_received, s_buf, s_bufLen);
    }
    if (!written) {
        endUpload(true);
        return fail(500, "write_failed", body);
    }
    s_received += s_bufLen;
    if (s_received < s_size) {
        body = "{\"success\":true,\"received\":" + String((unsigned)s_received) + "}";
        return 200;
    }
    String path;
    for (int i = 0; i < WRITE_TRIES && path.isEmpty(); i++) {
        path = sdFinishFile(part, s_dir, s_name, s_size);
    }
    if (path.isEmpty()) {
        endUpload(true);
        return fail(500, "write_failed", body);
    }
    Serial.printf("[SDFILES] Saved %s\n", path.c_str());
    s_doneId = s_id;
    s_donePath = path;
    endUpload(false);
    return doneReply(body);
}

int sdUploadCancel(const String& request, String& body) {
    JsonDocument doc;
    if (deserializeJson(doc, request) != DeserializationError::Ok) return fail(400, "bad_request", body);
    const String id = doc["id"] | "";
    if (id.length() && id == s_id) endUpload(true);
    body = "{\"success\":true}";
    return 200;
}

int sdUploadStatus(const String& id, String& body) {
    if (id.length() && id == s_id) s_lastMs = millis();
    JsonDocument out;
    out["success"] = true;
    out["busy"] = busyReason();
    serializeJson(out, body);
    return 200;
}

void serviceSdUpload() {
    if (s_id.isEmpty() || millis() - s_lastMs < UPLOAD_SILENCE_MS) return;
    Serial.println("[SDFILES] Upload abandoned");
    endUpload(true);
}
