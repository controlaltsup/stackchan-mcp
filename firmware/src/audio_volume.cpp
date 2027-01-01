#include "audio_volume.h"
#include <M5Unified.h>
#include <Preferences.h>
#include <time.h>
#include "config_loader.h"
#include "time_service.h"

static volatile uint8_t s_volume = SPEAKER_VOLUME;         // the saved one
static volatile uint8_t s_workVolume = AUDIO_VOLUME_MIN;   // in use in work hours
static volatile bool s_working = false;

// Public holidays: national, regional and local. The same every
// year, except the last ones. Keep in step with mcp_server/weather_offer.py.
struct HolidayDate { int16_t year; uint8_t month, day; };  // year 0: every year
static constexpr HolidayDate HOLIDAYS[] = {
    {0, 1, 1}, {0, 1, 6}, {0, 5, 1}, {0, 5, 17}, {0, 6, 24}, {0, 7, 25}, {0, 8, 15},
    {0, 10, 12}, {0, 11, 1}, {0, 12, 6}, {0, 12, 8}, {0, 12, 25},
    // Only some years (published every autumn): add them here.
    {2027, 3, 19},
};

// Day of the year (0 = 1 January, as tm_yday) of Easter Sunday.
static int easterYday(int year) {
    const int a = year % 19, b = year / 100, c = year % 100;
    const int h = (19 * a + b - b / 4 - (b - (b + 8) / 25 + 1) / 3 + 15) % 30;
    const int l = (32 + 2 * (b % 4) + 2 * (c / 4) - h - c % 4) % 7;
    const int n = h + l - 7 * ((a + 11 * h + 22 * l) / 451) + 114;
    const bool leap = year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
    return (n / 31 == 3 ? 59 : 90) + (leap ? 1 : 0) + n % 31;
}

static bool isHoliday(const struct tm& t) {
    const int year = t.tm_year + 1900;
    for (const HolidayDate& h : HOLIDAYS) {
        if ((h.year == 0 || h.year == year) && h.month == t.tm_mon + 1 && h.day == t.tm_mday) return true;
    }
    const int fromEaster = t.tm_yday - easterYday(year);
    return fromEaster == -47 || fromEaster == -3 || fromEaster == -2;  // Carnival Tuesday, Holy Thursday, Good Friday
}

static bool isWorkHours() {
    if (!timeIsValid()) return false;
    const time_t now = time(nullptr);
    struct tm t;
    localtime_r(&now, &t);
    if (isHoliday(t)) return false;
    const int minute = t.tm_hour * 60 + t.tm_min;
    if (minute < 8 * 60) return false;
    if (t.tm_wday >= 1 && t.tm_wday <= 4) return minute < 17 * 60 + 30;  // Mon-Thu
    return t.tm_wday == 5 && minute < 15 * 60;                           // Fri
}

static uint8_t clampVolume(int v) {
    if (v < AUDIO_VOLUME_MIN) v = AUDIO_VOLUME_MIN;
    if (v > 255) v = 255;
    return (uint8_t)v;
}

void initAudioVolume() {
    Preferences prefs;
    if (prefs.begin("audio", true)) {
        s_volume = clampVolume(prefs.getUChar("vol", SPEAKER_VOLUME));
        prefs.end();
    }
    Serial.printf("[AUDIO] Volume %u (%d %%)\n", (unsigned)s_volume, getAudioVolumePct());
}

void updateAudioVolume() {
    static uint32_t s_checkedMs = 0;
    if (s_checkedMs != 0 && millis() - s_checkedMs < 1000) return;
    s_checkedMs = millis() | 1;
    const bool working = isWorkHours();
    if (working == s_working) return;
    s_workVolume = AUDIO_VOLUME_MIN;
    s_working = working;
    M5.Speaker.setVolume(getAudioVolume());  // also what is playing now
    Serial.printf("[AUDIO] Work hours %s: volume %d %%\n", working ? "on" : "off", getAudioVolumePct());
}

uint8_t getAudioVolume() {
    return s_working ? s_workVolume : s_volume;
}

int getAudioVolumePct() {
    return ((int)getAudioVolume() * 100 + 127) / 255;
}

void setAudioVolume(int volume) {
    const uint8_t v = clampVolume(volume);
    M5.Speaker.setVolume(v);
    if (s_working) {
        s_workVolume = v;
        return;
    }
    if (v == s_volume) return;
    s_volume = v;
    Preferences prefs;
    if (prefs.begin("audio", false)) {
        prefs.putUChar("vol", v);
        prefs.end();
    }
}

int32_t audioStreamGainQ8() {
    const int32_t g = ((int32_t)getAudioVolume() * 256 + SPEAKER_VOLUME / 2) / SPEAKER_VOLUME;
    return g > 256 ? 256 : g;
}
