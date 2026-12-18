// The MSP's look on the PC's own windows. SPDX-License-Identifier: AGPL-3.0-or-later
#include "qr_brand.h"

#include <wincodec.h>

#include <algorithm>
#include <atomic>
#include <mutex>

namespace qr {
namespace {

std::mutex g_mu;
std::shared_ptr<const Brand> g_brand = std::make_shared<Brand>();
std::atomic<uint64_t> g_version{1};

template <class T> struct Com {
    T *p = nullptr;
    ~Com() {
        if (p) p->Release();
    }
    T **operator&() { return &p; }
    T *operator->() const { return p; }
};

} // namespace

std::wstring CleanText(const std::string &s, size_t maxChars) {
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n > 0 ? (size_t)n : 0, L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    std::wstring out;
    for (size_t i = 0; i < w.size(); i++) {
        const wchar_t c = w[i];
        if (c < 0x20 || c == 0x7F || (c >= 0x80 && c < 0xA0)) continue;              // control characters
        if ((c >= 0x202A && c <= 0x202E) || (c >= 0x2066 && c <= 0x2069)) continue;   // direction overrides
        if (c == 0x200E || c == 0x200F || c == 0x061C) continue;                      // direction marks
        if (out.size() >= maxChars) break;
        // Keep a surrogate pair whole, or neither half (a half on its own is never kept).
        if (c >= 0xD800 && c <= 0xDBFF) {
            if (i + 1 < w.size() && w[i + 1] >= 0xDC00 && w[i + 1] <= 0xDFFF) {
                if (out.size() + 2 <= maxChars) {
                    out += c;
                    out += w[i + 1];
                }
                i++;
            }
            continue;
        }
        if (c >= 0xDC00 && c <= 0xDFFF) continue;
        out += c;
    }
    // No spaces at either end.
    const size_t a = out.find_first_not_of(L' '), b = out.find_last_not_of(L' ');
    return a == std::wstring::npos ? std::wstring() : out.substr(a, b - a + 1);
}

bool ParseColor(const std::string &s, COLORREF &out) {
    if (s.size() != 7 || s[0] != '#') return false;
    unsigned v = 0;
    for (size_t i = 1; i < 7; i++) {
        const char c = s[i];
        const int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (d < 0) return false;
        v = v << 4 | (unsigned)d;
    }
    out = RGB((v >> 16) & 0xFF, (v >> 8) & 0xFF, v & 0xFF);
    return true;
}

std::wstring WhoText(const std::string &tech, const std::string &org) {
    const std::wstring t = CleanText(tech), o = CleanText(org);
    std::wstring who = t.empty() ? L"A technician" : t;
    if (!o.empty()) who += L" from " + o;
    return who;
}

std::wstring OwnUserText(const std::string &name) {
    const std::wstring n = CleanText(name);
    return n.empty() ? L"Someone" : n;
}

std::wstring PrivacyTitle(const std::wstring &mspName, bool technician, const std::string &ownUser) {
    if (!technician) return OwnUserText(ownUser) + L" is using this PC remotely";
    return mspName.empty() ? L"Your technician is working on this PC" : L"Your " + mspName + L" technician is working on this PC";
}

std::wstring PrivacyEscapeHint(bool technician) {
    return technician ? L"To end it now, press Ctrl+Alt+Delete." : L"To end it now and lock this PC, press Ctrl+Alt+Delete.";
}

std::wstring BrandTitle(const Brand &b) { return b.name.empty() ? L"QuicRemote" : b.name; }

void SetBrand(const Brand &b) {
    auto copy = std::make_shared<Brand>(b);
    if (copy->name.size() > kBrandMaxName) copy->name.resize(kBrandMaxName);
    {
        std::lock_guard lock(g_mu);
        g_brand = std::move(copy);
    }
    g_version++;
}

std::shared_ptr<const Brand> CurrentBrand() {
    std::lock_guard lock(g_mu);
    return g_brand;
}

uint64_t BrandVersion() { return g_version; }

BrandLogo::~BrandLogo() {
    if (bmp) DeleteObject(bmp);
}

std::unique_ptr<BrandLogo> LoadBrandLogo(const std::wstring &path, int maxW, int maxH) {
    if (path.empty() || maxW <= 0 || maxH <= 0) return nullptr;
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa) || (fa.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return nullptr;
    if (fa.nFileSizeHigh || fa.nFileSizeLow > kBrandMaxLogoBytes) return nullptr;
    // COM for this thread if nobody set it up (the host holds the MTA, a test may not).
    const HRESULT init = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    std::unique_ptr<BrandLogo> out;
    {
        Com<IWICImagingFactory> f;
        Com<IWICBitmapDecoder> dec;
        Com<IWICBitmapFrameDecode> frame;
        Com<IWICBitmapScaler> scaler;
        Com<IWICFormatConverter> conv;
        UINT w = 0, h = 0;
        if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f))) &&
            SUCCEEDED(f->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)) &&
            SUCCEEDED(dec->GetFrame(0, &frame)) && SUCCEEDED(frame->GetSize(&w, &h)) && w && h && w <= 8192 && h <= 8192) {
            // Down to fit, never up: a small logo stays sharp.
            const double k = std::min({1.0, (double)maxW / w, (double)maxH / h});
            const UINT tw = std::max(1u, (UINT)(w * k + 0.5)), th = std::max(1u, (UINT)(h * k + 0.5));
            BITMAPINFO bi{};
            bi.bmiHeader.biSize = sizeof bi.bmiHeader;
            bi.bmiHeader.biWidth = (LONG)tw;
            bi.bmiHeader.biHeight = -(LONG)th; // top-down
            bi.bmiHeader.biPlanes = 1;
            bi.bmiHeader.biBitCount = 32;
            bi.bmiHeader.biCompression = BI_RGB;
            void *bits = nullptr;
            HBITMAP bmp = nullptr;
            if (SUCCEEDED(f->CreateBitmapScaler(&scaler)) && SUCCEEDED(scaler->Initialize(frame.p, tw, th, WICBitmapInterpolationModeFant)) &&
                SUCCEEDED(f->CreateFormatConverter(&conv)) &&
                SUCCEEDED(conv->Initialize(scaler.p, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.0,
                                           WICBitmapPaletteTypeCustom)) &&
                (bmp = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0)) != nullptr &&
                SUCCEEDED(conv->CopyPixels(nullptr, tw * 4, tw * th * 4, static_cast<BYTE *>(bits)))) {
                out = std::make_unique<BrandLogo>();
                out->bmp = bmp;
                out->w = (int)tw;
                out->h = (int)th;
            } else if (bmp) {
                DeleteObject(bmp);
            }
        }
    }
    if (SUCCEEDED(init)) CoUninitialize();
    return out;
}

void DrawLogo(HDC dc, const BrandLogo &logo, int x, int y) {
    HDC mem = CreateCompatibleDC(dc);
    HGDIOBJ old = SelectObject(mem, logo.bmp);
    BLENDFUNCTION bf{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    AlphaBlend(dc, x, y, logo.w, logo.h, mem, 0, 0, logo.w, logo.h, bf);
    SelectObject(mem, old);
    DeleteDC(mem);
}

int DrawBrandHeader(HDC dc, const RECT &area, const Brand &b, const BrandLogo *logo, HFONT font) {
    if (logo && logo->bmp) {
        DrawLogo(dc, *logo, area.left, area.top + (area.bottom - area.top - logo->h) / 2);
        return area.bottom - area.top;
    }
    const std::wstring name = BrandTitle(b);
    HGDIOBJ old = SelectObject(dc, font);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, GetSysColor(COLOR_WINDOWTEXT)); // the colour is the strip's: a light one would be unreadable here
    RECT r = area;
    DrawTextW(dc, name.c_str(), (int)name.size(), &r, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
    SelectObject(dc, old);
    return area.bottom - area.top;
}

void DrawBrandStrip(HDC dc, const RECT &client, const Brand &b, int width) {
    if (!b.hasColor || width <= 0) return;
    HBRUSH br = CreateSolidBrush(b.color);
    RECT r{client.left, client.top, client.left + width, client.bottom};
    FillRect(dc, &r, br);
    DeleteObject(br);
}

} // namespace qr
