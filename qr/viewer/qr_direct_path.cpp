// The viewer's direct path beside a relayed session (see qr_direct_path.h).
// SPDX-License-Identifier: AGPL-3.0-or-later
#include "qr_direct_path.h"

#include <cstdio>

namespace qr {

namespace {
constexpr uint64_t kSec = 1000000;
constexpr uint64_t kAnswerWait = 8 * kSec; // the PC asks the relay and the firewall first
constexpr uint64_t kLanTry = 1500000;      // a LAN address answers at once, or not at all
constexpr uint64_t kPublicTry = 4 * kSec;
// After a failed try: 15 s, 30 s, 1, 2, then every 5 minutes.
uint64_t backoffUs(uint64_t fails) {
    static const uint64_t steps[] = {15, 30, 60, 120, 300};
    return steps[fails < 5 ? fails : 4] * kSec;
}
} // namespace

DirectPath::DirectPath(Config c) : c_(std::move(c)) {
    c_.vo.caps = QR_CAP_PATH;
    c_.vo.parked = true;
}

DirectPath::~DirectPath() {
    Stop();
    Close();
}

void DirectPath::say(const std::string &s) {
    std::printf("direct: %s\n", s.c_str());
    std::fflush(stdout);
}

void DirectPath::closeCandidate() {
    if (rx_) rx_->Stop(); // its threads use the session: first
    if (client_) client_->Close();
    client_.reset();
    rx_.reset();
}

void DirectPath::backoff(const std::string &why, bool tellPc) {
    closeCandidate();
    if (tellPc && relayed_) { // its listener goes now, not in 20 s
        qr_msg m{};
        m.type = QR_MSG_PATHS;
        m.u.paths.attempt = attempt_;
        m.u.paths.flags = QR_PATHS_GIVE_UP;
        relayed_->Send(m);
    }
    nextUs_ = NowUs() + backoffUs(fails_);
    say(why + (gaveUp_ ? "; staying on the relay" : "; trying again in " + std::to_string(backoffUs(fails_) / kSec) + " s"));
    fails_++;
    state_ = State::Idle;
}

void DirectPath::Tick(Receiver &relayed) {
    relayed_ = &relayed;
    const uint64_t now = NowUs();
    switch (state_) {
    case State::Idle: {
        if (gaveUp_ || relayed.Parked() || !relayed.Welcomed() || !(relayed.Permissions() & QR_PERM_DIRECT)) return;
        if (!welcomedUs_) welcomedUs_ = now;
        if (now < welcomedUs_ + c_.firstAfterUs || now < nextUs_) return;
        attempt_++;
        probed_ = false;
        if (probe_.joinable()) probe_.join();
        probe_ = std::thread([this] {
            probeOk_ = PrepareDirectPort(c_.relay, c_.token.data(), c_.token.size(), {}, port_, probeErr_);
            probed_ = true;
        });
        state_ = State::Probing;
        return;
    }
    case State::Probing: {
        if (!probed_) return;
        probe_.join();
        if (!probeOk_) {
            // No SEEN at all: a relay that doesn't know PROBE. Don't ask it again this session.
            if (probeErr_.find("didn't say") != std::string::npos) gaveUp_ = true;
            backoff("no direct path: " + probeErr_, false);
            return;
        }
        qr_msg m{};
        m.type = QR_MSG_PATHS;
        m.u.paths.attempt = attempt_;
        m.u.paths.path_count = 1;
        m.u.paths.paths[0] = PathOf(port_.seen, QR_PATH_PUBLIC);
        relayed.Send(m);
        say("asking the PC (try " + std::to_string(attempt_) + "; the relay sees this viewer at " + EndpointText(port_.seen) + ")");
        deadlineUs_ = now + kAnswerWait;
        state_ = State::Asked;
        return;
    }
    case State::Asked:
    case State::AskedLan: {
        for (const auto &p : relayed.TakePaths()) {
            if (p.attempt != attempt_) continue; // an older try's answer
            if (p.flags & QR_PATHS_GIVE_UP) {
                backoff("the PC has no direct path to offer", false);
                return;
            }
            if (!(p.flags & QR_PATHS_READY)) continue;
            offered_.clear();
            for (uint32_t i = 0; i < p.path_count; i++)
                if (p.paths[i].kind == QR_PATH_LAN && (p.flags & QR_PATHS_SAME_SITE)) offered_.push_back(p.paths[i]);
            for (uint32_t i = 0; i < p.path_count; i++)
                if (p.paths[i].kind == QR_PATH_PUBLIC) offered_.push_back(p.paths[i]);
            sameSite_ = (p.flags & QR_PATHS_SAME_SITE) != 0;
            if (state_ == State::Asked && sameSite_) {
                // On one site: the PC lets this viewer's own LAN addresses in before it tries them.
                const auto mine = LocalAddresses(port_.localPort);
                if (!mine.empty()) {
                    qr_msg m{};
                    m.type = QR_MSG_PATHS;
                    m.u.paths.attempt = attempt_;
                    m.u.paths.flags = QR_PATHS_SAME_SITE;
                    for (const auto &e : mine)
                        if (m.u.paths.path_count < QR_MAX_PATHS) m.u.paths.paths[m.u.paths.path_count++] = PathOf(e, QR_PATH_LAN);
                    relayed.Send(m);
                    say("on the PC's network: offering this viewer's own addresses");
                    deadlineUs_ = now + kAnswerWait;
                    state_ = State::AskedLan;
                    return;
                }
            }
            std::string list;
            for (const auto &x : offered_) {
                Endpoint e;
                if (EndpointOfPath(x, e)) list += (list.empty() ? "" : ", ") + EndpointText(e);
            }
            say("the PC listens at " + list);
            next_ = 0;
            state_ = State::Connecting;
            tryNext();
            return;
        }
        if (now > deadlineUs_) backoff("the PC didn't answer", true);
        return;
    }
    case State::Connecting: {
        if (rx_ && rx_->Welcomed()) {
            say("connected to " + EndpointText(at_) + (atLan_ ? " (same network)" : ""));
            state_ = State::Ready;
            return;
        }
        if (rx_ && !rx_->Finished() && now < deadlineUs_) return;
        std::string why = rx_ && rx_->Refused() ? "refused: " + rx_->RefusedWhy() : "no answer";
        say(EndpointText(at_) + ": " + why);
        closeCandidate();
        tryNext();
        return;
    }
    case State::Ready:
    case State::Active:
        return;
    }
}

void DirectPath::tryNext() {
    while (next_ < offered_.size()) {
        const qr_path p = offered_[next_++];
        Endpoint e;
        if (!EndpointOfPath(p, e)) continue;
        if (p.kind == QR_PATH_PUBLIC && e.addr.ss_family != port_.seen.addr.ss_family) continue;
        at_ = e;
        atLan_ = p.kind == QR_PATH_LAN;
        rx_ = std::make_unique<Receiver>(c_.vo, c_.dev, c_.sink);
        std::string err;
        if (!rx_->Start(err)) {
            rx_.reset();
            backoff("decoder: " + err, true);
            return;
        }
        client_ = std::make_unique<Client>();
        // The public address from the port the relay saw (the PC's NAT expects it from there);
        // a LAN one from any port (the PC's firewall goes by address).
        const uint16_t from = atLan_ ? 0 : port_.localPort;
        if (!client_->Connect(AddressText(e), PortOf(e), from, c_.pin.data(), rx_.get(), c_.ts, err)) {
            say(EndpointText(e) + ": " + err);
            closeCandidate();
            continue;
        }
        deadlineUs_ = NowUs() + (atLan_ ? kLanTry : kPublicTry);
        return;
    }
    backoff("no direct connection", true);
}

Receiver *DirectPath::Ready() { return state_ == State::Ready ? rx_.get() : nullptr; }

void DirectPath::Took() {
    state_ = State::Active;
    activeSinceUs_ = NowUs(); // fails_ stays: a path that drops at once backs off further (Drop)
}

void DirectPath::Drop(const std::string &why) {
    // A path that held for a while was good: try again soon.
    if (NowUs() - activeSinceUs_ > 60 * kSec) fails_ = 0;
    state_ = State::Idle;
    activeSinceUs_ = 0;
    backoff("the direct connection " + why + ": back on the relay", false);
}

std::string DirectPath::Label() const {
    if (state_ != State::Active) return "relayed";
    return atLan_ ? "direct (same network)" : "direct";
}

void DirectPath::Stop() {
    if (rx_) rx_->Stop();
}

void DirectPath::Close() {
    if (probe_.joinable()) probe_.join();
    closeCandidate();
    state_ = State::Idle;
}

} // namespace qr
