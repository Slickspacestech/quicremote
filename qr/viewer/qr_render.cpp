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

static bool fail(std::string &err, const char *what, HRESULT hr) {
    char buf[128];
    wsprintfA(buf, "%s failed (0x%08lx)", what, (unsigned long)hr);
    err = buf;
    return false;
}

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
    outView_.Reset();
    outTex_ = nullptr;
    HRESULT hr = swap_->ResizeBuffers(0, 0, 0, DXGI_FORMAT_UNKNOWN, DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT);
    return SUCCEEDED(hr) || fail(err, "ResizeBuffers", hr);
}

bool Renderer::ensureProcessor(UINT inW, UINT inH, UINT outW, UINT outH, std::string &err) {
    if (vp_ && vpIn_[0] == inW && vpIn_[1] == inH && vpOut_[0] == outW && vpOut_[1] == outH) return true;
    vp_.Reset();
    venum_.Reset();
    inViews_.clear();
    outView_.Reset();
    outTex_ = nullptr;
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd{};
    cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    cd.InputWidth = inW;
    cd.InputHeight = inH;
    cd.OutputWidth = outW;
    cd.OutputHeight = outH;
    cd.InputFrameRate = cd.OutputFrameRate = {60, 1};
    cd.Usage = D3D11_VIDEO_USAGE_OPTIMAL_SPEED;
    HRESULT hr;
    if (FAILED(hr = vdev_->CreateVideoProcessorEnumerator(&cd, &venum_))) return fail(err, "CreateVideoProcessorEnumerator", hr);
    if (FAILED(hr = vdev_->CreateVideoProcessor(venum_.Get(), 0, &vp_))) return fail(err, "CreateVideoProcessor", hr);
    ComPtr<ID3D11VideoContext1> vctx1;
    if (SUCCEEDED(vctx_.As(&vctx1))) {
        vctx1->VideoProcessorSetStreamColorSpace1(vp_.Get(), 0, DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709);
        vctx1->VideoProcessorSetOutputColorSpace1(vp_.Get(), DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
    } else {
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE yuv{}, rgb{};
        yuv.YCbCr_Matrix = 1;
        yuv.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
        rgb.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
        vctx_->VideoProcessorSetStreamColorSpace(vp_.Get(), 0, &yuv);
        vctx_->VideoProcessorSetOutputColorSpace(vp_.Get(), &rgb);
    }
    vctx_->VideoProcessorSetStreamAutoProcessingMode(vp_.Get(), 0, FALSE);
    D3D11_VIDEO_COLOR black{};
    black.RGBA.A = 1.f;
    vctx_->VideoProcessorSetOutputBackgroundColor(vp_.Get(), FALSE, &black);
    vpIn_[0] = inW;
    vpIn_[1] = inH;
    vpOut_[0] = outW;
    vpOut_[1] = outH;
    return true;
}

bool Renderer::blit(ID3D11Texture2D *target, ID3D11Texture2D *nv12, UINT slice, int srcW, int srcH, std::string &err) {
    D3D11_TEXTURE2D_DESC in{}, out{};
    nv12->GetDesc(&in);
    target->GetDesc(&out);
    if (!ensureProcessor(in.Width, in.Height, out.Width, out.Height, err)) return false;
    HRESULT hr;
    if (outTex_ != target || !outView_) {
        outView_.Reset();
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ov{};
        ov.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        if (FAILED(hr = vdev_->CreateVideoProcessorOutputView(target, venum_.Get(), &ov, &outView_)))
            return fail(err, "CreateVideoProcessorOutputView", hr);
        outTex_ = target;
    }
    ID3D11VideoProcessorInputView *view = nullptr;
    for (auto &v : inViews_)
        if (v.tex == nv12 && v.slice == slice) view = v.view.Get();
    if (!view) {
        if (inViews_.size() > 64) inViews_.clear(); // decoders keep a fixed pool; this only trims leftovers
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC iv{};
        iv.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        iv.Texture2D.ArraySlice = slice;
        InView v{nv12, slice, nullptr};
        if (FAILED(hr = vdev_->CreateVideoProcessorInputView(nv12, venum_.Get(), &iv, &v.view)))
            return fail(err, "CreateVideoProcessorInputView", hr);
        view = v.view.Get();
        inViews_.push_back(std::move(v));
    }
    srcW = std::clamp(srcW, 2, (int)in.Width);
    srcH = std::clamp(srcH, 2, (int)in.Height);
    RECT src{0, 0, srcW, srcH};
    // Fit inside the target, keeping the aspect ratio; the rest is the background colour.
    RECT dst = FitRect((int)out.Width, (int)out.Height, srcW, srcH);
    RECT full{0, 0, (LONG)out.Width, (LONG)out.Height};
    vctx_->VideoProcessorSetStreamSourceRect(vp_.Get(), 0, TRUE, &src);
    vctx_->VideoProcessorSetStreamDestRect(vp_.Get(), 0, TRUE, &dst);
    vctx_->VideoProcessorSetOutputTargetRect(vp_.Get(), TRUE, &full);
    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.pInputSurface = view;
    if (FAILED(hr = vctx_->VideoProcessorBlt(vp_.Get(), outView_.Get(), 0, 1, &stream))) return fail(err, "VideoProcessorBlt", hr);
    return true;
}

bool Renderer::Draw(ID3D11Texture2D *nv12, UINT slice, int srcW, int srcH, std::string &err) {
    if (!swap_) return (err = "no window"), false;
    if (waitable_) WaitForSingleObjectEx(waitable_, 100, TRUE);
    ComPtr<ID3D11Texture2D> back;
    HRESULT hr = swap_->GetBuffer(0, IID_PPV_ARGS(&back));
    if (FAILED(hr)) return fail(err, "GetBuffer", hr);
    // Flip-model buffers rotate, so the output view follows the current one.
    if (outTex_ != back.Get()) outView_.Reset();
    return blit(back.Get(), nv12, slice, srcW, srcH, err);
}

bool Renderer::Present() { return swap_ && SUCCEEDED(swap_->Present(0, 0)); }

bool Renderer::DrawTo(ID3D11Texture2D *bgra, ID3D11Texture2D *nv12, UINT slice, int srcW, int srcH, std::string &err) {
    return blit(bgra, nv12, slice, srcW, srcH, err);
}

} // namespace qr
