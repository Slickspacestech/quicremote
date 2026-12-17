// One display's frames between arrival and decode. SPDX-License-Identifier: AGPL-3.0-or-later
//
// Frames come on their own QUIC streams, so a later one can arrive first; this puts them back in
// order and decides where decoding starts again. The rule is RustDesk's: never decode past a
// hole, always restart at a keyframe. Every frame the host sends arrives in the end (its streams
// are reliable and never reset), so a missing frame is waited for, not given up on:
//   - the expected frame is missing and a keyframe is queued after it: jump to the keyframe at
//     once (nothing before a keyframe matters once it is there);
//   - the oldest frame waiting has waited shedUs (a stalled link, a hole that won't fill, or a
//     viewer that decodes slower than frames come): ask for a keyframe and jump to the newest
//     one as soon as it is queued, decoding in order until then;
//   - at the start, the host's first frame is a keyframe: none is asked for unless frames have
//     waited shedUs without one;
//   - after a decode error or a picture the decoder says it concealed (Resync), decode nothing
//     until a keyframe, asking for one now unless an earlier request is still unanswered.
// A request is never lost (the host keeps it until its next frame, on a reliable stream), so a
// keyframe still owed is asked for again only after askEveryUs: asking sooner just stacks more
// keyframes behind a slow one.
// Build 29 and before gave up on a frame missing 500 ms and asked for a keyframe, throwing away
// frames that were still on their way; the keyframe got one frame's budget (blocky), and a big
// one could itself be late enough to start the next round.
//
// No locks: the receiver holds its queue mutex around every call. Pure (no QUIC, no decoder),
// for test_frame_queue.
#pragma once

#include <cstdint>
#include <map>
#include <utility>

namespace qr {

template <class Payload> class FrameQueue {
public:
    struct Tuning {
        uint64_t shedUs = 1000000;     // the oldest waiting frame this old: ask for a keyframe, jump to it
        uint64_t askEveryUs = 3000000; // a keyframe still owed this long after the request: ask again
        size_t maxFrames = 600;        // past this many queued, the oldest go (memory, a host gone silent)
    };
    struct Counters {
        uint64_t stale = 0;    // arrived after decoding had moved past them
        uint64_t skipped = 0;  // queued frames never decoded (before a keyframe jumped to, or cut)
        uint64_t jumps = 0;    // jumps to a keyframe over a hole or to catch up
        uint64_t sheds = 0;    // times the queue got too old and asked for a keyframe
        uint64_t restarts = 0; // an older host started the display over (seq back near 0)
    };
    enum class Step { Wait, Decode };
    struct Result {
        Step step = Step::Wait;
        bool askKeyframe = false; // send a keyframe request now
        uint64_t wakeUs = 0;      // look again at this time even if no frame comes (0: only on a frame)
    };

    explicit FrameQueue(Tuning t = {}) : t_(t) {}

    // A frame arrived. False: dropped as stale (decoding is already past it).
    bool Push(uint64_t seq, bool key, uint64_t arrivalUs, Payload p) {
        if (haveFloor_ && seq < floor_) {
            // A keyframe far behind: a host before build 30 started this display over with a new
            // sender, whose seq starts at 0. Later hosts continue the seq, so this never fires.
            if (!(key && seq + 64 < floor_)) {
                c_.stale++;
                return false;
            }
            q_.clear();
            expected_ = -1;
            haveFloor_ = shedding_ = false;
            c_.restarts++;
        }
        q_[seq] = Item{key, arrivalUs, std::move(p)};
        if (q_.size() > t_.maxFrames) {
            while (q_.size() > t_.maxFrames) {
                q_.erase(q_.begin());
                c_.skipped++;
            }
            if (expected_ >= 0 && (q_.empty() || q_.begin()->first > (uint64_t)expected_)) {
                expected_ = -1; // the expected frame went: start again at a keyframe
                owe_ = true;
            }
        }
        return true;
    }

    // What to do now. Step::Decode: seq and out are the next frame to decode.
    Result Next(uint64_t nowUs, uint64_t &seq, Payload &out) {
        Result r;
        if (expected_ < 0) {
            // Waiting for a keyframe: start at the first one queued; what is before it can't be
            // decoded. Frames after a keyframe still on its way are kept (a big keyframe can come
            // after the small frames sent behind it).
            auto it = q_.begin();
            while (it != q_.end() && !it->second.key) ++it;
            if (it != q_.end()) {
                for (auto j = q_.begin(); j != it;) {
                    j = q_.erase(j);
                    c_.skipped++;
                }
                expected_ = (int64_t)it->first;
                owe_ = shedding_ = false;
                keySinceAsk_ = true;
            } else if (haveFloor_) {
                owe_ = true; // a resync: ask now (the start's keyframe is the host's first frame)
            }
        }
        if (expected_ >= 0) {
            auto it = q_.find((uint64_t)expected_);
            if (it == q_.end() || shedding_) {
                // Over a hole, the first keyframe after it; catching up, the newest one.
                auto k = q_.end();
                for (auto j = q_.upper_bound((uint64_t)expected_); j != q_.end(); ++j)
                    if (j->second.key) {
                        k = j;
                        if (!shedding_) break;
                    }
                if (k != q_.end()) {
                    for (auto j = q_.begin(); j != k;) {
                        j = q_.erase(j);
                        c_.skipped++;
                    }
                    expected_ = (int64_t)k->first;
                    floor_ = k->first;
                    haveFloor_ = true;
                    owe_ = shedding_ = false;
                    keySinceAsk_ = true;
                    c_.jumps++;
                    it = k;
                }
            }
            if (it != q_.end() && it->first == (uint64_t)expected_) {
                seq = it->first;
                out = std::move(it->second.p);
                q_.erase(it);
                expected_++;
                floor_ = (uint64_t)expected_;
                haveFloor_ = true;
                r.step = Step::Decode;
            }
        }
        // Too far behind: ask for a keyframe to jump to (once per stretch; askEveryUs repeats it).
        uint64_t oldest = 0;
        bool any = false;
        for (const auto &[s, item] : q_) {
            (void)s;
            if (!any || item.arrivalUs < oldest) oldest = item.arrivalUs;
            any = true;
        }
        if (any && !shedding_ && !owe_ && nowUs >= oldest + t_.shedUs) {
            owe_ = true; // waiting at the start: the first keyframe hasn't come in a second
            if (expected_ >= 0) {
                shedding_ = true;
                c_.sheds++;
            }
        }
        if (owe_ && (!asked_ || nowUs >= lastAskUs_ + t_.askEveryUs)) {
            r.askKeyframe = true;
            asked_ = true;
            keySinceAsk_ = false;
            lastAskUs_ = nowUs;
        }
        if (owe_) r.wakeUs = lastAskUs_ + t_.askEveryUs;
        if (any && !shedding_ && !owe_) {
            const uint64_t shedAt = oldest + t_.shedUs;
            if (!r.wakeUs || shedAt < r.wakeUs) r.wakeUs = shedAt;
        }
        return r;
    }

    // The decoder failed, or said it concealed damage: decode nothing more until a keyframe,
    // asked for at the next Next unless the last request is still unanswered.
    void Resync() {
        expected_ = -1;
        shedding_ = false;
        owe_ = true;
        if (keySinceAsk_) asked_ = false;
    }

    bool WaitingForKeyframe() const { return expected_ < 0; }
    size_t Size() const { return q_.size(); }
    const Counters &Count() const { return c_; }

private:
    struct Item {
        bool key = false;
        uint64_t arrivalUs = 0;
        Payload p;
    };
    Tuning t_;
    std::map<uint64_t, Item> q_; // by seq
    int64_t expected_ = -1;      // the next seq to decode; -1: waiting for a keyframe
    uint64_t floor_ = 0;         // frames below this are stale (decoded, or jumped past)
    bool haveFloor_ = false;
    bool shedding_ = false; // asked for a keyframe to catch up: jump to the newest one when it comes
    bool owe_ = false;      // a keyframe is needed: ask until one is queued
    bool asked_ = false;
    bool keySinceAsk_ = true; // a keyframe was taken since the last request
    uint64_t lastAskUs_ = 0;
    Counters c_;
};

} // namespace qr
