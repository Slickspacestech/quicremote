// quicremote:// session links from the platform. SPDX-License-Identifier: AGPL-3.0-or-later
//
// The platform's Connect opens
//
//   quicremote://connect?relay=H:P&relay_token=HEX&pin=HEX&grant=HEX&session=HEX&name=TEXT
//
// in the technician's browser, which starts the viewer registered for the scheme
// (RegisterLinks). Any web page can open such a link, so the viewer takes one only when its
// grant is a viewer token the platform signed (with a key given at registration), current, and
// for the same session as the relay token. Only then does the link say where to connect and
// which certificate to expect. A link that fails any check opens nothing.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace qr {

struct SessionLink {
    std::string relay;               // host:port
    std::vector<uint8_t> relayToken; // the relay's viewer BIND token
    std::string pin;                 // the host certificate's fingerprint, 64 hex
    std::vector<uint8_t> grant;      // the platform's viewer token
    uint8_t session[16]{};
    std::string name; // the PC's name, for the title (not signed)
    // From the grant, once CheckSessionLink passed.
    uint64_t deviceId = 0;
    std::string tech;
};

// Splits and decodes a link. False and why for anything that isn't one.
bool ParseSessionLink(const std::string &url, SessionLink &out, std::string &why);

// The grant is a viewer token signed with one of keysHex (comma separated), current at nowS,
// and the grant, the relay token and the link are for one session. Fills deviceId and tech.
bool CheckSessionLink(SessionLink &l, const std::string &keysHex, uint64_t nowS, std::string &why);

// The command line the scheme runs: exe, the keys it trusts, the link last.
std::wstring LinkCommand(const std::wstring &exe, const std::string &keysHex);

// HKCU\Software\Classes\quicremote: open links with exe, trusting keysHex. No admin needed.
bool RegisterLinks(const std::wstring &exe, const std::string &keysHex, std::string &err);
bool UnregisterLinks(std::string &err);

} // namespace qr
