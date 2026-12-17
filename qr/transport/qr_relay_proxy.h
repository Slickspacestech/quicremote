// The viewer's relay proxy (build 29). SPDX-License-Identifier: AGPL-3.0-or-later
//
// msquic owns its socket and sends every datagram where it was told, so to choose *how* a
// relayed session reaches the relay the viewer puts a proxy in between: msquic talks to a
// loopback UDP socket, and the proxy carries its datagrams to the relay over the UDP socket
// registered with BIND or over a TCP leg on the relay's port number (qr_relay.h, "TCP legs").
//
// The TCP leg is bound at the start, while the token is fresh, and stays idle as a standby. The
// proxy moves to it, and stays, when
//  - a datagram from the relay is bigger than QR_RELAY_MAX_DATAGRAM: this PC's network (a Wi-Fi
//    driver applying receive segment coalescing to UDP) merged several into one, and QUIC drops
//    such a datagram whole; the merged one is dropped here too, QUIC sends it again;
//  - UseTcp() is called (the viewer saw the same on a path the proxy doesn't carry);
//  - Config::forceTcp (--relay-tcp), from the first packet.
// The relay answers over the leg the viewer last sent on, so the host never notices. A relay
// without TCP legs just leaves the proxy on UDP.
#pragma once
#include "qr_relay_bind.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace qr {

class RelayProxy {
public:
    struct Config {
        Endpoint relay;
        std::vector<uint8_t> token;
        bool forceTcp = false;
        // Lines for the viewer's log (from the proxy's threads); optional.
        std::function<void(const std::string &)> log;
    };
    struct Counters {
        uint64_t upUdp = 0, upTcp = 0;     // datagrams to the relay, per leg
        uint64_t downUdp = 0, downTcp = 0; // datagrams from the relay, per leg
        uint64_t merged = 0;               // datagrams from the relay too big to be one
        uint64_t dropped = 0;              // a TCP leg too slow, or nowhere to send yet
    };

    RelayProxy() = default;
    ~RelayProxy() { Stop(); }
    RelayProxy(const RelayProxy &) = delete;
    RelayProxy &operator=(const RelayProxy &) = delete;

    // Registers the UDP leg (BIND, as RelayBind, but the proxy keeps the socket), opens the
    // loopback socket and starts forwarding; the TCP leg is bound in the background. When UDP
    // gets no answer at all (a network that blocks it), the TCP leg is bound at once and carries
    // the session. False with err (and bound.reject_code) when the relay refused, or answered on
    // neither.
    bool Start(Config cfg, RelayBindResult &bound, std::string &err);
    void Stop();

    // msquic connects to 127.0.0.1 on this port.
    uint16_t LoopbackPort() const { return loPort_; }
    // A reconnect: BIND again over UDP from the registered socket. A refused (expired) token is
    // fine: the relay keeps the registration while the session is alive.
    void Rebind();
    // Move to the TCP leg now (and stay); why is for the log. Does nothing without a TCP leg.
    void UseTcp(const std::string &why);

    bool OnTcp() const { return onTcp_.load(); }
    bool TcpReady() const { return tcpReady_.load(); }
    uint64_t Merged() const { return merged_.load(); }
    Counters Stats() const;
    // For the title: "" on UDP, else what carries the session and why.
    std::string Label() const;

private:
    void loop();
    void connectTcp();
    // Connects and BINDs a TCP leg; the socket goes to sock.
    bool bindTcp(uintptr_t &sock, RelayBindResult &out, std::string &why);
    void say(const std::string &line);
    bool switchToTcp(const std::string &why);
    void sendUp(const uint8_t *p, size_t n);
    void sendDown(const uint8_t *p, size_t n);
    void tcpRead();
    void tcpFlush();
    void tcpLost(const std::string &why);

    Config cfg_;
    uintptr_t lo_ = ~(uintptr_t)0, up_ = ~(uintptr_t)0, tcp_ = ~(uintptr_t)0; // SOCKETs
    uint16_t loPort_ = 0;
    sockaddr_storage quic_{}; // msquic's socket, learned from its first datagram
    int quicLen_ = 0;
    std::atomic<bool> stop_{false}, onTcp_{false}, tcpReady_{false};
    std::atomic<uint64_t> merged_{0};
    std::thread loop_, tcpThread_;
    mutable std::mutex mu_; // tcp handoff + why_
    uintptr_t pendingTcp_ = ~(uintptr_t)0;
    std::string why_;
    // owned by loop()
    std::string tcpOut_;
    std::vector<uint8_t> tcpIn_;
    std::atomic<uint64_t> upUdp_{0}, upTcp_{0}, downUdp_{0}, downTcp_{0}, dropped_{0};
    std::atomic<bool> tcpFailed_{false}, saidNoTcp_{false};
};

} // namespace qr
