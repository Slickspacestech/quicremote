// Register a local UDP port with the relay. SPDX-License-Identifier: AGPL-3.0-or-later
#include "qr_relay_bind.h"

#include "qr_cert.h"
#include "qr_relay.h"

#include <mswsock.h> // SIO_UDP_CONNRESET

#include <cstring>
#include <mutex>

namespace qr {

namespace {
std::once_flag g_wsa;
} // namespace

void EnsureWinsock() {
    std::call_once(g_wsa, [] {
        WSADATA d;
        WSAStartup(MAKEWORD(2, 2), &d);
    });
}

bool ResolveEndpoint(const std::string &hostport, Endpoint &out, std::string &err) {
    EnsureWinsock();
    std::string host, port;
    if (!hostport.empty() && hostport[0] == '[') {
        size_t close = hostport.find(']');
        if (close == std::string::npos || close + 1 >= hostport.size() || hostport[close + 1] != ':') {
            err = "bad endpoint: " + hostport;
            return false;
        }
        host = hostport.substr(1, close - 1);
        port = hostport.substr(close + 2);
    } else {
        size_t colon = hostport.rfind(':');
        if (colon == std::string::npos) {
            err = "endpoint needs a port: " + hostport;
            return false;
        }
        host = hostport.substr(0, colon);
        port = hostport.substr(colon + 1);
    }
    addrinfo hints{};
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_protocol = IPPROTO_UDP;
    addrinfo *res = nullptr;
    if (getaddrinfo(host.c_str(), port.c_str(), &hints, &res) != 0 || !res) {
        err = "cannot resolve " + hostport;
        return false;
    }
    memcpy(&out.addr, res->ai_addr, res->ai_addrlen);
    out.len = (int)res->ai_addrlen;
    out.text = hostport;
    freeaddrinfo(res);
    return true;
}

bool SameEndpoint(const sockaddr_storage &a, const sockaddr_storage &b) {
    if (a.ss_family != b.ss_family) return false;
    if (a.ss_family == AF_INET) {
        auto &x = (const sockaddr_in &)a;
        auto &y = (const sockaddr_in &)b;
        return x.sin_port == y.sin_port && x.sin_addr.s_addr == y.sin_addr.s_addr;
    }
    auto &x = (const sockaddr_in6 &)a;
    auto &y = (const sockaddr_in6 &)b;
    return x.sin6_port == y.sin6_port && memcmp(&x.sin6_addr, &y.sin6_addr, sizeof x.sin6_addr) == 0;
}

bool RelayBind(const Endpoint &relay, const uint8_t *token, size_t tokenLen, uint16_t localPort,
               RelayBindResult &out, std::string &err, int attempts, int timeoutMs) {
    EnsureWinsock();
    out = RelayBindResult{};
    SOCKET s = socket(relay.addr.ss_family, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) {
        err = "socket failed";
        return false;
    }
    // An ICMP port-unreachable must not turn the next recvfrom into WSAECONNRESET.
    BOOL off = FALSE;
    DWORD ret = 0;
    WSAIoctl(s, SIO_UDP_CONNRESET, &off, sizeof off, nullptr, 0, &ret, nullptr, nullptr);

    sockaddr_storage local{};
    local.ss_family = relay.addr.ss_family;
    if (local.ss_family == AF_INET) ((sockaddr_in &)local).sin_port = htons(localPort);
    else ((sockaddr_in6 &)local).sin6_port = htons(localPort);
    int llen = local.ss_family == AF_INET ? (int)sizeof(sockaddr_in) : (int)sizeof(sockaddr_in6);
    if (bind(s, (sockaddr *)&local, llen) != 0) {
        err = "bind to local port failed";
        closesocket(s);
        return false;
    }
    const bool ok = RelayBindOn(s, relay, token, tokenLen, out, err, attempts, timeoutMs);
    closesocket(s);
    return ok;
}

bool RelayBindOn(SOCKET s, const Endpoint &relay, const uint8_t *token, size_t tokenLen, RelayBindResult &out,
                 std::string &err, int attempts, int timeoutMs) {
    out = RelayBindResult{};
    uint8_t nonce[8];
    uint8_t packet[QR_RELAY_BIND_LEN];
    if (!RandomBytes(nonce, sizeof nonce) || qr_relay_build_bind(packet, nonce, token, tokenLen) != 0) {
        err = "bad relay token (must be 58 bytes)";
        return false;
    }
    sockaddr_storage local{};
    int llen = sizeof local;
    getsockname(s, (sockaddr *)&local, &llen);
    out.local_port = ntohs(local.ss_family == AF_INET ? ((sockaddr_in &)local).sin_port : ((sockaddr_in6 &)local).sin6_port);
    DWORD tmo = (DWORD)timeoutMs;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tmo, sizeof tmo);

    bool done = false;
    for (int i = 0; i < attempts && !done; i++) {
        if (sendto(s, (const char *)packet, (int)sizeof packet, 0, (const sockaddr *)&relay.addr, relay.len) < 0) {
            err = "sendto relay failed";
            break;
        }
        ULONGLONG deadline = GetTickCount64() + (ULONGLONG)timeoutMs;
        while (GetTickCount64() < deadline) {
            uint8_t buf[64];
            sockaddr_storage from{};
            int flen = sizeof from;
            int n = recvfrom(s, (char *)buf, sizeof buf, 0, (sockaddr *)&from, &flen);
            if (n <= 0) break; // timeout: resend
            qr_relay_reply r;
            if (!SameEndpoint(from, relay.addr) || qr_relay_parse_reply(buf, (size_t)n, &r) != 0) continue;
            if (memcmp(r.nonce, nonce, sizeof nonce) != 0) continue;
            if (r.kind == QR_RELAY_REJECT) {
                out.reject_code = r.code;
                err = r.code == QR_RELAY_REJECT_EXPIRED ? "relay: token expired"
                      : r.code == QR_RELAY_REJECT_FULL  ? "relay: full"
                                                        : "relay: token refused";
                done = true;
                break;
            }
            memcpy(out.session_id, r.session_id, 16);
            out.role = r.role;
            out.peer_bound = r.peer_bound != 0;
            done = true;
            break;
        }
    }
    tmo = 0;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tmo, sizeof tmo);
    if (!done && err.empty()) err = "relay did not answer";
    return done && out.reject_code == 0;
}

} // namespace qr
