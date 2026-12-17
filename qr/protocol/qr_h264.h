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

/*
 * 1 when the access unit holds an IDR slice (NAL type 5), else 0. Encoders mark output as a
 * clean point by their own rules; only an IDR guarantees a decoder can start there, so the host
 * flags a frame as a keyframe only when this says so.
 */
int qr_h264_has_idr(const uint8_t *au, size_t n);

#ifdef __cplusplus
}
#endif
