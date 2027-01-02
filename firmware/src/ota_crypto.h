#pragma once

// SHA-256 and HMAC for the Wi-Fi updates, with the hash that comes with the
// Arduino core: mbedtls took its own out of the public headers in ESP-IDF 6, and
// this one is the same in cores 3 and 4.

#include <SHA2Builder.h>
#include <string.h>

inline void hmacSha256(const char* key, size_t keySize, const char* message, size_t messageSize,
                       uint8_t (&out)[32]) {
    uint8_t block[64] = {};
    SHA256Builder sha;
    if (keySize > sizeof(block)) {
        sha.begin();
        sha.add(reinterpret_cast<const uint8_t*>(key), keySize);
        sha.calculate();
        sha.getBytes(block);
    } else {
        memcpy(block, key, keySize);
    }
    for (uint8_t& b : block) b ^= 0x36;
    sha.begin();
    sha.add(block, sizeof(block));
    sha.add(reinterpret_cast<const uint8_t*>(message), messageSize);
    sha.calculate();
    sha.getBytes(out);
    for (uint8_t& b : block) b ^= 0x36 ^ 0x5c;
    sha.begin();
    sha.add(block, sizeof(block));
    sha.add(out, sizeof(out));
    sha.calculate();
    sha.getBytes(out);
}

// RFC 4231, test case 2.
inline bool otaCryptoWorks() {
    static const uint8_t expected[32] = {0x5b, 0xdc, 0xc1, 0x46, 0xbf, 0x60, 0x75, 0x4e, 0x6a, 0x04, 0x24,
                                         0x26, 0x08, 0x95, 0x75, 0xc7, 0x5a, 0x00, 0x3f, 0x08, 0x9d, 0x27,
                                         0x39, 0x83, 0x9d, 0xec, 0x58, 0xb9, 0x64, 0xec, 0x38, 0x43};
    uint8_t actual[32];
    hmacSha256("Jefe", 4, "what do ya want for nothing?", 28, actual);
    return memcmp(actual, expected, sizeof(actual)) == 0;
}
