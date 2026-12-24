#include "jpeg_progressive.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <algorithm>

namespace {

const uint8_t ZIGZAG[64] = {
    0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,  12, 19, 26, 33, 40, 48,
    41, 34, 27, 20, 13, 6,  7,  14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23,
    30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};

constexpr int FAST_BITS = 9;
constexpr int MAX_SCANS = 200;

struct Huffman {
    bool ready;
    uint16_t fast[1 << FAST_BITS];  // length << 8 | symbol, 0 = longer code
    int32_t maxCode[18];            // first code past each length, left-aligned to 16 bits
    int32_t delta[17];              // symbol index = code + delta
    uint8_t symbols[256];
};

struct Component {
    uint8_t id, h, v, tq;
    int blocksW, blocksH;  // stored, padded to whole MCUs
    int realW, realH;      // blocks that hold image, used by one-component scans
    int16_t* coefs;        // keep*keep per block, low frequencies in natural order
    uint8_t* nonZero;      // 8 bytes per block, one bit per zigzag position
    uint8_t* plane;        // decoded samples, keep*keep per block
    int pred;
    uint8_t dc, ac;        // Huffman tables of the current scan
};

struct Decoder {
    const uint8_t* data;
    size_t len;
    size_t pos;

    // Bit reader of the current scan
    uint32_t bits;
    int bitCount;
    int padBits;  // zeros handed out after the end of the scan data
    bool scanEnd;

    uint16_t quant[4][64];  // natural order
    bool quantReady[4];
    Huffman dcTables[4];
    Huffman acTables[4];
    Component comps[3];
    int compCount;
    int width, height, hMax, vMax, mcusX, mcusY;
    int restartInterval;
    int adobeTransform;  // -1 = no Adobe marker
    int keep;            // 8, 4, 2 or 1 coefficients per side
    int8_t slot[64];     // zigzag position -> index in the kept coefficients, -1 = dropped
    int eobRun;
    bool gotDc;
};

uint16_t be16(const uint8_t* p) { return (uint16_t)((p[0] << 8) | p[1]); }

void fillBits(Decoder& d) {
    while (d.bitCount <= 24) {
        uint32_t byte = 0;
        if (!d.scanEnd) {
            if (d.pos >= d.len) {
                d.scanEnd = true;
            } else if (d.data[d.pos] != 0xFF) {
                byte = d.data[d.pos++];
            } else if (d.pos + 1 < d.len && d.data[d.pos + 1] == 0) {
                byte = 0xFF;
                d.pos += 2;
            } else {
                d.scanEnd = true;  // a marker: pos stays on it
            }
        }
        if (d.scanEnd) d.padBits += 8;
        d.bits |= byte << (24 - d.bitCount);
        d.bitCount += 8;
    }
}

// More bits were used than the scan had: the data is cut or corrupt.
bool overrun(const Decoder& d) { return d.padBits > d.bitCount; }

int getBits(Decoder& d, int n) {
    if (n == 0) return 0;
    if (d.bitCount < n) fillBits(d);
    const int v = (int)(d.bits >> (32 - n));
    d.bits <<= n;
    d.bitCount -= n;
    return v;
}

int decodeSymbol(Decoder& d, const Huffman& h) {
    if (d.bitCount < 16) fillBits(d);
    const uint16_t f = h.fast[d.bits >> (32 - FAST_BITS)];
    if (f) {
        const int n = f >> 8;
        d.bits <<= n;
        d.bitCount -= n;
        return f & 0xFF;
    }
    const int32_t code = (int32_t)(d.bits >> 16);
    for (int n = FAST_BITS + 1; n <= 16; ++n) {
        if (code < h.maxCode[n]) {
            const int32_t index = (code >> (16 - n)) + h.delta[n];
            d.bits <<= n;
            d.bitCount -= n;
            return index >= 0 && index < 256 ? h.symbols[index] : -1;
        }
    }
    return -1;
}

// Signed value of n extra bits (JPEG "extend").
int receiveExtend(Decoder& d, int n) {
    if (n == 0) return 0;
    const int v = getBits(d, n);
    return v < (1 << (n - 1)) ? v - (1 << n) + 1 : v;
}

bool buildHuffman(Huffman& h, const uint8_t* counts, const uint8_t* symbols, int total) {
    h.ready = false;
    memset(h.fast, 0, sizeof(h.fast));
    memset(h.symbols, 0, sizeof(h.symbols));
    memcpy(h.symbols, symbols, total);
    int32_t code = 0;
    int index = 0;
    for (int n = 1; n <= 16; ++n) {
        h.delta[n] = index - code;
        for (int i = 0; i < counts[n - 1]; ++i, ++code, ++index) {
            if (code >= (1 << n)) return false;
            if (n <= FAST_BITS) {
                const int first = code << (FAST_BITS - n);
                for (int k = 0; k < (1 << (FAST_BITS - n)); ++k) {
                    h.fast[first + k] = (uint16_t)((n << 8) | symbols[index]);
                }
            }
        }
        h.maxCode[n] = code << (16 - n);
        code <<= 1;
    }
    h.ready = true;
    return true;
}

bool readQuant(Decoder& d, const uint8_t* p, size_t n) {
    while (n > 0) {
        const int wide = p[0] >> 4;
        const int id = p[0] & 15;
        const size_t need = 1 + (wide ? 128 : 64);
        if (wide > 1 || id > 3 || n < need) return false;
        for (int k = 0; k < 64; ++k) {
            d.quant[id][ZIGZAG[k]] = wide ? be16(p + 1 + 2 * k) : p[1 + k];
        }
        d.quantReady[id] = true;
        p += need;
        n -= need;
    }
    return true;
}

bool readHuffman(Decoder& d, const uint8_t* p, size_t n) {
    while (n > 0) {
        if (n < 17) return false;
        const int isAc = p[0] >> 4;
        const int id = p[0] & 15;
        int total = 0;
        for (int i = 1; i <= 16; ++i) total += p[i];
        if (isAc > 1 || id > 3 || total > 256 || n < (size_t)(17 + total)) return false;
        if (!buildHuffman(isAc ? d.acTables[id] : d.dcTables[id], p + 1, p + 17, total)) return false;
        p += 17 + total;
        n -= 17 + total;
    }
    return true;
}

bool readFrame(Decoder& d, const uint8_t* p, size_t n, int outW, int outH, size_t maxBytes,
               void* (*alloc)(size_t)) {
    if (d.compCount || n < 6 || p[0] != 8) return false;
    d.height = be16(p + 1);
    d.width = be16(p + 3);
    const int count = p[5];
    if (d.width == 0 || d.height == 0 || (count != 1 && count != 3) || n < (size_t)(6 + 3 * count)) {
        return false;
    }
    d.hMax = d.vMax = 1;
    for (int i = 0; i < count; ++i) {
        Component& c = d.comps[i];
        c.id = p[6 + 3 * i];
        c.h = p[7 + 3 * i] >> 4;
        c.v = p[7 + 3 * i] & 15;
        c.tq = p[8 + 3 * i];
        if (c.h < 1 || c.h > 4 || c.v < 1 || c.v > 4 || c.tq > 3) return false;
        if (count == 1) c.h = c.v = 1;  // the factors mean nothing with one component
        d.hMax = std::max(d.hMax, (int)c.h);
        d.vMax = std::max(d.vMax, (int)c.v);
    }
    d.mcusX = (d.width + 8 * d.hMax - 1) / (8 * d.hMax);
    d.mcusY = (d.height + 8 * d.vMax - 1) / (8 * d.vMax);

    // Smallest decoding size that still covers the output.
    d.keep = 8;
    while (d.keep > 1 && (int64_t)d.width * d.keep >= (int64_t)outW * 16 &&
           (int64_t)d.height * d.keep >= (int64_t)outH * 16) {
        d.keep /= 2;
    }
    for (int k = 0; k < 64; ++k) {
        const int row = ZIGZAG[k] >> 3;
        const int col = ZIGZAG[k] & 7;
        d.slot[k] = row < d.keep && col < d.keep ? (int8_t)(row * d.keep + col) : (int8_t)-1;
    }

    // At 1/8 size only the DC values matter and the AC scans are skipped.
    const size_t kept = (size_t)d.keep * d.keep;
    const size_t perBlock = kept * sizeof(int16_t) + (d.keep > 1 ? 8 : 0) + kept;
    uint64_t total = 0;
    for (int i = 0; i < count; ++i) {
        Component& c = d.comps[i];
        c.blocksW = d.mcusX * c.h;
        c.blocksH = d.mcusY * c.v;
        c.realW = ((d.width * c.h + d.hMax - 1) / d.hMax + 7) / 8;
        c.realH = ((d.height * c.v + d.vMax - 1) / d.vMax + 7) / 8;
        total += (uint64_t)c.blocksW * c.blocksH * perBlock;
    }
    if (total > maxBytes) return false;
    d.compCount = count;
    for (int i = 0; i < count; ++i) {
        Component& c = d.comps[i];
        const size_t blocks = (size_t)c.blocksW * c.blocksH;
        c.coefs = (int16_t*)alloc(blocks * kept * sizeof(int16_t));
        if (!c.coefs) return false;
        memset(c.coefs, 0, blocks * kept * sizeof(int16_t));
        if (d.keep > 1) {
            c.nonZero = (uint8_t*)alloc(blocks * 8);
            if (!c.nonZero) return false;
            memset(c.nonZero, 0, blocks * 8);
        }
    }
    return true;
}

// All block decoders return false on corrupt data, which ends the scan.
bool dcFirst(Decoder& d, Component& c, int16_t* coefs, int al) {
    const int n = decodeSymbol(d, d.dcTables[c.dc]);
    if (n < 0 || n > 15) return false;
    c.pred = (int16_t)(c.pred + receiveExtend(d, n));
    coefs[0] = (int16_t)(c.pred * (1 << al));
    return true;
}

bool acFirst(Decoder& d, Component& c, int16_t* coefs, uint8_t* nonZero, int ss, int se, int al) {
    if (d.eobRun > 0) {
        d.eobRun--;
        return true;
    }
    for (int k = ss; k <= se; ++k) {
        const int rs = decodeSymbol(d, d.acTables[c.ac]);
        if (rs < 0) return false;
        const int run = rs >> 4;
        const int size = rs & 15;
        if (size == 0) {
            if (run < 15) {
                d.eobRun = (1 << run) - 1 + getBits(d, run);
                return true;
            }
            k += 15;
            continue;
        }
        k += run;
        if (k > se) return false;
        const int value = receiveExtend(d, size) * (1 << al);
        nonZero[k >> 3] |= (uint8_t)(1 << (k & 7));
        if (d.slot[k] >= 0) coefs[d.slot[k]] = (int16_t)value;
    }
    return true;
}

// One more bit for a coefficient that is already non-zero.
void refineBit(Decoder& d, int16_t* coefs, int k, int al) {
    if (getBits(d, 1) && d.slot[k] >= 0) {
        int16_t& v = coefs[d.slot[k]];
        v = (int16_t)(v + (v < 0 ? -(1 << al) : (1 << al)));
    }
}

bool acRefine(Decoder& d, Component& c, int16_t* coefs, uint8_t* nonZero, int ss, int se, int al) {
    auto isSet = [nonZero](int k) { return (nonZero[k >> 3] >> (k & 7)) & 1; };
    int k = ss;
    if (d.eobRun == 0) {
        while (k <= se) {
            const int rs = decodeSymbol(d, d.acTables[c.ac]);
            if (rs < 0) return false;
            int run = rs >> 4;
            const int size = rs & 15;
            int value = 0;
            if (size == 0) {
                if (run < 15) {
                    d.eobRun = (1 << run) + getBits(d, run);
                    break;
                }
            } else if (size == 1) {
                value = getBits(d, 1) ? (1 << al) : -(1 << al);
            } else {
                return false;
            }
            // Skip `run` zero coefficients, refining the non-zero ones passed.
            for (; k <= se; ++k) {
                if (isSet(k)) {
                    refineBit(d, coefs, k, al);
                } else if (run-- == 0) {
                    break;
                }
            }
            if (value) {
                if (k > se) return false;
                nonZero[k >> 3] |= (uint8_t)(1 << (k & 7));
                if (d.slot[k] >= 0) coefs[d.slot[k]] = (int16_t)value;
            }
            ++k;
        }
    }
    if (d.eobRun > 0) {
        for (; k <= se; ++k) {
            if (isSet(k)) refineBit(d, coefs, k, al);
        }
        d.eobRun--;
    }
    return true;
}

void resetBits(Decoder& d) {
    d.bits = 0;
    d.bitCount = 0;
    d.padBits = 0;
    d.scanEnd = false;
    d.eobRun = 0;
    for (Component& c : d.comps) c.pred = 0;
}

// Moves to the next RSTn marker of the scan; false if another marker comes first.
bool nextRestart(Decoder& d) {
    while (d.pos + 1 < d.len) {
        if (d.data[d.pos] == 0xFF) {
            const uint8_t m = d.data[d.pos + 1];
            if (m >= 0xD0 && m <= 0xD7) {
                d.pos += 2;
                resetBits(d);
                return true;
            }
            if (m != 0 && m != 0xFF) return false;
        }
        d.pos++;
    }
    return false;
}

// Reads one scan. False if its header is invalid; corrupt picture data only
// ends the scan, so the photo is drawn with what was read.
bool readScan(Decoder& d, const uint8_t* p, size_t n) {
    if (!d.compCount || n < 1) return false;
    const int count = p[0];
    if (count < 1 || count > d.compCount || n < (size_t)(4 + 2 * count)) return false;
    Component* list[3];
    for (int i = 0; i < count; ++i) {
        list[i] = nullptr;
        for (int j = 0; j < d.compCount; ++j) {
            if (d.comps[j].id == p[1 + 2 * i]) list[i] = &d.comps[j];
        }
        if (!list[i]) return false;
        list[i]->dc = p[2 + 2 * i] >> 4;
        list[i]->ac = p[2 + 2 * i] & 15;
        if (list[i]->dc > 3 || list[i]->ac > 3) return false;
    }
    const int ss = p[1 + 2 * count];
    const int se = p[2 + 2 * count];
    const int ah = p[3 + 2 * count] >> 4;
    const int al = p[3 + 2 * count] & 15;
    if (al > 13 || se > 63 || (ss == 0 ? se != 0 : (se < ss || count != 1))) return false;
    if (ss > 0 && d.keep == 1) return true;  // the caller skips the data
    for (int i = 0; i < count; ++i) {
        if (ss == 0 && ah == 0 && !d.dcTables[list[i]->dc].ready) return false;
        if (ss > 0 && !d.acTables[list[i]->ac].ready) return false;
    }

    resetBits(d);
    const size_t kept = (size_t)d.keep * d.keep;
    auto block = [&](Component& c, int bx, int by) {
        const size_t index = (size_t)by * c.blocksW + bx;
        int16_t* coefs = c.coefs + index * kept;
        if (ss == 0) {
            if (ah == 0) return dcFirst(d, c, coefs, al);
            if (getBits(d, 1)) coefs[0] = (int16_t)(coefs[0] | (1 << al));
            return true;
        }
        uint8_t* nonZero = c.nonZero + index * 8;
        return ah == 0 ? acFirst(d, c, coefs, nonZero, ss, se, al)
                       : acRefine(d, c, coefs, nonZero, ss, se, al);
    };
    const bool single = count == 1;
    const int unitsX = single ? list[0]->realW : d.mcusX;
    const int unitsY = single ? list[0]->realH : d.mcusY;
    int untilRestart = d.restartInterval;
    for (int y = 0; y < unitsY; ++y) {
        for (int x = 0; x < unitsX; ++x) {
            if (d.restartInterval && untilRestart-- == 0) {
                if (!nextRestart(d)) return true;
                untilRestart = d.restartInterval - 1;
            }
            if (single) {
                if (!block(*list[0], x, y)) return true;
            } else {
                for (int i = 0; i < count; ++i) {
                    Component& c = *list[i];
                    for (int v = 0; v < c.v; ++v) {
                        for (int h = 0; h < c.h; ++h) {
                            if (!block(c, x * c.h + h, y * c.v + v)) return true;
                        }
                    }
                }
            }
            if (overrun(d)) return true;
        }
        if (ss == 0 && ah == 0) d.gotDc = true;
    }
    return true;
}

uint8_t clamp8(int v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); }

// Coefficients -> samples, with an inverse DCT of keep x keep points.
bool renderPlane(Decoder& d, Component& c, void* (*alloc)(size_t)) {
    if (!d.quantReady[c.tq]) return false;
    const int n = d.keep;
    const int stride = c.blocksW * n;
    c.plane = (uint8_t*)alloc((size_t)stride * c.blocksH * n);
    if (!c.plane) return false;
    float basis[8][8];
    for (int x = 0; x < n; ++x) {
        for (int u = 0; u < n; ++u) {
            basis[x][u] = (u ? 0.5f : 0.35355339f) * cosf((2 * x + 1) * u * (float)M_PI / (2 * n));
        }
    }
    const uint16_t* quant = d.quant[c.tq];
    const int16_t* coefs = c.coefs;
    for (int by = 0; by < c.blocksH; ++by) {
        for (int bx = 0; bx < c.blocksW; ++bx, coefs += n * n) {
            uint8_t* out = c.plane + (size_t)by * n * stride + bx * n;
            float half[8][8];  // rows done: [frequency row][x]
            bool rowUsed[8];
            for (int v = 0; v < n; ++v) {
                rowUsed[v] = false;
                for (int u = 0; u < n; ++u) rowUsed[v] = rowUsed[v] || coefs[v * n + u];
                if (!rowUsed[v]) continue;
                for (int x = 0; x < n; ++x) {
                    float sum = 0;
                    for (int u = 0; u < n; ++u) {
                        sum += basis[x][u] * (float)((int32_t)coefs[v * n + u] * quant[v * 8 + u]);
                    }
                    half[v][x] = sum;
                }
            }
            for (int y = 0; y < n; ++y) {
                for (int x = 0; x < n; ++x) {
                    float sum = 128.5f;
                    for (int v = 0; v < n; ++v) {
                        if (rowUsed[v]) sum += basis[y][v] * half[v][x];
                    }
                    out[y * stride + x] = sum <= 0 ? 0 : sum >= 255 ? 255 : (uint8_t)sum;
                }
            }
        }
    }
    free(c.coefs);
    c.coefs = nullptr;
    free(c.nonZero);
    c.nonZero = nullptr;
    return true;
}

// Sample position of an output pixel in a plane: two neighbours and the
// weight of the second one (0-256).
struct Tap {
    int first, second, weight;
};

Tap makeTap(float position, int size) {
    position = std::min(std::max(position, 0.0f), (float)(size - 1));
    const int first = (int)position;
    return {first, std::min(first + 1, size - 1), (int)((position - first) * 256)};
}

bool drawPlanes(Decoder& d, uint16_t* out, int outW, int outH, void* (*alloc)(size_t)) {
    const float scale = std::min((float)d.width / outW, (float)d.height / outH);
    const float left = (d.width - outW * scale) / 2;
    const float top = (d.height - outH * scale) / 3;
    Tap* taps = (Tap*)alloc(sizeof(Tap) * outW * d.compCount);
    if (!taps) return false;
    float ratioY[3];
    int rows[3];
    for (int i = 0; i < d.compCount; ++i) {
        const Component& c = d.comps[i];
        const float ratioX = (float)c.h / d.hMax * d.keep / 8;
        ratioY[i] = (float)c.v / d.vMax * d.keep / 8;
        const int columns = std::max(1, (int)ceilf(d.width * ratioX));
        rows[i] = std::max(1, (int)ceilf(d.height * ratioY[i]));
        for (int x = 0; x < outW; ++x) {
            taps[i * outW + x] = makeTap((left + (x + 0.5f) * scale) * ratioX - 0.5f, columns);
        }
    }
    // Without an Adobe marker, components named R, G, B are not YCbCr.
    const bool rgb = d.compCount == 3 &&
                     (d.adobeTransform == 0 || (d.adobeTransform < 0 && d.comps[0].id == 'R' &&
                                                d.comps[1].id == 'G' && d.comps[2].id == 'B'));
    for (int y = 0; y < outH; ++y) {
        const uint8_t* line0[3];
        const uint8_t* line1[3];
        int weight[3];
        for (int i = 0; i < d.compCount; ++i) {
            const Component& c = d.comps[i];
            const Tap t = makeTap((top + (y + 0.5f) * scale) * ratioY[i] - 0.5f, rows[i]);
            line0[i] = c.plane + (size_t)t.first * c.blocksW * d.keep;
            line1[i] = c.plane + (size_t)t.second * c.blocksW * d.keep;
            weight[i] = t.weight;
        }
        for (int x = 0; x < outW; ++x) {
            int s[3];
            for (int i = 0; i < d.compCount; ++i) {
                const Tap& t = taps[i * outW + x];
                const int a = line0[i][t.first] * (256 - t.weight) + line0[i][t.second] * t.weight;
                const int b = line1[i][t.first] * (256 - t.weight) + line1[i][t.second] * t.weight;
                s[i] = (a * (256 - weight[i]) + b * weight[i] + 32768) >> 16;
            }
            int r, g, b;
            if (d.compCount == 1) {
                r = g = b = s[0];
            } else if (rgb) {
                r = s[0];
                g = s[1];
                b = s[2];
            } else {
                const int cb = s[1] - 128;
                const int cr = s[2] - 128;
                r = clamp8(s[0] + ((91881 * cr + 32768) >> 16));
                g = clamp8(s[0] - ((22554 * cb + 46802 * cr + 32768) >> 16));
                b = clamp8(s[0] + ((116130 * cb + 32768) >> 16));
            }
            *out++ = (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
        }
    }
    free(taps);
    return true;
}

bool decode(Decoder& d, uint16_t* out, int outW, int outH, size_t maxBytes, void* (*alloc)(size_t)) {
    if (d.len < 4 || d.data[0] != 0xFF || d.data[1] != 0xD8) return false;
    d.pos = 2;
    int scans = 0;
    while (d.pos + 4 <= d.len) {
        // Next marker; this also jumps over the data of a finished scan.
        if (d.data[d.pos] != 0xFF || d.data[d.pos + 1] == 0 || d.data[d.pos + 1] == 0xFF ||
            (d.data[d.pos + 1] >= 0xD0 && d.data[d.pos + 1] <= 0xD8)) {
            d.pos++;
            continue;
        }
        const uint8_t marker = d.data[d.pos + 1];
        if (marker == 0xD9) break;  // end of image
        const size_t size = be16(d.data + d.pos + 2);
        if (size < 2 || size > d.len - d.pos - 2) break;
        const uint8_t* p = d.data + d.pos + 4;
        const size_t n = size - 2;
        d.pos += 2 + size;
        bool ok = true;
        if (marker == 0xDB) {
            ok = readQuant(d, p, n);
        } else if (marker == 0xC4) {
            ok = readHuffman(d, p, n);
        } else if (marker == 0xC2) {
            if (!readFrame(d, p, n, outW, outH, maxBytes, alloc)) return false;
        } else if (marker >= 0xC0 && marker <= 0xCF && marker != 0xC8 && marker != 0xCC) {
            return false;  // not a progressive Huffman JPEG
        } else if (marker == 0xDD) {
            ok = n >= 2;
            if (ok) d.restartInterval = be16(p);
        } else if (marker == 0xEE && n >= 12 && memcmp(p, "Adobe", 5) == 0) {
            d.adobeTransform = p[11];
        } else if (marker == 0xDA) {
            ok = ++scans <= MAX_SCANS && readScan(d, p, n);
        }
        if (!ok) break;
    }
    if (!d.gotDc) return false;
    for (int i = 0; i < d.compCount; ++i) {
        if (!renderPlane(d, d.comps[i], alloc)) return false;
    }
    return drawPlanes(d, out, outW, outH, alloc);
}

}  // namespace

bool decodeProgressiveJpeg(const uint8_t* data, size_t len, uint16_t* out, int outW, int outH,
                           size_t maxBytes, void* (*alloc)(size_t)) {
    // About 15 KB, mostly Huffman tables: too big for a task's stack.
    Decoder* d = (Decoder*)malloc(sizeof(Decoder));
    if (!d) return false;
    memset(d, 0, sizeof(*d));
    d->data = data;
    d->len = len;
    d->adobeTransform = -1;
    const bool ok = decode(*d, out, outW, outH, maxBytes, alloc);
    for (Component& c : d->comps) {
        free(c.coefs);
        free(c.nonZero);
        free(c.plane);
    }
    free(d);
    return ok;
}
