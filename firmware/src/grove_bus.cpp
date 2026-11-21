#include "grove_bus.h"
#include <M5Unified.h>
#include <driver/gpio.h>

struct GrovePins { int sda; int scl; };
static const GrovePins PINS[GROVE_PORT_COUNT] = {
    { 2, 1 },    // A: SDA G2,  SCL G1
    { 9, 8 },    // B: SDA G9,  SCL G8
    { 17, 18 },  // C: SDA G17, SCL G18
};
static GrovePort s_current = GROVE_NONE;
static bool s_isI2C[GROVE_PORT_COUNT] = { false, false, false };
static bool s_isGpio[GROVE_PORT_COUNT] = { false, false, false };

static void floatPins(GrovePort port) {
    if (port == GROVE_NONE) return;
    // Stop driving the old port so it is not toggled together with the new one.
    pinMode(PINS[port].sda, INPUT);
    pinMode(PINS[port].scl, INPUT);
}

bool selectGrovePort(GrovePort port) {
    if (port == GROVE_NONE) return false;
    if (port == s_current) return true;
    if (s_current != GROVE_NONE) {
        M5.Ex_I2C.release();
        floatPins(s_current);
    }
    const bool ok = M5.Ex_I2C.begin(I2C_NUM_0, PINS[port].sda, PINS[port].scl);
    if (ok) {
        // Port A has pull-ups on the board; ports B and C do not. Enable the
        // ESP32 internal ones so units without their own pull-ups still work.
        gpio_pullup_en((gpio_num_t)PINS[port].sda);
        gpio_pullup_en((gpio_num_t)PINS[port].scl);
    }
    s_current = ok ? port : GROVE_NONE;
    return ok;
}

void markGrovePortI2C(GrovePort port) {
    if (port != GROVE_NONE) s_isI2C[port] = true;
}

bool isGrovePortI2C(GrovePort port) {
    return port != GROVE_NONE && s_isI2C[port];
}

void releaseUnusedGroveBus() {
    if (s_current != GROVE_NONE && !s_isI2C[s_current]) {
        M5.Ex_I2C.release();
        floatPins(s_current);
        s_current = GROVE_NONE;
    }
}

void markGrovePortGpio(GrovePort port) {
    if (port != GROVE_NONE) s_isGpio[port] = true;
}

bool isGrovePortGpio(GrovePort port) {
    return port != GROVE_NONE && s_isGpio[port];
}

GrovePort grovePortForSignalPin(int pin) {
    for (int p = 0; p < GROVE_PORT_COUNT; ++p) {
        if (PINS[p].sda == pin || PINS[p].scl == pin) return (GrovePort)p;
    }
    return GROVE_NONE;
}

uint32_t groveI2cFreq() {
    return (s_current == GROVE_A || s_current == GROVE_NONE) ? 100000 : 50000;
}

void groveBusInvalidate() {
    if (s_current != GROVE_NONE) M5.Ex_I2C.release();
    s_current = GROVE_NONE;
}

int grovePortSignalPin(GrovePort port) {
    return port == GROVE_NONE ? -1 : PINS[port].sda;  // yellow wire
}

int grovePortOtherPin(GrovePort port) {
    return port == GROVE_NONE ? -1 : PINS[port].scl;  // white wire
}

const char* grovePortName(GrovePort port) {
    switch (port) {
        case GROVE_A: return "A (red)";
        case GROVE_B: return "B (black)";
        case GROVE_C: return "C (blue)";
        default: return "none";
    }
}
