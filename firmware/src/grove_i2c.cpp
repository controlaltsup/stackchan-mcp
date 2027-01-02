#include "grove_i2c.h"

GroveI2cBus GroveI2C;

#if GROVE_I2C_USES_WIRE
// ── arduino-esp32 3.x: Arduino Wire on I2C0 ─────────────────────────────────
#include <Wire.h>
#include <driver/gpio.h>
#include <esp_idf_version.h>
#include <esp_rom_gpio.h>
#if ESP_IDF_VERSION_MAJOR >= 6
#include <esp_private/gpio.h>
#include <soc/io_mux_reg.h>
#endif
#include <soc/gpio_sig_map.h>
#if __has_include(<hal/i2c_periph.h>)  // ESP-IDF 6
#include <hal/i2c_periph.h>
#else
#include <soc/i2c_periph.h>
#endif

enum class XferState : uint8_t { Idle, Write, Read, ReadDone };
static XferState s_state = XferState::Idle;
static uint8_t s_addr = 0;
static bool s_readOk = false;
// Wire's receive buffer (I2C_BUFFER_LENGTH, 128 by default); requestFrom()
// does not clamp the length to it on 3.x.
static constexpr size_t WIRE_MAX_READ = 128;
// One clock for every port: Wire.setClock() re-creates every device handle
// on 3.x, so it is never changed. 50 kHz suits B/C (weak internal
// pull-ups) and works on A too.
static constexpr uint32_t GROVE_WIRE_FREQ = 50000;

// The IDF I2C bus is created once and kept. Switching Grove ports only
// moves I2C0's signals in the GPIO matrix (as M5GFX does), because each
// Wire.end()/begin() pair frees and re-allocates the bus, its interrupt and
// device handles in internal RAM, which ESP-SR leaves very little of.
static int s_reqSda = -1, s_reqScl = -1;        // port asked for (-1 = released)
static int s_routedSda = -1, s_routedScl = -1;  // pins I2C0 is routed to now

static void unroutePins(int sda, int scl) {
    // Plain GPIO inputs, no pulls, without pinMode(): pinMode() on the pins
    // Wire.begin() registered would make the peripheral manager tear the bus down.
    const int pins[2] = { sda, scl };
    for (int pin : pins) {
        if (pin < 0) continue;
        esp_rom_gpio_connect_out_signal(pin, SIG_GPIO_OUT_IDX, false, false);
        gpio_set_direction((gpio_num_t)pin, GPIO_MODE_INPUT);
        gpio_set_pull_mode((gpio_num_t)pin, GPIO_FLOATING);
    }
    // Feed the controller idle-high inputs instead of the old pins (which
    // may carry the camera XCLK on G2 meanwhile), as the IDF does on deinit.
    if (sda >= 0) esp_rom_gpio_connect_in_signal(GPIO_MATRIX_CONST_ONE_INPUT, i2c_periph_signal[0].sda_in_sig, false);
    if (scl >= 0) esp_rom_gpio_connect_in_signal(GPIO_MATRIX_CONST_ONE_INPUT, i2c_periph_signal[0].scl_in_sig, false);
}

static void routePin(int pin, uint32_t outSig, uint32_t inSig) {
    gpio_set_level((gpio_num_t)pin, 1);
#if ESP_IDF_VERSION_MAJOR >= 6
    gpio_iomux_output((gpio_num_t)pin, PIN_FUNC_GPIO);  // as M5GFX does on IDF 6
#else
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
    gpio_iomux_out((uint8_t)pin, PIN_FUNC_GPIO, false);  // as M5GFX does on IDF 5.x
#pragma GCC diagnostic pop
#endif
    gpio_set_direction((gpio_num_t)pin, GPIO_MODE_INPUT_OUTPUT_OD);
    gpio_set_pull_mode((gpio_num_t)pin, GPIO_PULLUP_ONLY);
    esp_rom_gpio_connect_out_signal(pin, outSig, false, false);
    esp_rom_gpio_connect_in_signal(pin, inSig, false);
}

// Makes sure the bus exists and is routed to the requested port.
static bool ensureRouted() {
    if (s_reqSda < 0 || s_reqScl < 0) return false;
    if (!i2cIsInit(0)) {
        // First use, or the peripheral manager freed it after a pinMode()
        // on its original pins (AM2302 search, Grove diagnostic).
        if (s_routedSda != s_reqSda || s_routedScl != s_reqScl) unroutePins(s_routedSda, s_routedScl);
        if (!Wire.begin(s_reqSda, s_reqScl, GROVE_WIRE_FREQ)) {
            s_routedSda = s_routedScl = -1;
            return false;
        }
        Wire.setTimeOut(50);  // ms; SHT30 clock stretching is ~15 ms
        s_routedSda = s_reqSda;
        s_routedScl = s_reqScl;
        return true;
    }
    if (s_routedSda == s_reqSda && s_routedScl == s_reqScl) return true;
    unroutePins(s_routedSda, s_routedScl);
    routePin(s_reqSda, i2c_periph_signal[0].sda_out_sig, i2c_periph_signal[0].sda_in_sig);
    routePin(s_reqScl, i2c_periph_signal[0].scl_out_sig, i2c_periph_signal[0].scl_in_sig);
    s_routedSda = s_reqSda;
    s_routedScl = s_reqScl;
    return true;
}

bool GroveI2cBus::begin(i2c_port_t /*port*/, int sda, int scl) {
    s_state = XferState::Idle;
    s_reqSda = sda;
    s_reqScl = scl;
    return ensureRouted();
}

bool GroveI2cBus::release() {
    // The bus stays allocated; only the pins are handed back as inputs.
    s_state = XferState::Idle;
    s_reqSda = s_reqScl = -1;
    if (i2cIsInit(0)) unroutePins(s_routedSda, s_routedScl);
    s_routedSda = s_routedScl = -1;
    return true;
}

bool GroveI2cBus::start(uint8_t addr, bool read, uint32_t freq) {
    (void)freq;
    if (!ensureRouted()) return false;
    s_addr = addr;
    s_readOk = false;
    if (read) {
        s_state = XferState::Read;  // the bus transfer happens in read()
    } else {
        Wire.beginTransmission(addr);
        s_state = XferState::Write;
    }
    return true;
}

bool GroveI2cBus::write(const uint8_t* data, size_t len) {
    if (s_state != XferState::Write) return false;
    return Wire.write(data, len) == len;
}

bool GroveI2cBus::read(uint8_t* buf, size_t len) {
    if (s_state != XferState::Read || len == 0 || len > WIRE_MAX_READ) return false;
    const size_t got = Wire.requestFrom((uint16_t)s_addr, (size_t)len, true);
    for (size_t i = 0; i < got && i < len; ++i) buf[i] = (uint8_t)Wire.read();
    while (Wire.available()) Wire.read();
    s_readOk = (got == len);
    s_state = XferState::ReadDone;
    return s_readOk;
}

bool GroveI2cBus::stop() {
    const XferState st = s_state;
    s_state = XferState::Idle;
    switch (st) {
        case XferState::Write:
            // With no bytes written this is an address probe.
            return Wire.endTransmission(true) == 0;
        case XferState::ReadDone:
            return s_readOk;
        case XferState::Read: {
            // start(read) without read(): probe the address.
            if (!ensureRouted()) return false;
            Wire.beginTransmission(s_addr);
            return Wire.endTransmission(true) == 0;
        }
        default:
            return false;
    }
}

bool GroveI2cBus::readRegister(uint8_t addr, uint8_t reg, uint8_t* buf, size_t len, uint32_t freq) {
    (void)freq;
    s_state = XferState::Idle;
    if (len == 0 || len > WIRE_MAX_READ || !ensureRouted()) return false;
    Wire.beginTransmission(addr);
    Wire.write(reg);
    if (Wire.endTransmission(false) != 0) return false;  // repeated start
    const size_t got = Wire.requestFrom((uint16_t)addr, (size_t)len, true);
    for (size_t i = 0; i < got && i < len; ++i) buf[i] = (uint8_t)Wire.read();
    while (Wire.available()) Wire.read();
    return got == len;
}

bool GroveI2cBus::writeRegister8(uint8_t addr, uint8_t reg, uint8_t val, uint32_t freq) {
    (void)freq;
    s_state = XferState::Idle;
    if (!ensureRouted()) return false;
    Wire.beginTransmission(addr);
    Wire.write(reg);
    Wire.write(val);
    return Wire.endTransmission(true) == 0;
}

#else
// ── arduino-esp32 2.0.x: M5.Ex_I2C ──────────────────────────────────────────
#include <M5Unified.h>

bool GroveI2cBus::begin(i2c_port_t port, int sda, int scl) { return M5.Ex_I2C.begin(port, sda, scl); }
bool GroveI2cBus::release() { return M5.Ex_I2C.release(); }
bool GroveI2cBus::start(uint8_t addr, bool read, uint32_t freq) { return M5.Ex_I2C.start(addr, read, freq); }
bool GroveI2cBus::write(const uint8_t* data, size_t len) { return M5.Ex_I2C.write(data, len); }
bool GroveI2cBus::read(uint8_t* buf, size_t len) { return M5.Ex_I2C.read(buf, len); }
bool GroveI2cBus::stop() { return M5.Ex_I2C.stop(); }
bool GroveI2cBus::readRegister(uint8_t addr, uint8_t reg, uint8_t* buf, size_t len, uint32_t freq) {
    return M5.Ex_I2C.readRegister(addr, reg, buf, len, freq);
}
bool GroveI2cBus::writeRegister8(uint8_t addr, uint8_t reg, uint8_t val, uint32_t freq) {
    return M5.Ex_I2C.writeRegister8(addr, reg, val, freq);
}
#endif
