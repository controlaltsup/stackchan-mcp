#pragma once
#include <Arduino.h>

// Offline English voice commands with Espressif ESP-SR (WakeNet9 "Hi ESP" +
// MultiNet7 English), only built with STACKCHAN_SR_ENABLED (firmware/sr).
//
// ESP-SR never opens its own I2S port: mic_service pushes every 16 kHz mono
// frame it reads from M5.Mic into a PSRAM stream buffer (srFeedMic) and the
// ESP-SR feed task pulls from it. While the speaker plays, M5.Mic is stopped,
// so ESP-SR hears nothing then (voice playback and music).
//
// Say "Hi ESP", then within ~6 s one command (see sr_service.cpp for the
// full list). Wake: thinking face + soft blue LEDs. Command: its text is
// shown for 1.5 s and it runs from loop().
#if STACKCHAN_SR_ENABLED
#include <ArduinoJson.h>

bool initSrService();
void srFeedMic(const int16_t* samples, size_t count);
// Call from loop(): runs recognized commands and the 5 s recorder.
void updateSrService();
void getSrStatus(JsonDocument& doc);
// Show the SD card contents on screen for 10 s (voice "show sd card",
// POST /sd/show). A tap on the head closes it.
// False if there is no card or the screen was busy.
bool srShowSdCard();
#endif
