#include "time_service.h"
#include <time.h>

static bool s_started = false;

void initTimeService() {
    configTzTime(STACKCHAN_TZ, STACKCHAN_NTP_SERVER, "time.google.com");
    s_started = true;
    Serial.printf("[TIME] NTP started (%s, TZ %s)\n", STACKCHAN_NTP_SERVER, STACKCHAN_TZ);
}

static bool readLocal(struct tm* out) {
    if (!s_started) return false;
    const time_t now = time(nullptr);
    if (now < 1704067200) return false;  // before 2024-01-01: not synced yet
    localtime_r(&now, out);
    return true;
}

bool timeIsValid() {
    struct tm t;
    return readLocal(&t);
}

bool waitForTime(uint32_t timeoutMs) {
    const uint32_t start = millis();
    while (!timeIsValid()) {
        if (millis() - start >= timeoutMs) return false;
        delay(100);
    }
    return true;
}

int localHour() {
    struct tm t;
    return readLocal(&t) ? t.tm_hour : -1;
}

bool localClock(int* hour, int* minute) {
    struct tm t;
    if (!readLocal(&t)) return false;
    *hour = t.tm_hour;
    *minute = t.tm_min;
    return true;
}

bool isQuietHours() {
    const int h = localHour();
    if (h < 0) return false;
    constexpr int from = STACKCHAN_QUIET_FROM_HOUR;
    constexpr int to = STACKCHAN_QUIET_TO_HOUR;
    if (from == to) return false;
    return from < to ? (h >= from && h < to) : (h >= from || h < to);
}
