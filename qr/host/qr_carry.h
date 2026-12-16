// Platform sessions the service carries across a host restart. SPDX-License-Identifier: AGPL-3.0-or-later
//
// The host child runs in the console session, so a new console user (Switch user, a sign-out,
// the sign-in screen after a sign-in) restarts it, and its sessions' listeners go with it. The
// service keeps what op=listen needs to make each one again in the next host, on the same local
// port, which the relay still has registered (a forwarded packet keeps a relay session alive, and
// the viewer keeps sending while it reconnects): the session, the relay and its token, the
// permissions and approval, the port, and the SHA-256 of the viewer token the host let in, which
// may come back after it expired.
//
// While carried, a session is reported open (op=sessions active), so the agent doesn't tell the
// platform it ended; after kCarryMs without a host that takes it again, it ends as host_stopped.
// Thread-safe. Times are the caller's milliseconds (GetTickCount64).
#pragma once
#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "qr_ctl.h"

namespace qr {

class SessionCarry {
  public:
    static constexpr uint64_t kCarryMs = 90'000;
    static constexpr uint64_t kEndedKeepMs = 60 * 60'000;

    struct Item {
        std::string session; // 32 hex
        std::string relay, relayToken, permissions, approval;
        std::string port;    // the listener's local port
        std::string grant;   // SHA-256 (hex) of the viewer token let in; "" until one was
        bool carrying = false; // its host stopped, and no host is listening for it again yet
        uint64_t until = 0;    // carrying: when it ends
    };

    // The host listens for it now (session_start's request and the host's reply).
    void Started(const std::string &session, const std::string &relay, const std::string &relayToken,
                 const std::string &permissions, const std::string &approval, const std::string &port);
    // The platform ended it. True if it was being carried (no host has it).
    bool Forget(const std::string &session);
    // The running host's op=sessions reply: its listeners' ports and admitted tokens (rejoin), and
    // what it no longer has. What is carried is left alone: the host that has it is still to come.
    void Update(const CtlMsg &hostReply);
    // The host stopped: its sessions wait for the next one (carry), or end now.
    void HostStopped(uint64_t nowMs, bool carry);
    // The sessions to make again in a new host.
    std::vector<Item> ToRejoin();
    // A new host is listening for it again (ok), or refused to (it ends).
    void Rejoined(const std::string &session, bool ok, const std::string &port, uint64_t nowMs);
    // The op=sessions reply for the agent: the host's (nullptr: none running), with what is carried
    // in active and what ended here in ended, without rejoin. With no host and nothing carried,
    // host=0 as before.
    CtlMsg Reply(const CtlMsg *hostReply, uint64_t nowMs);
    size_t Size();

  private:
    void endLocked(const std::string &session, uint64_t nowMs);
    void expireLocked(uint64_t nowMs);
    std::mutex mu_;
    std::map<std::string, Item> items_;
    struct Ended {
        std::string session;
        uint64_t at;
    };
    std::deque<Ended> ended_; // host_stopped, the last hour
};

// "a,b,c" -> {a, b, c}, empty parts dropped.
std::vector<std::string> SplitList(const std::string &list);

} // namespace qr
