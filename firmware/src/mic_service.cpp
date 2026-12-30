#include <M5Unified.h>
#include <math.h>

#include "mic_service.h"
#include "beat_follow.h"
#include "led_service.h"
#include "config_loader.h"
#include "types.h"
#include "face_service.h"
#include "http_server.h"
#include "recording_store.h"
#include "playback_service.h"
#include "pcm_stream_service.h"
#include "audio_gate.h"
#include "mic_recording_policy.h"
#include "booth_mode.h"
#include "servo_service.h"
#include "motion_service.h"
#include "music_player.h"
#include "audio_test.h"
#include "camera_service.h"
#if STACKCHAN_SR_ENABLED
#include "sr_service.h"
#endif

// Our own servo whine and a shaken body sound like speech to the RMS trigger.
// ── Beat of the music in the room ──
static BeatFollower beat_follower;
static uint32_t beat_frame_ms = 0;  // last frame it heard, 0: none
static constexpr uint32_t BEAT_GAP_MS = 1000;    // deaf this long (own voice): start again
static constexpr uint32_t BEAT_FRAME_AGE_MS = 40;  // the frame ended about this long ago

static void followBeat(const int16_t* frame, size_t count, uint32_t now) {
    if (beat_frame_ms != 0 && now - beat_frame_ms > BEAT_GAP_MS) beat_follower.reset();
    beat_frame_ms = now ? now : 1;
    beat_follower.feed(frame, count, now - BEAT_FRAME_AGE_MS);
}

float roomBeatPulse(uint32_t nowMs) {
    if (beat_frame_ms == 0 || nowMs - beat_frame_ms > BEAT_GAP_MS || !beat_follower.locked()) return -1.0f;
    return beat_follower.pulse(nowMs);
}

float roomBeatBpm() {
    return roomBeatPulse(millis()) < 0.0f ? 0.0f : beat_follower.bpm();
}

static bool selfNoiseLikely() {
    return servoBusyRecently(4000) || bodyMovedRecently(2000);
}

#pragma pack(push, 1)
struct WAVHeader {
    char riff[4] = {'R','I','F','F'};
    uint32_t file_size;
    char wave[4] = {'W','A','V','E'};
    char fmt_[4] = {'f','m','t',' '};
    uint32_t fmt_size = 16;
    uint16_t audio_format = 1;      // PCM
    uint16_t channels = 1;
    uint32_t sample_rate = MIC_SAMPLE_RATE;
    uint32_t byte_rate = MIC_SAMPLE_RATE * 2;
    uint16_t block_align = 2;
    uint16_t bits_per_sample = 16;
    char data_[4] = {'d','a','t','a'};
    uint32_t data_size;
};
#pragma pack(pop)

static int16_t* record_buffer = nullptr;
static size_t max_samples = MIC_SAMPLE_RATE * MIC_MAX_RECORD_SECONDS;
static size_t recorded_samples = 0;
static MicState mic_state = MIC_IDLE;
static SpeechStartDetector speech_start;
static SpeechEndDetector speech_end;
static float last_rms = 0.0f;
static float recent_peak_rms = 0.0f;
static uint32_t peak_window_start_ms = 0;
static uint32_t last_frame_ms = 0;
static uint32_t frame_count = 0;
static uint32_t record_failure_count = 0;
static uint32_t trigger_count = 0;
static uint32_t touch_trigger_count = 0;
static uint32_t stored_recording_count = 0;
static uint32_t recording_started_ms = 0;
static bool recording_has_voice = false;
static bool recording_settles = false;  // by finger: skip the noise it makes
static RecordingSource recording_source = RecordingSource::VOICE;
static volatile uint32_t mic_stopped_ms = 0;  // 0: never; also written by the PCM stream task

static constexpr uint32_t TOUCH_INPUT_SETTLE_MS = 250;
static constexpr uint32_t TOUCH_VOICE_START_TIMEOUT_MS = 4000;

// プリトリガーリングバッファ
// 0.8 s (26-dic, it was 0.3): the start of the phrase, usually the name, is
// already over when SpeechStartDetector is sure. In PSRAM, like record_buffer.
static constexpr size_t PRE_TRIGGER_SAMPLES = MIC_SAMPLE_RATE * 8 / 10;
static constexpr size_t HOST_PRE_TRIGGER_SAMPLES = MIC_SAMPLE_RATE * 3 / 10;
static int16_t* pre_trigger_buf = nullptr;
static int16_t capture_frame[MIC_FRAME_SAMPLES];
#if STACKCHAN_SR_ENABLED
// M5.Mic.record() fills buffers asynchronously with two in flight, so the
// buffer handed in two calls ago is the one that is complete now. ESP-SR
// needs that clean, gap-free stream (the normal build reads capture_frame
// right away, which is fine for an RMS trigger).
static constexpr int MIC_FRAME_BUFS = 3;
static int16_t capture_ring[MIC_FRAME_BUFS][MIC_FRAME_SAMPLES];
static int capture_ring_index = 0;
static int capture_ring_skip = 0;  // frames to drop after a mic (re)start
#endif
static bool capture_stop_pending = false;
static size_t  pre_buf_write = 0;
static bool    pre_buf_full  = false;
static inline float calcRmsNorm(const int16_t* data, size_t n) {
    if (n == 0) return 0.0f;
    float sum = 0.0f; 
    for (size_t i = 0; i < n; ++i) {
        float x = (float)data[i] / 32768.0f;
        sum += x * x;
    }
    return sqrtf(sum / (float)n);       
}

static bool storeRecordingForMcp(int16_t* audio_data, size_t sample_count, RecordingSource source);

// Rolling copy of the last seconds, whatever the recording state (23-dic): the
// PC looks for music in it. Only the main loop touches it (mic and HTTP).
static constexpr size_t AMBIENT_FRAMES = 5 * MIC_SAMPLE_RATE / MIC_FRAME_SAMPLES;
static constexpr float AMBIENT_MIN_RMS = 0.003f;  // a song at home measured ~0.006
static int16_t* ambient_ring = nullptr;           // AMBIENT_FRAMES frames, PSRAM
static float ambient_rms[AMBIENT_FRAMES];         // level of that frame
static size_t ambient_next = 0;
static size_t ambient_count = 0;

static void resetAmbient() {
    ambient_next = 0;
    ambient_count = 0;
}

static void addAmbientFrame(float rms) {
    if (!ambient_ring) {
        ambient_ring = (int16_t*)ps_malloc(AMBIENT_FRAMES * MIC_FRAME_SAMPLES * sizeof(int16_t));
        if (!ambient_ring) return;
    }
    memcpy(ambient_ring + ambient_next * MIC_FRAME_SAMPLES, capture_frame, sizeof(capture_frame));
    ambient_rms[ambient_next] = rms;
    ambient_next = (ambient_next + 1) % AMBIENT_FRAMES;
    if (ambient_count < AMBIENT_FRAMES) ++ambient_count;
}

// Usual level of the room in the last seconds (a quarter of the frames are
// quieter), 0 if the mic has been on for less than 1 s.
static float roomRms() {
    if (ambient_count < 10) return 0.0f;
    float sorted[AMBIENT_FRAMES];
    for (size_t i = 0; i < ambient_count; ++i) {  // insertion sort, 50 at most
        size_t k = i;
        for (; k > 0 && sorted[k - 1] > ambient_rms[i]; --k) sorted[k] = sorted[k - 1];
        sorted[k] = ambient_rms[i];
    }
    return sorted[ambient_count / 4];
}

const char* getMicStateName() {
    switch (mic_state) {
        case MIC_IDLE: return "idle";
        case MIC_TRIGGERING: return "triggering";
        case MIC_RECORDING: return "recording";
        case MIC_SENDING: return "sending";
        default: return "unknown";
    }
}

bool isMicRecordingActive() {
    return mic_state == MIC_RECORDING || mic_state == MIC_SENDING;
}

MicRuntimeStatus getMicRuntimeStatus() {
    MicRuntimeStatus status;
    status.enabled = M5.Mic.isEnabled();
    status.running = M5.Mic.isRunning();
    status.lastRms = last_rms;
    status.recentPeakRms = recent_peak_rms;
    status.lastFrameMs = last_frame_ms;
    status.frameCount = frame_count;
    status.recordFailureCount = record_failure_count;
    status.triggerCount = trigger_count;
    status.touchTriggerCount = touch_trigger_count;
    status.storedRecordingCount = stored_recording_count;
    status.recordingSource = mic_state == MIC_RECORDING ? recordingSourceName(recording_source) : "none";
    return status;
}

static bool isValidAudio(int16_t* audio_data, size_t sample_count, RecordingSource source) {
    if (sample_count < MIC_MIN_VALID_SAMPLES) {
        Serial.printf("[MIC] Too short (%u samples), discarding\n", (unsigned)sample_count);
        return false;
    }
    // Loudest half second: an order keeps 0.8 s from before the voice was noticed,
    // so its first half second may be silence (26-dic).
    const size_t check_samples = MIC_SAMPLE_RATE / 2;
    float peak_window_rms = 0.0f;
    for (size_t offset = 0; offset < sample_count; offset += check_samples) {
        const float window_rms = calcRmsNorm(audio_data + offset, min(check_samples, sample_count - offset));
        if (window_rms > peak_window_rms) peak_window_rms = window_rms;
    }
    if (peak_window_rms < MIC_VOICE_CONFIRM_RMS) {
        Serial.printf("[MIC] No voice in %s recording (peak window RMS=%.3f), discarding\n",
                      recordingSourceName(source), peak_window_rms);
        return false;
    }
    return true;
}

// The frames just before a recording are the voice too when it had started
// already: in a short answer ("sí, sí") there are hardly any loud ones left.
static void addFramesBeforeRecording(uint32_t now) {
    for (size_t i = min(ambient_count, (size_t)6); i > 0; --i) {
        speech_end.addFrame(ambient_rms[(ambient_next + AMBIENT_FRAMES - i) % AMBIENT_FRAMES], now,
                            MIC_SILENCE_RMS);
    }
}

// preTriggerSamples: how much of what was heard just before goes in too (at most).
static void beginRecording(uint32_t now, RecordingSource source, size_t preTriggerSamples) {
    const size_t kept = pre_buf_full ? PRE_TRIGGER_SAMPLES : pre_buf_write;
    recorded_samples = min(preTriggerSamples, kept);
    // pre_buf_write is one past the newest sample.
    size_t from = (pre_buf_write + PRE_TRIGGER_SAMPLES - recorded_samples) % PRE_TRIGGER_SAMPLES;
    for (size_t i = 0; i < recorded_samples; ++i) {
        record_buffer[i] = pre_trigger_buf[from];
        from = (from + 1) % PRE_TRIGGER_SAMPLES;
    }
    speech_start.reset();

    pre_buf_write = 0;
    pre_buf_full = false;
    speech_end.begin(roomRms());
    if (source == RecordingSource::VOICE) addFramesBeforeRecording(now);
    recording_started_ms = now;
    recording_has_voice = source == RecordingSource::VOICE;
    recording_source = source;
    recording_settles = source == RecordingSource::TOUCH;
    mic_state = MIC_RECORDING;
    setFaceExpression(FACE_LISTENING);
    Serial.printf("[MIC] -> RECORDING source=%s pre-buffer=%u samples\n",
                  recordingSourceName(source), (unsigned)recorded_samples);
}

bool requestTouchRecording() {
    if (isBoothMode() || capture_stop_pending || isAudioTestActive()) return false;
    if (!record_buffer || !M5.Mic.isEnabled() || !M5.Mic.isRunning() ||
        isPlaybackActive() || isPcmStreamActive() ||
        !canReplaceWithTouch(mic_state, recording_source)) {
        Serial.printf("[MIC] Touch recording rejected: state=%s running=%s playback=%s stream=%s\n",
                      getMicStateName(), M5.Mic.isRunning() ? "yes" : "no",
                      isPlaybackActive() ? "yes" : "no",
                      isPcmStreamActive() ? "yes" : "no");
        return false;
    }

    // An explicit touch starts fresh, even if ambient sound already triggered
    // voice capture. Do not include the preceding conversation in touch audio.
    if (mic_state == MIC_RECORDING) {
        Serial.println("[MIC] Touch taking over ambient voice recording");
    }
    ++touch_trigger_count;
    beginRecording(millis(), RecordingSource::TOUCH, 0);
    return true;
}

bool requestHostRecording() {
    if (isBoothMode() || capture_stop_pending || isAudioTestActive()) return false;
    // Someone is answering already: that recording is the one wanted.
    if (mic_state == MIC_RECORDING || mic_state == MIC_SENDING) return true;
    if (!record_buffer || !M5.Mic.isEnabled() || !M5.Mic.isRunning() ||
        isPlaybackActive() || isPcmStreamActive()) {
        return false;
    }
    const uint32_t now = millis();
    const bool talking = mic_state == MIC_TRIGGERING && speech_start.talking();
    // Like a touch (it waits 4 s for the voice), but with the 0.3 s before it
    // and without skipping the start: there is no finger on the head.
    beginRecording(now, RecordingSource::TOUCH, HOST_PRE_TRIGGER_SAMPLES);
    recording_settles = false;
    if (talking) {
        recording_has_voice = true;
        addFramesBeforeRecording(now);
    }
    return true;
}

static uint8_t* buildWav(int16_t* audio_data, size_t sample_count, size_t& wav_size) {
    WAVHeader header;
    header.data_size = sample_count * 2;
    header.file_size = header.data_size + sizeof(WAVHeader) - 8;

    wav_size = sizeof(WAVHeader) + header.data_size;
    uint8_t* wav = (uint8_t*)ps_malloc(wav_size);
    if (!wav) {
        Serial.println("[MIC] WAV buffer alloc failed");
        return nullptr;
    }
    memcpy(wav, &header, sizeof(WAVHeader));
    memcpy(wav + sizeof(WAVHeader), audio_data, header.data_size);
    return wav;
}

uint8_t* takeAmbientWav(size_t& wav_size) {
    if (isBoothMode() || !ambient_ring || ambient_count < AMBIENT_FRAMES) return nullptr;
    if (mic_state != MIC_IDLE) return nullptr;  // sending it would leave a gap in that recording
    size_t loud = 0;
    for (float rms : ambient_rms) loud += rms >= AMBIENT_MIN_RMS ? 1 : 0;
    if (loud * 10 < AMBIENT_FRAMES * 8) return nullptr;  // silence, or talk with pauses

    constexpr size_t samples = AMBIENT_FRAMES * MIC_FRAME_SAMPLES;
    WAVHeader header;
    header.data_size = samples * sizeof(int16_t);
    header.file_size = header.data_size + sizeof(WAVHeader) - 8;
    uint8_t* wav = (uint8_t*)ps_malloc(sizeof(WAVHeader) + header.data_size);
    if (!wav) return nullptr;
    memcpy(wav, &header, sizeof(WAVHeader));
    // The ring is full: ambient_next is the oldest frame.
    const size_t split = ambient_next * MIC_FRAME_SAMPLES;
    const size_t older = (samples - split) * sizeof(int16_t);
    memcpy(wav + sizeof(WAVHeader), ambient_ring + split, older);
    memcpy(wav + sizeof(WAVHeader) + older, ambient_ring, split * sizeof(int16_t));
    wav_size = sizeof(WAVHeader) + header.data_size;
    resetAmbient();
    return wav;
}

void noteMicStopped() {
    const uint32_t now = millis();
    mic_stopped_ms = now ? now : 1;
}

uint32_t msSinceMicStopped() {
    const uint32_t stopped = mic_stopped_ms;
    return stopped ? millis() - stopped : UINT32_MAX;
}

static void applyMicConfig() {
    auto mic_cfg = M5.Mic.config();
    mic_cfg.sample_rate        = MIC_SAMPLE_RATE;
    mic_cfg.stereo             = false;
    mic_cfg.magnification      = MIC_MAGNIFICATION;
//    mic_cfg.dma_buf_len        = MIC_DMA_BUF_LEN;
//    mic_cfg.dma_buf_count      = MIC_DMA_BUF_COUNT;
    mic_cfg.noise_filter_level = MIC_NOISE_FILTER_LEVEL;
    M5.Mic.config(mic_cfg);
}

bool initMicrophone() {
    if (isBoothMode() || capture_stop_pending) return false;
    Serial.println("[MIC] Initializing microphone...");

#if STACKCHAN_SR_ENABLED
    // After a restart the ring holds abandoned/old buffers: start clean and
    // drop the first two frames instead of feeding stale audio to ESP-SR.
    memset(capture_ring, 0, sizeof(capture_ring));
    capture_ring_index = 0;
    capture_ring_skip = 2;
#endif
    // プリトリガーバッファをリセット（初回 & 再開時共通）
    if (pre_trigger_buf) memset(pre_trigger_buf, 0, PRE_TRIGGER_SAMPLES * sizeof(int16_t));
    pre_buf_write = 0;
    pre_buf_full  = false;
    speech_start.reset();
    memset(capture_frame, 0, sizeof(capture_frame));  // the first calls return it as it was
    resetAmbient();

    bool mic_started = false;
    if (!audioGateEnter("mic-init", 1000)) {
        Serial.println("[MIC] Audio gate busy; init skipped");
        return false;
    }
    if (M5.Speaker.isRunning()) {
        M5.Speaker.end();
        noteSpeakerEnded();
        vTaskDelay(pdMS_TO_TICKS(500));
    }

    applyMicConfig();
    mic_started = M5.Mic.begin();
    audioGateLeave("mic-init");

    if (!mic_started) {
        noteMicStopped();  // it may have got as far as taking the pins
        Serial.println("[MIC] Mic.begin failed");
        return false;
    }

    // 初回のみ確保（再開時はスキップ）
    if (!record_buffer || !pre_trigger_buf) {
        if (!pre_trigger_buf) pre_trigger_buf = (int16_t*)ps_calloc(PRE_TRIGGER_SAMPLES, sizeof(int16_t));
        if (!record_buffer) record_buffer = (int16_t*)ps_malloc(max_samples * sizeof(int16_t));
        if (!record_buffer || !pre_trigger_buf) {
            Serial.println("[MIC] Failed to allocate record buffer");
            if (audioGateEnter("mic-alloc-fail", 1000)) {
                M5.Mic.end();
                noteMicStopped();
                audioGateLeave("mic-alloc-fail");
            }
            return false;
        }
    }

    Serial.printf("[MIC] Ready sr=%d maxSec=%d maxSamples=%u\n",
                  MIC_SAMPLE_RATE, MIC_MAX_RECORD_SECONDS, (unsigned)max_samples);
    logAudioMemory("mic-ready");
    mic_state = MIC_IDLE;

    return true;
}

bool suspendMicrophoneCapture() {
    capture_stop_pending = true;
    const bool wasRecording = mic_state != MIC_IDLE;
    mic_state = MIC_IDLE;
    recording_source = RecordingSource::NONE;
    recorded_samples = 0;
    recording_has_voice = false;
    recording_started_ms = 0;
    speech_start.reset();
    speech_end.begin(0.0f);
    pre_buf_write = 0;
    pre_buf_full = false;
    if (pre_trigger_buf) memset(pre_trigger_buf, 0, PRE_TRIGGER_SAMPLES * sizeof(int16_t));
    if (record_buffer) memset(record_buffer, 0, max_samples * sizeof(int16_t));
    resetAmbient();
    if (ambient_ring) memset(ambient_ring, 0, AMBIENT_FRAMES * MIC_FRAME_SAMPLES * sizeof(int16_t));
    clearLastRecording();
    clearMicResumeRequest();
    if (wasRecording && !isPlaybackActive() && !isPcmStreamActive()) {
        setFaceExpression(FACE_IDLE);
    }
    // Another audio task may be inside end() after running already became false.
    if (!audioGateEnter("mic-suspend", 20)) return false;
    if (M5.Mic.isRunning()) {
        M5.Mic.end();
        noteMicStopped();
    }
    const bool stopped = !M5.Mic.isRunning();
    if (stopped) {
        memset(capture_frame, 0, sizeof(capture_frame));
        capture_stop_pending = false;
    }
    audioGateLeave("mic-suspend");
    return stopped;
}

bool stopMicrophoneForTest() {
    if (!audioGateEnter("mic-test", 200)) return false;
    if (M5.Mic.isRunning()) {
        M5.Mic.end();
        noteMicStopped();
    }
    audioGateLeave("mic-test");
    mic_state = MIC_IDLE;  // at most it was "triggering": no recording is lost
    return true;
}

bool isMicrophoneCaptureStopped() {
    return !capture_stop_pending && !M5.Mic.isRunning();
}

void serviceMicrophoneResume() {
    static uint32_t lastResumeAttemptMs = 0;
    if (isBoothMode()) {
        clearMicResumeRequest();
        if (!isMicrophoneCaptureStopped()) suspendMicrophoneCapture();
        return;
    }
    if (capture_stop_pending && !suspendMicrophoneCapture()) return;
    if (isMusicPlaying()) return;  // the SD music player owns the I2S port
    if (isAudioTestActive()) return;  // the test starts and stops it itself
    if (isCameraSessionActive()) return;  // it owns the I2C bus of the mic codec
    if (!M5.Mic.isRunning()) requestMicResume();
    if (!shouldResumeMic()) return;
    if (M5.Mic.isRunning()) {
        clearMicResumeRequest();
    } else if (millis() - lastResumeAttemptMs >= 1000) {
        lastResumeAttemptMs = millis();
        if (initMicrophone()) {
            clearMicResumeRequest();
            Serial.println("[MIC] Mic resumed after playback");
        } else {
            Serial.println("[MIC] Mic resume failed; retrying");
        }
    }
}

void updateMicrophone() {
    if (isBoothMode() || capture_stop_pending) return;
    if (!M5.Mic.isEnabled() || !M5.Mic.isRunning()) {
        if (mic_state == MIC_TRIGGERING) {  // music or a reply took the I2S port
            speech_start.reset();
            mic_state = MIC_IDLE;
        }
        return;
    }
    if (!record_buffer || !pre_trigger_buf) return;
    if (isPlaybackActive()) return;

    if (!audioGateEnter("mic-record", 0)) return;
#if STACKCHAN_SR_ENABLED
    bool recorded = M5.Mic.record(capture_ring[capture_ring_index], MIC_FRAME_SAMPLES, MIC_SAMPLE_RATE);
#else
    bool recorded = M5.Mic.record(capture_frame, MIC_FRAME_SAMPLES, MIC_SAMPLE_RATE);
#endif
    audioGateLeave("mic-record");
    if (!recorded) {
        record_failure_count++;
        return;
    }
#if STACKCHAN_SR_ENABLED
    capture_ring_index = (capture_ring_index + 1) % MIC_FRAME_BUFS;
    // record(k) returned once the slot of call k-2 was free, so buffer k-2 is
    // complete (k-1 is still recording). After the advance, index == k-2.
    if (capture_ring_skip > 0) {
        --capture_ring_skip;
        return;  // stale frame right after a (re)start
    }
    memcpy(capture_frame, capture_ring[capture_ring_index], sizeof(capture_frame));
    srFeedMic(capture_frame, MIC_FRAME_SAMPLES);
#endif
    size_t got = MIC_FRAME_SAMPLES;

    float rms = calcRmsNorm(capture_frame, got);
    uint32_t now = millis();
    // After a stall of the main loop two calls return at once with the same audio.
    const bool repeated = now - last_frame_ms < 30;
    last_rms = rms;
    last_frame_ms = now;
    frame_count++;
    addAmbientFrame(rms);
    if (!repeated && isBeatLightsEnabled()) followBeat(capture_frame, got, now);
    if (peak_window_start_ms == 0 || now - peak_window_start_ms >= 2000) {
        peak_window_start_ms = now;
        recent_peak_rms = rms;
    } else if (rms > recent_peak_rms) {
        recent_peak_rms = rms;
    }

    if (mic_state == MIC_IDLE || mic_state == MIC_TRIGGERING) {
        for (size_t i = 0; i < got; i++) {
            pre_trigger_buf[pre_buf_write] = capture_frame[i];
            pre_buf_write = (pre_buf_write + 1) % PRE_TRIGGER_SAMPLES;
            if (pre_buf_write == 0) pre_buf_full = true;
        }
    }

    switch (mic_state) {
        case MIC_IDLE:
        case MIC_TRIGGERING:
#if STACKCHAN_SR_ENABLED
            // Voice commands build: no automatic RMS recording (it would
            // record every command). Touch (long press) and the "send a
            // message" voice command still start recordings for Claude.
            break;
#endif
            if (selfNoiseLikely() || isAudioTestActive()) {
                speech_start.reset();
                mic_state = MIC_IDLE;
                break;
            }
            if (repeated) break;
            speech_start.addFrame(rms, roomRms(), MIC_TRIGGER_RMS);
            if (speech_start.started()) {
                beginRecording(now, RecordingSource::VOICE, PRE_TRIGGER_SAMPLES);
            } else if (!speech_start.maybe()) {
                mic_state = MIC_IDLE;
            } else if (mic_state == MIC_IDLE) {
                trigger_count++;
                mic_state = MIC_TRIGGERING;
            }
            break;

        case MIC_RECORDING: {
            const bool touch_settling = recording_settles &&
                                        now - recording_started_ms < TOUCH_INPUT_SETTLE_MS;
            if (!touch_settling) {
                size_t remain = max_samples - recorded_samples;
                size_t to_copy = (got < remain) ? got : remain;
                memcpy(record_buffer + recorded_samples, capture_frame, to_copy * sizeof(int16_t));
                recorded_samples += to_copy;
            }

            bool maxed = (recorded_samples >= max_samples);
            if (!touch_settling && rms >= MIC_VOICE_CONFIRM_RMS) {
                recording_has_voice = true;
            }

            if (recording_has_voice) speech_end.addFrame(rms, now, MIC_SILENCE_RMS);
            bool silent_end = speech_end.ended(now, MIC_SILENCE_HOLD_MS);
            const bool touch_start_timeout =
                recording_source == RecordingSource::TOUCH && !recording_has_voice &&
                now - recording_started_ms >= TOUCH_VOICE_START_TIMEOUT_MS;

            if (maxed || silent_end || touch_start_timeout) {
                mic_state = MIC_SENDING;
                const char* reason = maxed ? "max" : (silent_end ? "silence" : "touch_start_timeout");
                Serial.printf("[MIC] Record end: samples=%u reason=%s source=%s\n",
                              (unsigned)recorded_samples, reason, recordingSourceName(recording_source));
                setFaceExpression(FACE_THINKING);

                bool ok = !touch_start_timeout &&
                          storeRecordingForMcp(record_buffer, recorded_samples, recording_source);
                Serial.printf("[MIC] Store recording result=%s\n", ok ? "OK" : "NG");
                if (ok) stored_recording_count++;
                if (!ok) setFaceExpression(FACE_IDLE);
                mic_state = MIC_IDLE;
            }
            break;
        }

        case MIC_SENDING:
            break;
    }
}

static bool storeRecordingForMcp(int16_t* audio_data, size_t sample_count, RecordingSource source) {
    if (!isValidAudio(audio_data, sample_count, source)) return false;

    size_t wav_size = 0;
    uint8_t* wav = buildWav(audio_data, sample_count, wav_size);
    if (!wav) return false;

    Serial.printf("[MIC] WAV: samples=%u bytes=%u sr=%u\n",
                  (unsigned)sample_count, (unsigned)wav_size, (unsigned)MIC_SAMPLE_RATE);

    const bool stored = storeLastRecording(wav, wav_size, source);
    free(wav);
    if (!stored) {
        return false;
    }
    logAudioMemory("mic-store");
    setFaceExpression(FACE_IDLE);
    return true;
}
