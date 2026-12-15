/*
 * Timestamp barcode for glass-to-glass latency measurement.
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A strip of black and white cells that encodes a clock value. Drawn on the host's
 * screen (or into a synthetic frame) and read back from wherever the picture ends up:
 * our viewer's decoded frame, or the viewer PC's own screen (qr_glass), which also works
 * for viewers we do not control, such as TailRemote's browser viewer.
 *
 * Layout, left to right, one row of square-ish cells (1 = dark):
 *   start 1011 | value, 32 bits MSB first | CRC-16/CCITT of the value's 4 bytes | end 1101
 * Cells are drawn QR_STAMP_HEIGHT_CELLS tall, with a light quiet zone one cell wide
 * around the strip. The value is the clock in 100 us units, so it wraps every ~5 days;
 * qr_stamp_age_us resolves that against the reader's clock.
 */
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define QR_STAMP_CELLS 56
#define QR_STAMP_HEIGHT_CELLS 2

/* cells[i] = 1 for dark. */
void qr_stamp_cells(uint32_t value, uint8_t cells[QR_STAMP_CELLS]);

/* Render into a BGRA (bpp 4) or luma (bpp 1) image with its top-left at (x, y), cells
 * cell pixels wide, quiet zone included (so it covers (QR_STAMP_CELLS + 2) * cell by
 * (QR_STAMP_HEIGHT_CELLS + 2) * cell). Clipped to the image. */
void qr_stamp_draw(uint8_t *img, int w, int h, int stride, int bpp, int x, int y, int cell, uint32_t value);

/* Where a stamp was last found, so the next read can try there first. */
typedef struct {
    int valid;
    double x;    /* left edge of the first cell */
    double y;    /* a row through the middle of the cells */
    double cell; /* cell width in pixels */
} qr_stamp_loc;

/* Find and decode a stamp in a BGRA/BGRX (bpp 4) or luma (bpp 1) image. Tries loc first
 * when it is valid, then scans. Returns 1 and sets *value (and loc) on success. */
int qr_stamp_read(const uint8_t *img, int w, int h, int stride, int bpp, qr_stamp_loc *loc, uint32_t *value);

/* The value for a clock reading in microseconds. */
static inline uint32_t qr_stamp_value(uint64_t now_us) { return (uint32_t)(now_us / 100u); }

/* How long ago (microseconds) a stamp was made, by the reader's clock. */
static inline int64_t qr_stamp_age_us(uint32_t stamp, uint64_t now_us) {
    return (int64_t)(int32_t)(qr_stamp_value(now_us) - stamp) * 100;
}

uint16_t qr_stamp_crc16(uint32_t value);

#ifdef __cplusplus
}
#endif
