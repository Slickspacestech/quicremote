// Phase 2 transport spike: synthetic frames over QUIC, direct or through the relay.
// SPDX-License-Identifier: AGPL-3.0-or-later
//
//   qr_spike host   [--port N] [--relay H:P --token HEX] [--fps 30] [--frame-bytes 40000]
//                   [--key-bytes 250000] [--key-every 60] [--seconds 10] [--bbr]
//   qr_spike viewer (--connect H:P | --relay H:P --token HEX) --pin HEX [--seconds 12] [--bbr]
//
// The host prints its certificate fingerprint; give it to the viewer as --pin.
// The viewer reports frames, frame interval, ping RTT, and "late": how much later
// each frame arrived than the fastest one did (one-way delay minus its minimum,
// so no clock sync is needed). Real capture/encode replaces the synthetic frames
// later in phase 2.
#include "qr_quic.h"
#include "qr_relay_bind.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using Clock = std::chrono::steady_clock;
static uint64_t now_us() {
    return (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count();
}

struct Args {
    std::string mode, connect, relay, token, pin;
    int port = 0, fps = 30, seconds = 10, keyEvery = 60;
    size_t frameBytes = 40000, keyBytes = 250000;
    bool bbr = false;
};

static bool parse(int argc, char **argv, Args &a) {
    if (argc < 2) return false;
    a.mode = argv[1];
    for (int i = 2; i < argc; i++) {
        std::string k = argv[i];
        auto val = [&](std::string &out) {
            if (i + 1 >= argc) return false;
            out = argv[++i];
            return true;
        };
        std::string v;
        if (k == "--bbr") a.bbr = true;
        else if (!val(v)) return false;
        else if (k == "--connect") a.connect = v;
        else if (k == "--relay") a.relay = v;
        else if (k == "--token") a.token = v;
        else if (k == "--pin") a.pin = v;
        else if (k == "--port") a.port = atoi(v.c_str());
        else if (k == "--fps") a.fps = atoi(v.c_str());
        else if (k == "--seconds") a.seconds = atoi(v.c_str());
        else if (k == "--key-every") a.keyEvery = atoi(v.c_str());
        else if (k == "--frame-bytes") a.frameBytes = (size_t)atoll(v.c_str());
        else if (k == "--key-bytes") a.keyBytes = (size_t)atoll(v.c_str());
        else return false;
    }
    return a.mode == "host" || a.mode == "viewer";
}

static bool relay_bind(const Args &a, qr::RelayBindResult &r) {
    std::vector<uint8_t> token;
    qr::Endpoint ep;
    std::string err;
    if (!qr::ParseHex(a.token, token) || !qr::ResolveEndpoint(a.relay, ep, err) ||
        !qr::RelayBind(ep, token.data(), token.size(), 0, r, err)) {
        std::fprintf(stderr, "relay bind failed: %s\n", err.empty() ? "bad --token" : err.c_str());
        return false;
    }
    std::printf("relay: bound role %u from local port %u (peer bound: %s)\n", r.role, r.local_port, r.peer_bound ? "yes" : "no");
    return true;
}

// ------------------------------------------------------------------------ host

struct Host : qr::SessionHandler {
    Args a;
    std::atomic<bool> streaming{false};
    std::thread sender;
    std::atomic<int> sessions{0};

    void OnConnected(qr::Session &) override { std::printf("host: viewer connected\n"); }
    void OnControl(qr::Session &s, const qr_msg &m) override {
        qr_msg r;
        memset(&r, 0, sizeof r);
        switch (m.type) {
        case QR_MSG_HELLO:
            std::printf("host: HELLO from %.*s\n", (int)m.u.hello.viewer_name.n, (const char *)m.u.hello.viewer_name.p);
            r.type = QR_MSG_WELCOME;
            r.u.welcome.permissions = QR_PERM_VIEW;
            r.u.welcome.display_count = 1;
            r.u.welcome.displays[0].id = 1;
            r.u.welcome.displays[0].width = 1920;
            r.u.welcome.displays[0].height = 1080;
            r.u.welcome.displays[0].dpi = 96;
            r.u.welcome.displays[0].primary = 1;
            s.SendControl(r);
            break;
        case QR_MSG_SUBSCRIBE:
            if (!streaming.exchange(true)) {
                s.Retain(); // the sender thread outlives this callback
                sender = std::thread([this, &s] {
                    stream(s);
                    s.Release();
                });
            }
            break;
        case QR_MSG_PING:
            r.type = QR_MSG_PONG;
            r.u.ping = m.u.ping;
            s.SendControl(r);
            break;
        default:
            break;
        }
    }
    void stream(qr::Session &s) {
        std::vector<uint8_t> key(a.keyBytes), delta(a.frameBytes);
        for (size_t i = 0; i < key.size(); i++) key[i] = (uint8_t)(i * 13);
        for (size_t i = 0; i < delta.size(); i++) delta[i] = (uint8_t)(i * 7);
        const auto period = std::chrono::microseconds(1000000 / std::max(1, a.fps));
        auto next = Clock::now();
        const int total = a.fps * a.seconds;
        int sent = 0;
        for (int i = 0; i < total && !s.closed(); i++) {
            std::this_thread::sleep_until(next);
            next += period;
            bool isKey = i % std::max(1, a.keyEvery) == 0;
            qr_frame_header h{};
            h.display_id = 1;
            h.seq = (uint64_t)i;
            h.capture_us = now_us();
            h.codec = QR_CODEC_H264;
            h.flags = isKey ? QR_FRAME_KEY : 0;
            h.width = 1920;
            h.height = 1080;
            const auto &buf = isKey ? key : delta;
            if (s.SendFrame(h, buf.data(), buf.size())) sent++;
        }
        qr_msg bye;
        memset(&bye, 0, sizeof bye);
        bye.type = QR_MSG_BYE;
        s.SendControl(bye);
        std::printf("host: sent %d frames\n", sent);
    }
    void OnClosed(qr::Session &, QUIC_STATUS st, uint64_t app) override {
        std::printf("host: session closed (transport 0x%08lx, app %llu)\n", (unsigned long)st, (unsigned long long)app);
        sessions++;
    }
};

static int run_host(const Args &a) {
    std::string err;
    qr::HostCert cert;
    if (!qr::MakeHostCert(cert, 13, err)) {
        std::fprintf(stderr, "cert: %s\n", err.c_str());
        return 1;
    }
    std::printf("fingerprint %s\n", qr::Hex(cert.sha256.data(), 32).c_str());
    uint16_t port = (uint16_t)a.port;
    if (!a.relay.empty()) {
        qr::RelayBindResult r;
        if (!relay_bind(a, r)) return 1;
        port = r.local_port;
    }
    Host host;
    host.a = a;
    qr::Server server;
    qr::TransportSettings ts;
    ts.bbr = a.bbr;
    if (!server.Start(cert, port, &host, ts, err)) {
        std::fprintf(stderr, "server: %s\n", err.c_str());
        return 1;
    }
    std::printf("listening on UDP %u\n", server.Port());
    std::fflush(stdout);
    while (host.sessions.load() == 0) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    if (host.sender.joinable()) host.sender.join();
    server.Stop();
    return 0;
}

// ---------------------------------------------------------------------- viewer

struct Viewer : qr::SessionHandler {
    std::mutex mu;
    std::vector<uint64_t> arrival, captured, rtts, sizes;
    std::atomic<bool> done{false}, connected{false};
    qr::Session *session = nullptr;
    uint64_t firstUs = 0, lastUs = 0;
    QUIC_STATUS closeStatus = 0;

    void OnConnected(qr::Session &s) override {
        session = &s;
        connected = true;
        qr_msg m;
        memset(&m, 0, sizeof m);
        m.type = QR_MSG_HELLO;
        static const char name[] = "qr_spike viewer";
        m.u.hello.viewer_name.p = (const uint8_t *)name;
        m.u.hello.viewer_name.n = sizeof name - 1;
        s.SendControl(m);
    }
    void OnControl(qr::Session &s, const qr_msg &m) override {
        if (m.type == QR_MSG_WELCOME) {
            qr_msg sub;
            memset(&sub, 0, sizeof sub);
            sub.type = QR_MSG_SUBSCRIBE;
            sub.u.subscribe.display_id = m.u.welcome.displays[0].id;
            sub.u.subscribe.codecs = 1u << QR_CODEC_H264;
            s.SendControl(sub);
        } else if (m.type == QR_MSG_PONG) {
            std::lock_guard lock(mu);
            rtts.push_back(now_us() - m.u.ping.timestamp_us);
        } else if (m.type == QR_MSG_BYE) {
            done = true;
        }
    }
    void OnFrame(qr::Session &, const qr_frame_header &h, const uint8_t *, size_t n) override {
        uint64_t t = now_us();
        std::lock_guard lock(mu);
        if (!firstUs) firstUs = t;
        lastUs = t;
        arrival.push_back(t);
        captured.push_back(h.capture_us);
        sizes.push_back(n);
    }
    void OnClosed(qr::Session &, QUIC_STATUS st, uint64_t) override {
        closeStatus = st;
        done = true;
    }
};

static uint64_t pct(std::vector<uint64_t> v, double p) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    size_t i = (size_t)(p * (double)(v.size() - 1) + 0.5);
    return v[std::min(i, v.size() - 1)];
}

static int run_viewer(const Args &a) {
    std::vector<uint8_t> pin;
    if (!qr::ParseHex(a.pin, pin) || pin.size() != 32) {
        std::fprintf(stderr, "--pin must be the host's 64-hex-digit fingerprint\n");
        return 2;
    }
    std::string host, err;
    uint16_t port = 0, localPort = 0;
    std::string target = a.relay.empty() ? a.connect : a.relay;
    size_t colon = target.rfind(':');
    if (colon == std::string::npos) return 2;
    host = target.substr(0, colon);
    port = (uint16_t)atoi(target.c_str() + colon + 1);
    if (!a.relay.empty()) {
        qr::RelayBindResult r;
        if (!relay_bind(a, r)) return 1;
        localPort = r.local_port;
    }
    Viewer v;
    qr::Client client;
    qr::TransportSettings ts;
    ts.bbr = a.bbr;
    if (!client.Connect(host, port, localPort, pin.data(), &v, ts, err)) {
        std::fprintf(stderr, "connect: %s\n", err.c_str());
        return 1;
    }
    auto deadline = Clock::now() + std::chrono::seconds(a.seconds);
    while (!v.done && Clock::now() < deadline) {
        if (v.connected && v.session) {
            qr_msg ping;
            memset(&ping, 0, sizeof ping);
            ping.type = QR_MSG_PING;
            ping.u.ping.timestamp_us = now_us();
            v.session->SendControl(ping);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    if (!v.connected) {
        std::fprintf(stderr, "viewer: never connected (transport status 0x%08lx)\n", (unsigned long)v.closeStatus);
        return 1;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(300)); // last pongs
    client.Close();

    std::lock_guard lock(v.mu);
    size_t n = v.arrival.size();
    std::vector<uint64_t> gaps, late;
    uint64_t bytes = 0;
    int64_t minOwd = INT64_MAX;
    for (size_t i = 0; i < n; i++) {
        bytes += v.sizes[i];
        if (i) gaps.push_back(v.arrival[i] - v.arrival[i - 1]);
        minOwd = std::min(minOwd, (int64_t)v.arrival[i] - (int64_t)v.captured[i]);
    }
    for (size_t i = 0; i < n; i++) late.push_back((uint64_t)((int64_t)v.arrival[i] - (int64_t)v.captured[i] - minOwd));
    double secs = n > 1 ? (double)(v.lastUs - v.firstUs) / 1e6 : 0;
    std::printf("frames      %zu received, %.1f fps, %.1f Mbit/s\n", n, secs > 0 ? (double)(n - 1) / secs : 0.0,
                secs > 0 ? (double)bytes * 8 / secs / 1e6 : 0.0);
    std::printf("interval    p50 %.1f ms  p95 %.1f ms  max %.1f ms\n", pct(gaps, 0.5) / 1e3, pct(gaps, 0.95) / 1e3, pct(gaps, 1.0) / 1e3);
    std::printf("late        p50 %.1f ms  p95 %.1f ms  max %.1f ms  (vs the fastest frame)\n", pct(late, 0.5) / 1e3,
                pct(late, 0.95) / 1e3, pct(late, 1.0) / 1e3);
    std::printf("ping rtt    p50 %.1f ms  p95 %.1f ms  max %.1f ms  (%zu pings)\n", pct(v.rtts, 0.5) / 1e3, pct(v.rtts, 0.95) / 1e3,
                pct(v.rtts, 1.0) / 1e3, v.rtts.size());
    return 0;
}

int main(int argc, char **argv) {
    Args a;
    if (!parse(argc, argv, a)) {
        std::fprintf(stderr,
                     "usage:\n  qr_spike host [--port N] [--relay H:P --token HEX] [--fps 30] [--frame-bytes N] [--key-bytes N] "
                     "[--key-every N] [--seconds N] [--bbr]\n"
                     "  qr_spike viewer (--connect H:P | --relay H:P --token HEX) --pin HEX [--seconds N] [--bbr]\n");
        return 2;
    }
    std::string err;
    if (!qr::QuicInit(err)) {
        std::fprintf(stderr, "QuicInit: %s\n", err.c_str());
        return 1;
    }
    int rc = a.mode == "host" ? run_host(a) : run_viewer(a);
    qr::QuicShutdown();
    return rc;
}
