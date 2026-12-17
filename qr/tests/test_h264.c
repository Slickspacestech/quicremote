/* H.264 and HEVC helper tests. SPDX-License-Identifier: AGPL-3.0-or-later */
#include "qr_h264.h"

#include <stdio.h>
#include <string.h>

static int failures = 0;
#define CHECK(c)                                                                  \
    do {                                                                          \
        if (!(c)) {                                                               \
            fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #c); \
            failures++;                                                           \
        }                                                                         \
    } while (0)

static int strip_equals(const uint8_t *in, size_t n, const uint8_t *want, size_t wn) {
    uint8_t buf[256];
    memcpy(buf, in, n);
    size_t got = qr_h264_strip_filler(buf, n);
    return got == wn && memcmp(buf, want, wn) == 0;
}

int main(void) {
    /* AUD, slice, filler at the end (what AMD's CBR encoder sends). */
    static const uint8_t trailing[] = {0, 0, 0, 1, 0x09, 0x30, 0, 0, 0, 1, 0x01, 0x9a, 0x80, 0x11, 0, 0, 0, 1, 0x0c, 0xff, 0xff, 0xff, 0x80};
    static const uint8_t trailing_want[] = {0, 0, 0, 1, 0x09, 0x30, 0, 0, 0, 1, 0x01, 0x9a, 0x80, 0x11};
    CHECK(strip_equals(trailing, sizeof trailing, trailing_want, sizeof trailing_want));

    /* Filler between two slices, 3-byte start codes, and a keyframe's SPS/PPS kept. */
    static const uint8_t middle[] = {0, 0, 1, 0x67, 0x42, 0, 0, 1, 0x68, 0xce, 0, 0, 1, 0x65, 0x88, 0x84,
                                     0, 0, 1, 0x0c, 0xff, 0x80, 0, 0, 1, 0x65, 0x11, 0x22};
    static const uint8_t middle_want[] = {0, 0, 1, 0x67, 0x42, 0, 0, 1, 0x68, 0xce, 0, 0, 1, 0x65, 0x88, 0x84, 0, 0, 1, 0x65, 0x11, 0x22};
    CHECK(strip_equals(middle, sizeof middle, middle_want, sizeof middle_want));

    /* Nothing to strip: unchanged, byte for byte, including an emulation-prevention 03. */
    static const uint8_t plain[] = {0, 0, 0, 1, 0x09, 0x30, 0, 0, 0, 1, 0x41, 0x9a, 0, 0, 3, 0, 0x22};
    CHECK(strip_equals(plain, sizeof plain, plain, sizeof plain));

    /* Only filler, no start code at all, a truncated start code: never crashes. */
    static const uint8_t only[] = {0, 0, 0, 1, 0x0c, 0xff, 0x80};
    CHECK(strip_equals(only, sizeof only, only, 0));
    static const uint8_t junk[] = {1, 2, 3, 0, 0};
    CHECK(strip_equals(junk, sizeof junk, junk, sizeof junk));
    static const uint8_t cut[] = {0, 0, 0, 1};
    CHECK(strip_equals(cut, sizeof cut, cut, sizeof cut));
    CHECK(qr_h264_strip_filler(NULL, 0) == 0);

    /* IDR: found after SPS/PPS with either start code length and any nal_ref_idc. */
    CHECK(qr_h264_has_idr(middle, sizeof middle));
    static const uint8_t idr_low_ref[] = {0, 0, 0, 1, 0x09, 0x10, 0, 0, 1, 0x25, 0x88};
    CHECK(qr_h264_has_idr(idr_low_ref, sizeof idr_low_ref));
    /* A P slice, a non-IDR I slice with a recovery point SEI, filler, an IDR type byte that
       is not right after a start code, and a start code with nothing after it: none. */
    CHECK(!qr_h264_has_idr(trailing, sizeof trailing));
    static const uint8_t recovery[] = {0, 0, 0, 1, 0x06, 0x06, 0x01, 0x80, 0, 0, 0, 1, 0x41, 0x88, 0x65};
    CHECK(!qr_h264_has_idr(recovery, sizeof recovery));
    CHECK(!qr_h264_has_idr(only, sizeof only));
    CHECK(!qr_h264_has_idr(cut, sizeof cut));
    static const uint8_t ends[] = {0, 0, 1, 0x41, 0x9a, 0, 0, 1};
    CHECK(!qr_h264_has_idr(ends, sizeof ends));
    CHECK(!qr_h264_has_idr(NULL, 0));

    /* HEVC: AUD (35), VPS/SPS/PPS (32-34), an IDR_W_RADL slice (19), then filler (38). The NAL
       type sits in bits 1-6 of the first header byte. */
    static const uint8_t hevc_idr[] = {0, 0, 0, 1, 0x46, 0x01, 0x10, 0, 0, 0, 1, 0x40, 0x01, 0x0c, 0, 0, 0, 1, 0x42, 0x01, 0x01,
                                       0, 0, 0, 1, 0x44, 0x01, 0xc1, 0, 0, 0, 1, 0x26, 0x01, 0xaf, 0x09,
                                       0, 0, 0, 1, 0x4c, 0x01, 0xff, 0xff, 0x80};
    static const uint8_t hevc_idr_want[] = {0, 0, 0, 1, 0x46, 0x01, 0x10, 0, 0, 0, 1, 0x40, 0x01, 0x0c, 0, 0, 0, 1, 0x42, 0x01, 0x01,
                                            0, 0, 0, 1, 0x44, 0x01, 0xc1, 0, 0, 0, 1, 0x26, 0x01, 0xaf, 0x09};
    {
        uint8_t buf[256];
        memcpy(buf, hevc_idr, sizeof hevc_idr);
        const size_t got = qr_hevc_strip_filler(buf, sizeof hevc_idr);
        CHECK(got == sizeof hevc_idr_want && memcmp(buf, hevc_idr_want, got) == 0);
        /* The same bytes through the H.264 rules: 0x4c & 0x1f = 12 is H.264 filler, so the
           codec matters. */
        memcpy(buf, hevc_idr, sizeof hevc_idr);
        CHECK(qr_video_strip_filler(2, buf, sizeof hevc_idr) == sizeof hevc_idr_want);
    }
    CHECK(qr_hevc_has_irap(hevc_idr, sizeof hevc_idr));
    CHECK(qr_video_is_key(2, hevc_idr, sizeof hevc_idr));
    /* CRA (21) and IDR_N_LP (20) are IRAP; TRAIL_R (1) and a lone filler are not. */
    static const uint8_t hevc_cra[] = {0, 0, 1, 0x2a, 0x01, 0xaf};
    CHECK(qr_hevc_has_irap(hevc_cra, sizeof hevc_cra));
    static const uint8_t hevc_idr_n_lp[] = {0, 0, 1, 0x28, 0x01, 0xaf};
    CHECK(qr_hevc_has_irap(hevc_idr_n_lp, sizeof hevc_idr_n_lp));
    static const uint8_t hevc_trail[] = {0, 0, 0, 1, 0x02, 0x01, 0xd0, 0x11};
    CHECK(!qr_hevc_has_irap(hevc_trail, sizeof hevc_trail));
    CHECK(!qr_video_is_key(2, hevc_trail, sizeof hevc_trail));
    static const uint8_t hevc_fill[] = {0, 0, 0, 1, 0x4c, 0x01, 0xff, 0x80};
    CHECK(!qr_hevc_has_irap(hevc_fill, sizeof hevc_fill));
    CHECK(!qr_hevc_has_irap(NULL, 0));
    CHECK(qr_hevc_strip_filler(NULL, 0) == 0);
    /* An H.264 IDR (0x65) read as HEVC is type 50: not IRAP. */
    CHECK(!qr_hevc_has_irap(middle, sizeof middle));
    CHECK(qr_video_is_key(1, middle, sizeof middle));

    if (failures) {
        fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    printf("test_h264: ok\n");
    return 0;
}
