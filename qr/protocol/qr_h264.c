/* H.264 Annex B helpers. SPDX-License-Identifier: AGPL-3.0-or-later */
#include "qr_h264.h"

#include <string.h>

/* The offset of the next 00 00 01 at or after i, or n. Emulation prevention guarantees
   the sequence never occurs inside a NAL unit. */
static size_t next_start(const uint8_t *p, size_t i, size_t n) {
    for (; i + 2 < n; i++)
        if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1) return i;
    return n;
}

size_t qr_h264_strip_filler(uint8_t *au, size_t n) {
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
        const int type = payload < n ? (au[payload] & 0x1f) : -1;
        if (type != 12) {
            if (out != seg) memmove(au + out, au + seg, nseg - seg);
            out += nseg - seg;
        }
        seg = nseg;
        sc = nsc;
    }
    return out;
}

int qr_h264_has_idr(const uint8_t *au, size_t n) {
    if (!au) return 0;
    for (size_t sc = next_start(au, 0, n); sc < n; sc = next_start(au, sc + 3, n))
        if (sc + 3 < n && (au[sc + 3] & 0x1f) == 5) return 1;
    return 0;
}
