#pragma once
#include <math.h>
#include <stdint.h>
#include <string.h>
#include <algorithm>

// Hour summaries for the week, month and year charts on /status (2-ene).
// Pure logic, no Arduino: see test/test_env_hours. Storage is in env_history.cpp.

// Channels: temperature, humidity, pressure, gas. Values x10, 0 = none; the
// temperature is stored + 2000 so that it is never 0 or negative.
enum { ENV_T, ENV_H, ENV_P, ENV_G, ENV_CHANNELS };
static constexpr int32_t ENV_T_OFFSET = 2000;

struct EnvRange {
    uint16_t avg, lo, hi;
};

// One record of the file, 32 bytes. Records are only ever appended.
struct __attribute__((packed)) EnvHour {
    uint32_t hour;  // UTC seconds / 3600
    EnvRange v[ENV_CHANNELS];
    uint16_t check;
    uint16_t magic;
};
static_assert(sizeof(EnvHour) == 32, "EnvHour must be 32 bytes");
static constexpr uint16_t ENV_HOUR_MAGIC = 0xE5B2;

inline uint16_t envHourCheck(const EnvHour& r) {
    const uint8_t* b = (const uint8_t*)&r;
    uint16_t a = 0x5A5A, c = 0;
    for (size_t i = 0; i < 28; i++) {
        a = (uint16_t)(a + b[i]);
        c = (uint16_t)(c + a);
    }
    return (uint16_t)(a ^ (c << 3) ^ (c >> 5));
}

// Running summary of several values (samples of an hour, or hours of a day).
struct EnvSummary {
    uint32_t sum[ENV_CHANNELS] = {};
    uint16_t n[ENV_CHANNELS] = {}, lo[ENV_CHANNELS] = {}, hi[ENV_CHANNELS] = {};

    void add(int ch, uint16_t avg, uint16_t low, uint16_t high) {
        if (!avg) return;
        if (!n[ch] || low < lo[ch]) lo[ch] = low;
        if (!n[ch] || high > hi[ch]) hi[ch] = high;
        sum[ch] += avg;
        n[ch]++;
    }
    EnvRange range(int ch) const {
        if (!n[ch]) return {0, 0, 0};
        return {(uint16_t)((sum[ch] + n[ch] / 2) / n[ch]), lo[ch], hi[ch]};
    }
};

// Turns samples (in time order) into one record per hour.
struct EnvHourBuilder {
    uint32_t hour = 0;       // hour being filled, 0 = none
    uint32_t lastEpoch = 0;  // newest sample taken
    EnvSummary s;

    void seal(EnvHour& out) {
        out.hour = hour;
        for (int c = 0; c < ENV_CHANNELS; c++) out.v[c] = s.range(c);
        out.check = envHourCheck(out);
        out.magic = ENV_HOUR_MAGIC;
    }
    // v: the four channels as stored. lastSaved: newest hour already in the
    // history. True if `out` holds a finished hour.
    bool add(uint32_t epoch, const uint16_t v[ENV_CHANNELS], uint32_t lastSaved, EnvHour& out) {
        const uint32_t h = epoch / 3600;
        if (h <= lastSaved) return false;
        if (hour && epoch + 7200 < lastEpoch) {  // the clock was corrected backwards
            hour = 0;
            lastEpoch = 0;
        }
        if (lastEpoch && epoch < lastEpoch + 60) return false;  // the same sample, offered again
        const bool done = finish(h, out);
        if (!hour) {
            hour = h;
            s = EnvSummary();
        }
        for (int c = 0; c < ENV_CHANNELS; c++) s.add(c, v[c], v[c], v[c]);
        lastEpoch = epoch;
        return done;
    }
    // Closes the hour being filled if it is before nowHour.
    bool finish(uint32_t nowHour, EnvHour& out) {
        if (!hour || hour >= nowHour) return false;
        seal(out);
        hour = 0;
        return true;
    }
};

// Reads the good records of a piece of the file into out[max], after the n
// already there. Scans byte by byte over a broken one (power cut in a write).
// If it gets full, the oldest ones of the file go.
inline size_t envHoursParse(const uint8_t* data, size_t len, uint32_t nowHour, EnvHour* out, size_t n, size_t max) {
    size_t pos = 0;
    while (pos + sizeof(EnvHour) <= len) {
        EnvHour r;
        memcpy(&r, data + pos, sizeof(r));
        if (r.magic != ENV_HOUR_MAGIC || r.check != envHourCheck(r)) {
            pos++;
            continue;
        }
        pos += sizeof(r);
        if (r.hour > nowHour) continue;  // written with a wrong clock
        if (n == max) {
            const size_t drop = max / 64 + 1;
            memmove(out, out + drop, (max - drop) * sizeof(EnvHour));
            n -= drop;
        }
        out[n++] = r;
    }
    return n;
}

// Time order, one record per hour. Returns the new count.
inline size_t envHoursTidy(EnvHour* a, size_t n) {
    bool sorted = true;
    for (size_t i = 1; i < n && sorted; i++) sorted = a[i - 1].hour < a[i].hour;
    if (sorted) return n;
    std::sort(a, a + n, [](const EnvHour& x, const EnvHour& y) { return x.hour < y.hour; });
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        if (k && a[k - 1].hour == a[i].hour) continue;
        if (k != i) a[k] = a[i];
        k++;
    }
    return k;
}
