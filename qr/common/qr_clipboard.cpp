// Clipboard sharing: see qr_clipboard.h.
// SPDX-License-Identifier: AGPL-3.0-or-later
#include "qr_clipboard.h"

#include "qr_wire.h"

#include <objidl.h>
#include <shlwapi.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <cstdio>
#include <cstring>

using Microsoft::WRL::ComPtr;

namespace qr {
namespace {

constexpr UINT kMsgApply = WM_APP + 1;
constexpr UINT kMsgSendNow = WM_APP + 2;
constexpr UINT_PTR kDebounceTimer = 1;
// Programs often write the clipboard in several steps (empty, text, then more formats): wait
// until it has been still this long before reading it.
constexpr UINT kDebounceMs = 150;
// The biggest picture put on the clipboard: 8K is 33 million pixels.
constexpr uint64_t kMaxPixels = 64ull << 20;

uint64_t Hash(uint64_t format, const uint8_t *p, size_t n) {
    uint64_t h = 1469598103934665603ull ^ format; // FNV-1a
    for (size_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h ^ n;
}

// Another program may hold the clipboard for a moment.
bool OpenClipboardRetry(HWND h) {
    for (int i = 0; i < 20; i++) {
        if (OpenClipboard(h)) return true;
        Sleep(10);
    }
    return false;
}

UINT PngFormat() {
    static const UINT f = RegisterClipboardFormatW(L"PNG");
    return f;
}

bool Utf16ToUtf8(const wchar_t *w, size_t n, std::vector<uint8_t> &out) {
    out.clear();
    if (n == 0) return true;
    int len = WideCharToMultiByte(CP_UTF8, 0, w, (int)n, nullptr, 0, nullptr, nullptr);
    if (len <= 0) return false;
    out.resize((size_t)len);
    WideCharToMultiByte(CP_UTF8, 0, w, (int)n, (char *)out.data(), len, nullptr, nullptr);
    return true;
}

// A copied bitmap as PNG. Alpha is ignored: a bitmap's alpha is usually unset, which would make
// the whole picture transparent.
bool EncodePng(IWICImagingFactory *wic, HBITMAP bmp, std::vector<uint8_t> &out) {
    ComPtr<IWICBitmap> src;
    if (FAILED(wic->CreateBitmapFromHBITMAP(bmp, nullptr, WICBitmapIgnoreAlpha, &src))) return false;
    UINT w = 0, h = 0;
    src->GetSize(&w, &h);
    if (!w || !h || (uint64_t)w * h > kMaxPixels) return false;
    ComPtr<IStream> stream;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &stream))) return false;
    ComPtr<IWICBitmapEncoder> enc;
    ComPtr<IWICBitmapFrameEncode> frame;
    if (FAILED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) || FAILED(enc->Initialize(stream.Get(), WICBitmapEncoderNoCache)) ||
        FAILED(enc->CreateNewFrame(&frame, nullptr)) || FAILED(frame->Initialize(nullptr)) || FAILED(frame->SetSize(w, h)))
        return false;
    WICPixelFormatGUID fmt = GUID_WICPixelFormat24bppBGR;
    if (FAILED(frame->SetPixelFormat(&fmt)) || FAILED(frame->WriteSource(src.Get(), nullptr)) || FAILED(frame->Commit()) ||
        FAILED(enc->Commit()))
        return false;
    STATSTG st{};
    if (FAILED(stream->Stat(&st, STATFLAG_NONAME)) || st.cbSize.QuadPart > ClipboardSync::kMaxBytes) return false;
    out.resize((size_t)st.cbSize.QuadPart);
    LARGE_INTEGER zero{};
    ULONG got = 0;
    if (FAILED(stream->Seek(zero, STREAM_SEEK_SET, nullptr)) || FAILED(stream->Read(out.data(), (ULONG)out.size(), &got)) ||
        got != out.size())
        return false;
    return true;
}

// A PNG as a bottom-up 32-bit CF_DIB, for programs that don't read PNG from the clipboard.
HGLOBAL PngToDib(IWICImagingFactory *wic, const uint8_t *p, size_t n, UINT &w, UINT &h) {
    ComPtr<IStream> stream;
    stream.Attach(SHCreateMemStream(p, (UINT)n));
    if (!stream) return nullptr;
    ComPtr<IWICBitmapDecoder> dec;
    ComPtr<IWICBitmapFrameDecode> frame;
    ComPtr<IWICFormatConverter> conv;
    if (FAILED(wic->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &dec)) ||
        FAILED(dec->GetFrame(0, &frame)) || FAILED(frame->GetSize(&w, &h)) || !w || !h || (uint64_t)w * h > kMaxPixels ||
        FAILED(wic->CreateFormatConverter(&conv)) ||
        FAILED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)))
        return nullptr;
    const size_t stride = (size_t)w * 4, bits = stride * h;
    std::vector<uint8_t> px(bits);
    if (FAILED(conv->CopyPixels(nullptr, (UINT)stride, (UINT)bits, px.data()))) return nullptr;
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, sizeof(BITMAPINFOHEADER) + bits);
    if (!g) return nullptr;
    auto *bi = (BITMAPINFOHEADER *)GlobalLock(g);
    memset(bi, 0, sizeof *bi);
    bi->biSize = sizeof *bi;
    bi->biWidth = (LONG)w;
    bi->biHeight = (LONG)h; // bottom-up, what most programs expect
    bi->biPlanes = 1;
    bi->biBitCount = 32;
    bi->biCompression = BI_RGB;
    bi->biSizeImage = (DWORD)bits;
    uint8_t *dst = (uint8_t *)(bi + 1);
    for (UINT y = 0; y < h; y++) memcpy(dst + (size_t)(h - 1 - y) * stride, px.data() + (size_t)y * stride, stride);
    GlobalUnlock(g);
    return g;
}

HGLOBAL Copy(const void *p, size_t n) {
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, n ? n : 1);
    if (!g) return nullptr;
    if (n) {
        memcpy(GlobalLock(g), p, n);
        GlobalUnlock(g);
    }
    return g;
}

std::string Size(size_t n) {
    char buf[32];
    if (n >= (1u << 20)) std::snprintf(buf, sizeof buf, "%.1f MB", n / 1048576.0);
    else if (n >= 1024) std::snprintf(buf, sizeof buf, "%.0f KB", n / 1024.0);
    else std::snprintf(buf, sizeof buf, "%zu bytes", n);
    return buf;
}

} // namespace

ClipboardSync::ClipboardSync(Send send, Notify notify, std::string peer, bool log)
    : send_(std::move(send)), notify_(std::move(notify)), peer_(std::move(peer)), log_(log) {
    thread_ = std::thread([this] { run(); });
    std::unique_lock lock(mu_);
    started_.wait(lock, [this] { return up_; });
}

ClipboardSync::~ClipboardSync() {
    if (HWND h = hwnd_.load()) PostMessageW(h, WM_CLOSE, 0, 0);
    if (thread_.joinable()) thread_.join();
}

void ClipboardSync::say(const std::string &s) {
    if (log_) {
        std::printf("clipboard: %s\n", s.c_str());
        std::fflush(stdout);
    }
    if (notify_) notify_(s);
}

void ClipboardSync::Apply(uint64_t id, uint64_t format, const uint8_t *data, size_t len) {
    if (!enabled_ || (format != QR_CLIP_TEXT && format != QR_CLIP_PNG) || len > kMaxBytes) return;
    HWND h;
    {
        std::lock_guard lock(mu_);
        if (id <= lastAppliedId_) return; // an older change that finished late
        lastAppliedId_ = id;
        pending_.id = id;
        pending_.format = format;
        pending_.data.assign(data, data + len);
        pending_.set = true;
        h = hwnd_.load();
    }
    if (h) PostMessageW(h, kMsgApply, 0, 0);
}

void ClipboardSync::SendCurrent() {
    if (HWND h = hwnd_.load()) PostMessageW(h, kMsgSendNow, 0, 0);
}

LRESULT CALLBACK ClipboardSync::WndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) {
        SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)((CREATESTRUCTW *)lp)->lpCreateParams);
        return DefWindowProcW(h, msg, wp, lp);
    }
    auto *self = (ClipboardSync *)GetWindowLongPtrW(h, GWLP_USERDATA);
    switch (msg) {
    case WM_CLIPBOARDUPDATE:
        SetTimer(h, kDebounceTimer, kDebounceMs, nullptr);
        return 0;
    case WM_TIMER:
        if (wp == kDebounceTimer) {
            KillTimer(h, kDebounceTimer);
            if (self) self->readAndSend(false);
        }
        return 0;
    case kMsgSendNow:
        if (self) self->readAndSend(true);
        return 0;
    case kMsgApply:
        if (self) self->applyPending();
        return 0;
    case WM_CLOSE:
        RemoveClipboardFormatListener(h);
        DestroyWindow(h);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(h, msg, wp, lp);
    }
}

void ClipboardSync::run() {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    static const wchar_t kClass[] = L"QuicRemoteClipboard";
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof wc;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = kClass;
    RegisterClassExW(&wc); // fails harmlessly when a second instance registers it again
    HWND h = CreateWindowExW(0, kClass, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, this);
    if (h && !AddClipboardFormatListener(h)) {
        DestroyWindow(h);
        h = nullptr;
    }
    {
        std::lock_guard lock(mu_);
        hwnd_ = h;
        up_ = true;
    }
    started_.notify_all();
    if (!h) {
        say("not available (no clipboard listener)");
        CoUninitialize();
        return;
    }
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) DispatchMessageW(&msg);
    hwnd_ = nullptr;
    CoUninitialize();
}

void ClipboardSync::readAndSend(bool force) {
    if (!enabled_) return;
    const DWORD seq = GetClipboardSequenceNumber();
    if (!force && seq == appliedSeq_) return; // our own write
    HWND h = hwnd_.load();
    if (!OpenClipboardRetry(h)) return;
    std::vector<uint8_t> data;
    uint64_t format = 0;
    std::string what;
    if (HANDLE g = GetClipboardData(CF_UNICODETEXT)) {
        if (const auto *w = (const wchar_t *)GlobalLock(g)) {
            const size_t n = wcsnlen(w, GlobalSize(g) / sizeof(wchar_t));
            if (n <= kMaxBytes && Utf16ToUtf8(w, n, data)) format = QR_CLIP_TEXT;
            GlobalUnlock(g);
        }
        what = "text";
    } else if (HANDLE p = IsClipboardFormatAvailable(PngFormat()) ? GetClipboardData(PngFormat()) : nullptr) {
        if (const void *b = GlobalLock(p)) {
            const size_t n = GlobalSize(p);
            if (n <= kMaxBytes) {
                data.assign((const uint8_t *)b, (const uint8_t *)b + n);
                format = QR_CLIP_PNG;
            }
            GlobalUnlock(p);
        }
        what = "picture";
    } else if (HBITMAP bmp = IsClipboardFormatAvailable(CF_BITMAP) ? (HBITMAP)GetClipboardData(CF_BITMAP) : nullptr) {
        ComPtr<IWICImagingFactory> wic;
        if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) &&
            EncodePng(wic.Get(), bmp, data))
            format = QR_CLIP_PNG;
        what = "picture";
    }
    CloseClipboard();
    if (!format) {
        if (!what.empty()) say("the copied " + what + " is too big to share (15 MB at most)");
        return; // nothing we share (files, or an empty clipboard)
    }
    if (data.size() > kMaxBytes) {
        say("the copied " + what + " is too big to share (15 MB at most)");
        return;
    }
    const uint64_t hash = Hash(format, data.data(), data.size());
    if (!force && hash == lastHash_) return; // what the other side already has
    lastHash_ = hash;
    const uint64_t id = nextId_++;
    if (log_) {
        std::printf("clipboard: sending %s, %s\n", what.c_str(), Size(data.size()).c_str());
        std::fflush(stdout);
    }
    send_(id, format, data);
}

void ClipboardSync::applyPending() {
    Pending p;
    {
        std::lock_guard lock(mu_);
        if (!pending_.set) return;
        p = std::move(pending_);
        pending_ = Pending{};
    }
    if (!enabled_) return;
    HGLOBAL main = nullptr, dib = nullptr;
    UINT mainFormat = 0, w = 0, h = 0;
    if (p.format == QR_CLIP_TEXT) {
        int n = p.data.empty() ? 0
                               : MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)p.data.data(), (int)p.data.size(), nullptr, 0);
        if (!p.data.empty() && n <= 0) return; // not UTF-8
        main = GlobalAlloc(GMEM_MOVEABLE, ((size_t)n + 1) * sizeof(wchar_t));
        if (!main) return;
        auto *wbuf = (wchar_t *)GlobalLock(main);
        if (n) MultiByteToWideChar(CP_UTF8, 0, (const char *)p.data.data(), (int)p.data.size(), wbuf, n);
        wbuf[n] = 0;
        GlobalUnlock(main);
        mainFormat = CF_UNICODETEXT;
    } else {
        ComPtr<IWICImagingFactory> wic;
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) return;
        dib = PngToDib(wic.Get(), p.data.data(), p.data.size(), w, h);
        if (!dib) {
            say("a picture copied on " + peer_ + " could not be read");
            return;
        }
        main = Copy(p.data.data(), p.data.size());
        mainFormat = PngFormat();
    }
    if (!main || !OpenClipboardRetry(hwnd_.load())) {
        if (main) GlobalFree(main);
        if (dib) GlobalFree(dib);
        say("the clipboard is busy: what was copied on " + peer_ + " was not taken");
        return;
    }
    EmptyClipboard();
    if (!SetClipboardData(mainFormat, main)) GlobalFree(main);
    if (dib && !SetClipboardData(CF_DIB, dib)) GlobalFree(dib);
    CloseClipboard();
    appliedSeq_ = GetClipboardSequenceNumber();
    lastHash_ = Hash(p.format, p.data.data(), p.data.size());
    if (p.format == QR_CLIP_TEXT) {
        say("text copied on " + peer_ + " (" + Size(p.data.size()) + ")");
    } else {
        char buf[64];
        std::snprintf(buf, sizeof buf, " (%ux%u)", w, h);
        say("picture copied on " + peer_ + buf);
    }
}

} // namespace qr
