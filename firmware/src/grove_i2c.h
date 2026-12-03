#ifndef GROVE_I2C_H
#define GROVE_I2C_H
#include <Arduino.h>
#include <driver/i2c.h>

// I2C master on the Grove ports, with the same calls as M5.Ex_I2C.
//
// Normal firmware (arduino-esp32 2.0.x): forwards to M5.Ex_I2C, as before.
// Voice firmware (arduino-esp32 3.x, STACKCHAN_SR_ENABLED): M5GFX's
// register-level I2C code gets no ACK from any Grove unit on that core, so
// the ports are driven through Arduino's Wire (I2C0) instead.
//
// Pattern support: start(addr,false) + write()* + stop()  (write; with no
// write it is a probe), start(addr,true) + read() + stop(), readRegister(),
// writeRegister8(). stop() returns whether the device ACKed.
// Every start() must be closed by stop(): in the voice build an open write
// keeps Wire's lock and the next bus call would wait forever.
class GroveI2cBus {
public:
    bool begin(i2c_port_t port, int sda, int scl);
    bool release();
    bool start(uint8_t addr, bool read, uint32_t freq);
    bool write(const uint8_t* data, size_t len);
    bool read(uint8_t* buf, size_t len);
    bool stop();
    bool readRegister(uint8_t addr, uint8_t reg, uint8_t* buf, size_t len, uint32_t freq);
    bool writeRegister8(uint8_t addr, uint8_t reg, uint8_t val, uint32_t freq);
};

extern GroveI2cBus GroveI2C;

#endif
