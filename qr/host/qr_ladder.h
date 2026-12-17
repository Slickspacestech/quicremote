// The picture size the host sends at, from the bitrate the link carries. SPDX-License-Identifier: AGPL-3.0-or-later
//
// Below a few Mbit/s, H.264 at the display's full size runs out of bits and shows blocks and
// smears while things move; a smaller picture with enough bits per pixel, which the viewer
// scales back up, looks soft instead. With --ladder full (an experiment: the default keeps the
// size, as WebRTC does for screen content) the sender steps the size down when the bits per
// pixel fall under a target, and back up only once there has been room for the bigger size for
// a while: each step costs a new encoder and a keyframe, and while the picture is smaller even
// still text is soft.
//
// Frame rates are not decided here: the sender's thin-link logic still lowers them when the
// encoder's smallest pictures don't fit (qr_sender.cpp adapt). The bits per pixel are counted
// at 30 pictures a second, so a 60 Hz session on a link that only just carries its full size
// at 30 keeps the full size and gives up frames first.
//
// Pure (no Windows, no clocks of its own): the sender calls Update every rate-control step.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>

namespace qr {

enum class LadderMode {
    Full, // picture size and frame rate both give way on a thin link
    Fps,  // only the frame rate (builds up to 29)
    Off,  // neither: full size at the configured frame rate, whatever the link
};

inline bool ParseLadderMode(const std::string &s, LadderMode &out) {
    if (s == "full") out = LadderMode::Full;
    else if (s == "fps") out = LadderMode::Fps;
    else if (s == "off") out = LadderMode::Off;
    else return false;
    return true;
}

// A display's size at pct percent, as the capture makes it (even, at least 2).
inline int ScaledSize(int size, int pct) {
    const int v = (int)((int64_t)size * pct / 100) & ~1;
    return v < 2 ? 2 : v;
}

class ScaleLadder {
public:
    static constexpr int kSteps[] = {100, 75, 50}; // percent of the display's width and height
    static constexpr int kStepCount = 3;

    struct Tuning {
        double bppTarget = 0.04;        // bits per pixel per picture, at 30 pictures a second
        double upMargin = 1.3;          // a bigger size needs this much more than the target
        uint64_t averageUs = 1500000;   // the bitrate is followed as a moving average over about this long
        uint64_t belowForUs = 1000000;  // the average under the target this long before stepping down
        uint64_t aboveForUs = 10000000; // the average with room for the bigger size this long before stepping up
        uint64_t minGapUs = 5000000;    // at least this long between two size changes
        uint64_t graceUs = 5000000;     // no step down in the first this much busy time (rate control is still finding the link)
    };

    ScaleLadder() = default;
    // width/height: the display's own size. enabled false keeps it at 100%.
    ScaleLadder(int width, int height, bool enabled, const Tuning &t) : w_(width), h_(height), on_(enabled), t_(t) {}

    // Bits per pixel at scale pct for this bitrate, at 30 pictures a second.
    double Bpp(int pct, double bitrate) const {
        const double px = (double)ScaledSize(w_, pct) * (double)ScaledSize(h_, pct);
        return px > 0 ? bitrate / (px * 30.0) : 0;
    }

    // Every rate-control step, with the bitrate it settled on and whether the encoder used most
    // of it (busy). That rate saw-tooths (a cut on congestion, then a slow climb) and undershoots
    // while it first finds the link, so the decisions follow its moving average. And it only
    // climbs while pictures fill it: on a quiet screen it stays wherever the last cut left it,
    // which says nothing about the link, so quiet steps count for nothing (all the times below
    // are busy time). Returns the size to send at now, in percent.
    int Update(uint64_t nowUs, int bitrate, bool busy) {
        const uint64_t dt = started_ && nowUs > lastUs_ ? std::min<uint64_t>(nowUs - lastUs_, 500000) : 0;
        if (!started_) {
            started_ = true;
            avg_ = bitrate;
        }
        lastUs_ = nowUs;
        if (!on_ || w_ <= 0 || h_ <= 0 || !busy) return Pct();
        busyUs_ += dt;
        avg_ += (bitrate - avg_) * (1.0 - std::exp(-(double)dt / (double)std::max<uint64_t>(1, t_.averageUs)));
        const bool gapOk = !changed_ || nowUs - changedUs_ >= t_.minGapUs;
        // Down: the average under the target for a while.
        if (Bpp(Pct(), avg_) < t_.bppTarget && step_ + 1 < kStepCount) {
            belowUs_ += dt;
            aboveUs_ = 0;
            if (belowUs_ >= t_.belowForUs && busyUs_ >= t_.graceUs && gapOk) {
                int s = step_ + 1; // straight to the biggest size that fits, or the smallest
                while (s + 1 < kStepCount && Bpp(kSteps[s], avg_) < t_.bppTarget) s++;
                change(s, nowUs);
            }
            return Pct();
        }
        belowUs_ = 0;
        // Up: one step, after the bigger size has had room to spare for a while.
        if (step_ > 0 && Bpp(kSteps[step_ - 1], avg_) >= t_.bppTarget * t_.upMargin) {
            aboveUs_ += dt;
            if (aboveUs_ >= t_.aboveForUs && gapOk) change(step_ - 1, nowUs);
        } else {
            aboveUs_ = 0;
        }
        return Pct();
    }

    double Average() const { return avg_; }
    int Pct() const { return kSteps[step_]; }
    uint64_t Changes() const { return changes_; }

private:
    void change(int step, uint64_t nowUs) {
        step_ = step;
        changed_ = true;
        changedUs_ = nowUs;
        belowUs_ = aboveUs_ = 0;
        changes_++;
    }

    int w_ = 0, h_ = 0;
    bool on_ = false;
    Tuning t_;
    int step_ = 0;
    bool started_ = false, changed_ = false;
    uint64_t lastUs_ = 0, changedUs_ = 0, changes_ = 0;
    uint64_t busyUs_ = 0, belowUs_ = 0, aboveUs_ = 0; // busy time: in all, under the target, with room to go up
    double avg_ = 0; // the bitrate's moving average
};

} // namespace qr
