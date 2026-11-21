#ifndef LED_SERVICE_H
#define LED_SERVICE_H
#include <Arduino.h>

// 12 RGB LEDs on the Stack-chan body (0-5 left, 6-11 right), driven by the
// BSP IO expander on the internal I2C bus.
// index < 0 sets all LEDs. Returns false if the bus is busy (camera session)
// or the index is out of range.
bool setLedColor(int index, uint8_t r, uint8_t g, uint8_t b, const char** error);

#endif
