#include "face_names.h"

#include <string.h>

static const int NUM_FACES = WHALE_FACE_COUNT;

const char* whaleFaceName(WhaleFace face) {
    switch (face) {
        case WHALE_CALM:     return "calm";
        case WHALE_THINKING: return "thinking";
        case WHALE_HAPPY:    return "happy";
        case WHALE_SLEEPY:   return "sleepy";
        case WHALE_SHY:      return "shy";
        case WHALE_SMUG:     return "smug";
        case WHALE_POUTY:    return "pouty";
        case WHALE_SAD:      return "sad";
        case WHALE_DIZZY:    return "dizzy";
        case WHALE_WINK_LEFT: return "wink_left";
        case WHALE_WINK_RIGHT: return "wink_right";
        case WHALE_BLINK: return "blink";
        case WHALE_SURPRISED: return "surprised";
        case WHALE_YAWN: return "yawn";
        case WHALE_CURIOUS: return "curious";
        case WHALE_LOOKING: return "looking";
        case WHALE_PLAYFUL: return "playful";
        case WHALE_GRUMPY: return "grumpy";
        case WHALE_HOT: return "hot";
        case WHALE_GROOVE: return "groove";
        case WHALE_CHARGING: return "charging";
        case WHALE_LOW: return "low";
        case WHALE_FULL: return "full";
        default:             return "unknown";
    }
}

bool whaleFaceFromName(const char* name, WhaleFace* face) {
    if (!name || !face) {
        return false;
    }
    for (int i = 0; i < NUM_FACES; i++) {
        WhaleFace candidate = (WhaleFace)i;
        if (strcmp(name, whaleFaceName(candidate)) == 0) {
            *face = candidate;
            return true;
        }
    }
    return false;
}

