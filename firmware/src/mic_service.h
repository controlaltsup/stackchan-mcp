#pragma once
#include <stdint.h>

struct MicRuntimeStatus {
    bool enabled = false;
    bool running = false;
    float lastRms = 0.0f;
    float recentPeakRms = 0.0f;
    uint32_t lastFrameMs = 0;
    uint32_t frameCount = 0;
    uint32_t recordFailureCount = 0;
    uint32_t triggerCount = 0;
    uint32_t touchTriggerCount = 0;
    uint32_t storedRecordingCount = 0;
    const char* recordingSource = "none";
};

bool initMicrophone();
bool suspendMicrophoneCapture();
// Audio test only (audio_test.h): stops the microphone and keeps the last
// recording. False: the audio gate is busy.
bool stopMicrophoneForTest();
bool isMicrophoneCaptureStopped();
// Audio diary only. Call right after every M5.Mic.end(); any task.
void noteMicStopped();
// Since the microphone last stopped, whoever stopped it; UINT32_MAX: never.
uint32_t msSinceMicStopped();
void serviceMicrophoneResume();
void updateMicrophone();
bool requestTouchRecording();
// The PC waits for an answer: record now, or go on with the recording already
// running. False: the microphone is not on yet, or something is playing.
bool requestHostRecording();
// The last 5 s heard, as a WAV, if there was sound nearly all the time (music
// too quiet to start a recording); then it starts afresh. nullptr otherwise.
// The caller frees it. Independent of the recordings for Claude.
uint8_t* takeAmbientWav(size_t& wav_size);
const char* getMicStateName();
// Beat of the music in the room (30-dic, beat_follow.h): 1 at each beat, falling
// to 0 before the next one; negative when there is no music with a clear beat.
float roomBeatPulse(uint32_t nowMs);
float roomBeatBpm();  // 0: none
// True while a recording for Claude is being captured or stored.
bool isMicRecordingActive();
MicRuntimeStatus getMicRuntimeStatus();
