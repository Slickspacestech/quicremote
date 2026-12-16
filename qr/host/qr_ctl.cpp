// The local control protocol (see qr_ctl.h). SPDX-License-Identifier: AGPL-3.0-or-later
#include "qr_ctl.h"

#include <sddl.h>

namespace qr {

namespace {

bool keyOk(const std::string &k) {
    if (k.empty() || k.size() > 64) return false;
    for (char c : k)
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) return false;
    return true;
}

std::string clean(const std::string &v) {
    std::string out;
    for (unsigned char c : v) out += (c < 0x20 || c == 0x7F) ? ' ' : (char)c;
    return out;
}

} // namespace

std::string CtlEncode(const CtlMsg &m) {
    std::string s;
    for (const auto &[k, v] : m)
        if (keyOk(k)) s += k + "=" + clean(v) + "\n";
    return s + "\n";
}

int CtlParse(std::string &buf, CtlMsg &out) {
    size_t end = buf.find("\n\n");
    const bool crlf = end == std::string::npos && buf.find("\r\n\r\n") != std::string::npos;
    if (crlf) end = buf.find("\r\n\r\n");
    if (end == std::string::npos) return buf.size() > kCtlMaxBytes ? -1 : 0;
    if (end > kCtlMaxBytes) return -1;
    const std::string body = buf.substr(0, end);
    buf.erase(0, end + (crlf ? 4 : 2));
    out.clear();
    size_t pos = 0;
    while (pos <= body.size()) {
        size_t nl = body.find('\n', pos);
        std::string line = body.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty()) {
            const size_t eq = line.find('=');
            if (eq == std::string::npos || !keyOk(line.substr(0, eq))) return -1;
            out[line.substr(0, eq)] = line.substr(eq + 1);
        }
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
    return 1;
}

void EndedSessions::Add(const std::string &session, const std::string &reason, Clock::time_point now) {
    items_.push_back({session, reason, now});
    while (items_.size() > kMax) items_.pop_front();
}

std::string EndedSessions::List(Clock::time_point now) {
    while (!items_.empty() && now - items_.front().at > kKeep) items_.pop_front();
    std::string out;
    for (const auto &i : items_) {
        if (!out.empty()) out += ',';
        out += i.session + ':' + i.reason;
    }
    return out;
}

bool CtlReadMsg(HANDLE h, std::string &buf, CtlMsg &out) {
    for (;;) {
        const int rc = CtlParse(buf, out);
        if (rc != 0) return rc == 1;
        char chunk[4096];
        DWORD got = 0;
        if (!ReadFile(h, chunk, sizeof chunk, &got, nullptr) || got == 0) return false;
        buf.append(chunk, got);
    }
}

bool CtlWriteMsg(HANDLE h, const CtlMsg &m) {
    const std::string s = CtlEncode(m);
    DWORD wrote = 0;
    return WriteFile(h, s.data(), (DWORD)s.size(), &wrote, nullptr) && wrote == s.size();
}

std::string HexOf(const uint8_t *p, size_t n) {
    static const char d[] = "0123456789abcdef";
    std::string s;
    s.reserve(n * 2);
    for (size_t i = 0; i < n; i++) {
        s += d[p[i] >> 4];
        s += d[p[i] & 15];
    }
    return s;
}

bool BytesOfHex(const std::string &hex, std::vector<uint8_t> &out) {
    if (hex.size() % 2) return false;
    auto nib = [](char c) {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    out.clear();
    for (size_t i = 0; i < hex.size(); i += 2) {
        const int hi = nib(hex[i]), lo = nib(hex[i + 1]);
        if (hi < 0 || lo < 0) return false;
        out.push_back((uint8_t)(hi << 4 | lo));
    }
    return true;
}

std::wstring CtlSddl(const std::wstring &extraSid) {
    std::wstring s = L"D:P(A;;GA;;;SY)(A;;GA;;;BA)";
    if (!extraSid.empty()) s += L"(A;;GA;;;" + extraSid + L")";
    return s;
}

std::wstring CurrentUserSid() {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return L"";
    std::vector<uint8_t> buf(256);
    DWORD need = 0;
    std::wstring out;
    if (GetTokenInformation(tok, TokenUser, buf.data(), (DWORD)buf.size(), &need)) {
        LPWSTR str = nullptr;
        if (ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER *>(buf.data())->User.Sid, &str)) {
            out = str;
            LocalFree(str);
        }
    }
    CloseHandle(tok);
    return out;
}

} // namespace qr
