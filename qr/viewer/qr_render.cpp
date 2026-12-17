// Draws decoded NV12 frames. SPDX-License-Identifier: AGPL-3.0-or-later
#include "qr_render.h"

#include <dxgi1_2.h>

#include <algorithm>

namespace qr {

RECT FitRect(int outW, int outH, int srcW, int srcH) {
    if (srcW <= 0 || srcH <= 0) return RECT{0, 0, outW, outH};
    const double scale = std::min((double)outW / srcW, (double)outH / srcH);
    const LONG dw = (LONG)(srcW * scale + 0.5), dh = (LONG)(srcH * scale + 0.5);
    RECT dst{(LONG)(outW - dw) / 2, (LONG)(outH - dh) / 2, 0, 0};
    dst.right = dst.left + dw;
    dst.bottom = dst.top + dh;
    return dst;
}

static bool g_scalingQuality = false;

void SetScalingQuality(bool quality) { g_scalingQuality = quality; }

static bool fail(std::string &err, const char *what, HRESULT hr) {
    char buf[128];
    wsprintfA(buf, "%s failed (0x%08lx)", what, (unsigned long)hr);
    err = buf;
    return false;
}

struct Renderer::Proc {
    UINT in[2] = {0, 0}, out[2] = {0, 0};
    ComPtr<ID3D11VideoProcessorEnumerator> venum;
    ComPtr<ID3D11VideoProcessor> vp;
    struct InView {
        ID3D11Texture2D *tex;
        UINT slice;
        ComPtr<ID3D11VideoProcessorInputView> view;
    };
    std::vector<InView> inViews;
    struct OutView {
        ID3D11Texture2D *tex;
        ComPtr<ID3D11VideoProcessorOutputView> view;
    };
    std::vector<OutView> outViews; // the swap chain's buffers rotate: one view each
};

Renderer::Renderer() = default;
Renderer::~Renderer() = default;

bool Renderer::Init(ID3D11Device *dev, std::string &err) {
    dev_ = dev;
    dev_->GetImmediateContext(&ctx_);
    HRESULT hr;
    if (FAILED(hr = dev_.As(&vdev_)) || FAILED(hr = ctx_.As(&vctx_))) return fail(err, "video device", hr);
    return true;
}

bool Renderer::AttachWindow(HWND hwnd, std::string &err) {
    hwnd_ = hwnd;
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIFactory2> factory;
    HRESULT hr;
    if (FAILED(hr = dev_.As(&dxgi)) || FAILED(hr = dxgi->GetAdapter(&adapter)) || FAILED(hr = adapter->GetParent(IID_PPV_ARGS(&factory))))
        return fail(err, "find the DXGI factory", hr);
    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 2;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.Scaling = DXGI_SCALING_STRETCH;
    sd.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    if (FAILED(hr = factory->CreateSwapChainForHwnd(dev_.Get(), hwnd, &sd, nullptr, nullptr, &swap_)))
        return fail(err, "CreateSwapChainForHwnd", hr);
    factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
    ComPtr<IDXGISwapChain2> swap2;
    if (SUCCEEDED(swap_.As(&swap2))) {
        swap2->SetMaximumFrameLatency(1); // one frame queued at most: latency over smoothness
        waitable_ = swap2->GetFrameLatencyWaitableObject();
    }
    return true;
}

bool Renderer::Resize(std::string &err) {
    if (!swap_) return true;
    back_.Reset();
    rtvs_.clear();
    for (auto &p : procs_) p->outViews.clear();
    HRESULT hr = swap_->ResizeBuffers(0, 0, 0, DXGI_FORMAT_UNKNOWN, DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT);
    return SUCCEEDED(hr) || fail(err, "ResizeBuffers", hr);
}

Renderer::Proc *Renderer::procFor(UINT inW, UINT inH, UINT outW, UINT outH, std::string &err) {
    for (auto &p : procs_)
        if (p->in[0] == inW && p->in[1] == inH && p->out[0] == outW && p->out[1] == outH) return p.get();
    // Sizes change on a resize or a display switch; a handful of live ones is plenty.
    if (procs_.size() >= 6) procs_.erase(procs_.begin());
    auto p = std::make_unique<Proc>();
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd{};
    cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    cd.InputWidth = inW;
    cd.InputHeight = inH;
    cd.OutputWidth = outW;
    cd.OutputHeight = outH;
    cd.InputFrameRate = cd.OutputFrameRate = {60, 1};
    cd.Usage = g_scalingQuality ? D3D11_VIDEO_USAGE_OPTIMAL_QUALITY : D3D11_VIDEO_USAGE_OPTIMAL_SPEED;
    HRESULT hr;
    if (FAILED(hr = vdev_->CreateVideoProcessorEnumerator(&cd, &p->venum))) {
        fail(err, "CreateVideoProcessorEnumerator", hr);
        return nullptr;
    }
    if (FAILED(hr = vdev_->CreateVideoProcessor(p->venum.Get(), 0, &p->vp))) {
        fail(err, "CreateVideoProcessor", hr);
        return nullptr;
    }
    ComPtr<ID3D11VideoContext1> vctx1;
    if (SUCCEEDED(vctx_.As(&vctx1))) {
        vctx1->VideoProcessorSetStreamColorSpace1(p->vp.Get(), 0, DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709);
        vctx1->VideoProcessorSetOutputColorSpace1(p->vp.Get(), DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
    } else {
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE yuv{}, rgb{};
        yuv.YCbCr_Matrix = 1;
        yuv.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
        rgb.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
        vctx_->VideoProcessorSetStreamColorSpace(p->vp.Get(), 0, &yuv);
        vctx_->VideoProcessorSetOutputColorSpace(p->vp.Get(), &rgb);
    }
    vctx_->VideoProcessorSetStreamAutoProcessingMode(p->vp.Get(), 0, FALSE);
    D3D11_VIDEO_COLOR black{};
    black.RGBA.A = 1.f;
    vctx_->VideoProcessorSetOutputBackgroundColor(p->vp.Get(), FALSE, &black);
    p->in[0] = inW;
    p->in[1] = inH;
    p->out[0] = outW;
    p->out[1] = outH;
    procs_.push_back(std::move(p));
    return procs_.back().get();
}

bool Renderer::blit(ID3D11Texture2D *target, ID3D11Texture2D *nv12, UINT slice, const RECT &srcIn, const RECT &dst, bool fillRest,
                    std::string &err) {
    D3D11_TEXTURE2D_DESC in{}, out{};
    nv12->GetDesc(&in);
    target->GetDesc(&out);
    Proc *p = procFor(in.Width, in.Height, out.Width, out.Height, err);
    if (!p) return false;
    HRESULT hr;
    ID3D11VideoProcessorOutputView *ov = nullptr;
    for (auto &v : p->outViews)
        if (v.tex == target) ov = v.view.Get();
    if (!ov) {
        if (p->outViews.size() >= 4) p->outViews.clear();
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC od{};
        od.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        Proc::OutView v{target, nullptr};
        if (FAILED(hr = vdev_->CreateVideoProcessorOutputView(target, p->venum.Get(), &od, &v.view)))
            return fail(err, "CreateVideoProcessorOutputView", hr);
        ov = v.view.Get();
        p->outViews.push_back(std::move(v));
    }
    ID3D11VideoProcessorInputView *view = nullptr;
    for (auto &v : p->inViews)
        if (v.tex == nv12 && v.slice == slice) view = v.view.Get();
    if (!view) {
        if (p->inViews.size() > 64) p->inViews.clear(); // decoders keep a fixed pool; this only trims leftovers
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC iv{};
        iv.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        iv.Texture2D.ArraySlice = slice;
        Proc::InView v{nv12, slice, nullptr};
        if (FAILED(hr = vdev_->CreateVideoProcessorInputView(nv12, p->venum.Get(), &iv, &v.view)))
            return fail(err, "CreateVideoProcessorInputView", hr);
        view = v.view.Get();
        p->inViews.push_back(std::move(v));
    }
    RECT src = srcIn;
    src.left = std::clamp<LONG>(src.left, 0, (LONG)in.Width - 2);
    src.top = std::clamp<LONG>(src.top, 0, (LONG)in.Height - 2);
    src.right = std::clamp<LONG>(src.right, src.left + 2, (LONG)in.Width);
    src.bottom = std::clamp<LONG>(src.bottom, src.top + 2, (LONG)in.Height);
    // The target rectangle is what this blit may touch: the whole target when the rest should be
    // black (one picture letterboxed), else only the picture's own rectangle (the others stay).
    RECT full{0, 0, (LONG)out.Width, (LONG)out.Height};
    vctx_->VideoProcessorSetStreamSourceRect(p->vp.Get(), 0, TRUE, &src);
    vctx_->VideoProcessorSetStreamDestRect(p->vp.Get(), 0, TRUE, &dst);
    vctx_->VideoProcessorSetOutputTargetRect(p->vp.Get(), TRUE, fillRest ? &full : &dst);
    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.pInputSurface = view;
    if (FAILED(hr = vctx_->VideoProcessorBlt(p->vp.Get(), ov, 0, 1, &stream))) return fail(err, "VideoProcessorBlt", hr);
    return true;
}

void Renderer::WaitReady() {
    if (waitable_) WaitForSingleObjectEx(waitable_, 100, TRUE);
}

bool Renderer::BeginFrame(int &width, int &height, std::string &err) {
    if (!swap_) return (err = "no window"), false;
    back_.Reset();
    HRESULT hr = swap_->GetBuffer(0, IID_PPV_ARGS(&back_));
    if (FAILED(hr)) return fail(err, "GetBuffer", hr);
    D3D11_TEXTURE2D_DESC d{};
    back_->GetDesc(&d);
    width = (int)d.Width;
    height = (int)d.Height;
    ID3D11RenderTargetView *rtv = nullptr;
    for (auto &r : rtvs_)
        if (r.tex == back_.Get()) rtv = r.view.Get();
    if (!rtv) {
        if (rtvs_.size() >= 4) rtvs_.clear();
        Rtv r{back_.Get(), nullptr};
        if (FAILED(hr = dev_->CreateRenderTargetView(back_.Get(), nullptr, &r.view))) return fail(err, "CreateRenderTargetView", hr);
        rtv = r.view.Get();
        rtvs_.push_back(std::move(r));
    }
    const float black[4] = {0, 0, 0, 1};
    ctx_->ClearRenderTargetView(rtv, black);
    return true;
}

bool Renderer::DrawPicture(ID3D11Texture2D *nv12, UINT slice, const RECT &src, const RECT &dst, std::string &err) {
    if (!back_) return (err = "no frame begun"), false;
    if (dst.right <= dst.left || dst.bottom <= dst.top) return true;
    return blit(back_.Get(), nv12, slice, src, dst, false, err);
}

bool Renderer::Present() {
    if (!swap_) return false;
    back_.Reset(); // the buffers rotate: the next frame asks for the new back buffer
    return SUCCEEDED(swap_->Present(0, 0));
}

bool Renderer::DrawTo(ID3D11Texture2D *bgra, ID3D11Texture2D *nv12, UINT slice, int srcW, int srcH, std::string &err) {
    D3D11_TEXTURE2D_DESC out{};
    bgra->GetDesc(&out);
    RECT src{0, 0, srcW, srcH};
    RECT dst = FitRect((int)out.Width, (int)out.Height, srcW, srcH);
    return blit(bgra, nv12, slice, src, dst, true, err);
}

} // namespace qr
