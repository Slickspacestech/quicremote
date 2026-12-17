/* Picture fidelity helpers. SPDX-License-Identifier: AGPL-3.0-or-later */
#include "qr_ycmp.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static int failures = 0;
#define CHECK(c)                                                         \
    do {                                                                 \
        if (!(c)) {                                                      \
            fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #c); \
            failures++;                                                  \
        }                                                                \
    } while (0)

int main(void) {
    uint8_t hdr[QR_YDUMP_HEADER];
    int w = 0, h = 0;
    qr_ydump_header(hdr, 2560, 1440);
    CHECK(qr_ydump_parse(hdr, &w, &h) && w == 2560 && h == 1440);
    hdr[0] = 'X';
    CHECK(!qr_ydump_parse(hdr, &w, &h));
    qr_ydump_header(hdr, 0, 10);
    CHECK(!qr_ydump_parse(hdr, &w, &h));

    static uint8_t a[64 * 32], b[80 * 32];
    for (int y = 0; y < 32; y++)
        for (int x = 0; x < 64; x++) {
            a[y * 64 + x] = (uint8_t)(x * 3 + y);
            b[y * 80 + x] = (uint8_t)(x * 3 + y); /* wider pitch, same picture */
        }
    CHECK(qr_psnr_y(a, 64, b, 80, 64, 32) == QR_PSNR_SAME);

    /* Every sample off by 1: MSE 1, so 10 log10(255^2) = 48.13 dB. */
    for (int y = 0; y < 32; y++)
        for (int x = 0; x < 64; x++) b[y * 80 + x] = (uint8_t)(a[y * 64 + x] + 1);
    double db = qr_psnr_y(a, 64, b, 80, 64, 32);
    CHECK(fabs(db - 48.13) < 0.01);

    /* A garbled quarter (off by 64): MSE 1024, 18.1 dB. Anything below 30 dB is visible damage. */
    for (int y = 0; y < 32; y++)
        for (int x = 0; x < 64; x++) b[y * 80 + x] = (uint8_t)(a[y * 64 + x] + ((x < 32 && y < 16) ? 64 : 0));
    db = qr_psnr_y(a, 64, b, 80, 64, 32);
    CHECK(db > 17.9 && db < 18.2);

    if (failures) {
        fprintf(stderr, "%d failures\n", failures);
        return 1;
    }
    printf("ycmp ok\n");
    return 0;
}
