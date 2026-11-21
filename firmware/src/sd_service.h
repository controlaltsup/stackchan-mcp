#pragma once
#include <Arduino.h>

// microSD card on the CoreS3 (CS G4; SPI shared with the LCD: SCK G36,
// MOSI G37, MISO G35 = LCD D/C). Only built with STACKCHAN_SR_ENABLED.
//
// Every function takes the display lock (face_service) for the duration of
// its SD transfer, so the GIF face task never drives the bus at the same
// time. The card is mounted lazily on first use and the firmware keeps
// working without one.
#if STACKCHAN_SR_ENABLED
#include <ArduinoJson.h>
#include <FS.h>

bool sdAvailable();  // mounts on first call (retries at most every 10 s)

// Next free name like /photos/IMG_0001.jpg (creates the folder).
String sdNextName(const char* dir, const char* prefix, const char* ext);
bool sdWriteFile(const String& path, const uint8_t* data, size_t len);
bool sdWriteFile2(const String& path, const uint8_t* a, size_t aLen, const uint8_t* b, size_t bLen);
// Reads a whole file into PSRAM (caller frees). nullptr on error.
uint8_t* sdReadFile(const String& path, size_t* outLen, size_t maxLen);
bool sdExists(const String& path);

// Lists files of dir (non-recursive) into arr: {name, size, dir}.
bool sdList(const String& dir, JsonArray arr);
// Paths of the .mp3 files in the root and in /music, sorted (max maxCount).
size_t sdFindMp3(String* out, size_t maxCount);

// Streaming reads (music): open/read/close with the lock held per call.
bool sdOpenRead(const String& path, File& file);
// Bytes read, 0 at end of file, -1 if the display bus stayed busy (retry).
int sdRead(File& file, uint8_t* buf, size_t len);
bool sdSeek(File& file, uint32_t pos);
void sdClose(File& file);
#endif
