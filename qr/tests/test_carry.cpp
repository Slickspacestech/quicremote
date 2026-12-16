// The service's sessions carried across a host restart, and the relay firewall rule's address
// list. SPDX-License-Identifier: AGPL-3.0-or-later
#include "qr_carry.h"
#include "qr_firewall.h"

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

namespace {

const std::string A(32, 'a'), B(32, 'b'), SHA(64, 'c');

CtlMsg HostReply(const std::string &active, const std::string &rejoin, const std::string &ended = "") {
    return {{"ok", "1"}, {"host", "1"}, {"active", active}, {"connected", ""}, {"rejoin", rejoin}, {"ended", ended}};
}

} // namespace

int main() {
    // A session starts, the host reports its port and, once the viewer is in, its token's hash.
    {
        SessionCarry c;
        c.Started(A, "203.0.113.5:443", "aa", "7", "0", "50000");
        c.Update(HostReply(A, A + ":50000:"));
        c.Update(HostReply(A, A + ":50000:" + SHA));
        CtlMsg r = c.Reply(nullptr, 0);
        CHECK(r["host"] == "0"); // nothing carried, no host: as before
        // The host stops for a new console user: the session is carried, and still open.
        c.HostStopped(1000, true);
        auto todo = c.ToRejoin();
        CHECK(todo.size() == 1 && todo[0].session == A && todo[0].port == "50000" && todo[0].grant == SHA);
        CHECK(todo[0].relay == "203.0.113.5:443" && todo[0].relayToken == "aa" && todo[0].permissions == "7");
        r = c.Reply(nullptr, 2000);
        CHECK(r["host"] == "1" && r["active"] == A && r["ended"].empty());
        // The new host is up but hasn't listened yet: its empty reply doesn't end it.
        const CtlMsg empty = HostReply("", "");
        c.Update(empty);
        r = c.Reply(&empty, 3000);
        CHECK(r["active"] == A && r.count("rejoin") == 0);
        // It listens again: no longer carried; the host's own reply lists it from now on.
        c.Rejoined(A, true, "50000", 4000);
        CHECK(c.ToRejoin().empty());
        c.Update(HostReply(A, A + ":50000:"));
        CHECK(c.Size() == 1);
        // The token's hash stays when the new host hasn't let the viewer in yet (empty sha).
        c.HostStopped(5000, true);
        CHECK(c.ToRejoin()[0].grant == SHA);
    }
    // Carried too long: it ends as host_stopped, once.
    {
        SessionCarry c;
        c.Started(A, "r:1", "t", "1", "0", "1");
        c.HostStopped(0, true);
        CtlMsg r = c.Reply(nullptr, SessionCarry::kCarryMs - 1);
        CHECK(r["host"] == "1" && r["active"] == A);
        r = c.Reply(nullptr, SessionCarry::kCarryMs);
        CHECK(r["host"] == "0" && r["active"].empty() && r["ended"] == A + ":host_stopped");
        CHECK(c.Size() == 0);
        // Appended to a running host's ended list.
        CtlMsg host = HostReply(B, "", B + ":no_viewer");
        r = c.Reply(&host, SessionCarry::kCarryMs + 1);
        CHECK(r["ended"] == B + ":no_viewer," + A + ":host_stopped" && r["active"] == B);
    }
    // A certificate renewal ends them at once; a refused rejoin ends it; the platform's end forgets it.
    {
        SessionCarry c;
        c.Started(A, "r:1", "t", "1", "0", "1");
        c.Started(B, "r:1", "t", "1", "0", "2");
        c.HostStopped(0, false);
        CHECK(c.Size() == 0 && c.Reply(nullptr, 1)["ended"] == A + ":host_stopped," + B + ":host_stopped");

        SessionCarry d;
        d.Started(A, "r:1", "t", "1", "0", "1");
        d.Started(B, "r:1", "t", "1", "0", "2");
        d.HostStopped(0, true);
        d.Rejoined(A, false, "", 10);
        CHECK(d.Size() == 1 && d.Reply(nullptr, 11)["ended"] == A + ":host_stopped");
        CHECK(d.Forget(B)); // it was carried
        CHECK(!d.Forget(B));
        CHECK(d.Reply(nullptr, 12)["host"] == "0");
    }
    // The host no longer listing a session (it ended there) drops it; its ended list says why.
    {
        SessionCarry c;
        c.Started(A, "r:1", "t", "1", "0", "1");
        c.Update(HostReply("", "", A + ":viewer_gone"));
        CHECK(c.Size() == 0);
        c.HostStopped(0, true);
        CHECK(c.ToRejoin().empty());
    }
    // A rejoin entry for an unknown session, or a malformed one, changes nothing.
    {
        SessionCarry c;
        c.Started(A, "r:1", "t", "1", "0", "1");
        c.Update(HostReply(A, B + ":9:" + SHA + ",junk," + A));
        c.HostStopped(0, true);
        CHECK(c.ToRejoin()[0].port == "1" && c.ToRejoin()[0].grant.empty());
    }
    // The firewall rule's addresses: the newest first, no repeats, Windows' masks read as plain.
    {
        CHECK(MergeRemoteAddresses("", "203.0.113.5") == "203.0.113.5");
        CHECK(MergeRemoteAddresses("*", "203.0.113.5") == "203.0.113.5");
        CHECK(MergeRemoteAddresses("198.51.100.1/255.255.255.255", "203.0.113.5") == "203.0.113.5,198.51.100.1");
        CHECK(MergeRemoteAddresses("203.0.113.5/255.255.255.255,198.51.100.1/255.255.255.255", "203.0.113.5") ==
              "203.0.113.5,198.51.100.1");
        CHECK(MergeRemoteAddresses("2001:db8::1/128", "2001:DB8::1") == "2001:DB8::1");
        CHECK(MergeRemoteAddresses("a,b,c", "d", 3) == "d,a,b");
        CHECK(MergeRemoteAddresses(" a , ,b", "c") == "c,a,b");
    }
    {
        CHECK(SplitList("") == std::vector<std::string>{});
        CHECK((SplitList("a,,b,") == std::vector<std::string>{"a", "b"}));
    }
    std::printf("test_carry: ok\n");
    return 0;
}
