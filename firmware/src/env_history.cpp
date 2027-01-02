#include "env_history.h"
#include <SPIFFS.h>
#include <esp_heap_caps.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <math.h>
#include <string.h>
#include <time.h>
#include "camera_service.h"
#include "mic_service.h"
#include "music_player.h"
#include "pcm_stream_service.h"
#include "playback_service.h"
#include "sd_service.h"
#include "time_service.h"

static EnvSample* s_buf = nullptr;
static bool s_allocTried = false;
static size_t s_head = 0;   // next write index
static size_t s_count = 0;
static uint32_t s_lastUptime = 0;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

// Readings come every ~60 s (later when the sensor read is postponed), so
// accept a sample a little early rather than skipping to the next minute.
static constexpr uint32_t INTERVAL_SLACK_S = 10;

// ── File on SPIFFS (24-dic) ────────────────────────────────────────────────
// microSD first (/envhist.bin); without a card, the internal flash (SPIFFS).
static const char* const HIST_PATH = "/envhist.bin";
static constexpr uint16_t REC_MAGIC = 0xE5A1;
static constexpr size_t PENDING_MAX = 96;  // ~6 h of samples waiting for idle audio (radio on)
static constexpr size_t WRITES_PER_PASS = 8;  // so a long queue does not stall loop()

// ── Hour summaries for week, month and year (2-ene) ────────────────────────
// Same place as the day file. Never rewritten or deleted: 281 KB a year.
static const char* const HOURS_PATH = "/envhour.bin";
static constexpr size_t HOURS_DROP = 168;
static constexpr size_t HOURS_CAPACITY = 366 * 24 + HOURS_DROP;
static constexpr size_t HOURS_READ_MAX = HOURS_CAPACITY * sizeof(EnvHour);  // the end of the file is enough
static constexpr uint32_t HOURS_RETRY_MS = 300000;
static EnvHour* s_hours = nullptr;  // PSRAM, oldest first (loop task only, like all below)
static size_t s_hoursCount = 0;
static size_t s_hoursUnsaved = 0;   // the last ones, not in the file yet
static bool s_hoursLoaded = false;
static uint8_t s_hoursLoadTries = 0;
static uint32_t s_hoursFailMs = 0;  // last failed write, 0 = none
static EnvHourBuilder s_builder;

struct __attribute__((packed)) EnvRecord {
    uint32_t epoch;  // UTC seconds
    int16_t t_x10;
    uint16_t h_x10;
    uint16_t p_x10;
    uint16_t g_x10;
    uint16_t check;  // checksum of the 12 bytes above
    uint16_t magic;  // REC_MAGIC
};
static_assert(sizeof(EnvRecord) == 16, "EnvRecord must be 16 bytes");

static EnvSample s_pending[PENDING_MAX];  // samples not yet in the file (loop task only)
static size_t s_pendingCount = 0;
static bool s_loaded = false;      // today's file read back (or nothing to read)
static bool s_fileOff = false;     // no SD and SPIFFS unusable: RAM only, as before
static bool s_useSd = false;       // chosen when today's file is read back
static int s_fileDay = -1;         // local year*1000+yday of the file's samples
static uint32_t s_lastTryMs = 0;
static uint8_t s_failures = 0;     // internal-flash write failures in a row

uint32_t envHistoryUptimeS() {
    return (uint32_t)(esp_timer_get_time() / 1000000LL);  // 64-bit timer: no 49-day wrap
}

static uint16_t recordCheck(const EnvRecord& r) {
    const uint8_t* b = (const uint8_t*)&r;
    uint16_t a = 0x5A5A, c = 0;
    for (size_t i = 0; i < 12; i++) {
        a = (uint16_t)(a + b[i]);
        c = (uint16_t)(c + a);
    }
    return (uint16_t)(a ^ (c << 3) ^ (c >> 5));
}

static int localDay(time_t epoch) {
    struct tm t;
    localtime_r(&epoch, &t);
    return (t.tm_year + 1900) * 1000 + t.tm_yday;
}

static bool ensureBuffer() {
    if (!s_allocTried) {
        s_allocTried = true;
        s_buf = (EnvSample*)heap_caps_malloc(sizeof(EnvSample) * ENV_HISTORY_CAPACITY,
                                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_buf) Serial.println("[ENV] history: no PSRAM, chart disabled");
    }
    return s_buf != nullptr;
}

void envHistoryOffer(float t, float h, float p, float gasOhm) {
    if (!isfinite(t) || t < -100.0f || t > 150.0f) return;
    if (!ensureBuffer()) return;

    const uint32_t now = envHistoryUptimeS();
    if (s_count > 0 && now - s_lastUptime + INTERVAL_SLACK_S < ENV_HISTORY_INTERVAL_S) return;

    EnvSample s;
    s.uptime_s = now;
    s.t_x10 = (int16_t)lroundf(t * 10.0f);
    s.h_x10 = (isfinite(h) && h >= 0.0f && h <= 100.0f) ? (uint16_t)lroundf(h * 10.0f) : ENV_HISTORY_NO_VALUE;
    s.p_x10 = (isfinite(p) && p > 300.0f && p < 1200.0f) ? (uint16_t)lroundf(p * 10.0f) : 0;
    // kOhm * 10 fits up to 6553 kOhm; 0 (or out of range) = no gas value.
    s.g_x10 = (isfinite(gasOhm) && gasOhm >= 100.0f && gasOhm < 6.5e6f) ? (uint16_t)lroundf(gasOhm / 100.0f) : 0;

    portENTER_CRITICAL(&s_mux);
    s_buf[s_head] = s;
    s_head = (s_head + 1) % ENV_HISTORY_CAPACITY;
    if (s_count < ENV_HISTORY_CAPACITY) s_count++;
    s_lastUptime = now;
    portEXIT_CRITICAL(&s_mux);

    // Also for the file (offered from loop(), like updateEnvHistory()).
    if (s_pendingCount == PENDING_MAX) {  // audio busy for hours: drop the oldest
        memmove(s_pending, s_pending + 1, (PENDING_MAX - 1) * sizeof(EnvSample));
        s_pendingCount--;
    }
    s_pending[s_pendingCount++] = s;
}

EnvSample* envHistorySnapshot(size_t& count) {
    count = 0;
    if (!s_buf) return nullptr;
    EnvSample* out = (EnvSample*)heap_caps_malloc(sizeof(EnvSample) * ENV_HISTORY_CAPACITY,
                                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!out) return nullptr;
    portENTER_CRITICAL(&s_mux);
    const size_t n = s_count;
    const size_t start = (s_head + ENV_HISTORY_CAPACITY - n) % ENV_HISTORY_CAPACITY;
    const size_t first = min(n, ENV_HISTORY_CAPACITY - start);
    memcpy(out, s_buf + start, first * sizeof(EnvSample));
    memcpy(out + first, s_buf, (n - first) * sizeof(EnvSample));
    portEXIT_CRITICAL(&s_mux);
    count = n;
    if (n == 0) {
        free(out);
        return nullptr;
    }
    return out;
}

static bool audioBusy() {
    return isPlaybackActive() || isPcmStreamActive() || isMicRecordingActive() || isMusicPlaying() ||
           isCameraSessionActive();
}

// ── Storage: microSD, or the internal flash without a card ────────────────
static uint8_t* storeRead(size_t& len) {
    len = 0;
    if (s_useSd) {
        if (!sdExists(HIST_PATH)) return nullptr;
        return sdReadFile(HIST_PATH, &len, 64 * 1024);
    }
    if (!SPIFFS.exists(HIST_PATH)) return nullptr;
    File f = SPIFFS.open(HIST_PATH, "r");
    if (!f) return nullptr;
    const size_t size = f.size();
    uint8_t* buf = (size > 0 && size <= 64 * 1024) ? (uint8_t*)ps_malloc(size) : nullptr;
    if (buf && f.read(buf, size) != size) {
        free(buf);
        buf = nullptr;
    }
    f.close();
    if (buf) len = size;
    return buf;
}

static bool storeAppend(const char* path, const uint8_t* data, size_t len) {
    if (s_useSd) return sdAppendFile(path, data, len);
    File f = SPIFFS.open(path, FILE_APPEND);
    if (!f) return false;
    const bool ok = f.write(data, len) == len;
    f.close();
    return ok;
}

static bool storeRemove() {
    if (s_useSd) return sdRemoveFile(HIST_PATH);
    return !SPIFFS.exists(HIST_PATH) || SPIFFS.remove(HIST_PATH);
}

static void fillRecord(EnvRecord& r, uint32_t epoch, const EnvSample& s) {
    r.epoch = epoch;
    r.t_x10 = s.t_x10;
    r.h_x10 = s.h_x10;
    r.p_x10 = s.p_x10;
    r.g_x10 = s.g_x10;
    r.check = recordCheck(r);
    r.magic = REC_MAGIC;
}

// ── Hour summaries ─────────────────────────────────────────────────────────
static uint32_t lastHour() { return s_hoursCount ? s_hours[s_hoursCount - 1].hour : 0; }

static void hoursPush(const EnvHour& r) {
    if (!s_hours) return;
    if (s_hoursCount == HOURS_CAPACITY) {  // once a week after the first year
        memmove(s_hours, s_hours + HOURS_DROP, (HOURS_CAPACITY - HOURS_DROP) * sizeof(EnvHour));
        s_hoursCount -= HOURS_DROP;
        s_hoursUnsaved = min(s_hoursUnsaved, s_hoursCount);
    }
    s_hours[s_hoursCount++] = r;
    s_hoursUnsaved++;
}

static void hoursAdd(uint32_t epoch, int16_t t, uint16_t h, uint16_t p, uint16_t g) {
    const uint16_t v[ENV_CHANNELS] = {(uint16_t)(t + ENV_T_OFFSET), h == ENV_HISTORY_NO_VALUE ? (uint16_t)0 : h, p, g};
    EnvHour done;
    if (s_builder.add(epoch, v, lastHour(), done)) hoursPush(done);
}

static void hoursAddSample(const EnvSample& s) {
    // Hours "of the future", saved before the clock was corrected: out, or no new one would be taken.
    while (lastHour() > (uint32_t)(time(nullptr) / 3600)) {
        s_hoursCount--;
        if (s_hoursUnsaved) s_hoursUnsaved--;
    }
    hoursAdd((uint32_t)(time(nullptr) - (time_t)(envHistoryUptimeS() - s.uptime_s)), s.t_x10, s.h_x10, s.p_x10, s.g_x10);
}

// Appends records and reads the last one back: a full card can fail only when
// the file is closed, and close() does not say so.
static bool hoursAppend(const uint8_t* data, size_t len) {
    if (len < sizeof(EnvHour) || !storeAppend(HOURS_PATH, data, len)) return false;
    EnvHour back;
    bool ok = false;
    if (s_useSd) {
        uint8_t b;
        uint32_t total = 0;
        ok = sdReadAt(HOURS_PATH, 0, &b, 1, &total) == 1 && total >= sizeof(back) &&
             sdReadAt(HOURS_PATH, total - sizeof(back), (uint8_t*)&back, sizeof(back), &total) == (int)sizeof(back);
    } else {
        File f = SPIFFS.open(HOURS_PATH, "r");
        ok = f && f.size() >= sizeof(back) && f.seek(f.size() - sizeof(back)) &&
             f.read((uint8_t*)&back, sizeof(back)) == sizeof(back);
        if (f) f.close();
    }
    return ok && memcmp(&back, data + len - sizeof(back), sizeof(back)) == 0;
}

static void hoursSave() {
    if (!s_hoursUnsaved) return;
    if (s_hoursFailMs && millis() - s_hoursFailMs < HOURS_RETRY_MS) return;
    const EnvHour* from = s_hours + (s_hoursCount - s_hoursUnsaved);
    if (hoursAppend((const uint8_t*)from, s_hoursUnsaved * sizeof(EnvHour))) {
        s_hoursUnsaved = 0;
        s_hoursFailMs = 0;
        return;
    }
    // Repeated or cut records from a failed try are sorted out when reading.
    if (s_useSd && !sdAvailable()) s_useSd = false;  // card pulled out: next try, internal flash
    s_hoursFailMs = millis() | 1;
}

// The end of a file into PSRAM (caller frees). False = try again later.
static bool hoursReadFile(bool sd, uint8_t*& buf, size_t& len) {
    buf = nullptr;
    len = 0;
    uint32_t total = 0;
    File f;
    if (sd) {
        uint8_t b;
        const int got = sdReadAt(HOURS_PATH, 0, &b, 1, &total);
        if (got == SD_READ_BUSY) return false;
        // No file, or it could not be read? A busy card also looks like no file: believe it the third time.
        if (got < 0) return s_hoursLoadTries >= 2 && !sdExists(HOURS_PATH);
    } else {
        if (!SPIFFS.exists(HOURS_PATH)) return true;
        f = SPIFFS.open(HOURS_PATH, "r");
        if (!f) return false;
        total = f.size();
    }
    const size_t size = min((size_t)total, HOURS_READ_MAX);
    const uint32_t start = total - size;
    if (size) buf = (uint8_t*)ps_malloc(size);
    bool ok = !size || buf;
    if (ok && size && !sd) ok = f.seek(start) && f.read(buf, size) == size;
    if (f) f.close();
    for (size_t at = 0; ok && sd && at < size;) {  // one bus lock per piece: the face keeps drawing
        const size_t want = min(size - at, (size_t)(32 * 1024));
        ok = sdReadAt(HOURS_PATH, start + at, buf + at, want, &total) == (int)want;
        at += want;
    }
    if (!ok) {
        free(buf);
        buf = nullptr;
        return false;
    }
    len = size;
    return true;
}

// Reads the saved hours back. False = try again later.
static bool hoursLoad() {
    if (!s_hours) {
        s_hours = (EnvHour*)heap_caps_malloc(HOURS_CAPACITY * sizeof(EnvHour), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_hours) {
            Serial.println("[ENV] hours: no PSRAM, only the 24 h chart");
            return true;
        }
    }
    const uint32_t nowHour = (uint32_t)(time(nullptr) / 3600);
    uint8_t* buf;
    size_t len;
    if (!hoursReadFile(s_useSd, buf, len) && ++s_hoursLoadTries < 5) return false;
    size_t n = buf ? envHoursParse(buf, len, nowHour, s_hours, 0, HOURS_CAPACITY) : 0;
    free(buf);
    if (s_useSd && hoursReadFile(false, buf, len) && buf) {
        // Hours kept in the internal flash while there was no card: move them.
        n = envHoursParse(buf, len, nowHour, s_hours, n, HOURS_CAPACITY);
        if (hoursAppend(buf, len)) SPIFFS.remove(HOURS_PATH);
        free(buf);
    }
    s_hoursCount = envHoursTidy(s_hours, n);
    s_hoursUnsaved = 0;
    Serial.printf("[ENV] hours: %u read back\n", (unsigned)s_hoursCount);
    return true;
}

bool envHistoryRecent() {
    return s_count > 0 || (timeIsValid() && lastHour() + 7 * 24 > (uint32_t)(time(nullptr) / 3600));
}

EnvBucket* envHistoryBuckets(uint32_t spanS, int groupHours, size_t& count) {
    count = 0;
    const time_t now = time(nullptr);
    if (!s_hours || !timeIsValid()) return nullptr;
    const size_t total = s_hoursCount + 1;  // and the hour being filled
    const uint32_t from = (uint32_t)((now - (time_t)spanS) / 3600);
    size_t first = 0;
    while (first < s_hoursCount && s_hours[first].hour < from) first++;
    EnvBucket* out = (EnvBucket*)heap_caps_malloc((total - first) * sizeof(EnvBucket), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!out) return nullptr;
    EnvSummary sum;
    uint32_t key = 0, h0 = 0, h1 = 0;
    auto close = [&]() {
        if (!h0) return;
        EnvBucket& b = out[count++];
        const time_t end = min((time_t)(h1 + 1) * 3600, now);
        b.age_s = (uint32_t)(now - ((time_t)h0 * 3600 + end) / 2);
        for (int c = 0; c < ENV_CHANNELS; c++) b.v[c] = sum.range(c);
    };
    for (size_t i = first; i < total; i++) {
        EnvHour r;
        if (i < s_hoursCount) r = s_hours[i];
        else if (s_builder.hour) s_builder.seal(r);
        else break;
        if (r.hour < from || (time_t)r.hour * 3600 > now) continue;
        uint32_t k = r.hour;
        if (groupHours > 1) {  // groups start at local midnight
            const time_t at = (time_t)r.hour * 3600;
            struct tm t;
            localtime_r(&at, &t);
            k = (uint32_t)(((t.tm_year * 366) + t.tm_yday) * 24 + t.tm_hour / groupHours);
        }
        if (!h0 || k != key) {
            close();
            sum = EnvSummary();
            key = k;
            h0 = r.hour;
        }
        h1 = r.hour;
        for (int c = 0; c < ENV_CHANNELS; c++) sum.add(c, r.v[c].avg, r.v[c].lo, r.v[c].hi);
    }
    close();
    if (!count) {
        free(out);
        return nullptr;
    }
    return out;
}

// Reads today's records and puts them before the samples taken since boot.
static void loadToday() {
    if (!s_hoursLoaded) {
        s_useSd = sdAvailable();
        if (!hoursLoad()) return;  // card busy: again in 2 s
        s_hoursLoaded = true;
    }
    s_loaded = true;
    Serial.printf("[ENV] history file on %s\n", s_useSd ? "microSD" : "internal flash");
    const time_t nowEpoch = time(nullptr);
    const int today = localDay(nowEpoch);
    s_fileDay = today;
    size_t len = 0;
    uint8_t* data = storeRead(len);
    if (!data) return;
    EnvSample* old = (EnvSample*)heap_caps_malloc(sizeof(EnvSample) * ENV_HISTORY_CAPACITY,
                                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!old) {  // no memory: leave the file as it is
        free(data);
        return;
    }
    size_t n = 0;
    bool otherDay = false, junk = false;
    const uint32_t upNow = envHistoryUptimeS();
    // Scan byte by byte after a broken record (a power cut in the middle of
    // an append), so the records written after it are still found.
    size_t pos = 0;
    while (pos + sizeof(EnvRecord) <= len) {
        EnvRecord r;
        memcpy(&r, data + pos, sizeof(r));
        if (r.magic != REC_MAGIC || r.check != recordCheck(r)) {
            junk = true;
            pos++;
            continue;
        }
        pos += sizeof(r);
        // Any day: the hours that were not summarised before the robot went off.
        if ((time_t)r.epoch < nowEpoch - (time_t)upNow) hoursAdd(r.epoch, r.t_x10, r.h_x10, r.p_x10, r.g_x10);
        if (localDay((time_t)r.epoch) != today) {
            otherDay = true;
            continue;
        }
        if ((time_t)r.epoch >= nowEpoch) continue;  // clock went back: ignore
        const uint32_t age = (uint32_t)(nowEpoch - (time_t)r.epoch);
        if (age >= 86400 || age <= upNow) continue;  // not from before this boot
        EnvSample s;
        s.uptime_s = upNow - age;  // wraps below 0: ages (now - uptime_s) stay right
        s.t_x10 = r.t_x10;
        s.h_x10 = r.h_x10;
        s.p_x10 = r.p_x10;
        s.g_x10 = r.g_x10;
        if (n == ENV_HISTORY_CAPACITY) {  // keep the newest
            memmove(old, old + 1, (ENV_HISTORY_CAPACITY - 1) * sizeof(EnvSample));
            n--;
        }
        old[n++] = s;
    }
    if (pos < len) junk = true;  // a cut record at the end
    free(data);
    EnvHour done;
    if (s_builder.finish((uint32_t)(nowEpoch / 3600), done)) hoursPush(done);
    hoursSave();  // before the day file goes
    if (otherDay || junk) {
        // Yesterday's file, or a broken record: start the file again with
        // today's good records only (rare: once a day or after a power cut).
        // One buffer, one write. If the delete fails (bus busy), nothing is
        // written: no duplicates; it is tried again at the next boot.
        EnvRecord* recs = n ? (EnvRecord*)heap_caps_malloc(n * sizeof(EnvRecord), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) : nullptr;
        if ((n == 0 || recs) && storeRemove()) {
            for (size_t i = 0; i < n; i++) {
                fillRecord(recs[i], (uint32_t)(nowEpoch - (time_t)(upNow - old[i].uptime_s)), old[i]);
            }
            if (n) storeAppend(HIST_PATH, (const uint8_t*)recs, n * sizeof(EnvRecord));
            Serial.printf("[ENV] history file rewritten (%s)\n", otherDay ? "new day" : "broken record");
        }
        free(recs);
    }
    if (n > 0 && ensureBuffer()) {
        // New ring: the file's samples, then the ones since boot (newest kept).
        size_t m = 0;
        EnvSample* now = envHistorySnapshot(m);
        const size_t keepNow = min(m, ENV_HISTORY_CAPACITY);
        const size_t keepOld = min(n, ENV_HISTORY_CAPACITY - keepNow);
        portENTER_CRITICAL(&s_mux);
        memcpy(s_buf, old + (n - keepOld), keepOld * sizeof(EnvSample));
        if (now) memcpy(s_buf + keepOld, now + (m - keepNow), keepNow * sizeof(EnvSample));
        s_count = keepOld + keepNow;
        s_head = s_count % ENV_HISTORY_CAPACITY;
        if (keepNow == 0 && s_count > 0) s_lastUptime = s_buf[s_count - 1].uptime_s;
        portEXIT_CRITICAL(&s_mux);
        free(now);
        Serial.printf("[ENV] history: %u samples of today read back\n", (unsigned)keepOld);
    }
    free(old);
}

static void writePending(size_t maxWrites) {
    if (!s_pendingCount) return;
    const time_t nowEpoch = time(nullptr);
    const uint32_t upNow = envHistoryUptimeS();
    size_t done = 0;
    for (; done < s_pendingCount && done < maxWrites; done++) {
        const EnvSample& s = s_pending[done];
        hoursAddSample(s);  // a sample tried again is not counted twice
        if (s_fileOff) continue;
        const time_t epoch = nowEpoch - (time_t)(upNow - s.uptime_s);
        const int day = localDay(epoch);
        if (day < s_fileDay) continue;  // taken before midnight, written after: today's file only
        if (day != s_fileDay) {
            hoursSave();
            storeRemove();  // a new day: one file per day
            s_fileDay = day;
        }
        EnvRecord r;
        fillRecord(r, (uint32_t)epoch, s);
        if (!storeAppend(HIST_PATH, (const uint8_t*)&r, sizeof(r))) {
            if (s_useSd && !sdAvailable()) {
                // Card pulled out: go on in the internal flash.
                Serial.println("[ENV] history: microSD gone, using the internal flash");
                s_useSd = false;
                if (storeAppend(HIST_PATH, (const uint8_t*)&r, sizeof(r))) continue;
            }
            if (++s_failures >= (s_useSd ? 10 : 3)) {  // card full/read-only, or flash trouble
                Serial.println("[ENV] history: cannot write the file; RAM only");
                s_fileOff = true;  // the samples still count for the hour summaries
                continue;
            }
            break;  // bus busy or a write error: try again later
        }
        s_failures = 0;
    }
    if (done > 0) {
        memmove(s_pending, s_pending + done, (s_pendingCount - done) * sizeof(EnvSample));
        s_pendingCount -= done;
    }
}

void updateEnvHistory() {
    if (!timeIsValid()) return;  // without the time: nothing read, written or deleted
    if (s_loaded && !s_pendingCount && !s_hoursUnsaved) return;
    const uint32_t nowMs = millis();
    if (nowMs - s_lastTryMs < 2000) return;  // at most every 2 s
    s_lastTryMs = nowMs;
    if (audioBusy()) return;
    if (!s_loaded) loadToday();
    if (!s_loaded) return;
    writePending(WRITES_PER_PASS);
    hoursSave();
}

void envHistoryFlushNow() {
    if (!timeIsValid()) return;
    if (!s_loaded) loadToday();
    if (!s_loaded) return;
    writePending(PENDING_MAX);
    hoursSave();
}
