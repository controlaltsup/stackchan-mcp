#include "dance_service.h"
#include <math.h>
#include <string.h>
#include "face_service.h"
#include "idle_face.h"
#include "led_service.h"
#include "servo_service.h"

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
static constexpr int MAX_PARTS = MIX_FIGURES * 5 + 1;  // at most 5 stretches a figure, and the way home
static Part s_parts[MAX_PARTS];
static int s_partCount = 0;
static uint32_t s_totalMs = 0;

static bool s_dancing = false;
static const char* s_name = "";
static uint32_t s_startMs = 0;
static uint32_t s_expectedMs = 0;
static WhaleFace s_faceBefore = WHALE_CALM;
static uint32_t s_faceRevision = 0;
static bool s_ownLights = false;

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

bool isDanceName(const char* name) {
    return name && (!strcmp(name, MIX) || findDance(name) || findFigure(name));
}

static void buildDance(const char* name) {
    s_partCount = 0;
    s_totalMs = 0;
    if (const Figure* figure = findFigure(name)) {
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

bool startDance(const char* name) {
    if (!isDanceName(name) || !servoStop()) return false;
    buildDance(name);
    uint32_t glideMs = 0;
    if (!servoFollowPath(CENTRE_YAW, CENTRE_PITCH, dancePath, &glideMs)) return false;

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
    setWhaleFace(WHALE_HAPPY);
    s_faceRevision = getFaceCommandRevision();
    // Lights the person left moving stay as they are.
    if (s_ownLights || !*getLedAnimationName()) {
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
    if (isServoPathActive()) {
        noteActivity(0);  // no sleepy face or idle moves in the middle of a dance
        return;
    }
    s_dancing = false;
    if (getFaceCommandRevision() == s_faceRevision) setWhaleFace(s_faceBefore);
    // "random" is ours unless someone changed the lights meanwhile.
    if (s_ownLights && !strcmp(getLedAnimationName(), "random")) {
        setLedAnimation("none", false, 0, 0, 0, 0, 0, nullptr);
    }
    s_ownLights = false;
    Serial.println("[DANCE] End");
}
