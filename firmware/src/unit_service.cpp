#include "unit_service.h"
#include <M5Unified.h>
#include <string.h>
#include "idle_face.h"
#include "grove_bus.h"
#include "grove_i2c.h"
#include "camera_service.h"
#include "env_service.h"
#include "mic_service.h"
#include "playback_service.h"
#include "pcm_stream_service.h"
#include "face_service.h"
#include "led_service.h"
#include <M5UnitUnified.h>
#include <M5UnitUnifiedNFC.h>

#define UNIT_I2C_FREQ (groveI2cFreq())  // 100 kHz on A, 50 kHz on B/C

// Gestures and cards used to pop up on the LCD ("Gesto" / "Tarjeta"). Now
// they only go to the status page (/status) and /units/events; set
// STACKCHAN_UNIT_OVERLAY to 1 in config.h to see them on screen again.
#include "config_loader.h"
#ifndef STACKCHAN_UNIT_OVERLAY
#define STACKCHAN_UNIT_OVERLAY 0
#endif
static void unitOverlay(const char* title, const char* body, uint32_t ms) {
#if STACKCHAN_UNIT_OVERLAY
    showTextOverlay(title, body, ms);
#else
    (void)title; (void)body; (void)ms;
#endif
}

// Drop a trailing partial UTF-8 character (text cut to fit a buffer).
static void trimUtf8(char* out) {
    const size_t len = strlen(out);
    size_t cut = len;
    while (cut > 0 && ((uint8_t)out[cut - 1] & 0xC0) == 0x80) --cut;  // continuation bytes
    if (cut > 0 && ((uint8_t)out[cut - 1] & 0x80)) {
        const uint8_t lead = (uint8_t)out[cut - 1];
        const size_t need = (lead & 0xE0) == 0xC0 ? 2 : (lead & 0xF0) == 0xE0 ? 3 : (lead & 0xF8) == 0xF0 ? 4 : 1;
        if (len - (cut - 1) < need) out[cut - 1] = '\0';
    }
}

// Printable, whole UTF-8 text on one line (screen and JSON).
static void cleanCardText(char* out) {
    trimUtf8(out);
    for (char* c = out; *c; ++c) {
        if ((uint8_t)*c < 0x20 || *c == 0x7F) *c = ' ';
    }
}

// Cards (NFC / RFID) pop up on the LCD in the retro look of the boot banner
// and stay there while the card is on the reader (23-dic): at least
// STACKCHAN_CARD_OVERLAY_MS, then STACKCHAN_CARD_LINGER_MS after the last
// poll that still saw it. Gestures stay off. Set STACKCHAN_CARD_OVERLAY to 0
// in config.h to hide cards too.
#ifndef STACKCHAN_CARD_OVERLAY
#define STACKCHAN_CARD_OVERLAY 1
#endif
#ifndef STACKCHAN_CARD_OVERLAY_MS
#define STACKCHAN_CARD_OVERLAY_MS 1000
#endif
#ifndef STACKCHAN_CARD_LINGER_MS
#define STACKCHAN_CARD_LINGER_MS 1000  // covers 2 missed polls (300 ms each)
#endif
#if STACKCHAN_CARD_OVERLAY || STACKCHAN_UNIT_OVERLAY
static uint32_t s_cardOverlayId = 0;
static char s_cardBody[192] = "";  // to show it again if it was cut short
#endif
static void cardOverlay(const char* body) {
#if STACKCHAN_CARD_OVERLAY || STACKCHAN_UNIT_OVERLAY
    snprintf(s_cardBody, sizeof(s_cardBody), "%s", body ? body : "");
    s_cardOverlayId = showRetroOverlay("Tarjeta", s_cardBody, STACKCHAN_CARD_OVERLAY_MS);
#else
    (void)body;
#endif
}
// Content read on a later poll: show the fuller text at once.
static void cardOverlayUpdate(const char* body) {
#if STACKCHAN_CARD_OVERLAY || STACKCHAN_UNIT_OVERLAY
    snprintf(s_cardBody, sizeof(s_cardBody), "%s", body ? body : "");
    if (extendOverlay(s_cardOverlayId, STACKCHAN_CARD_LINGER_MS) || !isFaceOverlayActive()) {
        s_cardOverlayId = showRetroOverlay("Tarjeta", s_cardBody, STACKCHAN_CARD_OVERLAY_MS);
    }
#else
    (void)body;
#endif
}
// Screen text for a card (1-ene): its ID, then the chip type and the
// content when known (each on its own line).
// The content is cut to ~4 screen lines (6 fit under the title).
static constexpr int CARD_CONTENT_SCREEN_BYTES = 88;
static void cardBody(char* out, size_t outLen, const char* uid, const char* type, const char* content) {
    snprintf(out, outLen, "ID %s%s%s%s%.*s", uid, (type && *type) ? "\n" : "", type ? type : "",
             (content && *content) ? "\n" : "", CARD_CONTENT_SCREEN_BYTES, content ? content : "");
    trimUtf8(out);
}
// Same card seen again: keep its overlay up (not if something replaced it).
static void cardStillThere() {
#if STACKCHAN_CARD_OVERLAY || STACKCHAN_UNIT_OVERLAY
    if (extendOverlay(s_cardOverlayId, STACKCHAN_CARD_LINGER_MS)) return;
    // It ended early (audio skipped the polls, a slow poll, the display was
    // busy): show it again, but never over another overlay or preview.
    if (s_cardBody[0] && !isFaceOverlayActive()) {
        s_cardOverlayId = showRetroOverlay("Tarjeta", s_cardBody, STACKCHAN_CARD_LINGER_MS);
    }
#endif
}

// ── Event inbox ─────────────────────────────────────────────────────────────
static constexpr size_t EVENT_CAPACITY = 16;
static UnitEvent s_events[EVENT_CAPACITY];
static size_t s_eventHead = 0;   // next slot to write
static size_t s_eventCount = 0;
static uint32_t s_nextSeq = 1;

static void pushEvent(const char* type, const char* value, const char* text = "") {
    UnitEvent& e = s_events[s_eventHead];
    e.seq = s_nextSeq++;
    e.ms = millis();
    e.type = type;
    strncpy(e.value, value, sizeof(e.value) - 1);
    e.value[sizeof(e.value) - 1] = '\0';
    strncpy(e.text, text, sizeof(e.text) - 1);
    e.text[sizeof(e.text) - 1] = '\0';
    cleanCardText(e.text);  // a cut may split an accented letter
    s_eventHead = (s_eventHead + 1) % EVENT_CAPACITY;
    if (s_eventCount < EVENT_CAPACITY) ++s_eventCount;
    Serial.printf("[UNIT] %s: %s\n", type, value);
    startLedEventFlash();  // card or gesture: short blue glow
    // Wakes the robot (and shows "thinking" briefly), except from deep sleep,
    // which only voice or touch end.
    if (!isDeepSleep()) noteActivity(1500);
}

size_t getUnitEvents(uint32_t since, UnitEvent* out, size_t maxEvents) {
    size_t n = 0;
    const size_t start = (s_eventHead + EVENT_CAPACITY - s_eventCount) % EVENT_CAPACITY;
    for (size_t i = 0; i < s_eventCount && n < maxEvents; ++i) {
        const UnitEvent& e = s_events[(start + i) % EVENT_CAPACITY];
        if (e.seq > since) out[n++] = e;
    }
    return n;
}

uint32_t getLastUnitEventSeq() {
    return s_nextSeq - 1;
}

// The card's content arrived on a later poll: fill it into its event.
static void setLastCardEventText(const char* uid, const char* text) {
    if (s_eventCount == 0) return;
    UnitEvent& e = s_events[(s_eventHead + EVENT_CAPACITY - 1) % EVENT_CAPACITY];
    if (strcmp(e.type, "card") != 0 || strcmp(e.value, uid) != 0) return;
    strncpy(e.text, text, sizeof(e.text) - 1);
    e.text[sizeof(e.text) - 1] = '\0';
    cleanCardText(e.text);
    Serial.printf("[UNIT] card %s content: %s\n", uid, text);
}

static bool probe(uint8_t addr) {
    // M5's start() only queues the address; the ACK/NACK is reported by
    // stop() (I2C_Class::scanID() is start() && stop()).
    const bool started = GroveI2C.start(addr, false, UNIT_I2C_FREQ);
    const bool acked = GroveI2C.stop();
    return started && acked;
}

static GrovePort s_probePort = GROVE_NONE;  // port being probed (for logs)

// ── Unit Gesture: PAJ7620U2 ─────────────────────────────────────────────────
// Init table from Seeed's Gesture_PAJ7620 library (MIT), via grove.py.
static constexpr uint8_t PAJ_ADDR = 0x73;
static const uint8_t PAJ_INIT[][2] = {
    {0xEF,0x00}, {0x32,0x29}, {0x33,0x01}, {0x34,0x00}, {0x35,0x01}, {0x36,0x00},
    {0x37,0x07}, {0x38,0x17}, {0x39,0x06}, {0x3A,0x12}, {0x3F,0x00}, {0x40,0x02},
    {0x41,0xFF}, {0x42,0x01}, {0x46,0x2D}, {0x47,0x0F}, {0x48,0x3C}, {0x49,0x00},
    {0x4A,0x1E}, {0x4B,0x00}, {0x4C,0x20}, {0x4D,0x00}, {0x4E,0x1A}, {0x4F,0x14},
    {0x50,0x00}, {0x51,0x10}, {0x52,0x00}, {0x5C,0x02}, {0x5D,0x00}, {0x5E,0x10},
    {0x5F,0x3F}, {0x60,0x27}, {0x61,0x28}, {0x62,0x00}, {0x63,0x03}, {0x64,0xF7},
    {0x65,0x03}, {0x66,0xD9}, {0x67,0x03}, {0x68,0x01}, {0x69,0xC8}, {0x6A,0x40},
    {0x6D,0x04}, {0x6E,0x00}, {0x6F,0x00}, {0x70,0x80}, {0x71,0x00}, {0x72,0x00},
    {0x73,0x00}, {0x74,0xF0}, {0x75,0x00}, {0x80,0x42}, {0x81,0x44}, {0x82,0x04},
    {0x83,0x20}, {0x84,0x20}, {0x85,0x00}, {0x86,0x10}, {0x87,0x00}, {0x88,0x05},
    {0x89,0x18}, {0x8A,0x10}, {0x8B,0x01}, {0x8C,0x37}, {0x8D,0x00}, {0x8E,0xF0},
    {0x8F,0x81}, {0x90,0x06}, {0x91,0x06}, {0x92,0x1E}, {0x93,0x0D}, {0x94,0x0A},
    {0x95,0x0A}, {0x96,0x0C}, {0x97,0x05}, {0x98,0x0A}, {0x99,0x41}, {0x9A,0x14},
    {0x9B,0x0A}, {0x9C,0x3F}, {0x9D,0x33}, {0x9E,0xAE}, {0x9F,0xF9}, {0xA0,0x48},
    {0xA1,0x13}, {0xA2,0x10}, {0xA3,0x08}, {0xA4,0x30}, {0xA5,0x19}, {0xA6,0x10},
    {0xA7,0x08}, {0xA8,0x24}, {0xA9,0x04}, {0xAA,0x1E}, {0xAB,0x1E}, {0xCC,0x19},
    {0xCD,0x0B}, {0xCE,0x13}, {0xCF,0x64}, {0xD0,0x21}, {0xD1,0x0F}, {0xD2,0x88},
    {0xE0,0x01}, {0xE1,0x04}, {0xE2,0x41}, {0xE3,0xD6}, {0xE4,0x00}, {0xE5,0x0C},
    {0xE6,0x0A}, {0xE7,0x00}, {0xE8,0x00}, {0xE9,0x00}, {0xEE,0x07}, {0xEF,0x01},
    {0x00,0x1E}, {0x01,0x1E}, {0x02,0x0F}, {0x03,0x10}, {0x04,0x02}, {0x05,0x00},
    {0x06,0xB0}, {0x07,0x04}, {0x08,0x0D}, {0x09,0x0E}, {0x0A,0x9C}, {0x0B,0x04},
    {0x0C,0x05}, {0x0D,0x0F}, {0x0E,0x02}, {0x0F,0x12}, {0x10,0x02}, {0x11,0x02},
    {0x12,0x00}, {0x13,0x01}, {0x14,0x05}, {0x15,0x07}, {0x16,0x05}, {0x17,0x07},
    {0x18,0x01}, {0x19,0x04}, {0x1A,0x05}, {0x1B,0x0C}, {0x1C,0x2A}, {0x1D,0x01},
    {0x1E,0x00}, {0x21,0x00}, {0x22,0x00}, {0x23,0x00}, {0x25,0x01}, {0x26,0x00},
    {0x27,0x39}, {0x28,0x7F}, {0x29,0x08}, {0x30,0x03}, {0x31,0x00}, {0x32,0x1A},
    {0x33,0x1A}, {0x34,0x07}, {0x35,0x07}, {0x36,0x01}, {0x37,0xFF}, {0x38,0x36},
    {0x39,0x07}, {0x3A,0x00}, {0x3E,0xFF}, {0x3F,0x00}, {0x40,0x77}, {0x41,0x40},
    {0x42,0x00}, {0x43,0x30}, {0x44,0xA0}, {0x45,0x5C}, {0x46,0x00}, {0x47,0x00},
    {0x48,0x58}, {0x4A,0x1E}, {0x4B,0x1E}, {0x4C,0x00}, {0x4D,0x00}, {0x4E,0xA0},
    {0x4F,0x80}, {0x50,0x00}, {0x51,0x00}, {0x52,0x00}, {0x53,0x00}, {0x54,0x00},
    {0x57,0x80}, {0x59,0x10}, {0x5A,0x08}, {0x5B,0x94}, {0x5C,0xE8}, {0x5D,0x08},
    {0x5E,0x3D}, {0x5F,0x99}, {0x60,0x45}, {0x61,0x40}, {0x63,0x2D}, {0x64,0x02},
    {0x65,0x96}, {0x66,0x00}, {0x67,0x97}, {0x68,0x01}, {0x69,0xCD}, {0x6A,0x01},
    {0x6B,0xB0}, {0x6C,0x04}, {0x6D,0x2C}, {0x6E,0x01}, {0x6F,0x32}, {0x71,0x00},
    {0x72,0x01}, {0x73,0x35}, {0x74,0x00}, {0x75,0x33}, {0x76,0x31}, {0x77,0x01},
    {0x7C,0x84}, {0x7D,0x03}, {0x7E,0x01},
};
static bool s_gesturePresent = false;
static GrovePort s_gesturePort = GROVE_NONE;
static uint32_t s_lastGesturePollMs = 0;

static bool pajWrite(uint8_t reg, uint8_t val) {
    return GroveI2C.writeRegister8(PAJ_ADDR, reg, val, UNIT_I2C_FREQ);
}

static bool pajRead(uint8_t reg, uint8_t& val) {
    return GroveI2C.readRegister(PAJ_ADDR, reg, &val, 1, UNIT_I2C_FREQ);
}

static bool initGesture() {
    if (!probe(PAJ_ADDR)) {
        // The PAJ7620 may need a first access to wake up; try once more.
        delay(2);
        if (!probe(PAJ_ADDR)) return false;
    }
    pajWrite(0xEF, 0x00);
    pajWrite(0xEF, 0x00);
    uint8_t id0 = 0;
    if (!pajRead(0x00, id0) || id0 != 0x20) {
        // Logged once per port; rescans retry every 10 s.
        static bool logged[GROVE_PORT_COUNT] = { false, false, false };
        if (s_probePort != GROVE_NONE && !logged[s_probePort]) {
            logged[s_probePort] = true;
            Serial.printf("[UNIT] 0x73 on port %s answered but is not a PAJ7620 (id=0x%02X)\n",
                          grovePortName(s_probePort), id0);
        }
        return false;
    }
    for (const auto& rv : PAJ_INIT) {
        if (!pajWrite(rv[0], rv[1])) {
            Serial.println("[UNIT] PAJ7620 init write failed");
            return false;
        }
    }
    pajWrite(0xEF, 0x00);
    uint8_t dummy;
    pajRead(0x43, dummy);  // clear stale flags
    pajRead(0x44, dummy);
    Serial.println("[UNIT] Unit Gesture (PAJ7620U2) ready");
    return true;
}

static void pollGesture() {
    uint8_t f0 = 0, f1 = 0;
    if (!pajRead(0x43, f0)) return;
    pajRead(0x44, f1);
    // Bit order from the PAJ7620 datasheet. Directions are as seen by the
    // sensor; flip them here if the unit is mounted rotated.
    static const char* const NAMES[8] = {
        "right", "left", "up", "down", "forward", "backward", "clockwise", "counterclockwise"
    };
    static const char* const LABELS[8] = {
        "Derecha", "Izquierda", "Arriba", "Abajo", "Acercar", "Alejar", "Giro horario", "Giro antihorario"
    };
    for (int bit = 0; bit < 8; ++bit) {
        if (f0 & (1 << bit)) {
            pushEvent("gesture", NAMES[bit]);
            unitOverlay("Gesto", LABELS[bit], 2000);
            return;  // one gesture per poll
        }
    }
    if (f1 & 0x01) {
        pushEvent("gesture", "wave");
        unitOverlay("Gesto", "Saludo", 2000);
    }
}

// ── Unit RFID2: WS1850S (MFRC522 register set over I2C) ─────────────────────
static constexpr uint8_t RFID_ADDR = 0x28;
enum : uint8_t {
    REG_COMMAND = 0x01, REG_COM_IRQ = 0x04, REG_ERROR = 0x06, REG_FIFO_DATA = 0x09,
    REG_FIFO_LEVEL = 0x0A, REG_CONTROL = 0x0C, REG_BIT_FRAMING = 0x0D, REG_COLL = 0x0E,
    REG_MODE = 0x11, REG_TX_CONTROL = 0x14, REG_TX_ASK = 0x15, REG_T_MODE = 0x2A,
    REG_T_PRESCALER = 0x2B, REG_T_RELOAD_H = 0x2C, REG_T_RELOAD_L = 0x2D, REG_VERSION = 0x37,
};
enum : uint8_t { CMD_IDLE = 0x00, CMD_TRANSCEIVE = 0x0C, CMD_SOFT_RESET = 0x0F };

static bool s_rfidPresent = false;
static GrovePort s_rfidPort = GROVE_NONE;
static uint32_t s_lastRfidPollMs = 0;
static char s_lastUid[24] = "";
static uint8_t s_missedPolls = 0;

static bool rcWrite(uint8_t reg, uint8_t val) {
    return GroveI2C.writeRegister8(RFID_ADDR, reg, val, UNIT_I2C_FREQ);
}

static uint8_t rcRead(uint8_t reg) {
    uint8_t v = 0;
    GroveI2C.readRegister(RFID_ADDR, reg, &v, 1, UNIT_I2C_FREQ);
    return v;
}

static void rcSetBits(uint8_t reg, uint8_t mask) { rcWrite(reg, rcRead(reg) | mask); }
static void rcClearBits(uint8_t reg, uint8_t mask) { rcWrite(reg, rcRead(reg) & ~mask); }

// ISO 14443-3 CRC_A.
static void crcA(const uint8_t* data, size_t len, uint8_t* out) {
    uint16_t crc = 0x6363;
    for (size_t i = 0; i < len; ++i) {
        uint8_t b = data[i] ^ (uint8_t)(crc & 0xFF);
        b ^= (uint8_t)(b << 4);
        crc = (crc >> 8) ^ ((uint16_t)b << 8) ^ ((uint16_t)b << 3) ^ (b >> 4);
    }
    out[0] = crc & 0xFF;
    out[1] = crc >> 8;
}

// Returns number of bytes received, or -1 on error / timeout.
static int rcTransceive(const uint8_t* send, size_t sendLen, uint8_t* back, size_t backMax,
                        uint8_t validBits = 0) {
    rcWrite(REG_COMMAND, CMD_IDLE);
    rcWrite(REG_COM_IRQ, 0x7F);          // clear IRQs
    rcWrite(REG_FIFO_LEVEL, 0x80);       // flush FIFO
    for (size_t i = 0; i < sendLen; ++i) rcWrite(REG_FIFO_DATA, send[i]);
    rcWrite(REG_BIT_FRAMING, validBits);
    rcWrite(REG_COMMAND, CMD_TRANSCEIVE);
    rcSetBits(REG_BIT_FRAMING, 0x80);    // StartSend

    const uint32_t t0 = millis();
    uint8_t irq = 0;
    while (true) {
        irq = rcRead(REG_COM_IRQ);
        if (irq & 0x30) break;           // RxIRq | IdleIRq
        if ((irq & 0x01) || millis() - t0 > 40) {  // TimerIRq or safety timeout
            rcClearBits(REG_BIT_FRAMING, 0x80);
            return -1;
        }
        delay(1);
    }
    rcClearBits(REG_BIT_FRAMING, 0x80);
    if (rcRead(REG_ERROR) & 0x13) return -1;  // BufferOvfl | ParityErr | ProtocolErr
    int n = rcRead(REG_FIFO_LEVEL);
    if (n > (int)backMax) n = backMax;
    for (int i = 0; i < n; ++i) back[i] = rcRead(REG_FIFO_DATA);
    return n;
}

static bool initRfid() {
    if (!probe(RFID_ADDR)) return false;
    // Something else may sit at 0x28; only take it if the version register
    // looks like an MFRC522 / WS1850S (0x00 / 0xFF = no chip).
    const uint8_t version = rcRead(REG_VERSION);
    if (version == 0x00 || version == 0xFF) return false;
    rcWrite(REG_COMMAND, CMD_SOFT_RESET);
    delay(50);
    rcWrite(REG_T_MODE, 0x80);           // timer starts automatically
    rcWrite(REG_T_PRESCALER, 0xA9);      // ~25 ms timeout with the reload below
    rcWrite(REG_T_RELOAD_H, 0x03);
    rcWrite(REG_T_RELOAD_L, 0xE8);
    rcWrite(REG_TX_ASK, 0x40);           // 100% ASK
    rcWrite(REG_MODE, 0x3D);             // CRC preset 0x6363
    rcSetBits(REG_TX_CONTROL, 0x03);     // antenna on
    Serial.printf("[UNIT] Unit RFID2 ready (version 0x%02X)\n", rcRead(REG_VERSION));
    return true;
}

// Reads the first NDEF record of an NFC Forum Type 2 tag (NTAG21x /
// MIFARE Ultralight) as text: a Text record's text or a URI. Empty if none.
static void readNdefText(char* out, size_t outLen) {
    out[0] = '\0';
    uint8_t mem[144];
    size_t memLen = 0;
    for (uint8_t page = 4; memLen + 16 <= sizeof(mem); page += 4) {
        uint8_t cmd[4] = { 0x30, page, 0, 0 };  // READ: 4 pages = 16 bytes
        crcA(cmd, 2, &cmd[2]);
        uint8_t resp[18];
        if (rcTransceive(cmd, 4, resp, sizeof(resp)) < 16) break;
        memcpy(mem + memLen, resp, 16);
        memLen += 16;
        if (memchr(mem, 0xFE, memLen)) break;  // TLV terminator already read
    }

    // Find the NDEF Message TLV (type 0x03).
    size_t i = 0, msgStart = 0, msgLen = 0;
    while (i < memLen) {
        const uint8_t t = mem[i];
        if (t == 0x00) { ++i; continue; }
        if (t == 0xFE || i + 1 >= memLen) return;
        size_t len = mem[i + 1], hdr = 2;
        if (len == 0xFF) {
            if (i + 3 >= memLen) return;
            len = ((size_t)mem[i + 2] << 8) | mem[i + 3];
            hdr = 4;
        }
        if (t == 0x03) { msgStart = i + hdr; msgLen = len; break; }
        i += hdr + len;
    }
    if (msgLen < 3 || msgStart + msgLen > memLen) return;

    // First record.
    const uint8_t* r = mem + msgStart;
    const uint8_t h = r[0];
    const uint8_t tnf = h & 0x07;
    const bool sr = h & 0x10, il = h & 0x08;
    size_t pos = 1;
    const uint8_t typeLen = r[pos++];
    size_t payloadLen;
    if (sr) {
        payloadLen = r[pos++];
    } else {
        if (pos + 4 > msgLen) return;
        payloadLen = ((size_t)r[pos] << 24) | ((size_t)r[pos + 1] << 16) | ((size_t)r[pos + 2] << 8) | r[pos + 3];
        pos += 4;
    }
    const uint8_t idLen = il ? r[pos++] : 0;
    if (pos + typeLen + idLen + payloadLen > msgLen || tnf != 0x01 || typeLen != 1) return;
    const char type = (char)r[pos];
    const uint8_t* payload = r + pos + typeLen + idLen;

    if (type == 'T' && payloadLen >= 1) {
        const size_t langLen = payload[0] & 0x3F;
        if (1 + langLen > payloadLen) return;
        size_t n = payloadLen - 1 - langLen;
        if (n >= outLen) n = outLen - 1;
        memcpy(out, payload + 1 + langLen, n);
        out[n] = '\0';
    } else if (type == 'U' && payloadLen >= 1) {
        static const char* const PREFIX[] = { "", "http://www.", "https://www.", "http://", "https://" };
        const char* prefix = payload[0] < 5 ? PREFIX[payload[0]] : "";
        snprintf(out, outLen, "%s%.*s", prefix, (int)(payloadLen - 1), (const char*)payload + 1);
    }
    // If the text was cut, drop a trailing partial UTF-8 character.
    const size_t len = strlen(out);
    size_t cut = len;
    while (cut > 0 && ((uint8_t)out[cut - 1] & 0xC0) == 0x80) --cut;  // continuation bytes
    if (cut > 0 && ((uint8_t)out[cut - 1] & 0x80)) {
        const uint8_t lead = (uint8_t)out[cut - 1];
        const size_t need = (lead & 0xE0) == 0xC0 ? 2 : (lead & 0xF0) == 0xE0 ? 3 : (lead & 0xF8) == 0xF0 ? 4 : 1;
        if (len - (cut - 1) < need) out[cut - 1] = '\0';
    }
    // Keep only printable text (screen and JSON).
    for (char* c = out; *c; ++c) {
        if ((uint8_t)*c < 0x20 || *c == 0x7F) *c = ' ';
    }
}

// Reads the UID of a card in the field (4 or 7 bytes) as hex, plus its NDEF
// text if it is an NTAG/Ultralight tag. False if no card.
static bool readCard(char* uidOut, size_t uidOutLen, char* textOut, size_t textOutLen) {
    uint8_t buf[10];
    textOut[0] = '\0';
    // WUPA wakes IDLE and HALT cards. A card read on the previous poll is
    // left ACTIVE and ignores the first WUPA (it drops back to IDLE), so
    // only then try a second time; with no card this keeps polls short.
    uint8_t wupa = 0x52;
    rcClearBits(REG_COLL, 0x80);
    if (rcTransceive(&wupa, 1, buf, sizeof(buf), 7) != 2 &&
        (!s_lastUid[0] || rcTransceive(&wupa, 1, buf, sizeof(buf), 7) != 2)) {
        return false;
    }

    uint8_t uid[7];
    size_t uidLen = 0;
    uint8_t sak = 0xFF;
    const uint8_t levels[2] = { 0x93, 0x95 };
    for (int lvl = 0; lvl < 2; ++lvl) {
        uint8_t anticoll[2] = { levels[lvl], 0x20 };
        if (rcTransceive(anticoll, 2, buf, sizeof(buf)) != 5) return false;
        if ((buf[0] ^ buf[1] ^ buf[2] ^ buf[3]) != buf[4]) return false;  // BCC

        // SELECT this level (gives the SAK; needed before reading memory).
        uint8_t sel[9] = { levels[lvl], 0x70, buf[0], buf[1], buf[2], buf[3], buf[4], 0, 0 };
        crcA(sel, 7, &sel[7]);
        uint8_t selResp[3];
        if (rcTransceive(sel, 9, selResp, sizeof(selResp)) != 3) return false;
        sak = selResp[0];

        const bool cascade = (buf[0] == 0x88);
        for (int i = cascade ? 1 : 0; i < 4; ++i) uid[uidLen++] = buf[i];
        if (!cascade) break;
        if (lvl == 1) return false;  // 10-byte UIDs are not supported
    }

    size_t pos = 0;
    for (size_t i = 0; i < uidLen && pos + 3 < uidOutLen; ++i) {
        pos += snprintf(uidOut + pos, uidOutLen - pos, "%s%02X", i ? ":" : "", uid[i]);
    }
    // Same card still on the reader: skip the slow NDEF reads (~9 READs).
    if (sak == 0x00 && strcmp(uidOut, s_lastUid) != 0) {  // NTAG / Ultralight
        readNdefText(textOut, textOutLen);
    }
    return uidLen > 0;
}

static void pollRfid() {
    char uid[24];
    char text[48];
    if (readCard(uid, sizeof(uid), text, sizeof(text))) {
        s_missedPolls = 0;
        if (strcmp(uid, s_lastUid) != 0) {
            strncpy(s_lastUid, uid, sizeof(s_lastUid) - 1);
            s_lastUid[sizeof(s_lastUid) - 1] = '\0';
            pushEvent("card", uid, text);
            char body[192];
            cardBody(body, sizeof(body), uid, "", text);
            cardOverlay(body);
        } else {
            cardStillThere();
        }
    } else if (s_lastUid[0] && ++s_missedPolls >= 3) {
        // Card gone for ~1 s: the same card counts again next time.
        s_lastUid[0] = '\0';
        s_missedPolls = 0;
    }
}

// ── Built-in NFC reader: ST25R3916 in the Stack-chan body ───────────────────
// On the internal I2C bus (M5.In_I2C, G12 SDA / G11 SCL, address 0x50), shared
// with the touch panel, the PY32 IO expander, INA226, IMU and camera SCCB.
// Polled from loop() only (the same task as the other In_I2C users), never
// while the camera is in use. Same events as the Unit RFID2.
static m5::unit::UnitUnified s_nfcUnits;
static m5::unit::UnitNFC s_nfcUnit{};
static m5::nfc::NFCLayerA s_nfcA{ s_nfcUnit };
static bool s_nfcPresent = false;
static char s_nfcLastUid[24] = "";
static uint8_t s_nfcMissedPolls = 0;
static uint32_t s_lastNfcPollMs = 0;
static constexpr uint32_t NFC_SLOW_POLL_MS = 60;
// Log every WUPA/SELECT result for the first polls after boot (debug), then
// only when something answers.
static constexpr uint32_t NFC_DEBUG_POLLS = 20;
static uint32_t s_nfcPollCount = 0;
// Content of the card on the reader (1-ene): read on the first poll and,
// if that read failed, on up to NFC_CONTENT_TRIES polls in all.
static constexpr uint8_t NFC_CONTENT_TRIES = 4;
static uint8_t s_nfcContentTries = 0;
static bool s_nfcContentDone = false;
static char s_nfcCardType[32] = "";

static bool initNfc() {
    if (!s_nfcUnits.add(s_nfcUnit, M5.In_I2C) || !s_nfcUnits.begin()) return false;
    // The library turns the RF field on in begin() (NFC-A mode) and leaves
    // it on; we keep it that way (switching it per poll found no cards).
    return true;
}

// True if the bytes look like text (UTF-8 / ASCII, a few line breaks).
static bool looksLikeText(const uint8_t* p, size_t n) {
    if (!p || n == 0) return false;
    for (size_t i = 0; i < n;) {
        const uint8_t c = p[i];
        if (c < 0x80) {
            if ((c < 0x20 && c != '\n' && c != '\r' && c != '\t') || c == 0x7F) return false;
            ++i;
            continue;
        }
        const size_t need = (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 0;
        if (need == 0 || i + need > n) return false;
        for (size_t k = 1; k < need; ++k) {
            if ((p[i + k] & 0xC0) != 0x80) return false;
        }
        i += need;
    }
    return true;
}

// One NDEF record as short text: Text / URI records as they are; text and
// vCard MIME records (name line); Wi-Fi setup, smart posters, app links
// and other types by name. Empty if nothing to show.
static void ndefRecordText(const m5::nfc::ndef::Record& r, char* out, size_t outLen) {
    using m5::nfc::ndef::TNF;
    out[0] = '\0';
    const std::string type = r.type() ? r.type() : "";
    const uint8_t* p = r.payload();
    const size_t n = r.payloadSize();
    switch (r.tnf()) {
        case TNF::Wellknown:
            if (type == "T" || type == "U") {
                snprintf(out, outLen, "%s", r.payloadAsString().c_str());
            } else if (type == "Sp") {
                snprintf(out, outLen, "Smart poster");
            } else if (looksLikeText(p, n)) {
                snprintf(out, outLen, "%.*s", (int)n, (const char*)p);
            } else {
                snprintf(out, outLen, "Registro %s", type.c_str());
            }
            break;
        case TNF::MIMEMedia:
            if (type == "application/vnd.wfa.wsc") {
                snprintf(out, outLen, "Datos de Wi-Fi");
            } else if ((type == "text/vcard" || type == "text/x-vcard") && p && n) {
                const std::string v((const char*)p, n);
                size_t fn = v.find("\nFN");
                if (fn == std::string::npos && v.compare(0, 2, "FN") == 0) fn = 0; else if (fn != std::string::npos) ++fn;
                const size_t colon = fn == std::string::npos ? std::string::npos : v.find(':', fn);
                if (colon != std::string::npos) {
                    const size_t end = v.find_first_of("\r\n", colon + 1);
                    snprintf(out, outLen, "Contacto: %s", v.substr(colon + 1, end == std::string::npos ? std::string::npos : end - colon - 1).c_str());
                } else {
                    snprintf(out, outLen, "Contacto (vCard)");
                }
            } else if (type.compare(0, 5, "text/") == 0 && looksLikeText(p, n)) {
                snprintf(out, outLen, "%.*s", (int)n, (const char*)p);
            } else {
                snprintf(out, outLen, "%s", type.c_str());
            }
            break;
        case TNF::URI:
            snprintf(out, outLen, "%s", type.c_str());
            break;
        case TNF::External:
            if (type == "android.com:pkg" && looksLikeText(p, n)) {
                snprintf(out, outLen, "App: %.*s", (int)n, (const char*)p);
            } else if (looksLikeText(p, n)) {
                snprintf(out, outLen, "%s: %.*s", type.c_str(), (int)n, (const char*)p);
            } else {
                snprintf(out, outLen, "%s", type.c_str());
            }
            break;
        default:
            break;
    }
    cleanCardText(out);
}

// Content of an NFC card (1-ene). typeOut: chip type once identify() worked.
// Text: the first Text/URI record, else the first record that gives any
// text. Returns false only if reading failed (worth trying again); true
// with empty text if the card has no NDEF content (e.g. MIFARE Classic).
static bool readNfcContent(m5::nfc::a::PICC& picc, char* out, size_t outLen, char* typeOut, size_t typeLen,
                           bool& noNdef) {
    out[0] = '\0';
    noNdef = false;
    // identify() refines the SAK-based type and halts the card; wake and
    // select it again before reading.
    if (!s_nfcA.identify(picc)) return false;
    if (typeOut && typeLen && !typeOut[0]) {
        snprintf(typeOut, typeLen, "%s", picc.typeAsString().c_str());
        cleanCardText(typeOut);
        if (picc.type == m5::nfc::a::Type::Unknown) typeOut[0] = '\0';
    }
    if (!picc.supportsNDEF()) {
        noNdef = true;
        return true;
    }
    if (!s_nfcA.reactivate(picc)) return false;
    bool valid = false;
    if (!s_nfcA.ndefIsValidFormat(valid)) return false;
    if (!valid) {  // blank / not formatted for NDEF
        noNdef = true;
        return true;
    }
    m5::nfc::ndef::TLV msg{};
    if (!s_nfcA.ndefRead(msg)) return false;
    if (!msg.isMessageTLV() || msg.records().empty()) return true;  // empty NDEF
    char tmp[120];
    for (const auto& r : msg.records()) {
        using m5::nfc::ndef::TNF;
        const bool best = r.tnf() == TNF::Wellknown && r.type() &&
                          (strcmp(r.type(), "T") == 0 || strcmp(r.type(), "U") == 0);
        ndefRecordText(r, tmp, sizeof(tmp));
        if (tmp[0] && (best || !out[0])) snprintf(out, outLen, "%s", tmp);
        if (best && tmp[0]) break;
    }
    cleanCardText(out);
    return true;
}

static void pollNfc() {
    const uint32_t start = millis();
    ++s_nfcPollCount;
    s_nfcUnits.update();
    bool found = false;
    char uid[24] = "";
    char text[120] = "";
    bool readNow = false;   // content read attempted this poll
    bool readOk = false;
    bool typeWasEmpty = false;
    m5::nfc::a::PICC picc{};
    // WUPA also wakes a card that the previous poll left in HALT. A card
    // left ACTIVE may ignore the first WUPA, so retry once if one was seen.
    uint16_t atqa = 0;
    bool woke = s_nfcA.wakeup(atqa);
    if (!woke && s_nfcLastUid[0]) woke = s_nfcA.wakeup(atqa);
    bool selected = woke && s_nfcA.select(picc);
    const char* path = "wupa";
    if (!selected && s_nfcPollCount % 3 == 0) {
        // Second path, as in the library's Detect example (REQA loop).
        selected = s_nfcA.detect(picc, 30);
        path = "detect";
    }
    const bool debug = s_nfcPollCount <= NFC_DEBUG_POLLS;
    if (debug || woke || selected) {
        Serial.printf("[NFC] poll %lu: wupa=%d atqa=%04X %s=%d uid_len=%u sak=%02X\n",
                      (unsigned long)s_nfcPollCount, woke, atqa, path, selected, picc.size, picc.sak);
    }
    if (selected && picc.size > 0 && picc.size <= 7) {
        found = true;
        size_t pos = 0;
        for (uint8_t i = 0; i < picc.size && pos + 3 < sizeof(uid); ++i) {
            pos += snprintf(uid + pos, sizeof(uid) - pos, "%s%02X", i ? ":" : "", picc.uid[i]);
        }
        // Same card still on the reader: skip the slow NDEF reads, unless
        // its content could not be read yet (retried a few polls).
        const bool isNew = strcmp(uid, s_nfcLastUid) != 0;
        if (isNew) {
            s_nfcCardType[0] = '\0';
            s_nfcContentTries = 0;
            s_nfcContentDone = false;
        }
        if (!s_nfcContentDone && s_nfcContentTries < NFC_CONTENT_TRIES) {
            ++s_nfcContentTries;
            bool noNdef = false;
            readNow = true;
            typeWasEmpty = !s_nfcCardType[0];
            readOk = readNfcContent(picc, text, sizeof(text), s_nfcCardType, sizeof(s_nfcCardType), noNdef);
            if (readOk) s_nfcContentDone = true;
        }
        s_nfcA.deactivate();
    }
    if (found) {
        s_nfcMissedPolls = 0;
        if (strcmp(uid, s_nfcLastUid) != 0) {
            strncpy(s_nfcLastUid, uid, sizeof(s_nfcLastUid) - 1);
            s_nfcLastUid[sizeof(s_nfcLastUid) - 1] = '\0';
            pushEvent("card", uid, text);
            char body[192];
            cardBody(body, sizeof(body), uid, s_nfcCardType, text);
            cardOverlay(body);
        } else if (readNow && (text[0] || (typeWasEmpty && s_nfcCardType[0]))) {
            // Content (or the chip type) arrived on a later try.
            if (text[0]) setLastCardEventText(uid, text);
            char body[192];
            cardBody(body, sizeof(body), uid, s_nfcCardType, text);
            cardOverlayUpdate(body);
        } else {
            cardStillThere();
        }
    } else if (s_nfcLastUid[0] && ++s_nfcMissedPolls >= 3) {
        // Card gone for ~1 s: the same card counts again next time.
        s_nfcLastUid[0] = '\0';
        s_nfcMissedPolls = 0;
    }
    const uint32_t took = millis() - start;
    if (took > NFC_SLOW_POLL_MS) {
        Serial.printf("[UNIT] WARN: NFC poll took %lu ms%s\n", (unsigned long)took, text[0] ? " (with NDEF read)" : "");
    }
}

// ── Public API ──────────────────────────────────────────────────────────────
// Look for a unit on each Grove port in turn (A red, B black, C blue).
static constexpr uint32_t UNIT_RESCAN_MS = 10000;
static uint32_t s_lastRescanMs = 0;

static GrovePort findOnGrovePorts(bool (*init)()) {
    for (int p = 0; p < GROVE_PORT_COUNT; ++p) {
        if (isGrovePortGpio((GrovePort)p)) continue;  // AM2302 lives there
        if (!selectGrovePort((GrovePort)p)) continue;
        s_probePort = (GrovePort)p;
        if (init()) {
            markGrovePortI2C((GrovePort)p);
            return (GrovePort)p;
        }
    }
    return GROVE_NONE;
}

bool initUnitService() {
    s_gesturePort = findOnGrovePorts(initGesture);
    s_gesturePresent = s_gesturePort != GROVE_NONE;
    if (s_gesturePresent) Serial.printf("[UNIT] Gesture on port %s\n", grovePortName(s_gesturePort));
    s_rfidPort = findOnGrovePorts(initRfid);
    s_rfidPresent = s_rfidPort != GROVE_NONE;
    if (s_rfidPresent) Serial.printf("[UNIT] RFID2 on port %s\n", grovePortName(s_rfidPort));
    if (!s_gesturePresent) Serial.println("[UNIT] No Unit Gesture on ports A/B/C (will keep looking)");
    if (!s_rfidPresent) Serial.println("[UNIT] No Unit RFID2 on ports A/B/C (will keep looking)");
    s_nfcPresent = initNfc();
    Serial.println(s_nfcPresent ? "[UNIT] Built-in NFC (ST25R3916) ready" : "[UNIT] No built-in NFC reader");
    s_lastRescanMs = millis();
    return s_gesturePresent || s_rfidPresent || s_nfcPresent;
}

const char* gestureUnitPortName() { return grovePortName(s_gesturePort); }
const char* rfidUnitPortName() { return grovePortName(s_rfidPort); }

bool isGestureUnitPresent() { return s_gesturePresent; }
bool isRfidUnitPresent() { return s_rfidPresent; }
bool isNfcReaderPresent() { return s_nfcPresent; }

// Units plugged in after boot: look for the missing ones every few seconds.

static void rescanMissingUnits(uint32_t now) {
    if (now - s_lastRescanMs < UNIT_RESCAN_MS) return;
    // Never while recording, sending or playing audio (a scan takes a few ms
    // of I2C probes, but keep the audio path untouched).
    const char* mic = getMicStateName();
    if (isPlaybackActive() || strcmp(mic, "recording") == 0 || strcmp(mic, "sending") == 0) return;
    s_lastRescanMs = now;
    if (!isEnvAvailable()) rescanEnvService();  // only searches missing units
    if (!s_gesturePresent) {
        s_gesturePort = findOnGrovePorts(initGesture);
        s_gesturePresent = s_gesturePort != GROVE_NONE;
        if (s_gesturePresent) {
            Serial.printf("[UNIT] Gesture plugged in on port %s\n", grovePortName(s_gesturePort));
        }
    }
    if (!s_rfidPresent) {
        s_rfidPort = findOnGrovePorts(initRfid);
        s_rfidPresent = s_rfidPort != GROVE_NONE;
        if (s_rfidPresent) {
            Serial.printf("[UNIT] RFID2 plugged in on port %s\n", grovePortName(s_rfidPort));
        }
    }
}

void updateUnitService() {
    // Camera XCLK shares G2 with port A; leave the Grove bus alone meanwhile.
    if (isCameraSessionActive()) return;
    const uint32_t now = millis();
    rescanMissingUnits(now);
    if (s_gesturePresent && now - s_lastGesturePollMs >= 100) {
        s_lastGesturePollMs = now;
        if (selectGrovePort(s_gesturePort)) pollGesture();
    }
    if (s_rfidPresent && now - s_lastRfidPollMs >= 300) {
        s_lastRfidPollMs = now;
        if (selectGrovePort(s_rfidPort)) pollRfid();
    }
    // Skip NFC polls while audio plays (a first NDEF read can take >100 ms).
    if (s_nfcPresent && now - s_lastNfcPollMs >= 300 && !isPlaybackActive() && !isPcmStreamActive()) {
        s_lastNfcPollMs = now;
        pollNfc();
    }
}
