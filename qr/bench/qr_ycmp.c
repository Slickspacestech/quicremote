/* Picture fidelity for tests (see qr_ycmp.h). SPDX-License-Identifier: AGPL-3.0-or-later */
#include "qr_ycmp.h"

#include <math.h>
#include <string.h>

static void put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

void qr_ydump_header(uint8_t out[QR_YDUMP_HEADER], int width, int height) {
    memset(out, 0, QR_YDUMP_HEADER);
    memcpy(out, "QRY1", 4);
    put32(out + 4, (uint32_t)width);
    put32(out + 8, (uint32_t)height);
}

int qr_ydump_parse(const uint8_t in[QR_YDUMP_HEADER], int *width, int *height) {
    if (memcmp(in, "QRY1", 4) != 0) return 0;
    uint32_t w = get32(in + 4), h = get32(in + 8);
    if (w == 0 || h == 0 || w > 16384 || h > 16384) return 0;
    *width = (int)w;
    *height = (int)h;
    return 1;
}

double qr_psnr_y(const uint8_t *a, size_t aPitch, const uint8_t *b, size_t bPitch, int w, int h) {
    if (w <= 0 || h <= 0) return 0.0;
    uint64_t sse = 0;
    for (int y = 0; y < h; y++) {
        const uint8_t *ra = a + (size_t)y * aPitch, *rb = b + (size_t)y * bPitch;
        uint32_t row = 0; /* at most 16384 * 255^2, fits */
        for (int x = 0; x < w; x++) {
            int d = (int)ra[x] - (int)rb[x];
            row += (uint32_t)(d * d);
        }
        sse += row;
    }
    if (!sse) return QR_PSNR_SAME;
    double mse = (double)sse / ((double)w * (double)h);
    double db = 10.0 * log10(255.0 * 255.0 / mse);
    return db > QR_PSNR_SAME ? QR_PSNR_SAME : db;
}
