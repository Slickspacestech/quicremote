/*
 * Picture fidelity for tests: the host's encoder input against the viewer's decoded picture.
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The host (--dump-y N DIR) writes the luma plane of every Nth new picture it hands the
 * encoder as DIR/<capture_us>.y: a 16-byte header, then width * height bytes, row by row.
 * The viewer (--psnr DIR, same PC) decodes the same picture, reads its luma back and compares
 * the two. PSNR catches what the delay numbers can't: a picture garbled on the way into the
 * encoder, decoded past a lost reference, or starved of bits.
 */
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define QR_YDUMP_HEADER 16
#define QR_PSNR_SAME 99.0 /* identical pictures (no error to take the log of) */

/* "QRY1", width and height (little endian), 4 bytes reserved. */
void qr_ydump_header(uint8_t out[QR_YDUMP_HEADER], int width, int height);
/* 1 and the size when in is such a header, else 0. */
int qr_ydump_parse(const uint8_t in[QR_YDUMP_HEADER], int *width, int *height);

/* PSNR in dB of b against a over w x h luma samples (pitch: bytes per row of each). */
double qr_psnr_y(const uint8_t *a, size_t aPitch, const uint8_t *b, size_t bPitch, int w, int h);

#ifdef __cplusplus
}
#endif
