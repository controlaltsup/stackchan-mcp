#ifndef BRIGHTNESS_SERVICE_H
#define BRIGHTNESS_SERVICE_H
#include <Arduino.h>

// Screen backlight (0-255) and LED level (0-100 %), changed at run time with
// POST /brightness and kept in NVS, so they survive a reboot.
// Call once in setup() after M5.begin(): applies the saved values (if any).
void initBrightness();
uint8_t getDisplayBrightness();
// Each setter applies the value now and saves it.
void setDisplayBrightness(uint8_t value);
void setLedBrightness(uint8_t pct);

#endif
