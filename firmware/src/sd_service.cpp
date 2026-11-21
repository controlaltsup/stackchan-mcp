#include "sd_service.h"

#if STACKCHAN_SR_ENABLED
#include <M5Unified.h>
#include <SD.h>
#include <SPI.h>
#include <algorithm>
#include "face_service.h"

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
    BusLock() : ok(lockDisplayBus(SD_LOCK_MS)) {}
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
    // A failed open/write usually means the card was pulled out.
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
    BusLock lock;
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
