// QUIC transport for QuicRemote over msquic. SPDX-License-Identifier: AGPL-3.0-or-later
//
// One Session per QUIC connection:
//   - control: bidirectional stream 0, opened by the viewer, framed qr_msg messages;
//   - video: one unidirectional stream per frame from the host, FRAME header then
//     the bitstream until FIN (see qr_wire.h).
// The viewer trusts the host ONLY through a pinned SHA-256 fingerprint of the
// host's certificate; a connection where the pin was not checked is closed.
//
// Callbacks run on msquic worker threads. Handlers must be quick and thread-safe.
#pragma once
#include "qr_cert.h"
#include "qr_wire.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <msquic.h>

namespace qr {

class Session;

struct SessionHandler {
    virtual ~SessionHandler() = default;
    virtual void OnConnected(Session &) {}
    // A decoded control message. Unknown types are skipped before this is called.
    virtual void OnControl(Session &, const qr_msg &) {}
    // A complete video frame (its stream reached FIN). payload excludes the header.
    virtual void OnFrame(Session &, const qr_frame_header &, const uint8_t * /*payload*/, size_t /*len*/) {}
    // A complete bulk stream (clipboard, a piece of a file), from either side. payload excludes
    // the header. Runs on an msquic worker: copy what you need and return.
    virtual void OnBulk(Session &, const qr_bulk &, const uint8_t * /*payload*/, size_t /*len*/) {}
    // Host side: an outbound frame's stream is done. delivered = the viewer acknowledged every
    // byte (and the FIN); false = it was reset or the connection ended first. sentUs is when
    // SendFrame queued it (NowUs clock); displayId and seq are the frame header's (each display
    // numbers its own frames). Runs on an msquic worker: keep it short.
    virtual void OnFrameAcked(Session &, uint64_t /*displayId*/, uint64_t /*seq*/, uint64_t /*sentUs*/, size_t /*bytes*/,
                              bool /*delivered*/) {}
    // A QUIC datagram (unreliable, unordered; today only audio). Runs on an msquic worker.
    virtual void OnDatagram(Session &, const uint8_t * /*data*/, size_t /*len*/) {}
    // Connection is gone. transportStatus is nonzero when the transport ended it
    // (handshake failure, pin mismatch, idle timeout); appError is the peer's or ours.
    // A server frees the Session soon after this returns unless it is held (Session::Retain).
    virtual void OnClosed(Session &, QUIC_STATUS /*transportStatus*/, uint64_t /*appError*/) {}
};

struct TransportSettings {
    uint64_t idleTimeoutMs = 30000;
    uint32_t keepAliveMs = 10000;
    uint16_t maxFramesInFlight = 64; // peer unidirectional streams the viewer allows
    uint16_t maxBulkInFlight = 16;   // peer unidirectional (bulk) streams the host allows
    // Congestion control: CUBIC unless set. msquic's BBR (v1) shrinks its window to 4 packets
    // for 200 ms+ every 10 s on a stable path (ProbeRTT: its minimum RTT only refreshes on a
    // strictly lower sample), a visible stall whenever the picture is moving. It does carry
    // far more under heavy random loss (5% at 40 ms: CUBIC ~1.5 Mbit/s), which is rare at the
    // IP layer since Wi-Fi and cellular retransmit below it. docs/quicremote/measurements.md.
    bool bbr = false;
    // Acknowledge within 1 ms instead of msquic's 25: a frame of one packet would otherwise
    // wait up to 25 ms for its ACK, which the sender would read as a queue on the path.
    uint32_t maxAckDelayMs = 1;
    size_t maxFrameBytes = 16u << 20;
};

// Microseconds on the system-wide performance counter: comparable between processes on one
// machine, so a host and a viewer on the same PC can measure one-way delay directly.
uint64_t NowUs();

// A snapshot of the connection, from msquic's statistics.
struct LinkStats {
    uint32_t rttUs = 0, minRttUs = 0, rttVarUs = 0;
    uint32_t cwnd = 0; // congestion window, bytes
    uint16_t mtu = 0;
    uint64_t sentPackets = 0, lostPackets = 0, sentBytes = 0, recvBytes = 0;
    uint32_t congestionEvents = 0;
    uint32_t persistentCongestion = 0; // every packet of a whole stretch lost
    uint64_t recvPackets = 0, recvAcks = 0; // what came back: packets, and ACK frames among them
    // Datagrams msquic threw away on arrival: undecryptable (a network that merges datagrams
    // hands it several packets as one, which never decrypts), and dropped for other reasons.
    uint64_t recvDecryptFailures = 0, recvDropped = 0;
    // Frame streams the peer acknowledged in full, and the time those streams waited to go out
    // (msquic's QUIC_STREAM_STATISTICS at each one's last acknowledgement), summed over them.
    uint64_t ackedFrames = 0;
    uint64_t waitCongestionUs = 0, waitPacingUs = 0, waitConnFlowUs = 0, waitStreamIdsUs = 0, waitStreamFlowUs = 0,
             waitSchedulingUs = 0;
};

// Frames the host has queued that the viewer has not fully acknowledged yet.
struct Outbound {
    int frames = 0;
    size_t bytes = 0;
    uint64_t oldestSentUs = 0; // 0 when none
};

// Process-wide msquic API + registration. Call once; safe to call again.
bool QuicInit(std::string &err);
void QuicShutdown();
const QUIC_API_TABLE *QuicApi();

class Session {
public:
    // Control message on stream 0. Thread-safe.
    bool SendControl(const qr_msg &m);
    // One video frame on its own unidirectional stream (host side). Thread-safe.
    bool SendFrame(const qr_frame_header &h, const uint8_t *data, size_t len);
    // A bulk stream, either side, below video in priority. At most maxFrameBytes. Thread-safe.
    bool SendBulk(const qr_bulk &h, const uint8_t *data, size_t len);
    // Bulk bytes sent and not yet acknowledged: a file sender waits while this is high.
    size_t PendingBulkBytes();
    // One QUIC datagram: never retransmitted, so for data that is worthless late (audio).
    // False when the peer takes none or it is bigger than the path allows. Thread-safe.
    bool SendDatagram(const uint8_t *data, size_t len);
    // Datagrams waiting to leave (the congestion window is full); in flight ones don't count.
    int PendingDatagrams() const { return datagramsOut_.load(); }
    // Starts a graceful shutdown; OnClosed follows. Safe from any thread or callback.
    void Close(uint64_t appError = 0);
    // Backpressure: what the host has sent of one display that is not acknowledged yet. Thread-safe.
    Outbound Pending(uint64_t displayId);
    // msquic's view of the path. Thread-safe; false once the connection is gone.
    bool Stats(LinkStats &out);

    // Server side: a thread that uses the Session outside the handler's callbacks holds it,
    // so it is not freed under that thread once the connection ends. Retain inside a callback,
    // before handing the Session over; Release when that thread is done with it (never frees
    // directly, so it is safe anywhere). Server::Stop waits for every hold to be released.
    void Retain() { holds_++; }
    void Release();

    bool connected() const { return connected_.load(); }
    bool closed() const { return closed_.load(); }
    bool held() const { return holds_.load() > 0; }
    bool isServer() const { return server_; }
    void *user = nullptr; // for the handler

    // ---- internals (public for the C callbacks) ----
    Session(HQUIC conn, bool server, SessionHandler *h, const TransportSettings &s);
    ~Session();
    QUIC_STATUS OnConnectionEvent(QUIC_CONNECTION_EVENT *ev);
    QUIC_STATUS OnStreamEvent(HQUIC stream, QUIC_STREAM_EVENT *ev);
    bool OpenControlStream();
    void SetPin(const uint8_t pin[32]);
    void AttachConnection(HQUIC c) { conn_ = c; }
    void MarkStarted() { started_ = true; }
    class Server *owner = nullptr; // server side: told when the connection is gone

    struct StreamState;

private:
    StreamState *stateFor(HQUIC stream);
    void handleControlBytes(StreamState &st);
    void finishFrameStream(StreamState &st);
    bool sendOn(HQUIC stream, std::vector<uint8_t> &&bytes, bool fin);

    HQUIC conn_;
    bool server_;
    SessionHandler *handler_;
    TransportSettings settings_;
    std::mutex mu_;
    HQUIC control_ = nullptr;
    std::vector<StreamState *> streams_;
    std::atomic<bool> connected_{false};
    std::atomic<bool> closed_{false};
    std::condition_variable closedCv_;
    std::atomic<int> holds_{0};
    bool started_ = false; // ConnectionStart ran, so SHUTDOWN_COMPLETE will come
    bool havePin_ = false;
    bool pinChecked_ = false;
    uint8_t pin_[32]{};
    QUIC_STATUS transportStatus_ = 0;
    uint64_t appError_ = 0;
    std::atomic<uint32_t> maxDatagram_{0}; // 0 until the peer allows datagrams
    std::atomic<int> datagramsOut_{0};
    // LinkStats' frame-stream waits (host side), added up on msquic's thread.
    std::atomic<uint64_t> ackedFrames_{0}, waitCongestionUs_{0}, waitPacingUs_{0}, waitConnFlowUs_{0}, waitStreamIdsUs_{0},
        waitStreamFlowUs_{0}, waitSchedulingUs_{0};
};

// Host side: listens on a UDP port and accepts viewer sessions.
class Server {
public:
    ~Server();
    // port 0 = any free port. Use Port() afterwards.
    bool Start(const HostCert &cert, uint16_t port, SessionHandler *handler, const TransportSettings &s, std::string &err);
    uint16_t Port() const;
    void Stop();

    // internals
    QUIC_STATUS OnListenerEvent(QUIC_LISTENER_EVENT *ev);
    void WakeReaper();

private:
    void reapLoop();

    HQUIC config_ = nullptr;
    HQUIC listener_ = nullptr;
    SessionHandler *handler_ = nullptr;
    TransportSettings settings_;
    std::mutex mu_;
    std::vector<Session *> sessions_;
    // Frees closed sessions outside msquic's callbacks, where ConnectionClose is always allowed.
    std::thread reaper_;
    std::condition_variable reapCv_;
    bool reapPending_ = false;
    bool stopping_ = false;
};

// Viewer side: one outbound connection.
class Client {
public:
    ~Client();
    // Connect to host:port (the relay's address when relayed), optionally from a
    // fixed local UDP port (the one registered with the relay). pin = SHA-256 of
    // the host certificate.
    bool Connect(const std::string &host, uint16_t port, uint16_t localPort, const uint8_t pin[32], SessionHandler *handler,
                 const TransportSettings &s, std::string &err);
    Session *session() { return session_; }
    void Close();

private:
    HQUIC config_ = nullptr;
    Session *session_ = nullptr;
};

} // namespace qr
