/* Timestamp barcode. SPDX-License-Identifier: AGPL-3.0-or-later */
#include "qr_stamp.h"

#include <string.h>

uint16_t qr_stamp_crc16(uint32_t value) {
    uint8_t b[4] = {(uint8_t)(value >> 24), (uint8_t)(value >> 16), (uint8_t)(value >> 8), (uint8_t)value};
    uint16_t crc = 0xFFFF; /* CRC-16/CCITT-FALSE */
    for (int i = 0; i < 4; i++) {
        crc ^= (uint16_t)(b[i] << 8);
        for (int k = 0; k < 8; k++) crc = (uint16_t)((crc & 0x8000) ? (crc << 1) ^ 0x1021 : crc << 1);
    }
    return crc;
}

void qr_stamp_cells(uint32_t value, uint8_t cells[QR_STAMP_CELLS]) {
    static const uint8_t start[4] = {1, 0, 1, 1}, end[4] = {1, 1, 0, 1};
    uint16_t crc = qr_stamp_crc16(value);
    int n = 0;
    for (int i = 0; i < 4; i++) cells[n++] = start[i];
    for (int i = 31; i >= 0; i--) cells[n++] = (uint8_t)((value >> i) & 1u);
    for (int i = 15; i >= 0; i--) cells[n++] = (uint8_t)((crc >> i) & 1u);
    for (int i = 0; i < 4; i++) cells[n++] = end[i];
}

static void fill(uint8_t *img, int w, int h, int stride, int bpp, int x0, int y0, int x1, int y1, uint8_t v) {
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > w) x1 = w;
    if (y1 > h) y1 = h;
    for (int y = y0; y < y1; y++) {
        uint8_t *row = img + (size_t)y * (size_t)stride;
        if (bpp == 1) {
            if (x1 > x0) memset(row + x0, v, (size_t)(x1 - x0));
        } else {
            for (int x = x0; x < x1; x++) {
                uint8_t *p = row + (size_t)x * 4u;
                p[0] = p[1] = p[2] = v;
                p[3] = 255;
            }
        }
    }
}

void qr_stamp_draw(uint8_t *img, int w, int h, int stride, int bpp, int x, int y, int cell, uint32_t value) {
    uint8_t cells[QR_STAMP_CELLS];
    qr_stamp_cells(value, cells);
    fill(img, w, h, stride, bpp, x, y, x + (QR_STAMP_CELLS + 2) * cell, y + (QR_STAMP_HEIGHT_CELLS + 2) * cell, 255);
    for (int i = 0; i < QR_STAMP_CELLS; i++) {
        if (!cells[i]) continue;
        int cx = x + (i + 1) * cell;
        fill(img, w, h, stride, bpp, cx, y + cell, cx + cell, y + (QR_STAMP_HEIGHT_CELLS + 1) * cell, 0);
    }
}

static int luma(const uint8_t *img, int stride, int bpp, int x, int y) {
    const uint8_t *p = img + (size_t)y * (size_t)stride + (size_t)x * (size_t)bpp;
    if (bpp == 1) return p[0];
    return (p[2] * 54 + p[1] * 183 + p[0] * 19) >> 8; /* BT.709 weights, BGRA */
}

/* Average of three pixels around the centre of cell i. */
static int sample(const uint8_t *img, int w, int stride, int bpp, double x0, int y, double cell, int i) {
    double cx = x0 + (i + 0.5) * cell;
    int sum = 0;
    for (int k = -1; k <= 1; k++) {
        int x = (int)(cx + k * cell * 0.2);
        if (x < 0) x = 0;
        if (x >= w) x = w - 1;
        sum += luma(img, stride, bpp, x, y);
    }
    return sum / 3;
}

static int decode_at(const uint8_t *img, int w, int h, int stride, int bpp, double x0, int y, double cell, uint32_t *value) {
    if (cell < 2.0 || x0 < 0 || y < 0 || y >= h || x0 + QR_STAMP_CELLS * cell > w) return 0;
    int s[QR_STAMP_CELLS];
    /* Markers first: a wrong guess at the cell width fails here, after 8 samples. */
    static const int marker[8] = {0, 1, 2, 3, 52, 53, 54, 55};
    for (int k = 0; k < 8; k++) s[marker[k]] = sample(img, w, stride, bpp, x0, y, cell, marker[k]);
    int dark = (s[0] + s[2] + s[3]) / 3, light = s[1];
    if (light - dark < 48) return 0;
    int thr = (dark + light) / 2;
    if (!(s[52] < thr && s[53] < thr && s[54] >= thr && s[55] < thr)) return 0;
    for (int i = 4; i < 52; i++) s[i] = sample(img, w, stride, bpp, x0, y, cell, i);
    uint8_t want[QR_STAMP_CELLS];
    uint32_t v = 0;
    uint16_t crc = 0;
    for (int i = 0; i < 32; i++) v = (v << 1) | (uint32_t)(s[4 + i] < thr);
    for (int i = 0; i < 16; i++) crc = (uint16_t)((crc << 1) | (s[36 + i] < thr));
    if (crc != qr_stamp_crc16(v)) return 0;
    qr_stamp_cells(v, want);
    for (int i = 0; i < QR_STAMP_CELLS; i++)
        if ((s[i] < thr) != want[i]) return 0;
    *value = v;
    return 1;
}

/* From a hit at (x0, y), refine: centre the row vertically on the first (dark) cell. */
static int confirm(const uint8_t *img, int w, int h, int stride, int bpp, double x0, int y, double cell, qr_stamp_loc *loc,
                   uint32_t *value) {
    uint32_t v1, v2;
    if (!decode_at(img, w, h, stride, bpp, x0, y, cell, &v1)) return 0;
    int cx = (int)(x0 + cell * 0.5), top = y, bot = y;
    int lim = (int)(cell * (QR_STAMP_HEIGHT_CELLS + 1));
    int ref = luma(img, stride, bpp, cx, y);
    while (top > 0 && y - top < lim && luma(img, stride, bpp, cx, top - 1) <= ref + 48) top--;
    while (bot < h - 1 && bot - y < lim && luma(img, stride, bpp, cx, bot + 1) <= ref + 48) bot++;
    int yc = (top + bot) / 2;
    if (!decode_at(img, w, h, stride, bpp, x0, yc, cell, &v2) || v2 != v1) return 0;
    loc->valid = 1;
    loc->x = x0;
    loc->y = yc;
    loc->cell = cell;
    *value = v1;
    return 1;
}

typedef struct {
    int start, len, dark;
} run_t;

int qr_stamp_read(const uint8_t *img, int w, int h, int stride, int bpp, qr_stamp_loc *loc, uint32_t *value) {
    if (!img || w <= 0 || h <= 0 || (bpp != 1 && bpp != 4)) return 0;
    if (loc->valid && decode_at(img, w, h, stride, bpp, loc->x, (int)loc->y, loc->cell, value)) return 1;
    loc->valid = 0;
    for (int y = 0; y < h; y += 2) {
        run_t r[4] = {{0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}}; /* r[3] is the latest finished run */
        int cur_dark = luma(img, stride, bpp, 0, y) < 128, cur_start = 0;
        for (int x = 1; x <= w; x++) {
            int d = x < w ? luma(img, stride, bpp, x, y) < 128 : !cur_dark;
            if (d == cur_dark) continue;
            r[0] = r[1];
            r[1] = r[2];
            r[2] = r[3];
            r[3].start = cur_start;
            r[3].len = x - cur_start;
            r[3].dark = cur_dark;
            cur_dark = d;
            cur_start = x;
            /* quiet (light) | dark a | light b | dark c >= 2 cells: the start marker 1011 */
            if (!r[3].dark || r[2].dark || !r[1].dark || r[0].dark || r[0].len == 0) continue;
            double a = r[1].len, b = r[2].len, c = r[3].len, e = (a + b) / 2.0;
            if (e < 2.0 || a > b * 2.0 || b > a * 2.0 || c < e * 1.5 || r[0].len < e * 0.5) continue;
            /* The start marker gives the cell width to within a pixel over two cells, which
             * is up to ~12% off at small scales and adds up over 56 cells: try widths around it,
             * nearest first. The markers and the CRC reject the wrong ones. */
            double x0 = r[1].start;
            for (int k = 0; k <= 24; k++) {
                double f = 1.0 + ((k + 1) / 2) * 0.01 * ((k & 1) ? 1 : -1);
                if (confirm(img, w, h, stride, bpp, x0, y, e * f, loc, value)) return 1;
            }
        }
    }
    return 0;
}
