#include "ir_service.h"

#include <IRremoteESP8266.h>
#include <IRrecv.h>
#include <IRsend.h>
#include <IRutils.h>

namespace {

constexpr uint16_t IR_TX_PIN = 5;   // K151 IR_SEND
constexpr uint16_t IR_RX_PIN = 10;  // K151 IR_REC (IRM56384)
constexpr uint16_t IR_CAPTURE_BUFFER = 256;
constexpr uint8_t IR_RX_TIMEOUT_MS = 15;
constexpr uint32_t BEACON_MAX_DURATION_MS = 30000;
// Sending one NEC frame busy-waits ~68 ms on core 1 (then sleeps ~40 ms of
// trailing gap), above the loop and the face animation, so keep a gap of at
// least 500 ms after each frame (~11 % of core 1) or the face and servos stutter.
constexpr uint32_t BEACON_MIN_INTERVAL_MS = 500;
constexpr UBaseType_t IR_TASK_PRIORITY = 3;
#if STACKCHAN_SR_ENABLED
// ESP-SR's detect task runs at priority 5 on core 1 and would preempt the
// bit-banged carrier mid-frame; send above it, only for the ~68 ms frame.
constexpr UBaseType_t IR_SEND_PRIORITY = 6;
#endif
constexpr uint32_t BEACON_MAX_INTERVAL_MS = 2000;

IRsend s_irSend(IR_TX_PIN);
IRrecv s_irRecv(IR_RX_PIN, IR_CAPTURE_BUFFER, IR_RX_TIMEOUT_MS, true);
bool s_ready = false;

portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
// Receive side (written by the receive task, read by HTTP on the main loop).
uint32_t s_rxTotal = 0;
uint32_t s_beaconCount[256] = {0};
uint32_t s_beaconLastMs[256] = {0};
uint32_t s_lastMs = 0;
uint64_t s_lastValue = 0;
uint32_t s_lastAddress = 0;
uint32_t s_lastCommand = 0;
int s_lastProtocol = -1;
bool s_hasLast = false;
// Send side.
volatile bool s_beaconActive = false;
volatile uint8_t s_beaconId = 0;
volatile uint32_t s_beaconUntilMs = 0;
volatile uint32_t s_beaconIntervalMs = BEACON_MIN_INTERVAL_MS;
volatile uint32_t s_beaconGeneration = 0;  // bumped on every start: send at once
uint32_t s_beaconSent = 0;

void recordFrame(const decode_results& results) {
    const uint32_t now = millis();
    portENTER_CRITICAL(&s_lock);
    s_rxTotal++;
    s_lastMs = now;
    s_lastValue = results.value;
    s_lastAddress = results.address;
    s_lastCommand = results.command;
    s_lastProtocol = (int)results.decode_type;
    s_hasLast = true;
    if (results.decode_type == NEC && !results.repeat &&
        results.address == IR_BEACON_ADDRESS && results.command < 256) {
        s_beaconCount[results.command]++;
        s_beaconLastMs[results.command] = now;
    }
    portEXIT_CRITICAL(&s_lock);
}

// One task owns both the sender and the receiver, so IRrecv is never touched
// from two tasks at once.
void irTask(void*) {
    decode_results results;
    uint32_t lastSendMs = 0;
    uint32_t seenGeneration = 0;
    bool sentThisBeacon = false;
    for (;;) {
        // save_buffer=true: decode() already resumed the receiver.
        if (s_irRecv.decode(&results)) {
            recordFrame(results);
        }
        if (s_beaconGeneration != seenGeneration) {
            seenGeneration = s_beaconGeneration;
            sentThisBeacon = false;
        }
        if (s_beaconActive) {
            const uint32_t now = millis();
            if ((int32_t)(now - s_beaconUntilMs) >= 0) {
                s_beaconActive = false;
            } else if (!sentThisBeacon || now - lastSendMs >= s_beaconIntervalMs) {
                // Pause the receiver while sending, so we do not decode our
                // own frame and its timer interrupt does not disturb timing.
                s_irRecv.pause();
#if STACKCHAN_SR_ENABLED
                const UBaseType_t basePriority = uxTaskPriorityGet(nullptr);
                vTaskPrioritySet(nullptr, IR_SEND_PRIORITY);
#endif
                s_irSend.sendNEC(s_irSend.encodeNEC(IR_BEACON_ADDRESS, s_beaconId));
#if STACKCHAN_SR_ENABLED
                vTaskPrioritySet(nullptr, basePriority);
#endif
                s_irRecv.resume();
                portENTER_CRITICAL(&s_lock);
                s_beaconSent++;
                portEXIT_CRITICAL(&s_lock);
                lastSendMs = millis();
                sentThisBeacon = true;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

}  // namespace

bool initIrService() {
    if (s_ready) return true;
    s_irSend.begin();
    s_irRecv.setTolerance(kTolerance);
    s_irRecv.enableIRIn();
    // Core 1 like the main loop. The sender bit-bangs the 38 kHz carrier for
    // ~68 ms per frame, so the task runs above the loop (priority 1) to keep
    // the pulse timing clean. Without a beacon it only polls the receiver.
    s_ready = xTaskCreatePinnedToCore(irTask, "ir", 6144, nullptr, IR_TASK_PRIORITY, nullptr, 1) == pdPASS;
    Serial.printf("[IR] tx=G%u rx=G%u %s\n", IR_TX_PIN, IR_RX_PIN, s_ready ? "ready" : "task start failed");
    return s_ready;
}

bool isIrReady() { return s_ready; }

bool irStartBeacon(uint8_t id, uint32_t durationMs, uint32_t intervalMs) {
    if (!s_ready) return false;
    if (durationMs == 0) {
        irStopBeacon();
        return true;
    }
    if (durationMs > BEACON_MAX_DURATION_MS) durationMs = BEACON_MAX_DURATION_MS;
    if (intervalMs < BEACON_MIN_INTERVAL_MS) intervalMs = BEACON_MIN_INTERVAL_MS;
    if (intervalMs > BEACON_MAX_INTERVAL_MS) intervalMs = BEACON_MAX_INTERVAL_MS;
    s_beaconId = id;
    s_beaconIntervalMs = intervalMs;
    s_beaconUntilMs = millis() + durationMs;
    s_beaconGeneration = s_beaconGeneration + 1;
    s_beaconActive = true;
    return true;
}

void irStopBeacon() { s_beaconActive = false; }

String irStatusJson() {
    // static: only called from the main loop; keeps 2 KB off its stack.
    static uint32_t counts[256];
    static uint32_t lastMs[256];
    uint32_t rxTotal, lastFrameMs, lastAddress, lastCommand, sent;
    uint64_t lastValue;
    int lastProtocol;
    bool hasLast;
    portENTER_CRITICAL(&s_lock);
    memcpy(counts, s_beaconCount, sizeof(counts));
    memcpy(lastMs, s_beaconLastMs, sizeof(lastMs));
    rxTotal = s_rxTotal;
    lastFrameMs = s_lastMs;
    lastValue = s_lastValue;
    lastAddress = s_lastAddress;
    lastCommand = s_lastCommand;
    lastProtocol = s_lastProtocol;
    hasLast = s_hasLast;
    sent = s_beaconSent;
    portEXIT_CRITICAL(&s_lock);

    const uint32_t now = millis();
    String out;
    out.reserve(512);
    out += "{\"success\":true,\"ready\":";
    out += s_ready ? "true" : "false";
    out += ",\"uptime_ms\":";
    out += now;
    out += ",\"rx_total\":";
    out += rxTotal;
    out += ",\"beacon\":{\"active\":";
    out += s_beaconActive ? "true" : "false";
    out += ",\"id\":";
    out += (unsigned)s_beaconId;
    out += ",\"sent\":";
    out += sent;
    out += "},\"counts\":{";
    bool first = true;
    for (int i = 0; i < 256; ++i) {
        if (!counts[i]) continue;
        if (!first) out += ",";
        first = false;
        out += "\"";
        out += i;
        out += "\":{\"count\":";
        out += counts[i];
        out += ",\"ms_ago\":";
        out += now - lastMs[i];
        out += "}";
    }
    out += "},\"last\":";
    if (!hasLast) {
        out += "null";
    } else {
        out += "{\"protocol\":\"";
        out += typeToString((decode_type_t)lastProtocol);
        out += "\",\"value\":\"0x";
        out += uint64ToString(lastValue, 16);
        out += "\",\"address\":";
        out += lastAddress;
        out += ",\"command\":";
        out += lastCommand;
        out += ",\"ms_ago\":";
        out += now - lastFrameMs;
        out += "}";
    }
    out += "}";
    return out;
}
