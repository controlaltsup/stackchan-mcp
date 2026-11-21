#ifndef UNIT_SERVICE_H
#define UNIT_SERVICE_H
#include <Arduino.h>

/**
 * Extra M5Stack I2C units on any Grove port (A red, B blue, C black on this robot; see
 * grove_bus.h), directly or through a Unit Hub, alongside an ENV III:
 *   - Unit Gesture (PAJ7620U2, 0x73): 9 hand gestures
 *   - Unit RFID2 (WS1850S, MFRC522-compatible, 0x28): card UIDs
 * plus the built-in NFC reader in the Stack-chan body (ST25R3916, 0x50 on
 * M5.In_I2C), which reports cards the same way as the RFID2.
 * Both are auto-detected at boot. Events go into a small in-memory inbox
 * that the host reads through GET /units/events?since=<seq>.
 *
 * Call initUnitService() from setup(); it scans all three ports.
 */

struct UnitEvent {
    uint32_t seq = 0;
    uint32_t ms = 0;
    const char* type = "";   // "gesture" or "card"
    char value[24] = "";     // gesture name or UID hex
    char text[48] = "";      // card: NDEF text/URI if any
};

// Returns true if at least one unit answered.
bool initUnitService();
// Poll the units. Call from loop().
void updateUnitService();

bool isGestureUnitPresent();
bool isRfidUnitPresent();
bool isNfcReaderPresent();  // built-in ST25R3916
const char* gestureUnitPortName();
const char* rfidUnitPortName();

// Copies events with seq > since into out (oldest first). Returns count.
size_t getUnitEvents(uint32_t since, UnitEvent* out, size_t maxEvents);
uint32_t getLastUnitEventSeq();

#endif
