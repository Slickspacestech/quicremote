// Capture -> encode -> QUIC. SPDX-License-Identifier: AGPL-3.0-or-later
#include "qr_sender.h"

#include "media/Encoder.h"
#include "qr_h264.h"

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

// Every 250 ms. Congestion is a standing queue (even the quickest frame waits well beyond the
// path's minimum round trip), a send pipe so full that a capture was skipped, or heavy loss. Random loss
// alone is not: QUIC repairs it, and backing off for it starves a lossy Wi-Fi link for
// nothing. On congestion, drop to 85% of what the link delivered (at most -30% a step), then
// hold for a few round trips while the queue drains instead of cutting again for the same
// queue. Grow while the encoder uses most of its budget: 8% a step for 5 s after a cut, 15%
// after that, so a link that recovers is used again within seconds.
void VideoSender::adapt(uint64_t now, void *encoderPtr) {
    if (!cfg_.adapt || now - lastAdaptUs_ < 250000) return;
    auto *encoder = static_cast<tv::Encoder *>(encoderPtr);
    double secs = lastAdaptUs_ ? (double)(now - lastAdaptUs_) / 1e6 : 0.25;
    lastAdaptUs_ = now;
    LinkStats ls;
    bool haveStats = s_.Stats(ls);
    uint64_t skipped, acked, minAck, ackedFrames;
    double usedBps;
    {
        std::lock_guard lock(mu_);
        skipped = stats_.skipped - skippedAtAdapt_;
        skippedAtAdapt_ = stats_.skipped;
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
    const bool holding = lastDecreaseUs_ && now - lastDecreaseUs_ < std::max<uint64_t>(400000, 3 * rtt);
    int next = bitrate_;
    const char *why = nullptr;
    if ((skipped || queueing || heavyLoss) && !holding) {
        double target = bitrate_ * 0.85;
        if (usedBps > 0) target = std::min(target, usedBps * 0.85);
        next = std::max(cfg_.minBitrate, (int)std::max(target, bitrate_ * 0.7));
        lastDecreaseUs_ = now;
        why = skipped ? "skipped captures" : queueing ? "queueing" : "heavy loss";
    } else if (!skipped && !queueing && !heavyLoss && now - lastDecreaseUs_ > 1500000 && usedBps > 0.6 * bitrate_) {
        const double step = now - lastDecreaseUs_ > 5000000 ? 1.15 : 1.08;
        next = std::min(cfg_.maxBitrate, (int)(bitrate_ * step));
        why = "clean";
    }
    if (cfg_.logAdapt && why && next != bitrate_)
        std::fprintf(stderr, "adapt %.2f -> %.2f Mbit/s (%s; used %.2f, queue %.1f ms, rtt %.1f ms, lost %llu/%llu, skipped %llu)\n",
                     bitrate_ / 1e6, next / 1e6, why, usedBps / 1e6, queueUs / 1000.0, rtt / 1000.0, (unsigned long long)lostDelta,
                     (unsigned long long)sentDelta, (unsigned long long)skipped);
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
    std::unique_ptr<FrameSource> src;
    std::unique_ptr<tv::Encoder> enc;
    std::string impl;
    std::vector<std::string> failed;
    PtsEntry ring[64];
    size_t ringWrite = 0;
    int64_t lastPts = 0;
    std::vector<uint8_t> au; // the access unit as sent, without filler
    uint64_t seq = 0, lastSentUs = 0, contentUs = 0;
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

        // How long to wait for a new picture: not at all when one is owed, else until the next
        // still resend is due (at most one frame interval, so a skip clears quickly).
        uint64_t now = NowUs();
        const uint64_t frameUs = 1000000u / (uint64_t)std::max(1, cfg_.fps);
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
            if (dirty) {
                std::lock_guard lock(mu_);
                stats_.skipped++;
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
        if (!dirty && settle > 0) settle--;
        dirty = false;
        adapt(NowUs(), enc.get());
    }
    enc.reset();
    src.reset();
    if (SUCCEEDED(ro)) RoUninitialize();
    done_ = true;
}

} // namespace qr
