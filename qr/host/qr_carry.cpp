// Platform sessions the service carries across a host restart (see qr_carry.h).
// SPDX-License-Identifier: AGPL-3.0-or-later
#include "qr_carry.h"

#include <algorithm>

namespace qr {

std::vector<std::string> SplitList(const std::string &list) {
    std::vector<std::string> out;
    size_t start = 0;
    while (start <= list.size()) {
        size_t comma = list.find(',', start);
        if (comma == std::string::npos) comma = list.size();
        if (comma > start) out.push_back(list.substr(start, comma - start));
        start = comma + 1;
    }
    return out;
}

namespace {

bool Has(const std::vector<std::string> &list, const std::string &s) { return std::find(list.begin(), list.end(), s) != list.end(); }

std::string Joined(const std::string &a, const std::string &b) { return a.empty() ? b : b.empty() ? a : a + "," + b; }

} // namespace

void SessionCarry::Started(const std::string &session, const std::string &relay, const std::string &relayToken,
                           const std::string &permissions, const std::string &approval, const std::string &port) {
    std::lock_guard lock(mu_);
    Item &it = items_[session];
    it = Item{};
    it.session = session;
    it.relay = relay;
    it.relayToken = relayToken;
    it.permissions = permissions;
    it.approval = approval;
    it.port = port;
}

bool SessionCarry::Forget(const std::string &session) {
    std::lock_guard lock(mu_);
    auto it = items_.find(session);
    if (it == items_.end()) return false;
    const bool carried = it->second.carrying;
    items_.erase(it);
    return carried;
}

void SessionCarry::Update(const CtlMsg &hostReply) {
    auto get = [&](const char *k) {
        auto it = hostReply.find(k);
        return it == hostReply.end() ? std::string() : it->second;
    };
    const std::vector<std::string> active = SplitList(get("active"));
    std::lock_guard lock(mu_);
    for (const auto &entry : SplitList(get("rejoin"))) {
        // HEX:port:sha (sha may be empty)
        const size_t a = entry.find(':'), b = a == std::string::npos ? a : entry.find(':', a + 1);
        if (b == std::string::npos) continue;
        auto it = items_.find(entry.substr(0, a));
        if (it == items_.end() || it->second.carrying) continue;
        it->second.port = entry.substr(a + 1, b - a - 1);
        const std::string sha = entry.substr(b + 1);
        if (!sha.empty()) it->second.grant = sha;
    }
    // The host has what it lists; anything else it had has ended (its ended list says why).
    for (auto it = items_.begin(); it != items_.end();)
        if (!it->second.carrying && !Has(active, it->first)) it = items_.erase(it);
        else ++it;
}

void SessionCarry::HostStopped(uint64_t nowMs, bool carry) {
    std::lock_guard lock(mu_);
    std::vector<std::string> end;
    for (auto &[id, it] : items_) {
        if (it.carrying) continue; // keeps its deadline
        if (carry) {
            it.carrying = true;
            it.until = nowMs + kCarryMs;
        } else {
            end.push_back(id);
        }
    }
    for (const auto &id : end) endLocked(id, nowMs);
}

std::vector<SessionCarry::Item> SessionCarry::ToRejoin() {
    std::lock_guard lock(mu_);
    std::vector<Item> out;
    for (const auto &[id, it] : items_)
        if (it.carrying) out.push_back(it);
    return out;
}

void SessionCarry::Rejoined(const std::string &session, bool ok, const std::string &port, uint64_t nowMs) {
    std::lock_guard lock(mu_);
    auto it = items_.find(session);
    if (it == items_.end()) return; // ended meanwhile
    if (!ok) {
        endLocked(session, nowMs);
        return;
    }
    it->second.carrying = false;
    it->second.until = 0;
    if (!port.empty()) it->second.port = port;
}

CtlMsg SessionCarry::Reply(const CtlMsg *hostReply, uint64_t nowMs) {
    std::lock_guard lock(mu_);
    expireLocked(nowMs);
    std::string carried, endedHere;
    for (const auto &[id, it] : items_)
        if (it.carrying) carried = Joined(carried, id);
    for (const auto &e : ended_) endedHere = Joined(endedHere, e.session + ":host_stopped");
    if (!hostReply) {
        if (carried.empty()) return {{"ok", "1"}, {"host", "0"}, {"active", ""}, {"ended", endedHere}};
        return {{"ok", "1"}, {"host", "1"}, {"active", carried}, {"connected", ""}, {"ended", endedHere}};
    }
    CtlMsg out = *hostReply;
    out.erase("rejoin");
    if (out["ok"] != "1") return out;
    std::vector<std::string> active = SplitList(out["active"]);
    for (const auto &id : SplitList(carried))
        if (!Has(active, id)) out["active"] = Joined(out["active"], id);
    out["ended"] = Joined(out["ended"], endedHere);
    return out;
}

size_t SessionCarry::Size() {
    std::lock_guard lock(mu_);
    return items_.size();
}

void SessionCarry::endLocked(const std::string &session, uint64_t nowMs) {
    items_.erase(session);
    ended_.push_back({session, nowMs});
    while (ended_.size() > 64) ended_.pop_front();
}

void SessionCarry::expireLocked(uint64_t nowMs) {
    std::vector<std::string> end;
    for (const auto &[id, it] : items_)
        if (it.carrying && nowMs >= it.until) end.push_back(id);
    for (const auto &id : end) endLocked(id, nowMs);
    while (!ended_.empty() && nowMs - ended_.front().at > kEndedKeepMs) ended_.pop_front();
}

} // namespace qr
