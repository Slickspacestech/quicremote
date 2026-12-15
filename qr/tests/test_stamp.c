/* Timestamp barcode round trips. SPDX-License-Identifier: AGPL-3.0-or-later */
#include "qr_stamp.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;
#define CHECK(c)                                                         \
    do {                                                                 \
        if (!(c)) {                                                      \
            fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #c); \
            failures++;                                                  \
        }                                                                \
    } while (0)

static uint32_t rng = 12345;
static uint32_t next(void) {
    rng = rng * 1664525u + 1013904223u;
    return rng >> 8;
}

/* Text-like clutter: short dark dashes on a light page, the worst case for the scanner. */
static void clutter(uint8_t *img, int w, int h, int stride, int bpp) {
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            uint8_t *p = img + (size_t)y * stride + (size_t)x * bpp;
            uint8_t v = (uint8_t)(230 + next() % 20);
            for (int k = 0; k < bpp; k++) p[k] = v;
        }
    for (int i = 0; i < w * h / 40; i++) {
        int x = (int)(next() % (uint32_t)w), y = (int)(next() % (uint32_t)h), len = 1 + (int)(next() % 9);
        for (int k = 0; k < len && x + k < w; k++) {
            uint8_t *p = img + (size_t)y * stride + (size_t)(x + k) * bpp;
            for (int c = 0; c < bpp; c++) p[c] = (uint8_t)(next() % 90);
        }
    }
}

/* Box-filter downscale by 2 (what a viewer window at half size does), then a 3x3 blur. */
static void half_blur(const uint8_t *src, int w, int h, uint8_t *dst) {
    int w2 = w / 2, h2 = h / 2;
    uint8_t *tmp = malloc((size_t)w2 * h2);
    for (int y = 0; y < h2; y++)
        for (int x = 0; x < w2; x++)
            tmp[y * w2 + x] = (uint8_t)((src[(2 * y) * w + 2 * x] + src[(2 * y) * w + 2 * x + 1] + src[(2 * y + 1) * w + 2 * x] +
                                         src[(2 * y + 1) * w + 2 * x + 1]) / 4);
    for (int y = 0; y < h2; y++)
        for (int x = 0; x < w2; x++) {
            int s = 0, n = 0;
            for (int dy = -1; dy <= 1; dy++)
                for (int dx = -1; dx <= 1; dx++) {
                    int xx = x + dx, yy = y + dy;
                    if (xx < 0 || yy < 0 || xx >= w2 || yy >= h2) continue;
                    s += tmp[yy * w2 + xx];
                    n++;
                }
            dst[y * w2 + x] = (uint8_t)(s / n);
        }
    free(tmp);
}

int main(void) {
    const int w = 1280, h = 720;
    uint8_t *luma = malloc((size_t)w * h), *bgra = malloc((size_t)w * h * 4), *small = malloc((size_t)w * h);

    CHECK(qr_stamp_crc16(0x12345678u) != qr_stamp_crc16(0x12345679u));
    CHECK(qr_stamp_age_us(qr_stamp_value(1000000), 1000000 + 20000) == 20000);
    CHECK(qr_stamp_age_us(0xFFFFFFFFu, 0x100000000ull * 100) == 100); /* across the wrap */

    for (int t = 0; t < 40; t++) {
        uint32_t v = next() ^ (next() << 16);
        int cell = 6 + t % 10, x = (int)(next() % 300), y = (int)(next() % 600);
        clutter(luma, w, h, w, 1);
        qr_stamp_draw(luma, w, h, w, 1, x, y, cell, v);
        qr_stamp_loc loc = {0, 0, 0, 0};
        uint32_t got = 0;
        CHECK(qr_stamp_read(luma, w, h, w, 1, &loc, &got) && got == v);
        CHECK(loc.valid && loc.cell > cell - 1 && loc.cell < cell + 1);
        /* The next frame, same place: found from loc without a scan. */
        qr_stamp_draw(luma, w, h, w, 1, x, y, cell, v + 1);
        CHECK(qr_stamp_read(luma, w, h, w, 1, &loc, &got) && got == v + 1);

        clutter(bgra, w, h, w * 4, 4);
        qr_stamp_draw(bgra, w, h, w * 4, 4, x, y, cell, v);
        qr_stamp_loc loc2 = {0, 0, 0, 0};
        CHECK(qr_stamp_read(bgra, w, h, w * 4, 4, &loc2, &got) && got == v);

        if (cell >= 8) { /* half size and blurred: cells down to 4 px */
            qr_stamp_draw(luma, w, h, w, 1, x, y, cell, v);
            half_blur(luma, w, h, small);
            qr_stamp_loc loc3 = {0, 0, 0, 0};
            int ok3 = qr_stamp_read(small, w / 2, h / 2, w / 2, 1, &loc3, &got) && got == v;
            if (!ok3) fprintf(stderr, "half: cell %d at %d,%d value %08x\n", cell, x, y, v);
            CHECK(ok3);
        }
    }

    /* No stamp, lots of clutter: never a false read. */
    for (int t = 0; t < 20; t++) {
        clutter(luma, w, h, w, 1);
        qr_stamp_loc loc = {0, 0, 0, 0};
        uint32_t got;
        CHECK(!qr_stamp_read(luma, w, h, w, 1, &loc, &got));
    }

    free(luma);
    free(bgra);
    free(small);
    if (failures) {
        fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    printf("test_stamp: ok\n");
    return 0;
}
