#include "audio_test.h"

#include <M5Unified.h>
#include <ArduinoJson.h>

#include "booth_mode.h"
#include "camera_service.h"
#include "face_service.h"
#include "idle_face.h"
#include "mic_service.h"
#include "music_player.h"
#include "ota_service.h"
#include "pcm_stream_service.h"
#include "playback_service.h"
#include "reminder_service.h"
#include "sound_fx.h"
#include "time_service.h"

namespace {

enum class Phase : uint8_t { OFF, WAITING, MIC_ON, PLAYING };

constexpr uint32_t PERIOD_MS = 4000;      // from one chime to the next
constexpr uint32_t MIC_ON_MS = 1000;
constexpr uint32_t MIC_OFF_MIN_MS = 3000;
// prepareSpeakerPlayback() waits this long after stopping the microphone. Even
// chimes wait it too, so the pause since the last chime is alike in both cases.
constexpr uint32_t MIC_SETTLE_MS = 200;
constexpr uint32_t CARD_MS = 8000;        // replaced by the next one before that

Phase s_phase = Phase::OFF;
int s_count = 0;
int s_step = 0;
uint32_t s_startMs = 0;
uint32_t s_limitMs = 0;
uint32_t s_nextMs = 0;    // when the next chime is due
uint32_t s_micOnMs = 0;
const char* s_result = "never run";

bool micStep() { return s_step % 2 == 1; }

const char* phaseName() {
    switch (s_phase) {
        case Phase::WAITING: return "waiting";
        case Phase::MIC_ON: return "mic_on";
        case Phase::PLAYING: return "playing";
        default: return "off";
    }
}

// Why the test cannot run now, apart from other sounds; nullptr if it can.
const char* blockedBy() {
    if (isOtaActive()) return "firmware update in progress";
    if (isBoothMode()) return "booth mode: the microphone must stay off";
    if (isQuietHours()) return "quiet hours";
    if (isCameraSessionActive()) return "camera in use";
    if (isMusicPlaying()) return "music playing";
    if (isPcmStreamActive()) return "voice or radio playing";
    if (isAlarmRinging()) return "alarm ringing";
    return nullptr;
}

// The microphone is left to serviceMicrophoneResume(), which starts it again
// (or not, in booth mode) as after any other sound.
void finish(const char* result) {
    s_phase = Phase::OFF;
    s_result = result;
    Serial.printf("[ATEST] end at %d/%d: %s\n", s_step, s_count, result);
    if (!isOtaActive() && !isAlarmRinging()) {  // their messages stay on screen
        showRetroOverlay("Prueba de sonido", strcmp(result, "done") == 0 ? "Fin" : "Parada", 4000);
    }
}

void beginStep(int step) {
    s_step = step;
    s_phase = Phase::WAITING;
    noteActivity(0);
    char title[32];
    char body[12];
    snprintf(title, sizeof(title), "Prueba %s", micStep() ? "tras micro" : "sin micro");
    snprintf(body, sizeof(body), "%d/%d", s_step, s_count);  // short: drawn big
    showRetroOverlay(title, body, CARD_MS);
}

void playStep() {
    setAudioLogTest((uint8_t)s_step, micStep());
    const bool ok = playHelloChime();  // stops the microphone if it is on
    setAudioLogTest(0, false);
    if (!ok) {
        finish("the chime could not play");
        return;
    }
    s_nextMs = millis() + PERIOD_MS;
    s_phase = Phase::PLAYING;
    Serial.printf("[ATEST] %d/%d %s\n", s_step, s_count, micStep() ? "mic" : "nomic");
}

}  // namespace

bool isAudioTestActive() { return s_phase != Phase::OFF; }

const char* startAudioTest(int count) {
    if (isAudioTestActive()) return "another test is running";
    if (const char* why = blockedBy()) return why;
    if (isMicRecordingActive()) return "recording in progress";
    if (isPlaybackBusy() || M5.Speaker.isPlaying()) return "something is playing";
    if (!stopMicrophoneForTest()) return "microphone busy, try again";
    s_count = constrain(count, 1, AUDIO_TEST_MAX_COUNT);
    s_startMs = millis();
    s_limitMs = 10000UL + (uint32_t)s_count * (PERIOD_MS + 2000);
    s_nextMs = s_startMs + PERIOD_MS;
    s_result = "running";
    if (isSleepMode()) exitSleepMode("audio test");
    beginStep(1);
    return nullptr;
}

void updateAudioTest() {
    if (!isAudioTestActive()) return;
    if (millis() - s_startMs > s_limitMs) {
        finish("timeout");
        return;
    }
    if (const char* why = blockedBy()) {
        finish(why);
        return;
    }
    if (s_phase == Phase::PLAYING) {
        if (isPlaybackActive()) return;  // updatePlayback() ends the speaker
        if (s_step >= s_count) {
            finish("done");
        } else {
            beginStep(s_step + 1);
        }
        return;
    }
    // Voice from Claude, or any other sound, wins over the test.
    if (isPlaybackBusy()) {
        finish("another sound started");
        return;
    }
    const uint32_t now = millis();
    if (s_phase == Phase::MIC_ON) {
        if (!M5.Mic.isRunning()) {
            finish("the microphone stopped");
        } else if (now - s_micOnMs >= MIC_ON_MS) {
            playStep();
        }
        return;
    }
    if (micStep()) {
        if ((int32_t)(now - (s_nextMs - MIC_ON_MS)) < 0) return;
        if (!initMicrophone()) {
            finish("the microphone did not start");
            return;
        }
        s_micOnMs = millis();
        s_phase = Phase::MIC_ON;
    } else if ((int32_t)(now - (s_nextMs + MIC_SETTLE_MS)) >= 0 && msSinceMicStopped() >= MIC_OFF_MIN_MS) {
        playStep();
    }
}

void writeAudioTestJson(String& out) {
    JsonDocument doc;
    const bool active = isAudioTestActive();
    doc["success"] = true;
    doc["active"] = active;
    doc["step"] = s_step;
    doc["n"] = s_count;
    doc["case"] = s_step == 0 ? "" : micStep() ? "mic" : "nomic";
    doc["phase"] = phaseName();
    doc["result"] = s_result;  // "running", "done" or why it stopped
    out = "";
    serializeJson(doc, out);
}
