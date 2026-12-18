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

// The backlight actually shown (17-dic) is worked out from:
//   - sleep mode: 0
//   - the saved level, scaled down by the room light when auto-dim is on
//     (LTR-553 light sensor of the CoreS3, never above the saved level, so a
//     manual change is respected: it sets the top)
//   - night mode (23-8 and 1 min without activity): at most NIGHT level
// It is written to the AXP2101 (internal I2C) only when it changes and never
// during a camera session (the camera owns that bus then).
void refreshBacklight();   // something changed: apply on the next update
void updateBacklight();    // call from loop()
bool isAutoDimEnabled();
void setAutoDim(bool enabled);  // saved in NVS
bool isLightSensorReady();
int getAmbientLight();          // last raw reading (-1: none yet)
uint8_t getAppliedBacklight();

#endif
