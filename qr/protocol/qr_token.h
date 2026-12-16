/* Platform-signed session tokens for QuicRemote. SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The platform (Brightpass) signs a token for each session with an ECDSA P-256 key; the host
 * knows the public key(s) and accepts a session only with a token for its own device.
 *
 *   token     = payload || signature
 *   payload   = "QT" | version | kind | session (16 bytes) | device_id | permissions | approval
 *               | not_before | expires | tech [| org]
 *   signature = ECDSA P-256 over SHA-256(payload): r || s, 32 bytes each, big-endian (IEEE P1363,
 *               what CNG verifies; Erlang's :crypto.sign gives DER, which the platform converts)
 *
 * Numbers are varints (QUIC encoding, as on the wire); tech and org are a varint length and
 * UTF-8 (at most QR_TOKEN_MAX_TECH / QR_TOKEN_MAX_ORG bytes). org, the technician's own MSP (the
 * PC shows "Name from Org"), is optional: a payload that ends after tech has none. not_before and
 * expires are Unix seconds. A payload may carry more fields after org (a later version of the
 * platform): they are covered by the signature and ignored here. A higher version is refused
 * (QR_E_UNKNOWN), never guessed at.
 *
 * Kinds: a VIEWER token is what the viewer sends in HELLO's grant; a HOST token is what the
 * agent hands the host to start listening for that session (single use, short start window).
 * Vectors signed by Erlang's :crypto: qr/tests/token_vectors.h (gen_token_vectors.exs).
 */
#ifndef QR_TOKEN_H
#define QR_TOKEN_H

#include "qr_wire.h"

#ifdef __cplusplus
extern "C" {
#endif

#define QR_TOKEN_VERSION 1u
#define QR_TOKEN_SIG_LEN 64u
#define QR_TOKEN_MAX_LEN 1024u
#define QR_TOKEN_MAX_TECH 128u
#define QR_TOKEN_MAX_ORG 128u
#define QR_TOKEN_SKEW_S 60u /* clock difference allowed between the platform and the PC */

enum { QR_TOKEN_VIEWER = 1, QR_TOKEN_HOST = 2 };
enum { QR_APPROVAL_UNATTENDED = 0, QR_APPROVAL_ASK = 1 };

typedef struct {
    uint64_t version;
    uint64_t kind;        /* QR_TOKEN_x */
    uint8_t session[16];  /* the platform's session id */
    uint64_t device_id;   /* the platform's id for the PC */
    uint64_t permissions; /* QR_PERM_x the technician gets */
    uint64_t approval;    /* QR_APPROVAL_x */
    uint64_t not_before;  /* Unix seconds */
    uint64_t expires;     /* Unix seconds */
    qr_bytes tech;        /* the technician's name, UTF-8, shown on the PC */
    qr_bytes org;         /* the technician's MSP, UTF-8, shown on the PC; may be empty */
    const uint8_t *payload; /* what the signature covers (points into the token) */
    size_t payload_len;
    const uint8_t *sig;     /* QR_TOKEN_SIG_LEN bytes */
} qr_token;

/* Splits and decodes a token. QR_OK, QR_E_UNKNOWN (a version this build doesn't know) or
 * QR_E_INVALID. The signature is not checked here (the host does that with CNG). */
int qr_token_parse(const uint8_t *buf, size_t n, qr_token *out);

/* The claims: kind, device and time (now = Unix seconds). NULL when they hold, else why not
 * (a static string, for the log and the ERROR sent back). */
const char *qr_token_check(const qr_token *t, uint64_t kind, uint64_t device_id, uint64_t now);

#ifdef __cplusplus
}
#endif
#endif
