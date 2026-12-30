#pragma once
#include <ArduinoJson.h>

// The last crash (panic), as ESP-IDF saved it in the "coredump" flash
// partition: it survives restarts and Wi-Fi updates until the next crash.
// Adds "last_crash" with code addresses only, never memory contents:
//   {"task":"loopTask","pc":"0x4200abcd","cause":28,"addr":"0x00000000",
//    "backtrace":["0x...", ...],"elf":"first digits of the .elf SHA-256"}
// Look the addresses up with addr2line and the .elf of the build that crashed.
void addLastCrash(JsonObject fw);
