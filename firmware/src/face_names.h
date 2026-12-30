#pragma once

// Whale face names (for HTTP/MCP direct control)
enum WhaleFace {
    WHALE_CALM     = 0,
    WHALE_THINKING = 1,
    WHALE_HAPPY    = 2,
    WHALE_SLEEPY   = 3,
    WHALE_SHY      = 4,
    WHALE_SMUG     = 5,
    WHALE_POUTY    = 6,
    // Only drawn by the Stack-chan face; the old GIF faces reuse pouty /
    // thinking for these.
    WHALE_SAD      = 7,
    WHALE_DIZZY    = 8,
    // Faces that only the owl style has (30-dic); the official style shows the
    // closest one it has (officialFace() in face_service.cpp).
    WHALE_WINK_LEFT  = 9,
    WHALE_WINK_RIGHT = 10,
    WHALE_BLINK      = 11,
    WHALE_SURPRISED  = 12,
    WHALE_YAWN       = 13,
    WHALE_CURIOUS    = 14,
    WHALE_LOOKING    = 15,
    WHALE_PLAYFUL    = 16,
    WHALE_GRUMPY     = 17,
    WHALE_HOT        = 18,
    WHALE_GROOVE     = 19,
    WHALE_CHARGING   = 20,
    WHALE_LOW        = 21,
    WHALE_FULL       = 22,
    WHALE_FACE_COUNT = 23,
};

const char* whaleFaceName(WhaleFace face);
bool whaleFaceFromName(const char* name, WhaleFace* face);

