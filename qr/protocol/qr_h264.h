/*
 * Small H.264 Annex B helpers shared by the host and the viewer.
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Removes filler-data NAL units (type 12) from one access unit, in place, and returns the
 * new length. Encoders in CBR mode (AMD's, through Media Foundation) pad each frame with
 * filler up to the bitrate: on a still screen that is most of the bytes sent, and
 * Microsoft's decoder holds a frame that ends in filler until the next one arrives, a frame
 * of added delay. Every other unit, and its start code (3 or 4 bytes), is kept as it was.
 */
size_t qr_h264_strip_filler(uint8_t *au, size_t n);

#ifdef __cplusplus
}
#endif
