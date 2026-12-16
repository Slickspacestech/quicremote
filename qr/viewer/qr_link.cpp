// quicremote:// session links from the platform. SPDX-License-Identifier: AGPL-3.0-or-later
#include "qr_link.h"

#include <windows.h>

#include <cstring>
#include <map>

#include "qr_grant.h"
#include "qr_relay.h"
#include "qr_token.h"

namespace qr {
namespace {

constexpr size_t kMaxLink = 16384;
constexpr size_t kMaxName = 128;
constexpr const char *kPrefix = "quicremote://connect";
constexpr const wchar_t *kClassKey = L"Software\\Classes\\quicremote";

int Nib(char c) {
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

bool Unescape(const std::string &in, std::string &out) {
    out.clear();
    for (size_t i = 0; i < in.size(); i++) {
        const char c = in[i];
        if (c == '+') {
            out += ' ';
        } else if (c == '%') {
            if (i + 2 >= in.size()) return false;
            const int a = Nib(in[i + 1]), b = Nib(in[i + 2]);
            if (a < 0 || b < 0) return false;
            out += (char)(a << 4 | b);
            i += 2;
        } else {
            out += c;
        }
    }
    return true;
}

bool HexBytes(const std::string &s, std::vector<uint8_t> &out, size_t maxLen) {
    if (s.empty() || s.size() % 2 || s.size() / 2 > maxLen) return false;
    out.resize(s.size() / 2);
    for (size_t i = 0; i < out.size(); i++) {
        const int a = Nib(s[2 * i]), b = Nib(s[2 * i + 1]);
        if (a < 0 || b < 0) return false;
        out[i] = (uint8_t)(a << 4 | b);
    }
    return true;
}

// host:port with a host name, IPv4 or [IPv6], nothing else.
bool PlausibleAddress(const std::string &s) {
    if (s.empty() || s.size() > 255) return false;
    const size_t colon = s.rfind(':');
    if (colon == std::string::npos || colon == 0 || colon + 1 >= s.size() || s.size() - colon - 1 > 5) return false;
    unsigned port = 0;
    for (size_t i = colon + 1; i < s.size(); i++) {
        if (s[i] < '0' || s[i] > '9') return false;
        port = port * 10 + (unsigned)(s[i] - '0');
    }
    if (port == 0 || port > 65535) return false;
    for (size_t i = 0; i < colon; i++) {
        const char c = s[i];
        if (!(isalnum((unsigned char)c) || c == '.' || c == '-' || c == ':' || c == '[' || c == ']')) return false;
    }
    return true;
}

// Control characters out, at most kMaxName bytes, never cut inside a UTF-8 sequence.
std::string CleanName(const std::string &in) {
    std::string out;
    for (char c : in)
        if ((unsigned char)c >= 0x20 && c != 0x7f) out += c;
    if (out.size() > kMaxName) {
        size_t n = kMaxName;
        while (n > 0 && ((unsigned char)out[n] & 0xC0) == 0x80) n--;
        out.resize(n);
    }
    return out;
}

std::vector<std::string> SplitKeys(const std::string &keysHex) {
    std::vector<std::string> keys;
    size_t i = 0;
    while (i <= keysHex.size()) {
        size_t comma = keysHex.find(',', i);
        if (comma == std::string::npos) comma = keysHex.size();
        std::string k = keysHex.substr(i, comma - i);
        while (!k.empty() && isspace((unsigned char)k.front())) k.erase(k.begin());
        while (!k.empty() && isspace((unsigned char)k.back())) k.pop_back();
        if (!k.empty()) keys.push_back(k);
        i = comma + 1;
    }
    return keys;
}

bool LoadKeys(GrantVerifier &v, const std::string &keysHex, std::string &why) {
    for (const auto &k : SplitKeys(keysHex))
        if (!v.AddKeyHex(k, why)) return why = "the platform key: " + why, false;
    if (!v.HasKeys()) return why = "this viewer has no platform key (QuicRemoteViewer --register-links KEY)", false;
    return true;
}

bool SetString(HKEY root, const wchar_t *sub, const wchar_t *name, const std::wstring &value) {
    return RegSetKeyValueW(root, sub, name, REG_SZ, value.c_str(), (DWORD)((value.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
}

} // namespace

bool ParseSessionLink(const std::string &url, SessionLink &out, std::string &why) {
    out = SessionLink{};
    if (url.size() > kMaxLink) return why = "the link is too long", false;
    const size_t plen = std::strlen(kPrefix);
    if (url.size() < plen || _strnicmp(url.c_str(), kPrefix, plen) != 0) return why = "not a QuicRemote session link", false;
    size_t p = plen;
    if (p < url.size() && url[p] == '/') p++; // some browsers add one
    if (p >= url.size() || url[p] != '?') return why = "not a QuicRemote session link", false;
    std::string query = url.substr(p + 1);
    if (size_t hash = query.find('#'); hash != std::string::npos) query.resize(hash);

    static const char *known[] = {"relay", "relay_token", "pin", "grant", "session", "name"};
    std::map<std::string, std::string> kv;
    size_t i = 0;
    while (i <= query.size()) {
        size_t amp = query.find('&', i);
        if (amp == std::string::npos) amp = query.size();
        const std::string part = query.substr(i, amp - i);
        i = amp + 1;
        if (part.empty()) continue;
        const size_t eq = part.find('=');
        std::string key, value;
        if (!Unescape(part.substr(0, eq), key) || !Unescape(eq == std::string::npos ? "" : part.substr(eq + 1), value))
            return why = "the link is garbled", false;
        bool isKnown = false;
        for (const char *k : known) isKnown = isKnown || key == k;
        if (!isKnown) continue; // a later platform's addition
        if (!kv.emplace(key, value).second) return why = "the link gives " + key + " twice", false;
    }
    for (const char *k : {"relay", "relay_token", "pin", "grant", "session"})
        if (!kv.count(k)) return why = std::string("the link has no ") + k, false;

    if (!PlausibleAddress(kv["relay"])) return why = "the link's relay is not host:port", false;
    out.relay = kv["relay"];

    if (!HexBytes(kv["relay_token"], out.relayToken, QR_RELAY_TOKEN_LEN) || out.relayToken.size() != QR_RELAY_TOKEN_LEN)
        return why = "the link's relay token is not one", false;
    if (out.relayToken[0] != 1) return why = "the link's relay token is a version this viewer doesn't know", false;
    if (out.relayToken[1] != QR_RELAY_ROLE_VIEWER) return why = "the link's relay token is not a viewer's", false;

    std::vector<uint8_t> pin;
    if (!HexBytes(kv["pin"], pin, 32) || pin.size() != 32) return why = "the link's pin is not a 64-hex-digit fingerprint", false;
    out.pin = kv["pin"];

    if (!HexBytes(kv["grant"], out.grant, QR_TOKEN_MAX_LEN)) return why = "the link's grant is not hex", false;

    std::vector<uint8_t> session;
    if (!HexBytes(kv["session"], session, 16) || session.size() != 16) return why = "the link's session is not 32 hex digits", false;
    std::memcpy(out.session, session.data(), 16);
    if (std::memcmp(out.relayToken.data() + 2, out.session, 16) != 0) return why = "the link's relay token is for another session", false;

    out.name = CleanName(kv.count("name") ? kv["name"] : "");
    return true;
}

bool CheckSessionLink(SessionLink &l, const std::string &keysHex, uint64_t nowS, std::string &why) {
    GrantVerifier v;
    if (!LoadKeys(v, keysHex, why)) return false;
    qr_token t;
    // The token names its device; the viewer has no other source for it. The signature (next)
    // is what makes that claim the platform's.
    if (qr_token_parse(l.grant.data(), l.grant.size(), &t) != QR_OK) return why = "the link's grant is not a session token", false;
    if (!v.Verify(l.grant.data(), l.grant.size(), QR_TOKEN_VIEWER, t.device_id, nowS, t, why)) return why = "the link's grant: " + why, false;
    if (std::memcmp(t.session, l.session, 16) != 0) return why = "the link's grant is for another session", false;
    l.deviceId = t.device_id;
    l.tech.assign((const char *)t.tech.p, t.tech.n);
    return true;
}

std::wstring LinkCommand(const std::wstring &exe, const std::string &keysHex) {
    return L"\"" + exe + L"\" --trust-key " + std::wstring(keysHex.begin(), keysHex.end()) + L" --link \"%1\"";
}

bool RegisterLinks(const std::wstring &exe, const std::string &keysHex, std::string &err) {
    GrantVerifier v;
    if (!LoadKeys(v, keysHex, err)) return false;
    for (char c : keysHex)
        if (!(isxdigit((unsigned char)c) || c == ',')) return err = "the keys are hex, comma separated", false;
    HKEY k = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kClassKey, 0, nullptr, 0, KEY_WRITE, nullptr, &k, nullptr) != ERROR_SUCCESS)
        return err = "cannot write HKCU\\Software\\Classes\\quicremote", false;
    const bool ok = SetString(k, nullptr, nullptr, L"URL:QuicRemote session") && SetString(k, nullptr, L"URL Protocol", L"") &&
                    SetString(k, L"DefaultIcon", nullptr, L"\"" + exe + L"\",0") &&
                    SetString(k, L"shell\\open\\command", nullptr, LinkCommand(exe, keysHex));
    RegCloseKey(k);
    if (!ok) return err = "cannot write HKCU\\Software\\Classes\\quicremote", false;
    return true;
}

bool UnregisterLinks(std::string &err) {
    const LSTATUS st = RegDeleteTreeW(HKEY_CURRENT_USER, kClassKey);
    if (st != ERROR_SUCCESS && st != ERROR_FILE_NOT_FOUND) return err = "cannot remove HKCU\\Software\\Classes\\quicremote", false;
    return true;
}

} // namespace qr
