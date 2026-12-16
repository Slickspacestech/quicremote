/* Unit tests for qr/protocol. SPDX-License-Identifier: AGPL-3.0-or-later */
#include "qr_relay.h"
#include "qr_wire.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
#define CHECK(c)                                                         \
    do {                                                                 \
        if (!(c)) {                                                      \
            fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #c); \
            failures++;                                                  \
        }                                                                \
    } while (0)

static qr_bytes S(const char *s) {
    qr_bytes b = {(const uint8_t *)s, strlen(s)};
    return b;
}

static int bytes_eq(qr_bytes a, const char *s) { return a.n == strlen(s) && memcmp(a.p, s, a.n) == 0; }

static size_t encode(const qr_msg *m, uint8_t *buf, size_t cap) {
    qr_writer w;
    qr_writer_init(&w, buf, cap);
    int rc = qr_msg_encode(&w, m);
    CHECK(rc == QR_OK);
    return w.len;
}

/* Every strict prefix of a complete message must read as "need more bytes". */
static void check_prefixes(const uint8_t *buf, size_t n) {
    for (size_t k = 0; k < n; k++) {
        size_t total = 0;
        CHECK(qr_msg_peek(buf, k, &total) == QR_E_TRUNCATED);
    }
    size_t total = 0;
    CHECK(qr_msg_peek(buf, n, &total) == QR_OK && total == n);
}

static void test_varint(void) {
    static const struct {
        uint64_t v;
        size_t len;
    } cases[] = {{0, 1}, {63, 1}, {64, 2}, {16383, 2}, {16384, 4}, {1073741823, 4}, {1073741824, 8}, {QR_VARINT_MAX, 8}};
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        uint8_t buf[8];
        qr_writer w;
        qr_writer_init(&w, buf, sizeof buf);
        qr_write_varint(&w, cases[i].v);
        CHECK(w.err == QR_OK && w.len == cases[i].len);
        qr_reader r;
        uint64_t back = 0;
        qr_reader_init(&r, buf, w.len);
        CHECK(qr_read_varint(&r, &back) == QR_OK && back == cases[i].v && r.off == w.len);
        qr_reader_init(&r, buf, w.len - 1);
        CHECK(qr_read_varint(&r, &back) == QR_E_TRUNCATED);
    }
    /* RFC 9000 appendix A.1 examples */
    {
        const uint8_t ex[] = {0xc2, 0x19, 0x7c, 0x5e, 0xff, 0x14, 0xe8, 0x8c};
        qr_reader r;
        uint64_t v;
        qr_reader_init(&r, ex, sizeof ex);
        CHECK(qr_read_varint(&r, &v) == QR_OK && v == 151288809941952652ull);
        const uint8_t ex2[] = {0x9d, 0x7f, 0x3e, 0x7d};
        qr_reader_init(&r, ex2, sizeof ex2);
        CHECK(qr_read_varint(&r, &v) == QR_OK && v == 494878333);
        const uint8_t ex3[] = {0x7b, 0xbd};
        qr_reader_init(&r, ex3, sizeof ex3);
        CHECK(qr_read_varint(&r, &v) == QR_OK && v == 15293);
    }
    uint8_t buf[8];
    qr_writer w;
    qr_writer_init(&w, buf, sizeof buf);
    qr_write_varint(&w, QR_VARINT_MAX + 1);
    CHECK(w.err == QR_E_TOO_BIG);
    qr_writer_init(&w, buf, 1);
    qr_write_varint(&w, 64);
    CHECK(w.err == QR_E_NOSPACE);
}

static void test_utf8(void) {
    CHECK(qr_utf8_valid((const uint8_t *)"plain", 5));
    CHECK(qr_utf8_valid((const uint8_t *)"caf\xc3\xa9 \xe6\x97\xa5 \xf0\x9f\x98\x80", 14));
    CHECK(!qr_utf8_valid((const uint8_t *)"\xc0\xaf", 2));         /* overlong */
    CHECK(!qr_utf8_valid((const uint8_t *)"\xed\xa0\x80", 3));     /* surrogate */
    CHECK(!qr_utf8_valid((const uint8_t *)"\xf4\x90\x80\x80", 4)); /* > U+10FFFF */
    CHECK(!qr_utf8_valid((const uint8_t *)"\xe6\x97", 2));         /* truncated */
    CHECK(!qr_utf8_valid((const uint8_t *)"\xff", 1));
}

static void test_hello_roundtrip(void) {
    uint8_t buf[512];
    qr_msg m;
    memset(&m, 0, sizeof m);
    m.type = QR_MSG_HELLO;
    m.u.hello.version = QR_PROTO_VERSION;
    m.u.hello.grant = S("grant-bytes");
    m.u.hello.viewer_name = S("Sam (tech)");
    m.u.hello.caps = 7;
    size_t n = encode(&m, buf, sizeof buf);
    check_prefixes(buf, n);
    qr_msg d;
    CHECK(qr_msg_decode(buf, n, &d) == QR_OK);
    CHECK(d.type == QR_MSG_HELLO && d.u.hello.version == 0 && d.u.hello.caps == 7);
    CHECK(bytes_eq(d.u.hello.grant, "grant-bytes") && bytes_eq(d.u.hello.viewer_name, "Sam (tech)"));
}

static void test_welcome_roundtrip(void) {
    uint8_t buf[2048];
    qr_msg m;
    memset(&m, 0, sizeof m);
    m.type = QR_MSG_WELCOME;
    for (int i = 0; i < 16; i++) m.u.welcome.session_id[i] = (uint8_t)(0xa0 + i);
    m.u.welcome.permissions = QR_PERM_VIEW | QR_PERM_KEYPASTE;
    m.u.welcome.display_count = 3;
    const char *names[3] = {"DELL U2720Q", "Built-in", "\xe6\x98\xbe\xe7\xa4\xba"};
    for (uint32_t i = 0; i < 3; i++) {
        qr_display *d = &m.u.welcome.displays[i];
        d->id = 100 + i;
        d->x = (int64_t)i * -2560;
        d->y = i == 2 ? -1440 : 0;
        d->width = 2560;
        d->height = 1440;
        d->dpi = 96 + 48 * i;
        d->primary = i == 0;
        d->name = S(names[i]);
    }
    m.u.welcome.features = QR_FEATURE_DISPLAYS;
    size_t n = encode(&m, buf, sizeof buf);
    check_prefixes(buf, n);
    qr_msg d;
    CHECK(qr_msg_decode(buf, n, &d) == QR_OK);
    CHECK(d.type == QR_MSG_WELCOME && d.u.welcome.display_count == 3);
    CHECK(memcmp(d.u.welcome.session_id, m.u.welcome.session_id, 16) == 0);
    CHECK(d.u.welcome.permissions == (QR_PERM_VIEW | QR_PERM_KEYPASTE));
    CHECK(d.u.welcome.displays[1].x == -2560 && d.u.welcome.displays[2].y == -1440);
    CHECK(d.u.welcome.displays[2].dpi == 192 && d.u.welcome.displays[0].primary == 1);
    CHECK(bytes_eq(d.u.welcome.displays[2].name, names[2]));
    CHECK(d.u.welcome.features == QR_FEATURE_DISPLAYS);
}

static void test_small_messages(void) {
    uint8_t buf[256];
    qr_msg m, d;
    uint64_t types[] = {QR_MSG_SUBSCRIBE, QR_MSG_KEYFRAME_REQUEST, QR_MSG_BYE, QR_MSG_PING, QR_MSG_PONG, QR_MSG_FRAME, QR_MSG_ERROR};
    for (size_t i = 0; i < sizeof types / sizeof types[0]; i++) {
        memset(&m, 0, sizeof m);
        m.type = types[i];
        switch (m.type) {
        case QR_MSG_SUBSCRIBE:
            m.u.subscribe.display_id = 2;
            m.u.subscribe.max_width = 1920;
            m.u.subscribe.max_height = 1080;
            m.u.subscribe.max_fps = 60;
            m.u.subscribe.codecs = (1u << QR_CODEC_H264) | (1u << QR_CODEC_HEVC);
            m.u.subscribe.mode = QR_SUBSCRIBE_ADD;
            break;
        case QR_MSG_KEYFRAME_REQUEST: m.u.keyframe_request.display_id = 9; break;
        case QR_MSG_BYE: m.u.bye.reason = 3; break;
        case QR_MSG_PING:
        case QR_MSG_PONG:
            m.u.ping.timestamp_us = 1734240000123456ull;
            m.u.ping.peer_us = types[i] == QR_MSG_PONG ? 987654321ull : 0;
            break;
        case QR_MSG_FRAME:
            m.u.frame.display_id = 1;
            m.u.frame.seq = 123456;
            m.u.frame.capture_us = 99;
            m.u.frame.codec = QR_CODEC_HEVC;
            m.u.frame.flags = QR_FRAME_KEY;
            m.u.frame.width = 3840;
            m.u.frame.height = 2160;
            break;
        case QR_MSG_ERROR:
            m.u.error.code = QR_ERR_GRANT;
            m.u.error.message = S("grant expired");
            break;
        }
        size_t n = encode(&m, buf, sizeof buf);
        check_prefixes(buf, n);
        CHECK(qr_msg_decode(buf, n, &d) == QR_OK && d.type == m.type);
        if (m.type == QR_MSG_SUBSCRIBE) CHECK(memcmp(&d.u.subscribe, &m.u.subscribe, sizeof m.u.subscribe) == 0);
        if (m.type == QR_MSG_FRAME) CHECK(memcmp(&d.u.frame, &m.u.frame, sizeof m.u.frame) == 0);
        if (m.type == QR_MSG_PING) CHECK(d.u.ping.timestamp_us == 1734240000123456ull);
        if (m.type == QR_MSG_PONG) CHECK(d.u.ping.peer_us == 987654321ull);
        if (m.type == QR_MSG_ERROR) CHECK(d.u.error.code == QR_ERR_GRANT && bytes_eq(d.u.error.message, "grant expired"));
    }
}

static void test_input_messages(void) {
    uint8_t buf[256];
    qr_msg m, d;
    uint64_t types[] = {QR_MSG_MOUSE, QR_MSG_KEY, QR_MSG_TYPE_TEXT, QR_MSG_TYPE_ABORT, QR_MSG_TYPE_DONE,
                        QR_MSG_SAS, QR_MSG_NOTICE, QR_MSG_CURSOR_MODE, QR_MSG_CURSOR};
    for (size_t i = 0; i < sizeof types / sizeof types[0]; i++) {
        memset(&m, 0, sizeof m);
        m.type = types[i];
        switch (m.type) {
        case QR_MSG_MOUSE:
            m.u.mouse.display_id = 2;
            m.u.mouse.action = QR_MOUSE_WHEEL;
            m.u.mouse.x = 2559;
            m.u.mouse.y = 1439;
            m.u.mouse.button = QR_BUTTON_X2;
            m.u.mouse.delta = -240;
            break;
        case QR_MSG_KEY:
            m.u.key.scan = 0x15b; /* left Windows key, E0-extended */
            m.u.key.vk = 0x5b;
            m.u.key.down = 1;
            break;
        case QR_MSG_TYPE_TEXT:
            m.u.type_text.mode = QR_TYPE_KEYCODES;
            m.u.type_text.interval_ms = 20;
            m.u.type_text.text = S("P@ss w\xc3\xb6rd\n");
            break;
        case QR_MSG_TYPE_DONE:
            m.u.type_done.status = QR_TYPED_STOPPED;
            m.u.type_done.typed = 41;
            break;
        case QR_MSG_NOTICE:
            m.u.notice.level = QR_NOTICE_WARNING;
            m.u.notice.message = S("Ctrl+Alt+Del needs the host to run as SYSTEM");
            break;
        case QR_MSG_CURSOR_MODE: m.u.cursor_mode.show = 1; break;
        case QR_MSG_CURSOR:
            m.u.cursor.shape = S("ew-resize");
            m.u.cursor.visible = 1;
            break;
        }
        size_t n = encode(&m, buf, sizeof buf);
        check_prefixes(buf, n);
        CHECK(qr_msg_decode(buf, n, &d) == QR_OK && d.type == m.type);
        if (m.type == QR_MSG_MOUSE) CHECK(memcmp(&d.u.mouse, &m.u.mouse, sizeof m.u.mouse) == 0);
        if (m.type == QR_MSG_KEY) CHECK(memcmp(&d.u.key, &m.u.key, sizeof m.u.key) == 0);
        if (m.type == QR_MSG_TYPE_TEXT)
            CHECK(d.u.type_text.mode == QR_TYPE_KEYCODES && d.u.type_text.interval_ms == 20 &&
                  bytes_eq(d.u.type_text.text, "P@ss w\xc3\xb6rd\n"));
        if (m.type == QR_MSG_TYPE_DONE) CHECK(d.u.type_done.status == QR_TYPED_STOPPED && d.u.type_done.typed == 41);
        if (m.type == QR_MSG_NOTICE)
            CHECK(d.u.notice.level == QR_NOTICE_WARNING &&
                  bytes_eq(d.u.notice.message, "Ctrl+Alt+Del needs the host to run as SYSTEM"));
        if (m.type == QR_MSG_CURSOR_MODE) CHECK(d.u.cursor_mode.show == 1);
        if (m.type == QR_MSG_CURSOR) CHECK(bytes_eq(d.u.cursor.shape, "ew-resize") && d.u.cursor.visible == 1);
    }

    /* A choice a later version added (mouse action 9, button 5) makes the message skippable;
       a broken flag or an out-of-range number is malformed. Neither is ever clamped. */
    const uint8_t new_action[] = {QR_MSG_MOUSE, 0x06, 0x00, 0x09, 0x00, 0x00, 0x00, 0x00};
    CHECK(qr_msg_decode(new_action, sizeof new_action, &d) == QR_E_UNKNOWN);
    const uint8_t new_button[] = {QR_MSG_MOUSE, 0x06, 0x00, 0x02, 0x00, 0x00, 0x05, 0x00};
    CHECK(qr_msg_decode(new_button, sizeof new_button, &d) == QR_E_UNKNOWN);
    const uint8_t bad_down[] = {QR_MSG_KEY, 0x03, 0x1e, 0x00, 0x02};
    CHECK(qr_msg_decode(bad_down, sizeof bad_down, &d) == QR_E_INVALID);
    const uint8_t slow_typing[] = {QR_MSG_TYPE_TEXT, 0x05, 0x00, 0x44, 0x00, 0x01, 'a'}; /* 1024 ms */
    CHECK(qr_msg_decode(slow_typing, sizeof slow_typing, &d) == QR_E_TOO_BIG);
    const uint8_t huge_wheel[] = {QR_MSG_MOUSE, 0x09, 0x00, 0x04, 0x00, 0x00, 0x00, 0x80, 0x0f, 0x42, 0x40};
    CHECK(qr_msg_decode(huge_wheel, sizeof huge_wheel, &d) == QR_E_INVALID);
    const uint8_t bad_utf8[] = {QR_MSG_TYPE_TEXT, 0x05, 0x00, 0x00, 0x02, 0xc0, 0xaf};
    CHECK(qr_msg_decode(bad_utf8, sizeof bad_utf8, &d) == QR_E_INVALID);

    /* A paste of the largest allowed size fits in one message; one byte more does not encode. */
    static uint8_t text[QR_MAX_TYPE_TEXT + 1];
    memset(text, 'x', sizeof text);
    static uint8_t big[QR_MAX_MESSAGE];
    memset(&m, 0, sizeof m);
    m.type = QR_MSG_TYPE_TEXT;
    m.u.type_text.text.p = text;
    m.u.type_text.text.n = QR_MAX_TYPE_TEXT;
    size_t n = encode(&m, big, sizeof big);
    CHECK(qr_msg_decode(big, n, &d) == QR_OK && d.u.type_text.text.n == QR_MAX_TYPE_TEXT);
    m.u.type_text.text.n = QR_MAX_TYPE_TEXT + 1;
    qr_writer w;
    qr_writer_init(&w, big, sizeof big);
    CHECK(qr_msg_encode(&w, &m) == QR_E_TOO_BIG);
}

static void test_file_messages(void) {
    uint8_t buf[256];
    qr_msg m, d;
    uint64_t types[] = {QR_MSG_FILE_OFFER, QR_MSG_FILE_RESULT, QR_MSG_FILE_CANCEL, QR_MSG_FILE_REQUEST, QR_MSG_BULK};
    for (size_t i = 0; i < sizeof types / sizeof types[0]; i++) {
        memset(&m, 0, sizeof m);
        m.type = types[i];
        switch (m.type) {
        case QR_MSG_FILE_OFFER:
            m.u.file_offer.id = 7;
            m.u.file_offer.size = 5000000000ull;
            m.u.file_offer.name = S("logs/caf\xc3\xa9.txt");
            break;
        case QR_MSG_FILE_RESULT:
            m.u.file_result.id = 7;
            m.u.file_result.status = QR_FILE_SAVED;
            m.u.file_result.message = S("C:\\Users\\a\\Downloads\\x.txt");
            break;
        case QR_MSG_FILE_CANCEL: m.u.file_cancel.id = 9; break;
        case QR_MSG_BULK:
            m.u.bulk.kind = QR_BULK_FILE;
            m.u.bulk.id = 7;
            m.u.bulk.offset = 4194304ull * 900;
            break;
        }
        size_t n = encode(&m, buf, sizeof buf);
        check_prefixes(buf, n);
        CHECK(qr_msg_decode(buf, n, &d) == QR_OK && d.type == m.type);
        if (m.type == QR_MSG_FILE_OFFER)
            CHECK(d.u.file_offer.id == 7 && d.u.file_offer.size == 5000000000ull && bytes_eq(d.u.file_offer.name, "logs/caf\xc3\xa9.txt"));
        if (m.type == QR_MSG_FILE_RESULT) CHECK(d.u.file_result.status == QR_FILE_SAVED && d.u.file_result.message.n > 0);
        if (m.type == QR_MSG_FILE_CANCEL) CHECK(d.u.file_cancel.id == 9);
        if (m.type == QR_MSG_BULK) CHECK(memcmp(&d.u.bulk, &m.u.bulk, sizeof m.u.bulk) == 0);
    }
    /* An offer with no name is malformed; a bulk kind from a later version is skippable. */
    const uint8_t no_name[] = {QR_MSG_FILE_OFFER, 0x03, 0x01, 0x05, 0x00};
    CHECK(qr_msg_decode(no_name, sizeof no_name, &d) == QR_E_INVALID);
    const uint8_t new_kind[] = {0x40, QR_MSG_BULK, 0x04, 0x09, 0x01, 0x00, 0x00}; /* type 0x41 takes two bytes */
    CHECK(qr_msg_decode(new_kind, sizeof new_kind, &d) == QR_E_UNKNOWN);
}

static void test_stream_of_messages(void) {
    /* Several messages back to back, consumed with peek + decode. */
    uint8_t buf[512];
    qr_writer w;
    qr_writer_init(&w, buf, sizeof buf);
    qr_msg m;
    for (uint64_t i = 0; i < 5; i++) {
        memset(&m, 0, sizeof m);
        m.type = QR_MSG_PING;
        m.u.ping.timestamp_us = i * 1000;
        CHECK(qr_msg_encode(&w, &m) == QR_OK);
    }
    size_t off = 0, count = 0, total;
    while (qr_msg_peek(buf + off, w.len - off, &total) == QR_OK) {
        qr_msg d;
        CHECK(qr_msg_decode(buf + off, total, &d) == QR_OK && d.u.ping.timestamp_us == count * 1000);
        off += total;
        count++;
    }
    CHECK(count == 5 && off == w.len);
}

static void test_forward_compat_and_errors(void) {
    uint8_t buf[64];
    qr_msg d;
    size_t total;

    /* Unknown type, well framed: skippable. */
    const uint8_t unknown[] = {0x3f, 0x02, 0xaa, 0xbb};
    CHECK(qr_msg_peek(unknown, sizeof unknown, &total) == QR_OK && total == 4);
    CHECK(qr_msg_decode(unknown, sizeof unknown, &d) == QR_E_UNKNOWN);

    /* Trailing body bytes after known fields are ignored (fields get appended). */
    const uint8_t bye_plus[] = {QR_MSG_BYE, 0x03, 0x05, 0xff, 0xff};
    CHECK(qr_msg_decode(bye_plus, sizeof bye_plus, &d) == QR_OK && d.u.bye.reason == 5);

    /* Body shorter than its fields: malformed, not truncated. */
    const uint8_t short_frame[] = {QR_MSG_FRAME, 0x02, 0x01, 0x02};
    CHECK(qr_msg_decode(short_frame, sizeof short_frame, &d) == QR_E_INVALID);

    /* Declared length over the limit. */
    qr_writer w;
    qr_writer_init(&w, buf, sizeof buf);
    qr_write_varint(&w, QR_MSG_PING);
    qr_write_varint(&w, QR_MAX_MESSAGE + 1);
    CHECK(qr_msg_peek(buf, w.len, &total) == QR_E_TOO_BIG);

    /* A PONG from before peer_us existed: the field reads as 0. */
    const uint8_t old_pong[] = {QR_MSG_PONG, 0x01, 0x07};
    CHECK(qr_msg_decode(old_pong, sizeof old_pong, &d) == QR_OK && d.u.ping.timestamp_us == 7 && d.u.ping.peer_us == 0);

    /* Size mismatch between peek and decode input. */
    const uint8_t ping[] = {QR_MSG_PING, 0x01, 0x07, 0x00};
    CHECK(qr_msg_decode(ping, sizeof ping, &d) == QR_E_INVALID);

    /* Invalid UTF-8 in a string. */
    const uint8_t bad_err[] = {QR_MSG_ERROR, 0x04, 0x01, 0x02, 0xc0, 0xaf};
    CHECK(qr_msg_decode(bad_err, sizeof bad_err, &d) == QR_E_INVALID);

    /* Too many displays. */
    qr_writer_init(&w, buf, sizeof buf);
    uint8_t body[32];
    qr_writer bw;
    qr_writer_init(&bw, body, sizeof body);
    qr_write_varint(&bw, 0);
    for (int i = 0; i < 16; i++) qr_write_varint(&bw, 0);
    qr_write_varint(&bw, 1);
    qr_write_varint(&bw, QR_MAX_DISPLAYS + 1);
    qr_write_varint(&w, QR_MSG_WELCOME);
    qr_write_varint(&w, bw.len);
    memcpy(buf + w.len, body, bw.len);
    CHECK(qr_msg_decode(buf, w.len + bw.len, &d) == QR_E_TOO_BIG);

    /* Encoder refuses an oversized grant and unknown types. */
    qr_msg m;
    memset(&m, 0, sizeof m);
    m.type = QR_MSG_HELLO;
    static uint8_t big[QR_MAX_GRANT + 1];
    m.u.hello.grant.p = big;
    m.u.hello.grant.n = sizeof big;
    qr_writer_init(&w, NULL, 0);
    CHECK(qr_msg_encode(&w, &m) == QR_E_TOO_BIG);
    m.type = 0x3e;
    qr_writer_init(&w, NULL, 0);
    CHECK(qr_msg_encode(&w, &m) == QR_E_UNKNOWN);
}

static void test_relay_framing(void) {
    uint8_t token[QR_RELAY_TOKEN_LEN], nonce[8], out[QR_RELAY_BIND_LEN];
    for (size_t i = 0; i < sizeof token; i++) token[i] = (uint8_t)i;
    for (size_t i = 0; i < sizeof nonce; i++) nonce[i] = (uint8_t)(0xf0 + i);
    CHECK(qr_relay_build_bind(out, nonce, token, sizeof token) == 0);
    CHECK(out[0] == 0x00 && out[1] == 0x51 && out[2] == 0x52 && out[3] == 0x01);
    CHECK(memcmp(out + 4, nonce, 8) == 0 && memcmp(out + 12, token, sizeof token) == 0);
    _Static_assert(QR_RELAY_BIND_LEN == 70, "BIND is 70 bytes");
    CHECK(qr_relay_build_bind(out, nonce, token, sizeof token - 1) == -1);
    CHECK(qr_relay_is_control(out, sizeof out));

    uint8_t bound[QR_RELAY_BOUND_LEN] = {0x00, 0x51, 0x52, 0x02};
    memcpy(bound + 4, nonce, 8);
    for (int i = 0; i < 16; i++) bound[12 + i] = (uint8_t)(0x10 + i);
    bound[28] = QR_RELAY_ROLE_VIEWER;
    bound[29] = 1;
    qr_relay_reply r;
    CHECK(qr_relay_parse_reply(bound, sizeof bound, &r) == 0);
    CHECK(r.kind == QR_RELAY_BOUND && r.role == QR_RELAY_ROLE_VIEWER && r.peer_bound == 1);
    CHECK(memcmp(r.nonce, nonce, 8) == 0 && r.session_id[15] == 0x1f);
    CHECK(qr_relay_parse_reply(bound, sizeof bound - 1, &r) == -1);

    const uint8_t reject[QR_RELAY_REJECT_LEN] = {0x00, 0x51, 0x52, 0x03, 1, 2, 3, 4, 5, 6, 7, 8, QR_RELAY_REJECT_EXPIRED};
    CHECK(qr_relay_parse_reply(reject, sizeof reject, &r) == 0 && r.kind == QR_RELAY_REJECT && r.code == 2);

    /* QUIC long and short headers are never control traffic. */
    const uint8_t quic_long[] = {0xc3, 0x00, 0x00, 0x00, 0x01};
    const uint8_t quic_short[] = {0x41, 0x51, 0x52, 0x02};
    CHECK(!qr_relay_is_control(quic_long, sizeof quic_long));
    CHECK(!qr_relay_is_control(quic_short, sizeof quic_short));
    CHECK(qr_relay_parse_reply(quic_long, sizeof quic_long, &r) == -1);
}

/* The relay's shared vectors (its testdata/vectors.json, "frames"): the relay asserts the same
 * bytes, so a format change on either side fails a test. The token is opaque to the ends. */
static int nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

static size_t unhex(const char *hex, uint8_t *out, size_t cap) {
    size_t n = strlen(hex) / 2;
    if (n > cap) return 0;
    for (size_t i = 0; i < n; i++) {
        int hi = nibble(hex[2 * i]), lo = nibble(hex[2 * i + 1]);
        if (hi < 0 || lo < 0) return 0;
        out[i] = (uint8_t)(hi << 4 | lo);
    }
    return n;
}

static void test_relay_vectors(void) {
    static const char token_host[] =
        "010100112233445566778899aabbccddeeff00000000713fb300fcab7f66dc2ceb9bf086666e8cc33b18681e35998e3b4c46825bb1daf6e175d2";
    static const char bind_host[] =
        "005152010102030405060708010100112233445566778899aabbccddeeff00000000713fb300fcab7f66dc2ceb9bf086666e8cc33b18681e35998e3b4c46825bb1daf6e175d2";
    static const char bound_host_peer_bound[] = "00515202010203040506070800112233445566778899aabbccddeeff0101";
    static const char reject_expired[] = "00515203010203040506070802";
    const uint8_t nonce[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    uint8_t token[QR_RELAY_TOKEN_LEN], want[QR_RELAY_BIND_LEN], got[QR_RELAY_BIND_LEN], buf[64];

    CHECK(unhex(token_host, token, sizeof token) == QR_RELAY_TOKEN_LEN);
    CHECK(unhex(bind_host, want, sizeof want) == QR_RELAY_BIND_LEN);
    CHECK(qr_relay_build_bind(got, nonce, token, sizeof token) == 0);
    CHECK(memcmp(got, want, sizeof want) == 0);

    qr_relay_reply r;
    memset(&r, 0, sizeof r);
    size_t n = unhex(bound_host_peer_bound, buf, sizeof buf);
    CHECK(n == QR_RELAY_BOUND_LEN && qr_relay_parse_reply(buf, n, &r) == 0);
    CHECK(r.kind == QR_RELAY_BOUND && r.role == QR_RELAY_ROLE_HOST && r.peer_bound == 1);
    CHECK(memcmp(r.nonce, nonce, 8) == 0 && r.session_id[0] == 0x00 && r.session_id[15] == 0xff);

    n = unhex(reject_expired, buf, sizeof buf);
    CHECK(n == QR_RELAY_REJECT_LEN && qr_relay_parse_reply(buf, n, &r) == 0);
    CHECK(r.kind == QR_RELAY_REJECT && r.code == QR_RELAY_REJECT_EXPIRED && memcmp(r.nonce, nonce, 8) == 0);

    /* Direct paths: PROBE, SEEN (IPv4 and IPv6) and PUNCH. */
    static const char token_viewer[] =
        "010200112233445566778899aabbccddeeff00000000713fb300c1d2ba9cfefbe1532cb0ce02629748b4b177f486958211ed9e3d119148668a54";
    static const char probe_viewer[] =
        "005152040102030405060708010200112233445566778899aabbccddeeff00000000713fb300c1d2ba9cfefbe1532cb0ce02629748b4b177f486958211ed9e3d119148668a54";
    static const char seen_v4[] = "005152050102030405060708" "04" "cb007107000000000000000000000000" "c350";
    static const char seen_v6[] = "005152050102030405060708" "06" "20010db8000000000000000000000001" "01bb";
    static const char punch[] = "005152060102030405060708";
    CHECK(unhex(token_viewer, token, sizeof token) == QR_RELAY_TOKEN_LEN);
    CHECK(unhex(probe_viewer, want, sizeof want) == QR_RELAY_PROBE_LEN);
    CHECK(qr_relay_build_probe(got, nonce, token, sizeof token) == 0);
    CHECK(memcmp(got, want, QR_RELAY_PROBE_LEN) == 0);
    CHECK(qr_relay_build_probe(got, nonce, token, sizeof token - 1) == -1);
    n = unhex(seen_v4, buf, sizeof buf);
    CHECK(n == QR_RELAY_SEEN_LEN && qr_relay_parse_reply(buf, n, &r) == 0);
    CHECK(r.kind == QR_RELAY_SEEN && r.family == 4 && r.addr[0] == 203 && r.addr[3] == 7 && r.port == 50000);
    CHECK(memcmp(r.nonce, nonce, 8) == 0);
    CHECK(qr_relay_parse_reply(buf, n - 1, &r) == -1);
    buf[12] = 5; /* no such family */
    CHECK(qr_relay_parse_reply(buf, n, &r) == -1);
    n = unhex(seen_v6, buf, sizeof buf);
    CHECK(n == QR_RELAY_SEEN_LEN && qr_relay_parse_reply(buf, n, &r) == 0);
    CHECK(r.family == 6 && r.addr[0] == 0x20 && r.addr[15] == 1 && r.port == 443);
    _Static_assert(QR_RELAY_SEEN_LEN < QR_RELAY_PROBE_LEN, "SEEN never amplifies");
    uint8_t p[QR_RELAY_PUNCH_LEN], pw[QR_RELAY_PUNCH_LEN];
    qr_relay_build_punch(p, nonce);
    CHECK(unhex(punch, pw, sizeof pw) == QR_RELAY_PUNCH_LEN && memcmp(p, pw, sizeof p) == 0);
    CHECK(qr_relay_is_control(p, sizeof p) && qr_relay_parse_reply(p, sizeof p, &r) == -1);
}

/* PATHS: a direct path's addresses. */
static void test_paths(void) {
    uint8_t buf[512];
    qr_msg m, d;
    memset(&m, 0, sizeof m);
    m.type = QR_MSG_PATHS;
    m.u.paths.attempt = 3;
    m.u.paths.flags = QR_PATHS_READY | QR_PATHS_SAME_SITE;
    m.u.paths.path_count = 2;
    m.u.paths.paths[0].kind = QR_PATH_PUBLIC;
    m.u.paths.paths[0].family = 4;
    m.u.paths.paths[0].addr[0] = 203;
    m.u.paths.paths[0].addr[3] = 7;
    m.u.paths.paths[0].port = 50000;
    m.u.paths.paths[1].kind = QR_PATH_LAN;
    m.u.paths.paths[1].family = 6;
    m.u.paths.paths[1].addr[0] = 0xfd;
    m.u.paths.paths[1].addr[15] = 9;
    m.u.paths.paths[1].port = 443;
    size_t n = encode(&m, buf, sizeof buf);
    CHECK(qr_msg_decode(buf, n, &d) == QR_OK && d.type == QR_MSG_PATHS);
    CHECK(d.u.paths.attempt == 3 && d.u.paths.flags == (QR_PATHS_READY | QR_PATHS_SAME_SITE) && d.u.paths.path_count == 2);
    CHECK(d.u.paths.paths[0].family == 4 && d.u.paths.paths[0].addr[0] == 203 && d.u.paths.paths[0].addr[3] == 7);
    CHECK(d.u.paths.paths[0].addr[4] == 0 && d.u.paths.paths[0].port == 50000);
    CHECK(d.u.paths.paths[1].kind == QR_PATH_LAN && d.u.paths.paths[1].family == 6 && d.u.paths.paths[1].addr[15] == 9);
    for (size_t k = 0; k < n; k++) CHECK(qr_msg_decode(buf, k, &d) == QR_E_TRUNCATED);
    m.u.paths.flags = 0x40; /* a newer flag: ignored, not fatal */
    m.u.paths.paths[0].kind = 9; /* a newer kind: decoded, the reader skips it */
    n = encode(&m, buf, sizeof buf);
    CHECK(qr_msg_decode(buf, n, &d) == QR_OK && d.u.paths.paths[0].kind == 9);
    m.u.paths.paths[0].family = 5; /* no such family */
    n = encode(&m, buf, sizeof buf);
    CHECK(qr_msg_decode(buf, n, &d) == QR_E_INVALID);
    m.u.paths.paths[0].family = 4;
    m.u.paths.paths[0].port = 0; /* no port */
    n = encode(&m, buf, sizeof buf);
    CHECK(qr_msg_decode(buf, n, &d) == QR_E_INVALID);
    m.u.paths.paths[0].port = 70000;
    n = encode(&m, buf, sizeof buf);
    CHECK(qr_msg_decode(buf, n, &d) == QR_E_TOO_BIG);
    m.u.paths.path_count = QR_MAX_PATHS + 1;
    qr_writer w;
    qr_writer_init(&w, buf, sizeof buf);
    CHECK(qr_msg_encode(&w, &m) == QR_E_TOO_BIG);
    m.u.paths.path_count = 0; /* GIVE_UP carries none */
    m.u.paths.flags = QR_PATHS_GIVE_UP;
    n = encode(&m, buf, sizeof buf);
    CHECK(qr_msg_decode(buf, n, &d) == QR_OK && d.u.paths.path_count == 0 && d.u.paths.flags == QR_PATHS_GIVE_UP);

    /* HELLO caps: a direct path's HELLO. */
    memset(&m, 0, sizeof m);
    m.type = QR_MSG_HELLO;
    m.u.hello.caps = QR_CAP_PATH;
    n = encode(&m, buf, sizeof buf);
    CHECK(qr_msg_decode(buf, n, &d) == QR_OK && d.u.hello.caps == QR_CAP_PATH);
}

/* DISPLAYS: the list after a monitor was plugged in or removed. */
static void test_displays_message(void) {
    uint8_t buf[512];
    qr_msg m, d;
    memset(&m, 0, sizeof m);
    m.type = QR_MSG_DISPLAYS;
    m.u.displays.display_count = 2;
    m.u.displays.displays[0].id = 1;
    m.u.displays.displays[0].width = 2560;
    m.u.displays.displays[0].height = 1440;
    m.u.displays.displays[0].dpi = 120;
    m.u.displays.displays[0].primary = 1;
    m.u.displays.displays[0].name = S("\\\\.\\DISPLAY1");
    m.u.displays.displays[1].id = 3; /* ids are never reused: 2 was unplugged */
    m.u.displays.displays[1].x = -1920;
    m.u.displays.displays[1].y = 200;
    m.u.displays.displays[1].width = 1920;
    m.u.displays.displays[1].height = 1080;
    m.u.displays.displays[1].dpi = 96;
    size_t n = encode(&m, buf, sizeof buf);
    CHECK(qr_msg_decode(buf, n, &d) == QR_OK);
    CHECK(d.type == QR_MSG_DISPLAYS && d.u.displays.display_count == 2);
    CHECK(d.u.displays.displays[0].primary == 1 && d.u.displays.displays[0].dpi == 120);
    CHECK(d.u.displays.displays[0].name.n == 12);
    CHECK(d.u.displays.displays[1].id == 3 && d.u.displays.displays[1].x == -1920 && d.u.displays.displays[1].y == 200);
    for (size_t k = 0; k < n; k++) CHECK(qr_msg_decode(buf, k, &d) == QR_E_TRUNCATED);
    m.u.displays.display_count = 0; /* every display gone (a moment between modes) */
    n = encode(&m, buf, sizeof buf);
    CHECK(qr_msg_decode(buf, n, &d) == QR_OK && d.u.displays.display_count == 0);
    m.u.displays.display_count = QR_MAX_DISPLAYS + 1;
    qr_writer w;
    qr_writer_init(&w, buf, sizeof buf);
    CHECK(qr_msg_encode(&w, &m) == QR_E_TOO_BIG);
}

static void test_privacy(void) {
    uint8_t buf[2048];
    qr_msg m, d;
    memset(&m, 0, sizeof m);
    m.type = QR_MSG_PRIVACY;
    m.u.privacy.on = 1;
    size_t n = encode(&m, buf, sizeof buf);
    CHECK(qr_msg_decode(buf, n, &d) == QR_OK && d.type == QR_MSG_PRIVACY && d.u.privacy.on == 1);
    buf[n - 1] = 2; /* on is a flag */
    CHECK(qr_msg_decode(buf, n, &d) == QR_E_INVALID);

    memset(&m, 0, sizeof m);
    m.type = QR_MSG_PRIVACY_STATE;
    m.u.privacy_state.state = QR_PRIVACY_REFUSED;
    m.u.privacy_state.message = S("view only");
    n = encode(&m, buf, sizeof buf);
    CHECK(qr_msg_decode(buf, n, &d) == QR_OK && d.type == QR_MSG_PRIVACY_STATE && d.u.privacy_state.state == QR_PRIVACY_REFUSED &&
          d.u.privacy_state.message.n == 9);
    m.u.privacy_state.state = 7; /* a state this build doesn't know: skipped, not fatal */
    n = encode(&m, buf, sizeof buf);
    CHECK(qr_msg_decode(buf, n, &d) == QR_E_UNKNOWN);
}

static void test_audio(void) {
    uint8_t buf[2048];
    qr_msg m, d;
    memset(&m, 0, sizeof m);
    m.type = QR_MSG_AUDIO;
    m.u.audio.on = 1;
    size_t n = encode(&m, buf, sizeof buf);
    CHECK(qr_msg_decode(buf, n, &d) == QR_OK && d.type == QR_MSG_AUDIO && d.u.audio.on == 1);
    buf[n - 1] = 2; /* on is a flag */
    CHECK(qr_msg_decode(buf, n, &d) == QR_E_INVALID);

    memset(&m, 0, sizeof m);
    m.type = QR_MSG_AUDIO_STATE;
    m.u.audio_state.state = QR_AUDIO_FAILED;
    m.u.audio_state.message = S("no speaker");
    n = encode(&m, buf, sizeof buf);
    CHECK(qr_msg_decode(buf, n, &d) == QR_OK && d.u.audio_state.state == QR_AUDIO_FAILED && d.u.audio_state.message.n == 10);
    m.u.audio_state.state = 9; /* a state this build doesn't know: skipped, not fatal */
    n = encode(&m, buf, sizeof buf);
    CHECK(qr_msg_decode(buf, n, &d) == QR_E_UNKNOWN);

    /* Datagrams. */
    uint8_t opus[300];
    for (size_t i = 0; i < sizeof opus; i++) opus[i] = (uint8_t)i;
    qr_audio_packet a = {0xFFFFFC40u, QR_AUDIO_OPUS, {opus, sizeof opus}}, b;
    qr_writer w;
    qr_writer_init(&w, buf, sizeof buf);
    CHECK(qr_audio_packet_encode(&w, &a) == QR_OK);
    CHECK(qr_audio_packet_decode(buf, w.len, &b) == QR_OK);
    CHECK(b.timestamp == 0xFFFFFC40u && b.codec == QR_AUDIO_OPUS && b.packet.n == sizeof opus);
    CHECK(memcmp(b.packet.p, opus, sizeof opus) == 0);
    CHECK(qr_audio_packet_decode(buf, 3, &b) == QR_E_INVALID); /* header cut short */
    uint8_t other[] = {0x02, 0x00, 0x01, 0xAA};          /* a kind this build doesn't know */
    CHECK(qr_audio_packet_decode(other, sizeof other, &b) == QR_E_UNKNOWN);
    uint8_t empty[] = {0x01, 0x00, 0x01};                /* no packet */
    CHECK(qr_audio_packet_decode(empty, sizeof empty, &b) == QR_E_INVALID);
    uint8_t codec[] = {0x01, 0x00, 0x07, 0xAA};          /* another codec */
    CHECK(qr_audio_packet_decode(codec, sizeof codec, &b) == QR_E_UNKNOWN);
    uint8_t big[1200] = {0x01, 0x00, 0x01};
    CHECK(qr_audio_packet_decode(big, sizeof big, &b) == QR_E_TOO_BIG);
    a.packet.n = 0;
    qr_writer_init(&w, buf, sizeof buf);
    CHECK(qr_audio_packet_encode(&w, &a) == QR_E_TOO_BIG);
}

int main(void) {
    test_varint();
    test_utf8();
    test_hello_roundtrip();
    test_welcome_roundtrip();
    test_small_messages();
    test_input_messages();
    test_file_messages();
    test_displays_message();
    test_audio();
    test_privacy();
    test_paths();
    test_stream_of_messages();
    test_forward_compat_and_errors();
    test_relay_framing();
    test_relay_vectors();
    if (failures) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    printf("test_protocol: all checks passed\n");
    return 0;
}
