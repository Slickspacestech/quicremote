// The viewer's relay proxy (qr_relay_proxy.h) against a stand-in relay on loopback that speaks
// UDP and TCP legs, can merge datagrams on their way to the viewer the way a coalescing Wi-Fi
// driver does, and can have no TCP port at all. SPDX-License-Identifier: AGPL-3.0-or-later
//
// msquic is played by a plain UDP socket talking to the proxy's loopback port, the host by a
// UDP socket registered with the stand-in relay.
#include "qr_relay.h"
#include "qr_relay_proxy.h"

#include <winsock2.h>
#include <ws2tcpip.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

static int failures;
#define CHECK(c)                                                                       \
    do {                                                                               \
        if (!(c)) {                                                                    \
            std::fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #c); \
            failures++;                                                                \
        }                                                                              \
    } while (0)

using Clock = std::chrono::steady_clock;

static uint16_t portOf(SOCKET s) {
    sockaddr_in a{};
    int n = sizeof a;
    getsockname(s, (sockaddr *)&a, &n);
    return ntohs(a.sin_port);
}

static sockaddr_in loopback(uint16_t port) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(port);
    return a;
}

static SOCKET udpSocket() {
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in a = loopback(0);
    bind(s, (sockaddr *)&a, sizeof a);
    DWORD tmo = 2000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tmo, sizeof tmo);
    return s;
}

static bool sameAddr(const sockaddr_in &a, const sockaddr_in &b) { return a.sin_port == b.sin_port && a.sin_addr.s_addr == b.sin_addr.s_addr; }

// A stand-in relay: any 58-byte token is good (role at [1], session at [2..18)); one session.
struct FakeRelay {
    SOCKET udp = INVALID_SOCKET, listener = INVALID_SOCKET;
    uint16_t port = 0;
    std::atomic<bool> stop{false}, mergeToViewer{false}, tcpBlocked{false}, viewerUdpDown{false};
    std::mutex mu;
    sockaddr_in addr[2]{}; // UDP per role (host 0, viewer 1)
    SOCKET stream[2]{INVALID_SOCKET, INVALID_SOCKET};
    bool viaStream[2]{};
    std::atomic<int> tcpBinds{0}, fromViewerTcp{0}, fromViewerUdp{0};
    std::thread udpThread, acceptThread;
    std::vector<std::thread> streams;
    std::vector<uint8_t> held; // a datagram for the viewer waiting for its merge partner

    bool start(bool withTcp) {
        for (int tries = 0; tries < 20; tries++) {
            udp = udpSocket();
            DWORD tmo = 50;
            setsockopt(udp, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tmo, sizeof tmo);
            port = portOf(udp);
            if (!withTcp) break;
            listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            sockaddr_in a = loopback(port);
            if (bind(listener, (sockaddr *)&a, sizeof a) == 0 && listen(listener, 8) == 0) break;
            closesocket(listener);
            listener = INVALID_SOCKET;
            closesocket(udp);
            udp = INVALID_SOCKET;
        }
        if (udp == INVALID_SOCKET) return false;
        udpThread = std::thread([this] { serveUdp(); });
        if (listener != INVALID_SOCKET) acceptThread = std::thread([this] { serveAccept(); });
        return true;
    }

    ~FakeRelay() {
        stop = true;
        closesocket(udp);
        if (listener != INVALID_SOCKET) closesocket(listener);
        {
            std::lock_guard<std::mutex> g(mu);
            for (SOCKET &s : stream)
                if (s != INVALID_SOCKET) shutdown(s, SD_BOTH);
        }
        if (udpThread.joinable()) udpThread.join();
        if (acceptThread.joinable()) acceptThread.join();
        for (auto &t : streams) t.join();
        for (SOCKET s : stream)
            if (s != INVALID_SOCKET) closesocket(s);
    }

    static bool sendFrame(SOCKET s, const uint8_t *p, size_t n) {
        std::vector<uint8_t> f(2 + n);
        f[0] = (uint8_t)(n >> 8);
        f[1] = (uint8_t)n;
        memcpy(f.data() + 2, p, n);
        return send(s, (const char *)f.data(), (int)f.size(), 0) == (int)f.size();
    }

    static bool readFull(SOCKET s, uint8_t *p, int n) {
        while (n > 0) {
            int got = recv(s, (char *)p, n, 0);
            if (got <= 0) return false;
            p += got;
            n -= got;
        }
        return true;
    }

    // Forward a data packet to role r (0 host, 1 viewer). mu held.
    void deliver(int r, const uint8_t *p, size_t n) {
        if (stream[r] != INVALID_SOCKET && (viaStream[r] || !addr[r].sin_port)) {
            sendFrame(stream[r], p, n);
            return;
        }
        if (!addr[r].sin_port) return;
        if (r == 1 && mergeToViewer) { // pairs of datagrams arrive as one
            if (held.empty()) {
                held.assign(p, p + n);
                return;
            }
            held.insert(held.end(), p, p + n);
            sendto(udp, (const char *)held.data(), (int)held.size(), 0, (sockaddr *)&addr[r], sizeof addr[r]);
            held.clear();
            return;
        }
        sendto(udp, (const char *)p, (int)n, 0, (sockaddr *)&addr[r], sizeof addr[r]);
    }

    void serveUdp() {
        uint8_t buf[65536];
        while (!stop) {
            sockaddr_in from{};
            int flen = sizeof from;
            int n = recvfrom(udp, (char *)buf, sizeof buf, 0, (sockaddr *)&from, &flen);
            if (n <= 0) continue;
            std::lock_guard<std::mutex> g(mu);
            if (qr_relay_is_control(buf, (size_t)n)) {
                if (n != (int)QR_RELAY_BIND_LEN || buf[3] != QR_RELAY_BIND) continue;
                const int r = buf[12 + 1] - 1;
                if (r == 1 && viewerUdpDown) continue;
                addr[r] = from;
                uint8_t reply[QR_RELAY_BOUND_LEN]{0, 'Q', 'R', QR_RELAY_BOUND};
                memcpy(reply + 4, buf + 4, 8);
                memcpy(reply + 12, buf + 12 + 2, 16);
                reply[28] = (uint8_t)(r + 1);
                reply[29] = addr[1 - r].sin_port || stream[1 - r] != INVALID_SOCKET;
                sendto(udp, (const char *)reply, sizeof reply, 0, (sockaddr *)&from, flen);
                continue;
            }
            for (int r = 0; r < 2; r++) {
                if (addr[r].sin_port && sameAddr(from, addr[r])) {
                    viaStream[r] = false;
                    if (r == 1) fromViewerUdp++;
                    deliver(1 - r, buf, (size_t)n);
                }
            }
        }
    }

    void serveAccept() {
        while (!stop) {
            SOCKET s = accept(listener, nullptr, nullptr);
            if (s == INVALID_SOCKET) return;
            if (tcpBlocked) {
                closesocket(s);
                continue;
            }
            streams.emplace_back([this, s] { serveStream(s); });
        }
    }

    void serveStream(SOCKET s) {
        uint8_t h[2], buf[65536];
        if (!readFull(s, h, 2)) return;
        int n = h[0] << 8 | h[1];
        if (n != (int)QR_RELAY_BIND_LEN || !readFull(s, buf, n) || buf[3] != QR_RELAY_BIND) {
            closesocket(s);
            return;
        }
        const int r = buf[12 + 1] - 1;
        {
            std::lock_guard<std::mutex> g(mu);
            stream[r] = s;
            uint8_t reply[QR_RELAY_BOUND_LEN]{0, 'Q', 'R', QR_RELAY_BOUND};
            memcpy(reply + 4, buf + 4, 8);
            memcpy(reply + 12, buf + 12 + 2, 16);
            reply[28] = (uint8_t)(r + 1);
            reply[29] = 1;
            sendFrame(s, reply, sizeof reply);
        }
        tcpBinds++;
        while (!stop && readFull(s, h, 2)) {
            n = h[0] << 8 | h[1];
            if (!n || !readFull(s, buf, n)) break;
            std::lock_guard<std::mutex> g(mu);
            viaStream[r] = true;
            if (r == 1) fromViewerTcp++;
            deliver(1 - r, buf, (size_t)n);
        }
        std::lock_guard<std::mutex> g(mu);
        if (stream[r] == s) {
            stream[r] = INVALID_SOCKET;
            viaStream[r] = false;
            closesocket(s);
        }
    }
};

static std::vector<uint8_t> token(uint8_t role) {
    std::vector<uint8_t> t(QR_RELAY_TOKEN_LEN, 0x5a);
    t[0] = 1;
    t[1] = role;
    return t;
}

static std::vector<uint8_t> quicLike(size_t n, uint8_t tag) {
    std::vector<uint8_t> b(n, tag);
    b[0] = 0x40 | (tag & 0x3f);
    return b;
}

// The host's end: registered over UDP.
struct Host {
    SOCKET s = udpSocket();
    sockaddr_in relay{};
    ~Host() { closesocket(s); }
    bool bind(uint16_t port) {
        relay = loopback(port);
        qr::Endpoint ep;
        memcpy(&ep.addr, &relay, sizeof relay);
        ep.len = sizeof relay;
        qr::RelayBindResult r;
        std::string err;
        auto tok = token(QR_RELAY_ROLE_HOST);
        return qr::RelayBindOn(s, ep, tok.data(), tok.size(), r, err);
    }
    void send(const std::vector<uint8_t> &b) { sendto(s, (const char *)b.data(), (int)b.size(), 0, (sockaddr *)&relay, sizeof relay); }
    std::vector<uint8_t> recv() {
        uint8_t buf[65536];
        int n = ::recv(s, (char *)buf, sizeof buf, 0);
        return n > 0 ? std::vector<uint8_t>(buf, buf + n) : std::vector<uint8_t>{};
    }
};

// msquic's stand-in: talks to the proxy's loopback port.
struct Quic {
    SOCKET s = udpSocket();
    sockaddr_in proxy{};
    explicit Quic(uint16_t port) : proxy(loopback(port)) {}
    ~Quic() { closesocket(s); }
    void send(const std::vector<uint8_t> &b) { sendto(s, (const char *)b.data(), (int)b.size(), 0, (sockaddr *)&proxy, sizeof proxy); }
    std::vector<uint8_t> recv() {
        uint8_t buf[65536];
        int n = ::recv(s, (char *)buf, sizeof buf, 0);
        return n > 0 ? std::vector<uint8_t>(buf, buf + n) : std::vector<uint8_t>{};
    }
};

struct Logged {
    std::mutex mu;
    std::string text;
    std::function<void(const std::string &)> fn() {
        return [this](const std::string &l) {
            std::lock_guard<std::mutex> g(mu);
            text += l + "\n";
        };
    }
    bool has(const char *what) {
        std::lock_guard<std::mutex> g(mu);
        return text.find(what) != std::string::npos;
    }
};

static bool eventually(const std::function<bool()> &cond, int ms = 3000) {
    const auto end = Clock::now() + std::chrono::milliseconds(ms);
    while (Clock::now() < end) {
        if (cond()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return cond();
}

static qr::RelayProxy::Config config(uint16_t port, Logged &log, bool forceTcp = false) {
    qr::RelayProxy::Config c;
    sockaddr_in a = loopback(port);
    memcpy(&c.relay.addr, &a, sizeof a);
    c.relay.len = sizeof a;
    c.token = token(QR_RELAY_ROLE_VIEWER);
    c.forceTcp = forceTcp;
    c.log = log.fn();
    return c;
}

// Plain UDP both ways; the TCP leg binds as a standby and carries nothing.
static void test_udp_with_standby() {
    FakeRelay relay;
    CHECK(relay.start(true));
    Host host;
    CHECK(host.bind(relay.port));
    Logged log;
    qr::RelayProxy proxy;
    qr::RelayBindResult bound;
    std::string err;
    CHECK(proxy.Start(config(relay.port, log), bound, err));
    CHECK(bound.peer_bound && bound.role == QR_RELAY_ROLE_VIEWER);
    Quic quic(proxy.LoopbackPort());
    CHECK(eventually([&] { return proxy.TcpReady(); }));

    auto up = quicLike(1200, 1), down = quicLike(1220, 2);
    quic.send(up);
    CHECK(host.recv() == up);
    host.send(down);
    CHECK(quic.recv() == down);
    CHECK(!proxy.OnTcp() && proxy.Label().empty());
    auto st = proxy.Stats();
    CHECK(st.upUdp == 1 && st.downUdp == 1 && st.upTcp == 0 && st.merged == 0);
    CHECK(relay.tcpBinds == 1 && relay.fromViewerTcp == 0);

    // A reconnect re-BINDs from the same port.
    proxy.Rebind();
    host.send(down);
    CHECK(quic.recv() == down);
}

// The network merges datagrams on the way in: the proxy moves to TCP and the session goes on.
static void test_merged_moves_to_tcp() {
    FakeRelay relay;
    CHECK(relay.start(true));
    Host host;
    CHECK(host.bind(relay.port));
    Logged log;
    qr::RelayProxy proxy;
    qr::RelayBindResult bound;
    std::string err;
    CHECK(proxy.Start(config(relay.port, log), bound, err));
    Quic quic(proxy.LoopbackPort());
    CHECK(eventually([&] { return proxy.TcpReady(); }));
    quic.send(quicLike(100, 3)); // msquic's address, and the viewer's first packet
    CHECK(!host.recv().empty());

    relay.mergeToViewer = true;
    host.send(quicLike(1220, 4));
    host.send(quicLike(1220, 5)); // these two arrive as one 2440-byte datagram
    CHECK(eventually([&] { return proxy.OnTcp(); }));
    CHECK(proxy.Merged() == 1);
    CHECK(log.has("2440-byte datagram") && log.has("moved to the relay's TCP leg"));
    CHECK(proxy.Label().find("merges UDP packets") != std::string::npos);

    // msquic's next packet goes over TCP, which moves the relay's answers there too.
    auto up = quicLike(60, 6);
    quic.send(up);
    CHECK(host.recv() == up);
    CHECK(relay.fromViewerTcp == 1);
    for (uint8_t i = 0; i < 6; i++) {
        auto down = quicLike(1220, (uint8_t)(10 + i)); // merging still on: TCP avoids it
        host.send(down);
        CHECK(quic.recv() == down);
    }
    auto st = proxy.Stats();
    CHECK(st.downTcp == 6 && st.upTcp == 1);
}

// --relay-tcp: TCP from the first packet; UDP to the viewer can be dead.
static void test_force_tcp() {
    FakeRelay relay;
    CHECK(relay.start(true));
    Host host;
    CHECK(host.bind(relay.port));
    Logged log;
    qr::RelayProxy proxy;
    qr::RelayBindResult bound;
    std::string err;
    CHECK(proxy.Start(config(relay.port, log, true), bound, err));
    CHECK(proxy.OnTcp() && proxy.Label() == "relay over TCP");
    Quic quic(proxy.LoopbackPort());
    auto up = quicLike(1200, 7); // queued until the TCP leg is bound
    quic.send(up);
    CHECK(host.recv() == up);
    relay.mergeToViewer = true;
    auto down = quicLike(1220, 8);
    host.send(down);
    CHECK(quic.recv() == down);
    CHECK(proxy.Stats().upUdp == 0);
}

// A relay without TCP legs: merging is seen and reported, the session stays on UDP; and
// --relay-tcp falls back to UDP.
static void test_no_tcp_leg() {
    FakeRelay relay;
    CHECK(relay.start(false));
    Host host;
    CHECK(host.bind(relay.port));
    Logged log;
    {
        qr::RelayProxy proxy;
        qr::RelayBindResult bound;
        std::string err;
        CHECK(proxy.Start(config(relay.port, log), bound, err));
        Quic quic(proxy.LoopbackPort());
        CHECK(eventually([&] { return log.has("no TCP leg"); }, 8000));
        quic.send(quicLike(100, 1));
        CHECK(!host.recv().empty());
        relay.mergeToViewer = true;
        host.send(quicLike(1220, 2));
        host.send(quicLike(1220, 3));
        CHECK(eventually([&] { return proxy.Merged() == 1; }));
        CHECK(!proxy.OnTcp());
        CHECK(log.has("staying on UDP"));
        CHECK(proxy.Label().find("the relay has no TCP") != std::string::npos);
        relay.mergeToViewer = false;
    }
    {
        Logged log2;
        qr::RelayProxy proxy;
        qr::RelayBindResult bound;
        std::string err;
        CHECK(proxy.Start(config(relay.port, log2, true), bound, err));
        Quic quic(proxy.LoopbackPort());
        CHECK(eventually([&] { return !proxy.OnTcp(); }, 8000));
        auto up = quicLike(300, 9);
        quic.send(up);
        CHECK(host.recv() == up);
    }
}

// UDP to the relay is blocked: the BIND gets no answer, so the TCP leg is bound at once and
// carries the session from the first packet.
static void test_udp_blocked() {
    FakeRelay relay;
    CHECK(relay.start(true));
    relay.viewerUdpDown = true;
    Host host;
    CHECK(host.bind(relay.port));
    Logged log;
    qr::RelayProxy proxy;
    qr::RelayBindResult bound;
    std::string err;
    CHECK(proxy.Start(config(relay.port, log), bound, err));
    CHECK(bound.peer_bound && bound.role == QR_RELAY_ROLE_VIEWER);
    CHECK(proxy.OnTcp() && proxy.Label() == "relay over TCP: UDP to the relay is blocked");
    CHECK(log.has("UDP to the relay is blocked"));
    Quic quic(proxy.LoopbackPort());
    auto up = quicLike(1200, 1), down = quicLike(1220, 2);
    quic.send(up);
    CHECK(host.recv() == up);
    host.send(down);
    CHECK(quic.recv() == down);
    CHECK(proxy.Stats().upUdp == 0);

    // Blocked both ways: Start fails and says so.
    FakeRelay closed;
    CHECK(closed.start(false));
    closed.viewerUdpDown = true;
    qr::RelayProxy p2;
    CHECK(!p2.Start(config(closed.port, log), bound, err));
    CHECK(err.find("nor over TCP") != std::string::npos);
}

// The relay refuses the token: Start fails and says so.
static void test_refused() {
    SOCKET s = udpSocket();
    uint16_t port = portOf(s);
    std::atomic<bool> stop{false};
    std::thread t([&] {
        uint8_t buf[256];
        while (!stop) {
            sockaddr_in from{};
            int flen = sizeof from;
            int n = recvfrom(s, (char *)buf, sizeof buf, 0, (sockaddr *)&from, &flen);
            if (n != (int)QR_RELAY_BIND_LEN) continue;
            uint8_t reply[QR_RELAY_REJECT_LEN]{0, 'Q', 'R', QR_RELAY_REJECT};
            memcpy(reply + 4, buf + 4, 8);
            reply[12] = QR_RELAY_REJECT_EXPIRED;
            sendto(s, (const char *)reply, sizeof reply, 0, (sockaddr *)&from, flen);
        }
    });
    Logged log;
    qr::RelayProxy proxy;
    qr::RelayBindResult bound;
    std::string err;
    CHECK(!proxy.Start(config(port, log), bound, err));
    CHECK(bound.reject_code == QR_RELAY_REJECT_EXPIRED && err == "relay: token expired");
    stop = true;
    closesocket(s);
    t.join();
}

int main() {
    qr::EnsureWinsock();
    test_udp_with_standby();
    test_merged_moves_to_tcp();
    test_force_tcp();
    test_no_tcp_leg();
    test_udp_blocked();
    test_refused();
    if (failures) {
        std::fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    std::printf("test_relay_proxy: ok\n");
    return 0;
}
