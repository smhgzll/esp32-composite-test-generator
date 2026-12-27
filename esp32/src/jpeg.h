// Minimal baseline JPEG decoder that writes straight into the CVBS framebuffer.
// Staying in YCbCr avoids the YCbCr -> RGB -> YUV round trip.
#pragma once
#include <stddef.h>
#include <stdint.h>

// Called before rows [y0, y1) are overwritten (used to stay behind the beam).
typedef void (*JpegRowWait)(int y0, int y1);

// Decodes into `fb`, centred and cropped. Returns nullptr, or an error text.
// The data is only read as aligned 32-bit words, so it can live in IRAM.
const char *jpegDecode(const uint32_t *data, size_t len, JpegRowWait wait = nullptr);
