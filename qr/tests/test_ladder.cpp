// ScaleLadder tests. SPDX-License-Identifier: AGPL-3.0-or-later
#include "qr_ladder.h"

#include <cmath>
#include <cstdio>

using namespace qr;

static int failures = 0;
#define CHECK(c)                                                                  \
    do {                                                                          \
        if (!(c)) {                                                               \
            std::fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #c); \
            failures++;                                                           \
        }                                                                         \
    } while (0)

static constexpr uint64_t kSec = 1000000;
static constexpr uint64_t kStep = 250000; // the sender's rate-control step

// Feed one bitrate every 250 ms from t for dur; returns the scale at the end. t moves on.
static int run(ScaleLadder &l, uint64_t &t, uint64_t dur, int bitrate, bool busy = true) {
    int pct = l.Pct();
    for (uint64_t end = t + dur; t < end; t += kStep) pct = l.Update(t, bitrate, busy);
    return pct;
}

int main() {
    // Sizes as the capture makes them.
    CHECK(ScaledSize(1920, 75) == 1440 && ScaledSize(1080, 75) == 810);
    CHECK(ScaledSize(1366, 75) == 1024); // 1024.5, even
    CHECK(ScaledSize(2560, 50) == 1280);
    CHECK(ScaledSize(3, 50) == 2);
    LadderMode m;
    CHECK(ParseLadderMode("full", m) && m == LadderMode::Full);
    CHECK(ParseLadderMode("fps", m) && m == LadderMode::Fps);
    CHECK(ParseLadderMode("off", m) && m == LadderMode::Off);
    CHECK(!ParseLadderMode("auto", m));

    // 0.04 bits per pixel at 30 a second; a 1.5 s average; down after 1 s under, up after 10 s
    // with 30% to spare; 5 s between changes; none down in the first 5 s.
    const ScaleLadder::Tuning tune;
    {
        ScaleLadder l(1920, 1080, true, tune);
        CHECK(std::fabs(l.Bpp(100, 2488320) - 0.04) < 1e-9); // 1920 x 1080 x 30 x 0.04
        uint64_t t = 10 * kSec;
        // Plenty: full size.
        CHECK(run(l, t, 20 * kSec, 6000000) == 100);
        // A cut to 2 Mbit/s that the climb undoes after 1.5 s: the average stays above 2.49.
        CHECK(run(l, t, 1500000, 2000000) == 100);
        CHECK(run(l, t, 5 * kSec, 6000000) == 100);
        // 2 Mbit/s for good: the average is under after ~3.2 s, then a second more.
        CHECK(run(l, t, 3500000, 2000000) == 100);
        CHECK(run(l, t, 1500000, 2000000) == 75);
        CHECK(l.Changes() == 1);
        // Worse again right away: no second change within 5 s of the first.
        CHECK(run(l, t, 3 * kSec, 400000) == 75);
        CHECK(run(l, t, 3 * kSec, 400000) == 50);
        // Back to 2 Mbit/s: room for 75% (0.057 >= 0.052) once the average gets there, then 10 s.
        CHECK(run(l, t, 12 * kSec, 2000000) == 50);
        CHECK(run(l, t, 2 * kSec, 2000000) == 75);
        // 2.8 Mbit/s: 0.045 at full size, short of 0.052 (the margin): stays at 75%.
        CHECK(run(l, t, 30 * kSec, 2800000) == 75);
        // 4 Mbit/s: 0.064 at full size.
        CHECK(run(l, t, 10 * kSec, 4000000) == 75);
        CHECK(run(l, t, 1 * kSec, 4000000) == 100);
        CHECK(l.Changes() == 4);
    }
    {
        // 1440p at 1 Mbit/s from the start: nothing for the first 5 s, then straight to the
        // smallest (0.016 at 75% is short of the target too).
        ScaleLadder l(2560, 1440, true, tune);
        uint64_t t = 0; // time zero is a time like any other
        CHECK(run(l, t, 4750000, 1000000) == 100);
        CHECK(run(l, t, 500000, 1000000) == 50);
        CHECK(l.Changes() == 1);
        // At the smallest size nothing more to give: it stays (the frame rate gives way instead).
        CHECK(run(l, t, 20 * kSec, 300000) == 50);
        // One step up at a time: 8 Mbit/s fits full size, but 75% comes first.
        CHECK(run(l, t, 11 * kSec, 8000000) == 75);
        CHECK(run(l, t, 10500000, 8000000) == 100);
    }
    {
        // Rate control finding the link at the start (a deep cut, then the climb): no step.
        ScaleLadder l(1920, 1080, true, tune);
        uint64_t t = kSec;
        CHECK(run(l, t, 250000, 6000000) == 100);
        CHECK(run(l, t, 3 * kSec, 1500000) == 100);
        CHECK(run(l, t, 30 * kSec, 3500000) == 100);
        CHECK(l.Changes() == 0);
    }
    {
        // A quiet screen says nothing about the link: rate control sat at 1 Mbit/s after a cut,
        // but nothing filled it, so no step down however long; the time under the target counts
        // only while busy, and the average doesn't move while quiet.
        ScaleLadder l(1920, 1080, true, tune);
        uint64_t t = kSec;
        CHECK(run(l, t, 10 * kSec, 6000000) == 100);
        CHECK(run(l, t, 60 * kSec, 1000000, false) == 100);
        CHECK(std::fabs(l.Average() - 6000000) < 1);
        CHECK(run(l, t, 2 * kSec, 1000000) == 100); // busy at 1 Mbit/s: the average is under after ~1.8 s...
        CHECK(run(l, t, 20 * kSec, 1000000, false) == 100); // ...and the time under it stops while quiet
        CHECK(run(l, t, 1 * kSec, 1000000) == 75);         // 1.8 Mbit/s by then: 75% fits
    }
    {
        // Off: always full size.
        ScaleLadder l(1920, 1080, false, tune);
        uint64_t t = kSec;
        CHECK(run(l, t, 20 * kSec, 300000) == 100);
        ScaleLadder none;
        CHECK(none.Update(kSec, 100000, true) == 100);
    }
    if (failures) {
        std::fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    std::printf("ladder ok\n");
    return 0;
}
