// Capture -> encode -> QUIC. SPDX-License-Identifier: AGPL-3.0-or-later
#include "qr_sender.h"

#include "media/Encoder.h"
#include "qr_h264.h"

#include <windows.h>
#include <roapi.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <vector>

namespace qr {

namespace {
double pct(std::vector<double> v, double p) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    size_t i = (size_t)(p * (double)(v.size() - 1) + 0.5);
    return v[std::min(i, v.size() - 1)];
}

// After a change, resend the still picture a few times (this also flushes a frame an async
// hardware encoder is still holding), then every 250 ms. Upstream's capture loop does the same.
uint64_t still_interval_us(int settleRemaining) {
    static const int kSettleMs[6] = {35, 50, 70, 95, 120, 150};
    if (settleRemaining > 0) return (uint64_t)kSettleMs[std::clamp(6 - settleRemaining, 0, 5)] * 1000;
    return 250000;
}

// A plain sleep rounds up to the system tick (15.6 ms unless something raised the timer
// resolution), which would turn a 16.7 ms frame interval into 31 ms.
void sleep_us(HANDLE timer, uint64_t us) {
    if (timer) {
        LARGE_INTEGER due;
        due.QuadPart = -(LONGLONG)(us * 10);
        if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) {
            WaitForSingleObject(timer, INFINITE);
            return;
        }
    }
    std::this_thread::sleep_for(std::chrono::microseconds(us));
}

struct PtsEntry {
    int64_t pts = -1;
    uint64_t captureUs = 0;
    bool repeat = false;
};
} // namespace

VideoSender::VideoSender(Session &s, uint64_t displayId, OpenSource open, const SenderConfig &cfg)
    : s_(s), displayId_(displayId), open_(std::move(open)), cfg_(cfg) {
    bitrate_ = std::clamp(cfg_.bitrate, cfg_.minBitrate, cfg_.maxBitrate);
    stats_.bitrate = bitrate_;
    windowStartUs_ = NowUs();
    thread_ = std::thread([this] { run(); });
}

VideoSender::~VideoSender() {
    stop_ = true;
    if (thread_.joinable()) thread_.join();
}

void VideoSender::OnAcked(uint64_t, uint64_t sentUs, size_t bytes, bool delivered) {
    uint64_t now = NowUs();
    std::lock_guard lock(mu_);
    if (delivered) {
        stats_.delivered++;
        adaptBytes_ += bytes;
        ackMs_.push_back((double)(now - sentUs) / 1000.0);
        minAckUs_ = std::min(minAckUs_, now - sentUs);
        ackedFrames_++;
    } else {
        stats_.undelivered++;
    }
}

SenderStats VideoSender::Stats() {
    std::lock_guard lock(mu_);
    uint64_t now = NowUs();
    double secs = (double)(now - windowStartUs_) / 1e6;
    if (secs >= 0.5) {
        stats_.encodeMsP50 = pct(encodeMs_, 0.5);
        stats_.encodeMsP95 = pct(encodeMs_, 0.95);
        stats_.ackMsP50 = pct(ackMs_, 0.5);
        stats_.ackMsP95 = pct(ackMs_, 0.95);
        stats_.fps = (double)windowFrames_ / secs;
        stats_.mbps = (double)windowBytes_ * 8 / secs / 1e6;
        encodeMs_.clear();
        ackMs_.clear();
        windowFrames_ = windowBytes_ = 0;
        windowStartUs_ = now;
    }
    return stats_;
}

// Every 250 ms. Congestion is any of:
//   - a standing queue: even the quickest frame waits well beyond the path's minimum RTT;
//   - a picture held back by a full send pipe while frames still come back: the link
//     carries less than is sent;
//   - loss over 10%;
//   - a link that stops delivering for over a second.
// Random loss alone is not: QUIC repairs it, and backing off for it starves a lossy Wi-Fi link
// for nothing. Nor is a short stall, when almost nothing comes back: Wi-Fi and mobile links
// stall for a few hundred ms whatever is sent (a remote test saw ack delays jump from 45 to
// 175 ms at 0.3 Mbit/s as often as at 12), and the backlog then arrives at once. Cutting for
// each stall kept the bitrate at a quarter of what the link carried.
//
// On congestion, drop to 85% of what the link delivered (at most -30% a step), then hold for a
// few round trips while the queue drains instead of cutting again for the same queue. The
// frames that sat through a stall still arrive late and look like a queue, so a run of cuts
// with a stall in or next to it, all within 3 s and never losing over 2%, is undone once the
// link has been clean for two windows (a stall's first cut often comes a window before the
// stall shows; a stall delays packets, an overflowing queue drops them). If going back
// brings the queue back within a second, the rate that was clean stays, and there are no such
// restores for 20 s. Otherwise the rate climbs while the encoder uses most of its budget: 8% a
// step for 5 s after a cut, 15% after that.
void VideoSender::adapt(uint64_t now, void *encoderPtr) {
    if (!cfg_.adapt || now - lastAdaptUs_ < 250000) return;
    auto *encoder = static_cast<tv::Encoder *>(encoderPtr);
    double secs = lastAdaptUs_ ? (double)(now - lastAdaptUs_) / 1e6 : 0.25;
    lastAdaptUs_ = now;
    LinkStats ls;
    bool haveStats = s_.Stats(ls);
    uint64_t blocked, acked, minAck, ackedFrames;
    double usedBps;
    {
        std::lock_guard lock(mu_);
        blocked = blocked_ - blockedAtAdapt_;
        blockedAtAdapt_ = blocked_;
        acked = adaptBytes_;
        adaptBytes_ = 0;
        usedBps = (double)acked * 8 / secs;
        minAck = minAckUs_;
        ackedFrames = ackedFrames_;
        minAckUs_ = UINT64_MAX;
        ackedFrames_ = 0;
    }
    uint64_t lostDelta = 0, sentDelta = 0;
    if (haveStats) {
        lostDelta = ls.lostPackets - std::min(ls.lostPackets, lostAtAdapt_);
        sentDelta = ls.sentPackets - std::min(ls.sentPackets, sentPktsAtAdapt_);
        lostAtAdapt_ = ls.lostPackets;
        sentPktsAtAdapt_ = ls.sentPackets;
    }
    const uint64_t rtt = haveStats && ls.rttUs ? ls.rttUs : 50000;
    // A standing queue delays every frame, even the smallest sent into an idle moment; a
    // burst (a big frame) only delays itself and the few behind it. So: the quickest frame
    // of the last 250 ms, from SendFrame to its last byte acknowledged, against the path's
    // minimum round trip. The smoothed RTT read a 5 Mbit/s link as full at 2 Mbit/s.
    const uint64_t queueUs = haveStats && ls.minRttUs && ackedFrames >= 3 && minAck > ls.minRttUs ? minAck - ls.minRttUs : 0;
    const bool queueing = queueUs > std::max<uint64_t>(15000, ls.minRttUs / 2);
    const bool heavyLoss = sentDelta >= 50 && lostDelta * 10 > sentDelta;
    // Over 2%: more than a lossy Wi-Fi link's random loss, which QUIC repairs.
    const bool lossy = lostDelta * 50 > sentDelta;
    // Held back while almost nothing is acknowledged: the link has stopped, which says nothing
    // about its capacity. A link that is only too slow still delivers about what it can, half
    // the bitrate or more in the bench runs; a stall delivered 1-7%. Its first window is never
    // quite empty, because what was sent just before it still arrives. For half a second
    // after, a full pipe is its backlog draining, not the link falling behind. A real drop in
    // capacity shows as a queue instead, and a queue that overflows loses packets: deliveries
    // collapse then too (33% loss on a 5 Mbit/s bench link), so a lossy window is no stall.
    // Nor is one with a big frame still crossing: a frame counts as delivered only when all of
    // it is, and a keyframe takes ~0.4 s over 2 Mbit/s. A stall holds only the few frames the
    // send pipe allows, ~0.1 s of bitrate.
    const Outbound pending = s_.Pending();
    const bool bigFrameCrossing = (double)pending.bytes * 8 > 0.2 * bitrate_;
    const bool stalled = blocked && usedBps < 0.3 * bitrate_ && !lossy && !bigFrameCrossing;
    if (stalled) lastStallUs_ = now;
    stalledWindows_ = stalled ? stalledWindows_ + 1 : 0;
    const bool nearStall = lastStallUs_ && now - lastStallUs_ <= 600000;
    const bool longStall = stalledWindows_ >= 4;
    const bool behind = blocked && ackedFrames > 0 && !nearStall;
    if (cutFrom_ && now - cutStartUs_ >= 3000000) cutFrom_ = 0; // too long for a stall
    if (cutFrom_ && stalled) cutNearStall_ = true;
    if (cutFrom_ && lossy) cutLossy_ = true;
    const bool holding = lastDecreaseUs_ && now - lastDecreaseUs_ < std::max<uint64_t>(400000, 3 * rtt);
    const bool congested = queueing || heavyLoss || longStall || behind;
    cleanWindows_ = !congested && !blocked && ackedFrames >= 3 ? cleanWindows_ + 1 : 0;
    int next = bitrate_;
    const char *why = nullptr;
    if (congested && !holding) {
        if (restoredUs_ && now - restoredUs_ < 1000000) {
            next = restoredFrom_;
            noRestoreUntilUs_ = now + 20000000;
            why = "restore undone";
        } else {
            if (!cutFrom_) {
                cutFrom_ = bitrate_;
                cutStartUs_ = now;
                cutNearStall_ = nearStall;
                cutLossy_ = lossy;
            }
            double target = bitrate_ * 0.85;
            if (usedBps > 0) target = std::min(target, usedBps * 0.85);
            next = std::max(cfg_.minBitrate, (int)std::max(target, bitrate_ * 0.7));
            why = queueing ? "queueing" : heavyLoss ? "heavy loss" : longStall ? "stalled" : "skipped captures";
        }
        restoredUs_ = 0;
        lastDecreaseUs_ = now;
    } else {
        if (cutFrom_ && cleanWindows_ >= 2 && !holding) {
            if (cutNearStall_ && !cutLossy_ && now >= noRestoreUntilUs_ && cutFrom_ > bitrate_) {
                restoredFrom_ = bitrate_;
                restoredUs_ = now;
                next = cutFrom_;
                why = "restore";
            }
            cutFrom_ = 0;
        }
        // A window that only settles a run of cuts can still climb. Under random loss the
        // cuts come every couple of seconds, and losing a window per cycle cost ~20% bitrate.
        if (!why && !blocked && !queueing && !heavyLoss && now - lastDecreaseUs_ > 1500000 && usedBps > 0.6 * bitrate_) {
            const double step = now - lastDecreaseUs_ > 5000000 ? 1.15 : 1.08;
            next = std::min(cfg_.maxBitrate, (int)(bitrate_ * step));
            why = "clean";
        }
    }
    if (cfg_.logAdapt && why && next != bitrate_)
        std::fprintf(stderr, "adapt %.2f -> %.2f Mbit/s (%s; used %.2f, queue %.1f ms, rtt %.1f ms, lost %llu/%llu, blocked %llu)\n",
                     bitrate_ / 1e6, next / 1e6, why, usedBps / 1e6, queueUs / 1000.0, rtt / 1000.0, (unsigned long long)lostDelta,
                     (unsigned long long)sentDelta, (unsigned long long)blocked);
    if (next != bitrate_) {
        bitrate_ = next;
        if (encoder) encoder->setBitrate(bitrate_);
        std::lock_guard lock(mu_);
        stats_.bitrate = bitrate_;
    }
}

void VideoSender::run() {
    HRESULT ro = RoInitialize(RO_INIT_MULTITHREADED);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    HANDLE pace = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    std::unique_ptr<FrameSource> src;
    std::unique_ptr<tv::Encoder> enc;
    std::string impl;
    std::vector<std::string> failed;
    PtsEntry ring[64];
    size_t ringWrite = 0;
    int64_t lastPts = 0;
    std::vector<uint8_t> au; // the access unit as sent, without filler
    uint64_t seq = 0, lastSentUs = 0, contentUs = 0, nextCaptureUs = 0;
    int settle = 0, errors = 0;
    bool valid = false, dirty = false;
    SourceFrame frame;
    auto setError = [&](const std::string &e) {
        std::lock_guard lock(mu_);
        stats_.error = e;
    };

    while (!stop_ && !s_.closed()) {
        std::string err;
        if (!src) {
            src = open_(err);
            if (!src) {
                setError(err.empty() ? "cannot open the display" : err);
                if (++errors > 15) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
                continue;
            }
            enc.reset();
            failed.clear();
            valid = dirty = false;
            keyPending_ = true;
            std::lock_guard lock(mu_);
            stats_.source = src->Name();
            stats_.width = src->Width();
            stats_.height = src->Height();
        }

        uint64_t now = NowUs();
        const uint64_t frameUs = 1000000u / (uint64_t)std::max(1, cfg_.fps);
        // Hold to the frame rate on a fixed grid, not "an interval after the last picture": a
        // 100 Hz screen then gives 60 pictures a second (some 10 ms apart, some 20), not 50. A
        // picture that is owed (a keyframe, one waiting on the link) never waits for the grid.
        if (valid && !dirty && !keyPending_ && now < nextCaptureUs) {
            sleep_us(pace, std::min(nextCaptureUs - now, frameUs));
            now = NowUs();
        }
        // How long to wait for a new picture: not at all when one is owed, else until the next
        // still resend is due (at most one frame interval, so a skip clears quickly).
        unsigned waitMs = 100;
        if (valid) {
            if (dirty || keyPending_) waitMs = 0;
            else {
                uint64_t due = lastSentUs + still_interval_us(settle);
                waitMs = due <= now ? 0 : (unsigned)std::clamp<uint64_t>((due - now) / 1000, 1, std::max<uint64_t>(1, frameUs / 1000));
            }
        }
        SourceFrame f;
        SourceResult r = src->Next(waitMs, f, err);
        if (r == SourceResult::Recreate) {
            src.reset();
            continue;
        }
        if (r == SourceResult::Error) {
            setError(err);
            src.reset();
            if (++errors > 15) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            continue;
        }
        if (r == SourceResult::Frame) {
            if (dirty) { // the last picture never went out
                std::lock_guard lock(mu_);
                stats_.skipped++;
            }
            frame = f;
            contentUs = f.captureUs;
            valid = dirty = true;
            settle = 6;
            errors = 0;
        } else if (f.nv12 || f.nv12Data) {
            frame = f; // same picture (the source may hand back a new texture pointer)
        }
        if (!valid) continue;
        now = NowUs();
        bool key = keyPending_;
        bool still = !dirty && now - lastSentUs >= still_interval_us(settle);
        if (!dirty && !key && !still) continue;

        // Backpressure: don't add to a queue that is already late; send the newest picture once
        // it drains. Full = more frames in flight than a round trip's worth plus a few. Stalled =
        // the oldest unacknowledged frame has waited two round trips and more: a lost packet is
        // repaired well within that, so it means the link itself has stopped.
        Outbound out = s_.Pending();
        LinkStats ls;
        uint64_t rtt = s_.Stats(ls) && ls.rttUs ? ls.rttUs : 50000;
        uint64_t maxFrames = 4 + rtt / std::max<uint64_t>(1, frameUs);
        if ((uint64_t)out.frames >= maxFrames || (out.oldestSentUs && now - out.oldestSentUs > 2 * rtt + 150000)) {
            if (dirty) { // rate control's signal: a picture was ready and the link wasn't
                std::lock_guard lock(mu_);
                blocked_++;
            }
            adapt(now, enc.get());
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            continue;
        }

        if (!enc) {
            // The viewer asks for a keyframe whenever it loses its place, so periodic ones only
            // cost bandwidth: each is a burst several frames long that holds up the frames
            // behind it. One every two minutes stays as a backstop.
            tv::setH264GopFrames(cfg_.fps * 120);
            tv::setVbvFrames(cfg_.vbvFrames);
            enc = frame.nv12 ? tv::selectEncoder(frame.nv12, src->Vendor(), tv::VideoCodec::H264, cfg_.fps, bitrate_, impl, failed, &err)
                             : tv::selectSoftwareEncoder(src->Width(), src->Height(), tv::VideoCodec::H264, cfg_.fps, bitrate_, impl,
                                                         failed, &err);
            if (!enc) {
                setError(err.empty() ? "no H.264 encoder" : err);
                if (++errors > 15) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                continue;
            }
            key = true;
            std::lock_guard lock(mu_);
            stats_.encoder = impl;
            stats_.error.clear();
        }
        keyPending_ = false;

        // pts: 90 kHz, strictly increasing (the encoder maps it through); the ring maps it back
        // to the picture's capture time.
        int64_t pts = std::max(lastPts + 1, (int64_t)(now * 9 / 100));
        lastPts = pts;
        ring[ringWrite++ & 63u] = {pts, contentUs, !dirty};
        const int w = src->Width(), h = src->Height();
        auto onPacket = [&](const tv::EncodedPacket &p) {
            PtsEntry e;
            for (const auto &x : ring)
                if (x.pts == p.pts) e = x;
            qr_frame_header hdr{};
            hdr.display_id = displayId_;
            hdr.seq = seq++;
            hdr.capture_us = e.pts >= 0 ? e.captureUs : contentUs;
            hdr.codec = QR_CODEC_H264;
            hdr.flags = (p.key ? QR_FRAME_KEY : 0u) | (e.repeat ? QR_FRAME_REPEAT : 0u);
            hdr.width = (uint64_t)w;
            hdr.height = (uint64_t)h;
            // CBR encoders pad with filler NAL units: never worth sending (see qr_h264.h).
            au.assign(p.data, p.data + p.size);
            au.resize(qr_h264_strip_filler(au.data(), au.size()));
            bool sent = s_.SendFrame(hdr, au.data(), au.size());
            uint64_t t = NowUs();
            std::lock_guard lock(mu_);
            if (sent) {
                stats_.encoded++;
                stats_.bytes += au.size();
                if (p.key) stats_.keyframes++;
                if (e.repeat) stats_.repeats++;
                else if (e.pts >= 0) encodeMs_.push_back((double)(t - e.captureUs) / 1000.0);
                windowFrames_++;
                windowBytes_ += au.size();
            }
        };
        bool ok = frame.nv12 ? enc->encode(frame.nv12, pts, key, onPacket, &err, !dirty)
                             : enc->encodeNv12(frame.nv12Data, pts, key, onPacket, &err, !dirty);
        if (!ok) {
            setError(err);
            failed.push_back(impl);
            enc.reset();
            keyPending_ = true;
            continue;
        }
        lastSentUs = now;
        if (dirty) nextCaptureUs = nextCaptureUs + frameUs > now ? nextCaptureUs + frameUs : now + frameUs;
        if (!dirty && settle > 0) settle--;
        dirty = false;
        adapt(NowUs(), enc.get());
    }
    enc.reset();
    src.reset();
    if (pace) CloseHandle(pace);
    if (SUCCEEDED(ro)) RoUninitialize();
    done_ = true;
}

} // namespace qr
