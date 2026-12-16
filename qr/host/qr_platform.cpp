// The platform's settings for this PC (see qr_platform.h). SPDX-License-Identifier: AGPL-3.0-or-later
#include "qr_platform.h"

#include <bcrypt.h>

#include <cstring>

namespace qr {
namespace {

struct File {
    HANDLE h = INVALID_HANDLE_VALUE;
    ~File() {
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    }
};

std::string WinErr(const char *what) { return std::string(what) + " failed (" + std::to_string(GetLastError()) + ")"; }

// Written beside path and moved over it.
bool WriteAtomically(const std::wstring &path, const void *data, size_t n, std::string &err) {
    const std::wstring tmp = path + L".tmp";
    {
        File f;
        f.h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f.h == INVALID_HANDLE_VALUE) return err = WinErr("CreateFile"), false;
        DWORD wrote = 0;
        if (!WriteFile(f.h, data, (DWORD)n, &wrote, nullptr) || wrote != n || !FlushFileBuffers(f.h))
            return err = WinErr("WriteFile"), false;
    }
    if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        err = WinErr("MoveFileEx");
        DeleteFileW(tmp.c_str());
        return false;
    }
    return true;
}

// The whole file, if it is at most maxBytes.
bool ReadSmallFile(const std::wstring &path, uint64_t maxBytes, std::vector<uint8_t> &out, bool &missing, std::string &err) {
    missing = false;
    File f;
    f.h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f.h == INVALID_HANDLE_VALUE) {
        const DWORD e = GetLastError();
        missing = e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND;
        return err = WinErr("CreateFile"), false;
    }
    LARGE_INTEGER size{};
    if (GetFileType(f.h) != FILE_TYPE_DISK || !GetFileSizeEx(f.h, &size)) return err = "not a file", false;
    if ((uint64_t)size.QuadPart > maxBytes) return err = "larger than " + std::to_string(maxBytes) + " bytes", false;
    out.resize((size_t)size.QuadPart);
    DWORD got = 0;
    if (!out.empty() && (!ReadFile(f.h, out.data(), (DWORD)out.size(), &got, nullptr) || got != out.size()))
        return err = WinErr("ReadFile"), false;
    return true;
}

bool IsDecimal(const std::string &s) {
    if (s.empty() || s.size() > 20) return false;
    for (char c : s)
        if (c < '0' || c > '9') return false;
    return s.size() < 20 || s <= "18446744073709551615";
}

// A drive path (C:\...): never a share, a device or a relative path.
bool IsDrivePath(const std::wstring &p) {
    return p.size() >= 4 && p.size() < 1024 && ((p[0] >= L'A' && p[0] <= L'Z') || (p[0] >= L'a' && p[0] <= L'z')) && p[1] == L':' &&
           p[2] == L'\\' && p.find(L'/') == std::wstring::npos;
}

} // namespace

std::wstring WideOfUtf8(const std::string &s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n > 0 ? (size_t)n : 0, L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

std::string Utf8Of(const std::wstring &w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? (size_t)n : 0, '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

bool HasBrandFields(const CtlMsg &m) { return m.count("brand_name") || m.count("brand_color") || m.count("brand_logo"); }

bool ParsePlatformConfig(const CtlMsg &m, PlatformConfig &out, std::string &err) {
    out = PlatformConfig{};
    if (auto it = m.find("grant_keys"); it != m.end()) {
        out.hasKeys = true;
        const std::string &v = it->second;
        for (size_t pos = 0; !v.empty();) {
            const size_t comma = v.find(',', pos);
            const std::string key = v.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
            if (key.empty()) return err = "grant_keys: an empty key", false;
            out.keys.push_back(key);
            if (out.keys.size() > kMaxGrantKeys) return err = "grant_keys: at most " + std::to_string(kMaxGrantKeys) + " keys", false;
            if (comma == std::string::npos) break;
            pos = comma + 1;
        }
    }
    if (auto it = m.find("device_id"); it != m.end()) {
        out.hasDevice = true;
        if (!it->second.empty()) {
            if (!IsDecimal(it->second)) return err = "device_id must be a number", false;
            out.deviceId = _strtoui64(it->second.c_str(), nullptr, 10);
        }
    }
    if (HasBrandFields(m)) {
        out.hasBrand = true;
        auto get = [&](const char *k) {
            auto f = m.find(k);
            return f == m.end() ? std::string() : f->second;
        };
        const std::string name = get("brand_name"), color = get("brand_color"), logo = get("brand_logo");
        if (name.size() > 1024) return err = "brand_name is too long", false;
        out.brand.name = CleanText(name, kBrandMaxName);
        if (!color.empty()) {
            if (!ParseColor(color, out.brand.color)) return err = "brand_color must be #RRGGBB", false;
            out.brand.hasColor = true;
        }
        if (!logo.empty()) {
            out.brand.logoPath = WideOfUtf8(logo);
            if (!IsDrivePath(out.brand.logoPath)) return err = "brand_logo must be a full path on a drive (C:\\...)", false;
        }
    }
    return true;
}

bool ReadPlatformFile(const std::wstring &path, CtlMsg &out, std::string &err) {
    out.clear();
    std::vector<uint8_t> bytes;
    bool missing = false;
    if (!ReadSmallFile(path, kCtlMaxBytes, bytes, missing, err)) return missing; // none yet = no settings
    std::string buf(bytes.begin(), bytes.end());
    if (buf.find_first_not_of(" \r\n\t") == std::string::npos) return true;
    if (buf.find("\n\n") == std::string::npos && buf.find("\r\n\r\n") == std::string::npos) buf += "\n\n";
    if (CtlParse(buf, out) != 1) return err = "the platform file is unreadable", false;
    return true;
}

bool WritePlatformFile(const std::wstring &path, const CtlMsg &m, std::string &err) {
    const std::string text = CtlEncode(m);
    return WriteAtomically(path, text.data(), text.size(), err);
}

bool LooksLikePicture(const uint8_t *p, size_t n) {
    static const uint8_t png[] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    if (n >= sizeof png && !memcmp(p, png, sizeof png)) return true;
    if (n >= 3 && p[0] == 0xFF && p[1] == 0xD8 && p[2] == 0xFF) return true;
    if (n >= 14 && p[0] == 'B' && p[1] == 'M') return true;
    if (n >= 6 && (!memcmp(p, "GIF87a", 6) || !memcmp(p, "GIF89a", 6))) return true;
    return false;
}

bool CopyLogo(const std::wstring &from, const std::wstring &dir, std::wstring &copy, std::string &err) {
    std::vector<uint8_t> bytes;
    bool missing = false;
    if (!ReadSmallFile(from, kBrandMaxLogoBytes, bytes, missing, err)) return err = "brand_logo: " + err, false;
    if (!LooksLikePicture(bytes.data(), bytes.size())) return err = "brand_logo isn't a PNG, JPEG, BMP or GIF", false;
    uint8_t sum[32];
    if (!BCRYPT_SUCCESS(BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, bytes.data(), (ULONG)bytes.size(), sum, sizeof sum)))
        return err = "brand_logo: SHA-256 failed", false;
    static const wchar_t hex[] = L"0123456789abcdef";
    copy = dir + L"\\logo-";
    for (int i = 0; i < 8; i++) {
        copy += hex[sum[i] >> 4];
        copy += hex[sum[i] & 15];
    }
    std::vector<uint8_t> have;
    std::string ignored;
    if (ReadSmallFile(copy, kBrandMaxLogoBytes, have, missing, ignored) && have == bytes) return true; // copied before
    return WriteAtomically(copy, bytes.data(), bytes.size(), err);
}

void RemoveOtherLogos(const std::wstring &dir, const std::wstring &keep) {
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((dir + L"\\logo-*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        const std::wstring path = dir + L"\\" + fd.cFileName;
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && _wcsicmp(path.c_str(), keep.c_str())) DeleteFileW(path.c_str());
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

} // namespace qr
