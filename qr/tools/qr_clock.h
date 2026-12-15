// The clock both measurement tools use, and the UDP exchange that lets qr_glass read the
// host PC's clock. SPDX-License-Identifier: AGPL-3.0-or-later
//
// Clock: microseconds on the performance counter (QueryPerformanceCounter), the counter
// DXGI's present and duplication timestamps are on.
//
// Clock request (qr_glass -> qr_stampwin, UDP): "QRT1" | 8-byte nonce            (12 bytes)
// Clock answer  (qr_stampwin -> qr_glass):      "QRT1" | 8-byte nonce | 8-byte us (20 bytes)
// The reader keeps the answer with the shortest round trip and takes the host clock to be
// "us" at the midpoint of that round trip (error at most half of it).
#pragma once
#include <winsock2.h>
#include <ws2tcpip.h>

#include <cstdint>
#include <cstring>
#include <string>

namespace qrtool {

inline uint64_t ticks_to_us(int64_t ticks) {
    static const int64_t f = [] {
        LARGE_INTEGER x;
        QueryPerformanceFrequency(&x);
        return x.QuadPart;
    }();
    return (uint64_t)(ticks / f * 1000000 + ticks % f * 1000000 / f);
}

inline uint64_t now_us() {
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return ticks_to_us(c.QuadPart);
}

constexpr uint16_t kClockPort = 50577;
constexpr char kClockMagic[4] = {'Q', 'R', 'T', '1'};

// "host" or "host:port" (IPv6 in brackets), resolved for UDP.
inline bool parse_addr(const std::string &s, uint16_t defPort, sockaddr_storage &out, int &len) {
    std::string host = s, port = std::to_string(defPort);
    size_t c = s.rfind(':');
    if (c != std::string::npos && s.find(':') == c) { // one colon: host:port
        host = s.substr(0, c);
        port = s.substr(c + 1);
    } else if (!s.empty() && s.front() == '[') { // [v6] or [v6]:port
        size_t e = s.find(']');
        if (e == std::string::npos) return false;
        host = s.substr(1, e - 1);
        if (e + 2 < s.size() && s[e + 1] == ':') port = s.substr(e + 2);
    }
    addrinfo hints{}, *res = nullptr;
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_flags = AI_NUMERICSERV;
    if (getaddrinfo(host.c_str(), port.c_str(), &hints, &res) != 0 || !res) return false;
    memcpy(&out, res->ai_addr, res->ai_addrlen);
    len = (int)res->ai_addrlen;
    freeaddrinfo(res);
    return true;
}

} // namespace qrtool
