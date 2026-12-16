// The viewer's audio jitter buffer. SPDX-License-Identifier: AGPL-3.0-or-later
//
// Audio arrives as datagrams of one 20 ms Opus packet each, stamped with the 48 kHz sample
// clock of their first sample. Lost ones are never sent again and may come out of order. The
// player takes one 20 ms slot at a time from here:
//   - Packet: decode these bytes;
//   - Lost:   the slot's packet is missing but later ones are here, so conceal it (Opus PLC);
//   - Silence: nothing to play (not started, or ran dry): play silence, and start again once
//     `target` packets are buffered.
// The target starts at 3 packets (60 ms), rises by one after each run-dry (up to 8) and
// falls by one after 30 s without one (down to 2). Audio more than 240 ms behind is skipped.
// Running dry because the PC went quiet is not the network's doing: WASAPI loopback sends
// nothing while nothing plays, and the host's clock then jumps ahead. So a run-dry counts (and
// raises the target) only when the next packet is the one that was due, give or take 200 ms;
// otherwise it was a pause.
//
// The host's clock may jump forward after a gap in its capture (it re-syncs to the wall clock
// after 200 ms), so timestamps aren't always on a 960-sample grid: a packet that starts within
// one slot of the expected time counts as that slot. Pure logic, no locks: the caller owns that.
#pragma once
#include <cstddef>
#include <cstdint>
#include <map>
#include <vector>

namespace qr {

class AudioJitter {
public:
    static constexpr int64_t kSlot = 960; // samples per packet: 20 ms at 48 kHz
    enum class Next { Packet, Lost, Silence };

    struct Stats {
        uint64_t received = 0, late = 0, duplicate = 0, lost = 0, underruns = 0, pauses = 0, skipped = 0;
        int target = 3; // packets buffered before playing starts
    };

    explicit AudioJitter(int target = 3, int minTarget = 2, int maxTarget = 8, int maxBehind = 12)
        : minTarget_(minTarget), maxTarget_(maxTarget), maxBehind_(maxBehind) {
        stats_.target = target;
    }

    void Push(uint32_t ts, const uint8_t *data, size_t len) {
        stats_.received++;
        const int64_t t = unwrap(ts);
        if (dry_) { // the first packet after running dry says which it was
            dry_ = false;
            if (t - dryNext_ < kPauseGap) {
                stats_.underruns++;
                if (stats_.target < maxTarget_) stats_.target++;
                sinceUnderrun_ = 0;
            } else {
                stats_.pauses++;
            }
        }
        if (playing_ && t + kSlot <= next_) { // its slot has been played
            stats_.late++;
            return;
        }
        auto [it, added] = q_.try_emplace(t);
        if (!added) {
            stats_.duplicate++;
            return;
        }
        it->second.assign(data, data + len);
        // Too far behind (a burst after a stall, or this clock outran the PC's): skip to the target.
        if (playing_ && !q_.empty() && q_.rbegin()->first - next_ >= maxBehind_ * kSlot) {
            const int64_t keepFrom = q_.rbegin()->first - (stats_.target - 1) * kSlot;
            while (!q_.empty() && q_.begin()->first < keepFrom) {
                q_.erase(q_.begin());
                stats_.skipped++;
            }
            next_ = q_.begin()->first;
        }
    }

    // The next 20 ms. out gets the packet's bytes for Next::Packet.
    Next Pop(std::vector<uint8_t> &out) {
        pops_++;
        if (sinceUnderrun_++ >= 1500 && stats_.target > minTarget_) { // 30 s of slots without running dry
            stats_.target--;
            sinceUnderrun_ = 0;
        }
        if (!playing_) {
            if ((int)q_.size() < stats_.target) return Next::Silence;
            playing_ = true;
            next_ = q_.begin()->first;
        }
        while (!q_.empty() && q_.begin()->first + kSlot <= next_) { // arrived for a slot already played
            q_.erase(q_.begin());
            stats_.late++;
        }
        if (q_.empty()) { // ran dry: late packets, or the PC went quiet (Push tells)
            playing_ = false;
            dry_ = true;
            dryNext_ = next_;
            return Next::Silence;
        }
        const int64_t first = q_.begin()->first;
        if (first - next_ < kSlot) { // this slot's packet (maybe a little off the grid)
            out.swap(q_.begin()->second);
            q_.erase(q_.begin());
            next_ = first + kSlot;
            return Next::Packet;
        }
        if (first - next_ >= maxBehind_ * kSlot) { // the host's clock jumped: follow it
            next_ = first;
            out.swap(q_.begin()->second);
            q_.erase(q_.begin());
            next_ += kSlot;
            return Next::Packet;
        }
        next_ += kSlot; // missing, later ones here
        stats_.lost++;
        return Next::Lost;
    }

    int Buffered() const { return (int)q_.size(); }
    bool Playing() const { return playing_; }
    const Stats &GetStats() const { return stats_; }

    // A new stream (sound turned off and on again): forget the old clock.
    void Reset() {
        q_.clear();
        playing_ = false;
        haveClock_ = false;
        dry_ = false;
    }

private:
    int64_t unwrap(uint32_t ts) {
        if (!haveClock_) {
            haveClock_ = true;
            lastTs_ = ts;
            lastExt_ = (int64_t)ts + (int64_t(1) << 33); // room below for the first packets' reordering
            return lastExt_;
        }
        lastExt_ += (int32_t)(ts - lastTs_);
        lastTs_ = ts;
        return lastExt_;
    }

    static constexpr int64_t kPauseGap = 10 * kSlot; // 200 ms

    std::map<int64_t, std::vector<uint8_t>> q_;
    bool playing_ = false, haveClock_ = false, dry_ = false;
    int64_t next_ = 0, lastExt_ = 0, dryNext_ = 0;
    uint32_t lastTs_ = 0;
    uint64_t pops_ = 0, sinceUnderrun_ = 0;
    int minTarget_, maxTarget_, maxBehind_;
    Stats stats_;
};

} // namespace qr
