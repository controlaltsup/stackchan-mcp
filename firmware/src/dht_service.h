#ifndef DHT_SERVICE_H
#define DHT_SERVICE_H
#include <Arduino.h>
#include "config_loader.h"

// AM2302 / DHT22 temperature + humidity sensor on a single data pin.
// WARNING: the red Grove wire on CoreS3 Port A is 5 V. Many AM2302 modules
// pull DATA up to their VCC; ESP32-S3 pins are 3.3 V only. Power the sensor
// from 3.3 V or use a module without a pull-up to VCC (the library already
// enables the ESP32 internal pull-up).
// It is searched on STACKCHAN_AM2302_PIN first (default GPIO 1, red port A
// white wire), then on both wires of every Grove port with no I2C unit
// (A: G2/G1, B: G9/G8, C: G17/G18). Override the first pin in
// firmware/src/config.h if needed.
#ifndef STACKCHAN_AM2302_ENABLED
#define STACKCHAN_AM2302_ENABLED 1
#endif
#ifndef STACKCHAN_AM2302_PIN
#define STACKCHAN_AM2302_PIN 1
#endif

bool initDhtService();
bool isDhtAvailable();
// Returns false if the read failed (NAN in both values).
bool readDht(float& temperature, float& humidity);
// Full search with one 2.1 s retry on pulled-up pins (not port A); boot only.
bool dhtSearchAtBoot();
// Call from loop(): while not found, a quick search every 60 s when no
// camera session, audio or recording is running.
void updateDhtService();
// GPIO where the AM2302 was found, -1 while not found.
int dhtPin();
// Last good reading without touching the sensor. False if none yet.
bool dhtLastReading(float& temperature, float& humidity, uint32_t& ageMs);

#endif
