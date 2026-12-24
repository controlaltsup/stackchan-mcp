#pragma once
#include <stddef.h>
#include <stdint.h>

// Progressive JPEG photos (24-dic, asked by the owner). The decoder of M5GFX
// only reads baseline JPEGs; this one only reads progressive ones, straight
// to the size of the screen. A progressive photo has to be kept whole in
// memory as DCT coefficients, so photos larger than the screen keep only the
// low frequencies they need (1/2, 1/4 or 1/8 size): 0.05 to 3 bytes per pixel.

// Decodes `data` into `out` (outW x outH, RGB565 in CPU byte order). The photo
// covers the whole output without distortion: what does not fit is cropped,
// centred sideways and 1/3 off the top, 2/3 off the bottom. A file cut short
// is drawn with what it has. Work memory comes from `alloc` and is freed with
// free(); false if it would need more than maxBytes, or if the photo cannot
// be read (not progressive, CMYK, 12-bit, corrupt).
bool decodeProgressiveJpeg(const uint8_t* data, size_t len, uint16_t* out, int outW, int outH,
                           size_t maxBytes, void* (*alloc)(size_t));
