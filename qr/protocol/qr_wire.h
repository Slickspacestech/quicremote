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
#define QR_MAX_TYPE_TEXT 60000u /* keystroke paste, UTF-8 bytes */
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
    /* Input. The host acts on these only with the permission named, and ignores them otherwise. */
    QR_MSG_MOUSE = 0x10,       /* viewer -> host: pointer, buttons, wheel (CONTROL) */
    QR_MSG_KEY = 0x11,         /* viewer -> host: one key down or up (CONTROL) */
    QR_MSG_TYPE_TEXT = 0x12,   /* viewer -> host: type this text as keystrokes (KEYPASTE) */
    QR_MSG_TYPE_ABORT = 0x13,  /* viewer -> host: stop typing; no body */
    QR_MSG_TYPE_DONE = 0x14,   /* host -> viewer: typing finished, stopped or refused */
    QR_MSG_SAS = 0x15,         /* viewer -> host: Ctrl+Alt+Del (CONTROL); no body */
    QR_MSG_NOTICE = 0x16,      /* host -> viewer: something to tell the technician */
    QR_MSG_CURSOR_MODE = 0x17, /* viewer -> host: draw the PC's cursor into the picture, or not */
    QR_MSG_CURSOR = 0x18,      /* host -> viewer: the PC's cursor shape, for the viewer's own cursor */
    /* Files, either way (FILES). The data travels on BULK streams; these are on the control stream. */
    QR_MSG_FILE_OFFER = 0x19,  /* sender -> receiver: a file is coming (its pieces may arrive first) */
    QR_MSG_FILE_RESULT = 0x1A, /* receiver -> sender: saved, refused, failed or cancelled */
    QR_MSG_FILE_CANCEL = 0x1B, /* either side: stop this transfer */
    QR_MSG_FILE_REQUEST = 0x1C, /* viewer -> host: send the files copied on the PC; no body */
    QR_MSG_DISPLAYS = 0x1D,     /* host -> viewer: the PC's displays changed (plugged in, removed, resized) */
    QR_MSG_AUDIO = 0x1E,        /* viewer -> host: start or stop the PC's sound */
    QR_MSG_AUDIO_STATE = 0x1F,  /* host -> viewer: sound is on, off, failed or refused */
    QR_MSG_PRIVACY = 0x20,      /* viewer -> host: blank the PC's own screens and block its keyboard and mouse, or stop */
    QR_MSG_PRIVACY_STATE = 0x21, /* host -> viewer: privacy mode is on, off, failed or refused */
    QR_MSG_PATHS = 0x22,         /* either way: addresses for a direct connection beside the relay */
    QR_MSG_FRAME = 0x40, /* first message of every video stream */
    QR_MSG_BULK = 0x41   /* first message of a bulk stream (clipboard, file pieces), either way */
} qr_msg_type;

/* Permissions granted for the session. The HOST enforces them. */
enum {
    QR_PERM_VIEW = 1u << 0,
    QR_PERM_CONTROL = 1u << 1, /* mouse + keyboard */
    QR_PERM_CLIPBOARD = 1u << 2,
    QR_PERM_FILES = 1u << 3,
    QR_PERM_KEYPASTE = 1u << 4, /* paste clipboard as keystrokes */
    QR_PERM_AUDIO = 1u << 5,    /* hear the PC's sound (still off until the viewer asks) */
    QR_PERM_PRIVACY = 1u << 6,  /* privacy mode (off until the viewer asks, or PRIVACY_START) */
    QR_PERM_DIRECT = 1u << 7,   /* a relayed session may also try a direct connection (PATHS) */
    /* Session flags: the platform's token carries them with the permissions. */
    QR_PERM_OWN_USER = 1u << 8, /* the person connecting is the PC's own user, working remotely,
                                   not a technician: the PC's notices name them as its user */
    QR_PERM_PRIVACY_START = 1u << 9 /* privacy mode goes on when the viewer is let in (needs
                                       PRIVACY; the viewer may still turn it off) */
};

/* HELLO caps. */
enum {
    QR_CAP_PATH = 1u << 0 /* another connection of a session this token is in already (a direct
                             path): the host keeps the one it has, and the viewer picks which
                             carries the session by subscribing on it */
};

/* Host features, in WELCOME. */
enum {
    QR_FEATURE_DISPLAYS = 1u << 0, /* several displays at once (SUBSCRIBE ADD / REMOVE) */
    /* A display's id stays its own while it is plugged in (it is never reused for another in the
       session), and DISPLAYS says when the list changes. */
    QR_FEATURE_AUDIO = 1u << 1, /* the PC's sound on request (AUDIO, AUDIO_STATE, audio datagrams) */
    QR_FEATURE_PRIVACY = 1u << 2 /* privacy mode on request (PRIVACY, PRIVACY_STATE) */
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
    QR_ERR_INTERNAL = 5,
    QR_ERR_ENDED = 6 /* ended by the platform: the session is over, don't reconnect */
};

typedef struct {
    const uint8_t *p;
    size_t n;
} qr_bytes;

typedef struct {
    uint64_t version;
    qr_bytes grant;       /* opaque to the protocol: the platform-signed session grant */
    qr_bytes viewer_name; /* UTF-8, shown at the PC */
    uint64_t caps;        /* QR_CAP_x */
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
    uint64_t features; /* QR_FEATURE_x the host supports; appended, absent = 0 */
} qr_welcome;

/* DISPLAYS: the whole list again, as in WELCOME. A display missing from it is gone, and the host
   has stopped streaming it; one whose size changed streams on at its new size (a keyframe). */
typedef struct {
    uint32_t display_count;
    qr_display displays[QR_MAX_DISPLAYS];
} qr_displays;

typedef struct {
    uint64_t code;
    qr_bytes message; /* UTF-8, for logs */
} qr_error;

typedef struct {
    uint64_t display_id;
    uint64_t max_width, max_height; /* 0 = native */
    uint64_t max_fps;               /* 0 = host default */
    uint64_t codecs;                /* bit (1 << QR_CODEC_x) per codec the viewer decodes */
    uint64_t mode;                  /* QR_SUBSCRIBE_x; appended, absent = ONLY */
} qr_subscribe;

/* SUBSCRIBE modes. A host without QR_FEATURE_DISPLAYS in WELCOME treats every SUBSCRIBE as ONLY. */
enum {
    QR_SUBSCRIBE_ONLY = 0,  /* stream this display and stop every other */
    QR_SUBSCRIBE_ADD = 1,   /* stream this display as well */
    QR_SUBSCRIBE_REMOVE = 2 /* stop streaming this display */
};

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

enum { QR_MOUSE_MOVE = 1, QR_MOUSE_DOWN = 2, QR_MOUSE_UP = 3, QR_MOUSE_WHEEL = 4, QR_MOUSE_HWHEEL = 5 };
enum { QR_BUTTON_LEFT = 0, QR_BUTTON_MIDDLE = 1, QR_BUTTON_RIGHT = 2, QR_BUTTON_X1 = 3, QR_BUTTON_X2 = 4, QR_BUTTON_COUNT = 5 };

typedef struct {
    uint64_t display_id;
    uint64_t action; /* QR_MOUSE_x */
    uint64_t x, y;   /* the pointer, in the display's own pixels (0 .. width-1, as in WELCOME) */
    uint64_t button; /* DOWN/UP: QR_BUTTON_x */
    int64_t delta;   /* WHEEL/HWHEEL: in WHEEL_DELTA (120) units per notch, positive = up/right */
} qr_mouse;

typedef struct {
    uint64_t scan; /* PC/AT set-1 scan code; 0x100 set = E0-extended. 0 = use vk */
    uint64_t vk;   /* Windows virtual key; the host uses it only for keys with no usable scan code (Pause) */
    uint64_t down; /* 1 = pressed (or auto-repeat), 0 = released */
} qr_key;

enum { QR_TYPE_UNICODE = 0, QR_TYPE_KEYCODES = 1 };
typedef struct {
    uint64_t mode;        /* QR_TYPE_UNICODE: characters as Unicode input. QR_TYPE_KEYCODES: the keys
                             that make each character on the PC's keyboard layout, for consoles
                             (VMs, iDRAC/iLO) that ignore Unicode input */
    uint64_t interval_ms; /* pause after each character, 0..1000 */
    qr_bytes text;        /* UTF-8, at most QR_MAX_TYPE_TEXT bytes */
} qr_type_text;

enum { QR_TYPED_DONE = 0, QR_TYPED_STOPPED = 1, QR_TYPED_REFUSED = 2, QR_TYPED_BUSY = 3 };
typedef struct {
    uint64_t status; /* QR_TYPED_x */
    uint64_t typed;  /* characters typed */
} qr_type_done;

enum { QR_NOTICE_INFO = 0, QR_NOTICE_WARNING = 1 };
typedef struct {
    uint64_t level;   /* QR_NOTICE_x */
    qr_bytes message; /* UTF-8, shown to the technician */
} qr_notice;

typedef struct {
    uint64_t show; /* 1 = draw the PC's cursor into the picture */
} qr_cursor_mode;

/* The PC's sound. Off at the start of every session: nothing is captured until the viewer
   sends AUDIO on, and capture stops at AUDIO off or when the viewer leaves. */
typedef struct {
    uint64_t on; /* 1 = start, 0 = stop */
} qr_audio;

enum { QR_AUDIO_OFF = 0, QR_AUDIO_ON = 1, QR_AUDIO_FAILED = 2, QR_AUDIO_REFUSED = 3 };
typedef struct {
    uint64_t state;   /* QR_AUDIO_x */
    qr_bytes message; /* why, for FAILED and REFUSED (may be empty) */
} qr_audio_state;

/* Privacy mode: the PC's own screens show a notice instead of the desktop (the technician still
   sees the desktop) and its own keyboard and mouse do nothing. Off at the start of every session;
   it ends at PRIVACY off or when the viewer leaves. */
typedef struct {
    uint64_t on; /* 1 = start, 0 = stop */
} qr_privacy;

enum { QR_PRIVACY_OFF = 0, QR_PRIVACY_ON = 1, QR_PRIVACY_FAILED = 2, QR_PRIVACY_REFUSED = 3 };
typedef struct {
    uint64_t state;   /* QR_PRIVACY_x */
    qr_bytes message; /* why, for FAILED and REFUSED (may be empty) */
} qr_privacy_state;

/* PATHS: how a relayed session (QR_PERM_DIRECT) finds a direct connection. QUIC itself has no
   NAT traversal, so each end learns from the relay where it sees a fresh UDP port (qr_relay.h
   PROBE), and the host opens its NAT and firewall towards the viewer's addresses before it
   listens on that port. The viewer then connects to the host's addresses from its own fresh port,
   with HELLO caps QR_CAP_PATH; the relayed connection stays as the standby.
     viewer -> host: attempt, flags 0, its public address (PUBLIC)
     host -> viewer: READY and the addresses it listens on (PUBLIC, and LAN only with SAME_SITE:
                     both ends seen at one public address), or GIVE_UP
     viewer -> host (SAME_SITE only): its own LAN addresses, so the host lets them in; the host
                     answers READY again
   attempt numbers a try (the viewer's); an answer for an older attempt is ignored. */
#define QR_MAX_PATHS 8u
enum { QR_PATH_PUBLIC = 1, QR_PATH_LAN = 2 };
enum { QR_PATHS_SAME_SITE = 1u << 0, QR_PATHS_READY = 1u << 1, QR_PATHS_GIVE_UP = 1u << 2 };
typedef struct {
    uint64_t kind;    /* QR_PATH_x; skip one of a kind you don't know */
    uint64_t family;  /* 4 or 6 */
    uint8_t addr[16]; /* IPv4 in the first 4 bytes */
    uint64_t port;
} qr_path;
typedef struct {
    uint64_t attempt;
    uint64_t flags; /* QR_PATHS_x */
    uint32_t path_count;
    qr_path paths[QR_MAX_PATHS];
} qr_paths;

typedef struct {
    qr_bytes shape;   /* a CSS cursor name: "default", "text", "pointer", "ew-resize", ... */
    uint64_t visible; /* 0 = the PC shows no cursor */
} qr_cursor;

enum { QR_BULK_CLIPBOARD = 1, QR_BULK_FILE = 2 };
enum { QR_CLIP_TEXT = 1, QR_CLIP_PNG = 2 };
/* A bulk stream: this header, then the payload up to the stream's end. Bulk streams go at a
   lower priority than video, so a copy never holds up the picture. */
typedef struct {
    uint64_t kind;   /* QR_BULK_x */
    uint64_t id;     /* clipboard: the sender's change number (newer wins); file: the transfer */
    uint64_t format; /* clipboard: QR_CLIP_x (UTF-8 text, PNG image) */
    uint64_t offset; /* file: where this piece goes in the file */
} qr_bulk;

typedef struct {
    uint64_t id;    /* the sender's number for this transfer, unique in the session: the
                       viewer's are odd and the host's even, so FILE_CANCEL names one */
    uint64_t size;  /* bytes */
    qr_bytes name;  /* UTF-8 relative path with '/' between folders ("logs/today.txt"); the
                       receiver checks every part and never writes outside its folder */
} qr_file_offer;

enum { QR_FILE_SAVED = 0, QR_FILE_REFUSED = 1, QR_FILE_FAILED = 2, QR_FILE_CANCELLED = 3 };
typedef struct {
    uint64_t id;
    uint64_t status;  /* QR_FILE_x */
    qr_bytes message; /* where it was saved, or why not */
} qr_file_result;

typedef struct {
    uint64_t id;
} qr_file_cancel;

typedef struct {
    uint64_t type;
    union {
        qr_hello hello;
        qr_welcome welcome;
        qr_displays displays;
        qr_error error;
        qr_subscribe subscribe;
        qr_keyframe_request keyframe_request;
        qr_bye bye;
        qr_ping ping;
        qr_frame_header frame;
        qr_mouse mouse;
        qr_key key;
        qr_type_text type_text;
        qr_type_done type_done;
        qr_notice notice;
        qr_cursor_mode cursor_mode;
        qr_cursor cursor;
        qr_audio audio;
        qr_audio_state audio_state;
        qr_privacy privacy;
        qr_privacy_state privacy_state;
        qr_paths paths;
        qr_file_offer file_offer;
        qr_file_result file_result;
        qr_file_cancel file_cancel;
        qr_bulk bulk;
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

/* ---- datagrams ----
 * A QUIC datagram: kind (varint) | fields. Unknown kinds are dropped. Today only audio:
 *   QR_DGRAM_AUDIO | timestamp (varint, 48 kHz samples, wraps at 2^32) | codec (varint) | packet
 * One 20 ms Opus packet (48 kHz stereo) per datagram. A lost one is never sent again. */
enum { QR_DGRAM_AUDIO = 1 };
enum { QR_AUDIO_OPUS = 1 };
#define QR_MAX_AUDIO_PACKET 1000u

typedef struct {
    uint32_t timestamp; /* first sample, 48 kHz clock */
    uint64_t codec;     /* QR_AUDIO_OPUS */
    qr_bytes packet;
} qr_audio_packet;

/* Write an audio datagram into w. Returns QR_OK or the writer's error. */
int qr_audio_packet_encode(qr_writer *w, const qr_audio_packet *a);
/* Decode a datagram: QR_OK (an audio packet), QR_E_UNKNOWN (another kind: drop it) or an error. */
int qr_audio_packet_decode(const uint8_t *buf, size_t n, qr_audio_packet *out);

#ifdef __cplusplus
}
#endif
