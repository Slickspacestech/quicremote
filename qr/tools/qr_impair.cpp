// qr_impair: a UDP proxy that makes a bad network, for phase 2 measurements.
// SPDX-License-Identifier: AGPL-3.0-or-later
//
//   qr_impair --listen IP:PORT --to IP:PORT [--delay MS] [--jitter MS] [--loss PCT]
//             [--rate KBIT] [--queue MS] [--rate-steps K1,K2,... --step-seconds N]
//             [--spike MS [--spike-every S] [--spike-len MS]] [--seconds N] [--seed N]
//
// The viewer connects to --listen; packets go on to --to (the host or the relay) and the
// answers come back. Both directions get the same treatment:
//   --delay   one-way delay (so the round trip gains twice this)
//   --jitter  plus a uniform random 0..jitter, without reordering
//   --loss    random loss, percent
//   --rate    bottleneck bandwidth in kbit/s, with a drop-tail queue of --queue ms (default 100)
//   --rate-steps  bandwidth changes every --step-seconds (e.g. 20000,3000,20000)
//   --spike   extra delay for --spike-len ms (default 400) every --spike-every s (default 4),
//             whatever the traffic: a Wi-Fi or mobile link that stalls and then delivers the
//             backlog at once. Packets stay in order, so the ones behind a spike arrive in a burst
// One viewer at a time: the latest sender to --listen is the client.
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>
#include <mswsock.h>
#include <timeapi.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <string>
#include <vector>

namespace {
uint64_t now_us() {
    static LARGE_INTEGER f = [] {
        LARGE_INTEGER x;
        QueryPerformanceFrequency(&x);
        return x;
    }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (uint64_t)(c.QuadPart / f.QuadPart * 1000000 + c.QuadPart % f.QuadPart * 1000000 / f.QuadPart);
}

uint64_t rng_state = 88172645463325252ull;
double rnd() { // xorshift, [0, 1)
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return (double)(rng_state >> 11) / 9007199254740992.0;
}

bool parse_addr(const std::string &s, sockaddr_storage &out, int &len) {
    size_t c = s.rfind(':');
    if (c == std::string::npos) return false;
    std::string host = s.substr(0, c), port = s.substr(c + 1);
    if (host.size() > 2 && host.front() == '[') host = host.substr(1, host.size() - 2);
    addrinfo hints{}, *res = nullptr;
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_flags = AI_NUMERICSERV;
    if (getaddrinfo(host.c_str(), port.c_str(), &hints, &res) != 0 || !res) return false;
    memcpy(&out, res->ai_addr, res->ai_addrlen);
    len = (int)res->ai_addrlen;
    freeaddrinfo(res);
    return true;
}

SOCKET open_udp(int family, const sockaddr *bindTo, int bindLen) {
    SOCKET s = socket(family, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return s;
    BOOL off = FALSE;
    DWORD ret = 0;
    WSAIoctl(s, SIO_UDP_CONNRESET, &off, sizeof off, nullptr, 0, &ret, nullptr, nullptr);
    int buf = 8 << 20;
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, (const char *)&buf, sizeof buf);
    setsockopt(s, SOL_SOCKET, SO_SNDBUF, (const char *)&buf, sizeof buf);
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
    if (bindTo && bind(s, bindTo, bindLen) != 0) {
        closesocket(s);
        return INVALID_SOCKET;
    }
    if (!bindTo) {
        sockaddr_storage any{};
        any.ss_family = (ADDRESS_FAMILY)family;
        bind(s, (sockaddr *)&any, family == AF_INET ? (int)sizeof(sockaddr_in) : (int)sizeof(sockaddr_in6));
    }
    return s;
}

struct Packet {
    uint64_t at;
    std::vector<char> data;
};

struct Direction {
    const char *name;
    std::deque<Packet> q;
    uint64_t linkFreeAt = 0, lastAt = 0;
    uint64_t in = 0, out = 0, lost = 0, dropped = 0, bytes = 0;
};

struct Cfg {
    double delayMs = 0, jitterMs = 0, lossPct = 0, queueMs = 100;
    std::vector<double> rates; // kbit/s; 0 = unlimited
    double stepSeconds = 10;
    double spikeMs = 0, spikeEverySec = 4, spikeLenMs = 400;
};

// The spike sits at the end of each period, so the first one comes after a clean start.
bool in_spike(const Cfg &c, uint64_t sinceStartUs) {
    if (c.spikeMs <= 0) return false;
    const uint64_t period = (uint64_t)(std::max(0.1, c.spikeEverySec) * 1e6);
    return (double)(sinceStartUs % period) >= (double)period - c.spikeLenMs * 1000.0;
}

double rate_at(const Cfg &c, uint64_t sinceStartUs) {
    if (c.rates.empty()) return 0;
    size_t i = (size_t)((double)sinceStartUs / 1e6 / std::max(0.001, c.stepSeconds));
    return c.rates[std::min(i, c.rates.size() - 1)];
}

void enqueue(Direction &d, const Cfg &c, double rateKbit, bool spike, const char *data, int n, uint64_t now) {
    d.in++;
    if (c.lossPct > 0 && rnd() * 100.0 < c.lossPct) {
        d.lost++;
        return;
    }
    uint64_t depart = now;
    if (rateKbit > 0) {
        uint64_t start = std::max(now, d.linkFreeAt);
        if ((double)(start - now) > c.queueMs * 1000.0) { // the bottleneck queue is full
            d.dropped++;
            return;
        }
        depart = start + (uint64_t)((double)n * 8.0 * 1000.0 / rateKbit); // n bits / (kbit/s) in us
        d.linkFreeAt = depart;
    }
    uint64_t at = depart + (uint64_t)(c.delayMs * 1000.0 + rnd() * c.jitterMs * 1000.0 + (spike ? c.spikeMs * 1000.0 : 0));
    at = std::max(at, d.lastAt); // jitter without reordering
    d.lastAt = at;
    d.q.push_back({at, std::vector<char>(data, data + n)});
}
} // namespace

int main(int argc, char **argv) {
    std::string listen, to;
    Cfg c;
    int seconds = 0;
    for (int i = 1; i < argc; i++) {
        std::string k = argv[i];
        if (i + 1 >= argc) {
            std::fprintf(stderr, "missing value for %s\n", k.c_str());
            return 2;
        }
        std::string v = argv[++i];
        if (k == "--listen") listen = v;
        else if (k == "--to") to = v;
        else if (k == "--delay") c.delayMs = atof(v.c_str());
        else if (k == "--jitter") c.jitterMs = atof(v.c_str());
        else if (k == "--loss") c.lossPct = atof(v.c_str());
        else if (k == "--queue") c.queueMs = atof(v.c_str());
        else if (k == "--rate") c.rates = {atof(v.c_str())};
        else if (k == "--rate-steps") {
            c.rates.clear();
            size_t p = 0;
            while (p <= v.size()) {
                size_t e = v.find(',', p);
                c.rates.push_back(atof(v.substr(p, e == std::string::npos ? std::string::npos : e - p).c_str()));
                if (e == std::string::npos) break;
                p = e + 1;
            }
        } else if (k == "--step-seconds") c.stepSeconds = atof(v.c_str());
        else if (k == "--spike") c.spikeMs = atof(v.c_str());
        else if (k == "--spike-every") c.spikeEverySec = atof(v.c_str());
        else if (k == "--spike-len") c.spikeLenMs = atof(v.c_str());
        else if (k == "--seconds") seconds = atoi(v.c_str());
        else if (k == "--seed") rng_state = strtoull(v.c_str(), nullptr, 10) | 1;
        else {
            std::fprintf(stderr, "unknown option %s\n", k.c_str());
            return 2;
        }
    }
    if (listen.empty() || to.empty()) {
        std::fprintf(stderr, "usage: qr_impair --listen IP:PORT --to IP:PORT [--delay MS] [--jitter MS] [--loss PCT] [--rate KBIT]\n"
                             "                 [--queue MS] [--rate-steps K1,K2,.. --step-seconds N]\n"
                             "                 [--spike MS [--spike-every S] [--spike-len MS]] [--seconds N] [--seed N]\n");
        return 2;
    }
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    timeBeginPeriod(1);
    sockaddr_storage la{}, ta{}, client{};
    int laLen = 0, taLen = 0, clientLen = 0;
    if (!parse_addr(listen, la, laLen) || !parse_addr(to, ta, taLen)) {
        std::fprintf(stderr, "bad address\n");
        return 2;
    }
    SOCKET ls = open_udp(la.ss_family, (sockaddr *)&la, laLen);
    SOCKET us = open_udp(ta.ss_family, nullptr, 0);
    if (ls == INVALID_SOCKET || us == INVALID_SOCKET) {
        std::fprintf(stderr, "socket/bind failed (%d)\n", WSAGetLastError());
        return 1;
    }
    std::printf("qr_impair: %s -> %s, delay %.0f ms + jitter %.0f ms, loss %.1f%%, rate %s kbit/s, queue %.0f ms\n", listen.c_str(),
                to.c_str(), c.delayMs, c.jitterMs, c.lossPct, c.rates.empty() ? "unlimited" : std::to_string((long long)c.rates[0]).c_str(),
                c.queueMs);
    if (c.spikeMs > 0)
        std::printf("qr_impair: +%.0f ms for %.0f ms every %.1f s\n", c.spikeMs, c.spikeLenMs, c.spikeEverySec);
    std::fflush(stdout);
    Direction up{"viewer->host"}, down{"host->viewer"};
    const uint64_t start = now_us();
    char buf[65536];
    for (;;) {
        uint64_t now = now_us();
        if (seconds && now - start >= (uint64_t)seconds * 1000000) break;
        // Send what is due.
        for (Direction *d : {&up, &down}) {
            while (!d->q.empty() && d->q.front().at <= now) {
                const Packet &p = d->q.front();
                if (d == &up) sendto(us, p.data.data(), (int)p.data.size(), 0, (sockaddr *)&ta, taLen);
                else if (clientLen) sendto(ls, p.data.data(), (int)p.data.size(), 0, (sockaddr *)&client, clientLen);
                d->out++;
                d->bytes += p.data.size();
                d->q.pop_front();
            }
        }
        uint64_t next = now + 50000;
        for (Direction *d : {&up, &down})
            if (!d->q.empty()) next = std::min(next, d->q.front().at);
        WSAPOLLFD fds[2] = {{ls, POLLRDNORM, 0}, {us, POLLRDNORM, 0}};
        int waitMs = (int)((next > now ? next - now : 0) / 1000);
        if (WSAPoll(fds, 2, waitMs) <= 0) continue;
        now = now_us();
        double rate = rate_at(c, now - start);
        bool spike = in_spike(c, now - start);
        for (;;) {
            sockaddr_storage from{};
            int fl = sizeof from;
            int n = recvfrom(ls, buf, sizeof buf, 0, (sockaddr *)&from, &fl);
            if (n < 0) break;
            client = from;
            clientLen = fl;
            enqueue(up, c, rate, spike, buf, n, now);
        }
        for (;;) {
            sockaddr_storage from{};
            int fl = sizeof from;
            int n = recvfrom(us, buf, sizeof buf, 0, (sockaddr *)&from, &fl);
            if (n < 0) break;
            enqueue(down, c, rate, spike, buf, n, now);
        }
    }
    for (Direction *d : {&up, &down})
        std::printf("%-13s %llu in, %llu out, %llu lost (random), %llu dropped (queue full), %.1f MB\n", d->name,
                    (unsigned long long)d->in, (unsigned long long)d->out, (unsigned long long)d->lost, (unsigned long long)d->dropped,
                    (double)d->bytes / 1e6);
    timeEndPeriod(1);
    closesocket(ls);
    closesocket(us);
    WSACleanup();
    return 0;
}
