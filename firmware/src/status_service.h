#pragma once
#include <ArduinoJson.h>

// Status page data. GET /status (HTML) polls GET /status.json every 2 s.
// /status.json only copies cached values (no sensor reads, no I2C scans):
// servo angles, battery and IMU are refreshed here from loop() every
// second (battery/IMU never during a camera session).
void updateStatusCache();
// Owl faces for the cable and the battery (30-dic). Call from loop().
void updatePowerFaces();
void buildStatusJson(JsonDocument& doc);
// The HTML page (static, inline CSS/JS, no external resources).
extern const char STATUS_PAGE_HTML[];

// Why the chip last reset (esp_reset_reason), e.g. "brownout", "panic".
const char* resetReasonName();
