// Frame sources for the QuicRemote host. SPDX-License-Identifier: AGPL-3.0-or-later
#include "qr_source.h"

#include "qr_ladder.h"

#include "qr_encoder_probe.h"
#include "qr_quic.h"
#include "qr_stamp.h"
#include "qr_video_encoder.h"

#include "media/Encoder.h"

#include <mfapi.h>

#include <d2d1.h>
#include <d3d10.h>
#include <d3d11_1.h>
#include <dwrite.h>
#include <dxgi1_6.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <map>
#include <set>
#include <mutex>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

namespace qr {
using Microsoft::WRL::ComPtr;

static std::string hr_text(const char *what, HRESULT hr) {
    char buf[128];
    wsprintfA(buf, "%s failed (0x%08lx)", what, (unsigned long)hr);
    return buf;
}

bool ListDisplays(std::vector<DisplayInfo> &out, std::string &err) {
    out.clear();
    auto list = tv::displays(&err);
    for (size_t i = 0; i < list.size(); i++) out.push_back({(uint64_t)i + 1, list[i]});
    return !out.empty() || err.empty();
}

// ------------------------------------------------------------------ desktop

namespace {

// How long a display on software capture waits between tries of the hardware path. Upstream
// falls back to GDI for good once DuplicateOutput is refused, and as SYSTEM it is refused on a
// locked session (E_ACCESSDENIED) but works again after the unlock: without a retry the
// service stayed on GDI, ~10 pictures a second on the software encoder, until the viewer
// reconnected. A try only counts when a picture comes out (a locked PC's second monitor accepts
// DuplicateOutput but never delivers a frame, and upstream then drops to GDI again mid-capture).
// Each reopen a try caused doubles the wait (per display, kept across reopens) until hardware
// capture has run for 30 s, so a path that only half works can't make the sender reopen every
// two seconds.
std::mutex g_probeMu;
std::map<std::wstring, uint64_t> g_probeEveryUs; // display name -> current interval, 0 = first
constexpr uint64_t kProbeFirstUs = 2000000, kProbeMaxUs = 64000000, kHardwareProvenUs = 30000000;

uint64_t ProbeEvery(const std::wstring &name) {
    std::lock_guard lock(g_probeMu);
    return std::max(kProbeFirstUs, g_probeEveryUs[name]);
}

class DesktopSource final : public FrameSource {
public:
    std::unique_ptr<tv::Desktop> desk;
    UINT vendor = 0;
    SourceFrame last;
    bool showCursor = true, cursorVisible = true, cursorHere = true;
    RECT bounds{};
    std::wstring name;
    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<IDXGIOutput1> output;
    ComPtr<ID3D11Device> probeDev; // made on the first try, kept for the next ones
    uint64_t openUs = 0, nextProbeUs = 0;
    bool probeDisabled = false, softwareAtOpen = false, hardwareProven = false;
    // Software (GDI) pictures copied to the GPU, so the hardware encoder still takes them: the
    // lock screen and UAC otherwise cost the software encoder more than a core.
    ComPtr<ID3D11Device> upDev;
    ComPtr<ID3D11DeviceContext> upCtx;
    ComPtr<ID3D11Texture2D> upStage, upTex;
    bool upDisabled = false;

    void uploadOff(const char *what, HRESULT hr) {
        upDisabled = true;
        upTex.Reset();
        upStage.Reset();
        std::fprintf(stderr, "capture: %ls software pictures stay on the CPU (%s 0x%08lx)\n", name.c_str(), what, (unsigned long)hr);
    }

    // The NV12 bytes (pitch = width, the UV plane right after the Y plane) as a GPU texture, or
    // nullptr to encode them on the CPU as before.
    ID3D11Texture2D *upload(const uint8_t *nv12) {
        if (upDisabled || !nv12) return nullptr;
        const int w = desk->width(), h = desk->height();
        if (w < 2 || h < 2 || (w & 1) || (h & 1)) return uploadOff("odd size", E_INVALIDARG), nullptr;
        HRESULT hr = S_OK;
        if (!upDev) {
            hr = D3D11CreateDevice(adapter.Get(), adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                   D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
                                   &upDev, nullptr, &upCtx);
            if (FAILED(hr)) return uploadOff("device", hr), nullptr;
            ComPtr<ID3D10Multithread> guard;
            if (SUCCEEDED(upCtx.As(&guard))) guard->SetMultithreadProtected(TRUE);
        }
        D3D11_TEXTURE2D_DESC have{};
        if (upTex) upTex->GetDesc(&have);
        if (!upTex || have.Width != (UINT)w || have.Height != (UINT)h) {
            upTex.Reset();
            upStage.Reset();
            D3D11_TEXTURE2D_DESC d{};
            d.Width = (UINT)w;
            d.Height = (UINT)h;
            d.MipLevels = d.ArraySize = d.SampleDesc.Count = 1;
            d.Format = DXGI_FORMAT_NV12;
            d.Usage = D3D11_USAGE_STAGING;
            d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            if (FAILED(hr = upDev->CreateTexture2D(&d, nullptr, &upStage))) return uploadOff("staging texture", hr), nullptr;
            d.Usage = D3D11_USAGE_DEFAULT;
            d.CPUAccessFlags = 0;
            d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE; // as upstream's own NV12 surface
            if (FAILED(hr = upDev->CreateTexture2D(&d, nullptr, &upTex))) {
                d.BindFlags = D3D11_BIND_RENDER_TARGET;
                if (FAILED(hr = upDev->CreateTexture2D(&d, nullptr, &upTex))) return uploadOff("texture", hr), nullptr;
            }
            std::fprintf(stderr, "capture: %ls software pictures go to the GPU encoder (%dx%d)\n", name.c_str(), w, h);
        }
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(hr = upCtx->Map(upStage.Get(), 0, D3D11_MAP_WRITE, 0, &m))) return uploadOff("map", hr), nullptr;
        auto *dst = static_cast<uint8_t *>(m.pData);
        for (int y = 0; y < h; y++) std::memcpy(dst + (size_t)y * m.RowPitch, nv12 + (size_t)y * w, (size_t)w);
        dst += (size_t)m.RowPitch * h; // the UV plane follows the Y plane at the same pitch
        nv12 += (size_t)w * h;
        for (int y = 0; y < h / 2; y++) std::memcpy(dst + (size_t)y * m.RowPitch, nv12 + (size_t)y * w, (size_t)w);
        upCtx->Unmap(upStage.Get(), 0);
        upCtx->CopyResource(upTex.Get(), upStage.Get());
        return upTex.Get();
    }

    // Would the hardware path give a picture now? Cheap while DuplicateOutput is still refused
    // (the device is made once); otherwise at most a 30 ms wait for the first frame.
    bool hardwareBack() {
        if (probeDisabled || !output) return false;
        HRESULT hr = S_OK;
        if (!probeDev) {
            hr = D3D11CreateDevice(adapter.Get(), adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                                   D3D11_SDK_VERSION, &probeDev, nullptr, nullptr);
            if (FAILED(hr)) {
                probeDisabled = true; // no device on this adapter: nothing a retry can change
                std::fprintf(stderr, "capture: %ls stays in software (no probe device, 0x%08lx)\n", name.c_str(), (unsigned long)hr);
                return false;
            }
        }
        ComPtr<IDXGIOutputDuplication> dup;
        if (FAILED(output->DuplicateOutput(probeDev.Get(), &dup))) return false;
        DXGI_OUTDUPL_FRAME_INFO info{};
        ComPtr<IDXGIResource> res;
        hr = dup->AcquireNextFrame(30, &info, &res);
        if (SUCCEEDED(hr)) dup->ReleaseFrame();
        return SUCCEEDED(hr);
    }

    SourceResult probe() {
        const uint64_t now = NowUs();
        if (!nextProbeUs) { // the first pass in software: at open, or upstream fell back mid-capture
            const uint64_t every = ProbeEvery(name);
            nextProbeUs = now + every;
            if (!softwareAtOpen)
                std::fprintf(stderr, "capture: %ls fell back to software (GDI); trying the hardware every %llu s\n", name.c_str(),
                             (unsigned long long)(every / 1000000));
        }
        if (now < nextProbeUs) return SourceResult::NoChange;
        nextProbeUs = now + ProbeEvery(name);
        if (!hardwareBack()) return SourceResult::NoChange;
        {
            std::lock_guard lock(g_probeMu);
            uint64_t &every = g_probeEveryUs[name];
            every = std::min(kProbeMaxUs, std::max(kProbeFirstUs, every) * 2); // undone once hardware has run for 30 s
        }
        std::fprintf(stderr, "capture: %ls hardware capture works again; reopening\n", name.c_str());
        return SourceResult::Recreate;
    }

    // Hardware capture that has delivered pictures for 30 s: a later fallback starts over at 2 s.
    void noteHardwareFrame() {
        if (hardwareProven || desk->isSoftwareCapture() || NowUs() - openUs < kHardwareProvenUs) return;
        hardwareProven = true;
        std::lock_guard lock(g_probeMu);
        g_probeEveryUs[name] = 0;
    }

    ID3D11Device *Device() const override { return desk->device() ? desk->device() : upDev.Get(); }
    UINT Vendor() const override { return vendor; }
    int Width() const override { return desk->width(); }
    int Height() const override { return desk->height(); }
    int NativeWidth() const override { return std::max<int>(2, (bounds.right - bounds.left) & ~1); }
    int NativeHeight() const override { return std::max<int>(2, (bounds.bottom - bounds.top) & ~1); }
    const char *Name() const override { return desk->captureMode(); }
    void SetShowCursor(bool show) override { showCursor = show; }
    void SetTarget(ID3D11Texture2D *target) override { desk->setConvertTarget(target); }
    const char *CursorShape() const override { return desk->cursorShape(); }
    bool CursorVisible() const override { return cursorVisible; }
    bool CursorHere() const override { return cursorHere; }

    SourceResult Next(unsigned timeoutMs, SourceFrame &out, std::string &err) override {
        CURSORINFO ci{sizeof ci};
        const bool got = GetCursorInfo(&ci) != FALSE;
        cursorVisible = got && (ci.flags & CURSOR_SHOWING);
        cursorHere = !got || PtInRect(&bounds, ci.ptScreenPos);
        if (desk->isSoftwareCapture() && probe() == SourceResult::Recreate) return SourceResult::Recreate;
        switch (desk->captureFrame(timeoutMs, showCursor, &err)) {
        case tv::CaptureResult::Frame:
            noteHardwareFrame();
            last.nv12 = desk->texture();
            last.nv12Data = desk->nv12Data();
            if (ID3D11Texture2D *tex = desk->isSoftwareCapture() ? upload(last.nv12Data) : nullptr) {
                last.nv12 = tex;
                last.nv12Data = nullptr;
            }
            last.captureUs = NowUs();
            out = last;
            return SourceResult::Frame;
        case tv::CaptureResult::Timeout:
            out = last;
            return SourceResult::NoChange;
        case tv::CaptureResult::Recreate:
        case tv::CaptureResult::DesktopSwitch:
            return SourceResult::Recreate;
        default:
            if (err.empty()) err = "capture failed";
            return SourceResult::Error;
        }
    }
};
} // namespace

std::unique_ptr<FrameSource> OpenDesktopSource(const tv::Display &display, std::string &err, int scalePct) {
    auto s = std::make_unique<DesktopSource>();
    int tw = 0, th = 0; // the display's own size
    if (scalePct > 0 && scalePct < 100) {
        tw = ScaledSize(display.bounds.right - display.bounds.left, scalePct);
        th = ScaledSize(display.bounds.bottom - display.bounds.top, scalePct);
    }
    s->desk = tv::Desktop::create(display, &err, tw, th);
    if (!s->desk) return nullptr;
    s->vendor = display.vendor;
    s->bounds = display.bounds;
    s->name = display.name;
    s->adapter = display.adapter;
    s->output = display.output;
    s->openUs = NowUs();
    s->softwareAtOpen = s->desk->isSoftwareCapture();
    if (s->softwareAtOpen) // the slow way: say why, for the logs
        std::fprintf(stderr, "capture: %ls in software (GDI); DuplicateOutput 0x%08lx, adapter %s; trying the hardware every %llu s\n",
                     display.name.c_str(), (unsigned long)s->desk->lastDuplicateResult(), display.gpu.empty() ? "?" : display.gpu.c_str(),
                     (unsigned long long)(ProbeEvery(display.name) / 1000000));
    return s;
}

namespace {
std::mutex g_warmMu;
std::set<std::tuple<LONG, DWORD, LONG, LONG>> g_warmed; // adapter LUID, width, height
} // namespace

void WarmEncoders(const std::vector<DisplayInfo> &displays, int fps, int vbvFrames, bool ladderSizes, bool hevc) {
    struct Job {
        tv::Display d;
        LONG w, h;
    };
    std::vector<Job> jobs;
    {
        std::lock_guard lock(g_warmMu);
        for (const auto &di : displays) {
            const tv::Display &d = di.display;
            DXGI_ADAPTER_DESC1 ad{};
            if (!d.adapter || FAILED(d.adapter->GetDesc1(&ad))) continue;
            const LONG fullW = d.bounds.right - d.bounds.left, fullH = d.bounds.bottom - d.bounds.top;
            for (int pct : ScaleLadder::kSteps) { // the full size first: it is the one a viewer gets first
                if (pct < 100 && !ladderSizes) break;
                const LONG w = pct < 100 ? ScaledSize(fullW, pct) : fullW, h = pct < 100 ? ScaledSize(fullH, pct) : fullH;
                if (w < 2 || h < 2 || !g_warmed.insert({ad.AdapterLuid.HighPart, ad.AdapterLuid.LowPart, w, h}).second) continue;
                jobs.push_back({d, w, h});
            }
        }
    }
    if (jobs.empty()) return;
    // Keep what the warm-up loads loaded. With no viewer, this thread is the process's only MTA
    // thread, and when the last one leaves COM tears the MTA down and unloads every DLL it
    // loaded: the vendor's encoder DLLs, about a second to load again on some Intel drivers.
    static std::once_flag keep;
    std::call_once(keep, [] {
        CO_MTA_USAGE_COOKIE cookie{};
        CoIncrementMTAUsage(&cookie);           // never decremented: the MTA lives as long as the process
        MFStartup(MF_VERSION, MFSTARTUP_LITE); // likewise Media Foundation (upstream's encoders start and stop it)
    });
    std::thread([jobs = std::move(jobs), fps, vbvFrames, hevc] {
        const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        for (const auto &j : jobs) {
            ComPtr<ID3D11Device> dev;
            ComPtr<ID3D11DeviceContext> ctx;
            HRESULT hr = D3D11CreateDevice(j.d.adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                           D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT, nullptr, 0,
                                           D3D11_SDK_VERSION, &dev, nullptr, &ctx);
            if (FAILED(hr)) continue;
            ComPtr<ID3D10Multithread> guard;
            if (SUCCEEDED(ctx.As(&guard))) guard->SetMultithreadProtected(TRUE);
            D3D11_TEXTURE2D_DESC td{};
            td.Width = (UINT)j.w;
            td.Height = (UINT)j.h;
            td.MipLevels = td.ArraySize = td.SampleDesc.Count = 1;
            td.Format = DXGI_FORMAT_NV12;
            td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE; // as upstream's capture surface
            ComPtr<ID3D11Texture2D> tex;
            if (FAILED(dev->CreateTexture2D(&td, nullptr, &tex))) {
                td.BindFlags = D3D11_BIND_RENDER_TARGET;
                if (FAILED(dev->CreateTexture2D(&td, nullptr, &tex))) continue;
            }
            // HEVC first when the host prefers it (the codec a viewer that decodes it gets), then
            // H.264, which every other viewer gets and the sender falls back to.
            for (const tv::VideoCodec codec : {tv::VideoCodec::H265, tv::VideoCodec::H264}) {
                if (codec == tv::VideoCodec::H265 && !hevc) continue;
                const uint64_t c0 = NowUs();
                ProbeEncoders(j.d.adapter.Get(), (int)j.w, (int)j.h, fps, vbvFrames, codec); // seeds the pick below (or does nothing)
                tv::setH264GopFrames(fps * 120); // as the sender sets them before it picks
                tv::setVbvFrames(vbvFrames);
                SetEncoderRateBuffer(fps * 120, vbvFrames);
                std::string impl, err;
                auto enc = SelectEncoder(tex.Get(), j.d.vendor, codec, fps, 6000000, impl, {}, &err, tv::encoderTuning().h264Profile);
                std::fprintf(stderr, "encoder warm-up: %ls %ldx%ld %s: %s in %llu ms\n", j.d.name.c_str(), j.w, j.h,
                             codec == tv::VideoCodec::H265 ? "HEVC" : "H.264", enc ? impl.c_str() : ("none (" + err + ")").c_str(),
                             (unsigned long long)((NowUs() - c0) / 1000));
            }
        }
        if (SUCCEEDED(co)) CoUninitialize();
    }).detach();
}

// ---------------------------------------------------------------- synthetic

namespace {

// Deterministic pseudo-text, so every run draws the same pages.
struct Lcg {
    uint32_t s;
    uint32_t next() {
        s = s * 1664525u + 1013904223u;
        return s >> 8;
    }
};

std::vector<std::wstring> make_document() {
    static const wchar_t *words[] = {L"the", L"quarterly", L"report", L"shows", L"steady", L"growth", L"across", L"all",
                                     L"regions", L"and", L"our", L"team", L"will", L"review", L"budget", L"projects",
                                     L"client", L"support", L"network", L"upgrade", L"schedule", L"for", L"next", L"month",
                                     L"including", L"invoices", L"meeting", L"notes", L"with", L"action", L"items", L"server",
                                     L"backup", L"licensing", L"renewal", L"security", L"training", L"is", L"on", L"track"};
    Lcg r{2026};
    std::vector<std::wstring> lines;
    while (lines.size() < 600) {
        int paraLines = 3 + (int)(r.next() % 6);
        for (int l = 0; l < paraLines; l++) {
            std::wstring line;
            int target = l == paraLines - 1 ? 30 + (int)(r.next() % 40) : 88 + (int)(r.next() % 8);
            bool first = true;
            while ((int)line.size() < target) {
                std::wstring w = words[r.next() % (sizeof words / sizeof *words)];
                if (first && l == 0) w[0] = (wchar_t)towupper(w[0]);
                line += (first ? L"" : L" ") + w;
                first = false;
            }
            if (l == paraLines - 1) line += L".";
            lines.push_back(line);
        }
        lines.push_back(L"");
    }
    return lines;
}

const wchar_t kTyped[] = L"Following up on the network upgrade: the new firewall goes in on Saturday morning.";

class SyntheticSource final : public FrameSource {
public:
    SyntheticOptions o;
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    UINT vendor = 0;
    ComPtr<ID3D11Texture2D> bgra, nv12;
    ComPtr<ID2D1Factory> d2d;
    ComPtr<ID2D1RenderTarget> rt;
    ComPtr<IDWriteFactory> dw;
    ComPtr<IDWriteTextFormat> body, ui, title;
    ComPtr<ID2D1SolidColorBrush> brush;
    ComPtr<ID3D11VideoDevice> vdev;
    ComPtr<ID3D11VideoContext> vctx;
    ComPtr<ID3D11VideoProcessorEnumerator> venum;
    ComPtr<ID3D11VideoProcessor> vp;
    ComPtr<ID3D11VideoProcessorInputView> vin;
    ComPtr<ID3D11VideoProcessorOutputView> vout;
    std::vector<std::wstring> doc = make_document();
    uint64_t startUs = 0, nextUs = 0;
    uint64_t lastKey = ~0ull;
    int outW = 0, outH = 0; // the pictures' size (o.width x o.height scaled by o.scalePct)
    SourceFrame last;
    // SetTarget: the scene is copied into the encoder's texture, as the desktop's video-processor
    // path does (no saving here: it puts the encoder's no-copy path under the headless tests).
    ComPtr<ID3D11Texture2D> target, drawnTo; // drawnTo keeps last.nv12 alive

    ID3D11Device *Device() const override { return dev.Get(); }
    UINT Vendor() const override { return vendor; }
    int Width() const override { return outW; }
    int Height() const override { return outH; }
    int NativeWidth() const override { return o.width; }
    int NativeHeight() const override { return o.height; }
    const char *Name() const override { return "synthetic"; }
    void SetTarget(ID3D11Texture2D *t) override {
        target.Reset();
        if (!t) return;
        ComPtr<ID3D11Device> d;
        t->GetDevice(&d);
        D3D11_TEXTURE2D_DESC td{};
        t->GetDesc(&td);
        if (d.Get() == dev.Get() && td.Format == DXGI_FORMAT_NV12 && (int)td.Width == outW && (int)td.Height == outH &&
            td.ArraySize == 1)
            target = t;
    }

    bool init(std::string &err) {
        ComPtr<IDXGIFactory1> factory;
        HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
        if (FAILED(hr)) return err = hr_text("CreateDXGIFactory1", hr), false;
        ComPtr<IDXGIAdapter1> adapter;
        for (UINT i = 0; factory->EnumAdapters1(i, &adapter) == S_OK; i++) {
            DXGI_ADAPTER_DESC1 d{};
            adapter->GetDesc1(&d);
            if (!(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) && (!o.vendor || d.VendorId == o.vendor)) {
                vendor = d.VendorId;
                break;
            }
            adapter.Reset();
        }
        if (!adapter && o.vendor) {
            char buf[64];
            std::snprintf(buf, sizeof buf, "no GPU of vendor 0x%04X", o.vendor);
            return err = buf, false;
        }
        const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
        hr = adapter ? D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags, nullptr, 0, D3D11_SDK_VERSION, &dev,
                                         nullptr, &ctx)
                     : D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
        if (FAILED(hr)) return err = hr_text("D3D11CreateDevice", hr), false;
        ComPtr<ID3D10Multithread> mt;
        if (SUCCEEDED(dev.As(&mt))) mt->SetMultithreadProtected(TRUE);

        D3D11_TEXTURE2D_DESC td{};
        td.Width = (UINT)o.width;
        td.Height = (UINT)o.height;
        td.MipLevels = td.ArraySize = td.SampleDesc.Count = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(hr = dev->CreateTexture2D(&td, nullptr, &bgra))) return err = hr_text("CreateTexture2D(BGRA)", hr), false;
        td.Format = DXGI_FORMAT_NV12;
        td.BindFlags = D3D11_BIND_RENDER_TARGET;
        td.Width = (UINT)outW; // the pictures, scaled down by the video processor below
        td.Height = (UINT)outH;
        if (FAILED(hr = dev->CreateTexture2D(&td, nullptr, &nv12))) return err = hr_text("CreateTexture2D(NV12)", hr), false;

        if (FAILED(hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d.GetAddressOf())))
            return err = hr_text("D2D1CreateFactory", hr), false;
        ComPtr<IDXGISurface> surface;
        bgra.As(&surface);
        auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT,
                                                  D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        if (FAILED(hr = d2d->CreateDxgiSurfaceRenderTarget(surface.Get(), &props, &rt)))
            return err = hr_text("CreateDxgiSurfaceRenderTarget", hr), false;
        rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
        rt->CreateSolidColorBrush(D2D1::ColorF(0), &brush);
        if (FAILED(hr = DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                            reinterpret_cast<IUnknown **>(dw.GetAddressOf()))))
            return err = hr_text("DWriteCreateFactory", hr), false;
        float s = scale();
        dw->CreateTextFormat(L"Calibri", nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                             15.f * s, L"en-us", &body);
        dw->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                             12.f * s, L"en-us", &ui);
        dw->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                             13.f * s, L"en-us", &title);
        if (!body || !ui || !title) return err = "CreateTextFormat failed", false;
        for (auto *f : {body.Get(), ui.Get(), title.Get()}) f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);

        // BGRA -> NV12, BT.709 studio range: the same conversion upstream's capture does.
        if (FAILED(hr = dev.As(&vdev)) || FAILED(hr = ctx.As(&vctx))) return err = hr_text("video device", hr), false;
        D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd{};
        cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        cd.InputWidth = (UINT)o.width;
        cd.InputHeight = (UINT)o.height;
        cd.OutputWidth = (UINT)outW;
        cd.OutputHeight = (UINT)outH;
        cd.InputFrameRate = cd.OutputFrameRate = {(UINT)o.fps, 1};
        cd.Usage = D3D11_VIDEO_USAGE_OPTIMAL_SPEED;
        if (FAILED(hr = vdev->CreateVideoProcessorEnumerator(&cd, &venum))) return err = hr_text("CreateVideoProcessorEnumerator", hr), false;
        if (FAILED(hr = vdev->CreateVideoProcessor(venum.Get(), 0, &vp))) return err = hr_text("CreateVideoProcessor", hr), false;
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC iv{};
        iv.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        if (FAILED(hr = vdev->CreateVideoProcessorInputView(bgra.Get(), venum.Get(), &iv, &vin)))
            return err = hr_text("CreateVideoProcessorInputView", hr), false;
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ov{};
        ov.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        if (FAILED(hr = vdev->CreateVideoProcessorOutputView(nv12.Get(), venum.Get(), &ov, &vout)))
            return err = hr_text("CreateVideoProcessorOutputView", hr), false;
        ComPtr<ID3D11VideoContext1> vctx1;
        if (SUCCEEDED(vctx.As(&vctx1))) {
            vctx1->VideoProcessorSetStreamColorSpace1(vp.Get(), 0, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
            vctx1->VideoProcessorSetOutputColorSpace1(vp.Get(), DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709);
        } else {
            D3D11_VIDEO_PROCESSOR_COLOR_SPACE rgb{}, yuv{};
            rgb.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
            yuv.YCbCr_Matrix = 1;
            yuv.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
            vctx->VideoProcessorSetStreamColorSpace(vp.Get(), 0, &rgb);
            vctx->VideoProcessorSetOutputColorSpace(vp.Get(), &yuv);
        }
        vctx->VideoProcessorSetStreamAutoProcessingMode(vp.Get(), 0, FALSE);
        const RECT src{0, 0, o.width, o.height}, dst{0, 0, outW, outH};
        vctx->VideoProcessorSetStreamSourceRect(vp.Get(), 0, TRUE, &src);
        vctx->VideoProcessorSetStreamDestRect(vp.Get(), 0, TRUE, &dst);
        vctx->VideoProcessorSetOutputTargetRect(vp.Get(), TRUE, &dst);
        startUs = nextUs = NowUs();
        return true;
    }

    float scale() const { return (float)o.height / 1080.f; }

    void color(uint32_t rgb, float a = 1.f) { brush->SetColor(D2D1::ColorF(rgb, a)); }
    void rect(float x, float y, float w, float h, uint32_t rgb) {
        color(rgb);
        rt->FillRectangle(D2D1::RectF(x, y, x + w, y + h), brush.Get());
    }
    void text(IDWriteTextFormat *f, const wchar_t *s, size_t n, float x, float y, float w, float h, uint32_t rgb) {
        color(rgb);
        rt->DrawText(s, (UINT32)n, f, D2D1::RectF(x, y, x + w, y + h), brush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
    }

    // The scene at time t (seconds). A 12 s cycle: type for 6 s, scroll 360 px in 1.2 s, idle.
    struct State {
        int scroll = 0, typed = 0;
        bool caret = true, toast = false;
        uint64_t key() const { return (uint64_t)scroll << 24 | (uint64_t)typed << 4 | (uint64_t)caret << 1 | (uint64_t)toast; }
    };
    State state(double t) const {
        State s;
        double cycle = 12.0, ph = std::fmod(t, cycle);
        int k = (int)(t / cycle);
        double sc = 0;
        if (ph >= 7.2) sc = 1;
        else if (ph > 6.0) {
            double u = (ph - 6.0) / 1.2;
            sc = u * u * (3 - 2 * u);
        }
        s.scroll = (int)((k + sc) * 360.0 * scale());
        s.typed = std::min((int)(sizeof kTyped / sizeof *kTyped) - 1, (int)(std::min(ph, 6.0) * 14.0));
        s.caret = ph < 6.0 || !o.blink || std::fmod(ph, 1.06) < 0.53;
        s.toast = std::fmod(t, 20.0) >= 14.0 && std::fmod(t, 20.0) < 18.0;
        return s;
    }

    void draw(const State &st, uint32_t stamp) {
        const float s = scale(), W = (float)o.width, H = (float)o.height;
        const float task = 40 * s, winW = std::floor(W * 0.74f);
        rt->BeginDraw();
        rt->Clear(D2D1::ColorF(0x2D5F8B));
        // Document window.
        rect(0, 0, winW, 32 * s, 0x2B579A);
        text(title.Get(), L"Quarterly report.docx - Word", 28, 14 * s, 7 * s, 400 * s, 20 * s, 0xFFFFFF);
        rect(0, 32 * s, winW, 92 * s, 0xF3F3F3);
        static const uint32_t icons[] = {0x2B579A, 0xD24726, 0x217346, 0x7719AA, 0xE8A33D, 0x0078D4, 0x5C2D91};
        static const wchar_t *labels[] = {L"Paste", L"Font", L"Paragraph", L"Styles", L"Editing", L"Dictate", L"Editor"};
        for (int i = 0; i < 14; i++) {
            float x = 16 * s + i * 62 * s;
            rect(x + 14 * s, 44 * s, 28 * s, 28 * s, icons[i % 7]);
            text(ui.Get(), labels[i % 7], wcslen(labels[i % 7]), x, 80 * s, 60 * s, 18 * s, 0x333333);
        }
        const float docTop = 124 * s, docH = H - task - docTop;
        rect(0, docTop, winW, docH, 0xE6E6E6);
        const float pageW = std::min(winW - 40 * s, 816 * s), pageX = std::floor((winW - pageW) / 2);
        rect(pageX, docTop, pageW, docH, 0xFFFFFF);
        const float lineH = 22 * s;
        const int first = (int)(st.scroll / lineH);
        const float off = std::fmod((float)st.scroll, lineH);
        rt->PushAxisAlignedClip(D2D1::RectF(pageX, docTop, pageX + pageW, docTop + docH), D2D1_ANTIALIAS_MODE_ALIASED);
        int typedRow = (int)(docH * 0.6f / lineH);
        for (int i = 0; docTop + 24 * s + i * lineH - off < docTop + docH; i++) {
            float y = docTop + 24 * s + i * lineH - off;
            if (i == typedRow) {
                text(body.Get(), kTyped, (size_t)st.typed, pageX + 72 * s, y, pageW - 144 * s, lineH, 0x000000);
                if (st.caret) {
                    ComPtr<IDWriteTextLayout> lay;
                    dw->CreateTextLayout(kTyped, (UINT32)st.typed, body.Get(), 2000.f, lineH, &lay);
                    DWRITE_TEXT_METRICS m{};
                    if (lay) lay->GetMetrics(&m);
                    rect(pageX + 72 * s + m.widthIncludingTrailingWhitespace, y + 2 * s, std::max(1.f, s), lineH - 4 * s, 0x000000);
                }
                continue;
            }
            const std::wstring &l = doc[(size_t)(first + i) % doc.size()];
            text(body.Get(), l.c_str(), l.size(), pageX + 72 * s, y, pageW - 144 * s, lineH, 0x1E1E1E);
        }
        rt->PopAxisAlignedClip();
        // Chat window on the right: static, except the toast.
        const float cx = winW + 8 * s, cw = W - cx;
        rect(cx, 0, cw, H - task, 0xFFFFFF);
        rect(cx, 0, cw, 32 * s, 0x464775);
        text(title.Get(), L"Chat", 4, cx + 12 * s, 7 * s, 200 * s, 20 * s, 0xFFFFFF);
        static const wchar_t *names[] = {L"Accounts team", L"Project Falcon", L"Help desk", L"Site visit Thursday", L"Ops channel",
                                         L"Vendor quotes", L"Weekly sync", L"Planning"};
        for (int i = 0; i < 16; i++) {
            float y = 44 * s + i * 58 * s;
            if (y + 50 * s > H - task) break;
            color(icons[i % 7]);
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + 30 * s, y + 22 * s), 16 * s, 16 * s), brush.Get());
            text(title.Get(), names[i % 8], wcslen(names[i % 8]), cx + 56 * s, y + 4 * s, cw - 70 * s, 20 * s, 0x222222);
            text(ui.Get(), L"Sounds good, I'll send the numbers after lunch", 46, cx + 56 * s, y + 24 * s, cw - 70 * s, 18 * s,
                 0x666666);
        }
        if (st.toast) {
            float tw = 360 * s, th = 96 * s, tx = W - tw - 12 * s, ty = H - task - th - 12 * s;
            rect(tx, ty, tw, th, 0x1F1F1F);
            text(title.Get(), L"New message", 11, tx + 16 * s, ty + 14 * s, tw - 32 * s, 20 * s, 0xFFFFFF);
            text(ui.Get(), L"Can you check the printer on the second floor?", 46, tx + 16 * s, ty + 44 * s, tw - 32 * s, 20 * s,
                 0xDDDDDD);
        }
        // Taskbar.
        rect(0, H - task, W, task, 0x202020);
        for (int i = 0; i < 8; i++) rect(W / 2 - 160 * s + i * 40 * s, H - task + 8 * s, 24 * s, 24 * s, icons[i % 7]);
        text(ui.Get(), L"10:42 AM", 8, W - 90 * s, H - task + 11 * s, 80 * s, 18 * s, 0xFFFFFF);
        // Timestamp barcode, bottom-left above the taskbar, quiet zone included.
        if (o.stamp) {
            uint8_t cells[QR_STAMP_CELLS];
            qr_stamp_cells(stamp, cells);
            const float c = (float)o.stampCell, x0 = 8 * s, y0 = H - task - (QR_STAMP_HEIGHT_CELLS + 2) * c - 8 * s;
            rect(x0, y0, (QR_STAMP_CELLS + 2) * c, (QR_STAMP_HEIGHT_CELLS + 2) * c, 0xFFFFFF);
            for (int i = 0; i < QR_STAMP_CELLS; i++)
                if (cells[i]) rect(x0 + (i + 1) * c, y0 + c, c, QR_STAMP_HEIGHT_CELLS * c, 0x000000);
        }
        rt->EndDraw();
        D3D11_VIDEO_PROCESSOR_STREAM stream{};
        stream.Enable = TRUE;
        stream.pInputSurface = vin.Get();
        vctx->VideoProcessorBlt(vp.Get(), vout.Get(), 0, 1, &stream);
    }

    SourceResult Next(unsigned timeoutMs, SourceFrame &out, std::string &) override {
        uint64_t now = NowUs();
        if (now < nextUs) {
            uint64_t waitUs = std::min<uint64_t>(nextUs - now, (uint64_t)timeoutMs * 1000);
            if (waitUs) std::this_thread::sleep_for(std::chrono::microseconds(waitUs));
            now = NowUs();
            if (now < nextUs) {
                out = last;
                return SourceResult::NoChange;
            }
        }
        const uint64_t period = 1000000u / (uint64_t)std::max(1, o.fps);
        nextUs += period;
        if (nextUs < now) nextUs = now + period; // fell behind: don't burst
        State st = state((double)(now - startUs) / 1e6);
        uint64_t key = st.key();
        if (!o.stamp && key == lastKey && last.nv12) {
            out = last;
            return SourceResult::NoChange;
        }
        lastKey = key;
        last.captureUs = NowUs();
        draw(st, qr_stamp_value(last.captureUs));
        drawnTo = nv12;
        if (target) {
            ctx->CopyResource(target.Get(), nv12.Get());
            drawnTo = target;
        }
        last.nv12 = drawnTo.Get();
        out = last;
        return SourceResult::Frame;
    }
};
} // namespace

std::unique_ptr<FrameSource> OpenSyntheticSource(const SyntheticOptions &o, std::string &err) {
    auto s = std::make_unique<SyntheticSource>();
    s->o = o;
    s->o.width &= ~1;
    s->o.height &= ~1;
    const int pct = o.scalePct > 0 && o.scalePct < 100 ? o.scalePct : 100;
    s->outW = pct < 100 ? ScaledSize(s->o.width, pct) : s->o.width;
    s->outH = pct < 100 ? ScaledSize(s->o.height, pct) : s->o.height;
    if (!s->init(err)) return nullptr;
    return s;
}

} // namespace qr
