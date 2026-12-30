#pragma once
#include <Arduino.h>

// microSD card on the CoreS3 (CS G4; SPI shared with the LCD: SCK G36,
// MOSI G37, MISO G35 = LCD D/C). Built in both firmwares.
//
// Every function takes the display lock (face_service) for the duration of
// its SD transfer, so the GIF face task never drives the bus at the same
// time. The card is mounted lazily on first use and the firmware keeps
// working without one.
#include <ArduinoJson.h>
#include <FS.h>

bool sdAvailable();  // mounts on first call (retries at most every 10 s)

// Next free name like /photos/IMG_0001.jpg (creates the folder).
String sdNextName(const char* dir, const char* prefix, const char* ext);
bool sdWriteFile(const String& path, const uint8_t* data, size_t len);
bool sdWriteFile2(const String& path, const uint8_t* a, size_t aLen, const uint8_t* b, size_t bLen);
// Reads a whole file into PSRAM (caller frees), 32 KB per display-bus lock so
// the face keeps drawing. nullptr on error.
uint8_t* sdReadFile(const String& path, size_t* outLen, size_t maxLen);
bool sdExists(const String& path);
// Appends to a file (creates it). False without a card or with the bus busy.
bool sdAppendFile(const String& path, const uint8_t* data, size_t len);
// Deletes a file. True if it is gone (or was not there).
bool sdRemoveFile(const String& path);

// File manager (sd_files.cpp). Each call opens and closes the file under one
// lock, so nothing stays open between the pieces of an upload or a download.
bool sdMakeDir(const char* dir);         // creates the folder if it is missing
bool sdIsFile(const String& path);       // exists and is not a folder
// Writes at that byte of the file; offset 0 starts the file again.
bool sdWriteAt(const String& path, uint32_t offset, const uint8_t* data, size_t len);
// Bytes read (0 at the end), SD_READ_BUSY, or SD_READ_FAILED if it is not a file.
static constexpr int SD_READ_FAILED = -1;
static constexpr int SD_READ_BUSY = -2;
int sdReadAt(const String& path, uint32_t offset, uint8_t* buf, size_t len, uint32_t* total);
// Moves a finished upload to dir/name, or "name (2).ext" if it is taken.
// Returns the final path; empty if the size is wrong or the card fails.
String sdFinishFile(const String& part, const String& dir, const String& name, uint32_t size);
// Keeps the last real photo on the card as /fotos/ultima.jpg (overwritten
// each time). Written to /fotos/ultima.tmp first, so a failed write leaves
// the previous photo intact. False without a card or with the bus busy.
bool sdSaveLastPhoto(const uint8_t* jpg, size_t len);

// Short screen summary of the card: folders with their file counts first,
// then root .mp3/.wav/.jpg files, then free/total space. Lines are cut to
// maxLineChars UTF-8 characters, at most maxLines lines. All SD access is
// done (under the display lock) before this returns; nothing is drawn.
// False (and "No SD card") without a card.
bool sdSummary(String& out, size_t maxLines, size_t maxLineChars);

// Lists files of dir (non-recursive) into arr: {name, size, dir}. False when
// the folder does not exist, or (with *busy = true) the display bus stayed busy.
bool sdList(const String& dir, JsonArray arr, bool* busy = nullptr);
// Paths of the .mp3 files in the root and in /music, sorted (max maxCount).
size_t sdFindMp3(String* out, size_t maxCount);
// Paths of the .mp3 files of one folder and its subfolders (3 levels), sorted.
size_t sdFindMp3In(const String& dir, String* out, size_t maxCount);

// Normalizes a path from a client: adds the leading "/", folds "//", and
// rejects ".." components, backslashes, control characters and names longer than 200 bytes.
// False when the path must not be used.
bool sdCleanPath(String& path);

// SD listing on screen for 10 s (tap closes it). sdSummary() finishes every
// SD access before anything is drawn. False without a card or screen busy.
bool sdShowOnScreen();

// Streaming reads (music): open/read/close with the lock held per call.
bool sdOpenRead(const String& path, File& file);
// Bytes read, 0 at end of file, -1 if the display bus stayed busy (retry).
int sdRead(File& file, uint8_t* buf, size_t len);
bool sdSeek(File& file, uint32_t pos);
void sdClose(File& file);
// Debug: mount state, card, SPI2 registers, raw boot/root sectors, root
// count, and a fresh remount at remountHz (0 = default clock).
void sdDiag(JsonObject out, uint32_t remountHz);
