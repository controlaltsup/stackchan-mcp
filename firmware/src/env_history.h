#pragma once
#include <Arduino.h>
#include "env_hours.h"

// 24 h history of the ENV unit (or the AM2302 when it is the only sensor) for
// the "Evolución (24 h)" chart on /status. Fed from updateEnvOverlay(): one
// sample at the first valid reading after boot, then one every 4 min, in a
// 360-sample ring buffer in PSRAM.
//
// Since 24-dic the samples of the current day (local time, Madrid) are also
// kept in a file, /envhist.bin on the microSD (on the internal flash, SPIFFS,
// when there is no card), so a reset or an update over Wi-Fi does not lose them:
// - one 16-byte record per sample, appended (a power cut can only break the
//   last record, which is skipped on load and the file rewritten clean);
// - written from loop() only when nothing is playing or recording (a flash
//   write stalls the audio for a moment); while busy they wait in RAM;
// - after boot, once NTP gives the time, today's records are read back with
//   their real age, so the time the robot was off shows as a gap;
// - the first sample of a new day deletes the file and starts a new one.
//   Nothing is deleted while the clock is unknown.
//
// Since 2-ene each finished hour is also summarised (average, lowest and
// highest) in /envhour.bin, in the same place, for the week, month and year
// charts. That file only grows (281 KB a year); the last year is kept in PSRAM.

static constexpr uint32_t ENV_HISTORY_INTERVAL_S = 240;
static constexpr size_t ENV_HISTORY_CAPACITY = 360;

struct EnvSample {
    uint32_t uptime_s;  // samples read back from the file get "uptime" before boot (wraps; ages stay right)
    int16_t t_x10;   // °C * 10
    uint16_t h_x10;  // % * 10, ENV_HISTORY_NO_VALUE = none
    uint16_t p_x10;  // hPa * 10, 0 = none
    uint16_t g_x10;  // gas kOhm * 10 (ENV Pro), 0 = none (24-dic)
};
static constexpr uint16_t ENV_HISTORY_NO_VALUE = 0xFFFF;

// Seconds since boot (64-bit timer, does not wrap like millis()).
uint32_t envHistoryUptimeS();

// Offer a reading; stored only if t is finite and the interval has passed.
void envHistoryOffer(float t, float h, float p, float gasOhm = NAN);

// Copy the samples, oldest first, into a new PSRAM buffer the caller frees
// with free(). Returns nullptr (count 0) when empty or out of memory.
EnvSample* envHistorySnapshot(size_t& count);

// One point of the week, month or year chart.
struct EnvBucket {
    uint32_t age_s;  // age of its middle
    EnvRange v[ENV_CHANNELS];
};
// Hour summaries of the last spanS seconds in groups of 1, 4 or 24 local hours,
// oldest first, in a PSRAM buffer the caller frees with free(). nullptr (count
// 0) when there is nothing yet. loop() task ONLY.
EnvBucket* envHistoryBuckets(uint32_t spanS, int groupHours, size_t& count);

// True if there are readings of the last 7 days (loop() task ONLY).
bool envHistoryRecent();

// loop() task: reads today's file back once the clock is set, then writes
// the waiting samples when the audio is idle.
void updateEnvHistory();

// Write the waiting samples now, even during audio (before ESP.restart(),
// e.g. at the end of an update over Wi-Fi). loop() task ONLY (serviceOta()
// runs there): it is not safe from another task.
void envHistoryFlushNow();
