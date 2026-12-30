// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Sumit (vilaksh01)
//
// The robot as a pet (30-dic): caresses make it grow, churus fill it, and it
// earns clothes. The rules (level, hunger, clothes by level) come from Owly-Bot
// (github.com/vilaksh01/Owly-Bot, firmware/src/core/pet_rules.h and
// services/pet_life.cpp; licence in firmware/licenses/Owly-Bot-LICENSE.txt).
// Changes from the original: caresses and churus instead of finished tasks, other
// clothes and levels, and the days without company. No Arduino here: tested on the PC.
#pragma once

#include <math.h>
#include <stdint.h>
#include <string.h>

namespace pet {

enum Wear : uint8_t { WEAR_NONE, WEAR_BEANIE, WEAR_SCARF, WEAR_BOW, WEAR_PARTY, WEAR_CROWN, WEARS };

struct WearInfo {
    const char* id;    // in /pet
    const char* name;  // on the screen
    uint8_t level;     // needed to wear it
};
inline const WearInfo& wearInfo(uint8_t w) {
    static const WearInfo INFO[WEARS] = {
        {"nada", "nada", 1},          {"gorro", "gorro", 1},   {"bufanda", "bufanda", 1},
        {"pajarita", "pajarita", 2},  {"fiesta", "gorro de fiesta", 3}, {"corona", "corona", 5},
    };
    return INFO[w < WEARS ? w : 0];
}
inline int wearFromId(const char* id) {
    for (uint8_t w = 0; id && w < WEARS; ++w) {
        if (strcmp(id, wearInfo(w).id) == 0) return w;
    }
    return -1;
}

// Level 2 at 12 points, 3 at 48, 4 at 108, 5 at 192... A caress is one point.
constexpr uint32_t LEVEL_STEP = 12;
constexpr int LEVEL_MAX = 50;
inline uint32_t pointsFor(int level) { return LEVEL_STEP * (uint32_t)(level - 1) * (uint32_t)(level - 1); }
inline int levelOf(uint32_t points) {
    int level = 1;
    while (level < LEVEL_MAX && points >= pointsFor(level + 1)) ++level;
    return level;
}
// What a new level brings, or WEAR_NONE.
inline uint8_t earnedAt(int level) {
    for (uint8_t w = 1; w < WEARS; ++w) {
        if (level > 1 && wearInfo(w).level == level) return w;
    }
    return WEAR_NONE;
}

// Full to empty in about 17 hours; a churu is 30 %.
constexpr uint32_t HUNGER_SECONDS = 600;  // per point
constexpr int CHURU = 30;
constexpr int HUNGRY = 20;
constexpr int STUFFED = 95;  // no room for another one
struct Food {
    uint32_t at = 0;     // when `full` was true (unix seconds); 0: clock unknown
    uint8_t full = 100;
};
inline int fullness(const Food& f, uint32_t now) {
    if (!f.at || now < f.at) return f.full;  // no clock: it does not get hungry
    const uint32_t gone = (now - f.at) / HUNGER_SECONDS;
    return gone >= f.full ? 0 : f.full - (int)gone;
}
inline bool eat(Food* f, uint32_t now) {  // false: it is full
    const int full = fullness(*f, now);
    if (full >= STUFFED) return false;
    f->full = (uint8_t)(full + CHURU > 100 ? 100 : full + CHURU);
    f->at = now;
    return true;
}

// Glad to see you after this long without anybody using it.
constexpr uint32_t MISSED_SECONDS = 24UL * 3600;
inline bool missedYou(uint32_t lastSeen, uint32_t now) {
    return lastSeen != 0 && now > lastSeen && now - lastSeen >= MISSED_SECONDS;
}

// How it takes being shaken, and being woken (as Owly-Bot, core/owl/owl_mind.cpp):
// dizzy, and angry if it is shaken again soon; a nap interrupted is fun once and
// tiresome if you keep at it, or at night.
constexpr uint32_t SHAKEN_AGAIN_MS = 15000;
constexpr uint32_t WOKEN_AGAIN_MS = 600000;
struct Temper {
    uint32_t shakenMs = 0, wokenMs = 0;  // 0: never
};
inline bool shakenAgain(Temper* t, uint32_t now) {
    const bool again = t->shakenMs && now - t->shakenMs < SHAKEN_AGAIN_MS;
    t->shakenMs = now ? now : 1;
    return again;
}
inline bool wokenBadly(Temper* t, uint32_t now, bool night) {
    const bool again = t->wokenMs && now - t->wokenMs < WOKEN_AGAIN_MS;
    t->wokenMs = now ? now : 1;
    return again || night;
}

}  // namespace pet
