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
// Phone notice: all LEDs blink in this colour for durationMs, above everything
// else (idle, sleep mode, effects, colours); then they go back to what is due.
// durationMs 0 ends it.
void startLedNotice(uint8_t r, uint8_t g, uint8_t b, uint32_t durationMs);
// Morse (1-ene): the LEDs key `code` in this colour, above everything else like a
// phone notice: '.' and '-', ' ' between letters and " / " between words. Returns
// how long it takes in ms, or 0 if not now (camera, asleep, updating, a phone
// notice) or too long. An empty code stops the message that is showing.
uint32_t startLedMorse(const char* code, uint32_t dotMs, uint8_t r, uint8_t g, uint8_t b);
bool isLedMorseOn();  // loop() runs faster meanwhile, for even dots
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
// Animated effects (19-dic): "breathe" (fades up and down), "wave" (a light
// runs along each side, the LEDs behind it fading out), "rainbow" (turning
// rainbow) and "random" (switches between the three every few seconds with
// new colours). hasColour false: breathe/wave use the current base colour,
// or a new colour every cycle if it is off. periodMs 0 = default speed.
// durationMs 0 = until another /led (the LEDs still go dark when idle);
// otherwise it keeps the LEDs on that long and then shows the base colours
// again. "none" stops it. A new setLedColor()/setLedRainbow() also stops it.
bool setLedAnimation(const char* name, bool hasColour, uint8_t r, uint8_t g, uint8_t b,
                     uint32_t periodMs, uint32_t durationMs, const char** error);
// "" when no animation runs, else breathe / wave / rainbow / random.
const char* getLedAnimationName();
// Heartbeat (24-dic, during a Wi-Fi update): all LEDs beat in one colour on top of
// everything else, which is kept: false shows again what there was (colours,
// animation or dark). Not drawn in quiet hours (23-8).
void setLedHeartbeat(bool on, uint8_t r = 0, uint8_t g = 0, uint8_t b = 255);
// Lights to the beat of the music in the room (30-dic): in the robot's own
// colour, or the one set by hand. Never at night (23-8), asleep, dancing, or
// over a glow, an effect or a colour set a moment ago. Saved in NVS "ledbeat".
void setBeatLightsEnabled(bool on);
bool isBeatLightsEnabled();
bool isBeatShowing();
// Own colour of this robot (24-dic, person's rule: David blue, Leti
// pink). Both robots run the same firmware, so the PC sends it (POST /led
// {"own":{"r":..,"g":..,"b":..}}); kept in NVS across restarts. Used by the
// firmware's own lights: touch and card glows, reminder alarm, the boot
// sweep and effects started without a colour while the LEDs are off.
void setLedOwnColour(uint8_t r, uint8_t g, uint8_t b);
// False (rgb untouched) until the PC has sent one.
bool getLedOwnColour(uint8_t rgb[3]);
// Name of this robot (24-dic: David / Leti), sent with the own colour
// ({"own":{...,"name":"David"}}) and kept in NVS too. Shown on the boot
// screen and in /status; "Stack-chan" until the PC has sent one.
void setRobotName(const char* name);
const char* getRobotName();
// Battery at 15 % or less and not on USB power (read every 30 s).
bool isBatteryLow();
// False while idle (soft rest light from 8 to 23, dark at night) or in sleep mode.
bool isLedOutputOn();
// Overall LED brightness in percent (0-100) of every colour shown.
uint8_t getLedBrightnessPct();
void setLedBrightnessPct(uint8_t pct);

#endif
