#include "sd_service.h"

#include <M5Unified.h>
#include <SD.h>
#include <SPI.h>
#include <sys/stat.h>
#include "driver/gpio.h"
#include "soc/gpio_sig_map.h"
#include "soc/spi_reg.h"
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

// SPI2 USER / DMA_CONF / SLAVE as found at the last SD bus lock (GET /sd/diag).
static uint32_t s_regsSeen[3] = {};

namespace {
// Display lock for one SD transfer.
struct BusLock {
    bool ok;
    explicit BusLock(uint32_t timeoutMs = SD_LOCK_MS) : ok(lockDisplayBus(timeoutMs)) {
        // The LCD (M5GFX) and the SD (Arduino SPI) share the SPI2 host, and
        // the Arduino HAL only sets clock/mode per transfer: it relies on the
        // USER/SLAVE/DMA registers spiStartBus() left at SPI.begin(). Any LCD
        // state left there (DMA TX enable, a CONF phase after an SCT push,
        // LCD-only USER bits) breaks SD reads after the mount: the FAT32 card
        // mounted but folders listed empty. Defensive reset to the Arduino
        // full-duplex setup; GET /sd/diag shows what was found (unconfirmed
        // on the robot yet). G35 is SD MISO and LCD D/C: route it back too.
        if (ok) {
            s_regsSeen[0] = REG_READ(SPI_USER_REG(2));
            s_regsSeen[1] = REG_READ(SPI_DMA_CONF_REG(2));
            s_regsSeen[2] = REG_READ(SPI_SLAVE_REG(2));
            REG_CLR_BIT(SPI_DMA_CONF_REG(2), SPI_DMA_TX_ENA | SPI_DMA_RX_ENA);
            REG_CLR_BIT(SPI_SLAVE_REG(2), SPI_USR_CONF);
            REG_WRITE(SPI_USER_REG(2), SPI_USR_MOSI | SPI_USR_MISO | SPI_DOUTDIN);
            // gpio_set_direction, not pinMode: on core 3.x pinMode would
            // detach the pin from the SPI driver's bookkeeping.
            gpio_set_direction((gpio_num_t)SD_MISO, GPIO_MODE_INPUT);
            pinMatrixInAttach(SD_MISO, FSPIQ_IN_IDX, false);
        }
    }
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

// FAT free-space queries can scan the whole FAT on big cards: cache them per
// mount and refresh only after we wrote something.
static bool s_spaceValid = false;
static uint64_t s_spaceTotal = 0, s_spaceUsed = 0;

// Call with the display bus lock held: SD.end() talks over SPI (G35).
static void markLost() {
    // A failed open/write usually means the card was pulled out. Never
    // unmount under an open music file (it reads through this mount).
    if (isMusicPlaying()) return;
    s_spaceValid = false;
    s_mounted = false;
    SD.end();
    for (auto& c : s_nameCache) c = {};  // another card may come back
}

// After an open failed (display lock held): a missing path is fine, but a
// card that no longer answers at its root was pulled out.
static void checkLostLocked() {
    File root = SD.open("/");
    const bool alive = root && root.isDirectory();
    if (root) root.close();
    if (!alive) markLost();
}

// SD.open() wants folders without a trailing "/" (except the root).
static String openPath(const String& dir) {
    if (dir.length() > 1 && dir.endsWith("/")) return dir.substring(0, dir.length() - 1);
    return dir;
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
    s_spaceValid = false;  // free space changed
    return ok;
}

bool sdWriteFile(const String& path, const uint8_t* data, size_t len) {
    return sdWriteFile2(path, data, len, nullptr, 0);
}

bool sdSaveLastPhoto(const uint8_t* jpg, size_t len) {
    static const char* DIR = "/fotos";
    static const char* TMP = "/fotos/ultima.tmp";
    static const char* LAST = "/fotos/ultima.jpg";
    if (!jpg || len == 0 || !sdAvailable()) return false;
    BusLock lock;
    if (!lock.ok) return false;
    if (!SD.exists(DIR) && !SD.mkdir(DIR)) {
        checkLostLocked();
        return false;
    }
    File f = SD.open(TMP, FILE_WRITE);  // "w": truncates an old .tmp
    if (!f) {
        checkLostLocked();
        return false;
    }
    const bool written = f.write(jpg, len) == len;
    f.close();
    s_spaceValid = false;  // free space changed
    if (!written) {
        SD.remove(TMP);
        checkLostLocked();
        return false;
    }
    // FAT cannot rename over an existing file.
    if (SD.exists(LAST)) SD.remove(LAST);
    if (!SD.rename(TMP, LAST)) {
        checkLostLocked();
        return false;
    }
    return true;
}

uint8_t* sdReadFile(const String& path, size_t* outLen, size_t maxLen) {
    static constexpr size_t CHUNK = 32 * 1024;
    *outLen = 0;
    File f;
    if (!sdOpenRead(path, f)) return nullptr;
    const size_t size = f.size();
    uint8_t* buf = (size > 0 && size <= maxLen) ? (uint8_t*)ps_malloc(size) : nullptr;
    size_t got = 0;
    while (buf && got < size) {
        const size_t want = size - got < CHUNK ? size - got : CHUNK;
        BusLock lock;  // one chunk per lock: the face task gets the bus in between
        if (!lock.ok || !f || f.read(buf + got, want) != want) {
            free(buf);
            buf = nullptr;
            break;
        }
        got += want;
    }
    sdClose(f);
    if (buf) *outLen = size;
    return buf;
}

bool sdAppendFile(const String& path, const uint8_t* data, size_t len) {
    if (!sdAvailable()) return false;
    BusLock lock;
    if (!lock.ok) return false;
    File f = SD.open(path, FILE_APPEND);
    if (!f) {
        checkLostLocked();
        return false;
    }
    const bool ok = f.write(data, len) == len;
    f.close();
    s_spaceValid = false;  // free space changed
    return ok;
}

bool sdRemoveFile(const String& path) {
    if (!sdAvailable()) return false;
    BusLock lock;
    if (!lock.ok) return false;
    if (!SD.exists(path)) return true;
    s_spaceValid = false;  // free space changed
    return SD.remove(path);
}

bool sdMakeDir(const char* dir) {
    if (!sdAvailable()) return false;
    BusLock lock;
    if (!lock.ok) return false;
    if (SD.exists(dir) || SD.mkdir(dir)) return true;
    checkLostLocked();
    return false;
}

bool sdIsFile(const String& path) {
    if (!sdAvailable()) return false;
    BusLock lock;
    if (!lock.ok) return false;
    struct stat st;
    return stat((String("/sd") + path).c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

bool sdWriteAt(const String& path, uint32_t offset, const uint8_t* data, size_t len) {
    if (!sdAvailable()) return false;
    BusLock lock;
    if (!lock.ok) return false;
    File f = SD.open(path, offset == 0 ? "w" : "r+");
    if (!f) {
        checkLostLocked();
        return false;
    }
    const bool ok = f.size() >= offset && f.seek(offset) && f.write(data, len) == len;
    f.close();
    s_spaceValid = false;  // free space changed
    if (!ok) checkLostLocked();
    return ok;
}

int sdReadAt(const String& path, uint32_t offset, uint8_t* buf, size_t len, uint32_t* total) {
    *total = 0;
    if (!sdAvailable()) return SD_READ_FAILED;
    BusLock lock;
    if (!lock.ok) return SD_READ_BUSY;
    File f = SD.open(path, FILE_READ);
    if (!f || f.isDirectory()) {
        if (f) f.close();
        else checkLostLocked();
        return SD_READ_FAILED;
    }
    const uint32_t size = f.size();
    *total = size;
    int got = 0;
    if (offset < size) {
        const size_t want = size - offset < len ? size - offset : len;
        got = f.seek(offset) && f.read(buf, want) == want ? (int)want : SD_READ_FAILED;
    }
    f.close();
    if (got < 0) checkLostLocked();
    return got;
}

String sdFinishFile(const String& part, const String& dir, const String& name, uint32_t size) {
    if (!sdAvailable()) return String();
    BusLock lock;
    if (!lock.ok) return String();
    struct stat st;
    if (stat((String("/sd") + part).c_str(), &st) != 0 || (uint32_t)st.st_size != size) {
        checkLostLocked();
        return String();
    }
    const int dot = name.lastIndexOf('.');
    for (int i = 1; i <= 99; ++i) {
        String path = dir + "/" + name;
        if (i > 1) path = dir + "/" + name.substring(0, dot) + " (" + i + ")" + name.substring(dot);
        if (SD.exists(path)) continue;
        if (path.equalsIgnoreCase("/fotos/ultima.jpg")) continue;  // sdSaveLastPhoto() overwrites it
        if (SD.rename(part, path)) return path;
        break;
    }
    checkLostLocked();
    return String();
}

bool sdExists(const String& path) {
    if (!sdAvailable()) return false;
    BusLock lock;
    if (!lock.ok) return false;
    if (SD.exists(openPath(path))) return true;
    checkLostLocked();
    return false;
}

// Appends s as one line of at most maxCols screen columns (ASCII and
// Latin = 1 column, 3/4-byte UTF-8 = 2 columns, i.e. full-width glyphs),
// ending in "~" when cut. Never splits a UTF-8 character.
static void appendLine(String& out, const String& s, size_t maxCols) {
    auto charLen = [](uint8_t c) -> size_t { return c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : 4; };
    size_t cols = 0, i = 0;
    while (i < s.length()) {
        const size_t len = charLen((uint8_t)s[i]);
        const size_t w = len >= 3 ? 2 : 1;
        if (cols + w > maxCols || i + len > s.length()) break;
        i += len;
        cols += w;
    }
    if (i < s.length()) {
        // Cut: drop whole characters until the "~" fits.
        while (i > 0 && cols + 1 > maxCols) {
            size_t j = i - 1;
            while (j > 0 && ((uint8_t)s[j] & 0xC0) == 0x80) --j;
            cols -= (i - j) >= 3 ? 2 : 1;
            i = j;
        }
    }
    if (out.length()) out += "\n";
    out += s.substring(0, i);
    if (i < s.length()) out += "~";
}

static bool hasExt(const char* name, const char* ext) {
    const size_t n = strlen(name), e = strlen(ext);
    return n > e && strcasecmp(name + n - e, ext) == 0;
}

static const char* baseName(const String& path) {
    const int slash = path.lastIndexOf('/');
    return path.c_str() + (slash >= 0 ? slash + 1 : 0);
}

bool sdSummary(String& out, size_t maxLines, size_t maxLineChars) {
    out = "";
    if (!sdAvailable()) {
        out = "No SD card";
        return false;
    }
    static constexpr size_t MAX_ENTRIES = 16;
    static constexpr int MAX_COUNT = 99;  // per folder, shown as "99+"
    String dirs[MAX_ENTRIES];
    String files[MAX_ENTRIES];
    size_t nd = 0, nf = 0, totalEntries = 0;
    // 1) Root listing (names only, no per-entry open) under one short lock.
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
        bool isDir = false;
        for (String path = root.getNextFileName(&isDir); path.length(); path = root.getNextFileName(&isDir)) {
            const char* name = baseName(path);
            if (name[0] == '.' || strncmp(name, "System Volume", 13) == 0) continue;
            if (isDir) {
                ++totalEntries;
                if (nd < MAX_ENTRIES) dirs[nd++] = String(name);
            } else if (hasExt(name, ".mp3") || hasExt(name, ".wav") || hasExt(name, ".jpg")) {
                ++totalEntries;
                if (nf < MAX_ENTRIES) files[nf++] = String(name);
            }
        }
        root.close();
    }
    // 2) File counts, one folder per lock so the face (and music) get the bus
    //    in between; capped at 99 per folder.
    for (size_t i = 0; i < nd; ++i) {
        int count = 0;
        BusLock lock;
        if (lock.ok) {
            File d = SD.open(String("/") + dirs[i]);
            if (d && d.isDirectory()) {
                bool isDir = false;
                for (String p = d.getNextFileName(&isDir); p.length() && count <= MAX_COUNT;
                     p = d.getNextFileName(&isDir)) {
                    if (!isDir) ++count;
                }
            }
            if (d) d.close();
        }
        dirs[i] = String("/") + dirs[i] + " (" + (count > MAX_COUNT ? String(MAX_COUNT) + "+" : String(count)) + ")";
    }
    // 3) Space (cached per mount).
    if (!s_spaceValid) {
        BusLock lock;
        if (!lock.ok) {  // display busy: never unmount a healthy card for that
            out = "SD busy";
            return false;
        }
        s_spaceTotal = SD.totalBytes();
        s_spaceUsed = SD.usedBytes();
        s_spaceValid = s_spaceTotal > 0;
        if (!s_spaceValid) {  // card pulled during the listing (lock still held)
            markLost();
            out = "No SD card";
            return false;
        }
    }
    // Text only from here on (no SD access).
    const size_t bodyLines = maxLines > 1 ? maxLines - 1 : 1;  // last line: space
    const size_t shownMax = totalEntries > bodyLines ? bodyLines - 1 : bodyLines;  // room for "+N more"
    size_t lines = 0;
    for (size_t i = 0; i < nd && lines < shownMax; ++i, ++lines) appendLine(out, dirs[i], maxLineChars);
    for (size_t i = 0; i < nf && lines < shownMax; ++i, ++lines) appendLine(out, files[i], maxLineChars);
    if (totalEntries > lines) appendLine(out, String("+") + (totalEntries - lines) + " more", maxLineChars);
    if (totalEntries == 0) appendLine(out, "(no folders or media files)", maxLineChars);
    char space[48];
    snprintf(space, sizeof(space), "%.1f / %.1f GB free", (double)(s_spaceTotal - s_spaceUsed) / 1e9,
             (double)s_spaceTotal / 1e9);
    appendLine(out, String(space), maxLineChars);
    return true;
}

bool sdList(const String& dir, JsonArray arr, bool* busy) {
    static constexpr int MAX_ENTRIES = 200;
    static constexpr int ENTRIES_PER_LOCK = 16;  // face/music get the bus in between
    if (busy) *busy = false;
    if (!sdAvailable()) return false;
    File root;
    {
        BusLock lock;
        if (!lock.ok) {
            if (busy) *busy = true;
            return false;
        }
        root = SD.open(openPath(dir));
        if (!root || !root.isDirectory()) {
            if (root) root.close();
            checkLostLocked();
            return false;
        }
    }
    int count = 0;
    bool done = false;
    while (!done && count < MAX_ENTRIES) {
        BusLock lock;
        if (!lock.ok) {
            if (busy) *busy = true;
            break;
        }
        // getNextFileName() only reads the directory. openNextFile() also
        // stat()s and fopen()s every entry, and one entry that fails to open
        // looked like the end of the folder: the list came back empty.
        for (int n = 0; n < ENTRIES_PER_LOCK && count < MAX_ENTRIES; ++n, ++count) {
            bool isDir = false;
            const String path = root.getNextFileName(&isDir);
            if (!path.length()) {
                done = true;
                break;
            }
            JsonObject o = arr.add<JsonObject>();
            o["name"] = String(baseName(path));
            o["dir"] = isDir;
            if (!isDir) {
                // getNextFileName() returns the path without the "/sd" mount.
                struct stat st;
                const String full = String("/sd") + (path.startsWith("/") ? "" : "/") + path;
                if (stat(full.c_str(), &st) == 0) o["size"] = (uint32_t)st.st_size;
            }
        }
    }
    sdClose(root);
    return busy ? !*busy : true;
}

static bool isMp3(const char* name) {
    const size_t n = strlen(name);
    return n > 4 && strcasecmp(name + n - 4, ".mp3") == 0 && name[0] != '.';
}

static size_t appendMp3In(const char* dir, String* out, size_t count, size_t maxCount,
                          int depth = 0) {
    static constexpr int MAX_SUBDIRS = 16;
    String subdirs[MAX_SUBDIRS];
    int nSub = 0;
    {
    BusLock lock;
    if (!lock.ok) return count;
    File root = SD.open(openPath(String(dir)));
    if (!root || !root.isDirectory()) {
        if (root) root.close();
        checkLostLocked();
        return count;
    }
    // Names only (no per-entry open), so a big folder holds the bus briefly.
    bool isDir = false;
    for (String full = root.getNextFileName(&isDir); full.length() && count < maxCount;
         full = root.getNextFileName(&isDir)) {
        const char* name = baseName(full);
        if (!isDir && isMp3(name)) {
            String path = String(dir);
            if (!path.endsWith("/")) path += "/";
            path += name;
            out[count++] = path;
        } else if (isDir && depth > 0 && name[0] != '.' && nSub < MAX_SUBDIRS) {
            String path = String(dir);
            if (!path.endsWith("/")) path += "/";
            subdirs[nSub++] = path + name;
        }
    }
    root.close();
    }  // bus released before going into subfolders
    for (int i = 0; i < nSub && count < maxCount; ++i) {
        count = appendMp3In(subdirs[i].c_str(), out, count, maxCount, depth - 1);
    }
    return count;
}

size_t sdFindMp3(String* out, size_t maxCount) {
    if (!sdAvailable()) return 0;
    size_t count = appendMp3In("/", out, 0, maxCount);
    count = appendMp3In("/music", out, count, maxCount, 3);  // and its subfolders (3 levels)
    std::sort(out, out + count, [](const String& a, const String& b) { return a.compareTo(b) < 0; });
    return count;
}

size_t sdFindMp3In(const String& dir, String* out, size_t maxCount) {
    if (!sdAvailable()) return 0;
    const size_t count = appendMp3In(dir.c_str(), out, 0, maxCount, 3);  // albums keep their songs in Disc1/, Disc2/...
    std::sort(out, out + count, [](const String& a, const String& b) { return a.compareTo(b) < 0; });
    return count;
}

bool sdCleanPath(String& path) {
    if (path.length() > 200) return false;
    for (size_t i = 0; i < path.length(); ++i) {
        const uint8_t c = (uint8_t)path[i];
        if (c < 0x20 || c == 0x7F || c == '\\') return false;
    }
    if (!path.startsWith("/")) path = "/" + path;
    while (path.indexOf("//") >= 0) path.replace("//", "/");
    // Reject any ".." component (also "/a/../b", "/..", "/a/..").
    if (path == "/.." || path.startsWith("/../") || path.endsWith("/..") || path.indexOf("/../") >= 0) return false;
    return true;
}

bool sdShowOnScreen() {
    String text;
    const bool ok = sdSummary(text, 6, 24);
    const bool shown = showRetroOverlay("SD card", text.c_str(), ok ? 10000 : 3000) != 0;
    return ok && shown;
}

// Files opened with sdOpenRead() and not yet closed (any task). The debug
// remount in sdDiag() must not free a mount they still read through.
static volatile int s_openFiles = 0;

bool sdOpenRead(const String& path, File& file) {
    if (!sdAvailable()) return false;
    BusLock lock;
    if (!lock.ok) return false;
    file = SD.open(path, FILE_READ);
    if (!file) checkLostLocked();
    if (file) ++s_openFiles;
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
    if (file && s_openFiles > 0) --s_openFiles;  // the File destructor closes it if the lock fails
    BusLock lock(2000);
    if (lock.ok && file) file.close();
}

static uint16_t le16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t le32(const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }

static void sectorInfo(JsonObject o, const uint8_t* b, bool ok) {
    o["read_ok"] = ok;
    if (!ok) return;
    char hex[3 * 32 + 1];
    for (int i = 0; i < 32; ++i) snprintf(hex + 3 * i, 4, "%02x ", b[i]);
    hex[3 * 32 - 1] = 0;
    o["first32"] = hex;
    bool zero = true, ff = true;
    for (int i = 0; i < 512; ++i) {
        zero = zero && b[i] == 0;
        ff = ff && b[i] == 0xff;
    }
    o["all_zero"] = zero;
    o["all_ff"] = ff;
    o["sig_55aa"] = b[510] == 0x55 && b[511] == 0xaa;
}

// Reads a fixed sequence of sectors in a row (display lock held) and keeps
// the first 8 bytes of each. Shows whether a read returns the previous
// block's tail (block length not 512), zeros after the first read, or a
// right sector only at certain addresses. Expected: FAT sectors start with
// "f8 ff ff ff" (FAT16 on a hard-disk-type medium).
static void sequenceDiagLocked(JsonArray out, uint32_t boot, uint32_t fat1, uint32_t fat2, uint32_t root) {
    uint8_t* b = (uint8_t*)heap_caps_malloc(512, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    if (!b) return;
    const uint32_t seq[] = { boot, boot + 1, fat1, fat2, root, fat1, boot };
    for (uint32_t sec : seq) {
        memset(b, 0xA5, 512);  // a read that returns nothing leaves A5
        const bool ok = SD.readRAW(b, sec);
        JsonObject o = out.add<JsonObject>();
        o["sector"] = sec;
        o["ok"] = ok;
        char hex[3 * 8 + 1];
        for (int i = 0; i < 8; ++i) snprintf(hex + 3 * i, 4, "%02x ", b[i]);
        hex[3 * 8 - 1] = 0;
        o["first8"] = hex;
        bool zero = true;
        for (int i = 0; i < 512 && zero; ++i) zero = b[i] == 0;
        o["all_zero"] = zero;
    }
    free(b);
}

// Raw sector reads (display lock held): sector 0, the volume boot record,
// and the first root-directory sector computed from the BPB.
static void rawDiagLocked(JsonObject out) {
    uint8_t* b = (uint8_t*)heap_caps_malloc(512, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    if (!b) {
        out["error"] = "no memory";
        return;
    }
    bool ok = SD.readRAW(b, 0);
    sectorInfo(out["sector0"].to<JsonObject>(), b, ok);
    uint32_t vbr = 0;
    const uint64_t numSectors = SD.numSectors();
    // A boot sector carries "FAT" at 54 (FAT12/16) or 82 (FAT32); otherwise
    // sector 0 is an MBR and the first partition entry points to it.
    auto isBootSector = [](const uint8_t* p) {
        return memcmp(p + 54, "FAT", 3) == 0 || memcmp(p + 82, "FAT", 3) == 0;
    };
    if (ok && !isBootSector(b)) {
        vbr = le32(b + 446 + 8);
        const uint8_t type = b[446 + 4];
        out["mbr_part_type"] = type;
        out["vbr_lba"] = vbr;
        if (type == 0 || vbr == 0 || vbr >= numSectors) {
            out["bpb_invalid"] = "no usable MBR partition entry";
            free(b);
            return;
        }
        ok = SD.readRAW(b, vbr);
        sectorInfo(out["vbr"].to<JsonObject>(), b, ok);
    }
    if (!ok) {
        free(b);
        return;
    }
    const uint16_t bytesPerSec = le16(b + 11);
    const uint8_t secPerClus = b[13];
    const uint16_t reserved = le16(b + 14);
    const uint8_t nFats = b[16];
    const uint16_t rootEnt = le16(b + 17);
    const uint32_t fatSz = le16(b + 22) ? le16(b + 22) : le32(b + 36);
    out["bytes_per_sector"] = bytesPerSec;
    out["sectors_per_cluster"] = secPerClus;
    out["fat_type"] = rootEnt == 0 ? "FAT32" : "FAT12/16";
    const bool pow2 = secPerClus && (secPerClus & (secPerClus - 1)) == 0;
    const uint32_t rootClus = rootEnt == 0 ? le32(b + 44) : 2;
    if (bytesPerSec != 512 || !pow2 || (nFats != 1 && nFats != 2) || reserved == 0 || rootClus < 2) {
        out["bpb_invalid"] = "unexpected BPB values";
        free(b);
        return;
    }
    uint64_t rootSec64 = (uint64_t)vbr + reserved + (uint64_t)nFats * fatSz;
    if (rootEnt == 0) {
        out["root_cluster"] = rootClus;
        rootSec64 += (uint64_t)(rootClus - 2) * secPerClus;
    }
    if (rootSec64 >= numSectors) {
        out["bpb_invalid"] = "root sector beyond the card";
        free(b);
        return;
    }
    const uint32_t rootSec = (uint32_t)rootSec64;
    out["root_sector"] = rootSec;
    ok = SD.readRAW(b, rootSec);
    sectorInfo(out["root_dir"].to<JsonObject>(), b, ok);
    free(b);
    sequenceDiagLocked(out["sequence"].to<JsonArray>(), (uint32_t)vbr, (uint32_t)(vbr + reserved),
                       (uint32_t)(vbr + reserved + fatSz), rootSec);
}

void sdDiag(JsonObject out, uint32_t remountHz) {
    // remountHz == 0: no remount (read-only diagnostics).
    out["mounted"] = sdAvailable();
    if (!s_mounted) return;
    int rootEntries = -1;
    {
        BusLock lock;
        out["lock"] = lock.ok;
        if (!lock.ok) return;
        char hex[11];
        snprintf(hex, sizeof(hex), "0x%08x", (unsigned)s_regsSeen[0]);
        out["spi_user_before"] = hex;
        snprintf(hex, sizeof(hex), "0x%08x", (unsigned)s_regsSeen[1]);
        out["spi_dma_conf_before"] = hex;
        snprintf(hex, sizeof(hex), "0x%08x", (unsigned)s_regsSeen[2]);
        out["spi_slave_before"] = hex;
        out["card_type"] = (int)SD.cardType();
        out["card_mb"] = (uint32_t)(SD.cardSize() / (1024ULL * 1024ULL));
        File root = SD.open("/");
        out["root_open"] = (bool)root;
        if (root && root.isDirectory()) {
            rootEntries = 0;
            bool isDir = false;
            String first;
            for (String n = root.getNextFileName(&isDir); n.length() && rootEntries < 50;
                 n = root.getNextFileName(&isDir)) {
                if (!rootEntries) first = n;
                ++rootEntries;
            }
            out["root_first"] = first;
        }
        if (root) root.close();
        rawDiagLocked(out["raw"].to<JsonObject>());
    }
    out["root_entries"] = rootEntries;

    // Same listing right after a fresh unmount/mount, lock held throughout
    // (no LCD drawing in between).
    if (remountHz && (isMusicPlaying() || s_openFiles > 0)) {
        out["remount_skipped"] = "a file is open (music or a recording)";
    } else if (remountHz) {
        BusLock lock;
        if (lock.ok) {
            SD.end();
            SPI.begin(SD_SCK, SD_MISO, SD_MOSI, SD_CS);
            // Remount at the asked clock (?hz=), e.g. 4 MHz to rule out
            // MISO timing through the GPIO matrix. It stays at that clock
            // until the next reboot or card loss.
            if (remountHz < 1000000) remountHz = 1000000;
            if (remountHz > SD_FREQ) remountHz = SD_FREQ;
            s_mounted = SD.begin(SD_CS, SPI, remountHz);
            if (!s_mounted) SD.end();
            s_spaceValid = false;
            for (auto& c : s_nameCache) c = {};
            out["remount_hz"] = remountHz;
            out["remount_ok"] = s_mounted;
            int n = -1;
            if (s_mounted) {
                File r = SD.open("/");
                if (r && r.isDirectory()) {
                    n = 0;
                    bool isDir = false;
                    for (String e = r.getNextFileName(&isDir); e.length() && n < 50; e = r.getNextFileName(&isDir)) ++n;
                }
                if (r) r.close();
            }
            out["remount_root_entries"] = n;
            if (s_mounted) rawDiagLocked(out["remount_raw"].to<JsonObject>());
        }
    }
}
