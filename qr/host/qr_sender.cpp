// Capture -> encode -> QUIC. SPDX-License-Identifier: AGPL-3.0-or-later
#include "qr_sender.h"

#include "media/DesktopSync.h"
#include "media/Encoder.h"
#include "qr_h264.h"
#include "qr_video_encoder.h"
#include "qr_ycmp.h"

#include <windows.h>
#include <dxgi.h>
#include <roapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

namespace qr {

namespace {
// --dump-y: one picture's luma, as the encoder gets it, to dir\<captureUs>.y (written under
// another name and renamed, so the viewer never reads half a file). GPU pictures come back
// through a staging copy on the capture device; that stalls this thread, which is fine in a test.
class YDump {
public:
    void Write(ID3D11Device *dev, const SourceFrame &f, int w, int h, uint64_t captureUs, const std::string &dir) {
        if (w <= 0 || h <= 0 || dir.empty()) return;
        buf_.resize(QR_YDUMP_HEADER + (size_t)w * (size_t)h);
        qr_ydump_header(buf_.data(), w, h);
        uint8_t *out = buf_.data() + QR_YDUMP_HEADER;
        if (f.nv12Data) {
            memcpy(out, f.nv12Data, (size_t)w * (size_t)h);
        } else if (f.nv12 && dev) {
            D3D11_TEXTURE2D_DESC sd{};
            f.nv12->GetDesc(&sd);
            if (sd.Format != DXGI_FORMAT_NV12 || (int)sd.Width < w || (int)sd.Height < h) return;
            D3D11_TEXTURE2D_DESC have{};
            if (stage_) stage_->GetDesc(&have);
            if (!stage_ || dev != stageDev_ || have.Width != sd.Width || have.Height != sd.Height) {
                stage_.Reset();
                D3D11_TEXTURE2D_DESC td{};
                td.Width = sd.Width;
                td.Height = sd.Height;
                td.MipLevels = td.ArraySize = td.SampleDesc.Count = 1;
                td.Format = DXGI_FORMAT_NV12;
                td.Usage = D3D11_USAGE_STAGING;
                td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                if (FAILED(dev->CreateTexture2D(&td, nullptr, &stage_))) return;
                stageDev_ = dev;
            }
            Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx;
            dev->GetImmediateContext(&ctx);
            ctx->CopySubresourceRegion(stage_.Get(), 0, 0, 0, 0, f.nv12, 0, nullptr);
            D3D11_MAPPED_SUBRESOURCE m{};
            if (FAILED(ctx->Map(stage_.Get(), 0, D3D11_MAP_READ, 0, &m))) return;
            for (int y = 0; y < h; y++) memcpy(out + (size_t)y * (size_t)w, (const uint8_t *)m.pData + (size_t)y * m.RowPitch, (size_t)w);
            ctx->Unmap(stage_.Get(), 0);
        } else {
            return;
        }
        char name[64];
        snprintf(name, sizeof name, "\\%llu.y", (unsigned long long)captureUs);
        const std::string path = dir + name, tmp = path + ".part";
        FILE *fp = nullptr;
        if (fopen_s(&fp, tmp.c_str(), "wb") != 0 || !fp) return;
        const bool ok = fwrite(buf_.data(), 1, buf_.size(), fp) == buf_.size();
        fclose(fp);
        if (!ok || !MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) DeleteFileA(tmp.c_str());
    }

private:
    Microsoft::WRL::ComPtr<ID3D11Texture2D> stage_;
    ID3D11Device *stageDev_ = nullptr;
    std::vector<uint8_t> buf_;
};

double pct(std::vector<double> v, double p) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    size_t i = (size_t)(p * (double)(v.size() - 1) + 0.5);
    return v[std::min(i, v.size() - 1)];
}

// After a change, resend the still picture a few times (this also flushes a frame an async
// hardware encoder is still holding), then every 250 ms. Upstream's capture loop does the same,
// for ever; here the 250 ms resends stop after refineRemaining, or sooner once one comes out
// small (the encoder has nothing left to sharpen: see refineDoneBytes), then one every 2 s
// keeps an idle screen's stream alive.
uint64_t still_interval_us(int settleRemaining, int refineRemaining) {
    static const int kSettleMs[6] = {35, 50, 70, 95, 120, 150};
    if (settleRemaining > 0) return (uint64_t)kSettleMs[std::clamp(6 - settleRemaining, 0, 5)] * 1000;
    return refineRemaining != 0 ? 250000 : 2000000;
}

// hwcodec's calc_bitrate factor for H.264: 2 up to 2 Mbit/s, then 1 + 1 / (1 + Mbit/s over 2)
// (3 Mbit/s: 1.5, 6: 1.2, 12: 1.09).
double boost_cap(int bitrate) {
    const double mbps = bitrate / 1e6;
    return mbps <= 2.0 ? 2.0 : 1.0 + 1.0 / (1.0 + (mbps - 2.0));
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

// Frame rates rate control steps through on a thin link, highest first.
constexpr int kFpsSteps[] = {60, 30, 20, 15, 10};
constexpr int kMinFps = 10;

std::string AdapterName(ID3D11Device *dev) {
    Microsoft::WRL::ComPtr<IDXGIDevice> dxgi;
    Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
    DXGI_ADAPTER_DESC d{};
    if (!dev || FAILED(dev->QueryInterface(IID_PPV_ARGS(&dxgi))) || FAILED(dxgi->GetAdapter(&adapter)) || FAILED(adapter->GetDesc(&d)))
        return "an unknown GPU";
    char name[256];
    if (!WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, name, sizeof name, nullptr, nullptr)) return "an unknown GPU";
    return name;
}

struct PtsEntry {
    int64_t pts = -1;
    uint64_t captureUs = 0;
    bool repeat = false;
};
// A keyframe asked of an encoder that hasn't come out after this many frames: it won't.
constexpr int kIdrPatience = 3;
// What an encoder was opened for: the device a picture's texture lives on, or the CPU. A
// texture from another device (upstream's GDI fallback drops its own device mid-capture) or CPU
// bytes need the encoder reopened, not a failed encode counted against it.
const void *InputOf(const SourceFrame &f) {
    static const char cpu = 0;
    if (!f.nv12) return &cpu;
    Microsoft::WRL::ComPtr<ID3D11Device> d;
    f.nv12->GetDevice(&d);
    return d.Get();
}

} // namespace

VideoSender::VideoSender(Session &s, uint64_t displayId, OpenSource open, const SenderConfig &cfg, std::shared_ptr<FrameLine> line)
    : s_(s), displayId_(displayId), open_(std::move(open)), cfg_(cfg), showCursor_(cfg.showCursor),
      line_(line ? std::move(line) : std::make_shared<FrameLine>()) {
    line_->Claim(this);
    bitrate_ = std::clamp(cfg_.bitrate, cfg_.minBitrate, cfg_.maxBitrate);
    fps_ = std::max(1, cfg_.fps);
    stats_.bitrate = bitrate_;
    stats_.fpsCap = fps_;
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

void VideoSender::Reopen(OpenSource open) {
    {
        std::lock_guard lock(mu_);
        reopen_ = std::move(open);
    }
    reopenPending_ = true;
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
        stats_.qp = qpCount_ ? qpSum_ / (double)qpCount_ : -1;
        qpSum_ = 0;
        qpCount_ = 0;
        encodeMs_.clear();
        ackMs_.clear();
        windowFrames_ = windowBytes_ = 0;
        windowStartUs_ = now;
    }
    stats_.keyAsks = keyAsks_;
    return stats_;
}

// The encoder was opened for cfg_.fps, and its one-frame rate-control buffer holds bitrate / fps.
// Below that frame rate each picture may use the budget of the ones not sent, so the link still
// carries about bitrate_.
void VideoSender::applyBitrate(void *encoderPtr) {
    if (auto *encoder = static_cast<VideoEncoder *>(encoderPtr))
        encoder->setBitrate((int)std::min<double>((double)bitrate_ * boost_ * std::max(1, cfg_.fps) / std::max(1, fps_), 100000000.0));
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
// step for 5 s after a cut, 15% after that, 25% while well under what the link carried in the
// last 30 s (a busy Wi-Fi or someone else's download passing).
//
// The encoder has a smallest picture for a given screen and motion, and asked for less it sends
// that anyway: scrolling a page at 1440p it sent 1.7 Mbit/s at 30 pictures a second when asked
// for 0.4, so the lower target only blurred the picture. A cut that leaves the encoder's output
// well above the new rate lowers the frame rate instead (60, 30, 20, 15, 10), and at 10 the
// rate stops at what the encoder makes. The frame rate goes back up a step once the pictures
// being made would fit the budget at the higher rate.
void VideoSender::adapt(uint64_t now, void *encoderPtr) {
    if (!cfg_.adapt || now - lastAdaptUs_ < 250000) return;
    auto *encoder = static_cast<VideoEncoder *>(encoderPtr);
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
    // What the encoder made, sent or not: new pictures only (a still resend is tiny).
    const double producedBps = (double)producedBytes_ * 8 / secs;
    const double perFrameBits = producedFrames_ ? (double)producedBytes_ * 8 / (double)producedFrames_ : 0;
    const double producedFps = (double)producedFrames_ / secs;
    producedBytes_ = producedFrames_ = 0;
    // A quiet window makes tiny pictures, and climbing the frame rate on those cut it again a
    // window later. Climb against the busiest picture of the last few seconds instead.
    pictureBits_ = std::max(perFrameBits, pictureBits_ * 0.85);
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
    const Outbound pending = s_.Pending(displayId_);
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
    if (cleanWindows_ && (usedBps > goodBps_ || now - goodUs_ > 30000000)) {
        goodBps_ = usedBps;
        goodUs_ = now;
    }
    int next = bitrate_, nextFps = fps_;
    // Thin mode is for links of a few Mbit/s, where even the encoder's smallest picture is
    // too big. Above that a cut that leaves the encoder over target is a burst (a scroll
    // starting) that it meets by lowering quality. On a LAN, cutting to 30 there never came back.
    const int thinBps = std::max(cfg_.minBitrate * 4, cfg_.maxBitrate / 4);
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
            if (cfg_.ladder != LadderMode::Off && perFrameBits > 0 && producedBps > 1.25 * next && next < thinBps &&
                now >= noFpsCutUntilUs_) {
                nextFps = kMinFps;
                for (int step : kFpsSteps)
                    if (step <= fps_ && perFrameBits * step <= next) {
                        nextFps = step;
                        break;
                    }
                if (nextFps >= fps_) nextFps = fps_;
                if (nextFps <= kMinFps) next = std::max(next, std::min(bitrate_, (int)(0.8 * producedBps)));
            }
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
            double step = now - lastDecreaseUs_ > 5000000 ? 1.15 : 1.08;
            if (goodBps_ > 0 && now - goodUs_ < 30000000 && bitrate_ < 0.6 * goodBps_) step = 1.25;
            next = std::min(cfg_.maxBitrate, (int)(bitrate_ * step));
            why = "clean";
        }
        if (fps_ < cfg_.fps && cleanWindows_ >= 2 && now - fpsChangedUs_ > 1000000) {
            int up = cfg_.fps;
            for (int step : kFpsSteps)
                if (step > fps_ && step < up) up = step;
            if (next >= thinBps || pictureBits_ * up <= 0.8 * next) nextFps = up;
        }
    }
    // The low-rate boost (boost_): against the rate this window settles on. Only up to 4 Mbit/s,
    // where hwcodec's curve is 1.33x or more: above it, pictures under budget are easy ones (a
    // loopback test raised it on typing at 7-20 Mbit/s), not an encoder holding back.
    double nextBoost = boost_;
    if (!cfg_.boostLowRates || !hwEncoder_ || congested || next < bitrate_ || bitrate_ > 4000000) {
        nextBoost = 1;
    } else if (perFrameBits > 0 && producedFps >= 0.8 * fps_) {
        const double fill = perFrameBits * fps_ / std::max(1, bitrate_); // of each picture's budget this window
        if (fill > 0.95) nextBoost = boost_ / 1.25;
        else if (fill >= 0.35 && fill < 0.75) nextBoost = boost_ * 1.15;
    }
    nextBoost = std::clamp(nextBoost, 1.0, boost_cap(next));
    if (std::abs(nextBoost - boost_) < 0.02) nextBoost = boost_;
    if (cfg_.logAdapt && nextBoost != boost_)
        std::fprintf(stderr, "adapt boost x%.2f -> x%.2f (pictures %.0f kbit at %.0f a second, for %.2f Mbit/s)\n", boost_, nextBoost,
                     perFrameBits / 1e3, producedFps, next / 1e6);
    if (cfg_.logAdapt && why && next != bitrate_)
        std::fprintf(stderr, "adapt %.2f -> %.2f Mbit/s (%s; used %.2f, queue %.1f ms, rtt %.1f ms, lost %llu/%llu, blocked %llu)\n",
                     bitrate_ / 1e6, next / 1e6, why, usedBps / 1e6, queueUs / 1000.0, rtt / 1000.0, (unsigned long long)lostDelta,
                     (unsigned long long)sentDelta, (unsigned long long)blocked);
    if (cfg_.logAdapt && nextFps != fps_)
        std::fprintf(stderr, "adapt %d -> %d pictures/s (encoder made %.2f Mbit/s, %.0f kbit a picture, for %.2f)\n", fps_, nextFps,
                     producedBps / 1e6, perFrameBits / 1e3, next / 1e6);
    // The picture's size follows the bitrate settled on (qr_ladder.h); the sender thread reopens
    // the capture at the new size after this step.
    if (cfg_.ladder == LadderMode::Full) {
        // Busy: the encoder made most of its budget (its pictures are what the link carries).
        const int want = ladder_.Update(now, next, producedBps >= 0.6 * bitrate_);
        if (want != scaleWanted_) {
            std::fprintf(stderr, "adapt picture size %d%% -> %d%% (%.2f Mbit/s lately: %.3f bits per pixel at %d%%, target %.3f)\n", scale_,
                         want, ladder_.Average() / 1e6, ladder_.Bpp(scale_, ladder_.Average()), scale_, cfg_.bppTarget);
            scaleWanted_ = want;
        }
    }
    if (next != bitrate_ || nextFps != fps_ || nextBoost != boost_) {
        if (nextFps != fps_) fpsChangedUs_ = now;
        bitrate_ = next;
        fps_ = nextFps;
        boost_ = nextBoost;
        applyBitrate(encoder);
        std::lock_guard lock(mu_);
        stats_.bitrate = bitrate_;
        stats_.fpsCap = fps_;
        stats_.boost = boost_;
    }
}

void VideoSender::run() {
    HRESULT ro = RoInitialize(RO_INIT_MULTITHREADED);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    HANDLE pace = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    std::unique_ptr<FrameSource> src;
    std::unique_ptr<VideoEncoder> enc; // Media Foundation's or FFmpeg's (qr_video_encoder.h)
    const void *encInput = nullptr; // InputOf the pictures enc was opened for
    std::string impl;
    std::vector<std::string> failed;
    // HEVC while this viewer decodes it and a hardware HEVC encoder opens; H.264 for the rest of
    // this sender once none does (a replacement sender tries again). wire: what enc produces.
    bool hevcOff = !cfg_.hevc;
    int wire = QR_CODEC_H264;
    int encodeFailures = 0;      // of the open encoder, in a row
    bool firstSent = false;      // the first picture's delay is logged once
    uint64_t softwareSinceUs = 0; // when failures left this session on the software encoder
    PtsEntry ring[64];
    size_t ringWrite = 0;
    int64_t lastPts = 0;
    std::vector<uint8_t> au; // the access unit as sent, without filler
    uint64_t lastSentUs = 0, contentUs = 0, nextCaptureUs = 0;
    // A keyframe asked of the encoder must come out as an IDR (the viewer restarts only at one):
    // the pts it was asked at, frames out since without one, and the reopen that follows.
    int64_t idrOwedPts = -1;
    int idrMisses = 0, idrReopensInRow = 0;
    bool idrMissed = false;
    uint64_t idrReopenUs = 0;
    int settle = 0, refine = 0, errors = 0;
    // The size of the last still resend out of the encoder (without filler), -1 = none since the
    // picture changed: a 250 ms resend this small means the picture has stopped sharpening.
    int64_t lastRepeatBytes = -1;
    bool valid = false, dirty = false;
    SourceFrame frame;
    YDump ydump;
    uint64_t dumpCount = 0; // new pictures seen by --dump-y
    std::string cursorShape; // as last sent to the viewer
    int cursorVisible = -1;
    auto setError = [&](const std::string &e) {
        std::lock_guard lock(mu_);
        stats_.error = e;
    };

    HDESK desk = nullptr; // the input desktop this thread is on, once it has moved
    const char *shownSource = nullptr; // what Stats says the capture is (upstream can change it mid-source)
    DWORD lastDeskError = 0;
    while (!stop_ && !s_.closed()) {
        std::string err;
        if (reopenPending_.exchange(false)) {
            std::lock_guard lock(mu_);
            if (reopen_) open_ = std::move(reopen_);
            src.reset();
            errors = 0;
        }
        if (scaleWanted_ != scale_) { // the ladder moved: capture again at the new size (a new encoder, a keyframe)
            const double px = (double)scale_ * scale_;
            scale_ = scaleWanted_;
            pictureBits_ *= (double)scale_ * scale_ / px; // the frame-rate climb's yardstick, at the new size
            src.reset();
            errors = 0;
        }
        if (!src) {
            // Capture where the screen's input is: the sign-in screen and UAC prompts are the
            // Winlogon desktop, and a source on the wrong desktop sees nothing (DXGI) or a stale
            // picture. Moving needs SYSTEM; a host running as the user just stays put. The
            // source says Recreate when the input desktop changes, which brings us back here.
            const tv::DesktopSyncState ds = tv::syncThreadInputDesktopDetailed(&desk);
            if (ds.changed) {
                const std::wstring name = tv::desktopObjectName(GetThreadDesktop(GetCurrentThreadId()));
                std::printf("capture: now on the %ls desktop\n", name.empty() ? L"?" : name.c_str());
                std::fflush(stdout);
            } else if (ds.mismatch && ds.lastError != lastDeskError) { // e.g. ERROR_BUSY: this thread owns a window
                std::printf("capture: cannot move to the input desktop (error %lu)\n", ds.lastError);
                std::fflush(stdout);
            }
            lastDeskError = ds.mismatch ? ds.lastError : 0;
            src = open_(err, scale_);
            if (!src) {
                setError(err.empty() ? "cannot open the display" : err);
                if (++errors > 15) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
                continue;
            }
            if (cfg_.gpuThreadPriority) {
                Microsoft::WRL::ComPtr<IDXGIDevice> dxgi;
                HRESULT hr = src->Device() ? src->Device()->QueryInterface(IID_PPV_ARGS(&dxgi)) : E_NOINTERFACE;
                if (SUCCEEDED(hr)) hr = dxgi->SetGPUThreadPriority(cfg_.gpuThreadPriority);
                std::fprintf(stderr, "GPU thread priority %d: %s (0x%08lx)\n", cfg_.gpuThreadPriority, SUCCEEDED(hr) ? "set" : "refused",
                             (unsigned long)hr);
            }
            enc.reset();
            failed.clear();
            valid = dirty = false;
            keyPending_ = true;
            idrOwedPts = -1;
            // A ladder for this display's size: made once, kept across its own size changes.
            if (src->NativeWidth() != ladderW_ || src->NativeHeight() != ladderH_) {
                ladderW_ = src->NativeWidth();
                ladderH_ = src->NativeHeight();
                ScaleLadder::Tuning t;
                t.bppTarget = cfg_.bppTarget;
                ladder_ = ScaleLadder(ladderW_, ladderH_, cfg_.ladder == LadderMode::Full, t);
                scaleWanted_ = ladder_.Pct();
            }
            std::lock_guard lock(mu_);
            stats_.source = shownSource = src->Name();
            stats_.width = src->Width();
            stats_.height = src->Height();
            stats_.scalePct = scale_;
            stats_.scaleChanges = ladder_.Changes();
        }

        uint64_t now = NowUs();
        const uint64_t frameUs = 1000000u / (uint64_t)std::max(1, fps_);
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
                uint64_t due = lastSentUs + still_interval_us(settle, refine);
                waitMs = due <= now ? 0 : (unsigned)std::clamp<uint64_t>((due - now) / 1000, 1, std::max<uint64_t>(1, frameUs / 1000));
            }
        }
        SourceFrame f;
        src->SetShowCursor(showCursor_);
        src->SetTarget(enc ? enc->inputTarget() : nullptr); // the encoder's next input texture, if it takes one
        SourceResult r = src->Next(waitMs, f, err);
        // The pointer's shape, for the viewer's own pointer (a text beam over text, a hand on a link).
        const char *shape = src->CursorHere() ? src->CursorShape() : nullptr;
        if (shape) {
            const int visible = src->CursorVisible() ? 1 : 0;
            if (cursorShape != shape || cursorVisible != visible) {
                cursorShape = shape;
                cursorVisible = visible;
                qr_msg m{};
                m.type = QR_MSG_CURSOR;
                m.u.cursor.shape = {(const uint8_t *)cursorShape.data(), cursorShape.size()};
                m.u.cursor.visible = (uint64_t)visible;
                s_.SendControl(m);
            }
        }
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
            if (const char *nm = src->Name(); nm != shownSource) { // e.g. DXGI that fell back to GDI
                std::lock_guard lock(mu_);
                stats_.source = shownSource = nm;
            }
            if (dirty) { // the last picture never went out
                std::lock_guard lock(mu_);
                stats_.skipped++;
            }
            frame = f;
            contentUs = f.captureUs;
            valid = dirty = true;
            settle = 6;
            refine = cfg_.stillRefines;
            lastRepeatBytes = -1;
            errors = 0;
        } else if (f.nv12 || f.nv12Data) {
            frame = f; // same picture (the source may hand back a new texture pointer)
        }
        if (!valid) continue;
        now = NowUs();
        bool key = keyPending_;
        bool still = !dirty && now - lastSentUs >= still_interval_us(settle, refine);
        if (!dirty && !key && !still) continue;

        // Backpressure: don't add to a queue that is already late; send the newest picture once
        // it drains. Full = more frames in flight than a round trip's worth plus a few. Stalled =
        // the oldest unacknowledged frame has waited two round trips and more: a lost packet is
        // repaired well within that, so it means the link itself has stopped.
        Outbound out = s_.Pending(displayId_);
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

        const void *input = InputOf(frame);
        if (enc && input != encInput) {
            std::fprintf(stderr, "encoder %s: the pictures now come %s; reopening\n", impl.c_str(),
                         frame.nv12 ? "from another GPU device" : "as CPU bytes");
            enc.reset();
        }
        // A minute on the software encoder after hardware failures: try the hardware again.
        if (enc && softwareSinceUs && now - softwareSinceUs > 60000000) {
            failed.erase(std::remove_if(failed.begin(), failed.end(), [](const std::string &f) { return f.find("software") == std::string::npos; }),
                         failed.end());
            softwareSinceUs = 0;
            enc.reset();
        }
        if (!enc) {
            // The viewer asks for a keyframe whenever it loses its place, so periodic ones only
            // cost bandwidth: each is a burst several frames long that holds up the frames
            // behind it. One every two minutes stays as a backstop.
            tv::setH264GopFrames(cfg_.fps * 120);
            tv::setVbvFrames(cfg_.vbvFrames);
            SetEncoderRateBuffer(cfg_.fps * 120, cfg_.vbvFrames);
            const int encBitrate = (int)std::min<int64_t>((int64_t)bitrate_ * std::max(1, cfg_.fps) / std::max(1, fps_), 100000000);
            const uint64_t pickStartUs = NowUs();
            const tv::H264Profile profile = tv::encoderTuning().h264Profile;
            auto pick = [&](tv::VideoCodec codec) {
                return frame.nv12 ? SelectEncoder(frame.nv12, src->Vendor(), codec, cfg_.fps, encBitrate, impl, failed, &err, profile)
                                  : SelectSoftwareEncoder(src->Width(), src->Height(), codec, cfg_.fps, encBitrate, impl, failed,
                                                              &err, profile);
            };
            if (!hevcOff) {
                enc = pick(tv::VideoCodec::H265);
                if (!enc) {
                    std::fprintf(stderr, "no HEVC encoder (%s); H.264 instead\n", err.empty() ? "none opened" : err.c_str());
                    hevcOff = true;
                    err.clear();
                }
            }
            wire = enc ? QR_CODEC_HEVC : QR_CODEC_H264;
            if (!enc) enc = pick(tv::VideoCodec::H264);
            if (!enc) {
                setError(err.empty() ? "no H.264 encoder" : err);
                if (++errors > 15) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                continue;
            }
            key = true;
            encInput = input;
            noFpsCutUntilUs_ = NowUs() + 3000000;
            const bool software = impl.find("software") != std::string::npos;
            if (software && !softwareSinceUs && !failed.empty()) softwareSinceUs = NowUs();
            hwEncoder_ = !software;
            boost_ = 1; // opened at encBitrate
            std::fprintf(stderr, "encoder %s (%s %s); the screen is captured on %s (picked in %llu ms)\n", impl.c_str(),
                         wire == QR_CODEC_HEVC ? "HEVC" : "H.264", enc->profileName(), AdapterName(src->Device()).c_str(),
                         (unsigned long long)((NowUs() - pickStartUs) / 1000));
            std::lock_guard lock(mu_);
            stats_.encoder = impl;
            stats_.boost = 1;
            stats_.error.clear();
        }
        keyPending_ = false;
        if (dirty && cfg_.dumpYEvery > 0 && dumpCount++ % (uint64_t)cfg_.dumpYEvery == 0)
            ydump.Write(src->Device(), frame, src->Width(), src->Height(), contentUs, cfg_.dumpYDir);

        // pts: 90 kHz, strictly increasing (the encoder maps it through); the ring maps it back
        // to the picture's capture time.
        int64_t pts = std::max(lastPts + 1, (int64_t)(now * 9 / 100));
        lastPts = pts;
        ring[ringWrite++ & 63u] = {pts, contentUs, !dirty};
        if (key && idrOwedPts < 0) {
            idrOwedPts = pts;
            idrMisses = 0;
        }
        const int w = src->Width(), h = src->Height();
        auto onPacket = [&](const tv::EncodedPacket &p) {
            PtsEntry e;
            for (const auto &x : ring)
                if (x.pts == p.pts) e = x;
            // CBR encoders pad with filler NAL units: never worth sending (see qr_h264.h).
            au.assign(p.data, p.data + p.size);
            au.resize(qr_video_strip_filler(wire, au.data(), au.size()));
            // A keyframe is a frame the viewer can start at (an IDR; in HEVC any IRAP picture),
            // whatever the encoder calls it.
            const bool idr = qr_video_is_key(wire, au.data(), au.size()) != 0;
            if (idr) {
                idrOwedPts = -1;
                idrReopensInRow = 0;
            } else if (idrOwedPts >= 0 && p.pts >= idrOwedPts && ++idrMisses >= kIdrPatience) {
                idrMissed = true;
            }
            uint64_t seq;
            if (!line_->Take(this, seq)) { // a newer sender has the display: this one is done
                stop_ = true;
                return;
            }
            qr_frame_header hdr{};
            hdr.display_id = displayId_;
            hdr.seq = seq;
            hdr.capture_us = e.pts >= 0 ? e.captureUs : contentUs;
            hdr.codec = (uint64_t)wire;
            hdr.flags = (idr ? QR_FRAME_KEY : 0u) | (e.repeat ? QR_FRAME_REPEAT : 0u);
            hdr.width = (uint64_t)w;
            hdr.height = (uint64_t)h;
            bool sent = s_.SendFrame(hdr, au.data(), au.size());
            // A frame that didn't go is a hole in the numbers: the viewer skips to the next
            // keyframe after it, so make the next frame one.
            if (!sent) keyPending_ = true;
            uint64_t t = NowUs();
            std::lock_guard lock(mu_);
            if (p.key && !idr) stats_.noIdr++;
            if (!sent) stats_.sendFailures++;
            if (sent && !e.repeat && p.qp >= 0) {
                qpSum_ += p.qp;
                qpCount_++;
            }
            if (sent && e.repeat) lastRepeatBytes = (int64_t)au.size();
            if (sent) {
                stats_.encoded++;
                stats_.bytes += au.size();
                if (idr) stats_.keyframes++;
                if (e.repeat) stats_.repeats++;
                else if (e.pts >= 0) encodeMs_.push_back((double)(t - e.captureUs) / 1000.0);
                if (!e.repeat) {
                    producedBytes_ += au.size();
                    producedFrames_++;
                }
                windowFrames_++;
                windowBytes_ += au.size();
            }
        };
        bool ok = frame.nv12 ? enc->encode(frame.nv12, pts, key, onPacket, &err, !dirty)
                             : enc->encodeNv12(frame.nv12Data, pts, key, onPacket, &err, !dirty);
        if (!ok) {
            // A hardware encoder that fails once under load (a busy GPU, a driver hiccup) usually
            // works again when reopened, which costs a keyframe. Ruling it out at the first
            // failure left a 1440p session on the software encoder at 10 pictures a second.
            std::fprintf(stderr, "encoder %s failed: %s\n", impl.c_str(), err.c_str());
            setError(err);
            if (impl.find("software") != std::string::npos || ++encodeFailures >= 3) {
                failed.push_back(impl);
                encodeFailures = 0;
            }
            enc.reset();
            keyPending_ = true;
            continue;
        }
        encodeFailures = 0;
        if (idrMissed) {
            // RustDesk never forces a keyframe: it opens a new encoder, whose first frame is one.
            // Do the same when a keyframe asked for didn't come; after three such reopens with
            // no IDR in between, this encoder is ruled out.
            idrMissed = false;
            idrOwedPts = -1;
            if (now - idrReopenUs > 2000000) {
                idrReopenUs = now;
                std::fprintf(stderr, "encoder %s: no IDR %d frames after a keyframe was asked for; reopening\n", impl.c_str(), kIdrPatience);
                if (++idrReopensInRow >= 3) {
                    failed.push_back(impl);
                    idrReopensInRow = 0;
                }
                {
                    std::lock_guard lock(mu_);
                    stats_.idrReopens++;
                }
                enc.reset();
                keyPending_ = true;
                continue;
            }
        }
        if (!firstSent) {
            firstSent = true;
            std::fprintf(stderr, "first picture sent %llu ms after it was captured\n", (unsigned long long)((NowUs() - contentUs) / 1000));
        }
        lastSentUs = now;
        if (dirty) nextCaptureUs = nextCaptureUs + frameUs > now ? nextCaptureUs + frameUs : now + frameUs;
        if (!dirty && settle > 0) settle--;
        else if (!dirty && refine > 0) {
            refine--;
            // An async encoder hands a resend back a frame or so later, so this is the size of
            // the latest one out, which is near enough.
            const int64_t doneBytes = refineDoneBytes(w, h);
            if (refine > 0 && doneBytes > 0 && lastRepeatBytes >= 0 && lastRepeatBytes < doneBytes) refine = 0;
        }
        dirty = false;
        adapt(NowUs(), enc.get());
    }
    enc.reset();
    src.reset();
    if (desk) CloseDesktop(desk);
    if (pace) CloseHandle(pace);
    if (SUCCEEDED(ro)) RoUninitialize();
    done_ = true;
}

} // namespace qr
