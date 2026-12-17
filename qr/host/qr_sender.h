// Capture -> encode -> QUIC, one display, for the QuicRemote host. SPDX-License-Identifier: AGPL-3.0-or-later
//
// One thread per subscribed display. It never queues stale pictures: when the link is behind
// (frames not acknowledged in time) it skips capturing and later sends the newest picture, and
// it lowers the bitrate. Encoded frames are never dropped, so the decoder never loses a
// reference; the viewer asks for a keyframe if it ever has to skip.
#pragma once
#include "qr_ladder.h"
#include "qr_quic.h"
#include "qr_source.h"

#include <algorithm>
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace qr {

struct SenderConfig {
    int fps = 60;
    int bitrate = 6000000; // starting bitrate, bits/s
    int minBitrate = 400000;
    int maxBitrate = 20000000;
    bool adapt = true; // follow the link (off = fixed bitrate, for measurements)
    // Encoder rate-control buffer, in frames. 1 keeps every frame near bitrate / fps, so a
    // burst of motion costs quality, not a frame that takes several intervals to arrive
    // (at 40 ms RTT the slowest 5% of frames dropped from 70 to 42 ms). 0 = upstream's half second.
    int vbvFrames = 1;
    bool logAdapt = false; // print each bitrate change and why, to stderr
    // IDXGIDevice::SetGPUThreadPriority for the capture device (-7..7; 0 = leave it). Positive
    // values need SeIncreaseBasePriorityPrivilege: the service has it, an elevated console can.
    int gpuThreadPriority = 0;
    bool showCursor = true; // draw the PC's pointer into the picture (SetShowCursor changes it)
    // After a change settles, resend the still picture up to this many times every 250 ms (each
    // one sharpens it), then every 2 s. -1 = every 250 ms for as long as nothing changes (upstream).
    int stillRefines = 30;
    // ...but stop once a resend comes out smaller than this many bytes: the encoder has nothing
    // left to sharpen. -1 = 1 byte per 1000 pixels (about 2 KB at 1080p), 0 = never stop early.
    int refineDoneBytes = -1;
    // A hardware encoder that keeps busy pictures well under their budget is asked for more, up
    // to RustDesk's hwcodec curve (2x below 2 Mbit/s). Closed loop: see VideoSender::boost_. Off:
    // on AMD's encoder busy pictures already fill their budget, and the loop chased easy ones.
    bool boostLowRates = false;
    // What gives way on a thin link (qr_ladder.h): the frame rate only (the default), picture
    // size and frame rate, or nothing. bppTarget: the bits per pixel (at 30 pictures a second)
    // under which the picture steps down in size (Full).
    LadderMode ladder = LadderMode::Fps;
    double bppTarget = 0.04;
    // Encode HEVC: the host prefers it (--codec hevc) and this viewer said it decodes it. Only on
    // a hardware HEVC encoder; without one, or once it has failed, the sender carries on in H.264.
    bool hevc = false;
    // Tests (--dump-y N DIR): the luma of every Nth new picture, as the encoder gets it, written
    // to DIR\<capture_us>.y for the viewer's --psnr on the same PC (qr_ycmp.h). 0 = off.
    int dumpYEvery = 0;
    std::string dumpYDir;
};

// One display's frame numbers on one connection, shared by every VideoSender it gets in turn.
// A replacement carries on from the last number instead of starting at 0 again, so the viewer
// never takes its frames for stale ones, and only the newest sender may take a number: one being
// retired sends nothing more, even before its thread has stopped.
class FrameLine {
public:
    void Claim(const void *sender) {
        std::lock_guard lock(mu_);
        owner_ = sender;
    }
    void Release(const void *sender) {
        std::lock_guard lock(mu_);
        if (owner_ == sender) owner_ = nullptr;
    }
    bool Take(const void *sender, uint64_t &seq) {
        std::lock_guard lock(mu_);
        if (owner_ != sender) return false;
        seq = next_++;
        return true;
    }

private:
    std::mutex mu_;
    uint64_t next_ = 0;
    const void *owner_ = nullptr;
};

struct SenderStats {
    std::string source, encoder, error;
    int width = 0, height = 0, bitrate = 0;
    int scalePct = 100;        // the pictures' size, in percent of the display's (qr_ladder.h)
    uint64_t scaleChanges = 0;
    int fpsCap = 0; // the frame rate rate control allows now (below SenderConfig::fps on a thin link)
    double boost = 1; // the encoder is asked for bitrate x boost (SenderConfig::boostLowRates)
    uint64_t encoded = 0, repeats = 0, keyframes = 0, bytes = 0;
    uint64_t skipped = 0; // pictures replaced by a newer one before they could be sent
    uint64_t delivered = 0, undelivered = 0;
    uint64_t keyAsks = 0;      // keyframes the viewer asked for
    uint64_t sendFailures = 0; // frames that could not be sent (each is followed by a keyframe)
    uint64_t noIdr = 0;        // frames the encoder called clean points that hold no IDR (not flagged as keyframes)
    uint64_t idrReopens = 0;   // encoders reopened because a keyframe asked for never came
    double qp = -1;            // last window's average QP of new pictures, where the encoder says (-1: it doesn't)
    // Over the last stats window (about 1 s):
    double encodeMsP50 = 0, encodeMsP95 = 0; // capture -> packet out of the encoder
    double ackMsP50 = 0, ackMsP95 = 0;       // SendFrame -> viewer acknowledged every byte
    double fps = 0, mbps = 0;
};

class VideoSender {
public:
    // scalePct: the size to capture at, in percent of the display's (100 = its own).
    using OpenSource = std::function<std::unique_ptr<FrameSource>(std::string &err, int scalePct)>;
    // s must be held (Session::Retain) for as long as this object lives; the destructor stops
    // the thread. Never destroy it from an msquic callback. line: the display's frame numbers
    // on this connection (nullptr: its own, from 0); the new sender claims it.
    VideoSender(Session &s, uint64_t displayId, OpenSource open, const SenderConfig &cfg, std::shared_ptr<FrameLine> line = nullptr);
    ~VideoSender();
    VideoSender(const VideoSender &) = delete;

    void RequestKeyframe() {
        keyPending_ = true;
        keyAsks_++;
    }
    // Retired (a newer sender has the display, or the viewer dropped it): nothing more goes
    // out, and the thread winds down; the destructor joins it.
    void Mute() {
        line_->Release(this);
        stop_ = true;
    }
    // The display moved or changed size: capture it again through open (a keyframe follows).
    void Reopen(OpenSource open);
    void SetShowCursor(bool show) { showCursor_ = show; }
    // From SessionHandler::OnFrameAcked.
    void OnAcked(uint64_t seq, uint64_t sentUs, size_t bytes, bool delivered);
    SenderStats Stats();
    bool Done() const { return done_; }

private:
    void run();
    void adapt(uint64_t nowUs, void *encoder);
    int64_t refineDoneBytes(int width, int height) const {
        if (cfg_.refineDoneBytes >= 0) return cfg_.refineDoneBytes;
        return std::max<int64_t>(512, (int64_t)width * height / 1000);
    }

    Session &s_;
    uint64_t displayId_;
    OpenSource open_;
    OpenSource reopen_; // under mu_: Reopen's, taken by the sender thread
    std::atomic<bool> reopenPending_{false};
    SenderConfig cfg_;
    std::atomic<bool> stop_{false}, done_{false}, keyPending_{true}, showCursor_{true};
    std::atomic<uint64_t> keyAsks_{0};
    std::shared_ptr<FrameLine> line_;
    std::thread thread_;

    std::mutex mu_;
    SenderStats stats_;
    std::vector<double> encodeMs_, ackMs_;
    double qpSum_ = 0;
    uint64_t qpCount_ = 0; // new pictures with a QP this window
    uint64_t windowStartUs_ = 0, windowFrames_ = 0, windowBytes_ = 0;
    // Rate control state, sender thread only (plus acked bytes under mu_).
    int bitrate_ = 0;
    uint64_t minAckUs_ = UINT64_MAX, ackedFrames_ = 0; // since the last adapt step
    int stalledWindows_ = 0;                            // adapt steps in a row with skips and ~no acks
    int cleanWindows_ = 0;                              // adapt steps in a row with acks and nothing wrong
    int cutFrom_ = 0;                                   // the bitrate before the current run of cuts
    uint64_t cutStartUs_ = 0;                           // when that run began
    bool cutNearStall_ = false;                         // a stall came in or just before it
    bool cutLossy_ = false;                             // a packet was lost during it
    uint64_t lastStallUs_ = 0;                          // the last adapt step that was a stall
    int restoredFrom_ = 0;                              // the clean rate before the last restore
    uint64_t restoredUs_ = 0, noRestoreUntilUs_ = 0;
    uint64_t lastAdaptUs_ = 0, lastDecreaseUs_ = 0, adaptBytes_ = 0, lostAtAdapt_ = 0, sentPktsAtAdapt_ = 0;
    uint64_t blocked_ = 0, blockedAtAdapt_ = 0; // capture-loop passes with a picture held back by the link
    // Thin links (sender thread only). The encoder has a smallest picture for a given screen and
    // motion and sends that whatever it is asked for, so below it the frame rate has to give.
    int fps_ = 0;                                  // pictures a second allowed now
    uint64_t fpsChangedUs_ = 0;
    // A just-opened encoder blocks the send pipe for a moment (picking it, the first keyframe),
    // which reads as a link too thin for the frame rate. No frame-rate cut until this time.
    uint64_t noFpsCutUntilUs_ = 0;
    double pictureBits_ = 0;                       // a busy picture's size lately: the frame-rate climb's yardstick
    uint64_t producedBytes_ = 0, producedFrames_ = 0; // encoder output since the last adapt step
    double goodBps_ = 0;                           // the most a clean window delivered lately
    uint64_t goodUs_ = 0;                          // when goodBps_ was set
    // RustDesk's hwcodec asks hardware encoders for up to twice the target at low rates, because
    // theirs undershoot there. Ours mostly overshoot (see adapt), so here it is measured: at 4
    // Mbit/s or less, busy pictures at 35-75% of their budget raise it 15% a step, up to that
    // curve; pictures over 95% of the budget lower it, any cut resets it. bitrate_ stays what
    // the link carries.
    double boost_ = 1;
    bool hwEncoder_ = false; // the open encoder is a hardware one
    // Picture size (sender thread only): what the ladder wants, what the source was opened at,
    // and the display's own size the ladder was made for.
    ScaleLadder ladder_;
    int scaleWanted_ = 100, scale_ = 100, ladderW_ = 0, ladderH_ = 0;
    void applyBitrate(void *encoder);
};

} // namespace qr
