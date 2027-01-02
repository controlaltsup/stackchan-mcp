#include "touch_service.h"

#include <Arduino.h>
#include <M5StackChan.h>
#include <M5Unified.h>
#include <Preferences.h>
#include <string.h>

#include "face_service.h"
#include "http_server.h"
#include "mic_service.h"
#include "pcm_stream_service.h"
#include "playback_service.h"
#include "servo_service.h"
#include "touch_gesture.h"
#include "booth_mode.h"
#include "idle_face.h"
#include "led_service.h"
#include "music_player.h"
#include "pet_service.h"
#include "video_service.h"
#include "reminder_service.h"

namespace {

constexpr uint8_t TOUCH_SENSOR_ADDRESS = 0x68;
constexpr uint32_t CLICK_AFTER_SWIPE_GUARD_MS = 500;
constexpr uint32_t PETTING_DURATION_MS = 5000;
constexpr uint32_t RESUME_RETRY_INTERVAL_MS = 2000;

TouchRuntimeStatus status;
TouchTrajectoryDetector trajectoryDetector;
PettingDetector pettingDetector;
bool touchSensorExpected = false;
bool resumeRetryPending = false;
bool pettingOwnsFace = false;
uint32_t pettingStartedMs = 0;
uint32_t pettingFaceRevision = 0;
uint32_t lastResumeAttemptMs = 0;
uint32_t lastSwipeMs = 0;
WhaleFace faceBeforePetting = WHALE_CALM;
// Zones (17-dic): which pad (0 front, 1 middle, 2 back) was pressed hardest
// during the current contact, kept for the tap that is decided ~0.5 s later.
uint16_t contactIntensity[3] = {0, 0, 0};
bool contactActive = false;
int8_t lastClickZone = -1;
uint32_t lastContactMs = 0;  // last frame with any pad touched
bool alarmTouch = false;     // the current contact stopped an alarm
uint32_t alarmTouchStartMs = 0;

PressToTalk press;

void applySensitivity() {
    M5StackChan.TouchSensor.setSensitivity(SI12T_Type_Low,
                                           static_cast<SI12T_Sensitivity_Level>(status.sensitivity));
}

void clearIntensities() {
    for (uint8_t& intensity : status.intensities) {
        intensity = 0;
    }
}

void recordEvent(const char* event, uint32_t nowMs) {
    status.lastEvent = event;
    status.lastEventMs = nowMs;
}

bool audioIsBusy() {
    // "triggering" is just room noise above the threshold; only an actual
    // recording/upload should suppress the petting animation.
    const char* mic = getMicStateName();
    const bool micBusy = strcmp(mic, "recording") == 0 || strcmp(mic, "sending") == 0;
    return isPlaybackActive() || isPcmStreamActive() || micBusy;
}

void startPetting(uint32_t nowMs, bool notifyHost = true, bool shakeHead = true,
                  WhaleFace face = WHALE_HAPPY) {
    if (notifyHost) ++status.petCount;
    noteActivity();  // petting wakes the robot and resets the idle timer
    startLedPetEffect();  // pink glow, also while audio is busy
    if (audioIsBusy()) {
        ++status.suppressedPetCount;
        Serial.println("[TOUCH] Petting detected; animation suppressed while audio is busy");
        return;
    }

    const bool stillOwnsCurrentFace =
        status.pettingActive && pettingOwnsFace && getFaceCommandRevision() == pettingFaceRevision;
    if (!stillOwnsCurrentFace) {
        WhaleFace current = WHALE_CALM;
        if (whaleFaceFromName(getCurrentFaceName(), &current)) {
            // sleepy/thinking/pouty/happy are automatic or temporary faces: after petting go back to calm.
            faceBeforePetting =
                (current == WHALE_SLEEPY || current == WHALE_THINKING ||
                 current == WHALE_POUTY || current == WHALE_HAPPY ||
                 current == WHALE_SAD || current == WHALE_DIZZY) ? WHALE_CALM : current;
        }
    }

    // The compiled WHALE_HAPPY asset is koke_cheering.gif.
    setWhaleFace(face);
    pettingFaceRevision = getFaceCommandRevision();
    pettingOwnsFace = true;
    pettingStartedMs = nowMs;
    status.pettingActive = true;

    if (shakeHead && isServoReady()) {
        servoShake(true);  // limited: at most one gesture every 20 s
    }
    Serial.println("[TOUCH] Petting gesture detected");
}

void finishPettingIfDue(uint32_t nowMs) {
    if (!status.pettingActive || nowMs - pettingStartedMs < PETTING_DURATION_MS) {
        return;
    }

    status.pettingActive = false;
    if (pettingOwnsFace && getFaceCommandRevision() == pettingFaceRevision) {
        setWhaleFace(faceBeforePetting);
    }
    pettingOwnsFace = false;
}

// Green = "talk now" (2-ene, the person's exception to the own colours), while a
// recording asked for on the head is running. The microphone drops its first
// 250 ms (the noise of the finger), so the light waits for that.
constexpr uint32_t LISTEN_LIGHT_DELAY_MS = 250;
constexpr uint32_t LISTEN_LIGHT_MAX_MS = 9000;  // a recording is 8 s at most
bool listening = false;
bool listenLit = false;
uint32_t listenStartMs = 0;
uint32_t listenLightId = 0;

void updateListenLight(uint32_t nowMs) {
    if (!listening) return;
    if (!isMicRecordingActive()) {
        listening = false;
        if (listenLightId) endLedFlash(listenLightId);
        listenLightId = 0;
    } else if (!listenLit && nowMs - listenStartMs >= LISTEN_LIGHT_DELAY_MS) {
        listenLit = true;
        listenLightId = startLedFlash(0, 160, 0, LISTEN_LIGHT_MAX_MS, 300);
    }
}

// A press or a double tap: the person wants to talk.
void startListening(const char* event, uint32_t nowMs) {
    recordEvent(event, nowMs);
    if (isBoothMode()) return;
    noteActivity();
    ++status.recordRequestCount;
    if (requestTouchRecording()) {
        listening = true;
        listenLit = false;
        listenStartMs = nowMs;
        recordEvent("recording_started", nowMs);
    } else {
        ++status.recordStartFailureCount;
        recordEvent("recording_rejected", nowMs);
    }
}

void handleSwipe(TouchSwipeDirection direction, uint32_t nowMs) {
    lastSwipeMs = nowMs;
    if (pettingDetector.observe(direction, nowMs)) {
        // Not for a single swipe: a finger landing on two pads looks like one.
        press.cancel();
        recordEvent("petting", nowMs);
        startPetting(nowMs, !isBoothMode());
        petCaress();  // after the face and the head shake: the hoot makes the audio busy
        return;
    }

    recordEvent(direction == TouchSwipeDirection::FORWARD ? "swipe_forward" : "swipe_backward", nowMs);
}

}  // namespace

bool initTouchService() {
    status.suspended = false;
    status.available = M5.In_I2C.scanID(TOUCH_SENSOR_ADDRESS);
    touchSensorExpected = status.available;
    Preferences prefs;
    if (prefs.begin("touch", true)) {
        const uint8_t level = prefs.getUChar("sens", 3);
        if (level <= 7) status.sensitivity = level;
        prefs.end();
    }
    if (status.available && status.sensitivity != 3) applySensitivity();
    resumeRetryPending = false;
    clearIntensities();
    trajectoryDetector.reset();
    pettingDetector.reset();
    lastResumeAttemptMs = 0;
    lastSwipeMs = 0;
    Serial.printf("[TOUCH] Si12T %s at 0x%02x\n", status.available ? "ready" : "not found", TOUCH_SENSOR_ADDRESS);
    return status.available;
}

void updateTouchService() {
    const uint32_t nowMs = millis();
    finishPettingIfDue(nowMs);
    updateListenLight(nowMs);

    if (status.suspended) {
        return;
    }
    if (!status.available) {
        if (resumeRetryPending && nowMs - lastResumeAttemptMs >= RESUME_RETRY_INTERVAL_MS) {
            resumeTouchService();
        }
        return;
    }

    const auto& intensities = M5StackChan.TouchSensor.getIntensities();
    bool anyTouched = false;
    for (size_t i = 0; i < 3; ++i) {
        status.intensities[i] = intensities[i];
        if (intensities[i] > 0) anyTouched = true;
    }
    const PressResult pressed = press.update(anyTouched, nowMs);
    status.lastTouchMs = press.durationMs();
    if (anyTouched) {
        lastContactMs = nowMs;
        if (!contactActive) {
            contactActive = true;
            for (auto& v : contactIntensity) v = 0;
            // Any touch ends sleep mode (the touch itself still counts).
            const bool dozing = isSleepMode() || strcmp(getCurrentFaceName(), "sleepy") == 0;
            if (isSleepMode()) exitSleepMode("touch");
            if (dozing) petWokenByTouch();
            petSeen();
            // A ringing reminder/pomodoro alarm: the touch only stops it.
            if (stopAlarm("head touch")) {
                alarmTouch = true;
                alarmTouchStartMs = nowMs;
            }
        }
        for (size_t i = 0; i < 3; ++i) {
            if (contactIntensity[i] < 60000) contactIntensity[i] += intensities[i];
        }
    } else {
        contactActive = false;
    }
    if (alarmTouch) {
        // This contact stopped an alarm: no tap, double tap or hold for it.
        // A short contact ends as a click whose count is decided later (that
        // event resets -2 to -1). A contact past the hold time (500 ms) gives
        // no click at all, so -2 would stick and eat the next tap: use -1.
        const bool longContact = nowMs - alarmTouchStartMs >= 450;
        lastClickZone = longContact ? -1 : -2;
        press.cancel();
        if (!anyTouched) alarmTouch = false;
        return;
    }

    const TouchTrajectoryResult trajectory = trajectoryDetector.update(status.intensities);
    if (trajectory.hasSwipe) {
        handleSwipe(trajectory.direction, nowMs);
        return;
    }
    const bool clicked = M5StackChan.TouchSensor.wasClicked() && !trajectory.suppressClick &&
                         nowMs - lastSwipeMs > CLICK_AFTER_SWIPE_GUARD_MS;
    if (M5StackChan.TouchSensor.wasClicked() && !clicked) {
        lastClickZone = -2;  // a swipe ended this contact: not a tap
    }
    if (clicked) {
        // The mic is off while music plays, so "stop" cannot be heard: a tap
        // on the head stops the music instead.
        if (isMusicPlaying()) {
            musicStop();
            recordEvent("music_stop", nowMs);
            lastClickZone = -2;  // a second tap must not become a double tap
            return;
        }
        // A video too.
        if (stopVideo("head touch")) {
            recordEvent("video_stop", nowMs);
            lastClickZone = -2;
            return;
        }
        // The photo slideshow too: the tap only ends it.
        if (closeSlideshow("head touch")) {
            recordEvent("slideshow_stop", nowMs);
            lastClickZone = -2;
            return;
        }
#if STACKCHAN_SR_ENABLED
        // A tap closes an on-screen list/message early (e.g. the SD listing).
        // Voice build only: in the normal build a tap stays a "tap" event.
        if (isFaceOverlayActive()) {
            dismissOverlay();
            recordEvent("overlay_closed", nowMs);
            lastClickZone = -2;
            return;
        }
#endif
        // Remember the zone; single or double tap is decided ~0.5 s later.
        if (lastClickZone != -2) {
            int8_t best = 0;
            for (int8_t i = 1; i < 3; ++i) {
                if (contactIntensity[i] > contactIntensity[best]) best = i;
            }
            lastClickZone = best;
        }
        return;
    }
    if (M5StackChan.TouchSensor.wasDoubleClicked() && lastClickZone != -2) {
        // Double tap (17-dic): start listening, like a long press.
        lastClickZone = -1;
        startListening("double_tap", nowMs);
        return;
    }
    if (M5StackChan.TouchSensor.wasSingleClicked() && lastClickZone >= 0) {
        // A tap on the head sensor: a face per zone for a moment (no head
        // shake). Front: happy, middle: shy, back: smug.
        static const char* const kZoneEvent[3] = {"tap_front", "tap_middle", "tap_back"};
        static const WhaleFace kZoneFace[3] = {WHALE_HAPPY, WHALE_SHY, WHALE_SMUG};
        const int8_t zone = lastClickZone;
        lastClickZone = -1;
        recordEvent(isBoothMode() ? "booth_feedback" : kZoneEvent[zone], nowMs);
        startPetting(nowMs, false, false, kZoneFace[zone]);
        return;
    }
    if (M5StackChan.TouchSensor.wasDecideClickCount()) {
        lastClickZone = -1;  // 3+ taps, or a swipe: nothing to do
    }
    // Touch-to-talk moved from tap to long press, so a tap can be "happy".
    if (pressed == PressResult::LISTEN) {
        startListening("hold", nowMs);
    } else if (pressed == PressResult::TOO_LONG) {
        ++status.tooLongCount;
        recordEvent("hold_too_long", nowMs);
    }
}

bool touchContactRecently(uint32_t windowMs) {
    return contactActive || (lastContactMs != 0 && millis() - lastContactMs < windowMs);
}

void suspendTouchService() {
    status.suspended = true;
    press.reset();
    contactActive = false;
    lastClickZone = -1;
    clearIntensities();
    trajectoryDetector.reset();
    pettingDetector.reset();
}

bool resumeTouchService() {
    lastResumeAttemptMs = millis();
    const bool busReady = M5.In_I2C.begin();
    const bool sensorPresent = busReady && M5.In_I2C.scanID(TOUCH_SENSOR_ADDRESS);
    if (sensorPresent) {
        M5StackChan.TouchSensor.begin();
        if (status.sensitivity != 3) applySensitivity();  // begin() goes back to 3
    }

    status.available = sensorPresent;
    status.suspended = false;
    contactActive = false;
    lastClickZone = -1;
    clearIntensities();
    trajectoryDetector.reset();
    pettingDetector.reset();
    lastSwipeMs = 0;

    const bool restored = busReady && (!touchSensorExpected || sensorPresent);
    resumeRetryPending = !restored;
    if (!restored) {
        ++status.resumeFailureCount;
        Serial.printf("[TOUCH] Resume failed: bus=%s sensor=%s expected=%s\n",
                      busReady ? "ready" : "failed", sensorPresent ? "ready" : "missing",
                      touchSensorExpected ? "yes" : "no");
        return false;
    }

    Serial.printf("[TOUCH] Internal I2C resumed (sensor=%s)\n",
                  sensorPresent ? "ready" : "not present");
    return true;
}

bool setTouchSensitivity(int level) {
    if (level < 0 || level > 7) return false;
    status.sensitivity = (uint8_t)level;
    if (status.available && !status.suspended) applySensitivity();  // otherwise, on resume
    Preferences prefs;
    if (prefs.begin("touch", false)) {
        prefs.putUChar("sens", status.sensitivity);
        prefs.end();
    }
    return true;
}

TouchRuntimeStatus getTouchRuntimeStatus() {
    return status;
}
