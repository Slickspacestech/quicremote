// Direct connections beside the relay. SPDX-License-Identifier: AGPL-3.0-or-later
//
// QUIC has no NAT traversal of its own, so a relayed session finds a direct path the way the
// relay registration does: on a fresh UDP port, before msquic takes it. The end asks the relay
// where it sees that port (qr_relay.h PROBE, SEEN), the host sends a PUNCH from it to each of
// the viewer's addresses (opening its NAT to their replies), and the socket is closed so msquic
// can listen on the port. The two ends swap these addresses in PATHS (qr_wire.h). Windows
// Firewall keeps UDP state per socket, and the punch went out from a socket msquic doesn't have,
// so the host also lets the viewer's addresses in with a rule (qr_firewall.h).
//
// msquic can't do any of this on the ports it already has: a client connection can't send from
// a listener's port, and two client connections can't share one (WSAEADDRINUSE; found by a spike
// with msquic 2.6). Tests: tests/test_direct.cpp, tests/e2e/direct_e2e.py.
#pragma once
#include "qr_relay_bind.h"
#include "qr_wire.h"

#include <cstdint>
#include <string>
#include <vector>

namespace qr {

// A path's address as an Endpoint, and back. false: a family this build can't use.
bool EndpointOfPath(const qr_path &p, Endpoint &out);
qr_path PathOf(const Endpoint &e, uint64_t kind);
std::string AddressText(const Endpoint &e); // "203.0.113.7" or "2001:db8::1", no port
std::string EndpointText(const Endpoint &e); // "203.0.113.7:50000" or "[2001:db8::1]:443"
uint16_t PortOf(const Endpoint &e);
bool SameAddress(const Endpoint &a, const Endpoint &b); // the IP only

struct DirectPort {
    uint16_t localPort = 0; // the port msquic must now take
    Endpoint seen;          // where the relay sees it
};

// Takes a fresh UDP port (the relay's address family), learns where the relay sees it, sends
// PUNCH from it to each of punchTo (of that family) three times, and closes it. false with err
// when the relay refused the token or never answered (a relay without PROBE).
bool PrepareDirectPort(const Endpoint &relay, const uint8_t *token, size_t tokenLen, const std::vector<Endpoint> &punchTo,
                       DirectPort &out, std::string &err, int attempts = 5, int timeoutMs = 400);

// This PC's own IPv4 addresses on its networks, with port: adapters that are up, not loopback,
// not link-local (169.254), those with a default gateway first; at most max.
std::vector<Endpoint> LocalAddresses(uint16_t port, size_t max = 4);

} // namespace qr
