/* Platform-signed session tokens. SPDX-License-Identifier: AGPL-3.0-or-later */
#include "qr_token.h"

#include <string.h>

int qr_token_parse(const uint8_t *buf, size_t n, qr_token *out) {
    memset(out, 0, sizeof *out);
    if (!buf || n <= QR_TOKEN_SIG_LEN + 2 || n > QR_TOKEN_MAX_LEN) return QR_E_INVALID;
    const size_t plen = n - QR_TOKEN_SIG_LEN;
    if (buf[0] != 'Q' || buf[1] != 'T') return QR_E_INVALID;
    qr_reader r;
    qr_reader_init(&r, buf + 2, plen - 2);
    if (qr_read_varint(&r, &out->version) != QR_OK) return QR_E_INVALID;
    if (out->version != QR_TOKEN_VERSION) return out->version > QR_TOKEN_VERSION ? QR_E_UNKNOWN : QR_E_INVALID;
    if (qr_read_varint(&r, &out->kind) != QR_OK) return QR_E_INVALID;
    if (r.n - r.off < sizeof out->session) return QR_E_INVALID;
    memcpy(out->session, r.p + r.off, sizeof out->session);
    r.off += sizeof out->session;
    uint64_t techLen = 0;
    if (qr_read_varint(&r, &out->device_id) != QR_OK || qr_read_varint(&r, &out->permissions) != QR_OK ||
        qr_read_varint(&r, &out->approval) != QR_OK || qr_read_varint(&r, &out->not_before) != QR_OK ||
        qr_read_varint(&r, &out->expires) != QR_OK || qr_read_varint(&r, &techLen) != QR_OK)
        return QR_E_INVALID;
    if (techLen > QR_TOKEN_MAX_TECH || techLen > r.n - r.off) return QR_E_INVALID;
    out->tech.p = r.p + r.off;
    out->tech.n = (size_t)techLen;
    if (!qr_utf8_valid(out->tech.p, out->tech.n)) return QR_E_INVALID;
    r.off += (size_t)techLen;
    if (r.off < r.n) { /* org, from platforms that send it */
        uint64_t orgLen = 0;
        if (qr_read_varint(&r, &orgLen) != QR_OK || orgLen > QR_TOKEN_MAX_ORG || orgLen > r.n - r.off) return QR_E_INVALID;
        out->org.p = r.p + r.off;
        out->org.n = (size_t)orgLen;
        if (!qr_utf8_valid(out->org.p, out->org.n)) return QR_E_INVALID;
        r.off += (size_t)orgLen;
    }
    if (out->approval > QR_APPROVAL_ASK || out->expires <= out->not_before) return QR_E_INVALID;
    /* Anything after org: a later platform's fields, signed but not ours to read. */
    out->payload = buf;
    out->payload_len = plen;
    out->sig = buf + plen;
    return QR_OK;
}

const char *qr_token_check(const qr_token *t, uint64_t kind, uint64_t device_id, uint64_t now) {
    if (t->kind != kind) return kind == QR_TOKEN_VIEWER ? "not a viewer token" : "not a host token";
    if (t->device_id != device_id) return "the token is for another PC";
    if (now + QR_TOKEN_SKEW_S < t->not_before) return "the token is not valid yet (check the PC's clock)";
    if (now >= t->expires + QR_TOKEN_SKEW_S) return "the token has expired";
    return NULL;
}
