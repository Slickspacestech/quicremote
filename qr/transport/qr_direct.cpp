// Direct connections beside the relay. SPDX-License-Identifier: AGPL-3.0-or-later
#include "qr_direct.h"

#include "qr_cert.h"
#include "qr_relay.h"

#include <iphlpapi.h>
#include <mswsock.h> // SIO_UDP_CONNRESET

#include <cstring>

namespace qr {

namespace {

bool sameEndpoint(const sockaddr_storage &a, const sockaddr_storage &b) {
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

Endpoint make(int family, const uint8_t *addr, uint16_t port) {
    Endpoint e;
    e.addr.ss_family = (ADDRESS_FAMILY)family;
    if (family == AF_INET) {
        auto &v4 = (sockaddr_in &)e.addr;
        memcpy(&v4.sin_addr, addr, 4);
        v4.sin_port = htons(port);
        e.len = (int)sizeof(sockaddr_in);
    } else {
        auto &v6 = (sockaddr_in6 &)e.addr;
        memcpy(&v6.sin6_addr, addr, 16);
        v6.sin6_port = htons(port);
        e.len = (int)sizeof(sockaddr_in6);
    }
    e.text = EndpointText(e);
    return e;
}

} // namespace

bool EndpointOfPath(const qr_path &p, Endpoint &out) {
    if (!p.port || p.port > 65535) return false;
    if (p.family == 4) out = make(AF_INET, p.addr, (uint16_t)p.port);
    else if (p.family == 6) out = make(AF_INET6, p.addr, (uint16_t)p.port);
    else return false;
    return true;
}

qr_path PathOf(const Endpoint &e, uint64_t kind) {
    qr_path p{};
    p.kind = kind;
    if (e.addr.ss_family == AF_INET) {
        p.family = 4;
        memcpy(p.addr, &((const sockaddr_in &)e.addr).sin_addr, 4);
    } else {
        p.family = 6;
        memcpy(p.addr, &((const sockaddr_in6 &)e.addr).sin6_addr, 16);
    }
    p.port = PortOf(e);
    return p;
}

std::string AddressText(const Endpoint &e) {
    char buf[INET6_ADDRSTRLEN] = {};
    const void *a = e.addr.ss_family == AF_INET6 ? (const void *)&((const sockaddr_in6 &)e.addr).sin6_addr
                                                  : (const void *)&((const sockaddr_in &)e.addr).sin_addr;
    if (!inet_ntop(e.addr.ss_family, a, buf, sizeof buf)) return {};
    return buf;
}

std::string EndpointText(const Endpoint &e) {
    const std::string a = AddressText(e);
    return (e.addr.ss_family == AF_INET6 ? "[" + a + "]" : a) + ":" + std::to_string(PortOf(e));
}

uint16_t PortOf(const Endpoint &e) {
    return ntohs(e.addr.ss_family == AF_INET6 ? ((const sockaddr_in6 &)e.addr).sin6_port : ((const sockaddr_in &)e.addr).sin_port);
}

bool SameAddress(const Endpoint &a, const Endpoint &b) {
    if (a.addr.ss_family != b.addr.ss_family) return false;
    if (a.addr.ss_family == AF_INET)
        return ((const sockaddr_in &)a.addr).sin_addr.s_addr == ((const sockaddr_in &)b.addr).sin_addr.s_addr;
    return !memcmp(&((const sockaddr_in6 &)a.addr).sin6_addr, &((const sockaddr_in6 &)b.addr).sin6_addr, 16);
}

bool PrepareDirectPort(const Endpoint &relay, const uint8_t *token, size_t tokenLen, const std::vector<Endpoint> &punchTo,
                       DirectPort &out, std::string &err, int attempts, int timeoutMs) {
    out = DirectPort{};
    EnsureWinsock();
    uint8_t nonce[8];
    uint8_t probe[QR_RELAY_PROBE_LEN];
    if (!RandomBytes(nonce, sizeof nonce) || qr_relay_build_probe(probe, nonce, token, tokenLen) != 0)
        return err = "bad relay token (must be 58 bytes)", false;
    SOCKET s = socket(relay.addr.ss_family, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return err = "socket failed", false;
    BOOL off = FALSE;
    DWORD ret = 0;
    WSAIoctl(s, SIO_UDP_CONNRESET, &off, sizeof off, nullptr, 0, &ret, nullptr, nullptr);
    DWORD tmo = (DWORD)timeoutMs;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tmo, sizeof tmo);
    sockaddr_storage local{};
    local.ss_family = relay.addr.ss_family;
    int llen = local.ss_family == AF_INET ? (int)sizeof(sockaddr_in) : (int)sizeof(sockaddr_in6);
    if (bind(s, (sockaddr *)&local, llen) != 0) {
        closesocket(s);
        return err = "bind failed", false;
    }
    getsockname(s, (sockaddr *)&local, &llen);
    out.localPort = ntohs(local.ss_family == AF_INET ? ((sockaddr_in &)local).sin_port : ((sockaddr_in6 &)local).sin6_port);

    bool seen = false;
    for (int i = 0; i < attempts && !seen && err.empty(); i++) {
        if (sendto(s, (const char *)probe, (int)sizeof probe, 0, (const sockaddr *)&relay.addr, relay.len) < 0) {
            err = "sendto relay failed";
            break;
        }
        const ULONGLONG deadline = GetTickCount64() + (ULONGLONG)timeoutMs;
        while (GetTickCount64() < deadline) {
            uint8_t buf[64];
            sockaddr_storage from{};
            int flen = sizeof from;
            const int n = recvfrom(s, (char *)buf, sizeof buf, 0, (sockaddr *)&from, &flen);
            if (n <= 0) break; // timeout: ask again
            qr_relay_reply r;
            if (!sameEndpoint(from, relay.addr) || qr_relay_parse_reply(buf, (size_t)n, &r) != 0) continue;
            if (memcmp(r.nonce, nonce, sizeof nonce) != 0) continue;
            if (r.kind == QR_RELAY_REJECT) {
                err = r.code == QR_RELAY_REJECT_EXPIRED ? "the relay says the token is too old" : "the relay refused the token";
                break;
            }
            if (r.kind != QR_RELAY_SEEN) continue;
            out.seen = make(r.family == 4 ? AF_INET : AF_INET6, r.addr, r.port);
            seen = true;
            break;
        }
    }
    if (seen) {
        uint8_t punch[QR_RELAY_PUNCH_LEN];
        qr_relay_build_punch(punch, nonce);
        for (int round = 0; round < 3; round++) {
            for (const auto &to : punchTo)
                if (to.addr.ss_family == relay.addr.ss_family)
                    sendto(s, (const char *)punch, (int)sizeof punch, 0, (const sockaddr *)&to.addr, to.len);
            if (round < 2) Sleep(20);
        }
    }
    closesocket(s);
    if (!seen && err.empty()) err = "the relay didn't say where it sees this PC (an older relay?)";
    return seen;
}

std::vector<Endpoint> LocalAddresses(uint16_t port, size_t max) {
    std::vector<Endpoint> withGateway, without;
    ULONG size = 16 * 1024;
    std::vector<uint8_t> buf;
    ULONG rc = ERROR_BUFFER_OVERFLOW;
    for (int i = 0; i < 3 && rc == ERROR_BUFFER_OVERFLOW; i++) {
        buf.resize(size);
        rc = GetAdaptersAddresses(AF_INET, GAA_FLAG_INCLUDE_GATEWAYS | GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                                  nullptr, (IP_ADAPTER_ADDRESSES *)buf.data(), &size);
    }
    if (rc != NO_ERROR) return {};
    for (auto *a = (IP_ADAPTER_ADDRESSES *)buf.data(); a; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
        for (auto *u = a->FirstUnicastAddress; u; u = u->Next) {
            if (!u->Address.lpSockaddr || u->Address.lpSockaddr->sa_family != AF_INET) continue;
            const auto *v4 = (const sockaddr_in *)u->Address.lpSockaddr;
            const uint8_t *b = (const uint8_t *)&v4->sin_addr;
            if (b[0] == 127 || (b[0] == 169 && b[1] == 254) || b[0] == 0) continue;
            (a->FirstGatewayAddress ? withGateway : without).push_back(make(AF_INET, b, port));
        }
    }
    withGateway.insert(withGateway.end(), without.begin(), without.end());
    if (withGateway.size() > max) withGateway.resize(max);
    return withGateway;
}

} // namespace qr
