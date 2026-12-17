// Frame sources for the QuicRemote host. SPDX-License-Identifier: AGPL-3.0-or-later
//
// A source hands the sender NV12 frames on a D3D11 device, with the time each was taken:
//   - DesktopSource: one monitor, through upstream's capture (windows/host/media).
//   - SyntheticSource: an office-work scene (typing, scrolling, idle) drawn with Direct2D,
//     with the timestamp barcode in a corner. Repeatable, needs no desktop, and lets the
//     viewer measure capture-to-screen delay from the picture itself.
#pragma once
#include "media/Desktop.h"

#include <cstdint>
#include <memory>
#include <string>

namespace qr {

struct SourceFrame {
    ID3D11Texture2D *nv12 = nullptr;     // GPU frame, or
    const uint8_t *nv12Data = nullptr;   // a software-captured one (width * height * 3 / 2 bytes)
    uint64_t captureUs = 0;              // NowUs() when the picture was taken
};

enum class SourceResult { Frame, NoChange, Recreate, Error };

class FrameSource {
public:
    virtual ~FrameSource() = default;
    virtual ID3D11Device *Device() const = 0;
    virtual UINT Vendor() const = 0;
    virtual int Width() const = 0;  // of the pictures it makes
    virtual int Height() const = 0;
    // The display's own size: Width/Height when the pictures aren't scaled down (qr_ladder.h).
    virtual int NativeWidth() const { return Width(); }
    virtual int NativeHeight() const { return Height(); }
    virtual const char *Name() const = 0;
    // Waits up to timeoutMs. Frame: out holds a new picture. NoChange: out still holds the last
    // one (re-encoding it is fine). Recreate: open the source again (mode change, desktop switch).
    virtual SourceResult Next(unsigned timeoutMs, SourceFrame &out, std::string &err) = 0;
    // Draw the next GPU pictures straight into this NV12 texture (the encoder's input, see
    // tv::Encoder::inputTarget), saving a full-frame copy; nullptr = the source's own texture.
    // A texture the source can't use is ignored. The frame's nv12 says where a picture went.
    virtual void SetTarget(ID3D11Texture2D *) {}
    // Draw the PC's mouse pointer into the picture, from the next one on. A viewer that shows
    // its own pointer turns it off: the picture then doesn't change (or get encoded) for every
    // move, and the technician isn't chasing a second pointer a round trip behind their own.
    virtual void SetShowCursor(bool) {}
    // The PC's pointer as of the last Next: a CSS cursor name, or null when not known.
    virtual const char *CursorShape() const { return nullptr; }
    virtual bool CursorVisible() const { return true; }
    // The pointer was on this source's display at the last Next. With several displays streaming,
    // only that one reports the shape (another display's capture may still hold an older one).
    virtual bool CursorHere() const { return true; }
};

struct DisplayInfo {
    uint64_t id = 0; // 1-based index into tv::displays()
    tv::Display display;
};

// Monitors, in tv::displays() order, numbered from 1.
bool ListDisplays(std::vector<DisplayInfo> &out, std::string &err);

// scalePct: the pictures at that percent of the display's size (qr_ladder.h ScaledSize), scaled
// in the capture's colour pass; 100 = as the display is.
std::unique_ptr<FrameSource> OpenDesktopSource(const tv::Display &display, std::string &err, int scalePct = 100);

// Picks the encoder for each display's adapter and size on a background thread, so the first
// viewer's picture doesn't wait while upstream opens every candidate and measures it on 16
// frames (it keeps the choice for the process). Each adapter and size once per process.
// ladderSizes: also the smaller sizes qr_ladder.h may step down to, so a step costs no pick.
void WarmEncoders(const std::vector<DisplayInfo> &displays, int fps, int vbvFrames, bool ladderSizes, bool hevc = false);

struct SyntheticOptions {
    int width = 1920, height = 1080; // the scene's size (the "display")
    int scalePct = 100;              // pictures at this percent of it, scaled as the desktop's are
    int fps = 60;          // how often the scene is redrawn
    bool stamp = true;     // timestamp barcode bottom-left (it changes every frame)
    bool blink = true;     // the caret blinks while idle (false: the idle seconds are still)
    int stampCell = 12;
    unsigned vendor = 0;   // the first GPU of this PCI vendor (0x10DE, 0x1002, 0x8086); 0: the first GPU
};
std::unique_ptr<FrameSource> OpenSyntheticSource(const SyntheticOptions &o, std::string &err);

} // namespace qr
