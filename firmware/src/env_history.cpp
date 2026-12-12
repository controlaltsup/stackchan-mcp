#include "env_history.h"
#include <esp_heap_caps.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <math.h>
#include <string.h>

static EnvSample* s_buf = nullptr;
static bool s_allocTried = false;
static size_t s_head = 0;   // next write index
static size_t s_count = 0;
static uint32_t s_lastUptime = 0;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

// Readings come every ~60 s (later when the sensor read is postponed), so
// accept a sample a little early rather than skipping to the next minute.
static constexpr uint32_t INTERVAL_SLACK_S = 10;

uint32_t envHistoryUptimeS() {
    return (uint32_t)(esp_timer_get_time() / 1000000LL);  // 64-bit timer: no 49-day wrap
}

void envHistoryOffer(float t, float h, float p) {
    if (!isfinite(t) || t < -100.0f || t > 150.0f) return;
    if (!s_allocTried) {
        s_allocTried = true;
        s_buf = (EnvSample*)heap_caps_malloc(sizeof(EnvSample) * ENV_HISTORY_CAPACITY,
                                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_buf) Serial.println("[ENV] history: no PSRAM, chart disabled");
    }
    if (!s_buf) return;

    const uint32_t now = envHistoryUptimeS();
    if (s_count > 0 && now - s_lastUptime + INTERVAL_SLACK_S < ENV_HISTORY_INTERVAL_S) return;

    EnvSample s;
    s.uptime_s = now;
    s.t_x10 = (int16_t)lroundf(t * 10.0f);
    s.h_x10 = (isfinite(h) && h >= 0.0f && h <= 100.0f) ? (uint16_t)lroundf(h * 10.0f) : ENV_HISTORY_NO_VALUE;
    s.p_x10 = (isfinite(p) && p > 300.0f && p < 1200.0f) ? (uint16_t)lroundf(p * 10.0f) : 0;

    portENTER_CRITICAL(&s_mux);
    s_buf[s_head] = s;
    s_head = (s_head + 1) % ENV_HISTORY_CAPACITY;
    if (s_count < ENV_HISTORY_CAPACITY) s_count++;
    s_lastUptime = now;
    portEXIT_CRITICAL(&s_mux);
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
