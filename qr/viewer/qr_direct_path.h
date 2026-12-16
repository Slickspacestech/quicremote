// The viewer's direct path beside a relayed session. SPDX-License-Identifier: AGPL-3.0-or-later
//
// When the PC allows it (QR_PERM_DIRECT in WELCOME), the viewer looks for a direct connection
// while the session runs through the relay (qr_wire.h PATHS, qr_direct.h):
//   1. a fresh UDP port, and where the relay sees it (PROBE), on a thread of its own;
//   2. PATHS with that public address over the relayed connection; the PC answers READY with
//      where it listens (or GIVE_UP). Both ends seen at one public address (SAME_SITE): the
//      viewer sends its own LAN addresses too, and the PC answers READY again;
//   3. a second connection to those addresses, LAN ones first (from any port), the public one
//      last (from the port the relay saw), with HELLO caps QR_CAP_PATH and the same token. It
//      starts parked (qr_receiver.h): once the PC lets it in, the owner moves the session onto
//      it, and the relayed connection waits as the standby.
// A try that fails (no answer, symmetric NAT, a firewall in the way) leaves the session where
// it was and tries again later, less and less often. A relay that can't answer PROBE (an older
// one) ends the search for the session.
#pragma once
#include "qr_direct.h"
#include "qr_receiver.h"

#include <array>
#include <atomic>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace qr {

class DirectPath {
public:
    struct Config {
        Endpoint relay;
        std::vector<uint8_t> token; // the viewer's relay token (expired is fine for a day)
        std::array<uint8_t, 32> pin{};
        TransportSettings ts;
        ViewerOptions vo; // the session's; the direct connection says QR_CAP_PATH and starts parked
        ID3D11Device *dev = nullptr;
        PictureSink *sink = nullptr;
        uint64_t firstAfterUs = 1500000; // after the relayed connection is let in
    };
    explicit DirectPath(Config c);
    ~DirectPath();
    DirectPath(const DirectPath &) = delete;
    DirectPath &operator=(const DirectPath &) = delete;

    // Every pass of the owner's loop. relayed: the relayed connection's receiver (it carries the
    // PATHS both ways).
    void Tick(Receiver &relayed);
    // The direct connection's receiver once the PC let it in, waiting for the owner to move the
    // session onto it (Took); null otherwise.
    Receiver *Ready();
    void Took();
    bool Active() const { return state_ == State::Active; }
    uint64_t ActiveSinceUs() const { return activeSinceUs_; }
    Receiver *Rx() { return rx_.get(); } // the direct connection's receiver, if any
    // The owner moved the session back to the relay (the direct one closed or stopped
    // answering): this one goes, and a new try comes later.
    void Drop(const std::string &why);
    // The PC's address it reached, and whether on the same network ("direct (same network)").
    std::string Label() const;
    void Stop();  // stops the direct receiver's threads (before the owner lets go of the windows)
    void Close(); // closes everything (Stop first)

private:
    enum class State { Idle, Probing, Asked, AskedLan, Connecting, Ready, Active };
    void backoff(const std::string &why, bool tellPc);
    void tryNext();
    void closeCandidate();
    void say(const std::string &s);

    Config c_;
    State state_ = State::Idle;
    uint64_t attempt_ = 0, fails_ = 0;
    bool gaveUp_ = false; // for the session (the relay can't answer PROBE)
    uint64_t nextUs_ = 0, deadlineUs_ = 0, activeSinceUs_ = 0, welcomedUs_ = 0;
    Receiver *relayed_ = nullptr;
    // Probing, on its thread.
    std::thread probe_;
    std::atomic<bool> probed_{false};
    bool probeOk_ = false;
    std::string probeErr_;
    DirectPort port_;
    // What the PC offered, in the order to try.
    std::vector<qr_path> offered_;
    bool sameSite_ = false;
    size_t next_ = 0;
    Endpoint at_; // the candidate being tried, or the one it reached
    bool atLan_ = false;
    std::unique_ptr<Receiver> rx_;
    std::unique_ptr<Client> client_;
};

} // namespace qr
