#include "music_player.h"

#if STACKCHAN_SR_ENABLED
#include <M5Unified.h>
#include <mp3dec.h>  // libhelix (chmorgan__esp-libhelix-mp3, bundled with arduino-esp32 3.x)
#include "audio_gate.h"
#include "config_loader.h"
#include "face_service.h"
#include "idle_face.h"
#include "playback_service.h"
#include "pcm_stream_service.h"
#include "sd_service.h"

static constexpr uint8_t MUSIC_CHANNEL = 2;        // voice playback uses channel 0
static constexpr uint32_t OUT_RATE = 24000;        // same as the PCM path
static constexpr size_t CHUNK_SAMPLES = OUT_RATE / 2;  // 0.5 s per queued chunk
static constexpr int CHUNK_COUNT = 3;              // 2 queued in M5.Speaker + 1 being filled
static constexpr size_t IN_BUF_SIZE = 4096;
static constexpr size_t MAX_FILES = 64;
static constexpr int VOLUME_STEP = 32;

static HMP3Decoder s_decoder = nullptr;
static File s_file;
static bool s_playing = false;
static bool s_singleFile = false;
static String s_files[MAX_FILES];
static size_t s_fileCount = 0;
static int s_index = -1;
static uint8_t s_volume = SPEAKER_VOLUME;

static uint8_t* s_in = nullptr;      // MP3 input buffer (internal RAM)
static size_t s_inLen = 0;           // valid bytes from s_in
static size_t s_inPos = 0;           // decode position
static bool s_eof = false;
static int16_t* s_pcm = nullptr;     // one decoded frame (max 1152 x 2 ch)
static int16_t* s_chunks[CHUNK_COUNT] = {};
static int s_chunkIndex = 0;
static float s_phase = 0.0f;         // resampler position between two input samples
static int16_t s_prev = 0;           // last mono input sample

static bool allocBuffers() {
    if (!s_decoder) s_decoder = MP3InitDecoder();
    if (!s_in) s_in = (uint8_t*)heap_caps_malloc(IN_BUF_SIZE, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!s_pcm) s_pcm = (int16_t*)heap_caps_malloc(1152 * 2 * sizeof(int16_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    for (int i = 0; i < CHUNK_COUNT; ++i) {
        if (!s_chunks[i]) s_chunks[i] = (int16_t*)ps_malloc(CHUNK_SAMPLES * sizeof(int16_t));
        if (!s_chunks[i]) return false;
    }
    return s_decoder && s_in && s_pcm;
}

static int s_frameLen = 0;
static int s_framePos = 0;

static void closeFile() {
    sdClose(s_file);
    s_inLen = s_inPos = 0;
    s_eof = false;
    s_frameLen = s_framePos = 0;
}

static bool openIndex(int index) {
    closeFile();
    if (index < 0 || (size_t)index >= s_fileCount) return false;
    if (!sdOpenRead(s_files[index], s_file)) {
        Serial.printf("[MUSIC] Cannot open %s\n", s_files[index].c_str());
        return false;
    }
    s_index = index;
    s_phase = 0.0f;
    s_prev = 0;
    Serial.printf("[MUSIC] Playing %d/%u: %s\n", index + 1, (unsigned)s_fileCount, s_files[index].c_str());
    const String name = s_files[index].substring(s_files[index].lastIndexOf('/') + 1);
    showTextOverlay("Music", name.c_str(), 1500);
    return true;
}

static void refill() {
    if (s_eof) return;
    if (s_inPos > 0) {
        memmove(s_in, s_in + s_inPos, s_inLen - s_inPos);
        s_inLen -= s_inPos;
        s_inPos = 0;
    }
    const size_t got = sdRead(s_file, s_in + s_inLen, IN_BUF_SIZE - s_inLen);
    if (got == 0) s_eof = true;
    s_inLen += got;
}

// Decodes one MP3 frame into s_pcm. Returns mono-ready sample count per
// channel (0 at end of file), sets channels and rate.
static int decodeFrame(int& channels, int& rate) {
    for (int attempts = 0; attempts < 8; ++attempts) {
        if (s_inLen - s_inPos < MAINBUF_SIZE) refill();
        if (s_inLen - s_inPos == 0) return 0;
        const int sync = MP3FindSyncWord(s_in + s_inPos, s_inLen - s_inPos);
        if (sync < 0) {
            s_inPos = s_inLen;  // no frame start in this block (e.g. ID3 tag)
            if (s_eof) return 0;
            continue;
        }
        s_inPos += sync;
        if (s_inLen - s_inPos < MAINBUF_SIZE && !s_eof) refill();
        unsigned char* p = s_in + s_inPos;
        int left = (int)(s_inLen - s_inPos);
        const int err = MP3Decode(s_decoder, &p, &left, s_pcm, 0);
        s_inPos = s_inLen - left;
        if (err == ERR_MP3_NONE) {
            MP3FrameInfo info;
            MP3GetLastFrameInfo(s_decoder, &info);
            channels = info.nChans;
            rate = info.samprate;
            return info.outputSamps / (info.nChans > 0 ? info.nChans : 1);
        }
        if (err == ERR_MP3_INDATA_UNDERFLOW || err == ERR_MP3_MAINDATA_UNDERFLOW) {
            if (s_eof && err == ERR_MP3_INDATA_UNDERFLOW) return 0;
            continue;
        }
        s_inPos += 1;  // bad frame: resync after it
    }
    return 0;
}

// Current decoded frame (s_frameLen/s_framePos above); kept across chunks so
// no sample is dropped.
static int s_frameCh = 1;
static int s_frameRate = OUT_RATE;

// Fills one output chunk. Returns samples written (< CHUNK_SAMPLES at EOF).
static size_t fillChunk(int16_t* out) {
    size_t n = 0;
    while (n < CHUNK_SAMPLES) {
        if (s_framePos >= s_frameLen) {
            s_framePos = 0;
            s_frameLen = decodeFrame(s_frameCh, s_frameRate);
            if (s_frameLen <= 0 || s_frameRate <= 0) {
                s_frameLen = 0;
                break;
            }
        }
        const float step = (float)s_frameRate / (float)OUT_RATE;
        // Linear interpolation over the mono downmix.
        while (s_framePos < s_frameLen && n < CHUNK_SAMPLES) {
            const int i = s_framePos;
            const int16_t cur = s_frameCh == 2
                ? (int16_t)(((int32_t)s_pcm[2 * i] + (int32_t)s_pcm[2 * i + 1]) / 2)
                : s_pcm[i];
            while (s_phase < 1.0f && n < CHUNK_SAMPLES) {
                out[n++] = (int16_t)(s_prev + (cur - s_prev) * s_phase);
                s_phase += step;
            }
            if (s_phase >= 1.0f) {
                s_phase -= 1.0f;
                s_prev = cur;
                ++s_framePos;
            }
        }
    }
    return n;
}

static bool takeSpeaker() {
    if (isPlaybackActive() || isPcmStreamActive()) {
        Serial.println("[MUSIC] Speaker busy (voice playback)");
        return false;
    }
    if (!audioGateEnter("music-start", 1000)) return false;
    if (M5.Mic.isRunning()) {
        M5.Mic.end();
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (!M5.Speaker.isRunning()) M5.Speaker.begin();
    M5.Speaker.setVolume(s_volume);
    const bool ok = M5.Speaker.isRunning();
    audioGateLeave("music-start");
    return ok;
}

bool musicPlay(const String& path) {
    musicStop();
    if (!allocBuffers()) {
        Serial.println("[MUSIC] Out of memory");
        return false;
    }
    if (path.length()) {
        s_files[0] = path;
        s_fileCount = 1;
        s_singleFile = true;
    } else {
        s_fileCount = sdFindMp3(s_files, MAX_FILES);
        s_singleFile = false;
    }
    if (s_fileCount == 0) {
        Serial.println("[MUSIC] No .mp3 files on the SD card (root or /music)");
        showTextOverlay("Music", "No MP3 files on SD", 2000);
        return false;
    }
    if (!openIndex(0)) return false;
    if (!takeSpeaker()) {
        closeFile();
        return false;
    }
    s_playing = true;
    s_chunkIndex = 0;
    noteActivity(1000);
    return true;
}

bool musicNext() {
    if (!s_playing || s_fileCount == 0) return musicPlay();
    M5.Speaker.stop(MUSIC_CHANNEL);
    const int next = (s_index + 1) % (int)s_fileCount;
    if (!openIndex(next)) {
        musicStop();
        return false;
    }
    return true;
}

void musicStop() {
    if (!s_playing) {
        closeFile();
        return;
    }
    s_playing = false;
    M5.Speaker.stop(MUSIC_CHANNEL);
    closeFile();
    // Hand the I2S port back so the microphone (and voice commands) resume.
    if (audioGateEnter("music-stop", 500)) {
        if (M5.Speaker.isRunning()) M5.Speaker.end();
        audioGateLeave("music-stop");
    }
    requestMicResume();
    Serial.println("[MUSIC] Stopped");
}

void musicVolumeStep(int dir) {
    int v = (int)s_volume + dir * VOLUME_STEP;
    if (v < 16) v = 16;
    if (v > 255) v = 255;
    s_volume = (uint8_t)v;
    M5.Speaker.setVolume(s_volume);
    char text[24];
    snprintf(text, sizeof(text), "%d%%", (int)s_volume * 100 / 255);
    showTextOverlay("Volume", text, 1200);
}

bool isMusicPlaying() {
    return s_playing;
}

MusicStatus getMusicStatus() {
    MusicStatus st;
    st.playing = s_playing;
    st.index = s_index;
    st.count = (int)s_fileCount;
    st.volume = s_volume;
    if (s_playing && s_index >= 0 && (size_t)s_index < s_fileCount) st.path = s_files[s_index];
    return st;
}

void updateMusic() {
    if (!s_playing) return;
    // Someone else took the speaker (voice playback stops us first, but be
    // safe if the I2S port was released some other way).
    if (!M5.Speaker.isRunning()) {
        s_playing = false;
        closeFile();
        return;
    }
    // Keep two chunks queued; the third buffer is the one being filled.
    while (s_playing && M5.Speaker.isPlaying(MUSIC_CHANNEL) < 2) {
        int16_t* chunk = s_chunks[s_chunkIndex];
        const size_t n = fillChunk(chunk);
        if (n > 0) {
            M5.Speaker.playRaw(chunk, n, OUT_RATE, false, 1, MUSIC_CHANNEL, false);
            s_chunkIndex = (s_chunkIndex + 1) % CHUNK_COUNT;
        }
        if (n < CHUNK_SAMPLES) {
            // End of this file.
            if (!s_singleFile && s_index + 1 < (int)s_fileCount && openIndex(s_index + 1)) continue;
            if (M5.Speaker.isPlaying(MUSIC_CHANNEL) == 0) musicStop();
            else {
                closeFile();
                s_eof = true;
            }
            break;
        }
    }
    if (s_playing && s_eof && !s_file && M5.Speaker.isPlaying(MUSIC_CHANNEL) == 0) musicStop();
}
#endif
