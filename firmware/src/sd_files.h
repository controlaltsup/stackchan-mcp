#pragma once
#include <Arduino.h>

// File manager of the /status page (26-dic, asked by the owner): download,
// upload and delete files of the microSD, only inside /fotos and /music.
// The listing is GET /sd/list (sd_service.h).
//
//   GET  /sd/file?path=/fotos/a.jpg&offset=n   up to SD_PIECE_BYTES of the file
//        from that byte; the whole size comes in X-Stackchan-Sd-Size
//   POST /sd/delete        {"path":"/music/a.mp3"}
//   POST /sd/upload/begin  {"name":"a.mp3","size":n} -> {"id","piece"}
//        .jpg/.jpeg go to /fotos and .mp3 to /music; a name already in use gets
//        " (2)", so an upload never replaces a file
//   POST /sd/upload/data   raw piece; X-Stackchan-Sd-Id and X-Stackchan-Sd-Offset
//        -> {"received":n}, or {"done":true,"path"} after the last one
//   POST /sd/upload/cancel {"id"}
//   GET  /sd/upload/status?id=  -> {"busy":""|reason}; keeps the upload alive
//
// Files travel in small pieces because the web server runs inside loop():
// between pieces the robot goes on with everything else. Pieces are refused
// ("busy") while the robot sounds, records or dances, which a piece would
// make stutter; the page waits and goes on.
//
// The POSTs need a header a web page of another site cannot send without the
// robot's permission (CORS): the JSON content type or the upload id.
//
// The upload is written to a hidden .part file and renamed when complete.
// loop() task only. They return the HTTP status and fill the JSON body.

// A multiple of the web server's read size (1436): a shorter last read makes
// it wait one second for more bytes.
static constexpr size_t SD_PIECE_BYTES = 1436 * 44;

enum SdUploadRawStatus { SD_UPLOAD_RAW_START, SD_UPLOAD_RAW_WRITE, SD_UPLOAD_RAW_END, SD_UPLOAD_RAW_ABORTED };

// 200: data (caller frees), len and total are set. Otherwise body has the error.
int sdFileRead(String path, uint32_t offset, uint8_t** data, size_t* len, uint32_t* total, String& body);
int sdFileDelete(const String& request, String& body);
int sdUploadBegin(const String& request, String& body);
void sdUploadRaw(SdUploadRawStatus status, const String& id, long offset, const uint8_t* data, size_t size);
int sdUploadPieceDone(String& body);
int sdUploadCancel(const String& request, String& body);
int sdUploadStatus(const String& id, String& body);
void serviceSdUpload();  // from loop(): drops an upload nobody continues
