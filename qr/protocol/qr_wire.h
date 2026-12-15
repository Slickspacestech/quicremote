/*
 * QuicRemote wire protocol v0, shared by the host and the viewer.
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Transport: one QUIC connection (ALPN "quicremote/0") per session.
 *   - Control: the viewer opens bidirectional stream 0 and both sides send
 *     framed messages on it for the life of the session.
 *   - Video: the host opens one unidirectional stream per encoded frame. The
 *     stream starts with one framed FRAME message (the header), then the
 *     encoded bitstream until FIN. A frame that is too late is reset by the host;
 *     the viewer only decodes streams that reached FIN.
 *
 * Framing: type (varint) | length (varint) | body (length bytes).
 * Varints are QUIC variable-length integers (RFC 9000 section 16), so 0 .. 2^62-1.
 * Signed values are zigzag-encoded varints. Strings are varint length + UTF-8.
 *
 * Compatibility rule: fields are only ever appended to a message body. A decoder
 * ignores bytes after the fields it knows, and ignores message types it does not
 * know (qr_msg_decode returns QR_E_UNKNOWN). Anything else malformed is an error
 * and the connection is closed.
 *
 * The decoder never allocates. Byte strings in a decoded message point into the
 * caller's buffer, so they are only valid while that buffer is.
 */
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define QR_PROTO_VERSION 0u
#define QR_ALPN "quicremote/0"

/* Limits enforced by the decoder (and the encoder). */
#define QR_MAX_MESSAGE 65536u /* type + length + body */
#define QR_MAX_STRING 1024u
#define QR_MAX_GRANT 4096u
#define QR_MAX_DISPLAYS 16u
#define QR_MAX_DIMENSION 32768u
#define QR_VARINT_MAX 0x3FFFFFFFFFFFFFFFull

enum {
    QR_OK = 0,
    QR_E_TRUNCATED = -1, /* needs more bytes */
    QR_E_INVALID = -2,   /* malformed: close the connection */
    QR_E_UNKNOWN = -3,   /* well-framed message of a type this build does not know: skip it */
    QR_E_TOO_BIG = -4,   /* a limit was exceeded */
    QR_E_NOSPACE = -5    /* encoder ran out of output space */
};

typedef enum {
    QR_MSG_HELLO = 0x01,            /* viewer -> host, first message */
    QR_MSG_WELCOME = 0x02,          /* host -> viewer, answer to HELLO */
    QR_MSG_ERROR = 0x03,            /* either way; the sender closes after it */
    QR_MSG_SUBSCRIBE = 0x04,        /* viewer -> host: stream this display */
    QR_MSG_KEYFRAME_REQUEST = 0x05, /* viewer -> host */
    QR_MSG_BYE = 0x06,              /* either way: orderly end */
    QR_MSG_PING = 0x07,
    QR_MSG_PONG = 0x08,
    QR_MSG_FRAME = 0x40 /* first message of every video stream */
} qr_msg_type;

/* Permissions granted for the session. The HOST enforces them. */
enum {
    QR_PERM_VIEW = 1u << 0,
    QR_PERM_CONTROL = 1u << 1, /* mouse + keyboard */
    QR_PERM_CLIPBOARD = 1u << 2,
    QR_PERM_FILES = 1u << 3,
    QR_PERM_KEYPASTE = 1u << 4 /* paste clipboard as keystrokes */
};

enum { QR_CODEC_H264 = 1, QR_CODEC_HEVC = 2, QR_CODEC_AV1 = 3 };
enum {
    QR_FRAME_KEY = 1u << 0,
    QR_FRAME_REPEAT = 1u << 1 /* no new picture since the previous frame (a still resend):
                                 capture_us is the picture's, so leave it out of delay stats */
};

enum {
    QR_ERR_PROTOCOL = 1,
    QR_ERR_VERSION = 2,
    QR_ERR_GRANT = 3, /* grant missing, bad signature, expired, used, wrong device */
    QR_ERR_DENIED = 4, /* refused at the PC (Ask first) */
    QR_ERR_INTERNAL = 5
};

typedef struct {
    const uint8_t *p;
    size_t n;
} qr_bytes;

typedef struct {
    uint64_t version;
    qr_bytes grant;       /* opaque to the protocol: the platform-signed session grant */
    qr_bytes viewer_name; /* UTF-8, shown at the PC */
    uint64_t caps;        /* viewer capabilities, reserved (0) */
} qr_hello;

typedef struct {
    uint64_t id;
    int64_t x, y; /* virtual-desktop origin, may be negative */
    uint64_t width, height;
    uint64_t dpi;
    uint64_t primary; /* 0 or 1 */
    qr_bytes name;
} qr_display;

typedef struct {
    uint64_t version;
    uint8_t session_id[16];
    uint64_t permissions;
    uint32_t display_count;
    qr_display displays[QR_MAX_DISPLAYS];
} qr_welcome;

typedef struct {
    uint64_t code;
    qr_bytes message; /* UTF-8, for logs */
} qr_error;

typedef struct {
    uint64_t display_id;
    uint64_t max_width, max_height; /* 0 = native */
    uint64_t max_fps;               /* 0 = host default */
    uint64_t codecs;                /* bit (1 << QR_CODEC_x) per codec the viewer decodes */
} qr_subscribe;

typedef struct {
    uint64_t display_id;
} qr_keyframe_request;

typedef struct {
    uint64_t reason;
} qr_bye;

typedef struct {
    uint64_t timestamp_us; /* sender's clock; a PONG echoes the PING's */
    uint64_t peer_us;      /* PONG only: the answering side's clock when it answered (0 if unknown).
                              With the round trip it gives the offset between the two clocks. */
} qr_ping; /* also PONG */

typedef struct {
    uint64_t display_id;
    uint64_t seq;        /* per display, +1 per frame */
    uint64_t capture_us; /* host clock, microseconds */
    uint64_t codec;
    uint64_t flags;
    uint64_t width, height;
} qr_frame_header;

typedef struct {
    uint64_t type;
    union {
        qr_hello hello;
        qr_welcome welcome;
        qr_error error;
        qr_subscribe subscribe;
        qr_keyframe_request keyframe_request;
        qr_bye bye;
        qr_ping ping;
        qr_frame_header frame;
    } u;
} qr_msg;

/* ---- low level ---- */

typedef struct {
    const uint8_t *p;
    size_t n;
    size_t off;
} qr_reader;

typedef struct {
    uint8_t *p; /* NULL = count only */
    size_t cap;
    size_t len;
    int err; /* sticky: QR_E_NOSPACE or QR_E_TOO_BIG */
} qr_writer;

void qr_reader_init(qr_reader *r, const void *p, size_t n);
int qr_read_varint(qr_reader *r, uint64_t *out);
void qr_writer_init(qr_writer *w, void *p, size_t cap);
size_t qr_varint_len(uint64_t v); /* 0 if v > QR_VARINT_MAX */
void qr_write_varint(qr_writer *w, uint64_t v);
int qr_utf8_valid(const uint8_t *p, size_t n);

/* ---- messages ---- */

/* Is a complete framed message at buf[0..n)? Returns QR_OK and sets *total to its
 * full size, QR_E_TRUNCATED if more bytes are needed, QR_E_TOO_BIG if it declares
 * more than QR_MAX_MESSAGE. */
int qr_msg_peek(const uint8_t *buf, size_t n, size_t *total);

/* Decode exactly one complete framed message (buf, n) as sized by qr_msg_peek. */
int qr_msg_decode(const uint8_t *buf, size_t n, qr_msg *out);

/* Append one framed message to w. Returns QR_OK or the writer's error. */
int qr_msg_encode(qr_writer *w, const qr_msg *m);

#ifdef __cplusplus
}
#endif
