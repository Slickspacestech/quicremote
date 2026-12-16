/* QuicRemote wire protocol v0. SPDX-License-Identifier: AGPL-3.0-or-later */
#include "qr_wire.h"

#include <string.h>

/* ---------------------------------------------------------------- varints */

void qr_reader_init(qr_reader *r, const void *p, size_t n) {
    r->p = (const uint8_t *)p;
    r->n = n;
    r->off = 0;
}

int qr_read_varint(qr_reader *r, uint64_t *out) {
    if (r->off >= r->n) return QR_E_TRUNCATED;
    uint8_t first = r->p[r->off];
    size_t len = (size_t)1 << (first >> 6);
    if (r->n - r->off < len) return QR_E_TRUNCATED;
    uint64_t v = first & 0x3f;
    for (size_t i = 1; i < len; i++) v = (v << 8) | r->p[r->off + i];
    r->off += len;
    *out = v;
    return QR_OK;
}

static int read_bytes(qr_reader *r, size_t n, const uint8_t **out) {
    if (r->n - r->off < n) return QR_E_TRUNCATED;
    *out = r->p + r->off;
    r->off += n;
    return QR_OK;
}

void qr_writer_init(qr_writer *w, void *p, size_t cap) {
    w->p = (uint8_t *)p;
    w->cap = p ? cap : (size_t)-1;
    w->len = 0;
    w->err = QR_OK;
}

size_t qr_varint_len(uint64_t v) {
    if (v <= 63) return 1;
    if (v <= 16383) return 2;
    if (v <= 1073741823) return 4;
    if (v <= QR_VARINT_MAX) return 8;
    return 0;
}

static void put(qr_writer *w, const void *src, size_t n) {
    if (w->err) return;
    if (w->cap - w->len < n) {
        w->err = QR_E_NOSPACE;
        return;
    }
    if (w->p && n) memcpy(w->p + w->len, src, n);
    w->len += n;
}

void qr_write_varint(qr_writer *w, uint64_t v) {
    size_t len = qr_varint_len(v);
    if (!len) {
        if (!w->err) w->err = QR_E_TOO_BIG;
        return;
    }
    uint8_t buf[8];
    for (size_t i = 0; i < len; i++) buf[len - 1 - i] = (uint8_t)(v >> (8 * i));
    buf[0] |= (uint8_t)((len == 1 ? 0 : len == 2 ? 1 : len == 4 ? 2 : 3) << 6);
    put(w, buf, len);
}

static uint64_t zigzag(int64_t v) { return ((uint64_t)v << 1) ^ (uint64_t)(v >> 63); }
static int64_t unzigzag(uint64_t v) { return (int64_t)(v >> 1) ^ -(int64_t)(v & 1); }

/* ------------------------------------------------------------------ UTF-8 */

int qr_utf8_valid(const uint8_t *p, size_t n) {
    size_t i = 0;
    while (i < n) {
        uint8_t c = p[i];
        if (c < 0x80) {
            i++;
            continue;
        }
        size_t len;
        uint32_t cp;
        if ((c & 0xe0) == 0xc0) {
            len = 2;
            cp = c & 0x1f;
        } else if ((c & 0xf0) == 0xe0) {
            len = 3;
            cp = c & 0x0f;
        } else if ((c & 0xf8) == 0xf0) {
            len = 4;
            cp = c & 0x07;
        } else {
            return 0;
        }
        if (n - i < len) return 0;
        for (size_t k = 1; k < len; k++) {
            if ((p[i + k] & 0xc0) != 0x80) return 0;
            cp = (cp << 6) | (p[i + k] & 0x3f);
        }
        if ((len == 2 && cp < 0x80) || (len == 3 && cp < 0x800) || (len == 4 && cp < 0x10000)) return 0; /* overlong */
        if (cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff)) return 0;
        i += len;
    }
    return 1;
}

/* --------------------------------------------------------------- decoding */

#define TRY(x)                \
    do {                      \
        int rc_ = (x);        \
        if (rc_) return rc_;  \
    } while (0)

/* Inside a complete body a short read is malformed, not "need more bytes". */
static int body_err(int rc) { return rc == QR_E_TRUNCATED ? QR_E_INVALID : rc; }

static int rd_u(qr_reader *r, uint64_t *v) { return body_err(qr_read_varint(r, v)); }

/* A field appended after v0's first release: absent in an older sender's message, so 0. */
static int rd_u_opt(qr_reader *r, uint64_t *v) {
    if (r->off == r->n) {
        *v = 0;
        return QR_OK;
    }
    return rd_u(r, v);
}

static int rd_u_max(qr_reader *r, uint64_t *v, uint64_t max) {
    TRY(rd_u(r, v));
    return *v > max ? QR_E_TOO_BIG : QR_OK;
}

/* A choice from a list a later version may extend: a value past the end makes the whole message
   one this side doesn't understand, skipped like an unknown type, rather than malformed. */
static int rd_enum(qr_reader *r, uint64_t *v, uint64_t min, uint64_t max) {
    TRY(rd_u(r, v));
    return (*v < min || *v > max) ? QR_E_UNKNOWN : QR_OK;
}

static int rd_flag(qr_reader *r, uint64_t *v) {
    TRY(rd_u(r, v));
    return *v > 1 ? QR_E_INVALID : QR_OK;
}

static int rd_s(qr_reader *r, int64_t *v) {
    uint64_t u;
    TRY(rd_u(r, &u));
    *v = unzigzag(u);
    return QR_OK;
}

static int rd_blob(qr_reader *r, qr_bytes *b, size_t max) {
    uint64_t len;
    TRY(rd_u(r, &len));
    if (len > max) return QR_E_TOO_BIG;
    TRY(body_err(read_bytes(r, (size_t)len, &b->p)));
    b->n = (size_t)len;
    return QR_OK;
}

static int rd_str(qr_reader *r, qr_bytes *b) {
    TRY(rd_blob(r, b, QR_MAX_STRING));
    return qr_utf8_valid(b->p, b->n) ? QR_OK : QR_E_INVALID;
}

/* The display list of WELCOME and DISPLAYS. */
static int rd_display_list(qr_reader *r, uint32_t *n, qr_display *ds) {
    uint64_t count;
    TRY(rd_u_max(r, &count, QR_MAX_DISPLAYS));
    *n = (uint32_t)count;
    for (uint32_t i = 0; i < *n; i++) {
        qr_display *d = &ds[i];
        TRY(rd_u(r, &d->id));
        TRY(rd_s(r, &d->x));
        TRY(rd_s(r, &d->y));
        TRY(rd_u_max(r, &d->width, QR_MAX_DIMENSION));
        TRY(rd_u_max(r, &d->height, QR_MAX_DIMENSION));
        TRY(rd_u(r, &d->dpi));
        TRY(rd_u_max(r, &d->primary, 1));
        TRY(rd_str(r, &d->name));
    }
    return QR_OK;
}

static int rd_text(qr_reader *r, qr_bytes *b, size_t max) {
    TRY(rd_blob(r, b, max));
    return qr_utf8_valid(b->p, b->n) ? QR_OK : QR_E_INVALID;
}

int qr_msg_peek(const uint8_t *buf, size_t n, size_t *total) {
    qr_reader r;
    uint64_t type, len;
    qr_reader_init(&r, buf, n);
    TRY(qr_read_varint(&r, &type));
    TRY(qr_read_varint(&r, &len));
    if (len > QR_MAX_MESSAGE || r.off + len > QR_MAX_MESSAGE) return QR_E_TOO_BIG;
    if (n - r.off < len) return QR_E_TRUNCATED;
    *total = r.off + (size_t)len;
    return QR_OK;
}

static int decode_body(uint64_t type, qr_reader *r, qr_msg *m) {
    switch (type) {
    case QR_MSG_HELLO: {
        qr_hello *h = &m->u.hello;
        TRY(rd_u(r, &h->version));
        TRY(rd_blob(r, &h->grant, QR_MAX_GRANT));
        TRY(rd_str(r, &h->viewer_name));
        TRY(rd_u(r, &h->caps));
        return QR_OK;
    }
    case QR_MSG_WELCOME: {
        qr_welcome *w = &m->u.welcome;
        const uint8_t *sid;
        TRY(rd_u(r, &w->version));
        TRY(body_err(read_bytes(r, 16, &sid)));
        memcpy(w->session_id, sid, 16);
        TRY(rd_u(r, &w->permissions));
        TRY(rd_display_list(r, &w->display_count, w->displays));
        return rd_u_opt(r, &w->features);
    }
    case QR_MSG_DISPLAYS:
        return rd_display_list(r, &m->u.displays.display_count, m->u.displays.displays);
    case QR_MSG_ERROR:
        TRY(rd_u(r, &m->u.error.code));
        return rd_str(r, &m->u.error.message);
    case QR_MSG_SUBSCRIBE: {
        qr_subscribe *s = &m->u.subscribe;
        TRY(rd_u(r, &s->display_id));
        TRY(rd_u_max(r, &s->max_width, QR_MAX_DIMENSION));
        TRY(rd_u_max(r, &s->max_height, QR_MAX_DIMENSION));
        TRY(rd_u_max(r, &s->max_fps, 1000));
        TRY(rd_u(r, &s->codecs));
        return rd_u_opt(r, &s->mode);
    }
    case QR_MSG_KEYFRAME_REQUEST:
        return rd_u(r, &m->u.keyframe_request.display_id);
    case QR_MSG_BYE:
        return rd_u(r, &m->u.bye.reason);
    case QR_MSG_PING:
    case QR_MSG_PONG:
        TRY(rd_u(r, &m->u.ping.timestamp_us));
        return rd_u_opt(r, &m->u.ping.peer_us);
    case QR_MSG_MOUSE: {
        qr_mouse *mo = &m->u.mouse;
        TRY(rd_u(r, &mo->display_id));
        TRY(rd_enum(r, &mo->action, QR_MOUSE_MOVE, QR_MOUSE_HWHEEL));
        TRY(rd_u_max(r, &mo->x, QR_MAX_DIMENSION));
        TRY(rd_u_max(r, &mo->y, QR_MAX_DIMENSION));
        TRY(rd_enum(r, &mo->button, 0, QR_BUTTON_COUNT - 1));
        TRY(rd_s(r, &mo->delta));
        return (mo->delta < -100000 || mo->delta > 100000) ? QR_E_INVALID : QR_OK;
    }
    case QR_MSG_KEY:
        TRY(rd_u_max(r, &m->u.key.scan, 0x1FF));
        TRY(rd_u_max(r, &m->u.key.vk, 0xFF));
        return rd_flag(r, &m->u.key.down);
    case QR_MSG_TYPE_TEXT:
        TRY(rd_enum(r, &m->u.type_text.mode, 0, QR_TYPE_KEYCODES));
        TRY(rd_u_max(r, &m->u.type_text.interval_ms, 1000));
        return rd_text(r, &m->u.type_text.text, QR_MAX_TYPE_TEXT);
    case QR_MSG_TYPE_ABORT:
    case QR_MSG_SAS:
        return QR_OK;
    case QR_MSG_TYPE_DONE:
        TRY(rd_enum(r, &m->u.type_done.status, 0, QR_TYPED_BUSY));
        return rd_u(r, &m->u.type_done.typed);
    case QR_MSG_NOTICE:
        TRY(rd_enum(r, &m->u.notice.level, 0, QR_NOTICE_WARNING));
        return rd_str(r, &m->u.notice.message);
    case QR_MSG_CURSOR_MODE:
        return rd_flag(r, &m->u.cursor_mode.show);
    case QR_MSG_AUDIO:
        return rd_flag(r, &m->u.audio.on);
    case QR_MSG_AUDIO_STATE:
        TRY(rd_enum(r, &m->u.audio_state.state, QR_AUDIO_OFF, QR_AUDIO_REFUSED));
        return rd_str(r, &m->u.audio_state.message);
    case QR_MSG_PRIVACY:
        return rd_flag(r, &m->u.privacy.on);
    case QR_MSG_PRIVACY_STATE:
        TRY(rd_enum(r, &m->u.privacy_state.state, QR_PRIVACY_OFF, QR_PRIVACY_REFUSED));
        return rd_str(r, &m->u.privacy_state.message);
    case QR_MSG_CURSOR:
        TRY(rd_text(r, &m->u.cursor.shape, 32));
        return rd_flag(r, &m->u.cursor.visible);
    case QR_MSG_FILE_OFFER:
        TRY(rd_u(r, &m->u.file_offer.id));
        TRY(rd_u(r, &m->u.file_offer.size));
        TRY(rd_str(r, &m->u.file_offer.name));
        return m->u.file_offer.name.n ? QR_OK : QR_E_INVALID;
    case QR_MSG_FILE_RESULT:
        TRY(rd_u(r, &m->u.file_result.id));
        TRY(rd_enum(r, &m->u.file_result.status, 0, QR_FILE_CANCELLED));
        return rd_str(r, &m->u.file_result.message);
    case QR_MSG_FILE_CANCEL:
        return rd_u(r, &m->u.file_cancel.id);
    case QR_MSG_FILE_REQUEST:
        return QR_OK;
    case QR_MSG_PATHS: {
        qr_paths *ps = &m->u.paths;
        uint64_t count;
        TRY(rd_u(r, &ps->attempt));
        TRY(rd_u(r, &ps->flags)); /* bits this build doesn't know are ignored */
        TRY(rd_u_max(r, &count, QR_MAX_PATHS));
        ps->path_count = (uint32_t)count;
        for (uint32_t i = 0; i < ps->path_count; i++) {
            qr_path *p = &ps->paths[i];
            qr_bytes a;
            TRY(rd_u(r, &p->kind)); /* a kind this build doesn't know: the reader skips that path */
            TRY(rd_u(r, &p->family));
            TRY(rd_blob(r, &a, 16));
            if (!((p->family == 4 && a.n == 4) || (p->family == 6 && a.n == 16))) return QR_E_INVALID;
            memset(p->addr, 0, sizeof p->addr);
            memcpy(p->addr, a.p, a.n);
            TRY(rd_u_max(r, &p->port, 65535));
            if (!p->port) return QR_E_INVALID;
        }
        return QR_OK;
    }
    case QR_MSG_BULK:
        TRY(rd_enum(r, &m->u.bulk.kind, QR_BULK_CLIPBOARD, QR_BULK_FILE));
        TRY(rd_u(r, &m->u.bulk.id));
        TRY(rd_u(r, &m->u.bulk.format));
        return rd_u(r, &m->u.bulk.offset);
    case QR_MSG_FRAME: {
        qr_frame_header *f = &m->u.frame;
        TRY(rd_u(r, &f->display_id));
        TRY(rd_u(r, &f->seq));
        TRY(rd_u(r, &f->capture_us));
        TRY(rd_u(r, &f->codec));
        TRY(rd_u(r, &f->flags));
        TRY(rd_u_max(r, &f->width, QR_MAX_DIMENSION));
        return rd_u_max(r, &f->height, QR_MAX_DIMENSION);
    }
    default:
        return QR_E_UNKNOWN;
    }
}

int qr_msg_decode(const uint8_t *buf, size_t n, qr_msg *out) {
    size_t total;
    TRY(qr_msg_peek(buf, n, &total));
    if (total != n) return QR_E_INVALID;
    qr_reader r;
    uint64_t type, len;
    qr_reader_init(&r, buf, n);
    TRY(qr_read_varint(&r, &type));
    TRY(qr_read_varint(&r, &len));
    memset(out, 0, sizeof *out);
    out->type = type;
    qr_reader body;
    qr_reader_init(&body, buf + r.off, (size_t)len);
    return decode_body(type, &body, out); /* trailing body bytes are ignored on purpose */
}

/* --------------------------------------------------------------- encoding */

static void wr_blob(qr_writer *w, qr_bytes b, size_t max) {
    if (b.n > max) {
        if (!w->err) w->err = QR_E_TOO_BIG;
        return;
    }
    qr_write_varint(w, b.n);
    put(w, b.p, b.n);
}

static void wr_display_list(qr_writer *w, uint32_t n, const qr_display *ds) {
    qr_write_varint(w, n);
    for (uint32_t i = 0; i < n; i++) {
        const qr_display *d = &ds[i];
        qr_write_varint(w, d->id);
        qr_write_varint(w, zigzag(d->x));
        qr_write_varint(w, zigzag(d->y));
        qr_write_varint(w, d->width);
        qr_write_varint(w, d->height);
        qr_write_varint(w, d->dpi);
        qr_write_varint(w, d->primary);
        wr_blob(w, d->name, QR_MAX_STRING);
    }
}

static void encode_body(qr_writer *w, const qr_msg *m) {
    switch (m->type) {
    case QR_MSG_HELLO:
        qr_write_varint(w, m->u.hello.version);
        wr_blob(w, m->u.hello.grant, QR_MAX_GRANT);
        wr_blob(w, m->u.hello.viewer_name, QR_MAX_STRING);
        qr_write_varint(w, m->u.hello.caps);
        break;
    case QR_MSG_WELCOME: {
        const qr_welcome *wl = &m->u.welcome;
        if (wl->display_count > QR_MAX_DISPLAYS) {
            if (!w->err) w->err = QR_E_TOO_BIG;
            return;
        }
        qr_write_varint(w, wl->version);
        put(w, wl->session_id, 16);
        qr_write_varint(w, wl->permissions);
        wr_display_list(w, wl->display_count, wl->displays);
        qr_write_varint(w, wl->features);
        break;
    }
    case QR_MSG_DISPLAYS:
        if (m->u.displays.display_count > QR_MAX_DISPLAYS) {
            if (!w->err) w->err = QR_E_TOO_BIG;
            return;
        }
        wr_display_list(w, m->u.displays.display_count, m->u.displays.displays);
        break;
    case QR_MSG_ERROR:
        qr_write_varint(w, m->u.error.code);
        wr_blob(w, m->u.error.message, QR_MAX_STRING);
        break;
    case QR_MSG_SUBSCRIBE:
        qr_write_varint(w, m->u.subscribe.display_id);
        qr_write_varint(w, m->u.subscribe.max_width);
        qr_write_varint(w, m->u.subscribe.max_height);
        qr_write_varint(w, m->u.subscribe.max_fps);
        qr_write_varint(w, m->u.subscribe.codecs);
        qr_write_varint(w, m->u.subscribe.mode);
        break;
    case QR_MSG_KEYFRAME_REQUEST:
        qr_write_varint(w, m->u.keyframe_request.display_id);
        break;
    case QR_MSG_BYE:
        qr_write_varint(w, m->u.bye.reason);
        break;
    case QR_MSG_PING:
    case QR_MSG_PONG:
        qr_write_varint(w, m->u.ping.timestamp_us);
        qr_write_varint(w, m->u.ping.peer_us);
        break;
    case QR_MSG_MOUSE:
        qr_write_varint(w, m->u.mouse.display_id);
        qr_write_varint(w, m->u.mouse.action);
        qr_write_varint(w, m->u.mouse.x);
        qr_write_varint(w, m->u.mouse.y);
        qr_write_varint(w, m->u.mouse.button);
        qr_write_varint(w, zigzag(m->u.mouse.delta));
        break;
    case QR_MSG_KEY:
        qr_write_varint(w, m->u.key.scan);
        qr_write_varint(w, m->u.key.vk);
        qr_write_varint(w, m->u.key.down);
        break;
    case QR_MSG_TYPE_TEXT:
        qr_write_varint(w, m->u.type_text.mode);
        qr_write_varint(w, m->u.type_text.interval_ms);
        wr_blob(w, m->u.type_text.text, QR_MAX_TYPE_TEXT);
        break;
    case QR_MSG_TYPE_ABORT:
    case QR_MSG_SAS:
        break;
    case QR_MSG_TYPE_DONE:
        qr_write_varint(w, m->u.type_done.status);
        qr_write_varint(w, m->u.type_done.typed);
        break;
    case QR_MSG_NOTICE:
        qr_write_varint(w, m->u.notice.level);
        wr_blob(w, m->u.notice.message, QR_MAX_STRING);
        break;
    case QR_MSG_CURSOR_MODE:
        qr_write_varint(w, m->u.cursor_mode.show);
        break;
    case QR_MSG_AUDIO:
        qr_write_varint(w, m->u.audio.on);
        break;
    case QR_MSG_AUDIO_STATE:
        qr_write_varint(w, m->u.audio_state.state);
        wr_blob(w, m->u.audio_state.message, QR_MAX_STRING);
        break;
    case QR_MSG_PRIVACY:
        qr_write_varint(w, m->u.privacy.on);
        break;
    case QR_MSG_PRIVACY_STATE:
        qr_write_varint(w, m->u.privacy_state.state);
        wr_blob(w, m->u.privacy_state.message, QR_MAX_STRING);
        break;
    case QR_MSG_CURSOR:
        wr_blob(w, m->u.cursor.shape, 32);
        qr_write_varint(w, m->u.cursor.visible);
        break;
    case QR_MSG_FILE_OFFER:
        qr_write_varint(w, m->u.file_offer.id);
        qr_write_varint(w, m->u.file_offer.size);
        wr_blob(w, m->u.file_offer.name, QR_MAX_STRING);
        break;
    case QR_MSG_FILE_RESULT:
        qr_write_varint(w, m->u.file_result.id);
        qr_write_varint(w, m->u.file_result.status);
        wr_blob(w, m->u.file_result.message, QR_MAX_STRING);
        break;
    case QR_MSG_FILE_CANCEL:
        qr_write_varint(w, m->u.file_cancel.id);
        break;
    case QR_MSG_FILE_REQUEST:
        break;
    case QR_MSG_PATHS: {
        const qr_paths *ps = &m->u.paths;
        if (ps->path_count > QR_MAX_PATHS) {
            if (!w->err) w->err = QR_E_TOO_BIG;
            return;
        }
        qr_write_varint(w, ps->attempt);
        qr_write_varint(w, ps->flags);
        qr_write_varint(w, ps->path_count);
        for (uint32_t i = 0; i < ps->path_count; i++) {
            const qr_path *p = &ps->paths[i];
            qr_bytes a = {p->addr, p->family == 6 ? 16u : 4u};
            qr_write_varint(w, p->kind);
            qr_write_varint(w, p->family);
            wr_blob(w, a, 16);
            qr_write_varint(w, p->port);
        }
        break;
    }
    case QR_MSG_BULK:
        qr_write_varint(w, m->u.bulk.kind);
        qr_write_varint(w, m->u.bulk.id);
        qr_write_varint(w, m->u.bulk.format);
        qr_write_varint(w, m->u.bulk.offset);
        break;
    case QR_MSG_FRAME:
        qr_write_varint(w, m->u.frame.display_id);
        qr_write_varint(w, m->u.frame.seq);
        qr_write_varint(w, m->u.frame.capture_us);
        qr_write_varint(w, m->u.frame.codec);
        qr_write_varint(w, m->u.frame.flags);
        qr_write_varint(w, m->u.frame.width);
        qr_write_varint(w, m->u.frame.height);
        break;
    default:
        if (!w->err) w->err = QR_E_UNKNOWN;
        break;
    }
}

int qr_msg_encode(qr_writer *w, const qr_msg *m) {
    qr_writer count;
    qr_writer_init(&count, NULL, 0);
    encode_body(&count, m);
    if (count.err) {
        if (!w->err) w->err = count.err;
        return w->err;
    }
    size_t total = qr_varint_len(m->type) + qr_varint_len(count.len) + count.len;
    if (!qr_varint_len(m->type) || total > QR_MAX_MESSAGE) {
        if (!w->err) w->err = QR_E_TOO_BIG;
        return w->err;
    }
    qr_write_varint(w, m->type);
    qr_write_varint(w, count.len);
    encode_body(w, m);
    return w->err;
}

/* ---- datagrams ---- */

int qr_audio_packet_encode(qr_writer *w, const qr_audio_packet *a) {
    if (!a->packet.n || a->packet.n > QR_MAX_AUDIO_PACKET) {
        if (!w->err) w->err = QR_E_TOO_BIG;
        return w->err;
    }
    qr_write_varint(w, QR_DGRAM_AUDIO);
    qr_write_varint(w, a->timestamp);
    qr_write_varint(w, a->codec);
    put(w, a->packet.p, a->packet.n);
    return w->err;
}

int qr_audio_packet_decode(const uint8_t *buf, size_t n, qr_audio_packet *out) {
    qr_reader r;
    uint64_t kind, ts;
    qr_reader_init(&r, buf, n);
    TRY(body_err(qr_read_varint(&r, &kind)));
    if (kind != QR_DGRAM_AUDIO) return QR_E_UNKNOWN;
    TRY(rd_u(&r, &ts));
    if (ts > 0xFFFFFFFFull) return QR_E_INVALID;
    TRY(rd_u(&r, &out->codec));
    if (out->codec != QR_AUDIO_OPUS) return QR_E_UNKNOWN;
    out->timestamp = (uint32_t)ts;
    out->packet.p = buf + r.off;
    out->packet.n = n - r.off;
    if (!out->packet.n) return QR_E_INVALID;
    return out->packet.n > QR_MAX_AUDIO_PACKET ? QR_E_TOO_BIG : QR_OK;
}
