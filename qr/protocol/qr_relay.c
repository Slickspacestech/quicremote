/* Relay BIND framing. SPDX-License-Identifier: AGPL-3.0-or-later */
#include "qr_relay.h"

#include <string.h>

static const uint8_t kMagic[3] = {0x00, 0x51, 0x52};

int qr_relay_is_control(const uint8_t *buf, size_t n) {
    return n >= 4 && memcmp(buf, kMagic, 3) == 0;
}

int qr_relay_build_bind(uint8_t out[QR_RELAY_BIND_LEN], const uint8_t nonce[8], const uint8_t *token,
                        size_t token_len) {
    if (!out || !nonce || !token || token_len != QR_RELAY_TOKEN_LEN) return -1;
    memcpy(out, kMagic, 3);
    out[3] = QR_RELAY_BIND;
    memcpy(out + 4, nonce, 8);
    memcpy(out + 12, token, QR_RELAY_TOKEN_LEN);
    return 0;
}

int qr_relay_parse_reply(const uint8_t *buf, size_t n, qr_relay_reply *out) {
    if (!buf || !out || !qr_relay_is_control(buf, n)) return -1;
    memset(out, 0, sizeof *out);
    out->kind = buf[3];
    if (buf[3] == QR_RELAY_BOUND && n == QR_RELAY_BOUND_LEN) {
        memcpy(out->nonce, buf + 4, 8);
        memcpy(out->session_id, buf + 12, 16);
        out->role = buf[28];
        out->peer_bound = buf[29];
        return 0;
    }
    if (buf[3] == QR_RELAY_REJECT && n == QR_RELAY_REJECT_LEN) {
        memcpy(out->nonce, buf + 4, 8);
        out->code = buf[12];
        return 0;
    }
    return -1;
}
