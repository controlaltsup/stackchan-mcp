#include "env_service.h"
#include "grove_bus.h"
#include "camera_service.h"
#include <Arduino.h>
#include <Wire.h>
#include <M5Unified.h>

// ── I2C bus ──────────────────────────────────────────────────────────────────
// CoreS3 internal I2C: SDA=12, SCL=11 (shared with GC0308 SCCB and other
// onboard peripherals). M5Unified drives this bus as In_I2C; we re-use it
// here via the global Wire instance that M5StackChan.begin() already
// initialised at 400 kHz.
//
// Library choice: direct I2C reads, no external library.
// Rationale: the project has no M5Unit-ENV dependency and every other
// service in the codebase talks to hardware directly (e.g. camera_service
// calls esp_camera_init directly, servo_service calls StackChan-BSP directly).
// Rolling our own thin driver keeps the pattern consistent and avoids pulling
// in a library that wants to own the Wire bus.

// ── Known addresses ───────────────────────────────────────────────────────────
// SHT31:   0x44 (ADDR pin low, default)  or  0x45 (ADDR pin high)
// QMP6988: 0x70 (SDO pin low, default)   or  0x56 (SDO pin high)
static constexpr uint8_t SHT31_ADDR_PRIMARY   = 0x44;
static constexpr uint8_t SHT31_ADDR_ALTERNATE = 0x45;
static constexpr uint8_t QMP_ADDR_PRIMARY      = 0x70;
static constexpr uint8_t QMP_ADDR_ALTERNATE    = 0x56;
// BME688 (M5Stack ENV Pro): 0x77 (SDO high, the ENV Pro default) or 0x76
static constexpr uint8_t BME_ADDR_PRIMARY      = 0x77;
static constexpr uint8_t BME_ADDR_ALTERNATE    = 0x76;

// ── Module state ─────────────────────────────────────────────────────────────
static bool    s_sht31Found   = false;
static bool    s_qmpFound     = false;
static uint8_t s_sht31Addr   = 0;
static uint8_t s_qmpAddr     = 0;
static bool    s_bmeFound    = false;  // BME688 (ENV Pro)
static uint8_t s_bmeAddr     = 0;
static float s_cacheT = NAN, s_cacheH = NAN, s_cacheP = NAN;  // last good readEnv()
static uint32_t s_cacheMs = 0;
static GrovePort s_envPort = GROVE_NONE;  // Grove port where the ENV III was found
static bool    s_usingPortA  = false;   // true = 外部Port A (G1/G2), false = 内部总线

// CoreS3 Port A (Grove红口 / 排针引出) 的 I2C 引脚
// 2026/7/29 实测：CoreS3 的 Port A 是 G2=SDA、G1=SCL（跟直觉相反）。
// 穷举扫描的证据：G1/G2 那组一个都扫不到，反过来才看到 0x44 + 0x70。
static constexpr int PORTA_SDA = 2;
static constexpr int PORTA_SCL = 1;

// 当前使用的总线。内部总线是 M5Unified 已经初始化好的 Wire；
// Port A 用第二个 I2C 外设 Wire1 —— 不去 end/re-begin M5 占着的 Wire，
// 否则会在启动时挂死（2026/7/29 实测：Wire.end() 后板子卡在扫描不动）。
#define I2C_FREQ (groveI2cFreq())  // 100 kHz on A, 50 kHz on B/C; was 100000   // Grove 线偏长，100kHz 稳
static char s_lastError[64] = "";   // 最后一次读取失败的原因，走 HTTP 暴露（串口在启动后会哑）

// QMP6988 calibration coefficients (loaded once in initEnvService)
// 2026/7/29 v2: 第一版是凭记忆写的假补偿(读数191.7hPa)。真实流程见数据手册§4.3:
// ①OTP原始值要过仿射映射 K = A + S*OTP/32767 (每个系数A/S不同,下表)
// ②a0/b00是20bit带符号(高16bit + 0xB8扩展字节各4bit),除16
// ③ADC原始值带偏置: Dt = rawT - 2^23, Dp = rawP - 2^23
static float   s_qmpA0  = 0.0f, s_qmpA1 = 0.0f, s_qmpA2 = 0.0f;
static float   s_qmpB00 = 0.0f, s_qmpBt1 = 0.0f, s_qmpBt2 = 0.0f;
static float   s_qmpBp1 = 0.0f, s_qmpB11 = 0.0f, s_qmpBp2 = 0.0f;
static float   s_qmpB12 = 0.0f, s_qmpB21 = 0.0f, s_qmpBp3 = 0.0f;
static bool    s_qmpCalOk  = false;
// 诊断快照：/env/debug 用，原样吐给电脑端算账
static uint8_t s_dbgCal[25] = {};
static uint32_t s_dbgRawP = 0, s_dbgRawT = 0;

// ── I2C probe ────────────────────────────────────────────────────────────────
// Returns true when a device ACKs at the given address.
static bool i2cProbe(uint8_t addr) {
    // M5's start() only queues the address; the ACK/NACK is reported by
    // stop() (I2C_Class::scanID() is start() && stop()).
    const bool started = M5.Ex_I2C.start(addr, false, I2C_FREQ);
    const bool acked = M5.Ex_I2C.stop();
    return started && acked;
}

// ── SHT31 helpers ────────────────────────────────────────────────────────────
// Issue a soft-reset so the sensor starts from a known state.
static void sht31SoftReset(uint8_t addr) {
    const uint8_t cmd[2] = { 0x30, 0xA2 };
    M5.Ex_I2C.start(addr, false, I2C_FREQ);
    M5.Ex_I2C.write(cmd, 2);
    M5.Ex_I2C.stop();
    delay(15);
}

// Read temperature (°C) and relative humidity (%) from SHT31.
// Returns false on CRC error or read timeout.
static bool sht31Read(uint8_t addr, float& temp, float& hum) {
    // 0x2C06 = 单次测量、高重复度、开启 clock stretching。
    // 比 0x2400 更稳：由传感器拉住时钟线直到数据就绪，不依赖主机 delay。
    const uint8_t cmd[2] = { 0x2C, 0x06 };
    if (!M5.Ex_I2C.start(addr, false, I2C_FREQ) || !M5.Ex_I2C.write(cmd, 2)) {
        M5.Ex_I2C.stop();
        snprintf(s_lastError, sizeof(s_lastError), "cmd write failed");
        return false;
    }
    M5.Ex_I2C.stop();

    delay(20);

    uint8_t raw[6];
    if (!M5.Ex_I2C.start(addr, true, I2C_FREQ) || !M5.Ex_I2C.read(raw, 6)) {
        M5.Ex_I2C.stop();
        snprintf(s_lastError, sizeof(s_lastError), "read failed");
        return false;
    }
    M5.Ex_I2C.stop();

    // CRC-8 check (polynomial 0x31, init 0xFF)
    auto crc8 = [](const uint8_t* data, int len) -> uint8_t {
        uint8_t crc = 0xFF;
        for (int i = 0; i < len; i++) {
            crc ^= data[i];
            for (int b = 0; b < 8; b++) {
                crc = (crc & 0x80) ? ((crc << 1) ^ 0x31) : (crc << 1);
            }
        }
        return crc;
    };

    if (crc8(raw, 2) != raw[2] || crc8(raw + 3, 2) != raw[5]) {
        snprintf(s_lastError, sizeof(s_lastError), "CRC mismatch");
        return false;
    }

    uint16_t rawT = ((uint16_t)raw[0] << 8) | raw[1];
    uint16_t rawH = ((uint16_t)raw[3] << 8) | raw[4];

    temp = -45.0f + 175.0f * ((float)rawT / 65535.0f);
    hum  = 100.0f * ((float)rawH / 65535.0f);
    return true;
}

// ── QMP6988 helpers ───────────────────────────────────────────────────────────
// QMP6988 register map (abbreviated)
static constexpr uint8_t QMP_REG_CHIP_ID   = 0xD1;
static constexpr uint8_t QMP_REG_RESET     = 0xE0;
static constexpr uint8_t QMP_REG_IO_SETUP  = 0xF5;
// 2026/7/29 v3: CTRL_MEAS是0xF4不是0xF3(BMP280家族布局)。写错寄存器=测量
// 从未触发=ADC永远读零——191.7和-4694.2都是给一串零做精密补偿的结果。
// 破案靠/env/debug把cal字节拿下来手算"全零输入"，结果跟设备报数完美吻合。
static constexpr uint8_t QMP_REG_CTRL_MEAS = 0xF4;
static constexpr uint8_t QMP_REG_PRESS_MSB = 0xF7;
static constexpr uint8_t QMP_REG_CALIB     = 0xA0;  // calibration block start

static uint8_t qmpReadReg(uint8_t addr, uint8_t reg) {
    uint8_t val = 0;
    if (M5.Ex_I2C.start(addr, false, I2C_FREQ) && M5.Ex_I2C.write(&reg, 1)) {
        M5.Ex_I2C.stop();
        if (M5.Ex_I2C.start(addr, true, I2C_FREQ)) {
            M5.Ex_I2C.read(&val, 1);
        }
    }
    M5.Ex_I2C.stop();
    return val;
}

static bool qmpReadBurst(uint8_t addr, uint8_t reg, uint8_t* buf, uint8_t len) {
    if (!M5.Ex_I2C.start(addr, false, I2C_FREQ) || !M5.Ex_I2C.write(&reg, 1)) {
        M5.Ex_I2C.stop();
        return false;
    }
    M5.Ex_I2C.stop();
    if (!M5.Ex_I2C.start(addr, true, I2C_FREQ) || !M5.Ex_I2C.read(buf, len)) {
        M5.Ex_I2C.stop();
        return false;
    }
    M5.Ex_I2C.stop();
    return true;
}

static void qmpWriteReg(uint8_t addr, uint8_t reg, uint8_t val) {
    M5.Ex_I2C.start(addr, false, I2C_FREQ);
    { uint8_t _b = (reg); M5.Ex_I2C.write(&_b, 1); }
    { uint8_t _b = (val); M5.Ex_I2C.write(&_b, 1); }
    (M5.Ex_I2C.stop(), 0);
}

// Convert two consecutive bytes (big-endian) to a signed 16-bit integer.
static int16_t be16s(const uint8_t* b) {
    return (int16_t)(((uint16_t)b[0] << 8) | b[1]);
}

// Convert two consecutive bytes (big-endian) to an unsigned 16-bit integer.
static uint16_t be16u(const uint8_t* b) {
    return ((uint16_t)b[0] << 8) | b[1];
}

// OTP仿射映射：K = A + S * otp / 32767  (datasheet §4.3 Conversion factors)
static float qmpCoef(int16_t otp, float A, float S) {
    return A + S * (float)otp / 32767.0f;
}

// Load calibration coefficients from QMP6988 OTP registers (datasheet §4.3).
// OTP布局 0xA0起25字节：b00,bt1,bt2,bp1,b11,bp2,b12,b21,bp3 各16bit BE，
// 然后 a0(0xB2,20bit),a1,a2，最后 0xB8 = b00_a0_ex（b00低4bit<<4 | a0低4bit）。
static bool qmpLoadCalibration(uint8_t addr) {
    uint8_t cal[25];
    if (!qmpReadBurst(addr, QMP_REG_CALIB, cal, 25)) return false;
    memcpy(s_dbgCal, cal, 25);

    // 20bit带符号的 a0/b00（高16bit拼上扩展字节的4bit，算术右移补符号）
    int32_t b00_20 = ((int32_t)((be16u(cal + 0)  << 16) | ((cal[24] & 0xF0) << 8))) >> 12;
    int32_t a0_20  = ((int32_t)((be16u(cal + 18) << 16) | ((cal[24] & 0x0F) << 12))) >> 12;
    s_qmpB00 = (float)b00_20 / 16.0f;
    s_qmpA0  = (float)a0_20  / 16.0f;

    s_qmpBt1 = qmpCoef(be16s(cal + 2),  1.0e-01f,  9.1e-02f);
    s_qmpBt2 = qmpCoef(be16s(cal + 4),  1.2e-08f,  1.2e-06f);
    s_qmpBp1 = qmpCoef(be16s(cal + 6),  3.3e-02f,  1.9e-02f);
    s_qmpB11 = qmpCoef(be16s(cal + 8),  2.1e-07f,  1.4e-07f);
    s_qmpBp2 = qmpCoef(be16s(cal + 10), -6.3e-10f, 3.5e-10f);
    s_qmpB12 = qmpCoef(be16s(cal + 12), 2.9e-13f,  7.6e-13f);
    s_qmpB21 = qmpCoef(be16s(cal + 14), 2.1e-15f,  1.2e-14f);
    s_qmpBp3 = qmpCoef(be16s(cal + 16), 1.3e-16f,  7.9e-17f);
    s_qmpA1  = qmpCoef(be16s(cal + 20), -6.3e-03f, 4.3e-04f);
    s_qmpA2  = qmpCoef(be16s(cal + 22), -1.9e-11f, 1.2e-10f);

    s_qmpCalOk = true;
    return true;
}

// Read pressure (hPa) and temperature (°C) from QMP6988.
// Temperature output is a bonus; we only use it as a cross-check;
// humidity always comes from SHT31.
static bool qmpRead(uint8_t addr, float& pressure, float& tempOut) {
    if (!s_qmpCalOk) return false;

    // Trigger forced measurement: oversampling ×8 for both P and T (0b 101 101),
    // mode = forced (01). Register 0xF3.
    qmpWriteReg(addr, QMP_REG_CTRL_MEAS, 0xB5);  // 0b1011_0101
    delay(40);  // worst-case measurement time ≈ 37 ms at ×8 oversampling

    uint8_t raw[6];
    if (!qmpReadBurst(addr, QMP_REG_PRESS_MSB, raw, 6)) return false;

    // Raw 24-bit，减 2^23 偏置得到带符号的 Dt/Dp（第一版漏了这步 → 191.7hPa）
    uint32_t rawP = ((uint32_t)raw[0] << 16) | ((uint32_t)raw[1] << 8) | raw[2];
    uint32_t rawT = ((uint32_t)raw[3] << 16) | ((uint32_t)raw[4] << 8) | raw[5];
    s_dbgRawP = rawP; s_dbgRawT = rawT;
    float Dp = (float)((int32_t)rawP - 8388608);
    float Dt = (float)((int32_t)rawT - 8388608);

    // Datasheet §4.3 compensation（Tr单位是256*°C，Pr单位是Pa）
    float Tr = s_qmpA0 + s_qmpA1 * Dt + s_qmpA2 * Dt * Dt;

    float Pr = s_qmpB00
             + s_qmpBt1 * Tr
             + s_qmpBp1 * Dp
             + s_qmpB11 * Tr * Dp
             + s_qmpBt2 * Tr * Tr
             + s_qmpBp2 * Dp * Dp
             + s_qmpB12 * Dp * Tr * Tr
             + s_qmpB21 * Dp * Dp * Tr
             + s_qmpBp3 * Dp * Dp * Dp;

    pressure = Pr / 100.0f;   // Pa → hPa
    tempOut  = Tr / 256.0f;   // 256*°C → °C
    return true;
}


// ── BME688 (M5Stack ENV Pro) ─────────────────────────────────────────────────
// Temperature, humidity and pressure in forced mode, gas heater off (it would
// warm the sensor and bias the temperature). Register map and float
// compensation from the Bosch BME68x datasheet / BME68x-Sensor-API.
static constexpr uint8_t BME_REG_CHIP_ID    = 0xD0;  // reads 0x61 (BME680/BME688)
static constexpr uint8_t BME_CHIP_ID        = 0x61;
static constexpr uint8_t BME_REG_RESET      = 0xE0;  // write 0xB6
static constexpr uint8_t BME_REG_CTRL_GAS_0 = 0x70;  // bit 3 heat_off
static constexpr uint8_t BME_REG_CTRL_GAS_1 = 0x71;  // run_gas / nb_conv
static constexpr uint8_t BME_REG_CTRL_HUM   = 0x72;  // osrs_h<2:0>
static constexpr uint8_t BME_REG_CTRL_MEAS  = 0x74;  // osrs_t<7:5> osrs_p<4:2> mode<1:0>
static constexpr uint8_t BME_REG_CONFIG     = 0x75;  // filter<4:2>
static constexpr uint8_t BME_REG_STATUS     = 0x1D;  // field 0: bit 7 new_data, bit 5 measuring
static constexpr uint8_t BME_REG_DATA       = 0x1F;  // press(3) temp(3) hum(2)

struct BmeCal {
    uint16_t t1; int16_t t2; int8_t t3;
    uint16_t p1; int16_t p2; int8_t p3; int16_t p4; int16_t p5;
    int8_t p6; int8_t p7; int16_t p8; int16_t p9; uint8_t p10;
    uint16_t h1; uint16_t h2; int8_t h3; int8_t h4; int8_t h5; uint8_t h6; int8_t h7;
};
static BmeCal s_bmeCal = {};
static bool s_bmeCalOk = false;
// Gas heater calibration (BME688 / "high" variant only; a BME680 has a
// different gas formula and is read without gas).
static bool    s_bmeGasOk     = false;
static uint8_t s_bmeGh1 = 0, s_bmeGh3 = 0;  // gh1, gh3 are int8 in the API
static int16_t s_bmeGh2 = 0;
static uint8_t s_bmeHeatRange = 0;
static int8_t  s_bmeHeatVal   = 0;
static float   s_gasOhm       = NAN;   // last good gas resistance
static uint32_t s_gasMs       = 0;     // millis() of that reading (0 = none)
static uint32_t s_gasTryMs    = 0;     // last gas attempt, good or bad
static char     s_gasState[48] = "waiting for first reading";  // shown on /status
static uint8_t  s_gasReg2D    = 0;     // last raw 0x2D (gas LSBs + valid/stable flags)
static constexpr uint32_t GAS_RETRY_MS = 10000;     // after a failed attempt
static constexpr uint32_t GAS_INTERVAL_MS = 60000;  // heater self-heating stays negligible
static constexpr float    GAS_HEATER_C    = 320.0f; // Bosch's usual target
static constexpr uint16_t GAS_HEAT_MS     = 150;

static bool bmeRead(uint8_t addr, uint8_t reg, uint8_t* buf, size_t len) {
    return M5.Ex_I2C.readRegister(addr, reg, buf, len, I2C_FREQ);
}

static bool bmeWrite(uint8_t addr, uint8_t reg, uint8_t val) {
    return M5.Ex_I2C.writeRegister8(addr, reg, val, I2C_FREQ);
}

static bool bmeInit(uint8_t addr) {
    uint8_t id = 0;
    if (!bmeRead(addr, BME_REG_CHIP_ID, &id, 1) || id != BME_CHIP_ID) {
        Serial.printf("[ENV] 0x%02X: chip ID 0x%02X, not a BME688 (expected 0x61)\n", addr, id);
        return false;
    }
    bmeWrite(addr, BME_REG_RESET, 0xB6);
    delay(10);

    // Calibration: 23 bytes at 0x8A, 14 bytes at 0xE1 (BME68x API coeff1/coeff2).
    uint8_t c1[23], c2[14];
    if (!bmeRead(addr, 0x8A, c1, sizeof(c1)) || !bmeRead(addr, 0xE1, c2, sizeof(c2))) {
        Serial.printf("[ENV] BME688 @ 0x%02X: calibration read failed\n", addr);
        return false;
    }
    BmeCal& k = s_bmeCal;
    k.t2  = (int16_t)(((uint16_t)c1[1] << 8) | c1[0]);
    k.t3  = (int8_t)c1[2];
    k.p1  = (uint16_t)(((uint16_t)c1[5] << 8) | c1[4]);
    k.p2  = (int16_t)(((uint16_t)c1[7] << 8) | c1[6]);
    k.p3  = (int8_t)c1[8];
    k.p4  = (int16_t)(((uint16_t)c1[11] << 8) | c1[10]);
    k.p5  = (int16_t)(((uint16_t)c1[13] << 8) | c1[12]);
    k.p7  = (int8_t)c1[14];
    k.p6  = (int8_t)c1[15];
    k.p8  = (int16_t)(((uint16_t)c1[19] << 8) | c1[18]);
    k.p9  = (int16_t)(((uint16_t)c1[21] << 8) | c1[20]);
    k.p10 = c1[22];
    // 0xE1 h2 MSB, 0xE2 h2 LSB<7:4> / h1 LSB<3:0>, 0xE3 h1 MSB, 0xE4..0xE8 h3..h7,
    // 0xE9/0xEA t1.
    k.h2  = (uint16_t)(((uint16_t)c2[0] << 4) | (c2[1] >> 4));
    k.h1  = (uint16_t)(((uint16_t)c2[2] << 4) | (c2[1] & 0x0F));
    k.h3  = (int8_t)c2[3];
    k.h4  = (int8_t)c2[4];
    k.h5  = (int8_t)c2[5];
    k.h6  = c2[6];
    k.h7  = (int8_t)c2[7];
    k.t1  = (uint16_t)(((uint16_t)c2[9] << 8) | c2[8]);
    // Gas heater: gh2 0xEC:0xEB, gh1 0xED, gh3 0xEE; res_heat_val 0x00,
    // res_heat_range 0x02<5:4>; variant 0xF0 (0x01 = BME688).
    s_bmeGh2 = (int16_t)(((uint16_t)c2[11] << 8) | c2[10]);
    s_bmeGh1 = c2[12];
    s_bmeGh3 = c2[13];
    uint8_t heatVal = 0, heatRange = 0, variant = 0;
    s_bmeGasOk = bmeRead(addr, 0x00, &heatVal, 1) && bmeRead(addr, 0x02, &heatRange, 1) &&
                 bmeRead(addr, 0xF0, &variant, 1) && variant == 0x01;
    s_bmeHeatVal = (int8_t)heatVal;
    s_bmeHeatRange = (heatRange & 0x30) >> 4;
    if (!s_bmeGasOk) {
        Serial.printf("[ENV] 0x%02X: variant 0x%02X, gas reading disabled (BME688 only)\n", addr, variant);
        snprintf(s_gasState, sizeof(s_gasState), "off: variant 0x%02X (not a BME688)", variant);
    }
    if (k.t1 == 0 || k.p1 == 0) {
        Serial.printf("[ENV] BME688 @ 0x%02X: calibration looks empty\n", addr);
        return false;
    }

    // Gas off, humidity x2, IIR filter 3; T x2 / P x4 are set on each trigger.
    bmeWrite(addr, BME_REG_CTRL_GAS_1, 0x00);
    bmeWrite(addr, BME_REG_CTRL_GAS_0, 0x08);
    bmeWrite(addr, BME_REG_CTRL_HUM, 0x02);
    bmeWrite(addr, BME_REG_CONFIG, 0x02 << 2);
    s_bmeCalOk = true;
    return true;
}

// Heater resistance code for a target temperature (BME68x API calc_res_heat, float).
static uint8_t bmeHeaterCode(float targetC, float ambientC) {
    if (targetC > 400.0f) targetC = 400.0f;
    const float v1 = ((float)(int8_t)s_bmeGh1 / 16.0f) + 49.0f;
    const float v2 = (((float)s_bmeGh2 / 32768.0f) * 0.0005f) + 0.00235f;
    const float v3 = (float)(int8_t)s_bmeGh3 / 1024.0f;
    const float v4 = v1 * (1.0f + v2 * targetC);
    const float v5 = v4 + v3 * ambientC;
    const float r = 3.4f * ((v5 * (4.0f / (4.0f + (float)s_bmeHeatRange)) *
                             (1.0f / (1.0f + (float)s_bmeHeatVal * 0.002f))) - 25.0f);
    if (r <= 0.0f) return 0;
    if (r >= 255.0f) return 255;
    return (uint8_t)r;
}

// gas_wait code: 6-bit value times a 1/4/16/64 multiplier (BME68x API calc_gas_wait).
static uint8_t bmeGasWaitCode(uint16_t ms) {
    if (ms >= 0xFC0) return 0xFF;
    uint8_t factor = 0;
    while (ms > 0x3F) { ms /= 4; ++factor; }
    return (uint8_t)(ms + factor * 64);
}

// withGas: also run the heater and fill gasOhm (NAN if the result is not valid).
static bool bmeMeasure(uint8_t addr, float& temp, float& hum, float& press,
                       bool withGas, float& gasOhm) {
    gasOhm = NAN;
    if (!s_bmeCalOk) return false;
    // Re-send humidity/filter settings each time: a unit re-plugged at runtime
    // powers up with humidity sampling off.
    bmeWrite(addr, BME_REG_CTRL_HUM, 0x02);
    bmeWrite(addr, BME_REG_CONFIG, 0x02 << 2);
    if (withGas) {
        const float ambient = isnan(s_cacheT) ? 25.0f : s_cacheT;
        bmeWrite(addr, 0x5A, bmeHeaterCode(GAS_HEATER_C, ambient));  // res_heat_0
        bmeWrite(addr, 0x64, bmeGasWaitCode(GAS_HEAT_MS));            // gas_wait_0
        bmeWrite(addr, BME_REG_CTRL_GAS_0, 0x00);                     // heater on
        bmeWrite(addr, BME_REG_CTRL_GAS_1, 0x20);                     // run_gas (BME688), profile 0
    } else {
        bmeWrite(addr, BME_REG_CTRL_GAS_1, 0x00);
        bmeWrite(addr, BME_REG_CTRL_GAS_0, 0x08);
    }
    // osrs_t = x2 (010), osrs_p = x4 (011), mode = forced (01)
    if (!bmeWrite(addr, BME_REG_CTRL_MEAS, (0x02 << 5) | (0x03 << 2) | 0x01)) {
        snprintf(s_lastError, sizeof(s_lastError), "BME688 trigger failed");
        return false;
    }
    // About 20 ms at these settings; poll new_data for up to 200 ms.
    // Wait the nominal time first (Bosch API: TPH duration + heater time), then
    // poll until new_data is set AND measuring/gas_measuring (0x60) are clear,
    // so a stale new_data flag cannot end the wait before the gas step.
    delay(20 + (withGas ? GAS_HEAT_MS : 0));
    uint8_t st = 0;
    const uint32_t t0 = millis();
    while (true) {
        if (!bmeRead(addr, BME_REG_STATUS, &st, 1)) st = 0;
        if ((st & 0x80) && !(st & 0x60)) break;
        if (millis() - t0 >= (withGas ? 500u : 200u)) break;
        delay(10);
    }
    if (!(st & 0x80) || (st & 0x60)) {
        snprintf(s_lastError, sizeof(s_lastError), "BME688 no new data");
        if (withGas) {
            snprintf(s_gasState, sizeof(s_gasState), "no new data (status 0x%02X)", st);
            bmeWrite(addr, BME_REG_CTRL_GAS_1, 0x00);
            bmeWrite(addr, BME_REG_CTRL_GAS_0, 0x08);
        }
        return false;
    }
    uint8_t d[8];
    if (!bmeRead(addr, BME_REG_DATA, d, sizeof(d))) {
        snprintf(s_lastError, sizeof(s_lastError), "BME688 read failed");
        return false;
    }
    const uint32_t adcP = ((uint32_t)d[0] << 12) | ((uint32_t)d[1] << 4) | (d[2] >> 4);
    const uint32_t adcT = ((uint32_t)d[3] << 12) | ((uint32_t)d[4] << 4) | (d[5] >> 4);
    const uint16_t adcH = (uint16_t)(((uint16_t)d[6] << 8) | d[7]);
    const BmeCal& k = s_bmeCal;

    // Temperature
    float v1 = ((float)adcT / 16384.0f - (float)k.t1 / 1024.0f) * (float)k.t2;
    float v2 = (float)adcT / 131072.0f - (float)k.t1 / 8192.0f;
    v2 = v2 * v2 * ((float)k.t3 * 16.0f);
    const float tFine = v1 + v2;
    temp = tFine / 5120.0f;

    // Pressure (Pa)
    v1 = tFine / 2.0f - 64000.0f;
    v2 = v1 * v1 * ((float)k.p6 / 131072.0f);
    v2 = v2 + v1 * (float)k.p5 * 2.0f;
    v2 = v2 / 4.0f + (float)k.p4 * 65536.0f;
    v1 = (((float)k.p3 * v1 * v1) / 16384.0f + (float)k.p2 * v1) / 524288.0f;
    v1 = (1.0f + v1 / 32768.0f) * (float)k.p1;
    float p = 1048576.0f - (float)adcP;
    if (v1 != 0.0f) {
        p = ((p - v2 / 4096.0f) * 6250.0f) / v1;
        const float a = (float)k.p9 * p * p / 2147483648.0f;
        const float b = p * ((float)k.p8 / 32768.0f);
        const float c = (p / 256.0f) * (p / 256.0f) * (p / 256.0f) * ((float)k.p10 / 131072.0f);
        p = p + (a + b + c + (float)k.p7 * 128.0f) / 16.0f;
    } else {
        p = NAN;
    }
    press = p / 100.0f;  // Pa → hPa

    // Humidity (%)
    const float tc = temp;
    v1 = (float)adcH - ((float)k.h1 * 16.0f + ((float)k.h3 / 2.0f) * tc);
    v2 = v1 * (((float)k.h2 / 262144.0f) *
               (1.0f + ((float)k.h4 / 16384.0f) * tc + ((float)k.h5 / 1048576.0f) * tc * tc));
    const float v3 = (float)k.h6 / 16384.0f;
    const float v4 = (float)k.h7 / 2097152.0f;
    float h = v2 + (v3 + v4 * tc) * v2 * v2;
    if (h > 100.0f) h = 100.0f;
    if (h < 0.0f) h = 0.0f;
    hum = h;

    if (withGas) {
        // Field 0 gas_r for the BME688: 0x2C (MSB), 0x2D (2 LSBs<7:6>,
        // gas_valid<5>, heat_stab<4>, gas_range<3:0>).
        // A value with gas_valid but no heat_stab is still reported (the
        // heater did not quite reach 320 °C), flagged in the state string.
        uint8_t g[2] = { 0, 0 };
        if (!bmeRead(addr, 0x2C, g, 2)) {
            snprintf(s_gasState, sizeof(s_gasState), "gas register read failed");
        } else if (!(g[1] & 0x20)) {
            snprintf(s_gasState, sizeof(s_gasState), "not valid (0x2D=0x%02X)", g[1]);
        } else {
            const uint16_t adcG = (uint16_t)(((uint16_t)g[0] << 2) | (g[1] >> 6));
            const uint8_t range = g[1] & 0x0F;
            const float var1 = (float)(262144u >> range);
            const float var2 = 4096.0f + ((float)adcG - 512.0f) * 3.0f;
            gasOhm = 1000000.0f * var1 / var2;
            if (g[1] & 0x10) snprintf(s_gasState, sizeof(s_gasState), "ok");
            else snprintf(s_gasState, sizeof(s_gasState), "ok, heater not stable (0x2D=0x%02X)", g[1]);
        }
        s_gasReg2D = g[1];
        // Heater off again for the plain readings.
        bmeWrite(addr, BME_REG_CTRL_GAS_1, 0x00);
        bmeWrite(addr, BME_REG_CTRL_GAS_0, 0x08);
    }
    return true;
}

// ── QMP6988 initialisation ────────────────────────────────────────────────────
static bool qmpInit(uint8_t addr) {
    // Verify chip ID (should be 0x5C)
    uint8_t id = qmpReadReg(addr, QMP_REG_CHIP_ID);
    if (id != 0x5C) {
        // 2026/7/29：读回 0x00 说明寄存器读取协议不对，继续用会在
        // 读气压时卡死整台设备（实测 /env 请求打不通）。宁可不要这颗，
        // 也不能让它拖垮温湿度和整个 HTTP 服务。
        Serial.printf("[ENV] QMP6988 @ 0x%02X: chip ID 0x%02X (expected 0x5C) — 放弃这颗\n", addr, id);
        return false;
    }

    // Soft-reset
    qmpWriteReg(addr, QMP_REG_RESET, 0xE6);
    delay(20);

    // Standby mode while loading calibration
    qmpWriteReg(addr, QMP_REG_CTRL_MEAS, 0x00);

    return qmpLoadCalibration(addr);
}

// ── Public API ────────────────────────────────────────────────────────────────
// 在当前 Wire 配置下扫描一遍两颗传感器。返回是否找到任何一颗。
static bool scanCurrentBus();

bool initEnvService() {
    // 传感器可能挂在两条总线之一：
    //   a) 内部总线 (SDA=12 SCL=11) —— M5StackChan.begin() 已经初始化好
    //   b) 外部 Port A (G1/G2) —— Grove 红口或底部排针引出
    // 先扫内部，找不到就切到 Port A 再扫一遍。这样不管接哪边都能用。
    Serial.println("[ENV] Scanning Grove ports A/B/C for environment sensors...");

    // 只扫 Port A (G1/G2)，用第二个 I2C 外设 Wire1。
    //
    // 为什么不扫内部总线（SDA=12 SCL=11）：M5Unified 用自己的驱动
    // (M5.In_I2C) 占着那条总线，Arduino 的 Wire 对象从未被 begin 过——
    // 直接调用 Wire.beginTransmission() 会死等，把整个启动卡住。
    // 2026/7/29 实测两次烧录都停在扫描那一行不动。
    // 传感器接在排针/Grove红口上，本来就是 Port A，没必要碰内部总线。
    // 100kHz 不是 400kHz：实测穷举扫描在 100kHz 下能稳定看到 0x44/0x70，
    // 400kHz 下检测不到——Grove 排线偏长，上拉电阻扛不住高速。
    // 用 M5Unified 自己的外部 I2C（Port A）。
    // 不能用 Arduino 的 Wire/Wire1：Wire 被 M5Unified 内部总线占着，
    // Wire1 跟摄像头的 SCCB 抢同一个 I2C 外设（实测报
    // "i2c driver install error" 后卡死）。Ex_I2C 是库自己管的，不打架。
    // Try port A (red) first, then B (black, G9/G8) and C (blue, G17/G18).
    for (int p = 0; p < GROVE_PORT_COUNT && s_envPort == GROVE_NONE; ++p) {
        if (!selectGrovePort((GrovePort)p)) continue;
        delay(10);
        if (scanCurrentBus()) {
            s_envPort = (GrovePort)p;
            markGrovePortI2C(s_envPort);
        }
    }
    if (s_envPort != GROVE_NONE) {
        s_usingPortA = (s_envPort == GROVE_A);
        Serial.printf("[ENV] Sensors on Grove port %s.\n", grovePortName(s_envPort));
    } else {
        Serial.println("[ENV] No environment sensors detected on Grove ports A/B/C.");
        return false;
    }

    Serial.printf("[ENV] Ready — SHT31:%s QMP6988:%s BME688:%s (bus: %s)\n",
                  s_sht31Found ? "yes" : "no",
                  s_qmpFound ? "yes" : "no",
                  s_bmeFound ? "yes" : "no",
                  s_usingPortA ? "PortA" : "internal");
    return true;
}

// Look again for an ENV unit plugged in after boot (called from loop()).
bool rescanEnvService() {
    if (s_envPort != GROVE_NONE) return true;
    for (int p = 0; p < GROVE_PORT_COUNT && s_envPort == GROVE_NONE; ++p) {
        if (isGrovePortGpio((GrovePort)p)) continue;  // AM2302 lives there
        if (!selectGrovePort((GrovePort)p)) continue;
        if (scanCurrentBus()) {
            s_envPort = (GrovePort)p;
            s_usingPortA = (s_envPort == GROVE_A);
            markGrovePortI2C(s_envPort);
            Serial.printf("[ENV] Sensors plugged in on Grove port %s\n", grovePortName(s_envPort));
        }
    }
    return s_envPort != GROVE_NONE;
}

static bool scanCurrentBus() {
    s_sht31Found = false;
    s_qmpFound   = false;
    s_sht31Addr  = 0;
    s_qmpAddr    = 0;

    const uint8_t sht31Candidates[] = { SHT31_ADDR_PRIMARY, SHT31_ADDR_ALTERNATE };
    for (uint8_t candidate : sht31Candidates) {
        if (i2cProbe(candidate)) {
            s_sht31Addr  = candidate;
            s_sht31Found = true;
            sht31SoftReset(candidate);
            Serial.printf("[ENV] SHT31 found @ 0x%02X\n", candidate);
            break;
        }
    }

    const uint8_t qmpCandidates[] = { QMP_ADDR_PRIMARY, QMP_ADDR_ALTERNATE };
    for (uint8_t candidate : qmpCandidates) {
        if (i2cProbe(candidate)) {
            s_qmpAddr  = candidate;
            s_qmpFound = true;
            if (!qmpInit(candidate)) {
                Serial.printf("[ENV] QMP6988 @ 0x%02X: calibration failed, ignoring\n", candidate);
                s_qmpFound = false;
                s_qmpAddr  = 0;
            } else {
                Serial.printf("[ENV] QMP6988 found @ 0x%02X\n", candidate);
            }
            break;
        }
    }

    // ENV Pro (BME688). Only looked for when no ENV III answered on this port.
    s_bmeFound = false;
    s_bmeAddr  = 0;
    if (!s_sht31Found && !s_qmpFound) {
        const uint8_t bmeCandidates[] = { BME_ADDR_PRIMARY, BME_ADDR_ALTERNATE };
        for (uint8_t candidate : bmeCandidates) {
            if (i2cProbe(candidate) && bmeInit(candidate)) {
                s_bmeAddr  = candidate;
                s_bmeFound = true;
                Serial.printf("[ENV] BME688 (ENV Pro) found @ 0x%02X\n", candidate);
                break;
            }
        }
    }

    return s_sht31Found || s_qmpFound || s_bmeFound;
}

bool isEnvAvailable() {
    return s_sht31Found || s_qmpFound || s_bmeFound;
}

const char* envGasState() {
    if (!s_bmeFound) return "no ENV Pro";
    return s_gasState;
}

bool envGasResistance(float& ohms, uint32_t& ageMs) {
    if (!s_bmeFound || s_gasMs == 0) return false;
    ohms = s_gasOhm;
    ageMs = millis() - s_gasMs;
    return true;
}

const char* envModelName() {
    if (s_bmeFound) return "ENV Pro";
    if (s_sht31Found || s_qmpFound) return "ENV III";
    return "none";
}


bool readEnv(float& temperature, float& humidity, float& pressure) {
    if (!s_sht31Found && !s_qmpFound && !s_bmeFound) return false;
    // Camera XCLK shares G2 with port A: no Grove I2C during a camera session.
    if (isCameraSessionActive()) return false;
    if (!selectGrovePort(s_envPort)) return false;

    temperature = NAN;
    humidity    = NAN;
    pressure    = NAN;

    if (s_sht31Found) {
        float t = NAN, h = NAN;
        // 注意：不要在这里重建总线。Wire1.end() 在 HTTP 处理线程里会
        // 把整个 server 卡死（2026/7/29 实测：ping 通但所有请求超时）。
        // 正确做法是在 setup() 里让 initEnvService() 最后跑，见 main.cpp。
        bool ok = sht31Read(s_sht31Addr, t, h);
        if (ok) {
            temperature = t;
            humidity    = h;
        } else {
            Serial.println("[ENV] SHT31 read failed");
        }
    }

    if (s_qmpFound) {
        float p = NAN, tQmp = NAN;
        if (qmpRead(s_qmpAddr, p, tQmp)) {
            pressure = p;
            // Use QMP temperature only when SHT31 is absent
            if (!s_sht31Found) temperature = tQmp;
        } else {
            Serial.println("[ENV] QMP6988 read failed");
        }
    }

    if (s_bmeFound) {
        float t = NAN, h = NAN, p = NAN, g = NAN;
        const uint32_t now = millis();
        // Once a minute; every 10 s until the first good value.
        const uint32_t gasEvery = s_gasMs ? GAS_INTERVAL_MS : GAS_RETRY_MS;
        const bool withGas = s_bmeGasOk && (s_gasTryMs == 0 || now - s_gasTryMs >= gasEvery);
        if (withGas) s_gasTryMs = now ? now : 1;
        if (bmeMeasure(s_bmeAddr, t, h, p, withGas, g)) {
            temperature = t;
            humidity    = h;
            pressure    = p;
            if (!isnan(g)) {
                s_gasOhm = g;
                s_gasMs = millis();
                if (s_gasMs == 0) s_gasMs = 1;
            }
            if (withGas) Serial.printf("[ENV] BME688 gas: %s\n", s_gasState);
        } else {
            Serial.println("[ENV] BME688 read failed");
        }
    }

    // Succeed as long as we got at least something
    const bool ok = !isnan(temperature) || !isnan(humidity) || !isnan(pressure);
    if (ok) {
        s_cacheT = temperature;
        s_cacheH = humidity;
        s_cacheP = pressure;
        s_cacheMs = millis();
    }
    return ok;
}

bool envLastReading(float& temperature, float& humidity, float& pressure, uint32_t& ageMs) {
    if (s_cacheMs == 0) return false;
    temperature = s_cacheT;
    humidity = s_cacheH;
    pressure = s_cacheP;
    ageMs = millis() - s_cacheMs;
    return true;
}

const char* envPortName() { return grovePortName(s_envPort); }

// 最后一次读取失败的原因（诊断用；串口在启动后不可靠）
const char* envLastError() { return s_lastError; }


// 诊断导出：校准字节hex + 最近一次原始ADC。电脑端对着数据手册逐项验算用。
String envDebugJson() {
    String s = "{\"cal\":\"";
    char buf[4];
    for (int i = 0; i < 25; i++) { snprintf(buf, sizeof(buf), "%02X", s_dbgCal[i]); s += buf; }
    s += "\",\"rawP\":" + String(s_dbgRawP) + ",\"rawT\":" + String(s_dbgRawT) + "}";
    return s;
}
