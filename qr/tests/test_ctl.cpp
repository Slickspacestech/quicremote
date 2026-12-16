// The local control protocol's messages and op=sessions' ended list. SPDX-License-Identifier: AGPL-3.0-or-later
#include "qr_ctl.h"

#include <cstdio>
#include <cstdlib>
#include <string>

#define CHECK(c)                                                                \
    do {                                                                        \
        if (!(c)) {                                                             \
            std::fprintf(stderr, "%s:%d: CHECK(%s)\n", __FILE__, __LINE__, #c); \
            std::exit(1);                                                       \
        }                                                                       \
    } while (0)

using namespace qr;

int main() {
    // A message round-trips; a value can't break a line; bad keys are dropped on encode.
    {
        std::string buf = CtlEncode({{"op", "sessions"}, {"x", "a\nb"}, {"Bad", "1"}});
        CHECK(buf == "op=sessions\nx=a b\n\n");
        CtlMsg m;
        CHECK(CtlParse(buf, m) == 1 && buf.empty());
        CHECK(m.size() == 2 && m["op"] == "sessions" && m["x"] == "a b");
        std::string half = "op=status\n";
        CHECK(CtlParse(half, m) == 0);
        std::string crlf = "ok=1\r\nhost=0\r\n\r\nrest";
        CHECK(CtlParse(crlf, m) == 1 && m["host"] == "0" && crlf == "rest");
        std::string bad = "no equals sign\n\n";
        CHECK(CtlParse(bad, m) == -1);
    }
    // The ended list: oldest first, at most kMax, nothing older than kKeep.
    {
        using Clock = EndedSessions::Clock;
        const Clock::time_point t0{};
        EndedSessions e;
        CHECK(e.List(t0).empty());
        e.Add("aa", "viewer_gone", t0);
        e.Add("bb", "ended_at_pc", t0 + std::chrono::minutes(30));
        CHECK(e.List(t0 + std::chrono::minutes(31)) == "aa:viewer_gone,bb:ended_at_pc");
        CHECK(e.List(t0 + std::chrono::minutes(61)) == "bb:ended_at_pc");
        CHECK(e.List(t0 + std::chrono::minutes(91)).empty());
        for (size_t i = 0; i < EndedSessions::kMax + 5; i++) e.Add(std::to_string(i), "no_viewer", t0 + std::chrono::hours(2));
        const std::string list = e.List(t0 + std::chrono::hours(2));
        CHECK(list.rfind("5:no_viewer,", 0) == 0); // the first five went
        CHECK(list.size() < kCtlMaxBytes);
    }
    // Every reason is a plain word the agent passes on.
    for (const char *r : kEndReasons)
        for (const char *p = r; *p; p++) CHECK((*p >= 'a' && *p <= 'z') || *p == '_');
    std::printf("test_ctl: ok\n");
    return 0;
}
