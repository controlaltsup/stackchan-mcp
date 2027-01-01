#include "pet_service.h"

#include <Preferences.h>
#include <atomic>
#include <time.h>

#include "audio_test.h"
#include "booth_mode.h"
#include "camera_service.h"
#include "face_service.h"
#include "idle_face.h"
#include "led_service.h"
#include "mic_service.h"
#include "music_player.h"
#include "pcm_stream_service.h"
#include "pet_rules.h"
#include "pet_voice.h"
#include "playback_service.h"
#include "reminder_service.h"
#include "servo_service.h"
#include "sound_fx.h"
#include "time_service.h"
#include "touch_service.h"
#include "dance_service.h"

namespace {

constexpr uint32_t CARESS_EVERY_MS = 3000;    // affection counts, mashing does not
constexpr uint32_t SAVE_AFTER_MS = 30000;     // spare the flash
constexpr uint32_t SEEN_STEP_S = 600;         // the last visit is kept to 10 minutes
constexpr uint32_t HOOT_EVERY_MS = 20000;
constexpr uint32_t CHURU_MS = 3500;
constexpr uint32_t CURIOUS_EVERY_MS = 600000; // picked up often: no call every time
constexpr uint32_t DIZZY_EVERY_MS = 10000;
constexpr uint32_t CALL_WAIT_MS = 3000;       // later than this it makes no sense
constexpr uint32_t HUNGRY_EVERY_MS = 3600000UL;
constexpr uint8_t FIRST_FULL = 50;            // before its first churu

bool loaded = false;
uint32_t points = 0;
uint32_t lastSeen = 0;  // unix seconds, 0: never
pet::Food food;
std::atomic<uint8_t> wear{pet::WEAR_NONE};
std::atomic<uint32_t> churuSince{0};

bool dirty = false;
uint32_t dirtySinceMs = 0;
uint32_t lastCaressMs = 0;
uint32_t lastHootMs = 0;
uint32_t lastHungryMs = 0;
bool gladPending = false;
bool soundsOn = true;
pet::Temper temper;
uint32_t lastCuriousMs = 0;
uint32_t lastDizzyMs = 0;

// A call waits a little: a lift may be the start of a shake, and another sound may be ending.
struct PendingCall {
    bool on = false, handsOff = false;  // handsOff: not with a finger on the head
    pet::Call call = pet::Call::HELLO;
    uint32_t sinceMs = 0, delayMs = 0;
} pendingCall;

uint32_t clockNow() { return timeIsValid() ? (uint32_t)time(nullptr) : 0; }

void load() {
    if (loaded) return;
    loaded = true;
    Preferences prefs;
    food.full = FIRST_FULL;
    if (!prefs.begin("pet", true)) return;  // nothing saved yet
    points = prefs.getUInt("points", 0);
    lastSeen = prefs.getUInt("seen", 0);
    food.at = prefs.getUInt("foodAt", 0);
    food.full = min<uint8_t>(prefs.getUChar("full", FIRST_FULL), 100);
    const uint8_t w = prefs.getUChar("wear", pet::WEAR_NONE);
    wear.store(w < pet::WEARS ? w : (uint8_t)pet::WEAR_NONE);
    soundsOn = prefs.getUChar("sounds", 1) != 0;
    prefs.end();
}

void save() {
    dirty = false;
    Preferences prefs;
    if (!prefs.begin("pet", false)) return;
    prefs.putUInt("points", points);
    prefs.putUInt("seen", lastSeen);
    prefs.putUInt("foodAt", food.at);
    prefs.putUChar("full", food.full);
    prefs.putUChar("wear", wear.load());
    prefs.end();
}

void saveLater() {
    if (dirty) return;
    dirty = true;
    dirtySinceMs = millis();
}

bool isMicTaken() {
    const char* mic = getMicStateName();
    return strcmp(mic, "recording") == 0 || strcmp(mic, "sending") == 0;
}

// The greeting waits for a quiet moment: the finger may be there to talk to it.
bool canGreet() {
    return !isSleepMode() && !isFaceOverlayActive() && !touchContactRecently(1500) && !isMicTaken() &&
           !isPlaybackBusy() && !isPcmStreamActive() && !isCameraSessionActive() && !isDancing();
}

// A sound of its own never cuts music, voice or a recording, nor sounds at night
// (nor while the clock is unknown: it could be night).
bool canSound() {
    return timeIsValid() && !isQuietHours() && !isBoothMode() && !isSleepMode() && !isMusicPlaying() &&
           !isPlaybackBusy() && !isPcmStreamActive() && !isCameraSessionActive() && !isAudioTestActive() &&
           !isMicTaken();
}

bool isPetFace() { return getFaceStyle() != FACE_STYLE_OFFICIAL; }

bool callNow(pet::Call call) { return playPetCall(getFaceStyle(), call); }

void callSoon(pet::Call call, uint32_t delayMs, bool handsOff) {
    load();
    if (!soundsOn || !isPetFace()) return;
    pendingCall.on = true;
    pendingCall.handsOff = handsOff;
    pendingCall.call = call;
    pendingCall.sinceMs = millis();
    pendingCall.delayMs = delayMs;
}

void updateCall(uint32_t now) {
    if (!pendingCall.on) return;
    const uint32_t age = now - pendingCall.sinceMs;
    if (age < pendingCall.delayMs) return;
    if (age > CALL_WAIT_MS) {
        pendingCall.on = false;
        return;
    }
    // "triggering": somebody may be starting to talk to it.
    if (!canSound() || isAlarmRinging() || strcmp(getMicStateName(), "triggering") == 0 ||
        (pendingCall.handsOff && touchContactRecently(1000))) return;
    pendingCall.on = false;
    // The calls that are not to be repeated count only once they are heard.
    if (pendingCall.call == pet::Call::CURIOUS) lastCuriousMs = now ? now : 1;
    if (pendingCall.call == pet::Call::DIZZY) lastDizzyMs = now ? now : 1;
    if (soundsOn && isPetFace()) callNow(pendingCall.call);
}

// True if it went up a level.
bool addPoints(uint32_t more) {
    const int before = pet::levelOf(points);
    points += more;
    saveLater();
    const int level = pet::levelOf(points);
    if (level == before) return false;
    save();  // a level is not to be lost
    const uint8_t gift = pet::earnedAt(level);
    char text[64];
    if (gift != pet::WEAR_NONE) {
        snprintf(text, sizeof(text), "¡Nivel %d! Ya tengo %s", level, pet::wearInfo(gift).name);
    } else {
        snprintf(text, sizeof(text), "¡Nivel %d!", level);
    }
    showSubtitle(text, 6000);
    return true;
}

}  // namespace

void petSeen() {
    load();
    const uint32_t now = clockNow();
    if (!now) return;
    if (pet::missedYou(lastSeen, now)) gladPending = true;
    if (lastSeen && now >= lastSeen && now - lastSeen < SEEN_STEP_S) return;
    lastSeen = now;
    if (gladPending) save();
    else saveLater();
}

void petCaress() {
    load();
    petSeen();
    const uint32_t now = millis();
    if (lastCaressMs && now - lastCaressMs < CARESS_EVERY_MS) return;
    lastCaressMs = now;
    const bool grew = addPoints(1);
    if (gladPending) return;  // that greeting has its own sound
    if (!grew && petFullness() <= pet::HUNGRY && (!lastHungryMs || now - lastHungryMs > HUNGRY_EVERY_MS)) {
        lastHungryMs = now;
        showSubtitle("Tengo hambre... ¿un churu?", 5000);
    }
    // The owl hoots, the cat purrs, the otter chuckles and the squirrel mucks, softly, and never at night.
    if (soundsOn && isPetFace() && canSound() &&
        (!lastHootMs || now - lastHootMs > HOOT_EVERY_MS)) {
        lastHootMs = now;
        // The sound sets its own face: hold the happy one over it.
        if (callNow(pet::Call::LOVE)) showFaceMoment(WHALE_SHY, 4000);
    }
}

void petLifted(bool dozing) {
    if (!isPetFace()) return;
    const uint32_t now = millis();
    if (dozing) {
        const bool badly = pet::wokenBadly(&temper, now, isQuietHours());
        showFaceMoment(badly ? WHALE_GRUMPY : WHALE_PLAYFUL, 4000);
        callSoon(badly ? pet::Call::GRUMPY : pet::Call::PLAYFUL, 500, true);
        return;
    }
    if (isMusicPlaying() || isDancing()) {  // carried along with the song
        showFaceMoment(WHALE_PLAYFUL, 3000);
        return;
    }
    showFaceMoment(WHALE_CURIOUS, 3000);
    if (!lastCuriousMs || now - lastCuriousMs > CURIOUS_EVERY_MS) callSoon(pet::Call::CURIOUS, 500, true);
}

void petTilted(uint32_t faceMs) {
    if (!isPetFace()) return;
    showFaceMoment(WHALE_DIZZY, faceMs);
    if (!lastDizzyMs || millis() - lastDizzyMs > DIZZY_EVERY_MS) callSoon(pet::Call::DIZZY, 0, false);
}

void petLevelAgain() {
    if (isPetFace()) showFaceMoment(WHALE_CALM, 1);  // ends the dizzy one
}

void petShaken() {
    const bool again = pet::shakenAgain(&temper, millis());
    if (!isPetFace()) return;
    showFaceMoment(again ? WHALE_POUTY : WHALE_DIZZY, 4000);
    callSoon(again ? pet::Call::ANGRY : pet::Call::DIZZY, 0, false);
}

void petWokenByTouch() {
    if (!isPetFace()) return;
    noteActivity();  // awake from the first contact on: the next one does not wake it again
    if (pet::wokenBadly(&temper, millis(), isQuietHours())) showFaceMoment(WHALE_GRUMPY, 4000);
}

void petHello() {
    load();
    if (!soundsOn || !isPetFace() || !callNow(pet::Call::HELLO)) playHelloChime();
}

bool arePetSoundsOn() { load(); return soundsOn; }
void setPetSounds(bool on) {
    load();
    if (soundsOn == on) return;
    soundsOn = on;
    if (!on) pendingCall.on = false;
    Preferences prefs;
    if (!prefs.begin("pet", false)) return;
    prefs.putUChar("sounds", on ? 1 : 0);
    prefs.end();
}

bool petChuru() {
    load();
    if (!pet::eat(&food, clockNow())) {
        showSubtitle("¡No me cabe más! Luego otro", 4000);
        return false;
    }
    save();
    const uint32_t now = millis();
    churuSince.store(now ? now : 1);
    startLedPetEffect();
    showFaceMoment(WHALE_HAPPY, CHURU_MS + 2000, true);
    showSubtitle("¡Ñam! ¡Un churu!", CHURU_MS + 1000);
    addPoints(1);
    callSoon(pet::Call::PLAYFUL, 300, false);
    return true;
}

bool petWear(const char* id, const char** error) {
    load();
    const int w = pet::wearFromId(id);
    if (w < 0) {
        if (error) *error = "wear must be nada, gorro, bufanda, pajarita, fiesta or corona";
        return false;
    }
    if (pet::levelOf(points) < pet::wearInfo((uint8_t)w).level) {
        if (error) *error = "todavía no tiene nivel para eso";
        return false;
    }
    if (wear.exchange((uint8_t)w) != w) save();
    return true;
}

void updatePet() {
    load();
    const uint32_t now = millis();
    const uint32_t since = churuSince.load();
    if (since && now - since > CHURU_MS) churuSince.store(0);
    if (!food.at && timeIsValid()) {  // hunger starts once the clock is known
        food.at = clockNow();
        saveLater();
    }
    if (dirty && now - dirtySinceMs > SAVE_AFTER_MS) save();
    updateCall(now);
    if (gladPending && canGreet()) {
        gladPending = false;
        showFaceMoment(WHALE_SHY, 6000, true);
        showSubtitle("¡Te echaba de menos!", 6000);
        if (!isQuietHours()) {
            startLedPetEffect();
            if (canSound()) {
                if (!isPetFace()) playHelloChime();
                else if (soundsOn) callNow(pet::Call::LOVE);
            }
            // It ends looking ahead: not over a pose just asked for.
            if (isServoReady() && !isServoPathActive() && !servoBusyRecently(15000)) servoNod(true);
        }
        Serial.println("[PET] Glad to see you after a day or more");
    }
}

int petLevel() { load(); return pet::levelOf(points); }
uint32_t petPoints() { load(); return points; }
uint32_t petPointsForNext() { return pet::pointsFor(petLevel() + 1); }
int petFullness() { load(); return pet::fullness(food, clockNow()); }

void petToJson(JsonObject out) {
    load();
    const int level = pet::levelOf(points);
    const uint32_t from = pet::pointsFor(level), to = pet::pointsFor(level + 1);
    out["level"] = level;
    out["points"] = points;
    out["next"] = to;
    out["progress"] = level >= pet::LEVEL_MAX ? 100 : (int)((points - from) * 100 / (to - from));
    out["full"] = petFullness();
    out["sounds"] = soundsOn;
    out["wear"] = pet::wearInfo(wear.load()).id;
    JsonArray clothes = out["clothes"].to<JsonArray>();
    for (uint8_t w = 0; w < pet::WEARS; ++w) {
        if (level >= pet::wearInfo(w).level) clothes.add(pet::wearInfo(w).id);
    }
}

uint8_t petWearNow() { return wear.load(); }

float petChuruProgress() {
    const uint32_t since = churuSince.load();
    if (!since) return -1.0f;
    const uint32_t age = millis() - since;
    return age >= CHURU_MS ? -1.0f : (float)age / CHURU_MS;
}
