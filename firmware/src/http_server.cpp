#include <M5Unified.h>
#include <WebServer.h>
#include <uri/UriBraces.h>
#include <ArduinoJson.h>
#include <algorithm>
#include "http_server.h"
#include "types.h"
#include "servo_service.h"
#include "dance_service.h"
#include "camera_service.h"
#include "face_service.h"
#include "playback_service.h"
#include "mic_service.h"
#include "recording_store.h"
#include "pcm_upload.h"
#include "audio_gate.h"
#include "pcm_stream_service.h"
#include "env_service.h"
#include "env_history.h"
#include "dht_service.h"
#include "led_service.h"
#include "brightness_service.h"
#include "reminder_service.h"
#include "time_service.h"
#include <Preferences.h>
#include "idle_face.h"
#include "unit_service.h"
#include "sound_fx.h"
#include "audio_test.h"
#include "touch_service.h"
#include "phone_notice.h"
#include "pet_service.h"
#include "firmware_command.h"
#include "booth_mode.h"
#include "grove_bus.h"
#include "status_service.h"
#include "guide_page.h"
#include "sd_service.h"
#include "sd_files.h"
#include "music_player.h"
#include "ir_service.h"
#include "ota_service.h"
#include "video_service.h"
#if STACKCHAN_SR_ENABLED
#include "sr_service.h"
#endif

static WebServer httpServer(80);

// Both transports execute these handlers on the main loop. Network callbacks
// never enter this adapter or the hardware services it calls.
class CommandContext {
public:
    FirmwareCommand* outbound = nullptr;

    bool hasArg(const String& name) {
        if (!outbound) return httpServer.hasArg(name);
        return name == "plain" ? ::outbound::hasRequestBody(outbound->request)
                               : !outbound->request["query"][name].isUnbound();
    }
    String arg(const String& name) {
        if (!outbound) return httpServer.arg(name);
        if (name == "plain") {
            String body;
            if (hasArg(name)) serializeJson(outbound->request["body"], body);
            return body;
        }
        return String(outbound->request["query"][name] | "");
    }
    String header(const char* name) {
        return outbound ? String("") : httpServer.header(name);
    }
    String uri() {
        return outbound ? String(outbound->request["path"] | "") : httpServer.uri();
    }
    void send(int status, const char* contentType, const String& body) {
        if (!outbound) {
            httpServer.send(status, contentType, body);
            return;
        }
        outbound->status = status;
        outbound->body = body;
        outbound->contentType = contentType;
    }
    bool send_P(int status, const char* contentType, const char* data, size_t size) {
        if (!outbound) {
            httpServer.send_P(status, contentType, data, size);
            return true;
        }
        uint8_t* frame = nullptr;
        const auto result = ::outbound::copyBinaryResponse(outbound->info.id, contentType,
            reinterpret_cast<const uint8_t*>(data), size, &frame, ps_malloc);
        if (result == ::outbound::BinaryCopyResult::TOO_LARGE) {
            send(413, "application/json", "{\"success\":false,\"error\":\"binary response too large\"}");
            return false;
        }
        if (result != ::outbound::BinaryCopyResult::OK) {
            send(503, "application/json", "{\"success\":false,\"error\":\"response allocation failed\"}");
            return false;
        }
        outbound->binaryFrame = frame;
        outbound->binarySize = size;
        outbound->status = status;
        outbound->contentType = contentType;
        return true;
    }
};

static CommandContext server;

static String   s_pcm_diag_session = "";
static long     s_pcm_diag_next_seq = 0;

static const char* PCM_HEADER_SESSION = "X-Stackchan-Pcm-Session";
static const char* PCM_HEADER_SEQ = "X-Stackchan-Pcm-Seq";
static const char* PCM_HEADER_FINAL = "X-Stackchan-Pcm-Final";
static const char* PCM_HEADER_MODE = "X-Stackchan-Pcm-Mode";
static const char* OTA_HEADER_OFFSET = "X-Stackchan-Ota-Offset";
static const char* SD_HEADER_ID = "X-Stackchan-Sd-Id";
static const char* SD_HEADER_OFFSET = "X-Stackchan-Sd-Offset";

// ────────────────────────────────────────────
// POST /play
// body: {"voice_url": "http://..."}
// → AudioTaskをキューに積んで再生
// ────────────────────────────────────────────
// Sleep mode (17-dic): action commands wake the robot first.
static void wakeForCommand() {
    if (isSleepMode()) exitSleepMode("command");
}

static void handlePlay() {
    wakeForCommand();
    if (!server.hasArg("plain")) {
        server.send(400, "application/json", "{\"success\":false,\"error\":\"no body\"}");
        return;
    }

    JsonDocument doc;
    if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
        server.send(400, "application/json", "{\"success\":false,\"error\":\"json parse error\"}");
        return;
    }

    const char* voice_url = doc["voice_url"] | "";
    if (strlen(voice_url) == 0) {
        server.send(400, "application/json", "{\"success\":false,\"error\":\"voice_url required\"}");
        return;
    }

    AudioTask task;
    task.voice_id  = String("mcp_") + String(millis());
    task.voice_url = String(voice_url);
    task.priority  = PRIORITY_NORMAL;
    if (!enqueueAudioTask(task)) {
        Serial.printf("[HTTP] POST /play -> queue failed: %s\n", voice_url);
        server.send(503, "application/json", "{\"success\":false,\"error\":\"play queue full\"}");
        return;
    }

    Serial.printf("[HTTP] POST /play -> queued: %s\n", voice_url);
    server.send(200, "application/json", "{\"success\":true}");
}

static String headerOrArg(const char* headerName, const char* argName) {
    String value = server.header(headerName);
    if (value.length() > 0) {
        return value;
    }
    return server.arg(argName);
}

// ────────────────────────────────────────────
// POST /play/pcm
// body: raw 24kHz mono s16le PCM
// ────────────────────────────────────────────
static void handlePlayPcm() {
    wakeForCommand();
    const char* uploadError = server.outbound ? nullptr : consumePcmUploadError();
    if (uploadError) {
        String body = "{\"success\":false,\"error\":\"";
        body += uploadError;
        body += "\"}";
        clearPcmUpload();
        server.send(400, "application/json", body);
        return;
    }
    if (server.outbound ? !server.outbound->pcmData : !hasPcmUploadBody()) {
        server.send(400, "application/json", "{\"success\":false,\"error\":\"no pcm body\"}");
        return;
    }

    PcmUploadBuffer upload;
    if (server.outbound) {
        upload = {server.outbound->pcmData, server.outbound->info.binarySize};
        server.outbound->pcmData = nullptr;
    } else {
        upload = takePcmUploadBody();
    }
    const size_t pcmSize = upload.size;
    String sessionId = headerOrArg(PCM_HEADER_SESSION, "session");
    String seqArg = headerOrArg(PCM_HEADER_SEQ, "seq");
    long seq = seqArg.length() ? seqArg.toInt() : -1;
    String finalArg = headerOrArg(PCM_HEADER_FINAL, "final");
    bool finalSegment = finalArg == "1" || finalArg == "true";
    String pcmMode = headerOrArg(PCM_HEADER_MODE, "mode");
    bool stagedMode = pcmMode == "staged" || server.arg("staged") == "1" || server.arg("defer") == "1";
    uint8_t* pcmData = upload.data;

    long expectedSeq = s_pcm_diag_next_seq;
    bool newDiagSession = sessionId != s_pcm_diag_session;
    if (newDiagSession) {
        expectedSeq = 0;
    }
    bool seqValid = true;
    if (seq < 0 || seq != expectedSeq) {
        Serial.printf("[HTTP] PCM seq invalid: session=%s got=%ld expected=%ld final=%s bytes=%u\n",
                      sessionId.c_str(), seq, expectedSeq,
                      finalSegment ? "true" : "false", (unsigned)pcmSize);
        seqValid = false;
    }

    if (!seqValid) {
        free(pcmData);
        if (server.outbound) clearQueuedPcmSession(sessionId, PcmOrigin::OUTBOUND, server.outbound->generation);
        else clearQueuedPcmPlayback();
        server.send(409, "application/json", "{\"success\":false,\"error\":\"pcm seq invalid\"}");
        return;
    }
    const PcmOrigin origin = server.outbound ? PcmOrigin::OUTBOUND : PcmOrigin::DIRECT;
    const uint32_t generation = server.outbound ? server.outbound->generation : 0;
    PcmPlaybackResult result = stagedMode
        ? stagePcmPlayback(pcmData, pcmSize, sessionId, seq, finalSegment, origin, generation)
        : startPcmPlayback(pcmData, pcmSize, sessionId, finalSegment, origin, generation);
    if (result != PCM_PLAYBACK_OK && result != PCM_PLAYBACK_QUEUED) {
        if (result != PCM_PLAYBACK_SPEAKER_FAILED) {
            free(pcmData);
        }
        Serial.printf("[HTTP] POST /play/pcm failed -> session=%s seq=%ld bytes=%u final=%s result=%d\n",
                      sessionId.c_str(), seq, (unsigned)pcmSize,
                      finalSegment ? "true" : "false", result);
        if (result == PCM_PLAYBACK_BUSY) {
            server.send(409, "application/json", "{\"success\":false,\"error\":\"playback busy\"}");
        } else if (result == PCM_PLAYBACK_SESSION_MISMATCH) {
            server.send(409, "application/json", "{\"success\":false,\"error\":\"pcm session mismatch\"}");
        } else if (result == PCM_PLAYBACK_SPEAKER_FAILED) {
            server.send(500, "application/json", "{\"success\":false,\"error\":\"speaker failed\"}");
        } else {
            server.send(400, "application/json", "{\"success\":false,\"error\":\"invalid pcm\"}");
        }
        return;
    }

    if (newDiagSession) {
        s_pcm_diag_session = sessionId;
        Serial.printf("[HTTP] PCM diag new session=%s\n", sessionId.c_str());
    }
    s_pcm_diag_next_seq = seq + 1;

    Serial.printf("[HTTP] POST /play/pcm -> session=%s seq=%ld bytes=%u final=%s mode=%s result=%d queued=%s\n",
                  sessionId.c_str(), seq, (unsigned)pcmSize,
                  finalSegment ? "true" : "false", stagedMode ? "staged" : "stream",
                  result,
                  result == PCM_PLAYBACK_QUEUED ? "true" : "false");
    if (result == PCM_PLAYBACK_QUEUED) {
        if (stagedMode) {
            server.send(202, "application/json", "{\"success\":true,\"queued\":true,\"staged\":true,\"format\":\"s16le\",\"sample_rate\":24000,\"channels\":1}");
        } else {
            server.send(202, "application/json", "{\"success\":true,\"queued\":true,\"staged\":false,\"format\":\"s16le\",\"sample_rate\":24000,\"channels\":1}");
        }
    } else {
        server.send(200, "application/json", "{\"success\":true,\"queued\":false,\"staged\":false,\"format\":\"s16le\",\"sample_rate\":24000,\"channels\":1}");
    }
}

static void handlePlayPcmRaw() {
    HTTPRaw& raw = httpServer.raw();

    if (raw.status == RAW_START) {
        handlePcmUploadRaw(PCM_UPLOAD_RAW_START, nullptr, 0);
        return;
    }

    if (raw.status == RAW_WRITE) {
        handlePcmUploadRaw(PCM_UPLOAD_RAW_WRITE, raw.buf, raw.currentSize);
        return;
    }

    if (raw.status == RAW_END) {
        handlePcmUploadRaw(PCM_UPLOAD_RAW_END, nullptr, 0);
        return;
    }

    if (raw.status == RAW_ABORTED) {
        handlePcmUploadRaw(PCM_UPLOAD_RAW_ABORTED, nullptr, 0);
    }
}

// ────────────────────────────────────────────
// POST /mode
// body: {"mode": "mcp"}
// → Recording is always MCP pull mode; this endpoint clears stale recordings.
// ────────────────────────────────────────────
static void handleMode() {
    if (!server.hasArg("plain")) {
        server.send(400, "application/json", "{\"success\":false,\"error\":\"no body\"}");
        return;
    }

    JsonDocument doc;
    if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
        server.send(400, "application/json", "{\"success\":false,\"error\":\"json parse error\"}");
        return;
    }

    const char* mode = doc["mode"] | "";
    if (strcmp(mode, "mcp") == 0) {
        clearLastRecording();
        Serial.println("[HTTP] Mode -> MCP (buffer cleared)");
        server.send(200, "application/json", "{\"success\":true,\"mode\":\"mcp\"}");
    } else {
        server.send(400, "application/json", "{\"success\":false,\"error\":\"mode must be mcp\"}");
    }
}

// ────────────────────────────────────────────
// GET/POST /booth: persistent microphone capture policy.
// ────────────────────────────────────────────
static void sendBoothStatus(bool success = true) {
    if (isBoothMode() && !isMicrophoneCaptureStopped()) success = false;
    JsonDocument doc;
    doc["success"] = success;
    doc["booth_mode"] = isBoothMode();
    doc["persisted"] = isBoothModePersisted();
    doc["capture_allowed"] = !isBoothMode();
    doc["mic_running"] = M5.Mic.isRunning();
    if (!success) doc["error"] = "Booth mode transition incomplete; inspect status before retrying";
    String body;
    serializeJson(doc, body);
    server.send(success ? 200 : 503, "application/json", body);
}

static void handleBoothStatus() { sendBoothStatus(); }

static void handleBoothSet() {
    JsonDocument doc;
    if (!server.hasArg("plain") ||
        deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok ||
        !doc.is<JsonObject>() || doc.size() != 1 || !doc["enabled"].is<bool>()) {
        server.send(400, "application/json", "{\"success\":false,\"error\":\"expected only enabled: boolean\"}");
        return;
    }
    sendBoothStatus(setBoothMode(doc["enabled"].as<bool>()));
}

// POST /listen: start recording now, without waiting for a voice. For the
// answer to a question: a short "si, si" is too brief to start the mic alone.
// success false = the mic is not on yet, or something is playing: ask again.
static void handleListen() {
    noteActivity(0);
    const bool started = !isOtaActive() && requestHostRecording();
    server.send(200, "application/json", started ? "{\"success\":true}" : "{\"success\":false}");
}

// GET /audio/status: recording state and monotonic host pet-notification counter.
static void handleAudioStatus() {
    TouchRuntimeStatus touch = getTouchRuntimeStatus();
    String body = "{\"ready\":";
    body += !isBoothMode() && hasLastRecording() ? "true" : "false";
    body += ",\"booth_mode\":";
    body += isBoothMode() ? "true" : "false";
    body += ",\"mode\":\"mcp\",\"source\":\"";
    body += recordingSourceName(getLastRecordingSource());
    body += "\",\"touch_pet_count\":";
    body += String(touch.petCount);
    body += "}";
    server.send(200, "application/json", body);
}

// ────────────────────────────────────────────
// GET /audio
// → 録音済みWAVをそのまま返す（1回読んだらクリア）
// ────────────────────────────────────────────
static void handleAudio() {
    noteActivity(0);
    if (isBoothMode()) {
        server.send(409, "application/json", "{\"success\":false,\"error\":\"microphone capture blocked by booth mode\"}");
        return;
    }
    RecordingSnapshot recording = getLastRecording();
    if (!recording.data || recording.size == 0) {
        server.send(404, "application/json", "{\"success\":false,\"error\":\"no audio\"}");
        return;
    }

    Serial.printf("[HTTP] GET /audio -> %u bytes\n", (unsigned)recording.size);
    // Failed outbound copies must leave the recording available. Once copied,
    // the response owns its bytes independently; delivery is never replayed.
    if (server.send_P(200, "audio/wav", (const char*)recording.data, recording.size)) {
        markLastRecordingConsumed();
    }
}

// ────────────────────────────────────────────
// GET /audio/ambient
// → last 5 s of the room as a WAV if there was sound nearly all the time, else
// 204. The PC looks for music in it. Not activity: it must not keep the robot awake.
// ────────────────────────────────────────────
static void handleAudioAmbient() {
    size_t size = 0;
    uint8_t* wav = takeAmbientWav(size);
    if (!wav) {
        server.send(204, "text/plain", "");
        return;
    }
    server.send_P(200, "audio/wav", (const char*)wav, size);
    free(wav);
}

// ────────────────────────────────────────────
// POST /move
// body: {"x": float, "y": float, "speed": int}
// → Servo move head (degrees)
// ────────────────────────────────────────────
static void handleMove() {
    wakeForCommand();
    noteActivity(2000);
    if (!server.hasArg("plain")) {
        server.send(400, "application/json", "{\"success\":false,\"error\":\"no body\"}");
        return;
    }

    JsonDocument doc;
    if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
        server.send(400, "application/json", "{\"success\":false,\"error\":\"json parse error\"}");
        return;
    }

    float x = doc["x"] | 0.0f;
    float y = doc["y"] | 0.0f;
    int speed = doc["speed"] | 50;
    bool interruptGesture = doc["interrupt_gesture"] | true;

    if (!isServoReady()) {
        server.send(503, "application/json", "{\"success\":false,\"error\":\"servo not ready\"}");
        return;
    }
    if (!interruptGesture && getServoStatus().gestureActive) {
        server.send(409, "application/json",
                    "{\"success\":false,\"error\":\"gesture active\"}");
        return;
    }
    // "glide":true (buttons in /status): slow eased path, "speed" is ignored.
    const bool glide = doc["glide"] | false;
    bool ack = glide ? servoGlideTo(x, y) : servoMove(x, y, speed);

    Serial.printf("[HTTP] POST /move -> x=%.1f y=%.1f speed=%d\n", x, y, speed);
    server.send(200, "application/json", ack ? "{\"success\":true,\"ack\":true}" : "{\"success\":true,\"ack\":false}");
}

// ────────────────────────────────────────────
// POST /home
// → Return head to center position
// ────────────────────────────────────────────
static void handleHome() {
    wakeForCommand();
    noteActivity(2000);
    if (!isServoReady()) {
        server.send(503, "application/json", "{\"success\":false,\"error\":\"servo not ready\"}");
        return;
    }
    // A glide since 23-dic: a spring move from the side was far too fast.
    bool ack = servoGlideHome();
    Serial.println("[HTTP] POST /home");
    server.send(200, "application/json", ack ? "{\"success\":true,\"ack\":true}" : "{\"success\":true,\"ack\":false}");
}

// ────────────────────────────────────────────
// POST /nod
// → Nod "yes" gesture
// ────────────────────────────────────────────
// ?limit=1: "calm head" gesture, skipped (ack false) if a gesture started
// less than 20 s ago. Dialogues and the autopilot ask for it; direct
// commands, dances and chain effects do not.
static bool gestureLimitRequested() {
    return server.arg("limit") == "1";
}

static void handleNod() {
    wakeForCommand();
    noteActivity(0);
    if (!isServoReady()) {
        server.send(503, "application/json", "{\"success\":false,\"error\":\"servo not ready\"}");
        return;
    }
    const bool limited = gestureLimitRequested();
    bool ack = servoNod(limited);
    if (ack) noteActivity(3000);  // "thinking" only for a gesture that runs
    Serial.printf("[HTTP] POST /nod%s\n", limited ? " (limited)" : "");
    server.send(200, "application/json", ack ? "{\"success\":true,\"ack\":true}" : "{\"success\":true,\"ack\":false}");
}

// ────────────────────────────────────────────
// POST /shake
// → Shake "no" gesture
// ────────────────────────────────────────────
static void handleShake() {
    wakeForCommand();
    noteActivity(0);
    if (!isServoReady()) {
        server.send(503, "application/json", "{\"success\":false,\"error\":\"servo not ready\"}");
        return;
    }
    const bool limited = gestureLimitRequested();
    bool ack = servoShake(limited);
    if (ack) noteActivity(3000);
    Serial.printf("[HTTP] POST /shake%s\n", limited ? " (limited)" : "");
    server.send(200, "application/json", ack ? "{\"success\":true,\"ack\":true}" : "{\"success\":true,\"ack\":false}");
}

// ────────────────────────────────────────────
// POST /dance
// body: {"name": "mezcla"} (a dance or figure of dance_service.h, or "parar")
// → This robot dances alone, without the PC
// ────────────────────────────────────────────
static void handleDance() {
    JsonDocument doc;
    if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
        server.send(400, "application/json", "{\"success\":false,\"error\":\"json parse error\"}");
        return;
    }
    const char* name = doc["name"] | "";
    Serial.printf("[HTTP] POST /dance -> %s\n", name);
    if (!strcmp(name, "parar")) {
        stopDance();
        server.send(200, "application/json", "{\"success\":true}");
        return;
    }
    if (!isDanceName(name)) {
        server.send(400, "application/json", "{\"success\":false,\"error\":\"unknown dance\"}");
        return;
    }
    wakeForCommand();
    noteActivity(0);
    if (!isServoReady()) {
        server.send(503, "application/json", "{\"success\":false,\"error\":\"servo not ready\"}");
        return;
    }
    bool ack = startDance(name);
    server.send(200, "application/json", ack ? "{\"success\":true,\"ack\":true}" : "{\"success\":true,\"ack\":false}");
}

static void addFeedback(JsonObject obj, const ServoFeedback& fb) {
    obj["ok"] = fb.ok;
    obj["position"] = fb.position;
    obj["speed"] = fb.speed;
    obj["load"] = fb.load;
    obj["voltage"] = fb.voltage;
    obj["temperature"] = fb.temperature;
    obj["moving"] = fb.moving;
    obj["current"] = fb.current;
}

// ────────────────────────────────────────────
// GET /servo/status
// → Servo communication and feedback diagnostics
// ────────────────────────────────────────────
static void handleServoStatus() {
    ServoStatus status = getServoStatus();
    JsonDocument doc;
    doc["ready"] = status.ready;
    doc["last_command_ok"] = status.lastCommandOk;
    doc["last_yaw_raw"] = status.lastYawRaw;
    doc["last_pitch_raw"] = status.lastPitchRaw;
    doc["last_yaw_result"] = status.lastYawResult;
    doc["last_pitch_result"] = status.lastPitchResult;
    doc["last_command_ms"] = status.lastCommandMs;
    doc["gesture_active"] = status.gestureActive;
    doc["gesture"] = status.gestureName;

    JsonObject yaw = doc["yaw"].to<JsonObject>();
    JsonObject pitch = doc["pitch"].to<JsonObject>();
    addFeedback(yaw, status.yaw);
    addFeedback(pitch, status.pitch);

    String body;
    serializeJson(doc, body);
    server.send(200, "application/json", body);
}

// ────────────────────────────────────────────
// GET /touch/status
// → Si12T touch-strip state and camera handoff diagnostics
// ────────────────────────────────────────────
static void handleTouchStatus() {
    TouchRuntimeStatus status = getTouchRuntimeStatus();
    JsonDocument doc;
    doc["available"] = status.available;
    doc["booth_mode"] = isBoothMode();
    doc["suspended"] = status.suspended;
    doc["petting_active"] = status.pettingActive;
    JsonArray intensities = doc["intensities"].to<JsonArray>();
    for (uint8_t intensity : status.intensities) {
        intensities.add(intensity);
    }
    doc["last_event"] = status.lastEvent;
    doc["last_event_ms"] = status.lastEventMs;
    doc["pet_count"] = status.petCount;
    doc["suppressed_pet_count"] = status.suppressedPetCount;
    doc["record_request_count"] = status.recordRequestCount;
    doc["record_start_failure_count"] = status.recordStartFailureCount;
    doc["resume_failure_count"] = status.resumeFailureCount;
    doc["sensitivity"] = status.sensitivity;
    doc["last_touch_ms"] = status.lastTouchMs;
    doc["too_long_count"] = status.tooLongCount;

    String body;
    serializeJson(doc, body);
    server.send(200, "application/json", body);
}

// POST /touch/sensitivity {"level":0-7}: 0 notices the lightest touch, 3 is the
// factory one, 7 needs the most.
static void handleTouchSensitivity() {
    JsonDocument doc;
    if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok ||
        !doc["level"].is<int>() || !setTouchSensitivity(doc["level"].as<int>())) {
        server.send(400, "application/json", "{\"success\":false,\"error\":\"level must be 0-7\"}");
        return;
    }
    handleTouchStatus();
}

// ────────────────────────────────────────────
// GET /playback/status
// → Combined runtime diagnostics for playback, microphone, queues, and memory
// ────────────────────────────────────────────
static void handlePlaybackStatus() {
    PlaybackStatus playback = getPlaybackStatus();
    PcmStreamStatus stream = getPcmStreamStatus();
    ServoStatus servo = getServoStatus();
    AudioGateStatus audio = getAudioGateStatus();
    MicRuntimeStatus mic = getMicRuntimeStatus();

    JsonDocument doc;
    bool streamActive = stream.active || stream.playing;
    bool udpActive = stream.udpActive || stream.udpPlaying;
    doc["playing"] = playback.playing || streamActive || udpActive;
    doc["kind"] = udpActive ? "udp_pcm" : (streamActive ? "pcm_stream" : (playback.pcm ? "pcm" : (playback.playing ? "wav" : "idle")));
    doc["pcm_session"] = playback.pcmSession;
    doc["pcm_final_segment"] = playback.pcmFinalSegment;
    doc["pcm_stream_enabled"] = stream.enabled;
    doc["pcm_stream_port"] = stream.port;
    doc["pcm_stream_active"] = stream.active;
    doc["pcm_stream_playing"] = stream.playing;
    doc["pcm_stream_client_connected"] = stream.clientConnected;
    doc["pcm_stream_session"] = stream.session;
    doc["pcm_stream_buffered_bytes"] = stream.bufferedBytes;
    doc["pcm_stream_total_bytes"] = stream.totalBytes;
    doc["pcm_stream_underruns"] = stream.underruns;
    doc["udp_audio_enabled"] = stream.udpEnabled;
    doc["udp_audio_active"] = stream.udpActive;
    doc["udp_audio_playing"] = stream.udpPlaying;
    doc["udp_audio_session"] = stream.udpSession;
    doc["udp_audio_port"] = stream.udpPort;
    doc["udp_audio_token"] = stream.udpToken;
    doc["udp_audio_buffered_frames"] = stream.udpBufferedFrames;
    doc["jitter_ms"] = (unsigned)(stream.udpBufferedFrames * 10);
    doc["udp_audio_buffered_bytes"] = stream.udpBufferedBytes;
    doc["frames_received"] = stream.udpFramesReceived;
    doc["frames_lost"] = stream.udpFramesLost;
    doc["frames_late"] = stream.udpFramesLate;
    doc["underruns"] = stream.udpUnderruns;
    doc["first_audio_ms"] = stream.udpFirstAudioMs;
    doc["udp_last_end_reason"] = stream.udpLastEndReason;
    doc["udp_last_frames_received"] = stream.udpLastFramesReceived;
    doc["udp_last_frames_lost"] = stream.udpLastFramesLost;
    doc["udp_last_frames_late"] = stream.udpLastFramesLate;
    doc["udp_last_underruns"] = stream.udpLastUnderruns;
    doc["udp_last_first_audio_ms"] = stream.udpLastFirstAudioMs;
    doc["current_bytes"] = playback.currentBytes;
    doc["queued_pcm_bytes"] = playback.queuedPcmBytes;
    doc["queued_pcm_segments"] = playback.queuedPcmSegments;
    doc["audio_queue_depth"] = playback.audioQueueDepth;
    doc["download_queue_depth"] = playback.downloadQueueDepth;
    doc["download_in_flight"] = playback.downloadInFlight;
    doc["download_age_ms"] = playback.downloadAgeMs;
    doc["download_watchdog_ms"] = playback.downloadWatchdogMs;
    doc["started_ms"] = playback.startedMs;
    doc["deadline_ms"] = playback.deadlineMs;
    doc["mic_state"] = getMicStateName();
    doc["booth_mode"] = isBoothMode();
    doc["sleep_mode"] = isSleepMode();  // the PC autopilot waits while asleep
    doc["booth_mode_persisted"] = isBoothModePersisted();
    doc["mic_enabled"] = mic.enabled;
    doc["mic_running"] = mic.running;
    doc["mic_last_rms"] = mic.lastRms;
    doc["mic_recent_peak_rms"] = mic.recentPeakRms;
    doc["mic_last_frame_ms"] = mic.lastFrameMs;
    doc["mic_frame_count"] = mic.frameCount;
    doc["mic_record_failure_count"] = mic.recordFailureCount;
    doc["mic_trigger_count"] = mic.triggerCount;
    doc["mic_touch_trigger_count"] = mic.touchTriggerCount;
    doc["mic_recording_source"] = mic.recordingSource;
    doc["mic_stored_recording_count"] = mic.storedRecordingCount;
    doc["mic_resume_requested"] = playback.micResumeRequested;
    doc["servo_ready"] = servo.ready;
    doc["gesture_active"] = servo.gestureActive;
    doc["gesture"] = servo.gestureName;
    doc["free_heap"] = ESP.getFreeHeap();
    doc["free_psram"] = ESP.getFreePsram();
    doc["audio_gate_initialized"] = audio.initialized;
    doc["audio_gate_locked"] = audio.locked;
    doc["audio_gate_owner"] = audio.owner;
    doc["audio_gate_lock_count"] = audio.lockCount;
    doc["audio_gate_failed_acquire_count"] = audio.failedAcquireCount;
    doc["stack_watermark"] = audio.stackWatermark;

    String body;
    serializeJson(doc, body);
    server.send(200, "application/json", body);
}

// GET /audio/log
// → Diary of the last plays (volumes and speaker amp registers), newest last.
// HTTP only: a full diary (~13 KB) is over the outbound channel's 8 KB text limit.
static void handleAudioLog() {
    String body;
    if (!writeAudioLogJson(body)) {
        server.send(503, "application/json", "{\"success\":false,\"error\":\"out of memory\"}");
        return;
    }
    server.send(200, "application/json", body);
}

// Speaker crackle experiment (audio_test.h). Local network only.
// POST /audio/test?n=12 (1-20) → a series of boot chimes, one about every 4 s:
//   odd ones right after the microphone, even ones without it. 409 if it
//   cannot run now. GET /audio/test → {"active","step","n","case","phase","result"}
static bool radioIsOn();  // defined below, with /radio/state

static void handleAudioTest() {
    String body;
    writeAudioTestJson(body);
    server.send(200, "application/json", body);
}

static void handleAudioTestStart() {
    long count = AUDIO_TEST_DEFAULT_COUNT;
    if (server.hasArg("n")) {
        count = server.arg("n").toInt();
        if (count < 1 || count > AUDIO_TEST_MAX_COUNT) {
            server.send(400, "application/json", "{\"success\":false,\"error\":\"n: 1-20\"}");
            return;
        }
    }
    const char* error = radioIsOn() ? "radio playing" : startAudioTest((int)count);
    if (error) {
        server.send(409, "application/json", String("{\"success\":false,\"error\":\"") + error + "\"}");
        return;
    }
    handleAudioTest();
}

static bool validateAudioSessionBody() {
    if (!server.hasArg("plain") || server.arg("plain").length() == 0) {
        return true;
    }
    JsonDocument req;
    if (deserializeJson(req, server.arg("plain")) != DeserializationError::Ok) {
        server.send(400, "application/json", "{\"success\":false,\"error\":\"json parse error\"}");
        return false;
    }
    const char* codec = req["codec"] | "pcm_s16le";
    int sampleRate = req["sample_rate"] | 24000;
    int channels = req["channels"] | 1;
    int sampleWidth = req["sample_width"] | 2;
    int frameMs = req["frame_ms"] | 10;
    if (strcmp(codec, "pcm_s16le") != 0 || sampleRate != 24000 ||
        channels != 1 || sampleWidth != 2 || frameMs != 10) {
        server.send(400, "application/json", "{\"success\":false,\"error\":\"unsupported audio session format\"}");
        return false;
    }
    return true;
}

static void handleAudioSessionStart() {
    wakeForCommand();
    if (!validateAudioSessionBody()) {
        return;
    }
    UdpPcmSessionResult result = beginUdpPcmSession();
    if (!result.success) {
        String body = "{\"success\":false,\"error\":\"";
        body += result.error;
        body += "\"}";
        server.send(409, "application/json", body);
        return;
    }

    JsonDocument doc;
    doc["success"] = true;
    doc["session"] = result.session;
    doc["transport"] = "udp";
    doc["codec"] = "pcm_s16le";
    doc["sample_rate"] = 24000;
    doc["channels"] = 1;
    doc["sample_width"] = 2;
    doc["frame_ms"] = PCM_UDP_FRAME_MS;
    doc["jitter_ms"] = PCM_UDP_START_FRAMES * PCM_UDP_FRAME_MS;
    doc["start_buffer_ms"] = PCM_UDP_START_FRAMES * PCM_UDP_FRAME_MS;
    doc["udp_port"] = result.port;
    doc["token"] = result.token;
    String body;
    serializeJson(doc, body);
    server.send(200, "application/json", body);
}

static void handleAudioSessionStop() {
    String prefix = "/audio/session/";
    String uri = server.uri();
    String sessionId = uri.startsWith(prefix) ? uri.substring(prefix.length()) : "";
    if (!stopUdpPcmSession(sessionId)) {
        server.send(404, "application/json", "{\"success\":false,\"error\":\"session not active\"}");
        return;
    }
    server.send(200, "application/json", "{\"success\":true}");
}

// ────────────────────────────────────────────
// POST /face
// body: {"face": "calm"|"thinking"|"happy"|...} (names in face_names.cpp)
//       and/or {"style": "official"|"owl"|"cat"|"otter"|"squirrel"} (saved)
// → Switch face expression and/or the set of faces
// ────────────────────────────────────────────
static void handleFace() {
    if (!server.hasArg("plain")) {
        // GET: return current face
        String body = "{\"face\":\"";
        body += getCurrentFaceName();
        body += "\",\"style\":\"";
        body += getFaceStyleName();
        body += "\"}";
        server.send(200, "application/json", body);
        return;
    }

    JsonDocument doc;
    if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
        server.send(400, "application/json", "{\"success\":false,\"error\":\"json parse error\"}");
        return;
    }

    const char* face = doc["face"] | "";
    const char* style = doc["style"] | "";
    WhaleFace wf = WHALE_CALM;
    const bool isOwl = strcmp(style, "owl") == 0, isCat = strcmp(style, "cat") == 0,
               isOtter = strcmp(style, "otter") == 0,
               isSquirrel = strcmp(style, "squirrel") == 0;
    if (style[0] && !isOwl && !isCat && !isOtter && !isSquirrel && strcmp(style, "official") != 0) {
        server.send(400, "application/json", "{\"success\":false,\"error\":\"style must be official, owl, cat, otter or squirrel\"}");
        return;
    }
    const bool onlyStyle = style[0] && !face[0];

    if (!onlyStyle && !whaleFaceFromName(face, &wf)) {
        server.send(400, "application/json", "{\"success\":false,\"error\":\"face must be calm/thinking/happy/sleepy/shy/smug/pouty/sad/dizzy or an owl face (see face_names.cpp)\"}");
        return;
    }

    wakeForCommand();
    if (style[0]) setFaceStyle(isSquirrel ? FACE_STYLE_SQUIRREL : isOtter ? FACE_STYLE_OTTER : isCat ? FACE_STYLE_CAT : isOwl ? FACE_STYLE_OWL : FACE_STYLE_OFFICIAL);
    if (!onlyStyle) setWhaleFace(wf);
    Serial.printf("[HTTP] POST /face -> %s %s\n", face, style);
    server.send(200, "application/json", "{\"success\":true}");
}

#if STACKCHAN_SR_ENABLED
// Voice build: ESP-SR leaves ~20 KB of internal RAM and cannot be stopped
// (sr_stop() crashes in MultiNet). Single photos (PSRAM DMA mode,
// camera_service.cpp) and SD music (PSRAM decode buffers, music_player.cpp)
// work; camera sessions stay off: they would hold ~7 KB of internal RAM for
// up to 15 s while Wi-Fi streams frames.
static bool rejectInVoiceBuild(const char* what) {
    String body = String("{\"success\":false,\"error\":\"") + what +
                  " is not available in the voice firmware (not enough internal RAM with ESP-SR); use the normal firmware\"}";
    server.send(503, "application/json", body);
    return true;
}
#define VOICE_BUILD_REJECT(what) do { rejectInVoiceBuild(what); return; } while (0)
#else
#define VOICE_BUILD_REJECT(what) do { } while (0)
#endif

// ────────────────────────────────────────────
// GET /snapshot
// → Capture JPEG from camera and return it. light=1: adjust the exposure to the
//   light first (up to ~4 s more; what it did is in GET /camera/tune "light").
// ────────────────────────────────────────────
static void handleSnapshot() {
    noteActivity(3000);
    const bool sessionRequired = server.hasArg("session") && server.arg("session") == "1";
    if (sessionRequired && !isCameraSessionActive()) {
        server.send(409, "application/json",
                    "{\"success\":false,\"error\":\"camera session is not active\"}");
        return;
    }

    uint8_t* jpgBuf = nullptr;
    size_t jpgLen = 0;

    const bool fitLight = server.hasArg("light") && server.arg("light") == "1";
    if (!captureJpeg(&jpgBuf, &jpgLen, 80, fitLight)) {
        server.send(500, "application/json", "{\"success\":false,\"error\":\"capture failed\"}");
        return;
    }

    const bool preview = !server.hasArg("preview") || server.arg("preview") != "0";
    if (preview && !showCameraPreview(jpgBuf, jpgLen)) {
        Serial.println("[HTTP] Camera preview unavailable; returning JPEG normally");
    }

    server.send_P(200, "image/jpeg", (const char*)jpgBuf, jpgLen);
    Serial.printf("[HTTP] GET /snapshot -> %u bytes JPEG\n", (unsigned)jpgLen);

    // Shutter sound only for real photos: after the JPEG is sent, and never for
    // the warm-up frame (preview=0) or silent CV bursts (session=1), so the
    // click playback cannot block the next capture.
    if (preview && !sessionRequired) {
        // Same rule for the SD copy: only real photos replace /fotos/ultima.jpg.
        const bool saved = sdSaveLastPhoto(jpgBuf, jpgLen);
        Serial.printf("[SD] /fotos/ultima.jpg %s\n", saved ? "saved" : "not saved");
        playCameraClick();
    }
    free(jpgBuf);
}

// GET /status/last-photo.jpg: the last JPEG the camera took (404 if none).
static void handleLastPhoto() {
    size_t len = 0;
    const uint8_t* jpg = lastPhoto(&len, nullptr, nullptr);
    if (!jpg) {
        server.send(404, "application/json", "{\"success\":false,\"error\":\"no photo since boot\"}");
        return;
    }
    // The page asks for ?seq=N, so a cached copy is always the right photo.
    httpServer.sendHeader("Cache-Control", "max-age=86400");
    server.send_P(200, "image/jpeg", (const char*)jpg, len);
}

// POST /camera/session {"idle_timeout_ms": 5000}
// DELETE /camera/session
// Keep the GC0308 initialized for a bounded burst of host-side CV frames.
static void handleCameraSessionStart() {
    VOICE_BUILD_REJECT("camera session");
    noteActivity(0);
    uint32_t idleTimeoutMs = 5000;
    if (server.hasArg("plain") && !server.arg("plain").isEmpty()) {
        JsonDocument doc;
        if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
            server.send(400, "application/json",
                        "{\"success\":false,\"error\":\"json parse error\"}");
            return;
        }
        idleTimeoutMs = doc["idle_timeout_ms"] | idleTimeoutMs;
    }

    if (!startCameraSession(idleTimeoutMs)) {
        server.send(503, "application/json",
                    "{\"success\":false,\"error\":\"camera session start failed\"}");
        return;
    }

    JsonDocument response;
    response["success"] = true;
    response["active"] = true;
    response["idle_timeout_ms"] = cameraSessionIdleTimeoutMs();
    String body;
    serializeJson(response, body);
    server.send(200, "application/json", body);
}

static void handleCameraSessionStop() {
    const bool restored = stopCameraSession();
    server.send(restored ? 200 : 500, "application/json",
                restored
                    ? "{\"success\":true,\"active\":false}"
                    : "{\"success\":false,\"error\":\"touch restore failed\"}");
}

static void handleCameraSessionStatus() {
    JsonDocument response;
    response["success"] = true;
    response["active"] = isCameraSessionActive();
    response["idle_timeout_ms"] = cameraSessionIdleTimeoutMs();
    String body;
    serializeJson(response, body);
    server.send(200, "application/json", body);
}

// ────────────────────────────────────────────
// Camera tuning (tanda 3): GET /camera/tune, POST /camera/tune
//   {"contrast": -2..2, "exposure": -2..2}  (saved; 0 = sensor default)
// ────────────────────────────────────────────
static void handleCameraTune() {
    int contrast = 0, exposure = 0;
    getCameraTune(&contrast, &exposure);
    if (server.hasArg("plain") && !server.arg("plain").isEmpty()) {
        JsonDocument doc;
        if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
            server.send(400, "application/json", "{\"success\":false,\"error\":\"json parse error\"}");
            return;
        }
        bool changed = false;
        for (const char* key : {"contrast", "exposure"}) {
            if (doc[key].isNull()) continue;
            if (!doc[key].is<int>()) {
                server.send(400, "application/json",
                            "{\"success\":false,\"error\":\"contrast and exposure must be whole numbers\"}");
                return;
            }
            (strcmp(key, "contrast") == 0 ? contrast : exposure) = doc[key].as<int>();
            changed = true;
        }
        if (changed && !setCameraTune(contrast, exposure)) {
            server.send(400, "application/json",
                        "{\"success\":false,\"error\":\"contrast and exposure go from -2 to 2\"}");
            return;
        }
    }
    String body = String("{\"success\":true,\"contrast\":") + contrast + ",\"exposure\":" + exposure;
    const CameraLightResult light = lastCameraLight();
    if (light.frames) {
        body += String(",\"light\":{\"before\":") + light.meanBefore + ",\"after\":" + light.meanAfter +
                ",\"longer\":" + light.longer + ",\"dimmer\":" + light.dimmer +
                ",\"frames\":" + light.frames + ",\"ms\":" + light.ms + "}";
    }
    body += "}";
    server.send(200, "application/json", body);
}

// ────────────────────────────────────────────
// Web radio buttons (18-dic). The radio runs on the PC, which polls the robot:
//   POST /radio/cmd {"action":"play|stop|next|prev|vol_up|vol_down","station":"rockfm"}
//        or {"action":"volume","volume":5-100} (slider in /status, 19-dic)
//        keeps only the LAST order (a new one replaces it)
//   GET  /radio/cmd?take=1 → the order and clears it ({} if none; orders older
//        than 10 s are dropped). Loop task only, so take is atomic.
//   Dances use the same queue (23-dic): {"action":"dance","station":"vals"}; the
//        PC (dances.py, duo.py) knows the names, "parar" stops the dance.
//   POST /radio/state {...} → kept and shown in /status.json "radio" (+ age_s)
// ────────────────────────────────────────────
void setRadioState(const char* json);  // status_service.cpp
static char s_radioCmdAction[12] = "";
static char s_radioCmdStation[32] = "";
static char s_radioCmdUrl[304] = "";   // play / add: a stream typed by hand
static char s_radioCmdName[64] = "";   // add: name to show in the list
static int s_radioCmdVolume = -1;     // volume: 5-100
static uint32_t s_radioCmdMs = 0;
static constexpr uint32_t RADIO_CMD_MAX_AGE_MS = 10000;

static void handleRadioCmd() {
    if (server.hasArg("plain")) {  // POST (GET never has a body; also works over the relay)
        JsonDocument doc;
        if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
            server.send(400, "application/json", "{\"success\":false,\"error\":\"json parse error\"}");
            return;
        }
        const char* action = doc["action"] | "";
        static const char* const kActions[] = {"play", "stop", "next", "prev", "vol_up", "vol_down", "add", "remove", "volume", "dance"};
        bool ok = false;
        for (const char* a : kActions) ok = ok || strcmp(action, a) == 0;
        const char* station = doc["station"] | "";
        bool stationOk = strlen(station) < sizeof(s_radioCmdStation);
        for (const char* c = station; stationOk && *c; ++c) {
            stationOk = isalnum((unsigned char)*c) || *c == '_' || *c == '-';
        }
        // url: http(s)://..., at most 300 bytes, no spaces, quotes, < > or backslash.
        const char* url = doc["url"] | "";
        bool urlOk = strlen(url) <= 300 && (*url == 0 || strlen(url) > 8) &&
                     (*url == 0 || strncmp(url, "http://", 7) == 0 || strncmp(url, "https://", 8) == 0);
        for (const char* c = url; urlOk && *c; ++c) {
            urlOk = (unsigned char)*c > 0x20 && *c != 0x7f && *c != '"' && *c != '\\' && *c != '<' && *c != '>';
        }
        // name: any text without control characters, under 64 bytes.
        const char* name = doc["name"] | "";
        bool nameOk = strlen(name) < sizeof(s_radioCmdName);
        for (const char* c = name; nameOk && *c; ++c) nameOk = (unsigned char)*c >= 0x20 && *c != 0x7f;
        const bool isPlay = strcmp(action, "play") == 0;
        const bool isAdd = strcmp(action, "add") == 0;
        const bool isRemove = strcmp(action, "remove") == 0;
        if (ok && isAdd && (!*url || !*name)) ok = false;       // add needs both
        if (ok && isRemove && !*station) ok = false;            // remove needs the key
        const bool isDance = strcmp(action, "dance") == 0;
        if (ok && isDance && !*station) ok = false;             // dance needs its name
        const bool isVolume = strcmp(action, "volume") == 0;
        const int volume = doc["volume"].is<int>() ? doc["volume"].as<int>() : -1;
        if (ok && isVolume && (volume < 5 || volume > 100)) ok = false;  // volume needs 5-100
        if (!ok || !stationOk || !urlOk || !nameOk) {
            server.send(400, "application/json", "{\"success\":false,\"error\":\"bad action, station, url or name\"}");
            return;
        }
        strlcpy(s_radioCmdAction, action, sizeof(s_radioCmdAction));
        strlcpy(s_radioCmdStation, (isPlay || isRemove || isDance) ? station : "", sizeof(s_radioCmdStation));
        strlcpy(s_radioCmdUrl, (isPlay || isAdd) ? url : "", sizeof(s_radioCmdUrl));
        strlcpy(s_radioCmdName, (isPlay || isAdd) ? name : "", sizeof(s_radioCmdName));
        s_radioCmdVolume = isVolume ? volume : -1;
        s_radioCmdMs = millis();
        if (s_radioCmdMs == 0) s_radioCmdMs = 1;
        server.send(200, "application/json", "{\"success\":true}");
        return;
    }
    const uint32_t now = millis();
    if (s_radioCmdMs && now - s_radioCmdMs > RADIO_CMD_MAX_AGE_MS) s_radioCmdMs = 0;  // too old
    if (!s_radioCmdMs) {
        server.send(200, "application/json", "{}");
        return;
    }
    JsonDocument out;
    out["action"] = s_radioCmdAction;
    out["station"] = s_radioCmdStation;
    if (s_radioCmdUrl[0]) out["url"] = s_radioCmdUrl;
    if (s_radioCmdName[0]) out["name"] = s_radioCmdName;
    if (s_radioCmdVolume >= 0) out["volume"] = s_radioCmdVolume;
    out["age_ms"] = now - s_radioCmdMs;
    if (server.arg("take") == "1") s_radioCmdMs = 0;
    String body;
    serializeJson(out, body);
    server.send(200, "application/json", body);
}

static uint32_t s_radioOnMs = 0;  // last time the PC said the radio is on; 0: off

static bool radioIsOn() {  // the PC repeats its state every ~4 s
    return s_radioOnMs != 0 && millis() - s_radioOnMs <= 15000;
}

static void handleRadioState() {
    JsonDocument doc;
    if (!server.hasArg("plain") || server.arg("plain").length() > 2000 ||
        deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok || !doc.is<JsonObject>()) {
        server.send(400, "application/json", "{\"success\":false,\"error\":\"give a JSON object under 2000 bytes\"}");
        return;
    }
    String compact;
    serializeJson(doc, compact);
    setRadioState(compact.c_str());
    s_radioOnMs = (doc["on"] | false) ? (millis() | 1) : 0;
    server.send(200, "application/json", "{\"success\":true}");
}

// ────────────────────────────────────────────
// POST /heard {"why_not":"","items":[...]}
// → The last things the microphones heard, as the PC understood them
//   (mcp_server/heard_log.py). Kept and shown in /status.json "heard".
// ────────────────────────────────────────────
void setHeardState(const char* json);  // status_service.cpp

static void handleHeard() {
    JsonDocument doc;
    if (!server.hasArg("plain") || server.arg("plain").length() > 4000 ||
        deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok || !doc["items"].is<JsonArray>()) {
        server.send(400, "application/json", "{\"success\":false,\"error\":\"give {items:[...]} under 4000 bytes\"}");
        return;
    }
    String compact;
    serializeJson(doc, compact);
    for (size_t i = 0; i < compact.length(); ++i) {  // ArduinoJson leaves some unescaped
        if ((uint8_t)compact[i] < 0x20) compact.setCharAt(i, ' ');
    }
    setHeardState(compact.c_str());
    server.send(200, "application/json", "{\"success\":true}");
}

// GET /env/debug — QMP6988校准字节+原始ADC快照，电脑端验算补偿公式用
static void handleEnvDebug() {
    // 先触发一次读取，保证rawP/rawT快照是新鲜的
    float t, h, pr;
    readEnv(t, h, pr);
    server.send(200, "application/json", envDebugJson());
}

// ────────────────────────────────────────────
// GET /env
// → Temperature, humidity, and barometric pressure from onboard sensors
// ────────────────────────────────────────────
static void handleEnvDht() {
    float temperature = NAN, humidity = NAN;
    if (!readDht(temperature, humidity)) {
        server.send(200, "application/json",
                    "{\"success\":false,\"error\":\"AM2302 read failed (check wiring and power)\"}");
        return;
    }
    JsonDocument doc;
    doc["success"]     = true;
    doc["temperature"] = roundf(temperature * 10.0f) / 10.0f;
    doc["humidity"]    = roundf(humidity * 10.0f) / 10.0f;
    doc["pressure"]    = nullptr;
    doc["am2302_pin"]  = dhtPin();
    JsonObject sensors = doc["sensors"].to<JsonObject>();
    sensors["am2302"]  = true;
    String body;
    serializeJson(doc, body);
    Serial.printf("[HTTP] GET /env (AM2302) -> t=%.1f h=%.1f\n", temperature, humidity);
    server.send(200, "application/json", body);
}

// ────────────────────────────────────────────
// POST /led
// body: {"r":0-255,"g":0-255,"b":0-255,"index":-1 (all) or 0-11}
//   or {"rainbow":true} (still rainbow)
//   or {"effect":"breathe|wave|rainbow|random|none", optional "r","g","b",
//       "period_ms" (speed), "duration_ms" (0 = until another /led)}.
//       Spanish names work too: respirar/parpadeo, ola, arcoiris, aleatorio.
// ────────────────────────────────────────────
static const char* ledEffectName(String e) {
    e.toLowerCase();
    e.trim();
    if (e == "breathe" || e == "respirar" || e == "respira" || e == "parpadeo" || e == "pulse") return "breathe";
    if (e == "wave" || e == "ola" || e == "chase") return "wave";
    if (e == "rainbow" || e == "arcoiris" || e == "arco iris" || e == "arcoíris") return "rainbow";
    if (e == "random" || e == "aleatorio" || e == "fiesta") return "random";
    if (e == "none" || e == "off" || e == "stop" || e == "parar" || e == "ninguno") return "none";
    return nullptr;
}

static void handleLed() {
    JsonDocument doc;
    if (!server.hasArg("plain") ||
        deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
        server.send(400, "application/json", "{\"success\":false,\"error\":\"json parse error\"}");
        return;
    }
    // {"own":{"r":..,"g":..,"b":..}}: this robot's own colour (sent by the PC).
    // Only stored: what the LEDs show now does not change and nobody wakes up.
    if (doc["own"].is<JsonObject>()) {
        JsonObject o = doc["own"].as<JsonObject>();
        const int orr = constrain((int)(o["r"] | 0), 0, 255);
        const int og = constrain((int)(o["g"] | 0), 0, 255);
        const int ob = constrain((int)(o["b"] | 0), 0, 255);
        setLedOwnColour((uint8_t)orr, (uint8_t)og, (uint8_t)ob);
        if (o["name"].is<const char*>()) setRobotName(o["name"].as<const char*>());  // David / Leti
        char hex[8];
        snprintf(hex, sizeof(hex), "#%02x%02x%02x", orr, og, ob);
        server.send(200, "application/json", String("{\"success\":true,\"own\":\"") + hex + "\"}");
        return;
    }
    wakeForCommand();
    noteActivity(0);
    if (doc["effect"].is<const char*>()) {
        const char* name = ledEffectName(String(doc["effect"].as<const char*>()));
        if (!name) {
            server.send(400, "application/json",
                        "{\"success\":false,\"error\":\"effect must be breathe, wave, rainbow, random or none\"}");
            return;
        }
        const bool hasColour = doc["r"].is<int>() || doc["g"].is<int>() || doc["b"].is<int>();
        const int er = constrain((int)(doc["r"] | 0), 0, 255);
        const int eg = constrain((int)(doc["g"] | 0), 0, 255);
        const int eb = constrain((int)(doc["b"] | 0), 0, 255);
        const long period = doc["period_ms"] | 0L;
        const long duration = doc["duration_ms"] | 0L;
        const char* eerr = "";
        if (!setLedAnimation(name, hasColour, (uint8_t)er, (uint8_t)eg, (uint8_t)eb,
                             period > 0 ? (uint32_t)period : 0, duration > 0 ? (uint32_t)duration : 0, &eerr)) {
            server.send(409, "application/json", String("{\"success\":false,\"error\":\"") + eerr + "\"}");
            return;
        }
        Serial.printf("[HTTP] POST /led -> effect %s period=%ld dur=%ld\n", name, period, duration);
        server.send(200, "application/json", String("{\"success\":true,\"effect\":\"") + name + "\"}");
        return;
    }
    if (doc["rainbow"] | false) {
        const char* rerr = "";
        if (!setLedRainbow(&rerr)) {
            server.send(409, "application/json", String("{\"success\":false,\"error\":\"") + rerr + "\"}");
            return;
        }
        Serial.println("[HTTP] POST /led -> rainbow");
        server.send(200, "application/json", "{\"success\":true}");
        return;
    }
    int r = constrain((int)(doc["r"] | 0), 0, 255);
    int g = constrain((int)(doc["g"] | 0), 0, 255);
    int b = constrain((int)(doc["b"] | 0), 0, 255);
    int index = doc["index"] | -1;
    const char* error = "";
    if (index < -1 || index > 11) {
        server.send(400, "application/json", "{\"success\":false,\"error\":\"index must be -1 (all) or 0-11\"}");
        return;
    }
    if (!setLedColor(index, (uint8_t)r, (uint8_t)g, (uint8_t)b, &error)) {
        server.send(409, "application/json",
                    String("{\"success\":false,\"error\":\"") + error + "\"}");
        return;
    }
    Serial.printf("[HTTP] POST /led -> idx=%d rgb=%d,%d,%d\n", index, r, g, b);
    server.send(200, "application/json", "{\"success\":true}");
}

// ────────────────────────────────────────────
// POST /ir/beacon {"id":1-255,"duration_ms":3000,"interval_ms":500}
//   (interval_ms = gap after each ~108 ms frame, clamped to 500-2000)
// → send NEC beacon frames from the IR LED on the back of the head
//   (duration_ms 0 stops). GET /ir/status → frames received per beacon id.
// ────────────────────────────────────────────
static void handleIrBeacon() {
    noteActivity(0);
    JsonDocument doc;
    if (!server.hasArg("plain") ||
        deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok ||
        !doc.is<JsonObject>()) {
        server.send(400, "application/json", "{\"success\":false,\"error\":\"json parse error\"}");
        return;
    }
    if ((!doc["id"].isNull() && !doc["id"].is<int>()) ||
        (!doc["duration_ms"].isNull() && !doc["duration_ms"].is<long>()) ||
        (!doc["interval_ms"].isNull() && !doc["interval_ms"].is<long>())) {
        server.send(400, "application/json", "{\"success\":false,\"error\":\"id, duration_ms and interval_ms must be integers\"}");
        return;
    }
    if (!isIrReady()) {
        server.send(503, "application/json", "{\"success\":false,\"error\":\"ir not ready\"}");
        return;
    }
    const int id = doc["id"] | 1;
    const long durationMs = doc["duration_ms"] | 3000L;
    const long intervalMs = doc["interval_ms"] | 500L;  // firmware clamps to >= 500
    if (id < 1 || id > 255 || durationMs < 0 || intervalMs < 0) {
        server.send(400, "application/json",
                    "{\"success\":false,\"error\":\"id must be 1-255, times must be >= 0\"}");
        return;
    }
    irStartBeacon((uint8_t)id, (uint32_t)durationMs, (uint32_t)intervalMs);
    Serial.printf("[HTTP] POST /ir/beacon -> id=%d %ld ms every %ld ms\n", id, durationMs, intervalMs);
    server.send(200, "application/json", "{\"success\":true}");
}

static void handleIrStatus() {
    server.send(200, "application/json", irStatusJson());
}

// GET /brightness -> {"display":0-255,"led_pct":0-100}
// POST /brightness {"display":0-255} and/or {"led_pct":0-100}: applied now
// and saved in NVS (kept after a reboot).
// Since 17-dic also {"auto": true|false} (auto-dim with the light sensor,
// saved) and the read-only "applied" (backlight shown now), "ambient" (raw
// light) and "night" (night mode now).
static void sendBrightness() {
    String body = "{\"success\":true,\"display\":";
    body += getDisplayBrightness();
    body += ",\"led_pct\":";
    body += getLedBrightnessPct();
    body += ",\"auto\":";
    body += isAutoDimEnabled() ? "true" : "false";
    body += ",\"light_sensor\":";
    body += isLightSensorReady() ? "true" : "false";
    body += ",\"ambient\":";
    body += getAmbientLight();
    body += ",\"applied\":";
    body += getAppliedBacklight();
    body += ",\"night\":";
    body += isNightMode() ? "true" : "false";
    body += "}";
    server.send(200, "application/json", body);
}

// ────────────────────────────────────────────
// GET /sleep            → {"sleep": bool}
// POST /sleep {"sleep": true|false}
// → sleep mode: screen and LEDs off, head glides home, no idle moves or
//   motion reactions. Waking brings back the brightness, LEDs and face.
//   A touch on the head or any action command also wakes it.
// ────────────────────────────────────────────
static void handleSleep() {
    if (server.hasArg("plain")) {
        JsonDocument doc;
        if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok || !doc["sleep"].is<bool>()) {
            server.send(400, "application/json", "{\"success\":false,\"error\":\"give {\\\"sleep\\\": true|false}\"}");
            return;
        }
        if (doc["sleep"].as<bool>()) {
            enterSleepMode();
        } else {
            exitSleepMode("POST /sleep");
            noteActivity(0);
        }
        Serial.printf("[HTTP] POST /sleep -> %s\n", isSleepMode() ? "asleep" : "awake");
    }
    server.send(200, "application/json",
                String("{\"success\":true,\"sleep\":") + (isSleepMode() ? "true" : "false") + "}");
}

static void handleBrightness() {
    if (!server.hasArg("plain")) {
        sendBrightness();
        return;
    }
    JsonDocument doc;
    if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
        server.send(400, "application/json", "{\"success\":false,\"error\":\"json parse error\"}");
        return;
    }
    const bool hasDisplay = doc["display"].is<int>();
    const bool hasLed = doc["led_pct"].is<int>();
    const bool hasAuto = doc["auto"].is<bool>();
    if (!hasDisplay && !hasLed && !hasAuto) {
        server.send(400, "application/json",
                    "{\"success\":false,\"error\":\"give display (0-255), led_pct (0-100) and/or auto (true/false)\"}");
        return;
    }
    const int display = hasDisplay ? doc["display"].as<int>() : 0;
    const int led = hasLed ? doc["led_pct"].as<int>() : 0;
    if ((hasDisplay && (display < 0 || display > 255)) || (hasLed && (led < 0 || led > 100))) {
        server.send(400, "application/json",
                    "{\"success\":false,\"error\":\"display must be 0-255, led_pct 0-100\"}");
        return;
    }
    if (hasDisplay) setDisplayBrightness((uint8_t)display);
    if (hasLed) setLedBrightness((uint8_t)led);
    if (hasAuto) setAutoDim(doc["auto"].as<bool>());
    Serial.printf("[HTTP] POST /brightness -> display=%u led=%u%%\n",
                  getDisplayBrightness(), getLedBrightnessPct());
    sendBrightness();
}

// ────────────────────────────────────────────
// Screen messages and subtitles (17-dic)
// POST /message {"text":"...","title":"Aviso","seconds":5} → card over the
//   face (1-60 s). Wakes the robot from sleep mode.
// GET/POST /subtitles {"enabled":bool} → subtitles on/off (saved, off by default)
// POST /subtitle {"text":"...","ms":4000} → caption under the face, only if
//   subtitles are on (the PC sends one for each spoken sentence).
// ────────────────────────────────────────────
static int8_t s_subtitlesOn = -1;  // -1: not read from NVS yet

bool subtitlesEnabled() {  // also used by status_service.cpp
    if (s_subtitlesOn < 0) {
        Preferences prefs;
        s_subtitlesOn = 0;
        if (prefs.begin("subs", true)) {
            s_subtitlesOn = prefs.getUChar("on", 0) ? 1 : 0;
            prefs.end();
        }
    }
    return s_subtitlesOn == 1;
}

static void sendJsonError(int code, const char* error);  // defined below
static void handleSlideshow();  // SD photo slideshow, defined near handleHttpServer()
static bool readJsonBody(JsonDocument& req);

static void handleMessage() {
    JsonDocument doc;
    if (!server.hasArg("plain") || deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
        sendJsonError(400, "json parse error");
        return;
    }
    // {"fill":[r,g,b],"seconds":N}: whole screen in one colour (no text).
    if (doc["fill"].is<JsonArrayConst>()) {
        JsonArrayConst c = doc["fill"].as<JsonArrayConst>();
        int fs = doc["seconds"] | 5;
        fs = constrain(fs, 1, 60);
        if (c.size() != 3) {
            sendJsonError(400, "fill must be [r,g,b]");
            return;
        }
        wakeForCommand();
        noteActivity(0);
        const bool ok = showColourScreen((uint8_t)constrain((int)(c[0] | 0), 0, 255),
                                         (uint8_t)constrain((int)(c[1] | 0), 0, 255),
                                         (uint8_t)constrain((int)(c[2] | 0), 0, 255),
                                         (uint32_t)fs * 1000UL);
        if (!ok) {
            sendJsonError(503, "screen busy");
            return;
        }
        server.send(200, "application/json", "{\"success\":true}");
        return;
    }
    const char* text = doc["text"] | "";
    if (!*text) {
        sendJsonError(400, "give text");
        return;
    }
    const char* title = doc["title"] | "Aviso";
    int seconds = doc["seconds"] | 5;
    if (seconds < 1) seconds = 1;
    if (seconds > 60) seconds = 60;
    wakeForCommand();
    noteActivity(0);
    // {"style":"retro"}: black screen and green letters, like the boot greeting.
    const bool retro = strcmp(doc["style"] | "", "retro") == 0;
    const uint32_t shownMs = (uint32_t)seconds * 1000UL;
    const bool shown = retro ? showRetroOverlay(title, text, shownMs) != 0
                             : showTextOverlay(title, text, shownMs);
    Serial.printf("[HTTP] POST /message (%d s) %s\n", seconds, shown ? "shown" : "screen busy");
    if (!shown) {
        sendJsonError(503, "screen busy");
        return;
    }
    server.send(200, "application/json", "{\"success\":true}");
}

static void handleSubtitles() {
    if (server.hasArg("plain")) {
        JsonDocument doc;
        const bool parsed = deserializeJson(doc, server.arg("plain")) == DeserializationError::Ok;
        const bool hasEnabled = parsed && doc["enabled"].is<bool>();
        if (!hasEnabled) {
            sendJsonError(400, "give {\"enabled\": true|false}");
            return;
        }
        {
            s_subtitlesOn = doc["enabled"].as<bool>() ? 1 : 0;
            Preferences prefs;
            if (prefs.begin("subs", false)) {
                prefs.putUChar("on", (uint8_t)s_subtitlesOn);
                prefs.end();
            }
            if (!s_subtitlesOn) showSubtitle("", 0);
        }
    }
    server.send(200, "application/json",
                String("{\"success\":true,\"enabled\":") + (subtitlesEnabled() ? "true" : "false") +
                ",\"size_pct\":" + String(getSubtitleWidthPct()) + "}");  // for the PC to cut the sentences
}

static void handleSubtitle() {
    JsonDocument doc;
    if (!server.hasArg("plain") || deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
        sendJsonError(400, "json parse error");
        return;
    }
    if (!subtitlesEnabled()) {
        server.send(200, "application/json", "{\"success\":true,\"shown\":false}");
        return;
    }
    int ms = doc["ms"] | 4000;
    if (ms < 500) ms = 500;
    if (ms > 60000) ms = 60000;
    showSubtitle(doc["text"] | "", (uint32_t)ms);
    server.send(200, "application/json", "{\"success\":true,\"shown\":true}");
}

// ────────────────────────────────────────────
// Phone notices (30-dic): POST /phone, sent by the Android phone over Wi-Fi
//   text/plain "WhatsApp\nAna" → surprised face (owl style), the lights
//   blinking in the colour of its kind and "WhatsApp: Ana" under the face.
//   "Llamada\nAna" stays longer. The robot makes no sound, so it shows at any
//   hour and asleep too.
//   {"enabled":bool} → notices on/off (saved, on by default); letters: /extras
//   A third line with the message is only for the PC to say it: never shown.
//   {"speak":"no|app|all"} → what the PC says out loud (saved, "all")
// GET /phone: the PC asks every moment whether there is something to say. The
// notice is given for a minute, and not from 23 to 8 or in sleep mode; those sent
// with /phone?said=1 never, because the PC says them itself (Claude's).
// ?after=<id>: the one that came after that, so that several messages in a row
// are all said (the last four are kept). Without it, the newest. Not logged.
// ────────────────────────────────────────────
static constexpr uint32_t PHONE_NOTICE_MS = 12000;
static constexpr uint32_t PHONE_CALL_MS = 20000;
static constexpr uint32_t PHONE_REPEAT_MS = 10000;
static int8_t s_phoneOn = -1;  // -1: not read from NVS yet

bool phoneNoticesEnabled() {  // also used by status_service.cpp
    if (s_phoneOn < 0) {
        Preferences prefs;
        s_phoneOn = 1;
        if (prefs.begin("phone", true)) {
            s_phoneOn = prefs.getUChar("on", 1) ? 1 : 0;
            prefs.end();
        }
    }
    return s_phoneOn == 1;
}

static int8_t s_phoneSpeak = -1;  // phone::Speak; -1: not read from NVS yet

const char* phoneSpeakName() {  // also used by status_service.cpp
    if (s_phoneSpeak < 0) {
        Preferences prefs;
        uint8_t v = phone::SPEAK_ALL;
        if (prefs.begin("phone", true)) {
            v = prefs.getUChar("speak", phone::SPEAK_ALL);
            prefs.end();
        }
        s_phoneSpeak = v <= phone::SPEAK_ALL ? v : phone::SPEAK_ALL;
    }
    return phone::SPEAK_NAMES[s_phoneSpeak];
}

// The last notices, for the PC to say them. The number starts at random, so that
// a restart does not repeat an old one.
static constexpr uint32_t PHONE_SPEAK_MS = 60000;
static constexpr uint8_t PHONE_KEPT = 4;
struct NoticeToSay {
    phone::Notice notice;
    uint32_t ms = 0;
    uint32_t id = 0;
};
static NoticeToSay s_toSay[PHONE_KEPT];
static uint8_t s_toSayNext = 0;  // where the next one goes: the oldest one
static uint32_t s_toSayId = 0;

static bool canStillBeSaid(const NoticeToSay& n) {
    return n.notice.app[0] && millis() - n.ms <= PHONE_SPEAK_MS;
}

// after 0: the newest. An `after` no longer kept (or from before a restart): the
// oldest that can still be said.
static const NoticeToSay* noticeToSay(uint32_t after) {
    const NoticeToSay* found = nullptr;
    for (uint8_t i = 0; i < PHONE_KEPT; ++i) {  // oldest to newest
        const NoticeToSay& n = s_toSay[(s_toSayNext + i) % PHONE_KEPT];
        if (after && n.notice.app[0] && n.id == after) {
            found = nullptr;
        } else if (canStillBeSaid(n) && (!after || !found)) {
            found = &n;
        }
    }
    return found;
}

static void handlePhoneGet() {
    JsonDocument doc;
    doc["success"] = true;
    doc["enabled"] = phoneNoticesEnabled();
    doc["speak"] = phoneSpeakName();
    doc["music"] = isMusicPlaying();
    if (!phoneNoticesEnabled()) {
        for (NoticeToSay& n : s_toSay) n.notice.app[0] = '\0';
    }
    const NoticeToSay* toSay = noticeToSay((uint32_t)strtoul(server.arg("after").c_str(), nullptr, 10));
    if (toSay && s_phoneSpeak != phone::SPEAK_NO && !isQuietHours() && !isSleepMode()) {
        JsonObject n = doc["notice"].to<JsonObject>();
        n["id"] = toSay->id;
        n["age_ms"] = millis() - toSay->ms;
        n["app"] = toSay->notice.app;
        if (s_phoneSpeak == phone::SPEAK_ALL) {
            n["from"] = toSay->notice.from;
            n["text"] = toSay->notice.text;
        }
    }
    String out;
    serializeJson(doc, out);
    server.send(200, "application/json", out);
}

static bool sdJsonRequest();  // defined with the SD files

static void sendPhoneSkipped(const char* reason) {
    server.send(200, "application/json",
                String("{\"success\":true,\"shown\":false,\"reason\":\"") + reason + "\"}");
}

static void handlePhone() {
    const String body = server.arg("plain");
    if (!body.length() || body.length() > 8000) {  // a long message is cut, not refused
        sendJsonError(400, "send lines of text: app, sender and, if you like, the message");
        return;
    }
    if (body[0] == '{') {
        if (!sdJsonRequest()) return;
        JsonDocument doc;
        const bool parsed = deserializeJson(doc, body) == DeserializationError::Ok;
        const bool hasEnabled = parsed && doc["enabled"].is<bool>();
        const char* speak = parsed ? doc["speak"] | "" : "";
        if (!hasEnabled && !speak[0]) {
            sendJsonError(400, "give {\"enabled\": true|false} and/or {\"speak\": name}");
            return;
        }
        const int speakMode = phone::speakFromName(speak);
        if (speak[0] && speakMode < 0) {
            sendJsonError(400, "speak must be no, app or all");
            return;
        }
        if (hasEnabled) {
            s_phoneOn = doc["enabled"].as<bool>() ? 1 : 0;
            Preferences prefs;
            if (prefs.begin("phone", false)) {
                prefs.putUChar("on", (uint8_t)s_phoneOn);
                prefs.end();
            }
            if (!s_phoneOn) {
                showPhoneNotice("", phone::ICON_OTHER, 0);
                startLedNotice(0, 0, 0, 0);
            }
        }
        if (speak[0]) {
            s_phoneSpeak = (int8_t)speakMode;
            Preferences prefs;
            if (prefs.begin("phone", false)) {
                prefs.putUChar("speak", (uint8_t)speakMode);
                prefs.end();
            }
        }
        server.send(200, "application/json", "{\"success\":true}");
        return;
    }
    phone::Notice notice;
    if (!phone::parse(body.c_str(), &notice)) {
        sendJsonError(400, "the first line must be the app");
        return;
    }
    if (!phoneNoticesEnabled()) return sendPhoneSkipped("off");
    if (isFaceOverlayActive()) return sendPhoneSkipped("busy");  // photo, video or message on screen
    // Android updates the same notification several times in a row.
    static phone::Notice last;
    static uint32_t lastMs = 0;
    const uint32_t now = millis();
    const bool call = notice.icon == phone::ICON_CALL;
    if (last.app[0] && now - lastMs < PHONE_REPEAT_MS && strcmp(last.app, notice.app) == 0 &&
        strcmp(last.from, notice.from) == 0 && (call || strcmp(last.text, notice.text) == 0)) {
        return sendPhoneSkipped("repeat");
    }
    last = notice;
    lastMs = now;
    const uint32_t shownMs = call ? PHONE_CALL_MS : PHONE_NOTICE_MS;
    char text[sizeof(notice.app) + sizeof(notice.from) + 2];
    phone::joinNotice(notice, text, sizeof(text));
    if (!server.hasArg("said")) {
        do {
            s_toSayId = s_toSayId ? s_toSayId + 1 : esp_random();
        } while (!s_toSayId);  // 0 is "none"
        NoticeToSay& n = s_toSay[s_toSayNext];
        n.notice = notice;
        n.ms = now;
        n.id = s_toSayId;
        s_toSayNext = (s_toSayNext + 1) % PHONE_KEPT;
    }
    if (!isQuietHours()) noteActivity(0);  // at night the screen stays dim
    if (!isSleepMode()) showFaceMoment(WHALE_SURPRISED, shownMs);  // asleep it sleeps on
    showPhoneNotice(text, notice.icon, shownMs);
    uint8_t c[3] = {0, 80, 255};  // blue until the PC sends the own colour
    if (!phone::lightFor(notice.icon, c)) getLedOwnColour(c);
    startLedNotice(c[0], c[1], c[2], shownMs);
    Serial.println("[HTTP] POST /phone shown");
    server.send(200, "application/json", "{\"success\":true,\"shown\":true}");
}

// ────────────────────────────────────────────
// The pet (30-dic, pet_service.h): GET /pet, POST /pet
//   {"churu":true} gives it a churu, {"wear":"gorro"} dresses it
//   (nada/gorro/bufanda/pajarita/fiesta/corona, each with its level),
//   {"sounds":bool} turns its own sounds on or off (saved)
// ────────────────────────────────────────────
static void handlePet() {
    bool ate = true;
    if (server.hasArg("plain")) {
        if (!sdJsonRequest()) return;
        JsonDocument doc;
        if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
            sendJsonError(400, "json parse error");
            return;
        }
        const char* wear = doc["wear"] | "";
        const bool churu = doc["churu"] | false;
        const bool sounds = doc["sounds"].is<bool>();
        if (!wear[0] && !churu && !sounds) {
            sendJsonError(400, "give {\"churu\":true}, {\"wear\":\"gorro\"} and/or {\"sounds\":true|false}");
            return;
        }
        if (sounds) setPetSounds(doc["sounds"].as<bool>());
        const char* error = nullptr;
        if (wear[0] && !petWear(wear, &error)) {
            sendJsonError(409, error ? error : "cannot wear that");
            return;
        }
        if (wear[0] || churu) {
            wakeForCommand();
            petSeen();
        }
        if (churu) ate = petChuru();
    }
    JsonDocument out;
    out["success"] = true;
    if (!ate) out["reason"] = "full";
    petToJson(out["pet"].to<JsonObject>());
    String body;
    serializeJson(out, body);
    server.send(200, "application/json", body);
}

// ────────────────────────────────────────────
// Claude on the PC (30-dic): POST /claude
//   {"working":true,"seconds":20} → the resting face looks focused; the PC renews it
//   {"working":false,"done":true} → happy for a moment
//   {"seen":true} → somebody used the robots (pet_service: "I missed you")
// It is not a command: it neither wakes the robot nor counts as activity.
// ────────────────────────────────────────────
static void handleClaude() {
    if (!sdJsonRequest()) return;
    JsonDocument doc;
    if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok ||
        (!doc["working"].is<bool>() && !doc["seen"].is<bool>())) {
        sendJsonError(400, "give {\"working\":true|false} and/or {\"seen\":true}");
        return;
    }
    if (doc["seen"] | false) petSeen();
    if (doc["working"].is<bool>()) {
        const uint32_t seconds = constrain(doc["seconds"] | 20, 1, 120);
        setClaudeWorking(doc["working"].as<bool>() ? seconds * 1000UL : 0, doc["done"] | false);
    }
    server.send(200, "application/json", "{\"success\":true}");
}

// ────────────────────────────────────────────
// Morse (1-ene): POST /morse {"text":"Te quiero","code":"- . / ...","dot_ms":120,"r":0,"g":0,"b":255}
//   → the LEDs key the code; the text and the code go under the face unless that
//   is switched off in /status (also without subtitles). Empty code: stop.
//   → {"success":true,"ms":how long it takes,"shown":bool}
// ────────────────────────────────────────────
static int8_t s_morseScreen = -1;  // -1: not read from NVS yet

bool morseOnScreen() {  // also used by status_service.cpp
    if (s_morseScreen < 0) {
        Preferences prefs;
        s_morseScreen = 1;
        if (prefs.begin("morse", true)) {
            s_morseScreen = prefs.getUChar("screen", 1) ? 1 : 0;
            prefs.end();
        }
    }
    return s_morseScreen == 1;
}

static uint32_t s_morseUntilMs = 0;  // its caption is on the screen until then

static void clearMorseCaption() {
    if (s_morseUntilMs && (int32_t)(s_morseUntilMs - millis()) > 0) showSubtitle("", 0);
    s_morseUntilMs = 0;
}

static void setMorseOnScreen(bool on) {
    if (morseOnScreen() == on) return;
    s_morseScreen = on ? 1 : 0;
    Preferences prefs;
    if (prefs.begin("morse", false)) {
        prefs.putUChar("screen", (uint8_t)s_morseScreen);
        prefs.end();
    }
    if (!on) clearMorseCaption();
}

static void handleMorse() {
    JsonDocument doc;
    if (!server.hasArg("plain") || deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
        sendJsonError(400, "json parse error");
        return;
    }
    const char* code = doc["code"] | "";
    if (code[0] && isSleepMode()) {  // not worth waking it up
        sendJsonError(409, "asleep");
        return;
    }
    const uint32_t ms = startLedMorse(code, (uint32_t)constrain((int)(doc["dot_ms"] | 120), 80, 400),
                                      (uint8_t)constrain((int)(doc["r"] | 0), 0, 255),
                                      (uint8_t)constrain((int)(doc["g"] | 0), 0, 255),
                                      (uint8_t)constrain((int)(doc["b"] | 0), 0, 255));
    if (code[0] && !ms) {
        sendJsonError(409, "busy, or the message is too long");
        return;
    }
    const bool shown = ms && morseOnScreen();
    if (ms) noteActivity(0);
    clearMorseCaption();
    if (shown) {
        showSubtitle((String(doc["text"] | "") + "\n" + code).c_str(), ms);
        s_morseUntilMs = millis() + ms;
    }
    server.send(200, "application/json", String("{\"success\":true,\"ms\":") + ms +
                ",\"shown\":" + (shown ? "true" : "false") + "}");
}

// Switches of /status (30-dic): POST /extras {"clock":bool,"beat_lights":bool,"morse":bool}
// and the letters of every text {"text_size":70-150,"font":name} (saved)
static void handleExtras() {
    if (!sdJsonRequest()) return;
    JsonDocument doc;
    const bool parsed = deserializeJson(doc, server.arg("plain")) == DeserializationError::Ok;
    const bool size = doc["text_size"].is<int>();
    const char* font = doc["font"] | "";
    if (!parsed || (!size && !font[0] && !doc["clock"].is<bool>() && !doc["beat_lights"].is<bool>() &&
                    !doc["morse"].is<bool>())) {
        sendJsonError(400, "give {\"clock\":true|false}, {\"beat_lights\":true|false}, {\"morse\":true|false}, {\"text_size\":70-150} and/or {\"font\":name}");
        return;
    }
    if (font[0] && !setTextFont(font)) {
        sendJsonError(400, "font must be normal, redonda, comic, elegante or retro");
        return;
    }
    if (size) setTextSizePct(doc["text_size"].as<int>());
    if (size || font[0]) showSubtitle("Así se verán los textos, ¿qué tal se leen?", 4000);  // to judge it on the robot
    if (doc["clock"].is<bool>()) setFaceClock(doc["clock"].as<bool>());
    if (doc["beat_lights"].is<bool>()) setBeatLightsEnabled(doc["beat_lights"].as<bool>());
    if (doc["morse"].is<bool>()) setMorseOnScreen(doc["morse"].as<bool>());
    server.send(200, "application/json", "{\"success\":true}");
}

// ────────────────────────────────────────────
// Standby behaviour (17-dic): GET /standby, POST /standby
//   {"level":"off|calm|normal|lively","pace":"slow|normal|fast"} (saved)
// ────────────────────────────────────────────
static void handleStandby() {
    if (server.hasArg("plain")) {
        JsonDocument doc;
        if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
            sendJsonError(400, "json parse error");
            return;
        }
        if (!setStandby(doc["level"] | "", doc["pace"] | "")) {
            sendJsonError(400, "level: off/calm/normal/lively, pace: slow/normal/fast");
            return;
        }
    }
    JsonDocument out;
    out["success"] = true;
    out["level"] = getStandbyLevelName();
    out["pace"] = getStandbyPaceName();
    out["night"] = isNightMode();
    String body;
    serializeJson(out, body);
    server.send(200, "application/json", body);
}

// ────────────────────────────────────────────
// Reminders and pomodoro (17-dic, reminder_service)
// GET  /reminders → list, alarm state, clock
// POST /reminders {"text":"...","minutes":N} or {"text":"...","at":"HH:MM"}
// POST /reminders/cancel {"id":N} (0 or no id: all)
// POST /reminders/stop → stop the ringing alarm
// GET  /pomodoro; POST /pomodoro {"work":25,"break":5,"cycles":4} or {"stop":true}
// ────────────────────────────────────────────
static void sendReminders() {
    JsonDocument doc;
    doc["success"] = true;
    remindersToJson(doc.as<JsonObject>());
    String body;
    serializeJson(doc, body);
    server.send(200, "application/json", body);
}

static void handleReminders() {
    if (server.hasArg("plain") && !server.arg("plain").isEmpty()) {
        JsonDocument doc;
        if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
            sendJsonError(400, "json parse error");
            return;
        }
        const char* text = doc["text"] | "";
        const char* error = "give minutes (1-1440) or at (HH:MM)";
        int id = 0;
        if (doc["minutes"].is<int>()) {
            const int m = doc["minutes"].as<int>();
            id = m > 0 ? addReminderIn(text, (uint32_t)m, &error) : 0;
            if (m <= 0) error = "minutes must be 1-1440";
        } else if (doc["at"].is<const char*>()) {
            int h = -1, mi = -1;
            if (sscanf(doc["at"].as<const char*>(), "%d:%d", &h, &mi) == 2) {
                id = addReminderAt(text, h, mi, &error);
            } else {
                error = "at must be HH:MM";
            }
        }
        if (id <= 0) {
            sendJsonError(400, error);
            return;
        }
        // No wake: a sleeping robot stays asleep; the alarm wakes it when due.
    }
    sendReminders();
}

static void handleRemindersCancel() {
    JsonDocument doc;
    if (!readJsonBody(doc) || !doc["id"].is<int>()) {  // never "all" by mistake
        sendJsonError(400, "give {\"id\": N} (0: all)");
        return;
    }
    const int id = doc["id"].as<int>();
    if (!cancelReminder(id) && id != 0) {
        sendJsonError(404, "no reminder with that id");
        return;
    }
    sendReminders();
}

static void handleRemindersStop() {
    const bool was = stopAlarm("POST /reminders/stop");
    server.send(200, "application/json",
                String("{\"success\":true,\"stopped\":") + (was ? "true" : "false") + "}");
}

static void handlePomodoro() {
    if (server.hasArg("plain") && !server.arg("plain").isEmpty()) {
        JsonDocument doc;
        if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
            sendJsonError(400, "json parse error");
            return;
        }
        if (doc["stop"] | false) {
            stopPomodoro();
            stopAlarm("pomodoro stop");
        } else {
            const char* error = "";
            if (!startPomodoro((uint32_t)(doc["work"] | 25), (uint32_t)(doc["break"] | 5),
                               (uint32_t)(doc["cycles"] | 4), &error)) {
                sendJsonError(400, error);
                return;
            }
        }
    }
    JsonDocument out;
    out["success"] = true;
    pomodoroToJson(out.as<JsonObject>());
    String body;
    serializeJson(out, body);
    server.send(200, "application/json", body);
}

#if STACKCHAN_SR_ENABLED
// GET /sr/status (voice-command build only): wake word, last command,
// counters, phrase list.
static void handleSrStatus() {
    JsonDocument doc;
    doc["success"] = true;
    getSrStatus(doc);
    const MusicStatus music = getMusicStatus();
    JsonObject m = doc["music"].to<JsonObject>();
    m["playing"] = music.playing;
    if (music.playing) m["path"] = music.path;
    m["volume"] = music.volume;
    String body;
    serializeJson(doc, body);
    server.send(200, "application/json", body);
}
#endif

// ────────────────────────────────────────────
// microSD card (both firmwares):
// GET  /sd/list?dir=/        → files of one folder
// POST /sd/show              → SD summary on screen for 10 s
// GET  /sd/status            → music player state
// POST /sd/play {"path"}     → .mp3 file, .wav file, or folder ending in "/"
//                              (no path: every .mp3 of / and /music)
// POST /sd/stop | /sd/next   → stop / next song
// POST /sd/volume {"volume":0-255}, {"pct":5-100} or {"step":1|-1}
//              → since 24-dic the ONE volume for voice, radio, music and sounds
// ────────────────────────────────────────────
static void sendJsonError(int code, const char* error) {
    JsonDocument doc;
    doc["success"] = false;
    doc["error"] = error;
    String body;
    serializeJson(doc, body);
    server.send(code, "application/json", body);
}

// Empty body is fine (all fields optional).
static bool readJsonBody(JsonDocument& req) {
    if (!server.hasArg("plain") || server.arg("plain").isEmpty()) return true;
    return deserializeJson(req, server.arg("plain")) == DeserializationError::Ok;
}

static void sendMusicStatus() {
    const MusicStatus st = getMusicStatus();
    JsonDocument doc;
    doc["success"] = true;
    doc["playing"] = st.playing;
    if (st.playing) doc["path"] = st.path;
    doc["playlist_size"] = st.count;
    doc["index"] = st.index;
    doc["volume"] = st.volume;
    String body;
    serializeJson(doc, body);
    server.send(200, "application/json", body);
}

static void handleSdList() {
    noteActivity(0);
    String dir = server.hasArg("dir") ? server.arg("dir") : String("/");
    if (!sdCleanPath(dir)) {
        sendJsonError(400, "invalid path");
        return;
    }
    if (!sdAvailable()) {
        sendJsonError(503, "no SD card");
        return;
    }
    JsonDocument doc;
    JsonArray files = doc["files"].to<JsonArray>();
    bool busy = false;
    if (!sdList(dir, files, &busy)) {
        if (busy) sendJsonError(503, "SD busy, try again");
        else sendJsonError(404, "directory not found");
        return;
    }
    doc["success"] = true;
    doc["dir"] = dir;
    String body;
    serializeJson(doc, body);
    server.send(200, "application/json", body);
}

static void handleSdShow() {
    wakeForCommand();
    if (!sdShowOnScreen()) {
        sendJsonError(503, sdAvailable() ? "screen busy" : "no SD card");
        return;
    }
    server.send(200, "application/json", "{\"success\":true}");
}

static void handleSdStatus() {
    sendMusicStatus();
}

// GET /sd/diag: SD debug (card, SPI registers left by the LCD, root count).
static void handleSdDiag() {
    JsonDocument doc;
    const uint32_t hz = server.hasArg("hz") ? (uint32_t)server.arg("hz").toInt() : 0;
    sdDiag(doc.to<JsonObject>(), hz);
    doc["success"] = true;
    String body;
    serializeJson(doc, body);
    server.send(200, "application/json", body);
}

static void handleSdPlay() {
    wakeForCommand();
    noteActivity(0);
    JsonDocument req;
    if (!readJsonBody(req)) {
        sendJsonError(400, "json parse error");
        return;
    }
    String path = String(req["path"] | "");
    path.trim();
    if (path.length() && !sdCleanPath(path)) {
        sendJsonError(400, "invalid path");
        return;
    }
    if (path == "/") path = "";  // root: same as no path (root + /music)
    String lower = path;
    lower.toLowerCase();
    const bool isFolder = path.endsWith("/");
    const bool isWav = lower.endsWith(".wav");
    if (path.length() && !isFolder && !isWav && !lower.endsWith(".mp3")) {
        sendJsonError(400, "path must be an .mp3 or .wav file, or a folder ending in /");
        return;
    }
    if (!sdAvailable()) {
        sendJsonError(503, "no SD card");
        return;
    }
    if (path.length() && !sdExists(isFolder ? path.substring(0, path.length() - 1) : path)) {
        sendJsonError(404, "file or folder not found");
        return;
    }
    if (isWav) {
        String err;
        if (!sdPlayWav(path, err)) {
            sendJsonError(409, err.c_str());
            return;
        }
        JsonDocument doc;
        doc["success"] = true;
        doc["path"] = path;
        doc["kind"] = "wav";
        String body;
        serializeJson(doc, body);
        server.send(200, "application/json", body);
        return;
    }
    if (!musicPlay(path)) {
        sendJsonError(409, "cannot play (no MP3 files there, speaker busy, or microphone recording)");
        return;
    }
    sendMusicStatus();
}

static void handleSdStop() {
    noteActivity(0);
    musicStop();
    server.send(200, "application/json", "{\"success\":true}");
}

static void handleSdNext() {
    wakeForCommand();
    noteActivity(0);
    if (!musicNext()) {
        sendJsonError(409, "cannot play (no MP3 files, speaker busy, or microphone recording)");
        return;
    }
    sendMusicStatus();
}

static void handleSdVolume() {
    JsonDocument req;
    if (!readJsonBody(req)) {
        sendJsonError(400, "json parse error");
        return;
    }
    if (req["pct"].is<int>()) {  // single volume slider in /status (24-dic)
        const int pct = req["pct"].as<int>();
        if (pct < 5 || pct > 100) {
            sendJsonError(400, "pct must be 5-100");
            return;
        }
        musicSetVolume((uint8_t)((pct * 255 + 50) / 100));
    } else if (req["volume"].is<int>()) {
        const int v = req["volume"].as<int>();
        if (v < 0 || v > 255) {
            sendJsonError(400, "volume must be 0-255");
            return;
        }
        musicSetVolume((uint8_t)v);
    } else if (req["step"].is<int>()) {
        const int step = req["step"].as<int>();
        if (step != 1 && step != -1) {
            sendJsonError(400, "step must be 1 or -1");
            return;
        }
        musicVolumeStep(step);
    } else {
        sendJsonError(400, "give volume (0-255) or step (1/-1)");
        return;
    }
    sendMusicStatus();
}

// ────────────────────────────────────────────
// GET  /status                → HTML status page (polls /status.json every 2 s)
// GET  /status.json           → cached values only (no sensor reads / scans)
// POST /status/rescan-grove   → fresh Grove B/C diagnostic (409 during camera)
// GET  /grove/diag            → 301 to /status (its data is part of /status)
// ────────────────────────────────────────────
// ────────────────────────────────────────────
// GET /env/history
// → {"now":uptime_s,"interval":240,"t":[..],"h":[..],"p":[..],"age":[..]}
//   oldest first, 1 decimal, null when a value is missing. Sent chunked from a
//   small stack buffer (~9 KB for 24 h) so no big String in internal RAM.
//   HTTP only: it writes straight to httpServer, so keep it out of the
//   outbound route table.
// ────────────────────────────────────────────
// GET /env/history?range=week|month|year
// → same arrays (t, h, p, g are averages of 1 h, 4 h or 1 day) plus the lowest
//   and highest of each point: "tl","th","hl","hh","pl","ph","gl","gh".
// ────────────────────────────────────────────
static void handleEnvHistory() {
    const String range = httpServer.arg("range");
    const int groupHours = range == "week" ? 1 : range == "month" ? 4 : range == "year" ? 24 : 0;
    size_t n = 0;
    EnvBucket* b = nullptr;
    EnvSample* s = nullptr;
    if (groupHours) b = envHistoryBuckets((groupHours == 1 ? 7 : groupHours == 4 ? 30 : 365) * 86400UL, groupHours, n);
    else s = envHistorySnapshot(n);
    const uint32_t now = envHistoryUptimeS();

    char buf[512];
    size_t len = 0;
    auto flush = [&]() {
        if (len) httpServer.sendContent(buf, len);
        len = 0;
    };
    auto put = [&](const char* fmt, auto... args) {
        if (len > sizeof(buf) - 32) flush();
        const int w = snprintf(buf + len, sizeof(buf) - len, fmt, args...);
        if (w > 0) len += min((size_t)w, sizeof(buf) - 1 - len);
    };
    // One decimal from a x10 integer without floats: 215 -> 21.5, -5 -> -0.5.
    auto putX10 = [&](int32_t v, bool valid, bool comma) {
        const char* sep = comma ? "," : "";
        if (!valid) put("%snull", sep);
        else put("%s%s%ld.%ld", sep, v < 0 ? "-" : "", (long)(labs(v) / 10), (long)(labs(v) % 10));
    };

    httpServer.sendHeader("Cache-Control", "no-store");
    httpServer.setContentLength(CONTENT_LENGTH_UNKNOWN);
    httpServer.send(200, "application/json", "");
    if (groupHours) {
        static const char* const KEYS[ENV_CHANNELS][3] = {{"t", "tl", "th"}, {"h", "hl", "hh"}, {"p", "pl", "ph"}, {"g", "gl", "gh"}};
        put("{\"now\":%lu,\"interval\":%lu", (unsigned long)now, groupHours * 3600UL);
        for (int c = 0; c < ENV_CHANNELS; c++) {
            for (int k = 0; k < 3; k++) {
                put(",\"%s\":[", KEYS[c][k]);
                for (size_t i = 0; i < n; i++) {
                    const EnvRange& r = b[i].v[c];
                    const uint16_t v = k == 0 ? r.avg : k == 1 ? r.lo : r.hi;
                    putX10(c == ENV_T ? (int32_t)v - ENV_T_OFFSET : v, v != 0, i > 0);
                }
                put("%s", "]");
            }
        }
        put("%s", ",\"age\":[");
        for (size_t i = 0; i < n; i++) put("%s%lu", i ? "," : "", (unsigned long)b[i].age_s);
        put("%s", "]}");
        flush();
        httpServer.sendContent("");
        free(b);
        return;
    }
    put("{\"now\":%lu,\"interval\":%lu,\"t\":[", (unsigned long)now, (unsigned long)ENV_HISTORY_INTERVAL_S);
    for (size_t i = 0; i < n; i++) putX10(s[i].t_x10, true, i > 0);
    put("%s", "],\"h\":[");
    for (size_t i = 0; i < n; i++) putX10(s[i].h_x10, s[i].h_x10 != ENV_HISTORY_NO_VALUE, i > 0);
    put("%s", "],\"p\":[");
    for (size_t i = 0; i < n; i++) putX10(s[i].p_x10, s[i].p_x10 != 0, i > 0);
    put("%s", "],\"g\":[");  // gas kOhm (ENV Pro), 24-dic
    for (size_t i = 0; i < n; i++) putX10(s[i].g_x10, s[i].g_x10 != 0, i > 0);
    put("%s", "],\"age\":[");
    for (size_t i = 0; i < n; i++) put("%s%lu", i ? "," : "", (unsigned long)(now - s[i].uptime_s));
    put("%s", "]}");
    flush();
    httpServer.sendContent("");  // end of chunked body
    free(s);
}

static void handleStatusPage() {
    httpServer.send_P(200, "text/html; charset=utf-8", STATUS_PAGE_HTML);
}

// GET /ayuda -> Spanish usage guide (guide_page.cpp), linked from /status.
static void handleGuidePage() {
    httpServer.send_P(200, "text/html; charset=utf-8", GUIDE_PAGE_HTML);
}

static void handleStatusJson() {
    JsonDocument doc;
    doc["success"] = true;
    buildStatusJson(doc);
    String body;
    serializeJson(doc, body);
    server.send(200, "application/json", body);
}

static void handleGroveRescan() {
    if (isPlaybackActive() || isPcmStreamActive() || strcmp(getMicStateName(), "idle") != 0) {
        server.send(409, "application/json", "{\"success\":false,\"error\":\"audio busy; try again\"}");
        return;
    }
    if (isCameraSessionActive()) {
        server.send(409, "application/json", "{\"success\":false,\"error\":\"camera session active\"}");
        return;
    }
    logGroveDiag();
    server.send(200, "application/json", "{\"success\":true}");
}

// GET / -> 302 to the status page (nothing else is served at "/")
static void handleRootRedirect() {
    httpServer.sendHeader("Location", "/status");
    httpServer.send(302, "text/plain", "Found: /status");
}

static void handleGroveDiagRedirect() {
    httpServer.sendHeader("Location", "/status");
    httpServer.send(301, "text/plain", "Moved to /status");
}

// ────────────────────────────────────────────
// GET /units/events?since=<seq>
// → Gestures and RFID/NFC cards (Grove units and built-in NFC), oldest first
// ────────────────────────────────────────────
static void handleUnitEvents() {
    uint32_t since = 0;
    if (server.hasArg("since")) {
        since = (uint32_t)strtoul(server.arg("since").c_str(), nullptr, 10);
    }
    static UnitEvent events[16];
    const size_t n = getUnitEvents(since, events, 16);
    const uint32_t now = millis();

    JsonDocument doc;
    doc["success"] = true;
    doc["last_seq"] = getLastUnitEventSeq();
    JsonObject units = doc["units"].to<JsonObject>();
    units["gesture"] = isGestureUnitPresent();
    const bool rfid2 = isRfidUnitPresent();
    const bool nfc = isNfcReaderPresent();
    units["rfid"] = rfid2 || nfc;
    units["nfc_present"] = nfc;
    units["gesture_port"] = gestureUnitPortName();
    if (rfid2 && nfc) {
        units["rfid_port"] = String(rfidUnitPortName()) + " + internal NFC";
    } else {
        units["rfid_port"] = rfid2 ? rfidUnitPortName() : (nfc ? "internal NFC" : "none");
    }
    JsonArray list = doc["events"].to<JsonArray>();
    for (size_t i = 0; i < n; ++i) {
        JsonObject e = list.add<JsonObject>();
        e["seq"] = events[i].seq;
        e["type"] = events[i].type;
        e["value"] = events[i].value;
        if (events[i].text[0]) e["text"] = events[i].text;
        e["age_ms"] = now - events[i].ms;
    }
    String body;
    serializeJson(doc, body);
    server.send(200, "application/json", body);
}

static void handleEnv() {
    noteActivity(0);
    if (!isEnvAvailable() && isDhtAvailable()) {
        handleEnvDht();
        return;
    }
    if (!isEnvAvailable()) {
        server.send(200, "application/json",
                    "{\"success\":false,\"error\":\"no env sensor detected\"}");
        return;
    }

    float temperature = NAN, humidity = NAN, pressure = NAN;
    bool ok = readEnv(temperature, humidity, pressure);
    if (!ok) {
        server.send(500, "application/json",
                    String("{\"success\":false,\"error\":\"sensor read failed\",\"detail\":\"") + envLastError() + "\"}");
        return;
    }

    JsonDocument doc;
    doc["success"]     = true;
    // Use null in JSON for NAN (sensor absent or read error)
    if (isnan(temperature)) doc["temperature"] = nullptr;
    else                    doc["temperature"] = roundf(temperature * 10.0f) / 10.0f;
    if (isnan(humidity))    doc["humidity"]    = nullptr;
    else                    doc["humidity"]    = roundf(humidity * 10.0f) / 10.0f;
    if (isnan(pressure))    doc["pressure"]    = nullptr;
    else                    doc["pressure"]    = roundf(pressure * 10.0f) / 10.0f;

    JsonObject sensors = doc["sensors"].to<JsonObject>();
    sensors["sht31"]   = isEnvAvailable() && !isnan(humidity);   // humidity only from SHT31
    sensors["qmp6988"] = isEnvAvailable() && !isnan(pressure);   // pressure only from QMP6988
    doc["model"] = envModelName();
    doc["gas_state"] = envGasState();
    float gasOhm = NAN;
    uint32_t gasAge = 0;
    if (envGasResistance(gasOhm, gasAge) && !isnan(gasOhm)) {
        doc["gas_resistance"] = (uint32_t)roundf(gasOhm);  // ohms, BME688 heater at 320 °C
        doc["gas_age_s"] = gasAge / 1000;
    }

    // An AM2302 next to the ENV unit: reported as a second reading.
    float amT = NAN, amH = NAN;
    const bool am = isDhtAvailable() && readDht(amT, amH);
    sensors["am2302"] = am;
    if (am) {
        doc["am2302_temperature"] = roundf(amT * 10.0f) / 10.0f;
        doc["am2302_humidity"]    = roundf(amH * 10.0f) / 10.0f;
        doc["am2302_pin"]         = dhtPin();
    }

    String body;
    serializeJson(doc, body);
    Serial.printf("[HTTP] GET /env -> t=%.1f h=%.1f p=%.1f\n", temperature, humidity, pressure);
    server.send(200, "application/json", body);
}

// ────────────────────────────────────────────
// Firmware updates over Wi-Fi, see ota_service.h
// ────────────────────────────────────────────
static void handleOtaStatus() {
    String body;
    const int status = otaStatus(body);
    httpServer.send(status, "application/json", body);
}

static void handleOtaBegin() {
    String body;
    const int status = otaBegin(httpServer.arg("plain"), body);
    httpServer.send(status, "application/json", body);
}

static void handleOtaData() {
    String body;
    const int status = otaPieceDone(body);
    httpServer.send(status, "application/json", body);
}

static void handleOtaRaw() {
    // The server also calls this for multipart forms, and then raw() is null.
    if (httpServer.header("Content-Type").startsWith("multipart/")) return;
    HTTPRaw& raw = httpServer.raw();
    switch (raw.status) {
        case RAW_START: {
            const String offset = httpServer.header(OTA_HEADER_OFFSET);
            otaRaw(OTA_RAW_START, offset.length() ? offset.toInt() : -1, nullptr, 0);
            break;
        }
        case RAW_WRITE:   otaRaw(OTA_RAW_WRITE, 0, raw.buf, raw.currentSize); break;
        case RAW_END:     otaRaw(OTA_RAW_END, 0, nullptr, 0); break;
        case RAW_ABORTED: otaRaw(OTA_RAW_ABORTED, 0, nullptr, 0); break;
    }
}

// ────────────────────────────────────────────
// Short silent videos, see video_service.h
// ────────────────────────────────────────────
static void handleVideoRaw() {
    // The server also calls this for multipart forms, and then raw() is null.
    if (httpServer.header("Content-Type").startsWith("multipart/")) return;
    HTTPRaw& raw = httpServer.raw();
    VideoRequest request;
    switch (raw.status) {
        case RAW_START: {
            request.size = strtoul(httpServer.header("Content-Length").c_str(), nullptr, 10);
            const String fps = httpServer.header(VIDEO_HEADER_FPS);
            const String loops = httpServer.header(VIDEO_HEADER_LOOPS);
            if (fps.length()) request.fps = fps.toInt();
            if (loops.length()) request.loops = loops.toInt();
            request.direct = httpServer.header(VIDEO_HEADER_MODE) != "sprite";
            // A page of another site cannot send this type without asking first (CORS).
            if (!httpServer.header("Content-Type").startsWith("application/octet-stream")) request.size = 0;
            videoRaw(VIDEO_RAW_START, request, nullptr, 0);
            break;
        }
        case RAW_WRITE:   videoRaw(VIDEO_RAW_WRITE, request, raw.buf, raw.currentSize); break;
        case RAW_END:     videoRaw(VIDEO_RAW_END, request, nullptr, 0); break;
        case RAW_ABORTED: videoRaw(VIDEO_RAW_ABORTED, request, nullptr, 0); break;
    }
}

static void handleVideoPlay() {
    if (videoReceived()) {  // a refused one changes nothing
        wakeForCommand();
        noteActivity(0);
        closeSlideshow("video");
    }
    String body;
    const int status = videoStart(body);
    httpServer.send(status, "application/json", body);
}

static void handleVideoStatus() {
    String body;
    videoStatus(body);
    httpServer.send(200, "application/json", body);
}

static void handleVideoStop() {
    const bool stopped = stopVideo("POST stop");
    httpServer.send(200, "application/json",
                    stopped ? "{\"success\":true,\"stopped\":true}" : "{\"success\":true,\"stopped\":false}");
}

// ────────────────────────────────────────────
// Files of the microSD from /status, see sd_files.h
// ────────────────────────────────────────────
static void handleSdFile() {
    uint8_t* data = nullptr;
    size_t len = 0;
    uint32_t total = 0;
    String body;
    const uint32_t offset = strtoul(httpServer.arg("offset").c_str(), nullptr, 10);
    const int status = sdFileRead(httpServer.arg("path"), offset, &data, &len, &total, body);
    if (status != 200) {
        httpServer.send(status, "application/json", body);
        return;
    }
    httpServer.sendHeader("X-Stackchan-Sd-Size", String(total));
    httpServer.sendHeader("Cache-Control", "no-store");
    httpServer.send_P(200, "application/octet-stream", (const char*)data, len);
    free(data);
}

// A page of another site can only send JSON after asking the robot (CORS),
// which never says yes.
static bool sdJsonRequest() {
    if (httpServer.header("Content-Type").startsWith("application/json")) return true;
    httpServer.send(415, "application/json", "{\"success\":false,\"error\":\"send application/json\"}");
    return false;
}

static void handleSdDelete() {
    if (!sdJsonRequest()) return;
    String body;
    const int status = sdFileDelete(httpServer.arg("plain"), body);
    httpServer.send(status, "application/json", body);
}

static void handleSdUploadBegin() {
    if (!sdJsonRequest()) return;
    String body;
    const int status = sdUploadBegin(httpServer.arg("plain"), body);
    httpServer.send(status, "application/json", body);
}

static void handleSdUploadData() {
    String body;
    const int status = sdUploadPieceDone(body);
    httpServer.send(status, "application/json", body);
}

static void handleSdUploadRaw() {
    // The server also calls this for multipart forms, and then raw() is null.
    if (httpServer.header("Content-Type").startsWith("multipart/")) return;
    HTTPRaw& raw = httpServer.raw();
    switch (raw.status) {
        case RAW_START: {
            const String offset = httpServer.header(SD_HEADER_OFFSET);
            sdUploadRaw(SD_UPLOAD_RAW_START, httpServer.header(SD_HEADER_ID),
                        offset.length() ? offset.toInt() : -1, nullptr, 0);
            break;
        }
        case RAW_WRITE:   sdUploadRaw(SD_UPLOAD_RAW_WRITE, "", 0, raw.buf, raw.currentSize); break;
        case RAW_END:     sdUploadRaw(SD_UPLOAD_RAW_END, "", 0, nullptr, 0); break;
        case RAW_ABORTED: sdUploadRaw(SD_UPLOAD_RAW_ABORTED, "", 0, nullptr, 0); break;
    }
}

static void handleSdUploadCancel() {
    if (!sdJsonRequest()) return;
    String body;
    const int status = sdUploadCancel(httpServer.arg("plain"), body);
    httpServer.send(status, "application/json", body);
}

static void handleSdUploadStatus() {
    String body;
    const int status = sdUploadStatus(httpServer.arg("id"), body);
    httpServer.send(status, "application/json", body);
}

// ────────────────────────────────────────────
// 公開関数
// ────────────────────────────────────────────

static void handleSdPhoto();  // next to the slideshow, below

void initHttpServer() {
    static const char* headerKeys[] = {
        PCM_HEADER_SESSION,
        PCM_HEADER_SEQ,
        PCM_HEADER_FINAL,
        PCM_HEADER_MODE,
        OTA_HEADER_OFFSET,
        VIDEO_HEADER_FPS,
        VIDEO_HEADER_MODE,
        VIDEO_HEADER_LOOPS,
        "Content-Length",
        SD_HEADER_ID,
        SD_HEADER_OFFSET,
        "Content-Type",
    };
    httpServer.collectHeaders(headerKeys, sizeof(headerKeys) / sizeof(headerKeys[0]));
    httpServer.on("/play",         HTTP_POST, handlePlay);
    httpServer.on("/play/pcm",     HTTP_POST, handlePlayPcm, handlePlayPcmRaw);
    httpServer.on("/audio/session", HTTP_POST, handleAudioSessionStart);
    httpServer.on(UriBraces("/audio/session/{}"), HTTP_DELETE, handleAudioSessionStop);
    httpServer.on("/mode",         HTTP_POST, handleMode);
    httpServer.on("/booth",        HTTP_GET, handleBoothStatus);
    httpServer.on("/booth",        HTTP_POST, handleBoothSet);
    httpServer.on("/audio/status", HTTP_GET,  handleAudioStatus);
    httpServer.on("/audio",        HTTP_GET,  handleAudio);
    httpServer.on("/listen",       HTTP_POST, handleListen);
    httpServer.on("/audio/ambient", HTTP_GET, handleAudioAmbient);
    httpServer.on("/move",         HTTP_POST, handleMove);
    httpServer.on("/home",         HTTP_POST, handleHome);
    httpServer.on("/nod",          HTTP_POST, handleNod);
    httpServer.on("/shake",        HTTP_POST, handleShake);
    httpServer.on("/dance",        HTTP_POST, handleDance);
    httpServer.on("/servo/status", HTTP_GET,  handleServoStatus);
    httpServer.on("/touch/status", HTTP_GET,  handleTouchStatus);
    httpServer.on("/touch/sensitivity", HTTP_POST, handleTouchSensitivity);
    httpServer.on("/playback/status", HTTP_GET, handlePlaybackStatus);
    httpServer.on("/audio/log",    HTTP_GET,  handleAudioLog);
    httpServer.on("/audio/test",   HTTP_GET,  handleAudioTest);
    httpServer.on("/audio/test",   HTTP_POST, handleAudioTestStart);
    httpServer.on("/snapshot",     HTTP_GET,  handleSnapshot);
    httpServer.on("/camera/session", HTTP_POST, handleCameraSessionStart);
    httpServer.on("/camera/session", HTTP_DELETE, handleCameraSessionStop);
    httpServer.on("/camera/status", HTTP_GET, handleCameraSessionStatus);
    httpServer.on("/camera/tune", HTTP_GET, handleCameraTune);
    httpServer.on("/camera/tune", HTTP_POST, handleCameraTune);
    httpServer.on("/radio/cmd", HTTP_GET, handleRadioCmd);
    httpServer.on("/radio/cmd", HTTP_POST, handleRadioCmd);
    httpServer.on("/radio/state", HTTP_POST, handleRadioState);
    httpServer.on("/heard", HTTP_POST, handleHeard);
    httpServer.on("/face",         HTTP_POST, handleFace);
    httpServer.on("/face",         HTTP_GET,  handleFace);
    httpServer.on("/env",          HTTP_GET,  handleEnv);
    httpServer.on("/env/debug",    HTTP_GET,  handleEnvDebug);
    httpServer.on("/env/history",  HTTP_GET,  handleEnvHistory);
    httpServer.on("/led",          HTTP_POST, handleLed);
    httpServer.on("/brightness",   HTTP_GET,  handleBrightness);
    httpServer.on("/brightness",   HTTP_POST, handleBrightness);
    httpServer.on("/sleep",        HTTP_GET,  handleSleep);
    httpServer.on("/sleep",        HTTP_POST, handleSleep);
    httpServer.on("/message",      HTTP_POST, handleMessage);
    httpServer.on("/subtitles",    HTTP_GET,  handleSubtitles);
    httpServer.on("/subtitles",    HTTP_POST, handleSubtitles);
    httpServer.on("/subtitle",     HTTP_POST, handleSubtitle);
    httpServer.on("/phone",        HTTP_POST, handlePhone);
    httpServer.on("/phone",        HTTP_GET,  handlePhoneGet);
    httpServer.on("/pet",          HTTP_GET,  handlePet);
    httpServer.on("/pet",          HTTP_POST, handlePet);
    httpServer.on("/claude",       HTTP_POST, handleClaude);
    httpServer.on("/extras",       HTTP_POST, handleExtras);
    httpServer.on("/morse",        HTTP_POST, handleMorse);
    httpServer.on("/standby",      HTTP_GET,  handleStandby);
    httpServer.on("/standby",      HTTP_POST, handleStandby);
    httpServer.on("/reminders",    HTTP_GET,  handleReminders);
    httpServer.on("/reminders",    HTTP_POST, handleReminders);
    httpServer.on("/reminders/cancel", HTTP_POST, handleRemindersCancel);
    httpServer.on("/reminders/stop", HTTP_POST, handleRemindersStop);
    httpServer.on("/pomodoro",     HTTP_GET,  handlePomodoro);
    httpServer.on("/pomodoro",     HTTP_POST, handlePomodoro);
    httpServer.on("/ir/beacon",    HTTP_POST, handleIrBeacon);
    httpServer.on("/ir/status",    HTTP_GET,  handleIrStatus);
    httpServer.on("/units/events", HTTP_GET,  handleUnitEvents);
    httpServer.on("/grove/diag",   HTTP_GET,  handleGroveDiagRedirect);
    httpServer.on("/",             HTTP_GET,  handleRootRedirect);
    httpServer.on("/status",       HTTP_GET,  handleStatusPage);
    httpServer.on("/ayuda",        HTTP_GET,  handleGuidePage);
    httpServer.on("/status.json",  HTTP_GET,  handleStatusJson);
    httpServer.on("/status/rescan-grove", HTTP_POST, handleGroveRescan);
    httpServer.on("/status/last-photo.jpg", HTTP_GET, handleLastPhoto);
#if STACKCHAN_SR_ENABLED
    httpServer.on("/sr/status",    HTTP_GET,  handleSrStatus);
#endif
    // Wi-Fi updates (ota_service.h). Not in the outbound routes: local network only.
    httpServer.on("/ota/status",   HTTP_GET,  handleOtaStatus);
    httpServer.on("/ota/begin",    HTTP_POST, handleOtaBegin);
    httpServer.on("/ota/data",     HTTP_POST, handleOtaData, handleOtaRaw);
    httpServer.on("/video/play",   HTTP_POST, handleVideoPlay, handleVideoRaw);
    httpServer.on("/video/status", HTTP_GET,  handleVideoStatus);
    httpServer.on("/video/stop",   HTTP_POST, handleVideoStop);
    // Files of the card from /status (sd_files.h). Local network only, like /ota.
    httpServer.on("/sd/file",      HTTP_GET,  handleSdFile);
    httpServer.on("/sd/photo",     HTTP_POST, handleSdPhoto);
    httpServer.on("/sd/delete",    HTTP_POST, handleSdDelete);
    httpServer.on("/sd/upload/begin",  HTTP_POST, handleSdUploadBegin);
    httpServer.on("/sd/upload/data",   HTTP_POST, handleSdUploadData, handleSdUploadRaw);
    httpServer.on("/sd/upload/cancel", HTTP_POST, handleSdUploadCancel);
    httpServer.on("/sd/upload/status", HTTP_GET,  handleSdUploadStatus);
    httpServer.on("/sd/list",      HTTP_GET,  handleSdList);
    httpServer.on("/sd/status",    HTTP_GET,  handleSdStatus);
    httpServer.on("/sd/diag",      HTTP_GET,  handleSdDiag);
    httpServer.on("/sd/play",      HTTP_POST, handleSdPlay);
    httpServer.on("/sd/stop",      HTTP_POST, handleSdStop);
    httpServer.on("/sd/next",      HTTP_POST, handleSdNext);
    httpServer.on("/sd/volume",    HTTP_POST, handleSdVolume);
    httpServer.on("/sd/show",      HTTP_POST, handleSdShow);
    httpServer.on("/sd/slideshow", HTTP_POST, handleSlideshow);
    httpServer.on("/sd/slideshow", HTTP_GET, handleSlideshow);
    httpServer.begin();
    Serial.println("[HTTP] Server started on port 80");
}

// ────────────────────────────────────────────
// Photo slideshow from the SD (18-dic, asked by the owner)
// POST /sd/slideshow {"dir":"/fotos","seconds":5,"loop":true} → shows the
//   .jpg files of that folder one after another on the screen.
// POST /sd/slideshow {"stop":true} → ends it. A tap on the head ends it too.
// GET  /sd/slideshow → {"active":bool,"dir":...,"index":n,"count":n}
// ────────────────────────────────────────────
static constexpr int SLIDES_MAX = 120;
static String s_slides[SLIDES_MAX];
static int s_slideCount = 0;
static int s_slideIndex = 0;
static int s_slideFails = 0;         // photos in a row that could not be shown
static bool s_slideActive = false;
static bool s_slideLoop = true;
static bool s_slideShown = false;   // one photo is on screen (overlay running)
static uint32_t s_slideMs = 5000;
static uint32_t s_slideNextMs = 0;
static String s_slideDir;

static bool isJpgName(const String& n) {
    String l = n;
    l.toLowerCase();
    return l.endsWith(".jpg") || l.endsWith(".jpeg");
}

static void stopSlideshow(const char* why) {
    if (!s_slideActive) return;
    s_slideActive = false;
    s_slideShown = false;
    dismissOverlay();
    Serial.printf("[SLIDES] stopped (%s)\n", why);
}

// A single photo from /sd/photo: a tap on the head ends it like the slideshow.
static constexpr uint32_t PHOTO_SHOW_MS = 30000;
static uint32_t s_photoId = 0;  // 0: none

bool closeSlideshow(const char* why) {
    const uint32_t photo = s_photoId;
    s_photoId = 0;
    bool closed = false;
    if (ownsScreen(photo)) {
        releaseScreen(photo);
        Serial.printf("[SLIDES] photo closed (%s)\n", why);
        closed = true;
    }
    if (!s_slideActive) return closed;
    stopSlideshow(why);
    return true;
}

// Up to 2 MB per photo (owner, 24-dic), as long as 3 MB of PSRAM stay free
// for voice, music and camera. While anything sounds or the mic records only
// the quick ones: up to 400 KB and not progressive (the rest hold up loop()).
static constexpr size_t PHOTO_SMALL = 400 * 1024;
static constexpr size_t PHOTO_MAX = 2 * 1024 * 1024;

static bool photoMustBeQuick() {
    return isMusicPlaying() || isMicRecordingActive() || isPlaybackBusy() || isPcmStreamActive();
}

static size_t photoMaxBytes(bool quick) {
    return quick ? PHOTO_SMALL : constrain(photoSparePsram(), PHOTO_SMALL, PHOTO_MAX);
}

static void updateSlideshow() {
    if (!s_slideActive) return;
    if (isOtaActive()) {  // its "do not switch me off" message stays on screen
        s_slideActive = false;
        s_slideShown = false;
        return;
    }
    const uint32_t now = millis();
    // Each photo's overlay lasts longer than the interval: if it is gone
    // early, someone tapped the head (dismissOverlay) or the face took over.
    if (s_slideShown && !isFaceOverlayActive()) {
        stopSlideshow("overlay closed");
        return;
    }
    if ((int32_t)(now - s_slideNextMs) < 0) return;
    if (s_slideIndex >= s_slideCount) {
        if (!s_slideLoop) {
            stopSlideshow("end");
            return;
        }
        s_slideIndex = 0;
    }
    const String path = (s_slideDir.endsWith("/") ? s_slideDir : s_slideDir + "/") + s_slides[s_slideIndex++];
    size_t len = 0;
    const bool busy = photoMustBeQuick();
    uint8_t* jpg = sdReadFile(path, &len, photoMaxBytes(busy));
    bool shown = false;
    if (jpg) {
        // The margin covers reading and decoding the next photo.
        if (!busy || !isProgressiveJpeg(jpg, len)) {
            shown = showJpegFullScreen(jpg, len, s_slideMs + 15000);
        }
        free(jpg);
    }
    s_slideFails = shown ? 0 : s_slideFails + 1;
    if (!shown) Serial.printf("[SLIDES] skip %s\n", path.c_str());
    if (s_slideFails >= s_slideCount) {
        s_slideFails = 0;
        if (busy) {  // they may only be waiting for the music or the mic
            s_slideShown = false;
            s_slideNextMs = millis() + 5000;
            return;
        }
        stopSlideshow("no photo could be shown");
        return;
    }
    s_slideShown = shown;
    s_slideNextMs = millis() + (shown ? s_slideMs : 200);
}

static void handleSlideshow() {
    if (!server.hasArg("plain")) {
        JsonDocument out;
        out["active"] = s_slideActive;
        out["dir"] = s_slideDir;
        out["index"] = s_slideIndex;
        out["count"] = s_slideCount;
        String body;
        serializeJson(out, body);
        server.send(200, "application/json", body);
        return;
    }
    JsonDocument doc;
    if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
        sendJsonError(400, "json parse error");
        return;
    }
    if (doc["stop"] | false) {
        stopSlideshow("POST stop");
        server.send(200, "application/json", "{\"success\":true,\"active\":false}");
        return;
    }
    String dir = "/fotos";  // owner (18-dic): only /fotos
    while (dir.length() > 1 && dir.endsWith("/")) dir.remove(dir.length() - 1);
    int seconds = doc["seconds"] | 5;
    seconds = constrain(seconds, 2, 60);
    JsonDocument list;
    bool busy = false;
    if (!sdList(dir, list.to<JsonArray>(), &busy)) {
        sendJsonError(busy ? 503 : 404, busy ? "SD busy, try again" : "folder not found or no SD card");
        return;
    }
    s_slideCount = 0;
    for (JsonObject o : list.as<JsonArray>()) {
        if (s_slideCount >= SLIDES_MAX) break;
        if (o["dir"] | false) continue;
        const String name = o["name"] | "";
        if (isJpgName(name)) s_slides[s_slideCount++] = name;
    }
    if (s_slideCount == 0) {
        sendJsonError(404, "no .jpg photos in that folder");
        return;
    }
    std::sort(s_slides, s_slides + s_slideCount);
    wakeForCommand();
    noteActivity(0);
    s_slideDir = dir;
    s_slideIndex = 0;
    s_slideFails = 0;
    s_slideMs = (uint32_t)seconds * 1000UL;
    s_slideLoop = doc["loop"] | true;
    s_slideShown = false;
    s_slideActive = true;
    s_slideNextMs = millis();
    Serial.printf("[SLIDES] %d photos in %s, %d s each\n", s_slideCount, dir.c_str(), seconds);
    String body = String("{\"success\":true,\"count\":") + s_slideCount + "}";
    server.send(200, "application/json", body);
}

// POST /sd/photo {"path":"/fotos/a.jpg"} -> that photo on the screen for 30 s;
// a tap on the head ends it. Same size limits as the slideshow.
static void handleSdPhoto() {
    if (!sdJsonRequest()) return;
    JsonDocument doc;
    if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
        sendJsonError(400, "bad_request");
        return;
    }
    String path = doc["path"] | "";
    if (!sdCleanPath(path) || !path.startsWith("/fotos/") || !isJpgName(path)) {
        sendJsonError(403, "forbidden");
        return;
    }
    if (isOtaActive() || isDancing() || isCameraSessionActive()) {  // loading holds up loop()
        sendJsonError(409, "screen_busy");
        return;
    }
    if (!sdAvailable()) {
        sendJsonError(503, "no_card");
        return;
    }
    uint8_t head[4];
    uint32_t total = 0;
    const int got = sdReadAt(path, 0, head, sizeof(head), &total);
    if (got < 0) {
        sendJsonError(got == SD_READ_BUSY ? 503 : 404, got == SD_READ_BUSY ? "sd_busy" : "not_found");
        return;
    }
    const bool busy = photoMustBeQuick();
    const size_t maxLen = photoMaxBytes(busy);
    if (total > maxLen) {
        sendJsonError(413, total > PHOTO_MAX ? "photo_big" : busy ? "photo_later" : "memory");
        return;
    }
    size_t len = 0;
    uint8_t* jpg = sdReadFile(path, &len, maxLen);
    if (!jpg) {
        sendJsonError(503, "sd_busy");
        return;
    }
    if (busy && isProgressiveJpeg(jpg, len)) {
        free(jpg);
        sendJsonError(409, "photo_later");
        return;
    }
    wakeForCommand();
    noteActivity(0);
    closeSlideshow("photo");
    stopVideo("photo");
    const bool shown = showJpegFullScreen(jpg, len, PHOTO_SHOW_MS);
    free(jpg);
    s_photoId = shown ? currentScreenId() : 0;
    if (!shown) {
        sendJsonError(422, "photo_bad");
        return;
    }
    server.send(200, "application/json", "{\"success\":true}");
}

void handleHttpServer() {
    httpServer.handleClient();
    updateSlideshow();
    serviceSdUpload();
}

void executeFirmwareCommand(FirmwareCommand& command) {
    struct Route {
        const char* method;
        const char* path;
        void (*handler)();
    };
    static const Route routes[] = {
        {"GET", "/status", handlePlaybackStatus},
        {"GET", "/playback/status", handlePlaybackStatus},
        {"GET", "/env", handleEnv},
        {"GET", "/face", handleFace},
        {"GET", "/snapshot", handleSnapshot},
        {"GET", "/audio/status", handleAudioStatus},
        {"GET", "/audio", handleAudio},
        {"POST", "/mode", handleMode},
        {"GET", "/booth", handleBoothStatus},
        {"POST", "/booth", handleBoothSet},
        {"POST", "/face", handleFace},
        {"POST", "/led", handleLed},
        {"GET", "/brightness", handleBrightness},
        {"POST", "/brightness", handleBrightness},
        {"GET", "/sleep", handleSleep},
        {"GET", "/camera/tune", handleCameraTune},
        {"POST", "/camera/tune", handleCameraTune},
        {"GET", "/radio/cmd", handleRadioCmd},
        {"POST", "/radio/cmd", handleRadioCmd},
        {"POST", "/radio/state", handleRadioState},
        {"POST", "/heard", handleHeard},
        {"POST", "/sleep", handleSleep},
        {"POST", "/message", handleMessage},
        {"GET", "/subtitles", handleSubtitles},
        {"POST", "/subtitles", handleSubtitles},
        {"POST", "/subtitle", handleSubtitle},
        {"GET", "/standby", handleStandby},
        {"POST", "/standby", handleStandby},
        {"GET", "/reminders", handleReminders},
        {"POST", "/reminders", handleReminders},
        {"POST", "/reminders/cancel", handleRemindersCancel},
        {"POST", "/reminders/stop", handleRemindersStop},
        {"GET", "/pomodoro", handlePomodoro},
        {"POST", "/pomodoro", handlePomodoro},
        {"POST", "/ir/beacon", handleIrBeacon},
        {"GET", "/ir/status", handleIrStatus},
        {"GET", "/units/events", handleUnitEvents},
        {"GET", "/status.json", handleStatusJson},
#if STACKCHAN_SR_ENABLED
        {"GET", "/sr/status", handleSrStatus},
#endif
        {"GET", "/sd/list", handleSdList},
        {"GET", "/sd/status", handleSdStatus},
        {"POST", "/sd/play", handleSdPlay},
        {"POST", "/sd/stop", handleSdStop},
        {"POST", "/sd/next", handleSdNext},
        {"POST", "/sd/volume", handleSdVolume},
        {"POST", "/sd/show", handleSdShow},
        {"POST", "/sd/slideshow", handleSlideshow},
        {"GET", "/sd/slideshow", handleSlideshow},
        {"POST", "/move", handleMove},
        {"POST", "/home", handleHome},
        {"POST", "/nod", handleNod},
        {"POST", "/shake", handleShake},
        {"POST", "/dance", handleDance},
        {"POST", "/play/pcm", handlePlayPcm},
    };
    server.outbound = &command;
    const char* method = command.request["method"] | "";
    const char* path = command.request["path"] | "";
    bool found = false;
    for (const Route& route : routes) {
        if (strcmp(method, route.method) == 0 && strcmp(path, route.path) == 0) {
            route.handler();
            found = true;
            break;
        }
    }
    if (!found) {
        server.send(404, "application/json", "{\"success\":false,\"error\":\"unsupported outbound route\"}");
    }
    server.outbound = nullptr;
}
