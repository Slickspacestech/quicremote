/* H.264 and HEVC Annex B helpers. SPDX-License-Identifier: AGPL-3.0-or-later */
#include "qr_h264.h"

#include <string.h>

/* The offset of the next 00 00 01 at or after i, or n. Emulation prevention guarantees
   the sequence never occurs inside a NAL unit. */
static size_t next_start(const uint8_t *p, size_t i, size_t n) {
    for (; i + 2 < n; i++)
        if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1) return i;
    return n;
}

/* The NAL unit type of the unit whose header starts at p: H.264 keeps it in the low 5 bits of
   its one header byte, HEVC in bits 1-6 of the first of its two. */
static int nal_type(const uint8_t *au, size_t p, size_t n, int hevc) {
    if (p >= n) return -1;
    return hevc ? (au[p] >> 1) & 0x3f : au[p] & 0x1f;
}

static size_t strip(uint8_t *au, size_t n, int hevc) {
    const int filler = hevc ? 38 : 12; /* HEVC FD_NUT, H.264 filler data */
    if (!au) return 0;
    size_t sc = next_start(au, 0, n);
    if (sc == n) return n;
    /* A unit runs from its start code, including the leading zero of a 4-byte one (and any
       trailing_zero_8bits before it), to the next unit's. */
    size_t seg = sc;
    while (seg > 0 && au[seg - 1] == 0) seg--;
    size_t out = seg; /* bytes before the first start code stay */
    while (seg < n) {
        const size_t payload = sc + 3;
        size_t nsc = next_start(au, payload, n);
        size_t nseg = nsc;
        while (nseg > payload && au[nseg - 1] == 0) nseg--;
        if (nal_type(au, payload, n, hevc) != filler) {
            if (out != seg) memmove(au + out, au + seg, nseg - seg);
            out += nseg - seg;
        }
        seg = nseg;
        sc = nsc;
    }
    return out;
}

size_t qr_h264_strip_filler(uint8_t *au, size_t n) { return strip(au, n, 0); }
size_t qr_hevc_strip_filler(uint8_t *au, size_t n) { return strip(au, n, 1); }

int qr_h264_has_idr(const uint8_t *au, size_t n) {
    if (!au) return 0;
    for (size_t sc = next_start(au, 0, n); sc < n; sc = next_start(au, sc + 3, n))
        if (nal_type(au, sc + 3, n, 0) == 5) return 1;
    return 0;
}

int qr_hevc_has_irap(const uint8_t *au, size_t n) {
    if (!au) return 0;
    for (size_t sc = next_start(au, 0, n); sc < n; sc = next_start(au, sc + 3, n)) {
        const int t = nal_type(au, sc + 3, n, 1);
        if (t >= 16 && t <= 21) return 1;
    }
    return 0;
}

size_t qr_video_strip_filler(int codec, uint8_t *au, size_t n) {
    return codec == 2 ? qr_hevc_strip_filler(au, n) : qr_h264_strip_filler(au, n);
}

int qr_video_is_key(int codec, const uint8_t *au, size_t n) {
    return codec == 2 ? qr_hevc_has_irap(au, n) : qr_h264_has_idr(au, n);
}
