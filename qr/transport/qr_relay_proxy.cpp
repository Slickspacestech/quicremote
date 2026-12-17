// The viewer's relay proxy (qr_relay_proxy.h). SPDX-License-Identifier: AGPL-3.0-or-later
#include "qr_relay_proxy.h"

#include "qr_cert.h"
#include "qr_relay.h"

#include <mswsock.h> // SIO_UDP_CONNRESET

#include <chrono>
#include <cstring>

namespace qr {

namespace {

constexpr SOCKET kNone = INVALID_SOCKET;
constexpr size_t kTcpOutMax = 2u << 20; // queued for the TCP leg; more is dropped (QUIC resends)
constexpr int kBufBytes = 4 << 20;

SOCKET sock(uintptr_t s) { return (SOCKET)s; }

void closeIf(uintptr_t &s) {
    if (sock(s) != kNone) closesocket(sock(s));
    s = (uintptr_t)kNone;
}

void nonBlocking(SOCKET s) {
    u_long on = 1;
    ioctlsocket(s, FIONBIO, &on);
}

void bigBuffers(SOCKET s) {
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, (const char *)&kBufBytes, sizeof kBufBytes);
    setsockopt(s, SOL_SOCKET, SO_SNDBUF, (const char *)&kBufBytes, sizeof kBufBytes);
}

std::string wsaText(const char *what) { return std::string(what) + " (" + std::to_string(WSAGetLastError()) + ")"; }

void frame(std::string &out, const uint8_t *p, size_t n) {
    out.push_back((char)(n >> 8));
    out.push_back((char)(n & 0xff));
    out.append((const char *)p, n);
}

} // namespace

bool RelayProxy::Start(Config cfg, RelayBindResult &bound, std::string &err) {
    EnsureWinsock();
    Stop();
    cfg_ = std::move(cfg);
    stop_ = false;
    onTcp_ = cfg_.forceTcp;
    tcpReady_ = false;
    tcpFailed_ = false;
    saidNoTcp_ = false;
    merged_ = 0;
    upUdp_ = upTcp_ = downUdp_ = downTcp_ = dropped_ = 0;
    quicLen_ = 0;
    tcpOut_.clear();
    tcpIn_.clear();
    {
        std::lock_guard<std::mutex> g(mu_);
        why_ = cfg_.forceTcp ? "asked for" : "";
    }

    SOCKET up = socket(cfg_.relay.addr.ss_family, SOCK_DGRAM, IPPROTO_UDP);
    if (up == kNone) {
        err = wsaText("socket failed");
        return false;
    }
    up_ = (uintptr_t)up;
    BOOL off = FALSE;
    DWORD ret = 0;
    WSAIoctl(up, SIO_UDP_CONNRESET, &off, sizeof off, nullptr, 0, &ret, nullptr, nullptr);
    bigBuffers(up);
    sockaddr_storage local{};
    local.ss_family = cfg_.relay.addr.ss_family;
    int llen = local.ss_family == AF_INET ? (int)sizeof(sockaddr_in) : (int)sizeof(sockaddr_in6);
    if (bind(up, (sockaddr *)&local, llen) != 0) {
        err = wsaText("bind failed");
        Stop();
        return false;
    }
    bool udpBlocked = false;
    if (!RelayBindOn(up, cfg_.relay, cfg_.token.data(), cfg_.token.size(), bound, err)) {
        if (bound.reject_code) { // refused: a TCP leg would be too
            Stop();
            return false;
        }
        // No answer over UDP: a network that blocks it. The TCP leg, now.
        uintptr_t s = (uintptr_t)kNone;
        std::string why;
        if (!bindTcp(s, bound, why)) {
            err = "the relay didn't answer over UDP, nor over TCP (" + why + ")";
            Stop();
            return false;
        }
        std::lock_guard<std::mutex> g(mu_);
        pendingTcp_ = s;
        why_ = "UDP to the relay is blocked";
        onTcp_ = true;
        udpBlocked = true;
    }
    nonBlocking(up);

    SOCKET lo = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (lo == kNone) {
        err = wsaText("socket failed");
        Stop();
        return false;
    }
    lo_ = (uintptr_t)lo;
    WSAIoctl(lo, SIO_UDP_CONNRESET, &off, sizeof off, nullptr, 0, &ret, nullptr, nullptr);
    bigBuffers(lo);
    sockaddr_in la{};
    la.sin_family = AF_INET;
    la.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int lalen = sizeof la;
    if (bind(lo, (sockaddr *)&la, sizeof la) != 0 || getsockname(lo, (sockaddr *)&la, &lalen) != 0) {
        err = wsaText("loopback bind failed");
        Stop();
        return false;
    }
    loPort_ = ntohs(la.sin_port);
    nonBlocking(lo);

    if (!udpBlocked) tcpThread_ = std::thread([this] { connectTcp(); });
    loop_ = std::thread([this] { loop(); });
    say("relay proxy: msquic on 127.0.0.1:" + std::to_string(loPort_) +
        (udpBlocked ? "; UDP to the relay is blocked: on the TCP leg"
                    : ", registered from port " + std::to_string(bound.local_port) + (cfg_.forceTcp ? "; TCP asked for" : "")));
    return true;
}

void RelayProxy::Stop() {
    stop_ = true;
    if (tcpThread_.joinable()) tcpThread_.join();
    if (loop_.joinable()) loop_.join();
    closeIf(lo_);
    closeIf(up_);
    closeIf(tcp_);
    std::lock_guard<std::mutex> g(mu_);
    closeIf(pendingTcp_);
}

void RelayProxy::say(const std::string &line) {
    if (cfg_.log) cfg_.log(line);
}

RelayProxy::Counters RelayProxy::Stats() const {
    Counters c;
    c.upUdp = upUdp_;
    c.upTcp = upTcp_;
    c.downUdp = downUdp_;
    c.downTcp = downTcp_;
    c.merged = merged_;
    c.dropped = dropped_;
    return c;
}

std::string RelayProxy::Label() const {
    std::string why;
    {
        std::lock_guard<std::mutex> g(mu_);
        why = why_;
    }
    if (onTcp_) return why.empty() || why == "asked for" ? "relay over TCP" : "relay over TCP: " + why;
    if (merged_) return "this PC's network merges UDP packets (the relay has no TCP)";
    return "";
}

void RelayProxy::Rebind() {
    if (sock(up_) == kNone || cfg_.token.size() != QR_RELAY_TOKEN_LEN) return;
    uint8_t nonce[8], packet[QR_RELAY_BIND_LEN];
    if (!RandomBytes(nonce, sizeof nonce) || qr_relay_build_bind(packet, nonce, cfg_.token.data(), cfg_.token.size()) != 0) return;
    sendto(sock(up_), (const char *)packet, (int)sizeof packet, 0, (const sockaddr *)&cfg_.relay.addr, cfg_.relay.len);
}

void RelayProxy::UseTcp(const std::string &why) { switchToTcp(why); }

bool RelayProxy::switchToTcp(const std::string &why) {
    if (onTcp_) return true;
    if (!tcpReady_) {
        if (!saidNoTcp_.exchange(true)) say("relay proxy: " + why + ", but the relay has no TCP leg: staying on UDP");
        return false;
    }
    {
        std::lock_guard<std::mutex> g(mu_);
        why_ = why;
    }
    onTcp_ = true;
    say("relay proxy: moved to the relay's TCP leg: " + why);
    return true;
}

// Waits until s is readable (or writable); false on stop or timeout.
static bool waitFor(SOCKET s, bool write, int ms, const std::atomic<bool> &stop) {
    for (int left = ms; left > 0 && !stop; left -= 100) {
        fd_set set;
        FD_ZERO(&set);
        FD_SET(s, &set);
        fd_set ex;
        FD_ZERO(&ex);
        FD_SET(s, &ex);
        timeval tv{0, 100 * 1000};
        int n = select(0, write ? nullptr : &set, write ? &set : nullptr, &ex, &tv);
        if (n < 0 || FD_ISSET(s, &ex)) return false;
        if (n > 0) return true;
    }
    return false;
}

static bool readAll(SOCKET s, uint8_t *p, int n, const std::atomic<bool> &stop) {
    while (n > 0) {
        if (!waitFor(s, false, 5000, stop)) return false;
        int got = recv(s, (char *)p, n, 0);
        if (got <= 0) {
            if (got < 0 && WSAGetLastError() == WSAEWOULDBLOCK) continue;
            return false;
        }
        p += got;
        n -= got;
    }
    return true;
}

// Background: connect the TCP leg and BIND it, then hand it to the loop.
void RelayProxy::connectTcp() {
    uintptr_t s = (uintptr_t)kNone;
    RelayBindResult r;
    std::string why;
    if (!bindTcp(s, r, why)) {
        if (!stop_) say("relay proxy: no TCP leg (" + why + ")");
        tcpFailed_ = true;
        return;
    }
    std::lock_guard<std::mutex> g(mu_);
    if (stop_) {
        closeIf(s);
        return;
    }
    closeIf(pendingTcp_);
    pendingTcp_ = s;
}

bool RelayProxy::bindTcp(uintptr_t &out, RelayBindResult &bound, std::string &why) {
    SOCKET s = socket(cfg_.relay.addr.ss_family, SOCK_STREAM, IPPROTO_TCP);
    if (s == kNone) {
        why = wsaText("socket failed");
        return false;
    }
    BOOL nd = TRUE;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&nd, sizeof nd);
    bigBuffers(s);
    nonBlocking(s);
    auto fail = [&](const std::string &w) {
        closesocket(s);
        why = w;
        return false;
    };
    if (connect(s, (const sockaddr *)&cfg_.relay.addr, cfg_.relay.len) != 0 && WSAGetLastError() != WSAEWOULDBLOCK)
        return fail(wsaText("connect failed"));
    if (!waitFor(s, true, 5000, stop_)) return fail("the relay's TCP port didn't answer");
    int soErr = 0, len = sizeof soErr;
    getsockopt(s, SOL_SOCKET, SO_ERROR, (char *)&soErr, &len);
    if (soErr) return fail("connect failed (" + std::to_string(soErr) + ")");

    uint8_t nonce[8], bind[2 + QR_RELAY_BIND_LEN];
    if (!RandomBytes(nonce, sizeof nonce) || qr_relay_build_bind(bind + 2, nonce, cfg_.token.data(), cfg_.token.size()) != 0)
        return fail("bad token");
    bind[0] = 0;
    bind[1] = (uint8_t)QR_RELAY_BIND_LEN;
    for (int off = 0; off < (int)sizeof bind;) {
        if (!waitFor(s, true, 5000, stop_)) return fail("send timed out");
        int n = send(s, (const char *)bind + off, (int)sizeof bind - off, 0);
        if (n <= 0) {
            if (n < 0 && WSAGetLastError() == WSAEWOULDBLOCK) continue;
            return fail(wsaText("send failed"));
        }
        off += n;
    }
    uint8_t h[2], reply[64];
    if (!readAll(s, h, 2, stop_)) return fail("no answer to the BIND");
    const int n = h[0] << 8 | h[1];
    if (n <= 0 || n > (int)sizeof reply || !readAll(s, reply, n, stop_)) return fail("a bad answer to the BIND");
    qr_relay_reply r;
    if (qr_relay_parse_reply(reply, (size_t)n, &r) != 0 || memcmp(r.nonce, nonce, sizeof nonce) != 0) return fail("a bad answer to the BIND");
    if (r.kind == QR_RELAY_REJECT) {
        bound.reject_code = r.code;
        return fail(r.code == QR_RELAY_REJECT_EXPIRED ? "token expired" : r.code == QR_RELAY_REJECT_FULL ? "relay full" : "token refused");
    }
    if (r.kind != QR_RELAY_BOUND) return fail("a bad answer to the BIND");
    bound = RelayBindResult{};
    memcpy(bound.session_id, r.session_id, 16);
    bound.role = r.role;
    bound.peer_bound = r.peer_bound != 0;
    out = (uintptr_t)s;
    return true;
}

void RelayProxy::sendUp(const uint8_t *p, size_t n) {
    if (onTcp_) {
        if (tcpOut_.size() + n + 2 > kTcpOutMax) {
            dropped_++;
            return;
        }
        frame(tcpOut_, p, n);
        upTcp_++;
        if (sock(tcp_) != kNone) tcpFlush();
        return;
    }
    if (sendto(sock(up_), (const char *)p, (int)n, 0, (const sockaddr *)&cfg_.relay.addr, cfg_.relay.len) >= 0) upUdp_++;
    else dropped_++;
}

void RelayProxy::sendDown(const uint8_t *p, size_t n) {
    if (!quicLen_ || sendto(sock(lo_), (const char *)p, (int)n, 0, (const sockaddr *)&quic_, quicLen_) < 0) dropped_++;
}

void RelayProxy::tcpFlush() {
    while (!tcpOut_.empty()) {
        int n = send(sock(tcp_), tcpOut_.data(), (int)std::min<size_t>(tcpOut_.size(), 1 << 20), 0);
        if (n < 0) {
            if (WSAGetLastError() != WSAEWOULDBLOCK) tcpLost(wsaText("send failed"));
            return;
        }
        tcpOut_.erase(0, (size_t)n);
    }
}

void RelayProxy::tcpRead() {
    uint8_t buf[64 << 10];
    for (;;) {
        int n = recv(sock(tcp_), (char *)buf, sizeof buf, 0);
        if (n == 0) return tcpLost("closed by the relay");
        if (n < 0) {
            if (WSAGetLastError() != WSAEWOULDBLOCK) tcpLost(wsaText("recv failed"));
            break;
        }
        tcpIn_.insert(tcpIn_.end(), buf, buf + n);
        if (n < (int)sizeof buf) break;
    }
    size_t off = 0;
    while (tcpIn_.size() - off >= 2) {
        const size_t len = (size_t)tcpIn_[off] << 8 | tcpIn_[off + 1];
        if (len == 0) return tcpLost("a bad frame");
        if (tcpIn_.size() - off - 2 < len) break;
        const uint8_t *p = tcpIn_.data() + off + 2;
        if (!qr_relay_is_control(p, len)) {
            downTcp_++;
            sendDown(p, len);
        }
        off += 2 + len;
    }
    tcpIn_.erase(tcpIn_.begin(), tcpIn_.begin() + (ptrdiff_t)off);
}

void RelayProxy::tcpLost(const std::string &why) {
    closeIf(tcp_);
    tcpIn_.clear();
    tcpOut_.clear();
    tcpReady_ = false;
    if (onTcp_) {
        onTcp_ = false;
        say("relay proxy: the TCP leg closed (" + why + "); back on UDP");
    } else {
        say("relay proxy: the standby TCP leg closed (" + why + ")");
    }
}

void RelayProxy::loop() {
    std::vector<uint8_t> buf(64 << 10);
    bool saidMerge = false;
    while (!stop_) {
        {
            std::lock_guard<std::mutex> g(mu_);
            if (sock(pendingTcp_) != kNone) {
                closeIf(tcp_);
                tcp_ = pendingTcp_;
                pendingTcp_ = (uintptr_t)kNone;
                tcpReady_ = true;
                say("relay proxy: TCP leg bound" + std::string(onTcp_ ? ", carrying the session" : " (standby)"));
            }
        }
        if (tcpFailed_.exchange(false) && onTcp_ && sock(tcp_) == kNone) {
            // --relay-tcp, and the relay has no TCP leg: UDP after all.
            onTcp_ = false;
            tcpOut_.clear();
            say("relay proxy: no TCP leg to carry the session; on UDP");
        }
        WSAPOLLFD fds[3]{};
        int nfds = 0;
        fds[nfds++] = {sock(lo_), POLLRDNORM, 0};
        fds[nfds++] = {sock(up_), POLLRDNORM, 0};
        if (sock(tcp_) != kNone) fds[nfds++] = {sock(tcp_), (SHORT)(POLLRDNORM | (tcpOut_.empty() ? 0 : POLLWRNORM)), 0};
        int r = WSAPoll(fds, (ULONG)nfds, 20);
        if (r <= 0) continue;

        if (fds[0].revents & (POLLRDNORM | POLLERR | POLLHUP)) {
            for (;;) {
                sockaddr_storage from{};
                int flen = sizeof from;
                int n = recvfrom(sock(lo_), (char *)buf.data(), (int)buf.size(), 0, (sockaddr *)&from, &flen);
                if (n < 0) break;
                if (n == 0 || from.ss_family != AF_INET || ((sockaddr_in &)from).sin_addr.s_addr != htonl(INADDR_LOOPBACK)) continue;
                memcpy(&quic_, &from, (size_t)flen);
                quicLen_ = flen;
                sendUp(buf.data(), (size_t)n);
            }
        }
        if (fds[1].revents & (POLLRDNORM | POLLERR | POLLHUP)) {
            for (;;) {
                sockaddr_storage from{};
                int flen = sizeof from;
                int n = recvfrom(sock(up_), (char *)buf.data(), (int)buf.size(), 0, (sockaddr *)&from, &flen);
                if (n < 0) break;
                if (n == 0 || !SameEndpoint(from, cfg_.relay.addr)) continue;
                if (qr_relay_is_control(buf.data(), (size_t)n)) {
                    qr_relay_reply rep;
                    if (qr_relay_parse_reply(buf.data(), (size_t)n, &rep) == 0 && rep.kind == QR_RELAY_REJECT)
                        say(std::string("relay proxy: the relay refused the re-BIND (") +
                            (rep.code == QR_RELAY_REJECT_EXPIRED ? "token expired" : "token refused") + "); the registration stands while the session lives");
                    continue;
                }
                if ((size_t)n > QR_RELAY_MAX_DATAGRAM) {
                    merged_++;
                    if (!saidMerge) {
                        saidMerge = true;
                        say("relay proxy: a " + std::to_string(n) + "-byte datagram from the relay: this PC's network merges UDP packets");
                    }
                    switchToTcp("this PC's network merges UDP packets");
                    continue;
                }
                downUdp_++;
                sendDown(buf.data(), (size_t)n);
            }
        }
        if (nfds == 3 && sock(tcp_) != kNone) {
            if (fds[2].revents & (POLLRDNORM | POLLERR | POLLHUP)) tcpRead();
            if (sock(tcp_) != kNone && (fds[2].revents & POLLWRNORM)) tcpFlush();
        }
    }
}

} // namespace qr
