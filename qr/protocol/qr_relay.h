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
 *   PROBE   00 51 52 04 | nonce(8) | token(58)                                  end -> relay
 *   SEEN    00 51 52 05 | nonce(8) | family(1) | addr(16) | port(2)              relay -> end
 *   PUNCH   00 51 52 06 | nonce(8)                                               end -> end
 *
 * The token is opaque here: the platform mints it, the relay checks it.
 *
 * PROBE asks where the relay sees the socket it came from (for a direct connection, qr_wire.h
 * PATHS): SEEN answers with that address (family 4 or 6, IPv4 in the first 4 bytes of addr,
 * the rest zero; port big-endian), REJECT with a bad token. It registers nothing. Either role's
 * token will do, and one that expired up to a day ago too: a direct path is tried during the
 * session, long after its tokens' few minutes. SEEN is smaller than PROBE, so it can't amplify.
 * A relay that doesn't know PROBE never answers it, and the session stays relayed.
 *
 * PUNCH goes from an end's fresh port straight to the other end's addresses, to open its own NAT
 * and firewall to their replies; nobody answers it. If one reaches a QUIC socket, its first byte
 * says it isn't QUIC and it is dropped.
 *
 * TCP legs (build 29). Some networks mangle UDP: one Wi-Fi driver merges back-to-back datagrams
 * of one flow (receive segment coalescing applied to UDP) and hands the socket one datagram
 * holding several QUIC packets, which QUIC drops (a short header carries no length). An end can
 * also reach the relay over TCP on the same port number, as a stream of frames:
 *
 *   frame = length(2, big-endian, 1..65535) | datagram(length)
 *
 * The first frame is a BIND, answered by a framed BOUND or REJECT (the relay closes after a
 * REJECT); every later frame is a datagram, forwarded like one from a UDP source. A role may hold
 * a UDP address and a TCP leg at once: the relay sends to it over the leg it last sent a data
 * packet on (the TCP leg if it has no UDP address), so an end moves to TCP just by sending
 * through it. QuicRemote's viewer binds its TCP leg at the start, while the token is fresh, and
 * moves to it when a datagram from the relay is bigger than any single one could be
 * (QR_RELAY_MAX_DATAGRAM): see qr_relay_proxy.h.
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
#define QR_RELAY_PROBE_LEN QR_RELAY_BIND_LEN
#define QR_RELAY_SEEN_LEN (4u + 8u + 1u + 16u + 2u)
#define QR_RELAY_PUNCH_LEN (4u + 8u)
/* No datagram the relay forwards is bigger: one from it that is was merged on the way in. */
#define QR_RELAY_MAX_DATAGRAM 1500u

enum { QR_RELAY_BIND = 0x01, QR_RELAY_BOUND = 0x02, QR_RELAY_REJECT = 0x03, QR_RELAY_PROBE = 0x04, QR_RELAY_SEEN = 0x05, QR_RELAY_PUNCH = 0x06 };
enum { QR_RELAY_ROLE_HOST = 0x01, QR_RELAY_ROLE_VIEWER = 0x02 };
enum { QR_RELAY_REJECT_BAD_TOKEN = 1, QR_RELAY_REJECT_EXPIRED = 2, QR_RELAY_REJECT_FULL = 3 };

typedef struct {
    uint8_t kind; /* QR_RELAY_BOUND, QR_RELAY_REJECT or QR_RELAY_SEEN */
    uint8_t nonce[8];
    uint8_t session_id[16]; /* BOUND */
    uint8_t role;           /* BOUND */
    uint8_t peer_bound;     /* BOUND: the other end is registered too */
    uint8_t code;           /* REJECT */
    uint8_t family;         /* SEEN: 4 or 6 */
    uint8_t addr[16];       /* SEEN */
    uint16_t port;          /* SEEN, host order */
} qr_relay_reply;

/* Is this datagram relay control traffic (never QUIC)? */
int qr_relay_is_control(const uint8_t *buf, size_t n);

/* Writes QR_RELAY_BIND_LEN bytes. token_len must be QR_RELAY_TOKEN_LEN. Returns 0 or -1. */
int qr_relay_build_bind(uint8_t out[QR_RELAY_BIND_LEN], const uint8_t nonce[8], const uint8_t *token,
                        size_t token_len);

/* Writes QR_RELAY_PROBE_LEN bytes, as build_bind. */
int qr_relay_build_probe(uint8_t out[QR_RELAY_PROBE_LEN], const uint8_t nonce[8], const uint8_t *token,
                         size_t token_len);

/* Writes QR_RELAY_PUNCH_LEN bytes. */
void qr_relay_build_punch(uint8_t out[QR_RELAY_PUNCH_LEN], const uint8_t nonce[8]);

/* Parses a BOUND, REJECT or SEEN. Returns 0, or -1 for anything else (a SEEN of another family). */
int qr_relay_parse_reply(const uint8_t *buf, size_t n, qr_relay_reply *out);

#ifdef __cplusplus
}
#endif
