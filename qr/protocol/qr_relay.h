/*
 * Relay registration (BIND) framing. SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The relay forwards raw QUIC datagrams between the two ends of a session and
 * routes them by source address, so each end registers the local UDP port its
 * QUIC stack will use: it sends BIND from that port, waits for BOUND, closes its
 * socket and lets msquic bind the same port. Everything after that is plain QUIC.
 *
 * Control packets start with 0x00 'Q' 'R'. A QUIC packet always has the fixed
 * bit (0x40) set in its first byte (RFC 9000; QuicRemote never enables
 * grease_quic_bit), so the relay can never mistake one for the other.
 *
 *   BIND    00 51 52 01 | nonce(8) | token(58)                                  end -> relay
 *   BOUND   00 51 52 02 | nonce(8) | session_id(16) | role(1) | peer_bound(1)    relay -> end
 *   REJECT  00 51 52 03 | nonce(8) | code(1)                                     relay -> end
 *
 * The token is opaque here: the platform mints it, the relay checks it.
 */
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define QR_RELAY_TOKEN_LEN 58u
#define QR_RELAY_BIND_LEN (4u + 8u + QR_RELAY_TOKEN_LEN)
#define QR_RELAY_BOUND_LEN (4u + 8u + 16u + 1u + 1u)
#define QR_RELAY_REJECT_LEN (4u + 8u + 1u)

enum { QR_RELAY_BIND = 0x01, QR_RELAY_BOUND = 0x02, QR_RELAY_REJECT = 0x03 };
enum { QR_RELAY_ROLE_HOST = 0x01, QR_RELAY_ROLE_VIEWER = 0x02 };
enum { QR_RELAY_REJECT_BAD_TOKEN = 1, QR_RELAY_REJECT_EXPIRED = 2, QR_RELAY_REJECT_FULL = 3 };

typedef struct {
    uint8_t kind; /* QR_RELAY_BOUND or QR_RELAY_REJECT */
    uint8_t nonce[8];
    uint8_t session_id[16]; /* BOUND */
    uint8_t role;           /* BOUND */
    uint8_t peer_bound;     /* BOUND: the other end is registered too */
    uint8_t code;           /* REJECT */
} qr_relay_reply;

/* Is this datagram relay control traffic (never QUIC)? */
int qr_relay_is_control(const uint8_t *buf, size_t n);

/* Writes QR_RELAY_BIND_LEN bytes. token_len must be QR_RELAY_TOKEN_LEN. Returns 0 or -1. */
int qr_relay_build_bind(uint8_t out[QR_RELAY_BIND_LEN], const uint8_t nonce[8], const uint8_t *token,
                        size_t token_len);

/* Parses a BOUND or REJECT. Returns 0, or -1 for anything else. */
int qr_relay_parse_reply(const uint8_t *buf, size_t n, qr_relay_reply *out);

#ifdef __cplusplus
}
#endif
