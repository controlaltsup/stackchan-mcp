#pragma once
#include <Arduino.h>

// Speaker crackle experiment (25-dic): a numbered series of boot chimes, one
// about every 4 s, so a person can note which ones crackle.
//   odd  = "mic":   the microphone is on for ~1 s and stopped 200 ms before
//                   the chime, as happens before a normal line
//   even = "nomic": the microphone has been off for 3 s or more
// Both share I2S1 on the CoreS3. The plays are marked in GET /audio/log.
// Loop task only.
static constexpr int AUDIO_TEST_DEFAULT_COUNT = 12;
static constexpr int AUDIO_TEST_MAX_COUNT = 20;

// Nullptr if it started; otherwise why not (nothing was changed).
const char* startAudioTest(int count);
// While true the microphone belongs to the test: nobody else starts it and
// nothing is recorded for Claude.
bool isAudioTestActive();
void updateAudioTest();  // from loop(), before serviceMicrophoneResume()
void writeAudioTestJson(String& out);
