#ifndef GROVE_BUS_H
#define GROVE_BUS_H
#include <Arduino.h>
#include <ArduinoJson.h>

// The three Grove ports of the Stack-chan (pins from M5Unified's tables for
// CoreS3 / StackChan; yellow wire = signal 1, white wire = signal 2).
// Socket colours as found on THIS robot (checked 2026-11-21 with an AM2302:
// the blue socket answers on G9/G8, the black one is G17/G18). The M5Stack
// docs table lists B as black and C as blue, which does not match this body.
//   A red   : yellow G2 (SDA),  white G1 (SCL)
//   B blue  : yellow G9 (SDA),  white G8 (SCL)
//   C black : yellow G17 (SDA), white G18 (SCL)
// grovePortName() includes the GPIOs, e.g. "B azul (G9/G8)".
// I2C units can sit on any of them. They all share M5.Ex_I2C (the only free
// I2C peripheral), which is re-pinned to the right port before each use.
enum GrovePort : int8_t { GROVE_NONE = -1, GROVE_A = 0, GROVE_B = 1, GROVE_C = 2 };
static constexpr int GROVE_PORT_COUNT = 3;

// Route M5.Ex_I2C to this port (no-op if it is already there).
bool selectGrovePort(GrovePort port);
// Remember that a port carries I2C units, so the AM2302 search skips it.
void markGrovePortI2C(GrovePort port);
bool isGrovePortI2C(GrovePort port);
// Release Ex_I2C if the port it points to has no I2C units.
void releaseUnusedGroveBus();
// The camera drives XCLK on G2 (port A SDA). Call after the camera stops so
// the next selectGrovePort() routes the pins back to I2C.
void groveBusInvalidate();
// A port used as a plain GPIO (AM2302 data line): never scan it for I2C units.
void markGrovePortGpio(GrovePort port);
bool isGrovePortGpio(GrovePort port);
GrovePort grovePortForSignalPin(int pin);  // GROVE_NONE if not a Grove pin
// I2C clock for the selected port: 100 kHz on A (board pull-ups), 50 kHz on
// B and C, which only have the weak ESP32 internal pull-ups.
uint32_t groveI2cFreq();
// Signal (yellow) pin of a port, for single-wire sensors like the AM2302.
int grovePortSignalPin(GrovePort port);
// Other (white) pin of a port.
int grovePortOtherPin(GrovePort port);
const char* grovePortName(GrovePort port);
// Diagnostic for ports B and C (pin idle levels, pin drive/readback, I2C scan
// with both pin orders, 5 V / VBUS). Takes ~100 ms; call only from loop() or
// setup(), never while the camera is active. GET /grove/diag and once at boot.
void groveDiag(JsonDocument& doc);
// Runs groveDiag(), logs it and keeps it for groveDiagCached() (boot and
// the /status "Rescan Grove" button).
void logGroveDiag();
void groveDiagCached(JsonObject out);

#endif
