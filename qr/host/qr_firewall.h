// The Windows Firewall rule that lets the relay reach the host. SPDX-License-Identifier: AGPL-3.0-or-later
//
// A session's listener gets the viewer's packets from the relay on a socket that never sent the
// relay anything: the BIND went out from another socket, closed before msquic took the port.
// Windows Firewall keeps UDP replies per socket, so to the listener's socket they are unsolicited
// and are dropped without a trace unless a rule lets them in. The service keeps one inbound rule
// for its own program (the host child is the same file): UDP from the relays its sessions used,
// most recent first, at most kMaxRelayAddresses. It adds it before each session listens, and
// removes it when it stops.
//
// A direct connection (qr_wire.h PATHS) has the same trouble: its listener's socket never sent
// the viewer anything (the punch went from the socket before it). The host keeps a second rule,
// for exactly the viewers of its direct listeners and exactly their ports, while they last; the
// service removes it when it stops and before it starts a host, in case one was left behind.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace qr {

constexpr size_t kMaxRelayAddresses = 8;
constexpr wchar_t kRelayRuleName[] = L"QuicRemote host (relay)";
constexpr wchar_t kDirectRuleName[] = L"QuicRemote host (direct)";

// addr added to a rule's RemoteAddresses ("a,b"), most recent first, at most max. Windows
// reads a single address back as "a/255.255.255.255" (IPv4) or "a/128": both count as a. "*" or
// empty is no list. Pure, for tests.
std::string MergeRemoteAddresses(const std::string &existing, const std::string &addr, size_t max = kMaxRelayAddresses);

// The relay's address, as the host's BIND resolves it ("host:port" or "[v6]:port").
bool RelayAddress(const std::string &relay, std::string &addr, std::string &err);

// Makes sure the rule for program lets UDP in from addr (added to the ones it has). false and
// err when it can't; note, when it worked but Windows may ignore it (Group Policy keeps this
// PC's own rules out, or inbound is blocked outright).
bool AllowRelayIn(const std::wstring &program, const std::string &addr, std::string &err, std::string &note);

// Removes the rule (the service stopping).
void RemoveRelayRule();

// The direct rule lets UDP in to program from exactly addrs, to exactly ports (it is replaced
// each time); with no addresses or ports it goes. err and note as AllowRelayIn.
bool SetDirectRule(const std::wstring &program, const std::vector<std::string> &addrs, const std::vector<uint16_t> &ports,
                   std::string &err, std::string &note);
void RemoveDirectRule();

} // namespace qr
