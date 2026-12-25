#include "music_player.h"

#include <M5Unified.h>
#if __has_include(<mp3dec.h>)
#include <mp3dec.h>  // libhelix (chmorgan__esp-libhelix-mp3, bundled with arduino-esp32 3.x)
#else
#include <libhelix-mp3/mp3dec.h>  // pschatzmann/arduino-libhelix (normal build, arduino-esp32 2.0.x)
#endif
#include "audio_gate.h"
#include "camera_service.h"
#include "audio_volume.h"
#include "config_loader.h"
#include "face_service.h"
#include "idle_face.h"
#include "mic_service.h"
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
static volatile bool s_playing = false;
static volatile bool s_stopRequested = false;
static TaskHandle_t s_loopTask = nullptr;
static bool s_singleFile = false;
static String s_files[MAX_FILES];
static size_t s_fileCount = 0;
static int s_index = -1;

static uint8_t* s_in = nullptr;      // MP3 input buffer (internal RAM, PSRAM if short)
static size_t s_inLen = 0;           // valid bytes from s_in
static size_t s_inPos = 0;           // decode position
static bool s_eof = false;
static int16_t* s_pcm = nullptr;     // one decoded frame (max 1152 x 2 ch)
static int16_t* s_chunks[CHUNK_COUNT] = {};
static int s_chunkIndex = 0;
static float s_phase = 0.0f;         // resampler position between two input samples
static int16_t s_prev = 0;           // last mono input sample

static bool allocBuffers() {
#if STACKCHAN_SR_ENABLED
    // Voice build: ESP-SR leaves ~20 KB of internal RAM and Wi-Fi aborts on
    // ESP_ERR_NO_MEM. The big buffers go to PSRAM (below), but the decoder's
    // small structs (< 4 KB each, CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL) land in
    // internal RAM: refuse below 10 KB free (the camera needs 12 KB).
    if (!s_decoder) {
        static constexpr uint32_t CAPS = MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA;
        if (heap_caps_get_free_size(CAPS) < 10 * 1024 || heap_caps_get_largest_free_block(CAPS) < 6 * 1024) {
            Serial.printf("[MUSIC] Not starting: internal DMA free %u B, largest block %u B\n",
                          (unsigned)heap_caps_get_free_size(CAPS), (unsigned)heap_caps_get_largest_free_block(CAPS));
            showTextOverlay("Music", "Low memory, try later", 2000);
            return false;
        }
    }
#endif
    // libhelix's allocator (normal build) spins forever when a malloc fails,
    // so check there is room for the ~23 KB decoder state first.
    if (!s_decoder && heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) < 32 * 1024 &&
        heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) < 32 * 1024) {
        return false;
    }
    if (!s_decoder) s_decoder = MP3InitDecoder();
    // Internal RAM decodes faster; with ESP-SR running little is left, and
    // Wi-Fi must keep its share, so fall back to PSRAM below 48 KB free.
    const bool internalOk = heap_caps_get_free_size(MALLOC_CAP_INTERNAL) > 48 * 1024;
    const uint32_t caps = internalOk ? (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) : MALLOC_CAP_SPIRAM;
    if (!s_in) s_in = (uint8_t*)heap_caps_malloc(IN_BUF_SIZE, caps);
    if (!s_pcm) s_pcm = (int16_t*)heap_caps_malloc(1152 * 2 * sizeof(int16_t), caps);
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
    // Skip an ID3v2 tag (cover art can be hundreds of KB) with one seek.
    uint8_t h[10];
    if (sdRead(s_file, h, sizeof(h)) == (int)sizeof(h) && h[0] == 'I' && h[1] == 'D' && h[2] == '3') {
        uint32_t size = ((uint32_t)(h[6] & 0x7F) << 21) | ((uint32_t)(h[7] & 0x7F) << 14) |
                        ((uint32_t)(h[8] & 0x7F) << 7) | (uint32_t)(h[9] & 0x7F);
        size += 10 + ((h[5] & 0x10) ? 10 : 0);  // header (+ footer)
        if (!sdSeek(s_file, size)) sdSeek(s_file, 0);
    } else {
        sdSeek(s_file, 0);
    }
    Serial.printf("[MUSIC] Playing %d/%u: %s\n", index + 1, (unsigned)s_fileCount, s_files[index].c_str());
    const String name = s_files[index].substring(s_files[index].lastIndexOf('/') + 1);
    showTextOverlay("Music", name.c_str(), 1500);
    return true;
}

static bool s_busyRetry = false;  // SD read refused (display bus busy)

static void refill() {
    if (s_eof) return;
    if (s_inPos > 0) {
        memmove(s_in, s_in + s_inPos, s_inLen - s_inPos);
        s_inLen -= s_inPos;
        s_inPos = 0;
    }
    const int got = sdRead(s_file, s_in + s_inLen, IN_BUF_SIZE - s_inLen);
    if (got < 0) {  // display bus busy: not the end of the file, retry next tick
        s_busyRetry = true;
        return;
    }
    if (got == 0) s_eof = true;
    s_inLen += (size_t)got;
}

// Decodes one MP3 frame into s_pcm. Returns samples per channel, 0 at end of
// file, -1 to try again on the next loop() tick (bus busy, or a long run of
// non-audio data still being skipped).
static int decodeFrame(int& channels, int& rate) {
    for (int reads = 0; reads < 32;) {
        if (s_inLen - s_inPos < MAINBUF_SIZE && !s_eof) {
            refill();
            ++reads;
            if (s_busyRetry) {
                s_busyRetry = false;
                if (s_inLen - s_inPos < MAINBUF_SIZE) return -1;
            }
        }
        if (s_inLen == s_inPos) return s_eof ? 0 : -1;
        const int sync = MP3FindSyncWord(s_in + s_inPos, s_inLen - s_inPos);
        if (sync < 0) {
            // No frame start here; keep the last bytes in case a sync word
            // straddles the block boundary.
            const size_t keep = (s_inLen - s_inPos) < 3 ? (s_inLen - s_inPos) : 3;
            s_inPos = s_inLen - keep;
            if (s_eof) return 0;
            continue;
        }
        s_inPos += sync;
        if (s_inLen - s_inPos < MAINBUF_SIZE && !s_eof) {
            refill();
            ++reads;
            s_busyRetry = false;  // decode what we have; MP3Decode reports underflow
        }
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
            if (err == ERR_MP3_INDATA_UNDERFLOW && s_inPos < s_inLen) {
                // Need more input for this frame: force a refill next pass.
                if (s_inLen - s_inPos >= MAINBUF_SIZE) s_inPos += 1;
            }
            continue;
        }
        s_inPos += 1;  // bad frame (or false sync inside cover art): resync after it
    }
    return -1;  // still skipping; continue on the next tick (keeps loop() responsive)
}

// Current decoded frame (s_frameLen/s_framePos above); kept across chunks so
// no sample is dropped.
static int s_frameCh = 1;
static int s_frameRate = OUT_RATE;

static bool s_retryLater = false;

// Fills one output chunk. Returns samples written (< CHUNK_SAMPLES at EOF).
static size_t fillChunk(int16_t* out) {
    size_t n = 0;
    while (n < CHUNK_SAMPLES) {
        if (s_framePos >= s_frameLen) {
            s_framePos = 0;
            const int got = decodeFrame(s_frameCh, s_frameRate);
            if (got < 0) {  // try again next tick, not the end of the file
                s_frameLen = 0;
                s_retryLater = true;
                break;
            }
            s_frameLen = got;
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
    if (isPlaybackBusy() || isPcmStreamActive() || isCameraSessionActive()) {
        Serial.println("[MUSIC] Speaker busy (voice playback)");
        return false;
    }
    // Never cut a recording for Claude short (touch / MCP listen).
    if (isMicRecordingActive()) {
        Serial.println("[MUSIC] Microphone is recording; not starting music");
        return false;
    }
    // Left on by the last voice line: start clean, or its idle timer would end it.
    if (!releaseIdleSpeaker()) return false;
    if (!audioGateEnter("music-start", 1000)) return false;
    if (M5.Mic.isRunning()) {
        M5.Mic.end();
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (!M5.Speaker.isRunning()) M5.Speaker.begin();
    M5.Speaker.setVolume(getAudioVolume());
    const bool ok = M5.Speaker.isRunning();
    audioGateLeave("music-start");
    return ok;
}

static void freeDecodeBuffers();

bool musicPlay(const String& path) {
    if (s_stopRequested) {  // Claude's voice is waiting for the speaker
        Serial.println("[MUSIC] Voice is taking the speaker; not starting");
        return false;
    }
    musicStop();
    releaseIdleSpeaker();  // its internal RAM may be needed just below
    if (!allocBuffers()) {
        Serial.println("[MUSIC] Out of memory");
        freeDecodeBuffers();
        return false;
    }
    if (path.length() && path.endsWith("/")) {
        s_fileCount = sdFindMp3In(path, s_files, MAX_FILES);  // one folder
        s_singleFile = false;
    } else if (path.length()) {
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
        freeDecodeBuffers();
        return false;
    }
    // One unreadable file must not abort the whole playlist.
    size_t first = 0;
    while (first < s_fileCount && !openIndex((int)first)) ++first;
    if (first == s_fileCount) {
        freeDecodeBuffers();
        return false;
    }
    if (!takeSpeaker()) {
        closeFile();
        freeDecodeBuffers();
        return false;
    }
    s_loopTask = xTaskGetCurrentTaskHandle();  // musicStop() must run here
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

// Internal RAM is scarce (WiFi, TLS, camera DMA): give the decode buffers
// back whenever nothing plays (the decoder state itself may be in PSRAM). The 0.5 s chunks stay (PSRAM, reused).
static void freeDecodeBuffers() {
    if (s_decoder) MP3FreeDecoder(s_decoder);
    s_decoder = nullptr;
    free(s_in);
    s_in = nullptr;
    free(s_pcm);
    s_pcm = nullptr;
}

void musicStop() {
    if (!s_playing) {
        closeFile();
        freeDecodeBuffers();
        return;
    }
    M5.Speaker.stop(MUSIC_CHANNEL);
    closeFile();
    // Hand the I2S port back so the microphone (and voice commands) resume.
    if (audioGateEnter("music-stop", 500)) {
        if (M5.Speaker.isRunning()) M5.Speaker.end();
        audioGateLeave("music-stop");
    }
    // Cleared last: musicYieldSpeaker() waiters continue only once the
    // speaker is really free.
    s_playing = false;
    freeDecodeBuffers();
    requestMicResume();
    Serial.println("[MUSIC] Stopped");
}

void musicVolumeStep(int dir) {
    // One volume for everything since 24-dic (audio_volume.h).
    setAudioVolume((int)getAudioVolume() + dir * VOLUME_STEP);
    char text[24];
    snprintf(text, sizeof(text), "%d%%", getAudioVolumePct());
    showTextOverlay("Volume", text, 1200);
}

void musicSetVolume(uint8_t volume) {
    setAudioVolume(volume);  // the single volume (audio_volume.h)
}

bool isMusicPlaying() {
    return s_playing;
}

MusicStatus getMusicStatus() {
    MusicStatus st;
    st.playing = s_playing;
    st.index = s_index;
    st.count = (int)s_fileCount;
    st.volume = getAudioVolume();
    if (s_playing && s_index >= 0 && (size_t)s_index < s_fileCount) st.path = s_files[s_index];
    return st;
}

bool musicYieldSpeaker(uint32_t waitMs) {
    if (!s_playing) return true;
    if (xTaskGetCurrentTaskHandle() == s_loopTask) {
        musicStop();
        return true;
    }
    // Other tasks (the PCM stream task) only ask; loop() stops the music so
    // the decoder state is never touched from two tasks at once.
    s_stopRequested = true;
    const uint32_t start = millis();
    while (s_playing && millis() - start < waitMs) vTaskDelay(pdMS_TO_TICKS(10));
    return !s_playing;
}

void updateMusic() {
    if (s_stopRequested) {
        s_stopRequested = false;
        musicStop();
        return;
    }
    if (!s_playing) return;
    // Someone else took the speaker (voice playback stops us first, but be
    // safe if the I2S port was released some other way).
    if (!M5.Speaker.isRunning()) {
        s_playing = false;
        closeFile();
        freeDecodeBuffers();
        return;
    }
    // Keep two chunks queued; the third buffer is the one being filled.
    while (s_playing && M5.Speaker.isPlaying(MUSIC_CHANNEL) < 2) {
        int16_t* chunk = s_chunks[s_chunkIndex];
        s_retryLater = false;
        const size_t n = fillChunk(chunk);
        if (n > 0) {
            // Another audio user (voice stream) may own the I2S port now:
            // never let playRaw() restart the speaker behind its back.
            if (!audioGateEnter("music-fill", 0)) break;
            const bool running = M5.Speaker.isRunning();
            if (running) M5.Speaker.playRaw(chunk, n, OUT_RATE, false, 1, MUSIC_CHANNEL, false);
            audioGateLeave("music-fill");
            if (!running) {
                musicStop();
                break;
            }
            s_chunkIndex = (s_chunkIndex + 1) % CHUNK_COUNT;
        }
        if (s_retryLater) break;  // SD busy or still skipping data: next tick
        if (n < CHUNK_SAMPLES) {
            // End of this file.
            if (!s_singleFile) {
                int nextIdx = s_index + 1;
                while (nextIdx < (int)s_fileCount && !openIndex(nextIdx)) ++nextIdx;
                if (nextIdx < (int)s_fileCount) continue;
            }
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

// ── WAV files (recordings) ──────────────────────────────────────────────────
static uint16_t rd16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t rd32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

bool sdPlayWav(const String& path, String& err) {
    // startPcmPlayback() takes at most 2 MB (MAX_PCM_BYTES): ~43 s at 24 kHz.
    static constexpr size_t MAX_OUT_BYTES = 2 * 1024 * 1024;
    if (isPlaybackBusy() || isPcmStreamActive() || isCameraSessionActive() || isMicRecordingActive()) {
        err = "speaker or microphone busy";
        return false;
    }
    size_t len = 0;
    uint8_t* file = sdReadFile(path, &len, WAV_MAX_BYTES);
    if (!file) {
        err = "cannot read the file (missing, empty, larger than 2 MB, or no SD card)";
        return false;
    }
    // RIFF/WAVE: walk the chunks for "fmt " and "data".
    uint16_t format = 0, channels = 0, bits = 0;
    uint32_t rate = 0;
    const uint8_t* data = nullptr;
    size_t dataLen = 0;
    if (len >= 12 && memcmp(file, "RIFF", 4) == 0 && memcmp(file + 8, "WAVE", 4) == 0) {
        size_t pos = 12;
        while (pos + 8 <= len) {
            const uint32_t size = rd32(file + pos + 4);
            const size_t body = pos + 8;
            const size_t avail = len - body;
            if (memcmp(file + pos, "fmt ", 4) == 0 && size >= 16 && avail >= 16) {
                format = rd16(file + body);
                channels = rd16(file + body + 2);
                rate = rd32(file + body + 4);
                bits = rd16(file + body + 14);
            } else if (memcmp(file + pos, "data", 4) == 0) {
                data = file + body;
                dataLen = size < avail ? size : avail;  // tolerate a short last chunk
                break;
            }
            if (size > avail) break;
            pos = body + size + (size & 1);  // chunks are word aligned
        }
    }
    if (!data || format != 1 || bits != 16 || channels < 1 || channels > 2 || rate < 8000 || rate > 48000) {
        free(file);
        err = "unsupported WAV (need PCM 16-bit, mono/stereo, 8-48 kHz)";
        return false;
    }
    const size_t frames = dataLen / (2u * channels);
    const uint64_t outFrames64 = (uint64_t)frames * OUT_RATE / rate;
    if (frames < 2 || outFrames64 < 2 || outFrames64 * 2 > MAX_OUT_BYTES) {
        free(file);
        err = frames < 2 ? "WAV has no audio" : "WAV too long (max ~43 s once resampled to 24 kHz)";
        return false;
    }
    const size_t outFrames = (size_t)outFrames64;
    int16_t* out = (int16_t*)ps_malloc(outFrames * sizeof(int16_t));
    if (!out) {
        free(file);
        err = "out of memory";
        return false;
    }
    // data may be odd-aligned inside the file buffer: read bytes, not int16_t*.
    auto sampleAt = [&](size_t f) -> int32_t {
        const uint8_t* p = data + f * 2u * channels;
        int32_t v = (int16_t)rd16(p);
        if (channels == 2) v = (v + (int16_t)rd16(p + 2)) / 2;
        return v;
    };
    // 16.16 fixed point (the S3 has no double FPU; this runs on loop()).
    const uint32_t step = (uint32_t)(((uint64_t)rate << 16) / OUT_RATE);
    uint64_t pos = 0;
    for (size_t i = 0; i < outFrames; ++i, pos += step) {
        size_t k = (size_t)(pos >> 16);
        if (k >= frames) k = frames - 1;
        const int32_t f = (int32_t)(pos & 0xFFFF);
        const int32_t a = sampleAt(k);
        const int32_t b = sampleAt(k + 1 < frames ? k + 1 : k);
        out[i] = (int16_t)(a + (int32_t)(((int64_t)(b - a) * f) >> 16));
        if ((i & 0x3FFF) == 0x3FFF) yield();
    }
    free(file);
    musicStop();  // only now: a bad file never interrupts the music
    const PcmPlaybackResult r = startPcmPlayback((uint8_t*)out, outFrames * sizeof(int16_t),
                                                 String("sd-wav-") + String(millis()), true);
    if (r != PCM_PLAYBACK_OK && r != PCM_PLAYBACK_QUEUED && r != PCM_PLAYBACK_SPEAKER_FAILED) {
        free(out);  // not taken by playback
        err = r == PCM_PLAYBACK_INVALID ? "WAV too long for the speaker buffer" : "speaker busy";
        return false;
    }
    if (r == PCM_PLAYBACK_SPEAKER_FAILED) {
        err = "speaker failed to start";
        return false;
    }
    const String name = path.substring(path.lastIndexOf('/') + 1);
    showTextOverlay("Play", name.c_str(), 1500);
    Serial.printf("[MUSIC] WAV %s: %u Hz %u ch -> %u samples at 24 kHz\n", path.c_str(), (unsigned)rate,
                  (unsigned)channels, (unsigned)outFrames);
    return true;
}
