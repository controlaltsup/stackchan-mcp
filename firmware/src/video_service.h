#pragma once
#include <Arduino.h>

// Short silent videos on the whole screen (26-dic, asked by the owner).
// The PC turns the clip into 320x240 JPEG pictures, one after another in a
// single body (MJPEG), and sends it to POST /video/play. The robot keeps it in
// PSRAM and plays it from there; when it cannot keep up it skips pictures, so
// the clip always lasts what it should. GET /video/status has the timings.

static const char VIDEO_HEADER_FPS[] = "X-Stackchan-Video-Fps";
static const char VIDEO_HEADER_MODE[] = "X-Stackchan-Video-Mode";
static const char VIDEO_HEADER_LOOPS[] = "X-Stackchan-Video-Loops";

enum VideoRawStatus { VIDEO_RAW_START, VIDEO_RAW_WRITE, VIDEO_RAW_END, VIDEO_RAW_ABORTED };

struct VideoRequest {
    size_t size = 0;      // Content-Length
    int fps = 15;         // 1-30
    int loops = 1;        // times the clip is played, 1-20
    bool direct = true;   // straight onto the screen: 13.8 pictures/s measured, against 9.2 off-screen first
};

// Body of POST /video/play as it arrives; `request` only counts on START.
void videoRaw(VideoRawStatus status, const VideoRequest& request, const uint8_t* data, size_t size);
// True if a whole clip arrived and was not refused.
bool videoReceived();
// After the body: starts playing. Returns the HTTP status and fills `body`.
int videoStart(String& body);
void videoStatus(String& body);
// Ends the video now. False if none was playing.
bool stopVideo(const char* why);
bool isVideoPlaying();
