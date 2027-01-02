#include <M5Unified.h>
#include <math.h>
#include <queue>
#include "playback_service.h"
#include "audio_download.h"
#include "config_loader.h"
#include "face_service.h"
#include "wav_parser.h"
#include "audio_gate.h"
#include "audio_volume.h"
#include "camera_service.h"
#include "mic_service.h"
#include "music_player.h"
#include "pcm_stream_service.h"
#include "outbound_service.h"

struct PlaybackRuntimeState {
    size_t lipSyncOffset = 0;
    unsigned long lastLipMs = 0;
    size_t pcmOffset = 0;
    size_t pcmSize = 0;
    uint32_t sampleRate = 24000;
    uint16_t bytesPerFrame = 2;
    bool currentIsPcm = false;
    String pcmSessionId = "";
    bool pcmFinalSegment = false;
    PcmOrigin pcmOrigin = PcmOrigin::DIRECT;
    uint32_t pcmGeneration = 0;
};

static PlaybackRuntimeState s_playbackState;
static std::priority_queue<AudioTask> s_audioQueue;
static bool s_isPlaying = false;
static uint8_t* s_currentAudioData = nullptr;
static size_t s_currentAudioSize = 0;
static unsigned long s_playbackDeadlineMs = 0;
static unsigned long s_playbackStartMs = 0;
static bool s_micResumeRequested = false;
static String s_lastPlayedVoiceId = "";
static uint32_t s_nextAudioSequence = 0;

#define LIPSYNC_INTERVAL_MS   50
#define LIPSYNC_CHUNK_SAMPLES 1024
#define PCM_SAMPLE_RATE       24000
#define PCM_BYTES_PER_SAMPLE  2
#define MAX_PCM_BYTES         (2 * 1024 * 1024)
#define MAX_QUEUED_PCM_BYTES  (2 * 1024 * 1024)
#define SPEAKER_PLAYBACK_CHANNEL 0
#define MAX_AUDIO_QUEUE_DEPTH 16
#define DOWNLOAD_WATCHDOG_MS 60000

// ── FreeRTOS: URLをCore 0に渡すキュー
//    StringはFreeRTOSキューに乗せられないのでchar配列で渡す
#define MAX_URL_LEN 256
static QueueHandle_t s_downloadQueue = nullptr;

struct PcmBuffer {
    uint8_t* data;
    size_t size;
    String sessionId;
    bool finalSegment;
    PcmOrigin origin;
    uint32_t generation;
};

struct DownloadedAudio {
    uint8_t* data;
    size_t size;
    bool success;
};

static std::queue<PcmBuffer> s_pcmQueue;
static size_t s_pcmQueuedBytes = 0;
static QueueHandle_t s_downloadCompleteQueue = nullptr;
static TaskHandle_t s_downloadTaskHandle = nullptr;
static bool s_downloadInFlight = false;
static unsigned long s_downloadStartedMs = 0;
static unsigned long s_lastSpeakerEndMs = 0;
// Audio diary only (s_lastSpeakerEndMs above sets the pause between lines and
// does not see every end). 0: never; also written by the PCM stream task.
static volatile uint32_t s_speakerEndedMs = 0;
// What prepareSpeakerPlayback() found just before switching the speaker on.
static bool s_micWasOn = false;
static uint32_t s_msSinceMic = UINT32_MAX;
static uint32_t s_msSinceSpeakerEnd = UINT32_MAX;
static uint8_t* s_stagedPcmData = nullptr;
static size_t s_stagedPcmSize = 0;
static size_t s_stagedPcmCapacity = 0;
static String s_stagedPcmSessionId = "";
static long s_stagedPcmNextSeq = 0;
static PcmOrigin s_stagedPcmOrigin = PcmOrigin::DIRECT;
static uint32_t s_stagedPcmGeneration = 0;

void noteSpeakerEnded() {
    const uint32_t now = millis();
    s_speakerEndedMs = now ? now : 1;
}

static uint32_t msSinceSpeakerEnded() {
    const uint32_t ended = s_speakerEndedMs;
    return ended ? millis() - ended : UINT32_MAX;
}

static void processAudioQueue();
static bool notifyPlaybackFinished();

static TaskHandle_t s_playbackLoopTask = nullptr;
static volatile bool s_tonePlaying = false;
static volatile bool s_toneStopRequested = false;

bool isToneTrackPlaying() { return s_tonePlaying; }

bool yieldToneTrack(uint32_t waitMs) {
    if (!s_tonePlaying) return true;
    if (xTaskGetCurrentTaskHandle() == s_playbackLoopTask) {
        if (!audioGateEnter("tone-stop", 200)) return false;
        M5.Speaker.stop();
        audioGateLeave("tone-stop");
        notifyPlaybackFinished();
        return !s_tonePlaying;
    }
    s_toneStopRequested = true;  // updatePlayback() does it
    const uint32_t start = millis();
    while (s_tonePlaying && millis() - start < waitMs) vTaskDelay(pdMS_TO_TICKS(10));
    return !s_tonePlaying;
}
static void clearStagedPcmPlayback();

static bool publishDownloadResult(const DownloadedAudio& completed) {
    if (!s_downloadCompleteQueue) {
        return false;
    }
    // A single download is allowed in flight. Preserve its only completion
    // event so the main loop can always clear s_downloadInFlight.
    return xQueueSend(s_downloadCompleteQueue, &completed, portMAX_DELAY) == pdTRUE;
}

static bool hasPendingPlaybackWork() {
    return s_downloadInFlight || !s_audioQueue.empty() || !s_pcmQueue.empty() || isPcmStreamActive();
}

void clearQueuedPcmPlayback() {
    while (!s_pcmQueue.empty()) {
        PcmBuffer dropped = s_pcmQueue.front();
        s_pcmQueue.pop();
        free(dropped.data);
    }
    s_pcmQueuedBytes = 0;
    clearStagedPcmPlayback();
    Serial.println("[PCM] Queue cleared");
}

static void clearStagedPcmPlayback() {
    if (s_stagedPcmData) {
        free(s_stagedPcmData);
    }
    s_stagedPcmData = nullptr;
    s_stagedPcmSize = 0;
    s_stagedPcmCapacity = 0;
    s_stagedPcmSessionId = "";
    s_stagedPcmNextSeq = 0;
    s_stagedPcmGeneration = 0;
}

void clearQueuedPcmSession(const String& sessionId, PcmOrigin origin, uint32_t generation) {
    if (sessionId.isEmpty()) return;
    const size_t count = s_pcmQueue.size();
    for (size_t i = 0; i < count; ++i) {
        PcmBuffer buffer = s_pcmQueue.front();
        s_pcmQueue.pop();
        if (buffer.sessionId == sessionId && buffer.origin == origin && buffer.generation == generation) {
            s_pcmQueuedBytes -= buffer.size;
            free(buffer.data);
        } else {
            s_pcmQueue.push(buffer);
        }
    }
    if (s_stagedPcmSessionId == sessionId && s_stagedPcmOrigin == origin &&
        s_stagedPcmGeneration == generation) clearStagedPcmPlayback();
}

static bool pcmGenerationCurrent(PcmOrigin origin, uint32_t generation) {
    return origin == PcmOrigin::DIRECT || isOutboundGenerationCurrent(generation);
}

void clearStaleOutboundPcm() {
    const size_t count = s_pcmQueue.size();
    for (size_t i = 0; i < count; ++i) {
        PcmBuffer buffer = s_pcmQueue.front();
        s_pcmQueue.pop();
        if (!pcmGenerationCurrent(buffer.origin, buffer.generation)) {
            s_pcmQueuedBytes -= buffer.size;
            free(buffer.data);
        } else {
            s_pcmQueue.push(buffer);
        }
    }
    if (s_stagedPcmData && !pcmGenerationCurrent(s_stagedPcmOrigin, s_stagedPcmGeneration)) {
        clearStagedPcmPlayback();
    }
}

static bool reserveStagedPcm(size_t requiredSize) {
    if (requiredSize <= s_stagedPcmCapacity) {
        return true;
    }

    size_t newCapacity = s_stagedPcmCapacity ? s_stagedPcmCapacity : (128 * 1024);
    while (newCapacity < requiredSize) {
        if (newCapacity > MAX_PCM_BYTES / 2) {
            newCapacity = MAX_PCM_BYTES;
            break;
        }
        newCapacity *= 2;
    }
    if (newCapacity < requiredSize || newCapacity > MAX_PCM_BYTES) {
        return false;
    }

    uint8_t* newData = (uint8_t*)ps_malloc(newCapacity);
    if (!newData) {
        return false;
    }
    if (s_stagedPcmData && s_stagedPcmSize > 0) {
        memcpy(newData, s_stagedPcmData, s_stagedPcmSize);
    }
    if (s_stagedPcmData) {
        free(s_stagedPcmData);
    }
    s_stagedPcmData = newData;
    s_stagedPcmCapacity = newCapacity;
    return true;
}

static bool enqueuePcmBuffer(uint8_t* pcmData, size_t pcmSize, const String& sessionId, bool finalSegment,
                             PcmOrigin origin, uint32_t generation = 0) {
    if (pcmSize > MAX_QUEUED_PCM_BYTES - s_pcmQueuedBytes) {
        Serial.println("[PCM] Queue full");
        return false;
    }
    s_pcmQueue.push({pcmData, pcmSize, sessionId, finalSegment, origin, generation});
    s_pcmQueuedBytes += pcmSize;
    Serial.printf("[PCM] Queued segment: session=%s bytes=%u queued=%u final=%s\n",
                  sessionId.c_str(), (unsigned)pcmSize,
                  (unsigned)s_pcmQueuedBytes, finalSegment ? "true" : "false");
    return true;
}

static void releaseCurrentPlaybackBuffer() {
    if (!s_currentAudioData) {
        return;
    }
    Serial.printf("[PLAY] Releasing playback buffer: bytes=%u speakerPlaying=%s\n",
                  (unsigned)s_currentAudioSize,
                  M5.Speaker.isPlaying() ? "true" : "false");
    free(s_currentAudioData);
    s_currentAudioData = nullptr;
    s_currentAudioSize = 0;
}

// CoreS3 speaker amp (AW88298). M5.Speaker.begin() powers it up over I2C
// BEFORE the I2S clocks run (they only start with the first samples), and now
// and then the amp then plays a whole line crackling, or nothing at all
// (23-dic: random line, either robot, clean WAV, nothing else in the log).
// Fix: once the clocks run, switch its I2S input off and on again so it
// locks onto the running clock. The lines start with 150-200 ms of silence,
// so the ~40 ms this takes cut nothing that is heard.
static constexpr uint8_t kAw88298Addr = 0x36;
static constexpr uint32_t kAmpI2cHz = 400000;
static constexpr uint32_t kAmpRearmDelayMs = 40;
static bool s_ampNeedsRearm = false;
// 0x01 and 0x0C as the last re-arm found them, before rewriting the registers
// (0xFFFF: no re-arm for this play). Only for the audio diary.
static uint16_t s_ampPreSysst = 0xFFFF;
static uint16_t s_ampPreLevel = 0xFFFF;

static uint16_t aw88298ReadReg(uint8_t reg) {
    uint8_t buf[2] = {0xFF, 0xFF};
    if (!M5.In_I2C.readRegister(kAw88298Addr, reg, buf, 2, kAmpI2cHz)) return 0xFFFF;
    return (uint16_t)((buf[0] << 8) | buf[1]);  // big-endian
}

static void aw88298WriteReg(uint8_t reg, uint16_t value) {
    const uint8_t buf[2] = {(uint8_t)(value >> 8), (uint8_t)(value & 0xFF)};
    M5.In_I2C.writeRegister(kAw88298Addr, reg, buf, 2, kAmpI2cHz);
}

static void rearmSpeakerAmpIfStarted(const char* tag) {
    s_ampPreSysst = 0xFFFF;
    s_ampPreLevel = 0xFFFF;
    if (!s_ampNeedsRearm) return;
    s_ampNeedsRearm = false;
    // Same test as M5Unified's CoreS3 amp callback: the board may be detected as
    // CoreS3, CoreS3SE or StackChan, all with the AW88298 on these pins.
    if (M5.Speaker.config().pin_bck != GPIO_NUM_34) return;
    vTaskDelay(pdMS_TO_TICKS(kAmpRearmDelayMs));  // the speaker task starts I2S now
    if (!M5.Speaker.isRunning()) return;
    const uint16_t before = aw88298ReadReg(0x01);  // SYSST, for the log
    const uint16_t lvlBefore = aw88298ReadReg(0x0C);  // should already be 0x0064
    s_ampPreSysst = before;
    s_ampPreLevel = lvlBefore;
    aw88298WriteReg(0x04, 0x4000);  // I2SEN=0 (as M5Unified does on end)
    vTaskDelay(pdMS_TO_TICKS(2));
    // Write again the whole set M5Unified writes on begin (_speaker_enabled_cb_cores3):
    // 24-dic one start played crackling and far too loud with only the 0x04 toggle,
    // as if a register had been written wrong. 0x0C is the amp's own fixed level
    // (M5Unified's value); the volume the person sets is M5.Speaker.setVolume.
    static constexpr uint8_t kRateTbl[] = {4, 5, 6, 8, 10, 11, 15, 20, 22, 44};
    size_t reg06 = 0;
    const size_t rate = (M5.Speaker.config().sample_rate + 1102) / 2205;
    while (rate > kRateTbl[reg06] && ++reg06 < sizeof(kRateTbl)) {}
    reg06 |= 0x14C0;  // I2SBCK=0 (BCK mode 16*2)
    aw88298WriteReg(0x61, 0x0673);  // boost mode disabled
    aw88298WriteReg(0x05, 0x0008);  // RMSE=0 HAGCE=0 HDCCE=0 HMUTE=0
    aw88298WriteReg(0x06, (uint16_t)reg06);
    aw88298WriteReg(0x0C, 0x0064);  // amp level, as M5Unified (full)
    aw88298WriteReg(0x04, 0x4040);  // I2SEN=1 AMPPD=0 PWDN=0 (as M5Unified does on begin)
    vTaskDelay(pdMS_TO_TICKS(5));
    const uint16_t after = aw88298ReadReg(0x01);
    Serial.printf("[PLAY] Amp re-armed (%s) sysst=0x%04X -> 0x%04X lvl=0x%04X\n", tag,
                  (unsigned)before, (unsigned)after, (unsigned)lvlBefore);
}

// Audio diary (GET /audio/log): the last plays with the volumes and the amp
// registers at their start and end, to catch the rare line that plays crackling
// and at full level when no serial log is attached. Main loop only: it reads the
// amp over I2C, and the HTTP handlers that print it run there too.
// A register shown as 0xFFFF could not be read (or the board has no AW88298).
static constexpr size_t kAudioLogSize = 40;
static constexpr uint8_t kAudioLogStartRegs[] = {0x01, 0x04, 0x05, 0x06, 0x0C, 0x61};
static constexpr uint8_t kAudioLogEndRegs[] = {0x01, 0x04, 0x06, 0x0C, 0x61};
struct AudioLogEntry {
    uint32_t startMs;
    uint32_t endMs;
    uint32_t bytes;
    uint32_t offset;
    uint32_t sampleRate;
    uint16_t preSysst;  // 0x01 before the re-arm
    uint16_t preLevel;  // 0x0C before the re-arm
    uint16_t startRegs[sizeof(kAudioLogStartRegs)];
    uint16_t endRegs[sizeof(kAudioLogEndRegs)];
    char tag[8];
    uint8_t channels;
    uint8_t bits;
    uint8_t align;  // data pointer & 3
    bool speakerBegun;  // Speaker.begin() ran for this play
    bool micWasOn;      // the mic had to be stopped for this play
    uint32_t msSinceMic;         // since the mic stopped, whoever stopped it
    uint32_t msSinceSpeakerEnd;  // both as the speaker starts; UINT32_MAX: never
    uint8_t startVolume;
    uint8_t startChannelVolume;
    uint8_t endVolume;
    uint8_t test;       // number in the audio test (audio_test.h); 0: not a test
    bool testAfterMic;  // its case: "mic" or "nomic"
    bool ended;
};
static AudioLogEntry s_audioLog[kAudioLogSize];
static size_t s_audioLogNext = 0;
static size_t s_audioLogCount = 0;
static AudioLogEntry* s_audioLogOpen = nullptr;
static uint8_t s_audioLogTest = 0;
static bool s_audioLogTestAfterMic = false;

void setAudioLogTest(uint8_t number, bool afterMic) {
    s_audioLogTest = number;
    s_audioLogTestAfterMic = afterMic;
}

static void audioLogReadRegs(const uint8_t* regs, uint16_t* values, size_t count) {
    const bool hasAmp = M5.Speaker.config().pin_bck == GPIO_NUM_34;  // as in the re-arm above
    for (size_t i = 0; i < count; ++i) values[i] = hasAmp ? aw88298ReadReg(regs[i]) : 0xFFFF;
}

static void audioLogStart(const char* tag, uint16_t channels, uint16_t bits, bool speakerBegun) {
    AudioLogEntry& e = s_audioLog[s_audioLogNext];
    s_audioLogNext = (s_audioLogNext + 1) % kAudioLogSize;
    if (s_audioLogCount < kAudioLogSize) ++s_audioLogCount;
    e = {};
    e.startMs = millis();
    strlcpy(e.tag, tag, sizeof(e.tag));
    e.bytes = s_playbackState.pcmSize;
    e.offset = s_playbackState.pcmOffset;
    e.sampleRate = s_playbackState.sampleRate;
    e.channels = (uint8_t)channels;
    e.bits = (uint8_t)bits;
    e.align = (uint8_t)((uintptr_t)(s_currentAudioData + s_playbackState.pcmOffset) & 3);
    e.speakerBegun = speakerBegun;
    e.test = s_audioLogTest;
    e.testAfterMic = s_audioLogTestAfterMic;
    e.micWasOn = s_micWasOn;
    e.msSinceMic = s_msSinceMic;
    e.msSinceSpeakerEnd = s_msSinceSpeakerEnd;
    e.preSysst = s_ampPreSysst;
    e.preLevel = s_ampPreLevel;
    e.startVolume = M5.Speaker.getVolume();
    e.startChannelVolume = M5.Speaker.getChannelVolume(SPEAKER_PLAYBACK_CHANNEL);
    audioLogReadRegs(kAudioLogStartRegs, e.startRegs, sizeof(kAudioLogStartRegs));
    s_audioLogOpen = &e;
}

// Call before Speaker.end(). Only the first call for each play counts: the end
// is retried while the audio gate is busy.
static void audioLogEnd() {
    if (!s_audioLogOpen) return;
    AudioLogEntry& e = *s_audioLogOpen;
    s_audioLogOpen = nullptr;
    e.endMs = millis();
    e.endVolume = M5.Speaker.getVolume();
    audioLogReadRegs(kAudioLogEndRegs, e.endRegs, sizeof(kAudioLogEndRegs));
    e.ended = true;
}

bool writeAudioLogJson(String& out) {
    static constexpr size_t kMaxEntryJson = 640;
    out = "";
    // One block (PSRAM once over 4 KB); the appends below never grow it.
    if (!out.reserve(64 + s_audioLogCount * kMaxEntryJson)) return false;
    char buf[kMaxEntryJson];
    snprintf(buf, sizeof(buf), "{\"uptime_ms\":%lu,\"count\":%u,\"plays\":[",
             (unsigned long)millis(), (unsigned)s_audioLogCount);
    out += buf;
    for (size_t i = 0; i < s_audioLogCount; ++i) {  // oldest first
        const AudioLogEntry& e =
            s_audioLog[(s_audioLogNext + kAudioLogSize - s_audioLogCount + i) % kAudioLogSize];
        const uint16_t* r = e.startRegs;
        snprintf(buf, sizeof(buf),
                 "%s{\"start_ms\":%lu,\"type\":\"%s\",\"bytes\":%lu,\"offset\":%lu,\"rate\":%lu,"
                 "\"channels\":%u,\"bits\":%u,\"align\":%u,\"begun\":%s,"
                 "\"mic_was_on\":%s,\"ms_since_mic\":%lu,\"ms_since_spk_end\":%lu,"
                 "\"test\":%u,\"test_case\":\"%s\",\"vol\":%u,\"ch_vol\":%u,"
                 "\"pre_sysst\":\"0x%04X\",\"pre_lvl\":\"0x%04X\","
                 "\"r01\":\"0x%04X\",\"r04\":\"0x%04X\",\"r05\":\"0x%04X\","
                 "\"r06\":\"0x%04X\",\"r0C\":\"0x%04X\",\"r61\":\"0x%04X\",\"end\":",
                 i ? "," : "", (unsigned long)e.startMs, e.tag, (unsigned long)e.bytes,
                 (unsigned long)e.offset, (unsigned long)e.sampleRate, e.channels, e.bits, e.align,
                 e.speakerBegun ? "true" : "false", e.micWasOn ? "true" : "false",
                 (unsigned long)e.msSinceMic, (unsigned long)e.msSinceSpeakerEnd,
                 e.test, e.test == 0 ? "" : e.testAfterMic ? "mic" : "nomic",
                 e.startVolume, e.startChannelVolume,
                 e.preSysst, e.preLevel,
                 r[0], r[1], r[2], r[3], r[4], r[5]);
        out += buf;
        if (!e.ended) {  // still playing
            out += "null}";
            continue;
        }
        r = e.endRegs;
        snprintf(buf, sizeof(buf),
                 "{\"ms\":%lu,\"vol\":%u,\"r01\":\"0x%04X\",\"r04\":\"0x%04X\","
                 "\"r06\":\"0x%04X\",\"r0C\":\"0x%04X\",\"r61\":\"0x%04X\"}}",
                 (unsigned long)e.endMs, e.endVolume, r[0], r[1], r[2], r[3], r[4]);
        out += buf;
    }
    out += "]}";
    return true;
}

static bool prepareSpeakerPlayback() {
    // Voice from Claude (and other PCM/WAV) always wins over SD music.
    musicYieldSpeaker();
    s_micWasOn = M5.Mic.isRunning();
    if (s_micWasOn) {
        M5.Mic.end();
        noteMicStopped();
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    if (s_lastSpeakerEndMs != 0) {
        unsigned long elapsed = millis() - s_lastSpeakerEndMs;
        if (elapsed < 100) {
            vTaskDelay(pdMS_TO_TICKS(100 - elapsed));
        }
    }
    s_msSinceMic = msSinceMicStopped();
    s_msSinceSpeakerEnd = msSinceSpeakerEnded();
    if (!M5.Speaker.isRunning()) {
        if (!M5.Speaker.begin()) {
            Serial.println("[PLAY] Speaker.begin failed");
            return false;
        }
        s_ampNeedsRearm = true;
    }
    M5.Speaker.setVolume(getAudioVolume());
    return M5.Speaker.isRunning();
}

static bool endSpeakerPlayback() {
    if (audioGateEnter("speaker-end", 500)) {
        if (M5.Speaker.isRunning()) {
            M5.Speaker.end();
            noteSpeakerEnded();
            s_ampNeedsRearm = false;
            s_lastSpeakerEndMs = millis();
            vTaskDelay(pdMS_TO_TICKS(50));
        }
        audioGateLeave("speaker-end");
        return true;
    } else {
        Serial.println("[PLAY] Audio gate busy; skipped speaker end");
        return false;
    }
}

// ════════════════════════════════════════
//  ダウンロードタスク（loop()とは別タスクで動く）
//  loop()をブロックしないための分離
// ════════════════════════════════════════
static void downloadTask(void* arg) {
    char url[MAX_URL_LEN];
    for (;;) {
        if (xQueueReceive(s_downloadQueue, url, portMAX_DELAY) != pdTRUE) continue;

        uint8_t* data = nullptr;
        size_t   size = 0;

        bool success = downloadVoice(String(url), &data, &size);
        DownloadedAudio completed = {data, size, success};
        if (!publishDownloadResult(completed)) {
            Serial.println("[DOWNLOAD] Completion queue unavailable");
            if (data) {
                free(data);
            }
            continue;
        }

        if (success) {
            Serial.printf("[DOWNLOAD] Ready: %u bytes\n", (unsigned)size);
        } else {
            Serial.println("[DOWNLOAD] Failed");
        }
    }
}

// ════════════════════════════════════════
//  初期化（setup()から呼ぶ）
// ════════════════════════════════════════
void initPlayback() {
    s_playbackLoopTask = xTaskGetCurrentTaskHandle();  // setup() and loop() are one task
    s_downloadQueue = xQueueCreate(4, sizeof(char) * MAX_URL_LEN);
    s_downloadCompleteQueue = xQueueCreate(1, sizeof(DownloadedAudio));
    if (!s_downloadQueue || !s_downloadCompleteQueue) {
        Serial.println("[PLAY] Failed to create playback queues");
        if (s_downloadQueue) {
            vQueueDelete(s_downloadQueue);
            s_downloadQueue = nullptr;
        }
        if (s_downloadCompleteQueue) {
            vQueueDelete(s_downloadCompleteQueue);
            s_downloadCompleteQueue = nullptr;
        }
        return;
    }
#if STACKCHAN_SR_ENABLED
    // Voice build: ESP-SR leaves almost no internal RAM (the camera and the
    // MP3 decoder need a few KB of it), so this 8 KB stack lives in PSRAM.
    // Safe because this task never touches flash (no SPIFFS/NVS/OTA): a
    // PSRAM stack must not be in use while the flash cache is disabled.
    BaseType_t created = xTaskCreatePinnedToCoreWithCaps(downloadTask, "downloadTask", 8192, nullptr, 1,
                                                         &s_downloadTaskHandle, 1,
                                                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#else
    BaseType_t created = xTaskCreatePinnedToCore(
        downloadTask,
        "downloadTask",
        8192,
        nullptr,
        1,
        &s_downloadTaskHandle,
        1   // Core 1
    );
#endif
    if (created != pdPASS) {
        Serial.println("[PLAY] Failed to create download task");
        vQueueDelete(s_downloadQueue);
        vQueueDelete(s_downloadCompleteQueue);
        s_downloadQueue = nullptr;
        s_downloadCompleteQueue = nullptr;
        s_downloadTaskHandle = nullptr;
        return;
    }
    Serial.println("[PLAY] Download task started on Core 1");
    logAudioMemory("play-init");
}

// ════════════════════════════════════════
//  再生リクエスト受付（ノンブロッキング）
//  enqueueAudioTask()から呼ばれる
// ════════════════════════════════════════
static bool startPlayback(const AudioTask& task) {
    if (!s_downloadQueue || !s_downloadCompleteQueue || !s_downloadTaskHandle) {
        Serial.println("[PLAY] Download pipeline not initialized");
        return false;
    }
    if (s_downloadInFlight) {
        Serial.println("[PLAY] Download already in flight");
        return false;
    }
    char url[MAX_URL_LEN];
    task.voice_url.toCharArray(url, MAX_URL_LEN);
    if (xQueueSend(s_downloadQueue, url, 0) != pdTRUE) {
        Serial.printf("[PLAY] Download queue full; dropped: %s\n", url);
        return false;
    }
    s_downloadInFlight = true;
    s_downloadStartedMs = millis();
    setFaceExpression(FACE_THINKING);
    Serial.printf("[PLAY] Queued for download: %s\n", url);
    return true;
}

// ════════════════════════════════════════
//  ダウンロード完了チェック → Speaker起動
//  loop()から毎回呼ぶ（Core 1でSpeaker操作するために分離）
// ════════════════════════════════════════
static bool startDownloadedWavPlayback(uint8_t* wavData, size_t wavSize) {
    WavInfo wavInfo;
    if (!parseWavInfo(wavData, wavSize, &wavInfo)) {
        Serial.println("[PLAY] Refusing invalid WAV");
        free(wavData);
        setFaceExpression(FACE_IDLE);
        return false;
    }

    releaseCurrentPlaybackBuffer();
    s_currentAudioData = wavData;
    s_currentAudioSize = wavSize;
    s_playbackState.pcmOffset = wavInfo.dataOffset;
    s_playbackState.pcmSize = wavInfo.dataSize;
    s_playbackState.sampleRate = wavInfo.sampleRate;
    s_playbackState.bytesPerFrame = (wavInfo.channels * wavInfo.bitsPerSample) / 8;

    // 再生時間 + 2秒のデッドライン
    const float bytes_per_sec = (float)s_playbackState.sampleRate * (float)s_playbackState.bytesPerFrame;
    s_playbackDeadlineMs = millis() +
        (unsigned long)((s_playbackState.pcmSize / bytes_per_sec) * 1000.0f) + 2000;

    if (!audioGateEnter("wav-play", 1000)) {
        Serial.println("[PLAY] Audio gate busy; dropped WAV playback");
        releaseCurrentPlaybackBuffer();
        setFaceExpression(FACE_IDLE);
        return false;
    }

    // マイク停止 → スピーカー起動
    if (!prepareSpeakerPlayback()) {
        Serial.println("[PLAY] Speaker prepare failed");
        releaseCurrentPlaybackBuffer();
        setFaceExpression(FACE_IDLE);
        audioGateLeave("wav-play");
        return false;
    }
    Serial.println("[PLAY] Mic stopped");
    bool ok = M5.Speaker.playRaw(
        (const int16_t*)(s_currentAudioData + s_playbackState.pcmOffset),
        s_playbackState.pcmSize / sizeof(int16_t),
        s_playbackState.sampleRate,
        false,
        1,
        SPEAKER_PLAYBACK_CHANNEL,
        true
    );
    if (!ok) {
        Serial.println("[PLAY] Speaker rejected WAV playRaw");
        releaseCurrentPlaybackBuffer();
        setFaceExpression(FACE_IDLE);
        audioGateLeave("wav-play");
        return false;
    }
    const bool speakerBegun = s_ampNeedsRearm;
    rearmSpeakerAmpIfStarted("wav");
    audioLogStart("wav", wavInfo.channels, wavInfo.bitsPerSample, speakerBegun);
    setFaceExpression(FACE_PLAYING);

    s_playbackState.lipSyncOffset = s_playbackState.pcmOffset;
    s_playbackState.lastLipMs     = 0;
    s_isPlaying     = true;
    s_playbackState.currentIsPcm = false;
    s_playbackState.pcmSessionId = "";
    s_playbackState.pcmFinalSegment = false;
    clearQueuedPcmPlayback();
    s_playbackStartMs  = millis();
    Serial.println("[PLAY] Speaker started");
    logAudioMemory("wav-start");
    audioGateLeave("wav-play");
    return true;
}

static void checkPendingPlayback() {
    if (s_isPlaying || isCameraSessionActive() || !s_downloadCompleteQueue) {
        return;
    }

    DownloadedAudio completed = {};
    if (xQueueReceive(s_downloadCompleteQueue, &completed, 0) != pdTRUE) {
        return;
    }
    s_downloadInFlight = false;
    s_downloadStartedMs = 0;
    if (!completed.success || !startDownloadedWavPlayback(completed.data, completed.size)) {
        setFaceExpression(FACE_IDLE);
        processAudioQueue();
        if (!s_isPlaying && !hasPendingPlaybackWork()) {
            s_micResumeRequested = true;
        }
    }
}

PcmPlaybackResult startPcmPlayback(uint8_t* pcmData, size_t pcmSize, const String& sessionId, bool finalSegment,
                                 PcmOrigin origin, uint32_t generation) {
    clearStaleOutboundPcm();
    if (!pcmGenerationCurrent(origin, generation)) return PCM_PLAYBACK_INVALID;
    if (!pcmData || pcmSize == 0) {
        Serial.println("[PCM] Empty body");
        return PCM_PLAYBACK_INVALID;
    }
    if (sessionId.length() == 0) {
        Serial.println("[PCM] Missing session id");
        return PCM_PLAYBACK_INVALID;
    }
    if ((pcmSize % PCM_BYTES_PER_SAMPLE) != 0 || pcmSize > MAX_PCM_BYTES) {
        Serial.printf("[PCM] Invalid size: %u\n", (unsigned)pcmSize);
        return PCM_PLAYBACK_INVALID;
    }
    if (!sessionId.startsWith(TONE_TRACK_SESSION)) yieldToneTrack();
    musicYieldSpeaker(2000);  // voice/camera win over SD music; still playing -> busy
    if (
        s_isPlaying || isPcmStreamActive() || isCameraSessionActive()
        || M5.Speaker.isPlaying() || isMusicPlaying()
    ) {
        if (s_playbackState.currentIsPcm && sessionId == s_playbackState.pcmSessionId &&
            origin == s_playbackState.pcmOrigin && generation == s_playbackState.pcmGeneration &&
            enqueuePcmBuffer(pcmData, pcmSize, sessionId, finalSegment, origin, generation)) {
            return PCM_PLAYBACK_QUEUED;
        }
        Serial.printf("[PCM] Busy; refusing segment session=%s current=%s\n",
                      sessionId.c_str(), s_playbackState.pcmSessionId.c_str());
        return PCM_PLAYBACK_BUSY;
    }

    if (!s_pcmQueue.empty() && (s_pcmQueue.front().sessionId != sessionId || s_pcmQueue.front().origin != origin ||
                              s_pcmQueue.front().generation != generation)) {
        clearQueuedPcmPlayback();
    }

    releaseCurrentPlaybackBuffer();

    s_currentAudioData = pcmData;
    s_currentAudioSize = pcmSize;
    s_playbackState.pcmOffset = 0;
    s_playbackState.pcmSize = pcmSize;
    s_playbackState.sampleRate = PCM_SAMPLE_RATE;
    s_playbackState.bytesPerFrame = PCM_BYTES_PER_SAMPLE;

    const float bytes_per_sec = (float)PCM_SAMPLE_RATE * (float)PCM_BYTES_PER_SAMPLE;
    s_playbackDeadlineMs = millis() +
        (unsigned long)((pcmSize / bytes_per_sec) * 1000.0f) + 2000;

    if (!audioGateEnter("pcm-play", 1000)) {
        Serial.println("[PCM] Audio gate busy; dropped PCM playback");
        free(s_currentAudioData);
        s_currentAudioData = nullptr;
        s_currentAudioSize = 0;
        s_playbackState.pcmSize = 0;
        setFaceExpression(FACE_IDLE);
        s_micResumeRequested = true;
        return PCM_PLAYBACK_SPEAKER_FAILED;
    }

    if (!prepareSpeakerPlayback()) {
        Serial.println("[PCM] Speaker prepare failed");
        free(s_currentAudioData);
        s_currentAudioData = nullptr;
        s_currentAudioSize = 0;
        s_playbackState.pcmSize = 0;
        setFaceExpression(FACE_IDLE);
        s_micResumeRequested = true;
        audioGateLeave("pcm-play");
        return PCM_PLAYBACK_SPEAKER_FAILED;
    }
    // Mic shutdown and speaker setup above can wait. Re-check the lease at the
    // actual start boundary, not only when the segment was accepted/queued.
    if (!pcmGenerationCurrent(origin, generation)) {
        releaseCurrentPlaybackBuffer();
        s_playbackState.pcmSize = 0;
        M5.Speaker.end();
        noteSpeakerEnded();
        s_lastSpeakerEndMs = millis();
        s_micResumeRequested = true;
        setFaceExpression(FACE_IDLE);
        audioGateLeave("pcm-play");
        return PCM_PLAYBACK_SPEAKER_FAILED;
    }
    bool ok = M5.Speaker.playRaw((const int16_t*)s_currentAudioData,
                                 s_currentAudioSize / sizeof(int16_t),
                                 PCM_SAMPLE_RATE,
                                 false,
                                 1,
                                 SPEAKER_PLAYBACK_CHANNEL,
                                 true);
    if (!ok) {
        Serial.println("[PCM] Speaker rejected playRaw");
        free(s_currentAudioData);
        s_currentAudioData = nullptr;
        s_currentAudioSize = 0;
        s_playbackState.pcmSize = 0;
        setFaceExpression(FACE_IDLE);
        s_micResumeRequested = true;
        audioGateLeave("pcm-play");
        return PCM_PLAYBACK_SPEAKER_FAILED;
    }
    const bool speakerBegun = s_ampNeedsRearm;
    rearmSpeakerAmpIfStarted("pcm");
    audioLogStart("pcm", 1, PCM_BYTES_PER_SAMPLE * 8, speakerBegun);

    setFaceExpression(FACE_PLAYING);
    s_playbackState.lipSyncOffset = 0;
    s_playbackState.lastLipMs = 0;
    s_isPlaying = true;
    s_tonePlaying = sessionId.startsWith(TONE_TRACK_SESSION);
    s_playbackState.currentIsPcm = true;
    s_playbackState.pcmSessionId = sessionId;
    s_playbackState.pcmFinalSegment = finalSegment;
    s_playbackState.pcmOrigin = origin;
    s_playbackState.pcmGeneration = generation;
    s_playbackStartMs = millis();
    Serial.printf("[PCM] Speaker started: session=%s bytes=%u final=%s queue=%u @ 24kHz mono s16le\n",
                  sessionId.c_str(), (unsigned)pcmSize,
                  finalSegment ? "true" : "false", (unsigned)s_pcmQueuedBytes);
    logAudioMemory("pcm-start");
    audioGateLeave("pcm-play");
    return PCM_PLAYBACK_OK;
}

PcmPlaybackResult stagePcmPlayback(uint8_t* pcmData, size_t pcmSize, const String& sessionId, long seq, bool finalSegment,
                                 PcmOrigin origin, uint32_t generation) {
    clearStaleOutboundPcm();
    if (!pcmGenerationCurrent(origin, generation)) return PCM_PLAYBACK_INVALID;
    if (!pcmData || pcmSize == 0) {
        Serial.println("[PCM] Empty staged segment");
        return PCM_PLAYBACK_INVALID;
    }
    if (sessionId.length() == 0 || seq < 0) {
        Serial.println("[PCM] Invalid staged metadata");
        return PCM_PLAYBACK_INVALID;
    }
    if ((pcmSize % PCM_BYTES_PER_SAMPLE) != 0 || pcmSize > MAX_PCM_BYTES) {
        Serial.printf("[PCM] Invalid staged size: %u\n", (unsigned)pcmSize);
        return PCM_PLAYBACK_INVALID;
    }
    yieldToneTrack();
    musicYieldSpeaker(2000);  // voice/camera win over SD music; still playing -> busy
    if (s_isPlaying || isPcmStreamActive() || isCameraSessionActive() || M5.Speaker.isPlaying() || isMusicPlaying() ||
        s_downloadInFlight ||
        !s_audioQueue.empty() || !s_pcmQueue.empty() || (s_stagedPcmSize && s_stagedPcmOrigin != origin)) {
        Serial.printf("[PCM] Busy; refusing staged segment session=%s\n", sessionId.c_str());
        return PCM_PLAYBACK_BUSY;
    }

    const bool newSession = sessionId != s_stagedPcmSessionId || generation != s_stagedPcmGeneration;
    if (newSession) {
        if (seq != 0) {
            Serial.printf("[PCM] Staged seq mismatch for new session: got=%ld expected=0\n", seq);
            return PCM_PLAYBACK_SESSION_MISMATCH;
        }
        clearStagedPcmPlayback();
        s_stagedPcmSessionId = sessionId;
        s_stagedPcmOrigin = origin;
        s_stagedPcmGeneration = generation;
    } else if (seq != s_stagedPcmNextSeq) {
        Serial.printf("[PCM] Staged seq mismatch: session=%s got=%ld expected=%ld\n",
                      sessionId.c_str(), seq, s_stagedPcmNextSeq);
        return PCM_PLAYBACK_SESSION_MISMATCH;
    }

    if (pcmSize > MAX_PCM_BYTES - s_stagedPcmSize) {
        Serial.printf("[PCM] Staged payload too large: current=%u segment=%u\n",
                      (unsigned)s_stagedPcmSize, (unsigned)pcmSize);
        clearStagedPcmPlayback();
        return PCM_PLAYBACK_INVALID;
    }
    const size_t newSize = s_stagedPcmSize + pcmSize;
    if (!reserveStagedPcm(newSize)) {
        Serial.printf("[PCM] Staged alloc failed: required=%u\n", (unsigned)newSize);
        clearStagedPcmPlayback();
        free(pcmData);
        return PCM_PLAYBACK_SPEAKER_FAILED;
    }

    memcpy(s_stagedPcmData + s_stagedPcmSize, pcmData, pcmSize);
    s_stagedPcmSize = newSize;
    s_stagedPcmNextSeq = seq + 1;
    free(pcmData);

    Serial.printf("[PCM] Staged segment: session=%s seq=%ld bytes=%u total=%u final=%s\n",
                  sessionId.c_str(), seq, (unsigned)pcmSize, (unsigned)s_stagedPcmSize,
                  finalSegment ? "true" : "false");

    if (!finalSegment) {
        return PCM_PLAYBACK_QUEUED;
    }

    uint8_t* stagedData = s_stagedPcmData;
    size_t stagedSize = s_stagedPcmSize;
    String stagedSession = s_stagedPcmSessionId;
    s_stagedPcmData = nullptr;
    s_stagedPcmSize = 0;
    s_stagedPcmCapacity = 0;
    s_stagedPcmSessionId = "";
    s_stagedPcmNextSeq = 0;

    PcmPlaybackResult result = startPcmPlayback(stagedData, stagedSize, stagedSession, true, origin, generation);
    if (result != PCM_PLAYBACK_OK && result != PCM_PLAYBACK_QUEUED && result != PCM_PLAYBACK_SPEAKER_FAILED) {
        // The input segment was already consumed above, including if a TCP/UDP
        // stream acquired the speaker between staging and this final start.
        free(stagedData);
        return PCM_PLAYBACK_SPEAKER_FAILED;
    }
    return result;
}

// ════════════════════════════════════════
//  口パク更新（loop()から毎回呼ぶ）
// ════════════════════════════════════════
static void updateLipSync() {
    if (!s_isPlaying || s_currentAudioData == nullptr || s_currentAudioSize == 0) return;

    unsigned long now = millis();
    if (now - s_playbackState.lastLipMs < LIPSYNC_INTERVAL_MS) return;
    s_playbackState.lastLipMs = now;

    if (s_playbackState.lipSyncOffset < s_playbackState.pcmOffset) s_playbackState.lipSyncOffset = s_playbackState.pcmOffset;
    if (s_playbackState.lipSyncOffset >= s_playbackState.pcmOffset + s_playbackState.pcmSize) {
        setMouthOpen(0.0f);
        return;
    }

    int16_t* pcm = (int16_t*)(s_currentAudioData + s_playbackState.lipSyncOffset);
    size_t remainBytes = s_playbackState.pcmOffset + s_playbackState.pcmSize - s_playbackState.lipSyncOffset;
    size_t samples = min((size_t)LIPSYNC_CHUNK_SAMPLES, remainBytes / sizeof(int16_t));
    if (samples == 0) {
        setMouthOpen(0.0f);
        return;
    }

    float sum = 0.0f;
    for (size_t i = 0; i < samples; i++) {
        float v = (float)pcm[i] / 32768.0f;
        sum += v * v;
    }
    setMouthOpen(constrain(sqrtf(sum / samples) * 8.0f, 0.0f, 1.0f));
    s_playbackState.lipSyncOffset += samples * sizeof(int16_t);
}

PlaybackStatus getPlaybackStatus() {
    PlaybackStatus status;
    status.playing = s_isPlaying;
    status.pcm = s_playbackState.currentIsPcm;
    status.pcmFinalSegment = s_playbackState.pcmFinalSegment;
    status.pcmSession = s_playbackState.pcmSessionId.c_str();
    status.currentBytes = s_currentAudioSize;
    status.queuedPcmBytes = s_pcmQueuedBytes;
    status.queuedPcmSegments = s_pcmQueue.size();
    status.audioQueueDepth = s_audioQueue.size();
    status.downloadQueueDepth = s_downloadQueue ? uxQueueMessagesWaiting(s_downloadQueue) : 0;
    status.downloadInFlight = s_downloadInFlight;
    status.downloadAgeMs = s_downloadInFlight ? millis() - s_downloadStartedMs : 0;
    status.downloadWatchdogMs = DOWNLOAD_WATCHDOG_MS;
    status.micResumeRequested = s_micResumeRequested;
    status.startedMs = s_playbackStartMs;
    status.deadlineMs = s_playbackDeadlineMs;
    return status;
}

// ════════════════════════════════════════
//  再生完了後の次キュー処理
// ════════════════════════════════════════
static void processAudioQueue() {
    if (s_isPlaying) return;

    clearStaleOutboundPcm();
    setMouthOpen(0.0f);

    if (!s_pcmQueue.empty()) {
        PcmBuffer nextPcm = s_pcmQueue.front();
        s_pcmQueue.pop();
        s_pcmQueuedBytes -= nextPcm.size;

        PcmPlaybackResult result = startPcmPlayback(
            nextPcm.data,
            nextPcm.size,
            nextPcm.sessionId,
            nextPcm.finalSegment,
            nextPcm.origin,
            nextPcm.generation
        );
        if (result != PCM_PLAYBACK_OK) {
            if (result != PCM_PLAYBACK_SPEAKER_FAILED) {
                free(nextPcm.data);
            }
            Serial.printf("[PCM] Dropped queued segment: result=%d\n", result);
        }
        if (s_isPlaying) {
            return;
        }
    }

    checkPendingPlayback();
    if (s_isPlaying) {
        return;
    }

    if (s_audioQueue.empty()) {
        if (s_playbackState.currentIsPcm && s_playbackState.pcmFinalSegment) {
            Serial.printf("[PCM] Session complete: %s\n", s_playbackState.pcmSessionId.c_str());
        }
        s_playbackState.currentIsPcm = false;
        s_playbackState.pcmSessionId = "";
        s_playbackState.pcmFinalSegment = false;
        setFaceExpression(FACE_IDLE);
        return;
    }

    AudioTask next = s_audioQueue.top();
    s_audioQueue.pop();
    if (startPlayback(next)) {
        s_lastPlayedVoiceId = next.voice_id;
    } else {
        Serial.println("[PLAY] Dropped queued audio task: download start failed");
        processAudioQueue();
    }
}

bool enqueueAudioTask(const AudioTask& task) {
    yieldToneTrack();
    AudioTask queuedTask = task;
    queuedTask.sequence = s_nextAudioSequence++;
    if (s_isPlaying || s_downloadInFlight || isPcmStreamActive()) {
        if (s_audioQueue.size() >= MAX_AUDIO_QUEUE_DEPTH) {
            Serial.printf("[PLAY] Audio queue full; dropped: %s\n", queuedTask.voice_url.c_str());
            return false;
        }
        s_audioQueue.push(queuedTask);
        return true;
    }
    if (!startPlayback(queuedTask)) {
        return false;
    }
    s_lastPlayedVoiceId = queuedTask.voice_id;
    return true;
}

static bool notifyPlaybackFinished() {
    audioLogEnd();
    if (!endSpeakerPlayback()) {
        return false;
    }
    s_isPlaying = false;
    s_tonePlaying = false;
    releaseCurrentPlaybackBuffer();
    setMouthOpen(0.0f);
    logAudioMemory("play-finish");
    processAudioQueue();

    if (!s_isPlaying && !hasPendingPlaybackWork()) {
        s_micResumeRequested = true;
    }
    return true;
}

void updatePlayback() {
    if (s_toneStopRequested) {
        s_toneStopRequested = false;
        yieldToneTrack();
    }
    checkPendingPlayback();

    if (s_downloadInFlight && millis() - s_downloadStartedMs > DOWNLOAD_WATCHDOG_MS) {
        Serial.printf("[DOWNLOAD] Watchdog expired after %u ms; restarting device\n",
                      (unsigned)(millis() - s_downloadStartedMs));
        Serial.flush();
        delay(100);
        ESP.restart();
    }

    updateLipSync();

    if (s_isPlaying &&
        (millis() - s_playbackStartMs > 1000) &&
        (!M5.Speaker.isPlaying() ||
         (s_playbackDeadlineMs != 0 && millis() > s_playbackDeadlineMs))) {
        if (s_playbackDeadlineMs != 0 && millis() > s_playbackDeadlineMs) {
            Serial.println("[PLAY] Playback timeout -> force stop");
            if (audioGateEnter("play-stop", 200)) {
                M5.Speaker.stop();
                audioGateLeave("play-stop");
            } else {
                Serial.println("[PLAY] Audio gate busy; skipped forced speaker stop");
            }
            clearQueuedPcmPlayback();
        }
        notifyPlaybackFinished();
    }
}

bool isPlaybackActive() {
    return s_isPlaying;
}

bool isPlaybackBusy() {
    return s_isPlaying || hasPendingPlaybackWork() || s_stagedPcmData != nullptr;
}

bool shouldResumeMic() {
    return s_micResumeRequested && !s_isPlaying && !hasPendingPlaybackWork();
}

void clearMicResumeRequest() {
    s_micResumeRequested = false;
}

void requestMicResume() {
    s_micResumeRequested = true;
}
