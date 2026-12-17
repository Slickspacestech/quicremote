// QUIC transport for QuicRemote over msquic. SPDX-License-Identifier: AGPL-3.0-or-later
#include "qr_quic.h"

#include <ws2tcpip.h>

#include <algorithm>
#include <chrono>
#include <cstring>

namespace qr {

// ------------------------------------------------------------------ globals

namespace {
const QUIC_API_TABLE *g_api = nullptr;
HQUIC g_reg = nullptr;
std::mutex g_init_mu;

const QUIC_BUFFER kAlpn = {sizeof(QR_ALPN) - 1, (uint8_t *)QR_ALPN};

std::string status_text(const char *what, QUIC_STATUS st) {
    char buf[96];
    wsprintfA(buf, "%s failed (0x%08lx)", what, (unsigned long)st);
    return buf;
}

QUIC_SETTINGS make_settings(const TransportSettings &s, bool server) {
    QUIC_SETTINGS q;
    memset(&q, 0, sizeof q);
    q.IdleTimeoutMs = s.idleTimeoutMs;
    q.IsSet.IdleTimeoutMs = 1;
    q.KeepAliveIntervalMs = s.keepAliveMs;
    q.IsSet.KeepAliveIntervalMs = 1;
    // The relay tells QUIC from its own control packets by the fixed bit: never grease it.
    q.GreaseQuicBitEnabled = 0;
    q.IsSet.GreaseQuicBitEnabled = 1;
    if (server) {
        q.PeerBidiStreamCount = 1; // the viewer's control stream
        q.IsSet.PeerBidiStreamCount = 1;
        q.PeerUnidiStreamCount = s.maxBulkInFlight; // the viewer's clipboard and file pieces
        q.IsSet.PeerUnidiStreamCount = 1;
    } else {
        q.PeerBidiStreamCount = 0;
        q.IsSet.PeerBidiStreamCount = 1;
        q.PeerUnidiStreamCount = s.maxFramesInFlight;
        q.IsSet.PeerUnidiStreamCount = 1;
    }
    q.MaxAckDelayMs = s.maxAckDelayMs;
    q.IsSet.MaxAckDelayMs = 1;
    // Credit per incoming one-way stream. msquic's 64 KB lets one stream move 64 KB a round
    // trip: a 4 MB file piece at 40 ms would crawl at 1.6 MB/s, and so would a big keyframe.
    q.StreamRecvWindowUnidiDefault = 1u << 20;
    q.IsSet.StreamRecvWindowUnidiDefault = 1;
    // Audio goes as datagrams (late audio is worse than lost audio). Both ends take them.
    q.DatagramReceiveEnabled = 1;
    q.IsSet.DatagramReceiveEnabled = 1;
    if (s.bbr) {
        q.CongestionControlAlgorithm = QUIC_CONGESTION_CONTROL_ALGORITHM_BBR;
        q.IsSet.CongestionControlAlgorithm = 1;
    }
    return q;
}

struct SendBuf {
    QUIC_BUFFER qb[1];
    std::vector<uint8_t> data;
    bool sent = false; // a datagram that has left (counted out of Session::datagramsOut_)
};
} // namespace

bool QuicInit(std::string &err) {
    std::lock_guard lock(g_init_mu);
    if (g_api) return true;
    QUIC_STATUS st = MsQuicOpen2(&g_api);
    if (QUIC_FAILED(st)) {
        err = status_text("MsQuicOpen2", st);
        g_api = nullptr;
        return false;
    }
    const QUIC_REGISTRATION_CONFIG cfg = {"quicremote", QUIC_EXECUTION_PROFILE_LOW_LATENCY};
    st = g_api->RegistrationOpen(&cfg, &g_reg);
    if (QUIC_FAILED(st)) {
        err = status_text("RegistrationOpen", st);
        MsQuicClose(g_api);
        g_api = nullptr;
        return false;
    }
    return true;
}

void QuicShutdown() {
    std::lock_guard lock(g_init_mu);
    if (!g_api) return;
    g_api->RegistrationClose(g_reg);
    g_reg = nullptr;
    MsQuicClose(g_api);
    g_api = nullptr;
}

const QUIC_API_TABLE *QuicApi() { return g_api; }

uint64_t NowUs() {
    static const int64_t freq = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return f.QuadPart;
    }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (uint64_t)(c.QuadPart / freq * 1000000 + c.QuadPart % freq * 1000000 / freq);
}

// ------------------------------------------------------------------ session

struct Session::StreamState {
    Session *owner;
    HQUIC h;
    bool control;
    bool frame; // inbound video frame stream
    bool overflow = false;
    bool closedByOwner = false; // ~Session closes this handle, not the SHUTDOWN_COMPLETE handler
    std::vector<uint8_t> buf;
    // Outbound video frame (host side): reported once, through OnFrameAcked.
    bool outFrame = false;
    bool outBulk = false; // outbound bulk stream: counted in PendingBulkBytes until it ends
    bool reported = false;
    uint64_t displayId = 0, seq = 0, sentUs = 0;
    size_t bytes = 0;
};

static QUIC_STATUS QUIC_API ConnCb(HQUIC, void *ctx, QUIC_CONNECTION_EVENT *ev) {
    return static_cast<Session *>(ctx)->OnConnectionEvent(ev);
}

static QUIC_STATUS QUIC_API StreamCb(HQUIC stream, void *ctx, QUIC_STREAM_EVENT *ev) {
    auto *st = static_cast<Session::StreamState *>(ctx);
    return st->owner->OnStreamEvent(stream, ev);
}

Session::Session(HQUIC conn, bool server, SessionHandler *h, const TransportSettings &s)
    : conn_(conn), server_(server), handler_(h), settings_(s) {}

// Never from a callback. ConnectionClose on a connection that has not finished shutting down
// aborts it silently (the CONNECTION_CLOSE frame may never leave), so wait for SHUTDOWN_COMPLETE
// first; ConnectionClose then also waits for that callback to return.
Session::~Session() {
    if (conn_) {
        if (started_) {
            std::unique_lock lock(mu_);
            if (!closedCv_.wait_for(lock, std::chrono::seconds(2), [&] { return closed_.load(); })) {
                lock.unlock();
                g_api->ConnectionShutdown(conn_, QUIC_CONNECTION_SHUTDOWN_FLAG_SILENT, 0); // completes at once
                lock.lock();
                closedCv_.wait(lock, [&] { return closed_.load(); });
            }
        }
        // The connection is done, so no stream event comes on its own any more. A stream that
        // was started just before the connection ended can be left without its SHUTDOWN_COMPLETE
        // (seen: viewer opens control, sends HELLO, closes at once); its open handle would keep
        // the connection alive and RegistrationClose waiting forever. Close what is left.
        std::vector<HQUIC> left;
        {
            std::lock_guard lock(mu_);
            for (auto *st : streams_) {
                st->closedByOwner = true;
                left.push_back(st->h);
            }
        }
        for (HQUIC h : left) g_api->StreamClose(h);
        g_api->ConnectionClose(conn_);
    }
    for (auto *st : streams_) delete st;
}

void Session::SetPin(const uint8_t pin[32]) {
    memcpy(pin_, pin, 32);
    havePin_ = true;
}

Session::StreamState *Session::stateFor(HQUIC stream) {
    for (auto *st : streams_)
        if (st->h == stream) return st;
    return nullptr;
}

bool Session::OpenControlStream() {
    HQUIC s = nullptr;
    auto *st = new StreamState{this, nullptr, true, false};
    if (QUIC_FAILED(g_api->StreamOpen(conn_, QUIC_STREAM_OPEN_FLAG_NONE, StreamCb, st, &s))) {
        delete st;
        return false;
    }
    st->h = s;
    if (QUIC_FAILED(g_api->StreamStart(s, QUIC_STREAM_START_FLAG_IMMEDIATE))) {
        g_api->StreamClose(s);
        delete st;
        return false;
    }
    std::lock_guard lock(mu_);
    control_ = s;
    streams_.push_back(st);
    return true;
}

bool Session::sendOn(HQUIC stream, std::vector<uint8_t> &&bytes, bool fin) {
    auto *sb = new SendBuf;
    sb->data = std::move(bytes);
    sb->qb[0].Buffer = sb->data.data();
    sb->qb[0].Length = (uint32_t)sb->data.size();
    QUIC_STATUS st = g_api->StreamSend(stream, sb->qb, 1, fin ? QUIC_SEND_FLAG_FIN : QUIC_SEND_FLAG_NONE, sb);
    if (QUIC_FAILED(st)) {
        delete sb;
        return false;
    }
    return true;
}

bool Session::SendControl(const qr_msg &m) {
    qr_writer count;
    qr_writer_init(&count, nullptr, 0);
    if (qr_msg_encode(&count, &m) != QR_OK) return false;
    std::vector<uint8_t> bytes(count.len);
    qr_writer w;
    qr_writer_init(&w, bytes.data(), bytes.size());
    if (qr_msg_encode(&w, &m) != QR_OK) return false;
    HQUIC c;
    {
        std::lock_guard lock(mu_);
        c = control_;
    }
    return c && sendOn(c, std::move(bytes), false);
}

bool Session::SendFrame(const qr_frame_header &h, const uint8_t *data, size_t len) {
    if (!server_ || closed_) return false;
    qr_msg m;
    memset(&m, 0, sizeof m);
    m.type = QR_MSG_FRAME;
    m.u.frame = h;
    uint8_t hdr[128];
    qr_writer w;
    qr_writer_init(&w, hdr, sizeof hdr);
    if (qr_msg_encode(&w, &m) != QR_OK) return false;
    std::vector<uint8_t> bytes(w.len + len);
    memcpy(bytes.data(), hdr, w.len);
    if (len) memcpy(bytes.data() + w.len, data, len);

    auto *st = new StreamState{this, nullptr, false, false};
    st->outFrame = true;
    st->displayId = h.display_id;
    st->seq = h.seq;
    st->sentUs = NowUs();
    st->bytes = bytes.size();
    HQUIC s = nullptr;
    if (QUIC_FAILED(g_api->StreamOpen(conn_, QUIC_STREAM_OPEN_FLAG_UNIDIRECTIONAL, StreamCb, st, &s))) {
        delete st;
        return false;
    }
    st->h = s;
    {
        std::lock_guard lock(mu_);
        streams_.push_back(st);
    }
    // Start is queued until the viewer allows another stream (maxFramesInFlight).
    if (QUIC_FAILED(g_api->StreamStart(s, QUIC_STREAM_START_FLAG_NONE)) || !sendOn(s, std::move(bytes), true)) {
        g_api->StreamShutdown(s, QUIC_STREAM_SHUTDOWN_FLAG_ABORT, 0);
        return false;
    }
    return true;
}

bool Session::SendBulk(const qr_bulk &h, const uint8_t *data, size_t len) {
    if (closed_ || len > settings_.maxFrameBytes) return false;
    qr_msg m;
    memset(&m, 0, sizeof m);
    m.type = QR_MSG_BULK;
    m.u.bulk = h;
    uint8_t hdr[64];
    qr_writer w;
    qr_writer_init(&w, hdr, sizeof hdr);
    if (qr_msg_encode(&w, &m) != QR_OK) return false;
    std::vector<uint8_t> bytes(w.len + len);
    memcpy(bytes.data(), hdr, w.len);
    if (len) memcpy(bytes.data() + w.len, data, len);

    auto *st = new StreamState{this, nullptr, false, false};
    st->outBulk = true;
    st->bytes = bytes.size();
    HQUIC s = nullptr;
    if (QUIC_FAILED(g_api->StreamOpen(conn_, QUIC_STREAM_OPEN_FLAG_UNIDIRECTIONAL, StreamCb, st, &s))) {
        delete st;
        return false;
    }
    st->h = s;
    {
        std::lock_guard lock(mu_);
        streams_.push_back(st);
    }
    // Below video (msquic's default is 0x7FFF): a file never holds up the picture.
    uint16_t priority = 0x1000;
    g_api->SetParam(s, QUIC_PARAM_STREAM_PRIORITY, sizeof priority, &priority);
    if (QUIC_FAILED(g_api->StreamStart(s, QUIC_STREAM_START_FLAG_NONE)) || !sendOn(s, std::move(bytes), true)) {
        g_api->StreamShutdown(s, QUIC_STREAM_SHUTDOWN_FLAG_ABORT, 0);
        return false;
    }
    return true;
}

size_t Session::PendingBulkBytes() {
    std::lock_guard lock(mu_);
    size_t n = 0;
    for (auto *st : streams_)
        if (st->outBulk) n += st->bytes;
    return n;
}

Outbound Session::Pending(uint64_t displayId) {
    Outbound o;
    std::lock_guard lock(mu_);
    for (auto *st : streams_) {
        if (!st->outFrame || st->reported || st->displayId != displayId) continue;
        o.frames++;
        o.bytes += st->bytes;
        if (!o.oldestSentUs || st->sentUs < o.oldestSentUs) o.oldestSentUs = st->sentUs;
    }
    return o;
}

bool Session::Stats(LinkStats &out) {
    if (closed_ || !conn_) return false;
    QUIC_STATISTICS_V2 q;
    memset(&q, 0, sizeof q);
    uint32_t len = sizeof q;
    if (QUIC_FAILED(g_api->GetParam(conn_, QUIC_PARAM_CONN_STATISTICS_V2, &len, &q))) return false;
    out.rttUs = q.Rtt;
    out.minRttUs = q.MinRtt;
    out.rttVarUs = q.RttVariance;
    out.cwnd = q.SendCongestionWindow;
    out.mtu = q.SendPathMtu;
    out.sentPackets = q.SendTotalPackets;
    out.lostPackets = q.SendSuspectedLostPackets - std::min(q.SendSuspectedLostPackets, q.SendSpuriousLostPackets);
    out.sentBytes = q.SendTotalBytes;
    out.recvBytes = q.RecvTotalBytes;
    out.congestionEvents = q.SendCongestionCount;
    out.persistentCongestion = q.SendPersistentCongestionCount;
    out.recvPackets = q.RecvTotalPackets;
    out.recvAcks = q.RecvValidAckFrames;
    out.recvDecryptFailures = q.RecvDecryptionFailures;
    out.recvDropped = q.RecvDroppedPackets;
    out.ackedFrames = ackedFrames_.load();
    out.waitCongestionUs = waitCongestionUs_.load();
    out.waitPacingUs = waitPacingUs_.load();
    out.waitConnFlowUs = waitConnFlowUs_.load();
    out.waitStreamIdsUs = waitStreamIdsUs_.load();
    out.waitStreamFlowUs = waitStreamFlowUs_.load();
    out.waitSchedulingUs = waitSchedulingUs_.load();
    return true;
}

void Session::Release() {
    if (--holds_ == 0 && owner) owner->WakeReaper();
}

bool Session::SendDatagram(const uint8_t *data, size_t len) {
    if (closed_ || !connected_ || !len || len > maxDatagram_.load()) return false;
    auto *sb = new SendBuf;
    sb->data.assign(data, data + len);
    sb->qb[0].Buffer = sb->data.data();
    sb->qb[0].Length = (uint32_t)len;
    datagramsOut_++;
    if (QUIC_FAILED(g_api->DatagramSend(conn_, sb->qb, 1, QUIC_SEND_FLAG_NONE, sb))) {
        datagramsOut_--;
        delete sb;
        return false;
    }
    return true;
}

void Session::Close(uint64_t appError) {
    if (!closed_) g_api->ConnectionShutdown(conn_, QUIC_CONNECTION_SHUTDOWN_FLAG_NONE, appError);
}

void Session::handleControlBytes(StreamState &st) {
    size_t off = 0, total = 0;
    for (;;) {
        int rc = qr_msg_peek(st.buf.data() + off, st.buf.size() - off, &total);
        if (rc == QR_E_TRUNCATED) break;
        if (rc != QR_OK) {
            g_api->ConnectionShutdown(conn_, QUIC_CONNECTION_SHUTDOWN_FLAG_NONE, QR_ERR_PROTOCOL);
            return;
        }
        qr_msg m;
        rc = qr_msg_decode(st.buf.data() + off, total, &m);
        if (rc == QR_OK) {
            if (m.type != QR_MSG_FRAME) handler_->OnControl(*this, m);
        } else if (rc != QR_E_UNKNOWN) {
            g_api->ConnectionShutdown(conn_, QUIC_CONNECTION_SHUTDOWN_FLAG_NONE, QR_ERR_PROTOCOL);
            return;
        }
        off += total;
    }
    st.buf.erase(st.buf.begin(), st.buf.begin() + (ptrdiff_t)off);
}

void Session::finishFrameStream(StreamState &st) {
    size_t total = 0;
    if (st.overflow || qr_msg_peek(st.buf.data(), st.buf.size(), &total) != QR_OK) return;
    qr_msg m;
    if (qr_msg_decode(st.buf.data(), total, &m) != QR_OK) return;
    if (m.type == QR_MSG_FRAME && !server_) handler_->OnFrame(*this, m.u.frame, st.buf.data() + total, st.buf.size() - total);
    else if (m.type == QR_MSG_BULK) handler_->OnBulk(*this, m.u.bulk, st.buf.data() + total, st.buf.size() - total);
}

QUIC_STATUS Session::OnStreamEvent(HQUIC stream, QUIC_STREAM_EVENT *ev) {
    StreamState *st;
    {
        std::lock_guard lock(mu_);
        st = stateFor(stream);
    }
    switch (ev->Type) {
    case QUIC_STREAM_EVENT_SEND_COMPLETE:
        delete static_cast<SendBuf *>(ev->SEND_COMPLETE.ClientContext);
        break;
    case QUIC_STREAM_EVENT_SEND_SHUTDOWN_COMPLETE: {
        // Graceful = the FIN, and so every byte before it, was acknowledged.
        bool report = false;
        uint64_t displayId = 0, seq = 0, sentUs = 0;
        size_t bytes = 0;
        {
            std::lock_guard lock(mu_);
            if (st && st->outFrame && !st->reported) {
                st->reported = report = true;
                displayId = st->displayId;
                seq = st->seq;
                sentUs = st->sentUs;
                bytes = st->bytes;
            }
        }
        if (report && ev->SEND_SHUTDOWN_COMPLETE.Graceful) {
            // Where the frame waited before it left: on msquic's own thread, so inline.
            QUIC_STREAM_STATISTICS ss;
            memset(&ss, 0, sizeof ss);
            uint32_t len = sizeof ss;
            if (QUIC_SUCCEEDED(g_api->GetParam(stream, QUIC_PARAM_STREAM_STATISTICS, &len, &ss))) {
                ackedFrames_++;
                waitCongestionUs_ += ss.ConnBlockedByCongestionControlUs;
                waitPacingUs_ += ss.ConnBlockedByPacingUs;
                waitConnFlowUs_ += ss.ConnBlockedByFlowControlUs;
                waitStreamIdsUs_ += ss.StreamBlockedByIdFlowControlUs;
                waitStreamFlowUs_ += ss.StreamBlockedByFlowControlUs;
                waitSchedulingUs_ += ss.ConnBlockedBySchedulingUs;
            }
        }
        if (report) handler_->OnFrameAcked(*this, displayId, seq, sentUs, bytes, ev->SEND_SHUTDOWN_COMPLETE.Graceful != 0);
        break;
    }
    case QUIC_STREAM_EVENT_RECEIVE:
        if (!st) break;
        for (uint32_t i = 0; i < ev->RECEIVE.BufferCount; i++) {
            const QUIC_BUFFER &b = ev->RECEIVE.Buffers[i];
            size_t limit = st->control ? 2u * QR_MAX_MESSAGE : settings_.maxFrameBytes + 256u;
            if (st->buf.size() + b.Length > limit) {
                st->overflow = true;
                break;
            }
            st->buf.insert(st->buf.end(), b.Buffer, b.Buffer + b.Length);
        }
        if (st->overflow) {
            if (st->control) g_api->ConnectionShutdown(conn_, QUIC_CONNECTION_SHUTDOWN_FLAG_NONE, QR_ERR_PROTOCOL);
            else g_api->StreamShutdown(stream, QUIC_STREAM_SHUTDOWN_FLAG_ABORT, 0);
            st->buf.clear();
        } else if (st->control) {
            handleControlBytes(*st);
        }
        break;
    case QUIC_STREAM_EVENT_PEER_SEND_SHUTDOWN:
        if (st && st->frame) finishFrameStream(*st);
        break;
    case QUIC_STREAM_EVENT_PEER_SEND_ABORTED:
        if (st) {
            st->overflow = true; // a reset frame is dropped, never decoded
            st->buf.clear();
        }
        break;
    case QUIC_STREAM_EVENT_SHUTDOWN_COMPLETE: {
        bool closeHere = !ev->SHUTDOWN_COMPLETE.AppCloseInProgress;
        bool report = false;
        uint64_t displayId = 0, seq = 0, sentUs = 0;
        size_t bytes = 0;
        {
            std::lock_guard lock(mu_);
            for (size_t i = 0; i < streams_.size(); i++) {
                if (streams_[i]->h == stream) {
                    if (streams_[i]->closedByOwner) closeHere = false;
                    if (streams_[i]->outFrame && !streams_[i]->reported && !streams_[i]->closedByOwner) {
                        report = true; // ended without SEND_SHUTDOWN_COMPLETE: not delivered
                        displayId = streams_[i]->displayId;
                        seq = streams_[i]->seq;
                        sentUs = streams_[i]->sentUs;
                        bytes = streams_[i]->bytes;
                    }
                    delete streams_[i];
                    streams_.erase(streams_.begin() + (ptrdiff_t)i);
                    break;
                }
            }
            if (control_ == stream) control_ = nullptr;
        }
        if (report) handler_->OnFrameAcked(*this, displayId, seq, sentUs, bytes, false);
        if (closeHere) g_api->StreamClose(stream);
        break;
    }
    default:
        break;
    }
    return QUIC_STATUS_SUCCESS;
}

QUIC_STATUS Session::OnConnectionEvent(QUIC_CONNECTION_EVENT *ev) {
    switch (ev->Type) {
    case QUIC_CONNECTION_EVENT_PEER_CERTIFICATE_RECEIVED: {
        if (!havePin_) return QUIC_STATUS_SUCCESS;
        auto *der = reinterpret_cast<QUIC_BUFFER *>(ev->PEER_CERTIFICATE_RECEIVED.Certificate);
        uint8_t got[32];
        if (!der || !der->Buffer || !Sha256(der->Buffer, der->Length, got)) return QUIC_STATUS_BAD_CERTIFICATE;
        volatile uint8_t diff = 0;
        for (int i = 0; i < 32; i++) diff |= (uint8_t)(got[i] ^ pin_[i]);
        if (diff) return QUIC_STATUS_BAD_CERTIFICATE;
        pinChecked_ = true;
        return QUIC_STATUS_SUCCESS;
    }
    case QUIC_CONNECTION_EVENT_CONNECTED:
        if (!server_ && (!havePin_ || !pinChecked_)) {
            // Never talk to a host whose certificate we did not check.
            g_api->ConnectionShutdown(conn_, QUIC_CONNECTION_SHUTDOWN_FLAG_NONE, QR_ERR_PROTOCOL);
            return QUIC_STATUS_SUCCESS;
        }
        connected_ = true;
        if (!server_ && !OpenControlStream()) {
            g_api->ConnectionShutdown(conn_, QUIC_CONNECTION_SHUTDOWN_FLAG_NONE, QR_ERR_INTERNAL);
            return QUIC_STATUS_SUCCESS;
        }
        handler_->OnConnected(*this);
        break;
    case QUIC_CONNECTION_EVENT_PEER_STREAM_STARTED: {
        HQUIC s = ev->PEER_STREAM_STARTED.Stream;
        bool uni = (ev->PEER_STREAM_STARTED.Flags & QUIC_STREAM_OPEN_FLAG_UNIDIRECTIONAL) != 0;
        auto *st = new StreamState{this, s, false, false};
        bool accept;
        {
            std::lock_guard lock(mu_);
            if (server_ && !uni && !control_) {
                st->control = true;
                control_ = s;
                accept = true;
            } else if (uni) { // video frames (to the viewer) or bulk (either way), read at FIN
                st->frame = true;
                accept = true;
            } else {
                accept = false;
            }
            streams_.push_back(st);
        }
        g_api->SetCallbackHandler(s, (void *)StreamCb, st);
        if (!accept) g_api->StreamShutdown(s, QUIC_STREAM_SHUTDOWN_FLAG_ABORT, QR_ERR_PROTOCOL);
        break;
    }
    case QUIC_CONNECTION_EVENT_DATAGRAM_STATE_CHANGED:
        maxDatagram_ = ev->DATAGRAM_STATE_CHANGED.SendEnabled ? ev->DATAGRAM_STATE_CHANGED.MaxSendLength : 0;
        break;
    case QUIC_CONNECTION_EVENT_DATAGRAM_RECEIVED: {
        const QUIC_BUFFER *b = ev->DATAGRAM_RECEIVED.Buffer;
        if (b && b->Length) handler_->OnDatagram(*this, b->Buffer, b->Length);
        break;
    }
    case QUIC_CONNECTION_EVENT_DATAGRAM_SEND_STATE_CHANGED: {
        // Waiting counts only until it leaves (SENT or any later state): in flight is not waiting.
        auto *sb = static_cast<SendBuf *>(ev->DATAGRAM_SEND_STATE_CHANGED.ClientContext);
        if (!sb->sent && ev->DATAGRAM_SEND_STATE_CHANGED.State != QUIC_DATAGRAM_SEND_UNKNOWN) {
            sb->sent = true;
            datagramsOut_--;
        }
        if (QUIC_DATAGRAM_SEND_STATE_IS_FINAL(ev->DATAGRAM_SEND_STATE_CHANGED.State)) delete sb;
        break;
    }
    case QUIC_CONNECTION_EVENT_SHUTDOWN_INITIATED_BY_TRANSPORT:
        transportStatus_ = ev->SHUTDOWN_INITIATED_BY_TRANSPORT.Status;
        break;
    case QUIC_CONNECTION_EVENT_SHUTDOWN_INITIATED_BY_PEER:
        appError_ = ev->SHUTDOWN_INITIATED_BY_PEER.ErrorCode;
        break;
    case QUIC_CONNECTION_EVENT_SHUTDOWN_COMPLETE: {
        connected_ = false;
        handler_->OnClosed(*this, transportStatus_, appError_);
        {
            std::lock_guard lock(mu_);
            closed_ = true;
            closedCv_.notify_all();
        }
        if (owner) owner->WakeReaper();
        break;
    }
    default:
        break;
    }
    return QUIC_STATUS_SUCCESS;
}

// ------------------------------------------------------------------- server

static QUIC_STATUS QUIC_API ListenerCb(HQUIC, void *ctx, QUIC_LISTENER_EVENT *ev) {
    return static_cast<Server *>(ctx)->OnListenerEvent(ev);
}

Server::~Server() { Stop(); }

bool Server::Start(const HostCert &cert, uint16_t port, SessionHandler *handler, const TransportSettings &s, std::string &err) {
    if (!QuicInit(err)) return false;
    if (listener_ || reaper_.joinable()) {
        err = "server already started";
        return false;
    }
    handler_ = handler;
    settings_ = s;
    stopping_ = false;
    reaper_ = std::thread([this] { reapLoop(); });
    QUIC_SETTINGS qs = make_settings(s, true);
    QUIC_STATUS st = g_api->ConfigurationOpen(g_reg, &kAlpn, 1, &qs, sizeof qs, nullptr, &config_);
    if (QUIC_FAILED(st)) {
        err = status_text("ConfigurationOpen", st);
        return false;
    }
    QUIC_CERTIFICATE_PKCS12 p12{};
    p12.Asn1Blob = cert.pfx.data();
    p12.Asn1BlobLength = (uint32_t)cert.pfx.size();
    p12.PrivateKeyPassword = nullptr; // no MAC, no encryption (see qr_cert.h)
    QUIC_CREDENTIAL_CONFIG cred;
    memset(&cred, 0, sizeof cred);
    cred.Type = QUIC_CREDENTIAL_TYPE_CERTIFICATE_PKCS12;
    cred.Flags = QUIC_CREDENTIAL_FLAG_NONE;
    cred.CertificatePkcs12 = &p12;
    st = g_api->ConfigurationLoadCredential(config_, &cred);
    if (QUIC_FAILED(st)) {
        err = status_text("ConfigurationLoadCredential(server)", st);
        return false;
    }
    st = g_api->ListenerOpen(g_reg, ListenerCb, this, &listener_);
    if (QUIC_FAILED(st)) {
        err = status_text("ListenerOpen", st);
        return false;
    }
    QUIC_ADDR addr;
    memset(&addr, 0, sizeof addr);
    QuicAddrSetFamily(&addr, QUIC_ADDRESS_FAMILY_UNSPEC);
    QuicAddrSetPort(&addr, port);
    st = g_api->ListenerStart(listener_, &kAlpn, 1, &addr);
    if (QUIC_FAILED(st)) {
        err = status_text("ListenerStart", st);
        return false;
    }
    return true;
}

uint16_t Server::Port() const {
    if (!listener_) return 0;
    QUIC_ADDR addr;
    uint32_t len = sizeof addr;
    if (QUIC_FAILED(g_api->GetParam(listener_, QUIC_PARAM_LISTENER_LOCAL_ADDRESS, &len, &addr))) return 0;
    return QuicAddrGetPort(&addr);
}

static QUIC_STATUS QUIC_API RejectedConnCb(HQUIC, void *, QUIC_CONNECTION_EVENT *) { return QUIC_STATUS_SUCCESS; }

QUIC_STATUS Server::OnListenerEvent(QUIC_LISTENER_EVENT *ev) {
    if (ev->Type != QUIC_LISTENER_EVENT_NEW_CONNECTION) return QUIC_STATUS_SUCCESS;
    HQUIC conn = ev->NEW_CONNECTION.Connection;
    // This runs on the connection's own worker, so none of its events can arrive before we return.
    QUIC_STATUS st = g_api->ConnectionSetConfiguration(conn, config_);
    if (QUIC_FAILED(st)) {
        // Returning a failure hands the connection back to msquic, which closes it: no handle of ours.
        g_api->SetCallbackHandler(conn, (void *)RejectedConnCb, nullptr);
        return st;
    }
    auto *session = new Session(conn, true, handler_, settings_);
    session->owner = this;
    session->MarkStarted();
    g_api->SetCallbackHandler(conn, (void *)ConnCb, session);
    std::lock_guard lock(mu_);
    sessions_.push_back(session);
    return QUIC_STATUS_SUCCESS;
}

void Server::WakeReaper() {
    {
        std::lock_guard lock(mu_);
        reapPending_ = true;
    }
    reapCv_.notify_all();
}

void Server::reapLoop() {
    std::unique_lock lock(mu_);
    for (;;) {
        reapCv_.wait(lock, [&] { return stopping_ || reapPending_; });
        if (stopping_) return;
        reapPending_ = false;
        std::vector<Session *> dead;
        for (size_t i = 0; i < sessions_.size();) {
            if (sessions_[i]->closed() && !sessions_[i]->held()) {
                dead.push_back(sessions_[i]);
                sessions_.erase(sessions_.begin() + (ptrdiff_t)i);
            } else {
                i++;
            }
        }
        lock.unlock();
        for (auto *s : dead) delete s; // ConnectionClose waits for the closing callback to return
        lock.lock();
    }
}

void Server::Stop() {
    if (listener_) {
        g_api->ListenerClose(listener_); // stops and waits
        listener_ = nullptr;
    }
    {
        std::lock_guard lock(mu_);
        stopping_ = true;
    }
    reapCv_.notify_all();
    if (reaper_.joinable()) reaper_.join();
    std::vector<Session *> sessions;
    {
        std::lock_guard lock(mu_);
        sessions.swap(sessions_);
    }
    for (auto *s : sessions) s->Close(0); // all at once, then wait for each
    for (auto *s : sessions) {
        // A holder sees closed() and lets go; freeing it under them would be use-after-free.
        std::unique_lock lock(mu_);
        reapCv_.wait(lock, [&] { return !s->held(); });
    }
    for (auto *s : sessions) delete s;
    if (config_) {
        g_api->ConfigurationClose(config_);
        config_ = nullptr;
    }
}

// ------------------------------------------------------------------- client

Client::~Client() { Close(); }

bool Client::Connect(const std::string &host, uint16_t port, uint16_t localPort, const uint8_t pin[32], SessionHandler *handler,
                     const TransportSettings &s, std::string &err) {
    if (!QuicInit(err)) return false;
    if (!pin) {
        err = "a certificate pin is required";
        return false;
    }
    // Resolve to a numeric address so the local address family matches.
    addrinfo hints{};
    hints.ai_socktype = SOCK_DGRAM;
    addrinfo *res = nullptr;
    if (getaddrinfo(host.c_str(), nullptr, &hints, &res) != 0 || !res) {
        err = "cannot resolve " + host;
        return false;
    }
    char ip[64] = {};
    int family = res->ai_family;
    if (family == AF_INET) inet_ntop(AF_INET, &((sockaddr_in *)res->ai_addr)->sin_addr, ip, sizeof ip);
    else inet_ntop(AF_INET6, &((sockaddr_in6 *)res->ai_addr)->sin6_addr, ip, sizeof ip);
    freeaddrinfo(res);

    QUIC_SETTINGS qs = make_settings(s, false);
    QUIC_STATUS st = g_api->ConfigurationOpen(g_reg, &kAlpn, 1, &qs, sizeof qs, nullptr, &config_);
    if (QUIC_FAILED(st)) {
        err = status_text("ConfigurationOpen", st);
        return false;
    }
    QUIC_CREDENTIAL_CONFIG cred;
    memset(&cred, 0, sizeof cred);
    cred.Type = QUIC_CREDENTIAL_TYPE_NONE;
    // No CA validation: the host's certificate is trusted only by its pinned fingerprint,
    // which Session checks in PEER_CERTIFICATE_RECEIVED (and CONNECTED refuses if it didn't run).
    cred.Flags = QUIC_CREDENTIAL_FLAG_CLIENT | QUIC_CREDENTIAL_FLAG_NO_CERTIFICATE_VALIDATION |
                 QUIC_CREDENTIAL_FLAG_INDICATE_CERTIFICATE_RECEIVED | QUIC_CREDENTIAL_FLAG_USE_PORTABLE_CERTIFICATES;
    st = g_api->ConfigurationLoadCredential(config_, &cred);
    if (QUIC_FAILED(st)) {
        err = status_text("ConfigurationLoadCredential(client)", st);
        return false;
    }
    HQUIC conn = nullptr;
    session_ = new Session(nullptr, false, handler, s);
    st = g_api->ConnectionOpen(g_reg, ConnCb, session_, &conn);
    if (QUIC_FAILED(st)) {
        delete session_;
        session_ = nullptr;
        err = status_text("ConnectionOpen", st);
        return false;
    }
    session_->AttachConnection(conn); // no events arrive before ConnectionStart
    session_->SetPin(pin);
    if (localPort) {
        QUIC_ADDR local;
        memset(&local, 0, sizeof local);
        QuicAddrSetFamily(&local, family == AF_INET ? QUIC_ADDRESS_FAMILY_INET : QUIC_ADDRESS_FAMILY_INET6);
        QuicAddrSetPort(&local, localPort);
        st = g_api->SetParam(conn, QUIC_PARAM_CONN_LOCAL_ADDRESS, sizeof local, &local);
        if (QUIC_FAILED(st)) {
            err = status_text("SetParam(local address)", st);
            return false;
        }
    }
    st = g_api->ConnectionStart(conn, config_, family == AF_INET ? QUIC_ADDRESS_FAMILY_INET : QUIC_ADDRESS_FAMILY_INET6, ip, port);
    if (QUIC_FAILED(st)) {
        err = status_text("ConnectionStart", st);
        return false;
    }
    session_->MarkStarted();
    return true;
}

void Client::Close() {
    if (session_) {
        session_->Close(0);
        delete session_;
        session_ = nullptr;
    }
    if (config_) {
        g_api->ConfigurationClose(config_);
        config_ = nullptr;
    }
}

} // namespace qr
