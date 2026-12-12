#pragma once
#include <Arduino.h>

// 24 h history of the ENV unit (or the AM2302 when it is the only sensor) for
// the "Evolución (24 h)" chart on /status. Fed from updateEnvOverlay(): one
// sample at the first valid reading after boot, then one every 4 min, in a
// 360-sample ring buffer in PSRAM. A reset clears it.

static constexpr uint32_t ENV_HISTORY_INTERVAL_S = 240;
static constexpr size_t ENV_HISTORY_CAPACITY = 360;

struct EnvSample {
    uint32_t uptime_s;
    int16_t t_x10;   // °C * 10
    uint16_t h_x10;  // % * 10, ENV_HISTORY_NO_VALUE = none
    uint16_t p_x10;  // hPa * 10, 0 = none
};
static constexpr uint16_t ENV_HISTORY_NO_VALUE = 0xFFFF;

// Seconds since boot (64-bit timer, does not wrap like millis()).
uint32_t envHistoryUptimeS();

// Offer a reading; stored only if t is finite and the interval has passed.
void envHistoryOffer(float t, float h, float p);

// Copy the samples, oldest first, into a new PSRAM buffer the caller frees
// with free(). Returns nullptr (count 0) when empty or out of memory.
EnvSample* envHistorySnapshot(size_t& count);
