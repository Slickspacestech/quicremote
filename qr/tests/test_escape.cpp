// EscapeWatch tests: Ctrl+Alt+Delete at the PC under privacy mode. SPDX-License-Identifier: AGPL-3.0-or-later
#include "qr_escape.h"

#include <cstdio>

using namespace qr;

static int failures = 0;
#define CHECK(c)                                                                       \
    do {                                                                               \
        if (!(c)) {                                                                    \
            std::fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #c); \
            failures++;                                                                \
        }                                                                              \
    } while (0)

// winuser.h codes.
enum : uint32_t { Ctrl = 0x11, Alt = 0x12, Del = 0x2E, Dot = 0x6E, LCtrl = 0xA2, RCtrl = 0xA3, LAlt = 0xA4, RAlt = 0xA5, End = 0x23, A = 0x41 };

int main() {
    {   // The hook sees the Delete: at once.
        EscapeWatch w;
        CHECK(!w.Key(LCtrl, true, 0));
        CHECK(!w.Key(LAlt, true, 10));
        CHECK(w.Key(Del, true, 20));
        CHECK(!w.Desktop(true, 100)); // the secure desktop that follows doesn't end it twice
        CHECK(!w.Desktop(false, 5000));
    }
    {   // Right-hand keys, the generic codes, the keypad's Delete (Num Lock on).
        EscapeWatch w;
        w.Key(RCtrl, true, 0);
        w.Key(RAlt, true, 0);
        CHECK(w.Key(Dot, true, 0));
        EscapeWatch g;
        g.Key(Ctrl, true, 0);
        g.Key(Alt, true, 0);
        CHECK(g.Key(Del, true, 0));
    }
    {   // The Delete unseen: the secure desktop coming up soon after Ctrl+Alt.
        EscapeWatch w;
        w.Desktop(false, 0);
        w.Key(LCtrl, true, 1000);
        w.Key(LAlt, true, 1100);
        CHECK(!w.Desktop(false, 1250));
        CHECK(w.Desktop(true, 1500));
        CHECK(!w.Desktop(true, 1750)); // still up: once
    }
    {   // Held, repeating: still Ctrl+Alt at the last repeat.
        EscapeWatch w;
        w.Key(LCtrl, true, 0);
        for (uint64_t t = 0; t <= 10000; t += 500) w.Key(LAlt, true, t);
        CHECK(w.Desktop(true, 12000));
    }
    {   // Too long after Ctrl+Alt: a UAC prompt from the remote user, not the person at the PC.
        EscapeWatch w;
        w.Key(LCtrl, true, 0);
        w.Key(LAlt, true, 0);
        CHECK(!w.Desktop(true, EscapeWatch::kChordMs + 1));
    }
    {   // The secure desktop alone, or with only one of the two keys.
        EscapeWatch w;
        CHECK(!w.Desktop(true, 0));
        CHECK(!w.Desktop(false, 100));
        w.Key(LCtrl, true, 200);
        CHECK(!w.Desktop(true, 300));
        CHECK(!w.Desktop(false, 400));
        w.Key(LAlt, true, 500);
        CHECK(!w.Desktop(true, 600)); // Ctrl was let go of meanwhile (reset by the switch)
    }
    {   // Released before the Delete: no.
        EscapeWatch w;
        w.Key(LCtrl, true, 0);
        w.Key(LAlt, true, 0);
        w.Key(LAlt, false, 100);
        CHECK(!w.Key(Del, true, 200));
        w.Key(LCtrl, false, 300);
        w.Key(LAlt, true, 400);
        CHECK(!w.Key(Del, true, 500));
    }
    {   // Other keys with Ctrl+Alt (Ctrl+Alt+End, AltGr+A) count as the chord, not as the Delete.
        EscapeWatch w;
        w.Key(LCtrl, true, 0);
        w.Key(RAlt, true, 0);
        CHECK(!w.Key(End, true, 0));
        CHECK(!w.Key(A, true, 0));
    }
    {   // Key-ups lost while the secure desktop had the keyboard: no stale chord afterwards.
        EscapeWatch w;
        w.Key(LCtrl, true, 0);
        w.Key(LAlt, true, 0);
        CHECK(w.Desktop(true, 100));
        CHECK(!w.Desktop(false, 20000));
        CHECK(!w.Key(Del, true, 20100));
        CHECK(!w.Desktop(true, 20200)); // a UAC prompt later
    }
    if (failures) std::fprintf(stderr, "%d failure(s)\n", failures);
    else std::printf("test_escape: ok\n");
    return failures ? 1 : 0;
}
