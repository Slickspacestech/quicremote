// Paces bulk data (files) so it never builds the queue that the video's rate control reacts to.
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// msquic sends video first, but once file data is in the network it sits in the same queue: the
// bottleneck's buffer (Wi-Fi, a home uplink). CUBIC fills that buffer, so a file transfer used to
// add ~150 ms to every picture, and the host cut the video's bitrate for a queue it didn't make.
// A transfer the other way does the same to the video's acknowledgements.
//
// So bulk data gets a window of its own, steered by the connection's round trip (LEDBAT-like):
// while the smoothed RTT stays within `target` of the path's minimum, the window grows by a
// quarter per round trip (only while it is being filled); past twice the target it shrinks to
// 70%, at most once per smoothed RTT so a cut can show before the next. The target sits well
// below the video's own threshold (max(15 ms, min RTT / 2)), so files give way first.
//
// The window is counted in bytes sent and not yet acknowledged (Session::PendingBulkBytes), and
// each piece is at most a quarter of it, so a small window isn't one burst.
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace qr {

class BulkPacer {
public:
    static constexpr size_t kMin = 16u << 10;   // ~11 packets: still moves on a slow link
    static constexpr size_t kStart = 256u << 10;
    static constexpr size_t kMax = 16u << 20;
    static constexpr size_t kMinPiece = 16u << 10, kMaxPiece = 1u << 20;

    // srttUs/minRttUs: msquic's smoothed and minimum RTT (0 = no sample yet). inFlight: bulk
    // bytes sent and not acknowledged. Call often; it acts once per round trip.
    void Update(uint64_t nowUs, uint32_t srttUs, uint32_t minRttUs, size_t inFlight) {
        if (!srttUs || !minRttUs) return; // nothing measured yet: the start window
        queueUs_ = srttUs > minRttUs ? srttUs - minRttUs : 0;
        const uint64_t target = TargetUs(minRttUs);
        const uint64_t interval = std::max<uint64_t>(10000, minRttUs);
        peak_ = std::max(peak_, inFlight); // the most in flight this round trip: was it filled?
        if (lastUs_ && nowUs - lastUs_ < interval) return;
        lastUs_ = nowUs;
        const size_t peak = peak_;
        peak_ = 0;
        if (queueUs_ > 2 * target) {
            if (!lastCutUs_ || nowUs - lastCutUs_ >= srttUs) {
                window_ = std::max(kMin, window_ * 7 / 10);
                lastCutUs_ = nowUs;
                cuts_++;
            }
        } else if (queueUs_ <= target && peak * 2 >= window_) {
            window_ = std::min(kMax, window_ + window_ / 4);
        }
        lowest_ = std::min(lowest_, window_);
        highest_ = std::max(highest_, window_);
    }

    // Between Updates (which read msquic's statistics): what is in flight now.
    void Saw(size_t inFlight) { peak_ = std::max(peak_, inFlight); }

    static uint64_t TargetUs(uint32_t minRttUs) { return std::max<uint64_t>(5000, minRttUs / 8); }

    size_t Window() const { return window_; }
    // The next piece's size: small windows go out in small pieces.
    size_t Piece() const { return std::clamp(window_ / 4, kMinPiece, kMaxPiece); }
    // May another piece of `piece` bytes go now?
    bool MaySend(size_t inFlight, size_t piece) const { return inFlight + piece <= window_; }

    uint64_t QueueUs() const { return queueUs_; }
    int Cuts() const { return cuts_; }
    size_t Lowest() const { return lowest_; }
    size_t Highest() const { return highest_; }

private:
    size_t window_ = kStart;
    uint64_t lastUs_ = 0, lastCutUs_ = 0, queueUs_ = 0;
    size_t peak_ = 0;
    int cuts_ = 0;
    size_t lowest_ = kStart, highest_ = kStart;
};

} // namespace qr
