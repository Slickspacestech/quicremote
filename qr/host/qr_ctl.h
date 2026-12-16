// The local control protocol: the agent -> the service (\\.\pipe\QuicRemoteHost), and the
// service -> its host child (an inherited pipe). SPDX-License-Identifier: AGPL-3.0-or-later
//
// A message is "key=value" lines ending with an empty line. Keys are lower-case [a-z0-9_];
// values are one line of printable text (hex for binary). Every request has "op"; every reply
// has "ok" (1 or 0) and, when 0, "error". A message is at most kCtlMaxBytes.
//
//   op=status                                      -> ok, version, fingerprint, managed, device_id,
//                                                     brand_name, host_pid, host_session, sessions,
//                                                     listeners
//   op=configure [grant_keys=HEX,HEX] [device_id=N] [brand_name= brand_color= brand_logo=]
//                                                  -> ok, changed, managed, host_error (build 23: the
//                                                     platform's settings, qr_platform.h; the agent sends
//                                                     it before every session_start)
//   op=session_start host_token=HEX relay=H:P relay_token=HEX
//                                                  -> ok, session, port, fingerprint, version (service: checks
//                                                     the host token, then asks the host to listen)
//   op=session_end session=HEX                     -> ok                  (ends it: Elixir revoked it)
//   op=sessions                                    -> ok, host (1 = the host is running), active,
//                                                     connected, ended (build 21: the agent polls it
//                                                     while a platform session is open)
//
// active is the platform sessions the host still has ("HEX,HEX"); connected is those of them whose
// viewer the host let in (build 22; the rest wait for a viewer, or for Ask first); ended is the ones that ended in
// the last hour, newest last ("HEX:reason,HEX:reason"). A reason is one of kEndReasons. With
// host=0 the host isn't running, so it has no sessions: they ended with it.
//
// The host child understands op=status, op=sessions, op=listen (the service's checked
// session_start: session, relay, relay_token, permissions, approval), op=end and op=configure
// (the service's merged settings, with brand_logo its own copy).
//
// A new console user restarts the host child (build 25, qr_carry.h): the service makes each
// session's listener again with op=listen ... port=N grant=SHA rejoin=1, on the port the relay has
// registered, letting the viewer token the old host let in (grant, its SHA-256) back in after it
// expired. The child's op=sessions also says rejoin ("HEX:port:sha,…") for that; the service
// keeps it to itself, and lists the sessions it carries in active meanwhile (host=1).
#pragma once
#include <windows.h>

#include <chrono>
#include <cstdint>
#include <deque>
#include <map>
#include <string>
#include <vector>

namespace qr {

using CtlMsg = std::map<std::string, std::string>;
constexpr size_t kCtlMaxBytes = 16 * 1024;
constexpr wchar_t kCtlPipeName[] = L"\\\\.\\pipe\\QuicRemoteHost";

std::string CtlEncode(const CtlMsg &m);

// Parses complete messages out of buf (bytes read so far); a message is removed from buf once
// parsed. 1 = one parsed into out, 0 = need more bytes, -1 = malformed or too long.
int CtlParse(std::string &buf, CtlMsg &out);

// Blocking helpers for a synchronous pipe handle. ReadMsg: false on EOF, error or a bad message.
bool CtlReadMsg(HANDLE h, std::string &buf, CtlMsg &out);
bool CtlWriteMsg(HANDLE h, const CtlMsg &m);

// The reply for a failure.
inline CtlMsg CtlError(const std::string &why) { return {{"ok", "0"}, {"error", why}}; }

std::string HexOf(const uint8_t *p, size_t n);
bool BytesOfHex(const std::string &hex, std::vector<uint8_t> &out);

// Why a platform session ended (op=sessions):
//   viewer_gone        the technician's viewer closed or lost the connection
//   no_viewer          nobody came through the relay in time
//   ended_at_pc        the person at the PC clicked End session
//   ended_by_platform  op=session_end
//   denied             the person at the PC said no (Ask first), or nobody answered
//   refused            the viewer's token was refused
//   host_stopped       the host stopped and no new one took the session in time (the service; the
//                      agent says it too when the service is gone)
constexpr const char *kEndReasons[] = {"viewer_gone", "no_viewer", "ended_at_pc", "ended_by_platform", "denied", "refused", "host_stopped"};

// The ended list of op=sessions: the last kMax, none older than kKeep. Not thread-safe.
class EndedSessions {
  public:
    using Clock = std::chrono::steady_clock;
    static constexpr size_t kMax = 64;
    static constexpr std::chrono::minutes kKeep{60};
    void Add(const std::string &session, const std::string &reason, Clock::time_point now);
    // "HEX:reason,HEX:reason", oldest first; what is older than kKeep is dropped first.
    std::string List(Clock::time_point now);

  private:
    struct Item {
        std::string session, reason;
        Clock::time_point at;
    };
    std::deque<Item> items_;
};

// SDDL for SYSTEM, Administrators and, when given, one more SID (string form).
std::wstring CtlSddl(const std::wstring &extraSid = L"");
// The current process user's SID as a string ("" if unknown).
std::wstring CurrentUserSid();

} // namespace qr
