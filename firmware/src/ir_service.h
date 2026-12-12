#ifndef IR_SERVICE_H
#define IR_SERVICE_H

#include <Arduino.h>

// Infrared on the StackChan K151 body: transmitter G5, receiver G10
// (IRM56384), both on the back of the head, so they turn with the yaw servo.
// Used by the PC to let two Stack-chans find each other: one sends a
// "beacon" (NEC frames, address IR_BEACON_ADDRESS, command = its id) and the
// other counts the frames it receives while it turns its head.

static constexpr uint16_t IR_BEACON_ADDRESS = 0x5C;

bool initIrService();
bool isIrReady();
// Send a beacon every intervalMs for durationMs (both clamped). durationMs 0 stops it.
bool irStartBeacon(uint8_t id, uint32_t durationMs, uint32_t intervalMs);
void irStopBeacon();
// JSON for GET /ir/status: receive counters per beacon id, last frame, beacon state.
String irStatusJson();

#endif
