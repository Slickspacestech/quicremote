/*
 * Fuzz target for the protocol decoders. SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * With libFuzzer (clang -fsanitize=fuzzer, or MSVC /fsanitize=fuzzer) it is a
 * normal fuzz target. Built with QR_FUZZ_STANDALONE it is a deterministic smoke
 * fuzzer for CI: it mutates valid messages and random bytes for a fixed number of
 * iterations (run it under AddressSanitizer).
 *
 * Properties checked on every input:
 *   - peek/decode never read outside the input (ASan) and never crash;
 *   - a message that decodes re-encodes to bytes that decode to the same
 *     re-encoding (the encoder is canonical and the two sides agree).
 */
#include "qr_relay.h"
#include "qr_token.h"
#include "qr_wire.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8_t g_out1[QR_MAX_MESSAGE + 16];
static uint8_t g_out2[QR_MAX_MESSAGE + 16];

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    size_t off = 0, total;
    int guard = 0;
    while (off < size && guard++ < 64) {
        int rc = qr_msg_peek(data + off, size - off, &total);
        if (rc != QR_OK) break;
        qr_msg m;
        rc = qr_msg_decode(data + off, total, &m);
        if (rc == QR_OK) {
            qr_writer w1, w2;
            qr_writer_init(&w1, g_out1, sizeof g_out1);
            if (qr_msg_encode(&w1, &m) == QR_OK) {
                qr_msg m2;
                if (qr_msg_decode(g_out1, w1.len, &m2) != QR_OK) abort();
                qr_writer_init(&w2, g_out2, sizeof g_out2);
                if (qr_msg_encode(&w2, &m2) != QR_OK) abort();
                if (w1.len != w2.len || memcmp(g_out1, g_out2, w1.len) != 0) abort();
            }
        }
        off += total;
    }
    qr_audio_packet ap;
    if (qr_audio_packet_decode(data, size, &ap) == QR_OK) { /* round trip, like the messages */
        qr_writer w;
        qr_writer_init(&w, g_out1, sizeof g_out1);
        if (qr_audio_packet_encode(&w, &ap) != QR_OK) abort();
        qr_audio_packet ap2;
        if (qr_audio_packet_decode(g_out1, w.len, &ap2) != QR_OK || ap2.timestamp != ap.timestamp || ap2.packet.n != ap.packet.n)
            abort();
    }
    qr_token tok;
    if (qr_token_parse(data, size, &tok) == QR_OK) {
        if (tok.payload != data || tok.payload_len + QR_TOKEN_SIG_LEN != size || tok.tech.n > QR_TOKEN_MAX_TECH) abort();
        (void)qr_token_check(&tok, QR_TOKEN_VIEWER, tok.device_id, tok.not_before);
    }
    qr_relay_reply r;
    (void)qr_relay_parse_reply(data, size, &r);
    (void)qr_utf8_valid(data, size);
    return 0;
}

#ifdef QR_FUZZ_STANDALONE
static uint64_t g_rng = 0x9e3779b97f4a7c15ull;
static uint64_t rnd(void) {
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 7;
    g_rng ^= g_rng << 17;
    return g_rng;
}

static size_t seed(uint8_t *buf, size_t cap, int which) {
    qr_msg m;
    memset(&m, 0, sizeof m);
    static const char name[] = "Tech \xc3\xa9";
    switch (which % 7) {
    case 0:
        m.type = QR_MSG_HELLO;
        m.u.hello.grant.p = (const uint8_t *)"grant";
        m.u.hello.grant.n = 5;
        m.u.hello.viewer_name.p = (const uint8_t *)name;
        m.u.hello.viewer_name.n = sizeof name - 1;
        break;
    case 1:
        m.type = QR_MSG_WELCOME;
        m.u.welcome.display_count = 2;
        m.u.welcome.displays[0].width = 1920;
        m.u.welcome.displays[1].x = -1920;
        m.u.welcome.displays[1].name.p = (const uint8_t *)name;
        m.u.welcome.displays[1].name.n = sizeof name - 1;
        break;
    case 2:
        m.type = QR_MSG_FRAME;
        m.u.frame.seq = 77;
        m.u.frame.width = 1280;
        break;
    case 3:
        m.type = QR_MSG_SUBSCRIBE;
        m.u.subscribe.max_fps = 30;
        break;
    case 5:
        m.type = QR_MSG_PATHS;
        m.u.paths.attempt = 2;
        m.u.paths.flags = QR_PATHS_READY;
        m.u.paths.path_count = 2;
        m.u.paths.paths[0].kind = QR_PATH_PUBLIC;
        m.u.paths.paths[0].family = 4;
        m.u.paths.paths[0].port = 50000;
        m.u.paths.paths[1].kind = QR_PATH_LAN;
        m.u.paths.paths[1].family = 6;
        m.u.paths.paths[1].port = 1;
        break;
    case 4:
        m.type = QR_MSG_ERROR;
        m.u.error.message.p = (const uint8_t *)"x";
        m.u.error.message.n = 1;
        break;
    default:
        m.type = QR_MSG_PING;
        m.u.ping.timestamp_us = rnd() & QR_VARINT_MAX;
        break;
    }
    qr_writer w;
    qr_writer_init(&w, buf, cap);
    qr_msg_encode(&w, &m);
    return w.len;
}

int main(int argc, char **argv) {
    long iters = argc > 1 ? atol(argv[1]) : 200000;
    static uint8_t buf[4096];
    for (long i = 0; i < iters; i++) {
        size_t n;
        if (i % 4 == 0) {
            n = (size_t)(rnd() % 256);
            for (size_t k = 0; k < n; k++) buf[k] = (uint8_t)rnd();
        } else {
            n = seed(buf, sizeof buf / 2, (int)i);
            int flips = 1 + (int)(rnd() % 4);
            for (int f = 0; f < flips && n; f++) {
                size_t at = (size_t)(rnd() % n);
                switch (rnd() % 4) {
                case 0: buf[at] ^= (uint8_t)(1u << (rnd() % 8)); break;
                case 1: buf[at] = (uint8_t)rnd(); break;
                case 2: n = at; break; /* truncate */
                default: /* duplicate the tail */
                    if (n * 2 < sizeof buf) {
                        memcpy(buf + n, buf, n);
                        n *= 2;
                    }
                    break;
                }
            }
        }
        LLVMFuzzerTestOneInput(buf, n);
    }
    printf("fuzz_protocol: %ld iterations, no failures\n", iters);
    return 0;
}
#endif
