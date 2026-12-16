// The platform's settings for a PC (qr_platform.h) and the brand they carry (qr_brand.h).
// SPDX-License-Identifier: AGPL-3.0-or-later
#include "qr_platform.h"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#define CHECK(c)                                                                \
    do {                                                                        \
        if (!(c)) {                                                             \
            std::fprintf(stderr, "%s:%d: CHECK(%s)\n", __FILE__, __LINE__, #c); \
            std::exit(1);                                                       \
        }                                                                       \
    } while (0)

using namespace qr;

namespace {

// 40 x 20: the left half opaque (208, 32, 48), the right half transparent.
const uint8_t kPng[] = {
    0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d, 0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x28, 0x00,
    0x00, 0x00, 0x14, 0x08, 0x06, 0x00, 0x00, 0x00, 0xff, 0x46, 0x7f, 0xbb, 0x00, 0x00, 0x00, 0x2f, 0x49, 0x44, 0x41, 0x54, 0x78,
    0xda, 0x63, 0xb8, 0xa0, 0x60, 0xf0, 0x9f, 0x9a, 0x98, 0x81, 0xda, 0x60, 0xd4, 0x81, 0xa3, 0x0e, 0x1c, 0x75, 0xe0, 0xa8, 0x03,
    0x47, 0x1d, 0x38, 0xea, 0xc0, 0x51, 0x07, 0x8e, 0x3a, 0x70, 0xd4, 0x81, 0xa3, 0x0e, 0x1c, 0x75, 0xe0, 0x70, 0x76, 0x20, 0x00,
    0x44, 0x3f, 0x50, 0x9e, 0x28, 0x58, 0xbe, 0x3b, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4e, 0x44, 0xae, 0x42, 0x60, 0x82};

const std::string kKey(130, 'a');

bool Parse(const CtlMsg &m, PlatformConfig &c) {
    std::string err;
    return ParsePlatformConfig(m, c, err);
}

void WriteBytes(const std::wstring &path, const void *p, size_t n) {
    FILE *f = nullptr;
    CHECK(_wfopen_s(&f, path.c_str(), L"wb") == 0 && f);
    CHECK(fwrite(p, 1, n, f) == n);
    fclose(f);
}

int CountLogos(const std::wstring &dir) {
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((dir + L"\\logo-*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    int n = 0;
    do n++;
    while (FindNextFileW(h, &fd));
    FindClose(h);
    return n;
}

void TestParse() {
    PlatformConfig c;
    CHECK(Parse({}, c) && !c.hasKeys && !c.hasDevice && !c.hasBrand);

    CHECK(Parse({{"grant_keys", kKey + "," + kKey}}, c) && c.hasKeys && c.keys.size() == 2 && c.keys[1] == kKey);
    CHECK(Parse({{"grant_keys", ""}}, c) && c.hasKeys && c.keys.empty()); // none: unmanaged
    CHECK(!Parse({{"grant_keys", kKey + ",," + kKey}}, c));
    CHECK(!Parse({{"grant_keys", kKey + ","}}, c));
    CHECK(!Parse({{"grant_keys", "a,b,c,d,e"}}, c)); // more than 4

    CHECK(Parse({{"device_id", "228"}}, c) && c.hasDevice && c.deviceId == 228);
    CHECK(Parse({{"device_id", ""}}, c) && c.hasDevice && c.deviceId == 0);
    CHECK(Parse({{"device_id", "18446744073709551615"}}, c) && c.deviceId == 18446744073709551615ull);
    CHECK(!Parse({{"device_id", "18446744073709551616"}}, c));
    CHECK(!Parse({{"device_id", "-1"}}, c));
    CHECK(!Parse({{"device_id", "12a"}}, c));

    // The brand goes together: any field = the whole brand, the missing parts none.
    CHECK(Parse({{"brand_color", "#1A2b3C"}}, c) && c.hasBrand && c.brand.name.empty() && c.brand.hasColor &&
          c.brand.color == RGB(0x1A, 0x2B, 0x3C) && c.brand.logoPath.empty());
    CHECK(!Parse({{"brand_color", "#12345"}}, c));
    CHECK(!Parse({{"brand_color", "red"}}, c));
    CHECK(Parse({{"brand_name", "Exam\xE2\x80\xAEple IT\r\n"}}, c) && c.brand.name == L"Example IT" && !c.brand.hasColor);
    CHECK(Parse({{"brand_name", std::string(200, 'x')}}, c) && c.brand.name.size() == kBrandMaxName);
    CHECK(!Parse({{"brand_name", std::string(2000, 'x')}}, c));
    CHECK(Parse({{"brand_logo", "C:\\ProgramData\\Agent\\branding\\logo.png"}}, c) &&
          c.brand.logoPath == L"C:\\ProgramData\\Agent\\branding\\logo.png");
    CHECK(!Parse({{"brand_logo", "logo.png"}}, c));
    CHECK(!Parse({{"brand_logo", "\\\\server\\share\\logo.png"}}, c));
    CHECK(!Parse({{"brand_logo", "\\\\?\\C:\\logo.png"}}, c));
    CHECK(!Parse({{"brand_logo", "C:/logo.png"}}, c));
    CHECK(HasBrandFields({{"brand_logo", ""}}) && !HasBrandFields({{"device_id", "1"}}));
}

void TestBrandText() {
    CHECK(WhoText("Jordan Tech", "Example IT") == L"Jordan Tech from Example IT");
    CHECK(WhoText("Jordan Tech", "") == L"Jordan Tech");
    CHECK(WhoText("", "Example IT") == L"A technician from Example IT");
    CHECK(WhoText(" \r\n", "\xE2\x81\xA6") == L"A technician");
    Brand b;
    CHECK(BrandTitle(b) == L"QuicRemote");
    b.name = L"Example IT";
    CHECK(BrandTitle(b) == L"Example IT");
    // A pair is kept whole or dropped: 3 characters' room, then a pair that needs 2 more.
    CHECK(CleanText("ab\xF0\x9F\x98\x80", 3) == L"ab");
    CHECK(CleanText("ab\xF0\x9F\x98\x80", 4) == L"ab\xD83D\xDE00");
}

void TestFiles(const std::wstring &dir) {
    std::string err;
    CtlMsg m;
    const std::wstring file = dir + L"\\platform.txt";
    CHECK(ReadPlatformFile(file, m, err) && m.empty()); // not there yet: no settings
    const CtlMsg want = {{"grant_keys", kKey}, {"device_id", "228"}, {"brand_name", "Zo\xC3\xAB's IT"}, {"brand_color", "#123456"}};
    CHECK(WritePlatformFile(file, want, err));
    CHECK(ReadPlatformFile(file, m, err) && m == want);
    CHECK(GetFileAttributesW((file + L".tmp").c_str()) == INVALID_FILE_ATTRIBUTES);
    const char crlf[] = "device_id=7\r\nbrand_name=X\r\n";
    WriteBytes(file, crlf, sizeof crlf - 1);
    CHECK(ReadPlatformFile(file, m, err) && m.size() == 2 && m["device_id"] == "7");
    const char bad[] = "not a line\n\n";
    WriteBytes(file, bad, sizeof bad - 1);
    CHECK(!ReadPlatformFile(file, m, err));
    WriteBytes(file, "", 0);
    CHECK(ReadPlatformFile(file, m, err) && m.empty());
}

void TestLogos(const std::wstring &dir) {
    CHECK(LooksLikePicture(kPng, sizeof kPng));
    const uint8_t jpeg[] = {0xFF, 0xD8, 0xFF, 0xE0}, gif[] = {'G', 'I', 'F', '8', '9', 'a'}, text[] = {'<', 's', 'v', 'g'};
    CHECK(LooksLikePicture(jpeg, sizeof jpeg) && LooksLikePicture(gif, sizeof gif) && !LooksLikePicture(text, sizeof text));
    CHECK(!LooksLikePicture(kPng, 4));

    std::string err;
    const std::wstring src = dir + L"\\agent-logo.png", data = dir + L"\\data";
    CHECK(CreateDirectoryW(data.c_str(), nullptr));
    WriteBytes(src, kPng, sizeof kPng);
    std::wstring copy, again;
    CHECK(CopyLogo(src, data, copy, err));
    CHECK(copy.rfind(data + L"\\logo-", 0) == 0 && copy.size() == data.size() + 6 + 16);
    CHECK(CopyLogo(src, data, again, err) && again == copy && CountLogos(data) == 1); // the same logo: the same copy

    // The copy is drawn as it was, at its size or smaller, never larger.
    auto logo = LoadBrandLogo(copy, 400, 400);
    CHECK(logo && logo->w == 40 && logo->h == 20);
    DIBSECTION ds{};
    CHECK(GetObjectW(logo->bmp, sizeof ds, &ds) == sizeof ds && ds.dsBm.bmBits);
    const uint8_t *px = static_cast<const uint8_t *>(ds.dsBm.bmBits);
    CHECK(px[0] == 48 && px[1] == 32 && px[2] == 208 && px[3] == 255); // BGRA, premultiplied (opaque)
    CHECK(px[39 * 4 + 3] == 0);                                          // transparent
    auto small = LoadBrandLogo(copy, 20, 20);
    CHECK(small && small->w == 20 && small->h == 10);
    CHECK(!LoadBrandLogo(dir + L"\\missing.png", 100, 100));
    CHECK(!LoadBrandLogo(src, 0, 100));

    // A new logo is a new copy; the old one goes when told.
    std::vector<uint8_t> other(kPng, kPng + sizeof kPng);
    other.push_back(0); // trailing bytes after IEND: a different file, still a PNG
    WriteBytes(src, other.data(), other.size());
    std::wstring second;
    CHECK(CopyLogo(src, data, second, err) && second != copy && CountLogos(data) == 2);
    RemoveOtherLogos(data, second);
    CHECK(CountLogos(data) == 1 && GetFileAttributesW(second.c_str()) != INVALID_FILE_ATTRIBUTES);
    RemoveOtherLogos(data, L"");
    CHECK(CountLogos(data) == 0);

    // Not a picture, too big, not there: refused, nothing copied.
    WriteBytes(src, text, sizeof text);
    CHECK(!CopyLogo(src, data, copy, err) && err.find("PNG") != std::string::npos);
    std::vector<uint8_t> big(kPng, kPng + sizeof kPng);
    big.resize(kBrandMaxLogoBytes + 1);
    WriteBytes(src, big.data(), big.size());
    CHECK(!CopyLogo(src, data, copy, err));
    CHECK(!CopyLogo(dir + L"\\missing.png", data, copy, err));
    CHECK(!CopyLogo(dir, data, copy, err)); // a folder
    CHECK(CountLogos(data) == 0);
}

void RemoveTree(const std::wstring &dir) {
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            const std::wstring name = fd.cFileName;
            if (name == L"." || name == L"..") continue;
            const std::wstring path = dir + L"\\" + name;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) RemoveTree(path);
            else DeleteFileW(path.c_str());
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryW(dir.c_str());
}

} // namespace

int main() {
    wchar_t tmp[MAX_PATH];
    CHECK(GetTempPathW(MAX_PATH, tmp));
    const std::wstring dir = std::wstring(tmp) + L"qr_test_platform_" + std::to_wstring(GetCurrentProcessId());
    CHECK(CreateDirectoryW(dir.c_str(), nullptr));
    TestParse();
    TestBrandText();
    TestFiles(dir);
    TestLogos(dir);
    RemoveTree(dir);
    std::printf("test_platform: ok\n");
    return 0;
}
