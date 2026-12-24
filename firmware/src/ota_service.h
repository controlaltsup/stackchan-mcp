#pragma once

#include <Arduino.h>

// Firmware updates over Wi-Fi (24-dic, asked by the owner).
//
//   GET  /ota/status  versions, slot, and a fresh nonce
//   POST /ota/begin   {"size":n,"sha256":"hex","nonce":"hex","auth":"hex"}
//                     and optionally "led":[r,g,b], the colour of the heartbeat
//                     auth = HMAC-SHA256(key, "stackchan-ota:<nonce>:<size>:<sha256>")
//   POST /ota/data    a raw piece of firmware.bin that starts at the byte in the
//                     X-Stackchan-Ota-Offset header. If the Wi-Fi drops half way,
//                     /ota/status says where to go on ("received"). The whole is
//                     accepted only with the size and SHA-256 of /ota/begin.
//
// The key is src/ota_key.inc (written by scripts/ota_key.py, never committed).
// Without it every update is refused.
//
// The image goes to the unused app slot, so the running firmware is intact
// until the new one is complete and verified. The new one is then on trial:
// unless it is reachable on the network (a GET /ota/status is answered) within
// OTA_TRIAL_MS, or if it crashes or is reset before that, the bootloader goes
// back to the previous firmware.

enum OtaRawStatus { OTA_RAW_START, OTA_RAW_WRITE, OTA_RAW_END, OTA_RAW_ABORTED };

void initOtaGuard();   // first thing in setup(): starts the trial timer if needed
void serviceOta();     // from loop(): expiry and the restart after an update
bool isOtaActive();    // an update is being received or about to restart

// loop() task only. They return the HTTP status and fill the JSON body.
int otaStatus(String& body);
int otaBegin(const String& request, String& body);
void otaRaw(OtaRawStatus status, long offset, uint8_t* data, size_t size);  // offset: only at the start
int otaPieceDone(String& body);
