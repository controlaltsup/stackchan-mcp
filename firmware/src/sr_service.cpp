#include "sr_service.h"

#if STACKCHAN_SR_ENABLED
#include <M5Unified.h>
#include <freertos/stream_buffer.h>
#include <esp_partition.h>
#include "esp32-hal-sr.h"
#include "camera_service.h"
#include "config_loader.h"
#include "face_service.h"
#include "idle_face.h"
#include "led_service.h"
#include "mic_service.h"
#include "music_player.h"
#include "playback_service.h"
#include "sd_service.h"
#include "servo_service.h"
#include "sound_fx.h"

// ── Commands ────────────────────────────────────────────────────────────────
// The Arduino ESP-SR layer turns each phrase into MultiNet phonemes at
// startup with flite_g2p, so phrases are plain English text.
enum SrCommand : int {
    CMD_TAKE_PHOTO = 0,
    CMD_LOOK_LEFT,
    CMD_LOOK_RIGHT,
    CMD_LOOK_UP,
    CMD_LOOK_DOWN,
    CMD_LOOK_FORWARD,
    CMD_NOD,
    CMD_SHAKE,
    CMD_LIGHTS_ON,
    CMD_LIGHTS_OFF,
    CMD_LIGHTS_RED,
    CMD_LIGHTS_GREEN,
    CMD_LIGHTS_BLUE,
    CMD_RECORD,
    CMD_PLAY_RECORDING,
    CMD_PLAY_MUSIC,
    CMD_NEXT_SONG,
    CMD_STOP,
    CMD_VOLUME_UP,
    CMD_VOLUME_DOWN,
    CMD_MESSAGE,
    CMD_SHOW_SD,
    CMD_COUNT
};

static const sr_cmd_t SR_COMMANDS[] = {
    { CMD_TAKE_PHOTO, "take a photo" },
    { CMD_TAKE_PHOTO, "take a picture" },
    { CMD_TAKE_PHOTO, "take a photograph" },
    { CMD_LOOK_LEFT, "look left" },
    { CMD_LOOK_LEFT, "turn left" },
    { CMD_LOOK_RIGHT, "look right" },
    { CMD_LOOK_RIGHT, "turn right" },
    { CMD_LOOK_UP, "look up" },
    { CMD_LOOK_DOWN, "look down" },
    { CMD_LOOK_FORWARD, "look forward" },
    { CMD_LOOK_FORWARD, "look ahead" },
    { CMD_LOOK_FORWARD, "look at me" },
    { CMD_NOD, "nod" },
    { CMD_NOD, "nod your head" },
    { CMD_SHAKE, "shake your head" },
    { CMD_LIGHTS_ON, "lights on" },
    { CMD_LIGHTS_ON, "turn on the lights" },
    { CMD_LIGHTS_ON, "turn on the light" },
    { CMD_LIGHTS_OFF, "lights off" },
    { CMD_LIGHTS_OFF, "turn off the lights" },
    { CMD_LIGHTS_OFF, "turn off the light" },
    { CMD_LIGHTS_RED, "red lights" },
    { CMD_LIGHTS_RED, "turn red" },
    { CMD_LIGHTS_GREEN, "green lights" },
    { CMD_LIGHTS_GREEN, "turn green" },
    { CMD_LIGHTS_BLUE, "blue lights" },
    { CMD_LIGHTS_BLUE, "turn blue" },
    { CMD_RECORD, "record a sound" },
    { CMD_RECORD, "start recording" },
    { CMD_PLAY_RECORDING, "play the recording" },
    { CMD_PLAY_RECORDING, "play recording" },
    { CMD_PLAY_MUSIC, "play music" },
    { CMD_PLAY_MUSIC, "play a song" },
    { CMD_PLAY_MUSIC, "play some music" },
    { CMD_NEXT_SONG, "next song" },
    { CMD_NEXT_SONG, "skip song" },
    { CMD_STOP, "stop music" },
    { CMD_STOP, "stop playing" },
    { CMD_STOP, "stop" },
    { CMD_VOLUME_UP, "volume up" },
    { CMD_VOLUME_UP, "louder" },
    { CMD_VOLUME_DOWN, "volume down" },
    { CMD_VOLUME_DOWN, "quieter" },
    { CMD_MESSAGE, "send a message" },
    { CMD_MESSAGE, "message for claude" },
    { CMD_MESSAGE, "leave a message" },
    { CMD_SHOW_SD, "show sd card" },
    { CMD_SHOW_SD, "show files" },
    { CMD_SHOW_SD, "list files" },
};
static constexpr size_t SR_COMMAND_COUNT = sizeof(SR_COMMANDS) / sizeof(SR_COMMANDS[0]);

// Shown on screen / in /sr/status: the first phrase of each command.
static const char* commandName(int id) {
    for (const sr_cmd_t& c : SR_COMMANDS) {
        if (c.command_id == id) return c.str;
    }
    return "?";
}

// ── State ───────────────────────────────────────────────────────────────────
static constexpr uint32_t SR_SAMPLE_RATE = 16000;     // ESP-SR needs 16 kHz mono s16
static constexpr size_t SR_STREAM_BYTES = SR_SAMPLE_RATE * 2;  // 1 s of audio
static constexpr uint32_t COMMAND_WINDOW_MS = 6000;   // MultiNet timeout is 5760 ms
static constexpr uint32_t WINDOW_FAILSAFE_MS = 15000;  // last resort without a TIMEOUT event
// Shown from updateSrService(): during setup the boot splash drops overlays.
static const char* s_pendingOverlay = nullptr;
// Set while sr_stop() runs, so srFill() returns instead of waiting for audio.
static volatile bool s_srStopping = false;
static esp_err_t startSrEngine();
// Internal heap ESP-SR needs on top of what Wi-Fi keeps using at runtime.
static constexpr size_t SR_MIN_INTERNAL_FREE = 64 * 1024;
static constexpr size_t REC_SAMPLES = SR_SAMPLE_RATE * 5;  // "record a sound": 5 s

enum class SrEventKind : uint8_t { WAKE, TIMEOUT, COMMAND };
struct SrQueued {
    SrEventKind kind;
    int command;
    int phrase;
};

static StreamBufferHandle_t s_stream = nullptr;
static StaticStreamBuffer_t s_streamStruct;
static uint8_t* s_streamStorage = nullptr;
static QueueHandle_t s_events = nullptr;
static bool s_running = false;
static size_t s_psramBeforeStart = 0;
static size_t s_psramAfterStart = 0;
static uint32_t s_droppedBytes = 0;

static bool s_windowOpen = false;
static uint32_t s_windowStartMs = 0;
static uint32_t s_lastWakeMs = 0;
static uint32_t s_wakeCount = 0;
static uint32_t s_commandCount = 0;
static int s_lastCommand = -1;
static uint32_t s_lastCommandMs = 0;


// 5 s recorder fed from the same mic frames.
static int16_t* s_rec = nullptr;
static size_t s_recPos = 0;
static bool s_recActive = false;
static int16_t* s_lastRec = nullptr;     // last finished recording (PSRAM)
static size_t s_lastRecSamples = 0;
static String s_lastRecPath;

// ── ESP-SR glue (runs in ESP-SR tasks) ──────────────────────────────────────
static esp_err_t srFill(void* arg, void* out, size_t len, size_t* bytesRead, uint32_t timeoutMs) {
    (void)arg;
    (void)timeoutMs;  // the feed task always waits; it is idle while the mic is off
    size_t got = 0;
    while (got < len) {
        got += xStreamBufferReceive(s_stream, (uint8_t*)out + got, len - got, pdMS_TO_TICKS(50));
        if (s_srStopping && got < len) {  // sr_stop() waits for this task: hand back silence
            memset((uint8_t*)out + got, 0, len - got);
            got = len;
        }
    }
    *bytesRead = got;
    return ESP_OK;
}

static void srEvent(void* arg, sr_event_t event, int commandId, int phraseId) {
    (void)arg;
    SrQueued q{ SrEventKind::WAKE, commandId, phraseId };
    switch (event) {
        case SR_EVENT_WAKEWORD:
            // Mono input: no WAKEWORD_CHANNEL event follows; listen for a command.
            sr_set_mode(SR_MODE_COMMAND);
            q.kind = SrEventKind::WAKE;
            break;
        case SR_EVENT_WAKEWORD_CHANNEL:
            sr_set_mode(SR_MODE_COMMAND);
            q.kind = SrEventKind::WAKE;
            break;
        case SR_EVENT_TIMEOUT:
            sr_set_mode(SR_MODE_WAKEWORD);
            q.kind = SrEventKind::TIMEOUT;
            break;
        case SR_EVENT_COMMAND:
            // One command per wake word.
            sr_set_mode(SR_MODE_WAKEWORD);
            q.kind = SrEventKind::COMMAND;
            break;
        default:
            return;
    }
    if (s_events) xQueueSend(s_events, &q, 0);
}

bool initSrService() {
    // Without models (model partition never flashed) sr_start() would crash
    // in a boot loop before Wi-Fi: check the partition holds data first.
    const esp_partition_t* model =
        esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "model");
    uint32_t head[4] = {0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF};
    if (!model || esp_partition_read(model, 0, head, sizeof(head)) != ESP_OK ||
        (head[0] == 0xFFFFFFFF && head[1] == 0xFFFFFFFF && head[2] == 0xFFFFFFFF && head[3] == 0xFFFFFFFF)) {
        Serial.println("[SR] No speech models in the \"model\" partition (flash with pio run -d firmware/sr -t upload); voice commands off");
        return false;
    }
    // ESP-SR's tasks and buffers need internal RAM, and Wi-Fi keeps
    // allocating it at runtime (the PHY calibration timer aborted with
    // ESP_ERR_NO_MEM when this ran short). Without headroom, run without
    // voice commands instead of crashing in a boot loop.
    const size_t internalFree = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    Serial.printf("[SR] Internal heap before start: %u B\n", (unsigned)internalFree);
    if (internalFree < SR_MIN_INTERNAL_FREE) {
        Serial.println("[SR] Not enough internal RAM; voice commands off");
        s_pendingOverlay = "Voice off: low memory";
        return false;
    }
    s_streamStorage = (uint8_t*)ps_malloc(SR_STREAM_BYTES + 1);
    s_events = xQueueCreate(8, sizeof(SrQueued));
    if (!s_streamStorage || !s_events) {
        Serial.println("[SR] Out of memory");
        return false;
    }
    s_stream = xStreamBufferCreateStatic(SR_STREAM_BYTES, 1, s_streamStorage, &s_streamStruct);
    s_psramBeforeStart = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    const uint32_t t0 = millis();
    const esp_err_t err = startSrEngine();
    s_psramAfterStart = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    s_running = err == ESP_OK;
    Serial.printf("[SR] %s in %lu ms: %u phrases, PSRAM used %u KB, internal heap free %u\n",
                  s_running ? "Ready (say \"Hi ESP\")" : "Start FAILED", (unsigned long)(millis() - t0),
                  (unsigned)SR_COMMAND_COUNT, (unsigned)((s_psramBeforeStart - s_psramAfterStart) / 1024),
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    if (!s_running) s_pendingOverlay = "Voice commands failed";
    return s_running;
}

void srFeedMic(const int16_t* samples, size_t count) {
    if (s_recActive && s_rec) {
        const size_t n = min(count, REC_SAMPLES - s_recPos);
        memcpy(s_rec + s_recPos, samples, n * sizeof(int16_t));
        s_recPos += n;
    }
    if (!s_running || !s_stream) return;
    const size_t bytes = count * sizeof(int16_t);
    const size_t sent = xStreamBufferSend(s_stream, samples, bytes, 0);
    if (sent < bytes) s_droppedBytes += bytes - sent;
}

// ── LEDs ────────────────────────────────────────────────────────────────────
// Lights commands set the base colour (same as /led). Wake and recording
// indications are temporary glows that fade back to whatever base colour
// /led or a lights command set, so they never overwrite it.
static void setUserLeds(uint8_t r, uint8_t g, uint8_t b) {
    const char* error = nullptr;
    setLedColor(-1, r, g, b, &error);
}

static uint32_t s_wakeGlow = 0;  // our glows, so we only end our own
static uint32_t s_recGlow = 0;

static void restoreLeds() {
    if (s_wakeGlow) endLedFlash(s_wakeGlow);
    s_wakeGlow = 0;
}

// ── Actions ─────────────────────────────────────────────────────────────────
static esp_err_t startSrEngine() {
    return sr_start(srFill, nullptr, SR_CHANNELS_MONO, SR_MODE_WAKEWORD, "M",
                    SR_COMMANDS, SR_COMMAND_COUNT, srEvent, nullptr);
}

// The camera needs one contiguous internal DMA buffer (up to 32 KB). With
// ESP-SR running only ~16 KB of internal RAM is left, so stop ESP-SR (it
// frees its internal task stacks and buffers), take the photo and start it
// again (about a second; the wake word is deaf meanwhile).
static constexpr size_t CAMERA_DMA_NEEDED = 36 * 1024;

static bool captureWithSrPaused(uint8_t** jpg, size_t* len) {
    const bool pause = s_running &&
        heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL) < CAMERA_DMA_NEEDED;
    if (pause) {
        s_running = false;  // srFeedMic drops audio while stopped
        s_srStopping = true;
        sr_stop();
        s_srStopping = false;
        vTaskDelay(pdMS_TO_TICKS(50));  // idle tasks free the self-deleted SR task stacks
        if (s_events) xQueueReset(s_events);  // no stale WAKE from the old engine
        s_windowOpen = false;
        Serial.printf("[SR] Paused for the camera: internal DMA largest block %u B\n",
                      (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    }
    const bool ok = captureJpeg(jpg, len, 80);
    if (pause) {
        if (s_stream) xStreamBufferReset(s_stream);
        // A failed restart inside the ESP-SR HAL can abort or delete the
        // calling task, so only restart with the same headroom as at boot.
        const size_t internalFree = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        s_running = internalFree >= SR_MIN_INTERNAL_FREE && startSrEngine() == ESP_OK;
        Serial.printf("[SR] %s after the camera (internal heap before %u B, now %u B)\n",
                      s_running ? "Restarted" : "NOT restarted", (unsigned)internalFree,
                      (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
        if (!s_running) s_pendingOverlay = "Voice off: low memory";
    }
    return ok;
}

static void takePhoto() {
    uint8_t* jpg = nullptr;
    size_t len = 0;
    if (!captureWithSrPaused(&jpg, &len)) {
        char msg[32];
        if (lastCameraError() != 0) snprintf(msg, sizeof(msg), "Camera failed 0x%x", lastCameraError());
        else snprintf(msg, sizeof(msg), "Camera busy");
        showTextOverlay("Photo", msg, 1500);
        return;
    }
    showCameraPreview(jpg, len);
    playCameraClick();
    String path = sdNextName("/photos", "IMG_", ".jpg");
    if (path.length() && sdWriteFile(path, jpg, len)) {
        Serial.printf("[SR] Photo saved: %s (%u bytes)\n", path.c_str(), (unsigned)len);
    } else {
        Serial.println("[SR] Photo not saved (no SD card)");
    }
    free(jpg);
}

#pragma pack(push, 1)
struct WavHeader {
    char riff[4] = { 'R', 'I', 'F', 'F' };
    uint32_t fileSize = 0;
    char wave[4] = { 'W', 'A', 'V', 'E' };
    char fmt[4] = { 'f', 'm', 't', ' ' };
    uint32_t fmtSize = 16;
    uint16_t format = 1;
    uint16_t channels = 1;
    uint32_t sampleRate = SR_SAMPLE_RATE;
    uint32_t byteRate = SR_SAMPLE_RATE * 2;
    uint16_t blockAlign = 2;
    uint16_t bits = 16;
    char data[4] = { 'd', 'a', 't', 'a' };
    uint32_t dataSize = 0;
};
#pragma pack(pop)

static void startRecording() {
    if (!M5.Mic.isRunning() || isPlaybackActive() || isMusicPlaying()) {
        showTextOverlay("Record", "Microphone busy", 1500);
        return;
    }
    if (!s_rec) s_rec = (int16_t*)ps_malloc(REC_SAMPLES * sizeof(int16_t));
    if (!s_rec) return;
    s_recPos = 0;
    s_recActive = true;
    s_recGlow = startLedFlash(40, 0, 0, 6000, 200);  // dim red while recording
    showTextOverlay("Recording", "5 seconds...", 1500);
    Serial.println("[SR] Recording 5 s");
}

static void finishRecording() {
    s_recActive = false;
    if (s_recGlow) endLedFlash(s_recGlow);
    s_recGlow = 0;
    if (s_recPos < SR_SAMPLE_RATE / 5) {  // < 0.2 s: keep the previous recording
        showTextOverlay("Record", "Too short, not saved", 1500);
        return;
    }
    if (!s_lastRec) s_lastRec = (int16_t*)ps_malloc(REC_SAMPLES * sizeof(int16_t));
    if (s_lastRec) {
        memcpy(s_lastRec, s_rec, s_recPos * sizeof(int16_t));
        s_lastRecSamples = s_recPos;
    }
    WavHeader h;
    h.dataSize = s_recPos * sizeof(int16_t);
    h.fileSize = h.dataSize + sizeof(WavHeader) - 8;
    const String path = sdNextName("/recordings", "REC_", ".wav");
    if (path.length() && sdWriteFile2(path, (const uint8_t*)&h, sizeof(h), (const uint8_t*)s_rec, h.dataSize)) {
        s_lastRecPath = path;
        showTextOverlay("Saved", path.c_str(), 1500);
        Serial.printf("[SR] Recording saved: %s\n", path.c_str());
    } else {
        showTextOverlay("Recorded", "No SD card: kept in memory", 1500);
    }
}

// 16 kHz -> 24 kHz (x1.5, linear) into the existing PCM playback path.
static void playRecording() {
    const int16_t* src = s_lastRec;
    size_t samples = s_lastRecSamples;
    uint8_t* file = nullptr;
    if ((!src || samples == 0) && s_lastRecPath.length()) {
        size_t len = 0;
        file = sdReadFile(s_lastRecPath, &len, 2 * 1024 * 1024);
        if (file && len > sizeof(WavHeader)) {
            src = (const int16_t*)(file + sizeof(WavHeader));
            samples = (len - sizeof(WavHeader)) / 2;
        }
    }
    if (!src || samples < 2) {
        free(file);
        showTextOverlay("Play", "No recording yet", 1500);
        return;
    }
    const size_t outSamples = samples * 3 / 2;
    int16_t* out = (int16_t*)ps_malloc(outSamples * sizeof(int16_t));
    if (!out) {
        free(file);
        return;
    }
    for (size_t i = 0; i < outSamples; ++i) {
        const float pos = (float)i * 2.0f / 3.0f;
        const size_t k = (size_t)pos;
        const float f = pos - (float)k;
        const int16_t a = src[k];
        const int16_t b = src[k + 1 < samples ? k + 1 : k];
        out[i] = (int16_t)(a + (b - a) * f);
    }
    free(file);
    const PcmPlaybackResult r = startPcmPlayback((uint8_t*)out, outSamples * sizeof(int16_t),
                                                 String("sr-rec-") + String(millis()), true);
    if (r != PCM_PLAYBACK_OK && r != PCM_PLAYBACK_QUEUED && r != PCM_PLAYBACK_SPEAKER_FAILED) {
        free(out);  // not taken by playback
    }
}

bool srShowSdCard() {
    return sdShowOnScreen();
}

static void runCommand(int id) {
    switch (id) {
        case CMD_TAKE_PHOTO: takePhoto(); break;
        // All moves go through servo_service (clamped to yaw -128..128 and
        // pitch 10..80 degrees).
        case CMD_LOOK_LEFT: servoMove(-40.0f, 25.0f, 40); break;
        case CMD_LOOK_RIGHT: servoMove(40.0f, 25.0f, 40); break;
        case CMD_LOOK_UP: servoMove(0.0f, 60.0f, 40); break;
        case CMD_LOOK_DOWN: servoMove(0.0f, 15.0f, 40); break;
        case CMD_LOOK_FORWARD: servoHome(40); break;
        case CMD_NOD: servoNod(); break;
        case CMD_SHAKE: servoShake(); break;
        case CMD_LIGHTS_ON: setUserLeds(255, 255, 255); break;
        case CMD_LIGHTS_OFF: setUserLeds(0, 0, 0); break;
        case CMD_LIGHTS_RED: setUserLeds(255, 0, 0); break;
        case CMD_LIGHTS_GREEN: setUserLeds(0, 255, 0); break;
        case CMD_LIGHTS_BLUE: setUserLeds(0, 0, 255); break;
        case CMD_RECORD: startRecording(); break;
        case CMD_PLAY_RECORDING: playRecording(); break;
        case CMD_PLAY_MUSIC: musicPlay(); break;
        case CMD_NEXT_SONG: musicNext(); break;
        case CMD_STOP: musicStop(); break;
        case CMD_VOLUME_UP: musicVolumeStep(+1); break;
        case CMD_VOLUME_DOWN: musicVolumeStep(-1); break;
        case CMD_SHOW_SD: srShowSdCard(); break;
        case CMD_MESSAGE:
            if (!requestTouchRecording()) showTextOverlay("Message", "Microphone busy", 1500);
            break;
        default: break;
    }
}

void updateSrService() {
    if (s_pendingOverlay && showTextOverlay("Voice", s_pendingOverlay, 3000)) s_pendingOverlay = nullptr;
    if (s_recActive && s_recPos >= REC_SAMPLES) finishRecording();
    if (s_recActive && !M5.Mic.isRunning()) finishRecording();  // mic stopped (playback)

    SrQueued q;
    while (s_events && xQueueReceive(s_events, &q, 0) == pdTRUE) {
        const uint32_t now = millis();
        switch (q.kind) {
            case SrEventKind::WAKE:
                ++s_wakeCount;
                s_lastWakeMs = now;
                s_windowOpen = true;
                s_windowStartMs = now;
                noteActivity(COMMAND_WINDOW_MS);  // thinking face, wakes deep sleep
                if (!s_recActive) s_wakeGlow = startLedFlash(0, 0, 40, WINDOW_FAILSAFE_MS, 300);  // soft blue
                Serial.println("[SR] Wake word");
                break;
            case SrEventKind::TIMEOUT:
                s_windowOpen = false;
                restoreLeds();
                Serial.println("[SR] No command (timeout)");
                break;
            case SrEventKind::COMMAND:
                s_windowOpen = false;
                restoreLeds();
                if (q.command < 0 || q.command >= CMD_COUNT) break;
                ++s_commandCount;
                s_lastCommand = q.command;
                s_lastCommandMs = now;
                Serial.printf("[SR] Command %d \"%s\" (phrase %d)\n", q.command, commandName(q.command), q.phrase);
                noteActivity(1500);
                showTextOverlay("Voice", commandName(q.command), 1500);
                runCommand(q.command);
                break;
        }
    }
    // The MultiNet timeout counts audio, not time: if the mic stopped (voice
    // playback, music) the window would stay in command mode and later run a
    // command without a wake word. Feed silence instead, so MultiNet times
    // out the normal way (TIMEOUT event, its state reset by the library).
    if (s_windowOpen && !M5.Mic.isRunning() && s_stream) {
        static const int16_t silence[512] = {};
        for (int i = 0; i < 16 && xStreamBufferSpacesAvailable(s_stream) >= sizeof(silence); ++i) {
            xStreamBufferSend(s_stream, silence, sizeof(silence), 0);
        }
    }
    // Last resort if no TIMEOUT arrives at all.
    if (s_windowOpen && millis() - s_windowStartMs > WINDOW_FAILSAFE_MS) {
        s_windowOpen = false;
        sr_set_mode(SR_MODE_WAKEWORD);
        restoreLeds();
        Serial.println("[SR] Command window closed by failsafe");
    }
}

void getSrStatus(JsonDocument& doc) {
    doc["enabled"] = s_running;
    doc["wake_word"] = "Hi ESP";
    doc["listening_for_command"] = s_windowOpen;
    doc["mic_running"] = M5.Mic.isRunning();
    doc["wake_count"] = s_wakeCount;
    doc["command_count"] = s_commandCount;
    if (s_lastWakeMs) doc["last_wake_age_ms"] = millis() - s_lastWakeMs;
    if (s_lastCommand >= 0) {
        doc["last_command"] = commandName(s_lastCommand);
        doc["last_command_id"] = s_lastCommand;
        doc["last_command_age_ms"] = millis() - s_lastCommandMs;
    }
    doc["psram_used_kb"] = (uint32_t)((s_psramBeforeStart - s_psramAfterStart) / 1024);
    doc["dropped_audio_bytes"] = s_droppedBytes;
    doc["recording"] = s_recActive;
    if (s_lastRecPath.length()) doc["last_recording"] = s_lastRecPath;
    JsonArray cmds = doc["commands"].to<JsonArray>();
    for (const sr_cmd_t& c : SR_COMMANDS) cmds.add(c.str);
}
#endif
