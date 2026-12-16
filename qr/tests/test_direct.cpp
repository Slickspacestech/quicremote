// Direct-path preparation (qr_direct.h) against a stand-in relay on loopback.
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// PROBE gets SEEN, REJECT or nothing; PUNCH reaches each target from the port the relay saw;
// the port is free again afterwards (msquic listens on it next); path <-> endpoint conversions;
// this PC's own addresses leave out loopback and link-local.
#include "qr_direct.h"
#include "qr_relay.h"

#include <winsock2.h>
#include <ws2tcpip.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <thread>

static int failures;
#define CHECK(c)                                                                       \
    do {                                                                               \
        if (!(c)) {                                                                    \
            std::fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #c); \
            failures++;                                                                \
        }                                                                              \
    } while (0)

using qr::Endpoint;

static Endpoint endpoint(const char *hostport) {
    Endpoint e;
    std::string err;
    if (!qr::ResolveEndpoint(hostport, e, err)) std::fprintf(stderr, "resolve %s: %s\n", hostport, err.c_str());
    return e;
}

static uint16_t portOf(SOCKET s) {
    sockaddr_storage a{};
    int n = sizeof a;
    getsockname(s, (sockaddr *)&a, &n);
    return ntohs(a.ss_family == AF_INET ? ((sockaddr_in &)a).sin_port : ((sockaddr_in6 &)a).sin6_port);
}

static SOCKET udp(int family, const char *ip) {
    SOCKET s = socket(family, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_storage a{};
    int n = 0;
    if (family == AF_INET) {
        auto &v4 = (sockaddr_in &)a;
        v4.sin_family = AF_INET;
        inet_pton(AF_INET, ip, &v4.sin_addr);
        n = sizeof v4;
    } else {
        auto &v6 = (sockaddr_in6 &)a;
        v6.sin6_family = AF_INET6;
        inet_pton(AF_INET6, ip, &v6.sin6_addr);
        n = sizeof v6;
    }
    if (bind(s, (sockaddr *)&a, n) != 0) {
        closesocket(s);
        return INVALID_SOCKET;
    }
    DWORD tmo = 100;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tmo, sizeof tmo);
    return s;
}

// The relay's side of PROBE: SEEN with the address it came from, REJECT, or silence.
enum class Mode { Seen, Reject, Silent };

struct FakeRelay {
    SOCKET s = INVALID_SOCKET;
    Mode mode = Mode::Seen;
    std::atomic<int> probes{0};
    std::atomic<bool> stop{false};
    uint16_t lastFromPort = 0;
    std::thread t;

    FakeRelay(int family, const char *ip, Mode m) : mode(m) {
        s = udp(family, ip);
        if (s == INVALID_SOCKET) return;
        t = std::thread([this] {
            while (!stop) {
                uint8_t buf[128];
                sockaddr_storage from{};
                int flen = sizeof from;
                const int n = recvfrom(s, (char *)buf, sizeof buf, 0, (sockaddr *)&from, &flen);
                if (n != QR_RELAY_PROBE_LEN || buf[0] != 0 || buf[1] != 'Q' || buf[2] != 'R' || buf[3] != QR_RELAY_PROBE) continue;
                probes++;
                uint8_t out[QR_RELAY_SEEN_LEN] = {0, 'Q', 'R'};
                memcpy(out + 4, buf + 4, 8);
                int len = 0;
                if (mode == Mode::Silent) continue;
                if (mode == Mode::Reject) {
                    out[3] = QR_RELAY_REJECT;
                    out[12] = QR_RELAY_REJECT_EXPIRED;
                    len = 13;
                } else {
                    out[3] = QR_RELAY_SEEN;
                    uint16_t port;
                    if (from.ss_family == AF_INET) {
                        out[12] = 4;
                        memcpy(out + 13, &((sockaddr_in &)from).sin_addr, 4);
                        port = ((sockaddr_in &)from).sin_port;
                    } else {
                        out[12] = 6;
                        memcpy(out + 13, &((sockaddr_in6 &)from).sin6_addr, 16);
                        port = ((sockaddr_in6 &)from).sin6_port;
                    }
                    memcpy(out + 29, &port, 2); // already big-endian
                    lastFromPort = ntohs(port);
                    len = QR_RELAY_SEEN_LEN;
                }
                sendto(s, (const char *)out, len, 0, (sockaddr *)&from, flen);
            }
        });
    }
    ~FakeRelay() {
        stop = true;
        if (t.joinable()) t.join();
        if (s != INVALID_SOCKET) closesocket(s);
    }
    Endpoint at(const char *fmt) const {
        char hp[80];
        std::snprintf(hp, sizeof hp, fmt, portOf(s));
        return endpoint(hp);
    }
};

static void test_paths() {
    Endpoint v4 = endpoint("203.0.113.7:50000"), v6 = endpoint("[2001:db8::1]:443");
    qr_path p = qr::PathOf(v4, QR_PATH_PUBLIC);
    CHECK(p.kind == QR_PATH_PUBLIC && p.family == 4 && p.port == 50000);
    CHECK(p.addr[0] == 203 && p.addr[1] == 0 && p.addr[2] == 113 && p.addr[3] == 7);
    Endpoint back;
    CHECK(qr::EndpointOfPath(p, back));
    CHECK(qr::EndpointText(back) == "203.0.113.7:50000");
    CHECK(qr::AddressText(back) == "203.0.113.7");
    CHECK(qr::PortOf(back) == 50000);
    CHECK(qr::SameAddress(back, endpoint("203.0.113.7:1")));
    CHECK(!qr::SameAddress(back, endpoint("203.0.113.8:50000")));

    p = qr::PathOf(v6, QR_PATH_LAN);
    CHECK(p.kind == QR_PATH_LAN && p.family == 6 && p.port == 443 && p.addr[0] == 0x20 && p.addr[15] == 1);
    CHECK(qr::EndpointOfPath(p, back));
    CHECK(qr::EndpointText(back) == "[2001:db8::1]:443");
    CHECK(!qr::SameAddress(back, v4));

    p.family = 5; // a family from a newer peer
    CHECK(!qr::EndpointOfPath(p, back));
}

static void test_prepare_v4() {
    FakeRelay relay(AF_INET, "127.0.0.1", Mode::Seen);
    CHECK(relay.s != INVALID_SOCKET);
    SOCKET target = udp(AF_INET, "127.0.0.1");
    CHECK(target != INVALID_SOCKET);
    char hp[40];
    std::snprintf(hp, sizeof hp, "127.0.0.1:%u", portOf(target));
    uint8_t token[QR_RELAY_TOKEN_LEN];
    memset(token, 0x5a, sizeof token);

    qr::DirectPort dp;
    std::string err;
    CHECK(qr::PrepareDirectPort(relay.at("127.0.0.1:%u"), token, sizeof token, {endpoint(hp), endpoint("[::1]:9")}, dp, err));
    CHECK(err.empty());
    CHECK(dp.localPort != 0 && dp.localPort == relay.lastFromPort);
    CHECK(qr::EndpointText(dp.seen) == "127.0.0.1:" + std::to_string(dp.localPort));
    CHECK(relay.probes == 1);

    // Three PUNCHes from the port the relay saw (the IPv6 target is another family: skipped).
    int punches = 0;
    for (;;) {
        uint8_t buf[64];
        sockaddr_in from{};
        int flen = sizeof from;
        const int n = recvfrom(target, (char *)buf, sizeof buf, 0, (sockaddr *)&from, &flen);
        if (n <= 0) break;
        CHECK(n == QR_RELAY_PUNCH_LEN && buf[3] == QR_RELAY_PUNCH && ntohs(from.sin_port) == dp.localPort);
        punches++;
    }
    CHECK(punches == 3);
    closesocket(target);

    // The port is free for msquic to listen on, exclusively, on every address.
    SOCKET again = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    BOOL excl = TRUE;
    setsockopt(again, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *)&excl, sizeof excl);
    sockaddr_in any{};
    any.sin_family = AF_INET;
    any.sin_port = htons(dp.localPort);
    CHECK(bind(again, (sockaddr *)&any, sizeof any) == 0);
    closesocket(again);

    // A token of the wrong size is refused before anything is sent.
    CHECK(!qr::PrepareDirectPort(relay.at("127.0.0.1:%u"), token, 57, {}, dp, err));
    CHECK(err.find("58") != std::string::npos);
    CHECK(relay.probes == 1);
}

static void test_prepare_v6() {
    FakeRelay relay(AF_INET6, "::1", Mode::Seen);
    if (relay.s == INVALID_SOCKET) {
        std::printf("no IPv6 loopback: skipped\n");
        return;
    }
    uint8_t token[QR_RELAY_TOKEN_LEN] = {1};
    qr::DirectPort dp;
    std::string err;
    CHECK(qr::PrepareDirectPort(relay.at("[::1]:%u"), token, sizeof token, {}, dp, err));
    CHECK(dp.seen.addr.ss_family == AF_INET6 && qr::PortOf(dp.seen) == dp.localPort);
    CHECK(qr::EndpointText(dp.seen) == "[::1]:" + std::to_string(dp.localPort));
}

static void test_refused_and_silent() {
    uint8_t token[QR_RELAY_TOKEN_LEN] = {1};
    qr::DirectPort dp;
    std::string err;
    {
        FakeRelay relay(AF_INET, "127.0.0.1", Mode::Reject);
        CHECK(!qr::PrepareDirectPort(relay.at("127.0.0.1:%u"), token, sizeof token, {}, dp, err, 3, 200));
        CHECK(err.find("too old") != std::string::npos);
        CHECK(relay.probes == 1); // a refusal is final: not asked again
    }
    {
        FakeRelay relay(AF_INET, "127.0.0.1", Mode::Silent);
        err.clear();
        CHECK(!qr::PrepareDirectPort(relay.at("127.0.0.1:%u"), token, sizeof token, {}, dp, err, 3, 150));
        CHECK(err.find("didn't say") != std::string::npos); // how the viewer knows to stop asking
        CHECK(relay.probes == 3);
    }
    {
        // Nobody on the port at all: the ICMP port unreachable must not end the wait early.
        SOCKET gone = udp(AF_INET, "127.0.0.1");
        char hp[40];
        std::snprintf(hp, sizeof hp, "127.0.0.1:%u", portOf(gone));
        closesocket(gone);
        err.clear();
        CHECK(!qr::PrepareDirectPort(endpoint(hp), token, sizeof token, {}, dp, err, 2, 100));
        CHECK(err.find("didn't say") != std::string::npos);
    }
}

static void test_local_addresses() {
    const auto mine = qr::LocalAddresses(4242, 4);
    CHECK(mine.size() <= 4);
    for (const auto &e : mine) {
        CHECK(e.addr.ss_family == AF_INET);
        CHECK(qr::PortOf(e) == 4242);
        const auto *b = (const uint8_t *)&((const sockaddr_in &)e.addr).sin_addr;
        CHECK(b[0] != 127 && !(b[0] == 169 && b[1] == 254) && b[0] != 0);
    }
    std::printf("%zu own address(es)\n", mine.size());
}

int main() {
    qr::EnsureWinsock();
    test_paths();
    test_prepare_v4();
    test_prepare_v6();
    test_refused_and_silent();
    test_local_addresses();
    if (failures) {
        std::fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    std::printf("test_direct: ok\n");
    return 0;
}
