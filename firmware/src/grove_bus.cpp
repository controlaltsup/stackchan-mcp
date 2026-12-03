#include "grove_bus.h"
#include "grove_i2c.h"
#include <M5Unified.h>
#include <driver/gpio.h>
#include <ArduinoJson.h>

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
#if STACKCHAN_SR_ENABLED
    // GroveI2C.release() already left the pins as floating inputs; pinMode()
    // here would make the peripheral manager free Wire's I2C bus.
    return;
#endif
    // Stop driving the old port so it is not toggled together with the new one.
    pinMode(PINS[port].sda, INPUT);
    pinMode(PINS[port].scl, INPUT);
}

bool selectGrovePort(GrovePort port) {
    if (port == GROVE_NONE) return false;
    if (port == s_current) return true;
    if (s_current != GROVE_NONE) {
        GroveI2C.release();
        floatPins(s_current);
    }
    const bool ok = GroveI2C.begin(I2C_NUM_0, PINS[port].sda, PINS[port].scl);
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
        GroveI2C.release();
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
    if (s_current != GROVE_NONE) GroveI2C.release();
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
        case GROVE_A: return "A rojo (G2/G1)";
        case GROVE_B: return "B negro (G9/G8)";
        case GROVE_C: return "C azul (G17/G18)";
        default: return "none";
    }
}

// ── Diagnostic for ports B and C ────────────────────────────────────────────
// Idle pin levels with no pull-ups (a powered I2C unit with its own pull-ups
// reads 1/1; 0/0 means no 5 V or no pull-ups), then an I2C scan of
// 0x08..0x77 at 50 kHz with the documented pin order and with SDA/SCL swapped.
static void scanPort(int sda, int scl, JsonArray acks) {
    if (!GroveI2C.begin(I2C_NUM_0, sda, scl)) return;
    gpio_pullup_en((gpio_num_t)sda);
    gpio_pullup_en((gpio_num_t)scl);
    for (uint8_t addr = 0x08; addr <= 0x77; ++addr) {
        // The ACK is reported by stop(), not start() (see I2C_Class::scanID).
        const bool started = GroveI2C.start(addr, false, 50000);
        const bool acked = GroveI2C.stop();
        if (started && acked) acks.add(addr);
    }
    GroveI2C.release();
    pinMode(sda, INPUT);
    pinMode(scl, INPUT);
}

void groveDiag(JsonDocument& doc) {
    doc["ext_5v_output"] = M5.Power.getExtOutput();
    doc["vbus_mv"] = M5.Power.getVBUSVoltage();
    doc["battery_mv"] = M5.Power.getBatteryVoltage();
    doc["battery_level"] = M5.Power.getBatteryLevel();
    // Free the shared Ex_I2C peripheral; the next selectGrovePort() re-pins it.
    groveBusInvalidate();
    JsonArray ports = doc["ports"].to<JsonArray>();
    for (int p = GROVE_B; p <= GROVE_C; ++p) {
        const GrovePins& pins = PINS[p];
        JsonObject o = ports.add<JsonObject>();
        o["port"] = grovePortName((GrovePort)p);
        o["yellow_sda_pin"] = pins.sda;
        o["white_scl_pin"] = pins.scl;
        o["has_i2c_units"] = s_isI2C[p];
        if (s_isGpio[p]) {  // AM2302 data line: do not disturb it
            o["skipped"] = "AM2302 (single-wire) on this port";
            continue;
        }
        pinMode(pins.sda, INPUT);
        pinMode(pins.scl, INPUT);
        delay(2);
        o["idle_yellow"] = digitalRead(pins.sda);
        o["idle_white"] = digitalRead(pins.scl);
        // Open-drain drive test, no internal pull-ups: pull each line LOW and
        // read both pads back, then release it and read it again (HIGH only
        // if something on the port pulls it up).
        JsonObject drive = o["drive_test"].to<JsonObject>();
        const int pinList[2] = { pins.sda, pins.scl };
        const char* names[2] = { "yellow_low", "white_low" };
        for (int i = 0; i < 2; ++i) {
            const gpio_num_t g = (gpio_num_t)pinList[i];
            gpio_set_direction(g, GPIO_MODE_INPUT_OUTPUT_OD);
            gpio_set_pull_mode(g, GPIO_FLOATING);
            gpio_set_level(g, 0);
            delayMicroseconds(200);
            JsonObject r = drive[names[i]].to<JsonObject>();
            r["self"] = gpio_get_level(g);
            r["other"] = digitalRead(pinList[1 - i]);
            gpio_set_level(g, 1);
            delayMicroseconds(500);
            r["released"] = gpio_get_level(g);
            pinMode(pinList[i], INPUT);
        }
        scanPort(pins.sda, pins.scl, o["acks"].to<JsonArray>());
        scanPort(pins.scl, pins.sda, o["acks_swapped"].to<JsonArray>());
    }
}

// Last diagnostic result (boot or rescan), served by /status.json.
static JsonDocument s_diagCache;
static uint32_t s_diagMs = 0;

void groveDiagCached(JsonObject out) {
    out.set(s_diagCache.as<JsonObjectConst>());
    if (s_diagMs) out["age_ms"] = millis() - s_diagMs;
}

void logGroveDiag() {
    JsonDocument& doc = s_diagCache;
    doc.clear();
    groveDiag(doc);
    s_diagMs = millis();
    Serial.printf("[GROVE] 5V out=%d VBUS=%dmV bat=%dmV\n", (int)(doc["ext_5v_output"] | false),
                  (int)(doc["vbus_mv"] | 0), (int)(doc["battery_mv"] | 0));
    for (JsonObject o : doc["ports"].as<JsonArray>()) {
        String acks, swapped;
        for (int a : o["acks"].as<JsonArray>()) acks += String(" 0x") + String(a, HEX);
        for (int a : o["acks_swapped"].as<JsonArray>()) swapped += String(" 0x") + String(a, HEX);
        if (o["skipped"].is<const char*>()) {
            Serial.printf("[GROVE] %s: %s\n", o["port"].as<const char*>(), o["skipped"].as<const char*>());
            continue;
        }
        JsonObject y = o["drive_test"]["yellow_low"], w = o["drive_test"]["white_low"];
        Serial.printf("[GROVE] %s idle yellow(G%d)=%d white(G%d)=%d | drive Y:%d/%d/%d W:%d/%d/%d "
                      "(self/other/released) | ACK:%s | ACK swapped:%s\n",
                      o["port"].as<const char*>(), (int)o["yellow_sda_pin"], (int)o["idle_yellow"],
                      (int)o["white_scl_pin"], (int)o["idle_white"],
                      (int)y["self"], (int)y["other"], (int)y["released"],
                      (int)w["self"], (int)w["other"], (int)w["released"],
                      acks.length() ? acks.c_str() : " none", swapped.length() ? swapped.c_str() : " none");
    }
}
