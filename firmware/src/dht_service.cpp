#include "dht_service.h"
#include <DHT.h>
#include "grove_bus.h"

static bool s_dhtReady = false;
static float s_lastTemp = NAN;
static float s_lastHum = NAN;
static uint32_t s_lastGoodMs = 0;

#if STACKCHAN_AM2302_ENABLED
static DHT* s_dht = nullptr;
static int s_pin = -1;          // pin where the sensor was found (-1 = searching)
static uint32_t s_lastSearchMs = 0;
#endif

// A good reading stays valid this long, so an occasional failed read (common
// with DHT sensors while WiFi is busy) does not turn into an error.
static constexpr uint32_t DHT_STALE_MS = 30000;
// A full search blocks for ~0.3 s per candidate pin; with an ENV III also
// answering /env, do not repeat it on every request.
static constexpr uint32_t DHT_SEARCH_INTERVAL_MS = 30000;

bool initDhtService() {
#if STACKCHAN_AM2302_ENABLED
    // The sensor is searched lazily on the yellow wire of every Grove port
    // that has no I2C unit, the first time a reading is requested.
    s_dhtReady = true;
    Serial.println("[DHT] AM2302 search enabled on free Grove ports");
    return true;
#else
    return false;
#endif
}

bool isDhtAvailable() {
    return s_dhtReady;
}

bool dhtLastReading(float& temperature, float& humidity, uint32_t& ageMs) {
    if (s_lastGoodMs == 0) return false;
    temperature = s_lastTemp;
    humidity = s_lastHum;
    ageMs = millis() - s_lastGoodMs;
    return true;
}

int dhtPin() {
#if STACKCHAN_AM2302_ENABLED
    return s_pin;
#else
    return -1;
#endif
}

#if STACKCHAN_AM2302_ENABLED
static bool tryPin(int pin, float& t, float& h) {
    // The pin may be routed to the Grove I2C bus right now; drop that first.
    groveBusInvalidate();
    // A connected AM2302 module pulls its data line up; a free pin floats or
    // reads LOW. Only such a pin gets a second try below.
    pinMode(pin, INPUT);
    delayMicroseconds(100);
    const bool pulledUp = digitalRead(pin) == HIGH;
    delete s_dht;
    s_dht = new DHT(pin, DHT22);
    s_dht->begin();
    h = s_dht->readHumidity(true);
    t = s_dht->readTemperature(false, false);  // reuse the read above (AM2302 needs ~2 s between reads)
    if ((isnan(t) || isnan(h)) && pulledUp) {
        // The first read after power-up or a pin change often fails.
        delay(2100);
        h = s_dht->readHumidity(true);
        t = s_dht->readTemperature(false, false);
    }
    Serial.printf("[DHT] GPIO %d: idle %s, %s\n", pin, pulledUp ? "HIGH" : "LOW",
                  (!isnan(t) && !isnan(h)) ? "AM2302 answered" : "no answer");
    return !isnan(t) && !isnan(h);
}

static bool searchSensor(float& t, float& h) {
    // STACKCHAN_AM2302_PIN (default GPIO 1: red port A, white wire) first, then the
    // other free ports.
    int candidates[2 * GROVE_PORT_COUNT + 1];
    int n = 0;
    candidates[n++] = STACKCHAN_AM2302_PIN;
    for (int p = 0; p < GROVE_PORT_COUNT; ++p) {
        const int pins[2] = { grovePortSignalPin((GrovePort)p), grovePortOtherPin((GrovePort)p) };
        for (int pin : pins) {
            if (pin != STACKCHAN_AM2302_PIN) candidates[n++] = pin;
        }
    }
    for (int i = 0; i < n; ++i) {
        // Never drive a pin that belongs to a port carrying I2C units.
        if (isGrovePortI2C(grovePortForSignalPin(candidates[i]))) continue;
        if (tryPin(candidates[i], t, h)) {
            s_pin = candidates[i];
            markGrovePortGpio(grovePortForSignalPin(s_pin));
            Serial.printf("[DHT] AM2302 found on GPIO %d (port %s)\n", s_pin,
                          grovePortName(grovePortForSignalPin(s_pin)));
            return true;
        }
        pinMode(candidates[i], INPUT);
    }
    static bool loggedMiss = false;
    if (!loggedMiss) {
        loggedMiss = true;
        Serial.printf("[DHT] No AM2302 on %d free pin(s); retrying every %lu s\n", n,
                      (unsigned long)(DHT_SEARCH_INTERVAL_MS / 1000));
    }
    delete s_dht;
    s_dht = nullptr;
    return false;
}
#endif

bool readDht(float& temperature, float& humidity) {
    temperature = NAN;
    humidity = NAN;
#if STACKCHAN_AM2302_ENABLED
    if (!s_dhtReady) return false;
    const uint32_t now = millis();
    float h = NAN, t = NAN;
    if (s_pin < 0) {
        if (s_lastSearchMs != 0 && now - s_lastSearchMs < DHT_SEARCH_INTERVAL_MS) return false;
        s_lastSearchMs = now;
        if (!searchSensor(t, h)) return false;
    } else {
        // The library caches results for 2 s, so frequent polling is cheap.
        h = s_dht->readHumidity();
        t = s_dht->readTemperature();
    }
    if (!isnan(t) && !isnan(h)) {
        s_lastTemp = t;
        s_lastHum = h;
        s_lastGoodMs = now;
    }
    if (s_lastGoodMs != 0 && now - s_lastGoodMs <= DHT_STALE_MS) {
        temperature = s_lastTemp;
        humidity = s_lastHum;
        return true;
    }
    return false;
#else
    return false;
#endif
}
