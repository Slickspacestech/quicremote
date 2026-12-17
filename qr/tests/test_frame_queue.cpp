// The viewer's frame queue: order, holes, keyframe jumps, catching up. SPDX-License-Identifier: AGPL-3.0-or-later
#include "qr_frame_queue.h"

#include <cstdio>
#include <vector>

using qr::FrameQueue;
using Q = FrameQueue<int>;

static int failures = 0;
#define CHECK(c)                                                                \
    do {                                                                        \
        if (!(c)) {                                                             \
            std::fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #c); \
            failures++;                                                         \
        }                                                                       \
    } while (0)

constexpr uint64_t ms = 1000;

// Everything decodable at `now`, in order; asks counts keyframe requests.
static std::vector<uint64_t> drain(Q &q, uint64_t now, int *asks = nullptr, uint64_t *wake = nullptr) {
    std::vector<uint64_t> got;
    for (;;) {
        uint64_t seq = 0;
        int p = 0;
        Q::Result r = q.Next(now, seq, p);
        if (r.askKeyframe && asks) (*asks)++;
        if (wake) *wake = r.wakeUs;
        if (r.step != Q::Step::Decode) break;
        CHECK(p == (int)seq); // the payload is the frame's own
        got.push_back(seq);
    }
    return got;
}

static void push(Q &q, uint64_t seq, bool key, uint64_t at) { q.Push(seq, key, at, (int)seq); }

static bool same(const std::vector<uint64_t> &a, std::initializer_list<uint64_t> b) {
    return a == std::vector<uint64_t>(b);
}

int main() {
    { // In order, and out of order put back in order.
        Q q;
        push(q, 0, true, 0);
        push(q, 2, false, 1 * ms);
        CHECK(same(drain(q, 2 * ms), {0}));
        push(q, 1, false, 3 * ms);
        CHECK(same(drain(q, 4 * ms), {1, 2}));
        CHECK(q.Count().jumps == 0 && q.Count().skipped == 0);
    }
    { // A slow frame is waited for, not skipped: frames behind it stay queued.
        Q q;
        int asks = 0;
        push(q, 0, true, 0);
        CHECK(same(drain(q, 0, &asks), {0}));
        push(q, 2, false, 20 * ms);
        push(q, 3, false, 40 * ms);
        uint64_t wake = 0;
        CHECK(drain(q, 900 * ms, &asks, &wake).empty());
        CHECK(asks == 0);
        CHECK(wake == 20 * ms + 1000 * ms); // looks again when the oldest has waited a second
        push(q, 1, false, 950 * ms);
        CHECK(same(drain(q, 950 * ms, &asks), {1, 2, 3}));
        CHECK(asks == 0 && q.Count().skipped == 0);
    }
    { // A hole with a keyframe after it: jump at once; the late frames are stale.
        Q q;
        push(q, 0, true, 0);
        push(q, 1, false, 10 * ms);
        CHECK(same(drain(q, 10 * ms), {0, 1}));
        push(q, 3, false, 30 * ms);
        push(q, 4, true, 40 * ms);
        push(q, 5, false, 50 * ms);
        CHECK(same(drain(q, 50 * ms), {4, 5}));
        CHECK(q.Count().jumps == 1 && q.Count().skipped == 1);
        CHECK(!q.Push(2, false, 60 * ms, 2));
        CHECK(!q.Push(3, false, 60 * ms, 3));
        CHECK(q.Count().stale == 2);
    }
    { // A hole that doesn't fill: after a second, one request; the keyframe it brings is jumped to.
        Q q;
        int asks = 0;
        push(q, 0, true, 0);
        drain(q, 0, &asks);
        push(q, 2, false, 100 * ms);
        CHECK(drain(q, 1099 * ms, &asks).empty() && asks == 0);
        CHECK(drain(q, 1100 * ms, &asks).empty() && asks == 1);
        CHECK(q.Count().sheds == 1);
        CHECK(drain(q, 2000 * ms, &asks).empty() && asks == 1); // not again while it is on its way
        push(q, 7, false, 2100 * ms);
        push(q, 9, true, 2200 * ms);
        push(q, 10, false, 2210 * ms);
        CHECK(same(drain(q, 2210 * ms, &asks), {9, 10}));
        CHECK(asks == 1 && q.Count().jumps == 1);
    }
    { // Still owed after askEveryUs (3 s): asked again.
        Q q;
        int asks = 0;
        push(q, 0, true, 0);
        drain(q, 0, &asks);
        push(q, 2, false, 0);
        drain(q, 1000 * ms, &asks);
        CHECK(asks == 1);
        uint64_t wake = 0;
        drain(q, 3999 * ms, &asks, &wake);
        CHECK(asks == 1 && wake == 4000 * ms);
        drain(q, 4000 * ms, &asks);
        CHECK(asks == 2);
    }
    { // A slow viewer: frames decodable but a second old. Keep decoding in order, ask once, and
      // jump to the newest keyframe as soon as one is queued.
        Q q;
        int asks = 0;
        push(q, 0, true, 0);
        for (uint64_t s = 1; s <= 80; s++) push(q, s, false, s * 16 * ms);
        uint64_t seq = 0;
        int p = 0;
        CHECK(q.Next(1000 * ms, seq, p).step == Q::Step::Decode && seq == 0);
        Q::Result r = q.Next(1100 * ms, seq, p); // frame 1 arrived at 16 ms: over a second ago
        CHECK(r.step == Q::Step::Decode && seq == 1 && r.askKeyframe);
        r = q.Next(1110 * ms, seq, p);
        CHECK(r.step == Q::Step::Decode && seq == 2 && !r.askKeyframe);
        push(q, 81, false, 1300 * ms);
        push(q, 82, true, 1316 * ms);
        push(q, 83, false, 1332 * ms);
        CHECK(same(drain(q, 1340 * ms, &asks), {82, 83}));
        CHECK(q.Count().jumps == 1 && q.Count().skipped == 79); // 3..81
    }
    { // The start: the host's first frame is a keyframe, often overtaken by the small frames
      // behind it. Nothing is asked for and nothing dropped while it is on its way.
        Q q;
        int asks = 0;
        push(q, 1, false, 0);
        push(q, 2, false, 5 * ms);
        CHECK(drain(q, 10 * ms, &asks).empty() && asks == 0);
        CHECK(q.WaitingForKeyframe() && q.Size() == 2);
        push(q, 0, true, 40 * ms);
        CHECK(same(drain(q, 40 * ms, &asks), {0, 1, 2}));
        CHECK(asks == 0 && q.Count().skipped == 0);
    }
    { // The start, joined late (no keyframe in a second): ask, then start at the one that comes.
        Q q;
        int asks = 0;
        push(q, 5, false, 0);
        push(q, 6, false, 0);
        CHECK(drain(q, 999 * ms, &asks).empty() && asks == 0);
        CHECK(drain(q, 1000 * ms, &asks).empty() && asks == 1);
        push(q, 7, false, 1010 * ms);
        CHECK(drain(q, 1010 * ms, &asks).empty() && asks == 1);
        push(q, 8, true, 1020 * ms);
        push(q, 9, false, 1030 * ms);
        CHECK(same(drain(q, 1030 * ms, &asks), {8, 9}));
        CHECK(q.Count().skipped == 3);
    }
    { // Resync (a decode error, a concealed picture): nothing until a keyframe, asked for now.
        Q q;
        int asks = 0;
        push(q, 0, true, 0);
        push(q, 1, false, 0);
        CHECK(same(drain(q, 0, &asks), {0, 1}));
        q.Resync();
        push(q, 2, false, 10 * ms);
        push(q, 3, false, 20 * ms);
        CHECK(drain(q, 20 * ms, &asks).empty() && asks == 1);
        CHECK(q.Size() == 2); // kept until a keyframe says where to start
        q.Resync(); // again before the keyframe came: the request stands
        CHECK(drain(q, 30 * ms, &asks).empty() && asks == 1);
        CHECK(!q.Push(1, false, 40 * ms, 1)); // already decoded
        push(q, 4, true, 50 * ms);
        CHECK(same(drain(q, 50 * ms, &asks), {4}));
        q.Resync(); // a keyframe came since: ask at once
        CHECK(drain(q, 60 * ms, &asks).empty() && asks == 2);
    }
    { // A replacement sender (build 30 hosts) continues the seq: its keyframe follows the old
      // sender's last frames, which still decode if they come first and are stale if not.
        Q q;
        push(q, 0, true, 0);
        for (uint64_t s = 1; s <= 5; s++) push(q, s, false, s * ms);
        CHECK(drain(q, 5 * ms).size() == 6);
        push(q, 8, true, 10 * ms); // the new sender's first frame (6 and 7 never sent: muted)
        push(q, 9, false, 11 * ms);
        CHECK(same(drain(q, 11 * ms), {8, 9}));
        CHECK(!q.Push(7, false, 12 * ms, 7));
    }
    { // An older host starts the display over at seq 0: a keyframe far behind restarts the queue.
        Q q;
        push(q, 0, true, 0);
        for (uint64_t s = 1; s <= 200; s++) push(q, s, false, s * ms);
        CHECK(drain(q, 200 * ms).size() == 201);
        CHECK(!q.Push(190, true, 201 * ms, 190)); // a late keyframe, not a restart
        push(q, 0, true, 210 * ms);
        push(q, 1, false, 211 * ms);
        CHECK(same(drain(q, 211 * ms), {0, 1}));
        CHECK(q.Count().restarts == 1);
    }
    { // Past maxFrames the oldest go, and the queue starts again at a keyframe.
        Q::Tuning t;
        t.maxFrames = 10;
        Q q(t);
        int asks = 0;
        push(q, 0, true, 0);
        drain(q, 0, &asks);
        for (uint64_t s = 2; s <= 12; s++) push(q, s, false, 0); // 1 never comes
        CHECK(q.Size() == 10 && q.WaitingForKeyframe());
        CHECK(drain(q, 1 * ms, &asks).empty() && asks == 1);
        push(q, 13, true, 2 * ms);
        CHECK(same(drain(q, 2 * ms, &asks), {13}));
    }
    if (failures) {
        std::fprintf(stderr, "%d failures\n", failures);
        return 1;
    }
    std::printf("frame queue ok\n");
    return 0;
}
