#include "sd_service.h"

#if STACKCHAN_SR_ENABLED
#include <M5Unified.h>
#include <SD.h>
#include <SPI.h>
#include <algorithm>
#include "face_service.h"
#include "music_player.h"

static constexpr int SD_CS = 4;
static constexpr int SD_SCK = 36;
static constexpr int SD_MISO = 35;
static constexpr int SD_MOSI = 37;
static constexpr uint32_t SD_FREQ = 25000000;
static constexpr uint32_t SD_LOCK_MS = 1000;
static constexpr uint32_t SD_RETRY_MS = 10000;

static bool s_mounted = false;
static uint32_t s_lastMountTryMs = 0;
static bool s_mountTried = false;

namespace {
// Display lock for one SD transfer.
struct BusLock {
    bool ok;
    explicit BusLock(uint32_t timeoutMs = SD_LOCK_MS) : ok(lockDisplayBus(timeoutMs)) {}
    ~BusLock() {
        if (ok) unlockDisplayBus();
    }
};
}  // namespace

bool sdAvailable() {
    if (s_mounted) return true;
    const uint32_t now = millis();
    if (s_mountTried && now - s_lastMountTryMs < SD_RETRY_MS) return false;
    s_mountTried = true;
    s_lastMountTryMs = now;
    BusLock lock;
    if (!lock.ok) return false;
    // As in M5Stack's CoreS3 SD example: same SPI host as the LCD.
    SPI.begin(SD_SCK, SD_MISO, SD_MOSI, SD_CS);
    s_mounted = SD.begin(SD_CS, SPI, SD_FREQ);
    if (s_mounted) {
        Serial.printf("[SD] Mounted: %llu MB\n", (unsigned long long)(SD.cardSize() / (1024ULL * 1024ULL)));
    } else {
        SD.end();
        Serial.println("[SD] No card (will retry)");
    }
    return s_mounted;
}

// Next free number per folder, so a full folder is scanned once per mount
// instead of on every photo (each SD.exists holds the display bus).
struct NameCache {
    const char* dir;
    int next;
};
static NameCache s_nameCache[4] = {};

static void markLost() {
    // A failed open/write usually means the card was pulled out. Never
    // unmount under an open music file (it reads through this mount).
    if (isMusicPlaying()) return;
    s_mounted = false;
    SD.end();
    for (auto& c : s_nameCache) c = {};  // another card may come back
}

String sdNextName(const char* dir, const char* prefix, const char* ext) {
    if (!sdAvailable()) return String();
    BusLock lock;
    if (!lock.ok) return String();
    if (!SD.exists(dir) && !SD.mkdir(dir)) {
        markLost();
        return String();
    }
    NameCache* cache = nullptr;
    for (auto& c : s_nameCache) {
        if (c.dir == dir || (c.dir && strcmp(c.dir, dir) == 0)) { cache = &c; break; }
        if (!c.dir) { c.dir = dir; c.next = 1; cache = &c; break; }
    }
    for (int i = cache ? cache->next : 1; i <= 9999; ++i) {
        char path[64];
        snprintf(path, sizeof(path), "%s/%s%04d%s", dir, prefix, i, ext);
        if (!SD.exists(path)) {
            if (cache) cache->next = i + 1;  // the caller writes this name now
            return String(path);
        }
    }
    return String();
}

bool sdWriteFile2(const String& path, const uint8_t* a, size_t aLen, const uint8_t* b, size_t bLen) {
    if (!sdAvailable()) return false;
    BusLock lock;
    if (!lock.ok) return false;
    File f = SD.open(path, FILE_WRITE);
    if (!f) {
        markLost();
        return false;
    }
    const bool ok = (aLen == 0 || f.write(a, aLen) == aLen) && (bLen == 0 || f.write(b, bLen) == bLen);
    f.close();
    return ok;
}

bool sdWriteFile(const String& path, const uint8_t* data, size_t len) {
    return sdWriteFile2(path, data, len, nullptr, 0);
}

uint8_t* sdReadFile(const String& path, size_t* outLen, size_t maxLen) {
    *outLen = 0;
    if (!sdAvailable()) return nullptr;
    BusLock lock;
    if (!lock.ok) return nullptr;
    File f = SD.open(path, FILE_READ);
    if (!f) return nullptr;
    const size_t size = f.size();
    if (size == 0 || size > maxLen) {
        f.close();
        return nullptr;
    }
    uint8_t* buf = (uint8_t*)ps_malloc(size);
    if (buf && f.read(buf, size) != size) {
        free(buf);
        buf = nullptr;
    }
    f.close();
    if (buf) *outLen = size;
    return buf;
}

bool sdExists(const String& path) {
    if (!sdAvailable()) return false;
    BusLock lock;
    return lock.ok && SD.exists(path);
}

// Appends s cut to maxChars UTF-8 characters (with "~" when cut).
static void appendLine(String& out, const String& s, size_t maxChars) {
    size_t chars = 0, i = 0;
    while (i < s.length()) {
        const uint8_t c = (uint8_t)s[i];
        const size_t len = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : 4;
        if (chars + 1 > maxChars || i + len > s.length()) break;
        i += len;
        ++chars;
    }
    if (out.length()) out += "\n";
    out += s.substring(0, i);
    if (i < s.length() && out.length()) out[out.length() - 1] = '~';
}

static bool hasExt(const char* name, const char* ext) {
    const size_t n = strlen(name), e = strlen(ext);
    return n > e && strcasecmp(name + n - e, ext) == 0;
}

bool sdSummary(String& out, size_t maxLines, size_t maxLineChars) {
    out = "";
    if (!sdAvailable()) {
        out = "No SD card";
        return false;
    }
    String dirs[16];
    String files[16];
    size_t nd = 0, nf = 0;
    uint64_t total = 0, used = 0;
    {
        BusLock lock;
        if (!lock.ok) {
            out = "SD busy";
            return false;
        }
        File root = SD.open("/");
        if (!root || !root.isDirectory()) {
            markLost();
            out = "No SD card";
            return false;
        }
        for (File f = root.openNextFile(); f; f = root.openNextFile()) {
            const char* name = f.name();
            if (name[0] == '.' || strncmp(name, "System Volume", 13) == 0) {
                f.close();
                continue;
            }
            if (f.isDirectory() && nd < 16) {
                // Count the files in this folder (one level, capped).
                int count = 0;
                for (File g = f.openNextFile(); g && count < 999; g = f.openNextFile()) {
                    if (!g.isDirectory()) ++count;
                    g.close();
                }
                dirs[nd++] = String("/") + name + " (" + count + ")";
            } else if (!f.isDirectory() && nf < 16 &&
                       (hasExt(name, ".mp3") || hasExt(name, ".wav") || hasExt(name, ".jpg"))) {
                files[nf++] = String(name);
            }
            f.close();
        }
        root.close();
        total = SD.totalBytes();
        used = SD.usedBytes();
    }
    // Text only from here on (lock released).
    size_t lines = 0;
    const size_t bodyLines = maxLines > 1 ? maxLines - 1 : 1;  // last line: space
    for (size_t i = 0; i < nd && lines < bodyLines; ++i, ++lines) appendLine(out, dirs[i], maxLineChars);
    for (size_t i = 0; i < nf && lines < bodyLines; ++i, ++lines) appendLine(out, files[i], maxLineChars);
    if (nd + nf > lines) {
        // Replace the last listed line with a "+N more" note.
        if (lines == bodyLines && out.lastIndexOf('\n') > 0) out = out.substring(0, out.lastIndexOf('\n'));
        appendLine(out, String("+") + (nd + nf - lines + 1) + " more", maxLineChars);
    }
    if (lines == 0) appendLine(out, "(empty)", maxLineChars);
    char space[48];
    snprintf(space, sizeof(space), "%.1f / %.1f GB free", (double)(total - used) / 1e9, (double)total / 1e9);
    appendLine(out, String(space), maxLineChars);
    return true;
}

bool sdList(const String& dir, JsonArray arr) {
    if (!sdAvailable()) return false;
    BusLock lock;
    if (!lock.ok) return false;
    File root = SD.open(dir);
    if (!root || !root.isDirectory()) return false;
    int count = 0;
    for (File f = root.openNextFile(); f && count < 200; f = root.openNextFile(), ++count) {
        JsonObject o = arr.add<JsonObject>();
        o["name"] = String(f.name());
        o["dir"] = f.isDirectory();
        if (!f.isDirectory()) o["size"] = (uint32_t)f.size();
        f.close();
    }
    root.close();
    return true;
}

static bool isMp3(const char* name) {
    const size_t n = strlen(name);
    return n > 4 && strcasecmp(name + n - 4, ".mp3") == 0 && name[0] != '.';
}

size_t sdFindMp3(String* out, size_t maxCount) {
    if (!sdAvailable()) return 0;
    size_t count = 0;
    const char* dirs[2] = { "/", "/music" };
    for (const char* dir : dirs) {
        BusLock lock;
        if (!lock.ok) break;
        File root = SD.open(dir);
        if (!root || !root.isDirectory()) continue;
        for (File f = root.openNextFile(); f && count < maxCount; f = root.openNextFile()) {
            if (!f.isDirectory() && isMp3(f.name())) {
                String path = String(dir);
                if (!path.endsWith("/")) path += "/";
                path += f.name();
                out[count++] = path;
            }
            f.close();
        }
        root.close();
    }
    std::sort(out, out + count, [](const String& a, const String& b) { return a.compareTo(b) < 0; });
    return count;
}

bool sdOpenRead(const String& path, File& file) {
    if (!sdAvailable()) return false;
    BusLock lock;
    if (!lock.ok) return false;
    file = SD.open(path, FILE_READ);
    return (bool)file;
}

int sdRead(File& file, uint8_t* buf, size_t len) {
    BusLock lock(200);  // -1 is retried by the caller; keep loop() responsive
    if (!lock.ok) return -1;
    if (!file) return 0;
    return (int)file.read(buf, len);
}

bool sdSeek(File& file, uint32_t pos) {
    BusLock lock;
    return lock.ok && file && file.seek(pos);
}

void sdClose(File& file) {
    BusLock lock;
    if (file) file.close();
}
#endif
