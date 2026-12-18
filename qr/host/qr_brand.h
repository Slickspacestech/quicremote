// The MSP's look on the PC's own windows. SPDX-License-Identifier: AGPL-3.0-or-later
//
// The session notice, the Ask-first prompt and the privacy screen are what the person at the PC
// sees of a remote session, so they carry the brand of the PC's MSP (the one its users know): its
// name in the title bar, its colour as a strip down the left edge and its logo at the top. The
// platform's agent sets it through the service's configure (qr_ctl.h); with none, they say
// QuicRemote. Who is connecting comes from the platform's token instead: the technician and their
// own MSP, which on a shared client isn't the PC's.
#pragma once
#include <windows.h>

#include <cstdint>
#include <memory>
#include <string>

namespace qr {

struct Brand {
    std::wstring name;     // the PC's MSP as its users know it; empty = QuicRemote
    bool hasColor = false; // the strip down the windows' left edge
    COLORREF color = 0;
    std::wstring logoPath; // a PNG, JPEG or BMP (the service's own copy); empty = none
};

constexpr size_t kBrandMaxName = 60; // characters
constexpr uint64_t kBrandMaxLogoBytes = 1u << 20;

// Text the PC's user reads: UTF-8 to UTF-16 without control characters or direction overrides
// (no line breaks, nothing that reorders the sentence around it), at most maxChars characters.
std::wstring CleanText(const std::string &utf8, size_t maxChars = 128);

// "#RRGGBB" (case ignored); false for anything else.
bool ParseColor(const std::string &s, COLORREF &out);

// Who is connecting, as the PC says it: "Jordan Tech from Example IT", "Jordan Tech",
// "A technician from Example IT", "A technician".
std::wstring WhoText(const std::string &tech, const std::string &org);

// The PC's own user, connecting from elsewhere (QR_PERM_OWN_USER): "Jordan Lee", or "Someone".
std::wstring OwnUserText(const std::string &name);

// What the privacy screen says: while a technician has it on, "Your Example IT technician is
// working on this PC" (mspName is the PC's MSP, may be empty); else the PC's own user's
// "Jordan Lee is using this PC remotely".
std::wstring PrivacyTitle(const std::wstring &mspName, bool technician, const std::string &ownUser);

// The privacy screen's last line, for the person at the PC: Ctrl+Alt+Delete ends it (qr_escape.h),
// and when the PC's own user's session ends the PC locks.
std::wstring PrivacyEscapeHint(bool technician);

// The name for title bars: the brand's, else QuicRemote.
std::wstring BrandTitle(const Brand &b);

// This process's brand, read by the windows when they draw. SetBrand bumps the version, so a
// window that is up can tell it changed and redraw.
void SetBrand(const Brand &b);
std::shared_ptr<const Brand> CurrentBrand();
uint64_t BrandVersion();

// A logo ready to draw: a 32-bpp premultiplied top-down DIB, scaled down (never up) to fit
// maxW x maxH with its proportions kept. Null when the file is missing, too big or not a picture.
struct BrandLogo {
    HBITMAP bmp = nullptr;
    int w = 0, h = 0;
    BrandLogo() = default;
    BrandLogo(const BrandLogo &) = delete;
    BrandLogo &operator=(const BrandLogo &) = delete;
    ~BrandLogo();
};
std::unique_ptr<BrandLogo> LoadBrandLogo(const std::wstring &path, int maxW, int maxH);

// Draws a logo with its transparency at (x, y).
void DrawLogo(HDC dc, const BrandLogo &logo, int x, int y);

// A window's header: the logo at the top left of area, or the brand's name in font when there's
// no logo. Returns the header's height.
int DrawBrandHeader(HDC dc, const RECT &area, const Brand &b, const BrandLogo *logo, HFONT font);

// The colour strip down a window's left edge (nothing without a colour).
void DrawBrandStrip(HDC dc, const RECT &client, const Brand &b, int width);

} // namespace qr
