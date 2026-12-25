#include "reminder_service.h"
#include <M5Unified.h>
#include <time.h>
#include "face_service.h"
#include "idle_face.h"
#include "led_service.h"
#include "sound_fx.h"
#include "time_service.h"
#include "camera_service.h"
#include "mic_service.h"

static constexpr uint32_t ALARM_MAX_MS = 120000;     // rings at most 2 min
static constexpr uint32_t ALARM_BEEP_EVERY_MS = 4000;
static constexpr uint32_t ALARM_CARD_EVERY_MS = 10000;

struct Reminder {
    int id = 0;            // 0: free slot
    char text[96] = "";
    uint32_t dueMs = 0;    // millis() when it rings
};

static Reminder s_items[REMINDER_MAX];
static int s_nextId = 1;

// Alarm
static bool s_ringing = false;
static char s_alarmTitle[32] = "";
static char s_alarmText[96] = "";
static uint32_t s_alarmStartMs = 0;
static uint32_t s_lastBeepMs = 0;
static uint32_t s_lastCardMs = 0;
static uint32_t s_alarmLedId = 0;

// Pomodoro
static bool s_pomoActive = false;
static bool s_pomoWork = true;          // true: work, false: break
static uint32_t s_pomoWorkMs = 0, s_pomoBreakMs = 0;
static uint32_t s_pomoCycles = 0, s_pomoCycle = 0;   // cycle 1..cycles
static uint32_t s_pomoPhaseEndMs = 0;
static uint32_t s_pomoLastLineS = 0xFFFFFFFF;

static bool due(uint32_t now, uint32_t at) { return (int32_t)(now - at) >= 0; }

// Copy without cutting a UTF-8 character (á, ñ…) in half.
static void copyUtf8(char* dst, const char* src, size_t size) {
    strlcpy(dst, src ? src : "", size);
    size_t len = strlen(dst);
    if (len + 1 < size) return;  // nothing was cut
    size_t i = len;
    while (i > 0 && ((uint8_t)dst[i - 1] & 0xC0) == 0x80) --i;   // continuation bytes
    if (i > 0 && ((uint8_t)dst[i - 1] & 0xC0) == 0xC0) {          // lead byte of the last char
        const uint8_t lead = (uint8_t)dst[i - 1];
        const size_t need = lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : 2;
        if (len - (i - 1) < need) dst[i - 1] = '\0';
    }
}

// Pomodoro alarm that came while another alarm rang: rings right after it.
static bool s_pendingPomo = false;
static char s_pendingPomoText[48] = "";
static bool s_wakeSleepAfter = false;   // the alarm woke sleep mode: back to sleep after

static Reminder* freeSlot() {
    for (auto& r : s_items) if (r.id == 0) return &r;
    return nullptr;
}

static int addAt(const char* text, uint32_t dueMs, const char** error) {
    Reminder* r = freeSlot();
    if (!r) {
        if (error) *error = "too many reminders (max 8)";
        return 0;
    }
    r->id = s_nextId++;
    if (s_nextId <= 0) s_nextId = 1;
    copyUtf8(r->text, (text && *text) ? text : "Recordatorio", sizeof(r->text));
    r->dueMs = dueMs;
    Serial.printf("[REMIND] #%d in %lu s: %s\n", r->id, (unsigned long)((dueMs - millis()) / 1000), r->text);
    return r->id;
}

int addReminderIn(const char* text, uint32_t minutes, const char** error) {
    if (minutes < 1 || minutes > 24 * 60) {
        if (error) *error = "minutes must be 1-1440";
        return 0;
    }
    return addAt(text, millis() + minutes * 60000UL, error);
}

int addReminderAt(const char* text, int hour, int minute, const char** error) {
    if (hour < 0 || hour > 23 || minute < 0 || minute > 59) {
        if (error) *error = "time must be HH:MM";
        return 0;
    }
    if (!timeIsValid()) {
        if (error) *error = "the clock is not set yet (NTP); use minutes";
        return 0;
    }
    const time_t now = time(nullptr);
    struct tm t;
    localtime_r(&now, &t);
    t.tm_hour = hour;
    t.tm_min = minute;
    t.tm_sec = 0;
    t.tm_isdst = -1;  // let mktime work out summer/winter time for that day
    time_t at = mktime(&t);
    if (at <= now) {  // that time already passed today: tomorrow
        localtime_r(&now, &t);
        t.tm_mday += 1;
        t.tm_hour = hour;
        t.tm_min = minute;
        t.tm_sec = 0;
        t.tm_isdst = -1;
        at = mktime(&t);
    }
    return addAt(text, millis() + (uint32_t)(at - now) * 1000UL, error);
}

bool cancelReminder(int id) {
    bool found = false;
    for (auto& r : s_items) {
        if (r.id != 0 && (id == 0 || r.id == id)) {
            r.id = 0;
            found = true;
        }
    }
    return found;
}

void cancelAllReminders() { cancelReminder(0); }

bool isAlarmRinging() { return s_ringing; }

static void startAlarm(const char* title, const char* text) {
    copyUtf8(s_alarmTitle, title, sizeof(s_alarmTitle));
    copyUtf8(s_alarmText, text, sizeof(s_alarmText));
    if (isSleepMode()) {
        s_wakeSleepAfter = true;
        exitSleepMode("alarm");
    }
    if (!isQuietHours()) noteActivity(0);  // at night keep the dim night mode
    s_ringing = true;
    s_alarmStartMs = millis();
    s_lastBeepMs = 0;
    s_lastCardMs = 0;
    Serial.printf("[REMIND] Alarm: %s - %s\n", s_alarmTitle, s_alarmText);
}

bool stopAlarm(const char* reason) {
    if (!s_ringing) return false;
    s_ringing = false;
    // Close the card only if it is still ours (not a /message or photo shown since).
    if (isFaceOverlayActive() && millis() - s_lastCardMs <= ALARM_CARD_EVERY_MS + 1000) dismissOverlay();
    endLedFlash(s_alarmLedId);
    s_alarmLedId = 0;
    if (s_wakeSleepAfter && !s_pendingPomo) {
        s_wakeSleepAfter = false;
        if (!isSleepMode()) enterSleepMode();
    }
    Serial.printf("[REMIND] Alarm stopped (%s)\n", reason ? reason : "?");
    return true;
}

static void ringAlarm(uint32_t now) {
    if (now - s_alarmStartMs >= ALARM_MAX_MS) {
        stopAlarm("timeout");
        return;
    }
    const bool quiet = isQuietHours();
    if (s_lastCardMs == 0 || now - s_lastCardMs >= ALARM_CARD_EVERY_MS) {
        s_lastCardMs = now;
        showTextOverlay(s_alarmTitle, s_alarmText, ALARM_CARD_EVERY_MS + 1000);
    }
    if (s_lastBeepMs == 0 || now - s_lastBeepMs >= ALARM_BEEP_EVERY_MS) {
        s_lastBeepMs = now;
        // The robot's own colour (blue Claudio, pink Claudia); orange until
        // the PC has sent it.
        uint8_t c[3] = {255, 110, 0};
        getLedOwnColour(c);
        if (quiet) {
            s_alarmLedId = startLedFlash(c[0] / 6, c[1] / 6, c[2] / 6, 600, 600);  // dim, no sound
        } else {
            s_alarmLedId = startLedFlash(c[0], c[1], c[2], 1200, 800);
            // Not while the mic records: the beep would cut the recording.
            const char* mic = getMicStateName();
            if (strcmp(mic, "recording") != 0 && strcmp(mic, "sending") != 0) playAlarmBeep();
        }
    }
}

bool startPomodoro(uint32_t workMin, uint32_t breakMin, uint32_t cycles, const char** error) {
    if (workMin < 1 || workMin > 180 || breakMin < 1 || breakMin > 60 || cycles < 1 || cycles > 12) {
        if (error) *error = "work 1-180 min, break 1-60 min, cycles 1-12";
        return false;
    }
    s_pomoActive = true;
    s_pomoWork = true;
    s_pomoWorkMs = workMin * 60000UL;
    s_pomoBreakMs = breakMin * 60000UL;
    s_pomoCycles = cycles;
    s_pomoCycle = 1;
    s_pomoPhaseEndMs = millis() + s_pomoWorkMs;
    s_pomoLastLineS = 0xFFFFFFFF;
    noteActivity(0);
    Serial.printf("[POMO] Start: %lu min work, %lu min break, %lu cycles\n",
                  (unsigned long)workMin, (unsigned long)breakMin, (unsigned long)cycles);
    return true;
}

void stopPomodoro() {
    if (!s_pomoActive) return;
    s_pomoActive = false;
    s_pendingPomo = false;
    if (!s_ringing) s_wakeSleepAfter = false;
    setFaceStatusLine("");
    Serial.println("[POMO] Stopped");
}

static void pomoAlarm(const char* text) {
    if (s_ringing) {  // another alarm is on: this one rings right after it
        s_pendingPomo = true;
        copyUtf8(s_pendingPomoText, text, sizeof(s_pendingPomoText));
        return;
    }
    startAlarm("Pomodoro", text);
}

static void updatePomodoro(uint32_t now) {
    if (!s_pomoActive) return;
    if (due(now, s_pomoPhaseEndMs)) {
        if (s_pomoWork) {
            if (s_pomoCycle >= s_pomoCycles) {
                s_pomoActive = false;
                setFaceStatusLine("");
                pomoAlarm("¡Terminado! Buen trabajo");
                return;
            }
            s_pomoWork = false;
            s_pomoPhaseEndMs = now + s_pomoBreakMs;
            pomoAlarm("Descanso");
        } else {
            s_pomoWork = true;
            ++s_pomoCycle;
            s_pomoPhaseEndMs = now + s_pomoWorkMs;
            pomoAlarm("A trabajar");
        }
    }
    const uint32_t leftS = (s_pomoPhaseEndMs - now + 999) / 1000;
    if (leftS != s_pomoLastLineS) {
        s_pomoLastLineS = leftS;
        char line[48];
        snprintf(line, sizeof(line), "%s %lu/%lu  %02lu:%02lu", s_pomoWork ? "Trabajo" : "Descanso",
                 (unsigned long)s_pomoCycle, (unsigned long)s_pomoCycles,
                 (unsigned long)(leftS / 60), (unsigned long)(leftS % 60));
        setFaceStatusLine(line);
    }
}

void updateReminders() {
    const uint32_t now = millis();
    if (!s_ringing && s_pendingPomo) {  // a pomodoro change waited for the last alarm
        s_pendingPomo = false;
        startAlarm("Pomodoro", s_pendingPomoText);
    }
    // Never cut a ringing alarm: due reminders wait (still listed) until it ends.
    if (!s_ringing) {
        for (auto& r : s_items) {
            if (r.id != 0 && due(now, r.dueMs)) {
                char text[96];
                strlcpy(text, r.text, sizeof(text));
                r.id = 0;
                startAlarm("Recordatorio", text);
                break;  // one at a time
            }
        }
    }
    updatePomodoro(now);
    if (s_ringing) {
        // OK on the card: a touch on the screen stops it. M5.update() is paused
        // during a camera session, so the touch state is stale then.
        if (!isCameraSessionActive() && M5.Touch.getCount() > 0 && M5.Touch.getDetail(0).wasPressed()) {
            stopAlarm("screen touch");
            return;
        }
        ringAlarm(now);
    }
}

void remindersToJson(JsonObject out) {
    const uint32_t now = millis();
    JsonArray list = out["reminders"].to<JsonArray>();
    for (const auto& r : s_items) {
        if (r.id == 0) continue;
        JsonObject o = list.add<JsonObject>();
        o["id"] = r.id;
        o["text"] = r.text;
        o["in_s"] = due(now, r.dueMs) ? 0 : (r.dueMs - now) / 1000;
    }
    out["alarm_ringing"] = s_ringing;
    if (s_ringing) out["alarm_text"] = s_alarmText;
    out["clock_set"] = timeIsValid();
}

void pomodoroToJson(JsonObject out) {
    out["active"] = s_pomoActive;
    if (!s_pomoActive) return;
    const uint32_t now = millis();
    out["phase"] = s_pomoWork ? "work" : "break";
    out["cycle"] = s_pomoCycle;
    out["cycles"] = s_pomoCycles;
    out["left_s"] = due(now, s_pomoPhaseEndMs) ? 0 : (s_pomoPhaseEndMs - now) / 1000;
}
