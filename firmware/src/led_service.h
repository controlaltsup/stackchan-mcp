#ifndef LED_SERVICE_H
#define LED_SERVICE_H
#include <Arduino.h>

// 12 RGB LEDs on the Stack-chan body (0-5 left, 6-11 right), driven by the
// BSP IO expander on the internal I2C bus.
// index < 0 sets all LEDs. Returns false if the bus is busy (camera session)
// or the index is out of range.
bool setLedColor(int index, uint8_t r, uint8_t g, uint8_t b, const char** error);

// Petting glow: all LEDs pink for 2 s, then a 1.5 s fade back to the colour
// last set with setLedColor() (off if none). A new setLedColor() ends it;
// petting again restarts it. Skipped during a camera session.
void startLedPetEffect();
// Card read / gesture: all LEDs blue for 1 s, then a 0.3 s fade back.
void startLedEventFlash();
// Generic glow; a newer one replaces an older one.
// Returns an id for endLedFlash() (0 if skipped during a camera session).
uint32_t startLedFlash(uint8_t r, uint8_t g, uint8_t b, uint32_t holdMs, uint32_t fadeMs);
// End the current glow early (it fades back to the base colour now).
// id 0: whatever glow is showing; otherwise only that glow (if it still is).
void endLedFlash(uint32_t id = 0);
// Call from loop() (steps the fade every ~30 ms).
void updateLedEffect();
// Status page: base colour (LED 0 when not uniform) and the running glow.
void getLedState(uint8_t rgb[3], bool& uniform, bool& effectActive, uint8_t effectRgb[3]);
// Sleep mode: LEDs dark until setLedSleep(false), which shows the base
// colours again. The low-battery pulse still runs.
void setLedSleep(bool sleeping);
// Boot: a short rainbow around the 12 LEDs (blocking), then the base colours.
void ledBootRainbow(uint32_t durationMs = 1500);
// Rainbow as the base colours (one hue per LED, kept until another /led).
bool setLedRainbow(const char** error);
// Battery at 15 % or less and not on USB power (read every 30 s).
bool isBatteryLow();
// False while the LEDs are dark because of idle time or sleep mode.
bool isLedOutputOn();
// Overall LED brightness in percent (0-100) of every colour shown.
uint8_t getLedBrightnessPct();
void setLedBrightnessPct(uint8_t pct);

#endif
