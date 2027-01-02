#include "dance_service.h"
#include <math.h>
#include <string.h>
#include "audio_volume.h"
#include "face_service.h"
#include "idle_face.h"
#include "led_service.h"
#include "mic_service.h"
#include "music_player.h"
#include "pcm_stream_service.h"
#include "playback_service.h"
#include "reminder_service.h"
#include "servo_service.h"
#include "sound_fx.h"
#include "time_service.h"

// The figures are the ones of mcp_server/dances.py: offsets in degrees from
// the middle pose, starting and ending on it.
static constexpr float CENTRE_YAW = 0.0f;
static constexpr float CENTRE_PITCH = 40.0f;
static constexpr float HOME_PITCH = 10.0f;
static constexpr float PEAK_DPS = 36.0f;
static constexpr uint32_t MIN_PART_MS = 500;  // short stretches keep a soft start and stop

struct Offset {
    float x, y;
};
typedef Offset (*CurveFn)(float u);  // u: 0..1

static constexpr float TURN = 2.0f * (float)M_PI;

static Offset circulo(float u) {
    return {10.0f * sinf(2 * TURN * u), 10.0f * (1.0f - cosf(2 * TURN * u))};
}
static Offset ocho(float u) {
    return {20.0f * sinf(TURN * u), 9.0f * sinf(2 * TURN * u)};
}
static Offset serpiente(float u) {
    return {20.0f * sinf(TURN * u), 7.0f * sinf(3 * TURN * u)};
}
static Offset espiral(float u) {
    const float r = 14.0f * sinf((float)M_PI * u);
    return {r * sinf(2 * TURN * u), r * cosf(2 * TURN * u)};
}

struct Figure {
    const char* name;
    CurveFn curve;     // one continuous curve, or nullptr for straight stretches
    uint8_t stops;     // straight stretches: poses between leaving the middle and coming back
    Offset stop[4];
};

static const Figure FIGURES[] = {
    {"balanceo", nullptr, 3, {{-18, 0}, {18, 0}, {-18, 0}}},
    {"cabeceo", nullptr, 3, {{0, 14}, {0, -10}, {0, 14}}},
    {"diagonal", nullptr, 3, {{-16, -12}, {16, 14}, {-16, -12}}},
    {"zigzag", nullptr, 4, {{-12, 6}, {12, 12}, {-12, 18}, {12, 24}}},
    {"cuadro", nullptr, 4, {{-14, 0}, {-14, 14}, {14, 14}, {14, 0}}},
    {"reverencia", nullptr, 3, {{0, -22}, {0, 0}, {0, -22}}},
    {"miradita", nullptr, 3, {{20, 0}, {20, 9}, {20, -3}}},
    {"circulo", circulo, 0, {}},
    {"ocho", ocho, 0, {}},
    {"serpiente", serpiente, 0, {}},
    {"espiral", espiral, 0, {}},
};
static constexpr int FIGURE_COUNT = sizeof(FIGURES) / sizeof(FIGURES[0]);

struct FixedDance {
    const char* name;
    const char* figures[4];  // "-" in front: left and right swapped
};
static const FixedDance DANCES[] = {
    {"ola", {"serpiente", "balanceo", "ocho", "-serpiente"}},
    {"remolino", {"circulo", "espiral", "-circulo", "-espiral"}},
    {"paseo", {"miradita", "zigzag", "-miradita", "cuadro"}},
    {"saludo", {"reverencia", "miradita", "-miradita", "cabeceo"}},
};
static const char* const MIX = "mezcla";
static constexpr int MIX_FIGURES = 5;

// The dance being run. The servo task reads it, so it is only written while
// no path is running (servoStop() first).
struct Part {
    CurveFn curve;     // nullptr: straight from `from` to `to`
    Offset from, to;
    float flipX, flipY;
    uint32_t ms;
};
static constexpr int MAX_PARTS = 40;  // a mix: at most 5 stretches a figure; the clock has 33; and the way home
static_assert(MAX_PARTS > MIX_FIGURES * 5, "a mix does not fit");
static Part s_parts[MAX_PARTS];
static int s_partCount = 0;
static uint32_t s_totalMs = 0;

// Lights and faces of a show, in order of time.
enum class Light : uint8_t { NONE, STILL, BREATHE, WAVE, RAINBOW, RANDOM };
struct Rgb {
    uint8_t r, g, b;
};
static constexpr int KEEP_FACE = -1;
struct Cue {
    uint32_t ms;
    Light light;
    Rgb rgb;
    int8_t face;  // WhaleFace or KEEP_FACE
};
static constexpr int MAX_CUES = 48;
static constexpr int MAX_NOTES = 120;
static Cue s_cues[MAX_CUES];
static int s_cueCount = 0;
static int s_nextCue = 0;
static ToneNote s_notes[MAX_NOTES];
static int s_noteCount = 0;

// The path waits on its first pose until loop() has started the sound, so that
// both go together. Servo task and loop().
static constexpr uint32_t START_WAIT_MS = 2000;  // then it goes on anyway
static volatile bool s_atStart = false;  // the path is waiting
static volatile bool s_go = false;
static volatile uint32_t s_goDelayMs = 0;
static volatile uint32_t s_pathMs = 0;   // where the dance is
static bool s_started = false;           // servo task only, like the next one
static uint32_t s_offsetMs = 0;

static bool s_soundOn = false;     // our beeps are playing
static int s_otherFace = KEEP_FACE;  // a face that someone else set while they play
static uint32_t s_glowId = 0;      // our still light
static bool s_lightsLost = false;  // someone took the lights during the show
static WhaleFace s_face = WHALE_HAPPY;

static bool s_dancing = false;
static const char* s_name = "";
static uint32_t s_startMs = 0;
static uint32_t s_expectedMs = 0;
static WhaleFace s_faceBefore = WHALE_CALM;
static uint32_t s_faceRevision = 0;
static bool s_ownLights = false;
static const char* s_lightsName = "random";  // the moving lights we set last

static float smooth(float u) {
    return u * u * (3.0f - 2.0f * u);
}

static float distance(const Offset& a, const Offset& b) {
    return hypotf(b.x - a.x, b.y - a.y);
}

static void addPart(const Part& part) {
    if (s_partCount >= MAX_PARTS) return;
    s_parts[s_partCount++] = part;
    s_totalMs += part.ms;
}

static void addLine(const Offset& from, const Offset& to) {
    // smoothstep peaks at 1.5 times its average speed
    const uint32_t ms = (uint32_t)ceilf(1500.0f * distance(from, to) / PEAK_DPS);
    addPart({nullptr, from, to, 1, 1, ms < MIN_PART_MS ? MIN_PART_MS : ms});
}

// To (x, y) in `ms`, or slower if that were too fast. The same point: stay there.
static Offset s_at = {0, 0};
static void go(float x, float y, uint32_t ms) {
    const Offset to = {x, y};
    const uint32_t least = (uint32_t)ceilf(1500.0f * distance(s_at, to) / PEAK_DPS);
    addPart({nullptr, s_at, to, 1, 1, ms < least ? least : ms});
    s_at = to;
}

static void addFigure(const Figure& figure, float flipX, float flipY) {
    if (figure.curve) {
        // As long as its fastest stretch needs at PEAK_DPS.
        constexpr int N = 200;
        float longest = 0;
        Offset last = figure.curve(0);
        for (int i = 1; i <= N; ++i) {
            const Offset p = figure.curve(smooth((float)i / N));
            longest = fmaxf(longest, distance(last, p));
            last = p;
        }
        addPart({figure.curve, {0, 0}, {0, 0}, flipX, flipY, (uint32_t)ceilf(1000.0f * longest * N / PEAK_DPS)});
        return;
    }
    Offset at = {0, 0};
    for (int i = 0; i < figure.stops; ++i) {
        const Offset next = {figure.stop[i].x * flipX, figure.stop[i].y * flipY};
        addLine(at, next);
        at = next;
    }
    addLine(at, {0, 0});
}

static const Figure* findFigure(const char* name) {
    for (const Figure& figure : FIGURES) {
        if (!strcmp(figure.name, name)) return &figure;
    }
    return nullptr;
}

static const FixedDance* findDance(const char* name) {
    for (const FixedDance& dance : DANCES) {
        if (!strcmp(dance.name, name)) return &dance;
    }
    return nullptr;
}

// ---- shows -------------------------------------------------------------------
// The ones of mcp_server/dance_shows.py, for one robot: it does both parts.

static constexpr Rgb RED = {255, 0, 0}, ORANGE = {255, 90, 0}, YELLOW = {255, 180, 0}, GREEN = {0, 255, 40},
                     BLUE = {0, 60, 255}, PURPLE = {150, 0, 255}, DIM_ORANGE = {64, 22, 0}, ANY = {0, 0, 0};

static void cue(uint32_t ms, Light light, const Rgb& rgb, int face = KEEP_FACE) {
    if (s_cueCount < MAX_CUES) s_cues[s_cueCount++] = {ms, light, rgb, (int8_t)face};
}

// A note at `ms`; returns where it ends.
static uint32_t note(uint32_t ms, uint16_t fromHz, uint16_t toHz, uint16_t lengthMs, uint8_t level = 100) {
    if (s_noteCount < MAX_NOTES) s_notes[s_noteCount++] = {ms, fromHz, toHz, lengthMs, level};
    return ms + lengthMs;
}
static uint32_t beep(uint32_t ms, uint16_t hz, uint16_t lengthMs, uint8_t level = 100) {
    return note(ms, hz, hz, lengthMs, level);
}

static void pendulum(int swings, float width, uint32_t beatMs) {
    for (int i = 0; i < swings; ++i) {  // it sounds and changes its light at each end
        go(i % 2 ? width : -width, 0, beatMs);
        beep(s_totalMs, i % 2 ? 1000 : 1500, 50);
        cue(s_totalMs, Light::STILL, i % 2 ? DIM_ORANGE : ORANGE);
    }
    go(0, 0, beatMs);
}

static void showClock() {
    cue(0, Light::STILL, ORANGE, WHALE_THINKING);
    pendulum(8, 11, 1000);
    pendulum(10, 6.5f, 600);
    cue(s_totalMs, Light::STILL, GREEN, WHALE_HAPPY);
    for (int i = 0; i < 2; ++i) {  // cuckoo
        beep(beep(s_totalMs, 784, 180) + 60, 622, 360);
        go(0, -14, 900);
        go(0, 0, 900);
    }
    cue(s_totalMs, Light::RAINBOW, ANY);
    for (int i = 0; i < 4; ++i) {  // alarm
        uint32_t t = s_totalMs + 200;
        for (int n = 0; n < 12; ++n) t = beep(t, n % 2 ? 1319 : 1568, 60);
        go(-6, 0, 500);
        go(i == 3 ? 0 : 6, 0, 500);
    }
}

static void chirpUp(uint32_t ms, uint8_t level = 100) {
    beep(beep(beep(ms, 2093, 60, level) + 30, 2349, 60, level) + 30, 2637, 120, level);
}
static void trill(uint32_t ms, uint8_t level = 100) {
    for (int i = 0; i < 8; ++i) ms = beep(ms, i % 2 ? 2349 : 2637, 50, level);
}
static void whistle(uint32_t ms) { note(beep(ms, 1760, 80) + 40, 1760, 2800, 300); }

static void showBirds() {
    for (int i = 0; i < 2; ++i) {
        const float side = i ? -1 : 1;
        // It sings...
        cue(s_totalMs, Light::STILL, GREEN, WHALE_HAPPY);
        chirpUp(s_totalMs);
        trill(s_totalMs + 1500);
        go(8 * side, 8, 700);
        go(-8 * side, 12, 800);
        go(6 * side, 4, 800);
        go(0, 0, 700);
        // ...and listens to another one, far away.
        cue(s_totalMs, Light::STILL, YELLOW, WHALE_SHY);
        go(-10 * side, 8, 800);
        if (i) trill(s_totalMs, 30);
        else chirpUp(s_totalMs, 30);
        go(-10 * side, 8, 900);
        go(0, 0, 800);
    }
    for (int i = 0; i < 4; ++i) {  // little hops
        cue(s_totalMs, Light::STILL, i % 2 ? YELLOW : GREEN, i ? KEEP_FACE : WHALE_HAPPY);
        if (i % 2) trill(s_totalMs);
        else chirpUp(s_totalMs);
        go(i % 2 ? -7 : 7, 6, 800);
    }
    go(0, 0, 800);
    cue(s_totalMs, Light::WAVE, GREEN);  // flight
    for (int i = 0; i < 4; ++i) {
        const uint32_t t = s_totalMs + 400 + i * 1600;
        if (i % 2) chirpUp(t);
        else whistle(t);
    }
    addFigure(*findFigure("ocho"), 1, 1);
    cue(s_totalMs, Light::STILL, GREEN);
    trill(s_totalMs);
    addFigure(*findFigure("reverencia"), 1, 1);
}

static void saucer(uint32_t ms) { note(note(ms, 500, 900, 500), 900, 500, 500); }

static void showMartians() {
    static constexpr uint16_t WORDS[] = {440, 554, 415, 622, 330};
    cue(0, Light::BREATHE, GREEN, WHALE_THINKING);
    saucer(0);
    saucer(2000);
    addFigure(*findFigure("circulo"), 1, 1);
    for (int line = 0; line < 4; ++line) {  // two Martians: one low and green, the other high and purple
        const bool high = line % 2;
        cue(s_totalMs, Light::STILL, high ? PURPLE : GREEN, high ? WHALE_THINKING : WHALE_SMUG);
        uint32_t t = s_totalMs;
        for (int i = 0; i < 5; ++i) {
            const int word = (line == 1 || line == 2) ? 4 - i : i;
            t = beep(t, WORDS[word] * (high ? 2 : 1), word == 4 ? 400 : 160) + 40;
        }
        const float side = high ? -1 : 1;
        go(9 * side, 6, 700);
        go(-9 * side, 6, 900);
        go(0, 0, 700);
    }
    cue(s_totalMs, Light::WAVE, PURPLE, WHALE_HAPPY);
    for (int i = 0; i < 4; ++i) saucer(s_totalMs + 500 + i * 1700);
    addFigure(*findFigure("serpiente"), 1, 1);
    cue(s_totalMs, Light::RANDOM, ANY);
    note(s_totalMs, 900, 300, 700);
    addFigure(*findFigure("cabeceo"), 1, 1);
}

static void showRocket() {
    static constexpr Rgb COUNT[] = {RED, RED, ORANGE, ORANGE, YELLOW};
    for (int i = 0; i < 5; ++i) {  // countdown, sinking
        cue(s_totalMs, Light::STILL, COUNT[i], i ? KEEP_FACE : WHALE_THINKING);
        beep(s_totalMs, 880, 120);
        go(0, -4.0f * (i + 1), 1000);
    }
    cue(s_totalMs, Light::WAVE, ORANGE, WHALE_SMUG);  // lift-off
    note(s_totalMs, 250, 1600, 1600);
    go(0, 24, 2400);
    cue(s_totalMs, Light::BREATHE, BLUE, WHALE_HAPPY);  // one orbit
    static constexpr Offset ORBIT[] = {{-15, 20}, {0, 16}, {15, 20}, {0, 24}};
    for (const Offset& p : ORBIT) {
        beep(beep(s_totalMs + 400, 1760, 50) + 200, 1760, 50);
        go(p.x, p.y, 1600);
    }
    cue(s_totalMs, Light::WAVE, BLUE);  // landing
    note(s_totalMs, 1000, 250, 1600);
    go(0, 0, 2400);
    cue(s_totalMs, Light::STILL, GREEN);
    beep(s_totalMs, 220, 150);
    go(0, -6, 600);
    go(0, 0, 600);
}

struct Show {
    const char* name;
    void (*build)();
};
static const Show SHOWS[] = {
    {"reloj", showClock}, {"pajaros", showBirds}, {"marcianos", showMartians}, {"cohete", showRocket}};

static const Show* findShow(const char* name) {
    for (const Show& show : SHOWS) {
        if (!strcmp(show.name, name)) return &show;
    }
    return nullptr;
}

static void showEnd() {  // ta-da, during the last bow home
    beep(beep(s_totalMs, 784, 100) + 40, 1047, 250);
}

bool isDanceName(const char* name) {
    return name && (!strcmp(name, MIX) || findDance(name) || findFigure(name) || findShow(name));
}

static void buildDance(const char* name) {
    s_partCount = 0;
    s_totalMs = 0;
    s_cueCount = s_noteCount = 0;
    s_at = {0, 0};
    if (const Show* show = findShow(name)) {
        s_name = show->name;
        show->build();
        showEnd();
    } else if (const Figure* figure = findFigure(name)) {
        s_name = figure->name;
        addFigure(*figure, 1, 1);
    } else if (const FixedDance* dance = findDance(name)) {
        s_name = dance->name;
        for (const char* entry : dance->figures) {
            const bool mirrored = entry[0] == '-';
            addFigure(*findFigure(entry + (mirrored ? 1 : 0)), mirrored ? -1 : 1, 1);
        }
    } else {
        s_name = MIX;
        uint8_t order[FIGURE_COUNT];
        for (int i = 0; i < FIGURE_COUNT; ++i) order[i] = i;
        for (int i = 0; i < MIX_FIGURES; ++i) {  // no figure twice
            const int j = random(i, FIGURE_COUNT);
            const uint8_t picked = order[j];
            order[j] = order[i];
            order[i] = picked;
            addFigure(FIGURES[picked], random(2) ? 1 : -1, random(2) ? 1 : -1);
        }
    }
    addLine({0, 0}, {-CENTRE_YAW, HOME_PITCH - CENTRE_PITCH});
}

// Runs in the servo task: where the head is `ms` into the dance.
static bool dancePath(uint32_t ms, float& yawDeg, float& pitchDeg) {
    if (!s_started) {
        s_atStart = true;
        if (!s_go && ms < START_WAIT_MS) {
            yawDeg = CENTRE_YAW;
            pitchDeg = CENTRE_PITCH;
            return true;
        }
        s_offsetMs = ms + s_goDelayMs;
        s_go = true;
        s_started = true;
    }
    ms = ms > s_offsetMs ? ms - s_offsetMs : 0;
    s_pathMs = ms;
    const bool more = ms < s_totalMs;
    int i = 0;
    while (i < s_partCount - 1 && ms >= s_parts[i].ms) ms -= s_parts[i++].ms;
    const Part& part = s_parts[i];
    const float e = smooth(fminf(1.0f, (float)ms / (float)part.ms));
    Offset p;
    if (part.curve) {
        p = part.curve(e);
        p.x *= part.flipX;
        p.y *= part.flipY;
    } else {
        p = {part.from.x + (part.to.x - part.from.x) * e, part.from.y + (part.to.y - part.from.y) * e};
    }
    yawDeg = CENTRE_YAW + p.x;
    pitchDeg = CENTRE_PITCH + p.y;
    return more;
}

// The beeps follow the same rule as the ones of the pair (the owner's): never
// in work hours nor from 23 to 8, nor when it does not know what time it is.
static bool beepsAllowed() {
    return timeIsValid() && !isQuietHours() && !isWorkHours() && !isAlarmRinging();
}

static bool speakerFree() {
    const char* mic = getMicStateName();
    return !isPlaybackBusy() && !isPcmStreamActive() && !isMusicPlaying() && strcmp(mic, "recording") != 0 &&
           strcmp(mic, "sending") != 0;
}

static void showFace(WhaleFace face) {
    s_face = face;
    setWhaleFace(face);
    s_faceRevision = getFaceCommandRevision();
}

static void showLight(const Cue& cue) {
    if (s_lightsLost) return;
    if (s_ownLights && strcmp(getLedAnimationName(), s_lightsName) != 0) {
        s_lightsLost = true;  // someone chose other lights: those stay
        return;
    }
    static const char* const NAMES[] = {"", "", "breathe", "wave", "rainbow", "random"};
    if (cue.light == Light::STILL) {
        s_glowId = startLedFlash(cue.rgb.r, cue.rgb.g, cue.rgb.b, s_totalMs + 5000, 600);
        return;
    }
    if (!s_ownLights) {  // the moving lights of the person go on
        if (s_glowId) endLedFlash(s_glowId);
        s_glowId = 0;
        return;
    }
    const char* const name = NAMES[(int)cue.light];
    if (setLedAnimation(name, cue.rgb.r || cue.rgb.g || cue.rgb.b, cue.rgb.r, cue.rgb.g, cue.rgb.b, 0,
                        s_totalMs + 5000, nullptr)) {
        s_lightsName = name;
        s_glowId = 0;  // setLedAnimation() ended it
    }
}

// Beeps, lights and faces of a show. loop().
static void stepShow() {
    if (s_atStart && !s_go) {
        if (beepsAllowed() && speakerFree() && startToneTrack()) {
            s_soundOn = true;
            s_otherFace = KEEP_FACE;
            s_goDelayMs = TONE_TRACK_LEAD_MS - 50;  // it began some 50 ms ago (amplifier)
        } else {
            stopToneTrack();
        }
        if (getFaceCommandRevision() == s_faceRevision + 1) showFace(s_face);  // playing put its own face
        s_go = true;
    }
    if (!s_go) return;
    const uint32_t now = s_pathMs;
    while (s_nextCue < s_cueCount && s_cues[s_nextCue].ms <= now) {
        const Cue& cue = s_cues[s_nextCue++];
        if (cue.light != Light::NONE) showLight(cue);
        // A face that someone else set meanwhile stays.
        if (cue.face != KEEP_FACE && getFaceCommandRevision() == s_faceRevision) showFace((WhaleFace)cue.face);
    }
}

bool startDance(const char* name) {
    if (!isDanceName(name) || !servoStop()) return false;
    stopToneTrack();  // of the dance that this one replaces
    s_soundOn = false;
    s_otherFace = KEEP_FACE;
    buildDance(name);
    if (s_noteCount && beepsAllowed() && speakerFree()) prepareToneTrack(s_notes, s_noteCount);
    s_nextCue = 0;
    s_lightsLost = false;
    s_atStart = s_started = false;
    s_goDelayMs = s_pathMs = 0;
    s_go = s_noteCount == 0;  // without beeps there is nothing to wait for
    uint32_t glideMs = 0;
    if (!servoFollowPath(CENTRE_YAW, CENTRE_PITCH, dancePath, &glideMs)) {
        stopToneTrack();
        return false;
    }

    if (!s_dancing) {
        // A face chosen by the person comes back afterwards; short-lived ones do not.
        WhaleFace current = WHALE_CALM;
        whaleFaceFromName(getCurrentFaceName(), &current);
        s_faceBefore = (current == WHALE_SMUG || current == WHALE_SHY || current >= WHALE_WINK_LEFT) ? current : WHALE_CALM;
        s_ownLights = false;
    }
    s_dancing = true;
    s_startMs = millis();
    s_expectedMs = glideMs + s_totalMs;
    showFace(WHALE_HAPPY);
    if (s_glowId) endLedFlash(s_glowId);  // of the show that this one replaces
    s_glowId = 0;
    // Lights the person left moving stay as they are.
    if (s_ownLights || !*getLedAnimationName()) {
        s_lightsName = "random";
        s_ownLights = setLedAnimation("random", false, 0, 0, 0, 0, s_expectedMs + 5000, nullptr);
    }
    Serial.printf("[DANCE] %s, about %lu s\n", s_name, (unsigned long)(s_expectedMs / 1000));
    return true;
}

bool stopDance() {
    if (!s_dancing || !isServoPathActive()) return false;
    Serial.println("[DANCE] Stop");
    return servoGlideHome();
}

bool isDancing() { return s_dancing; }

const char* getDanceName() { return s_dancing ? s_name : ""; }

uint32_t getDanceSecondsLeft() {
    if (!s_dancing) return 0;
    const uint32_t elapsed = millis() - s_startMs;
    return elapsed >= s_expectedMs ? 0 : (s_expectedMs - elapsed + 999) / 1000;
}

void updateDance() {
    if (!s_dancing) return;
    if (s_soundOn) {
        if (!isToneTrackPlaying()) {
            s_soundOn = false;
            // The end of the sound put the calm face.
            if (getFaceCommandRevision() == s_faceRevision + 1) showFace(s_face);
            else if (s_otherFace != KEEP_FACE && !isPlaybackBusy() && !isPcmStreamActive()) setWhaleFace((WhaleFace)s_otherFace);
        } else {
            WhaleFace current;
            if (getFaceCommandRevision() != s_faceRevision && whaleFaceFromName(getCurrentFaceName(), &current)) {
                // Short-lived ones do not come back.
                const bool brief = current == WHALE_THINKING || current == WHALE_DIZZY || current == WHALE_POUTY || current == WHALE_SAD;
                s_otherFace = brief ? WHALE_CALM : current;
            }
            if (!isServoPathActive() || !beepsAllowed()) stopToneTrack();
        }
    }
    if (isServoPathActive()) {
        if (s_cueCount) stepShow();
        noteActivity(0);  // no sleepy face or idle moves in the middle of a dance
        return;
    }
    if (s_soundOn) return;  // a moment more, until the beeps have ended
    stopToneTrack();        // prepared and never played
    s_dancing = false;
    if (getFaceCommandRevision() == s_faceRevision) setWhaleFace(s_faceBefore);
    if (s_glowId) endLedFlash(s_glowId);
    s_glowId = 0;
    // The moving lights are ours unless someone changed them meanwhile.
    if (s_ownLights && !strcmp(getLedAnimationName(), s_lightsName)) {
        setLedAnimation("none", false, 0, 0, 0, 0, 0, nullptr);
    }
    s_ownLights = false;
    Serial.println("[DANCE] End");
}
