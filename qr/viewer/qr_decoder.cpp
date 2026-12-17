// H.264 decoding through Media Foundation. SPDX-License-Identifier: AGPL-3.0-or-later
#include "qr_decoder.h"

#include "qr_h264.h"

#include <codecapi.h>
#include <mfapi.h>
#include <mferror.h>
#include <wmcodecdsp.h>

#include <dxgi.h>

#include <cstring>

namespace qr {

static bool fail(std::string &err, const char *what, HRESULT hr) {
    char buf[128];
    wsprintfA(buf, "%s failed (0x%08lx)", what, (unsigned long)hr);
    err = buf;
    return false;
}

H264Decoder::~H264Decoder() {
    if (mft_) {
        mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
        mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
        if (manager_) mft_->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, 0);
    }
    mft_.Reset();
    manager_.Reset();
    if (mfStarted_) MFShutdown();
}

bool H264Decoder::Open(ID3D11Device *dev, bool softwareOnly, std::string &err, int copyMode) {
    dev_ = dev;
    dev_->GetImmediateContext(&ctx_);
    HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_LITE);
    if (FAILED(hr)) return fail(err, "MFStartup", hr);
    mfStarted_ = true;
    // Microsoft's decoder: it uses the GPU through DXVA when given a device, and is the same
    // on every Windows 10/11 PC, unlike vendors' own MFTs.
    hr = CoCreateInstance(CLSID_CMSH264DecoderMFT, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&mft_));
    if (FAILED(hr)) return fail(err, "Create the H.264 decoder", hr);
    ComPtr<IMFAttributes> attrs;
    if (SUCCEEDED(mft_->GetAttributes(&attrs))) {
        attrs->SetUINT32(CODECAPI_AVLowLatencyMode, TRUE); // a frame out per frame in, no reordering delay
        UINT32 aware = 0;
        if (!softwareOnly && SUCCEEDED(attrs->GetUINT32(MF_SA_D3D11_AWARE, &aware)) && aware) {
            if (SUCCEEDED(MFCreateDXGIDeviceManager(&resetToken_, &manager_)) && SUCCEEDED(manager_->ResetDevice(dev_.Get(), resetToken_)) &&
                SUCCEEDED(mft_->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, (ULONG_PTR)manager_.Get()))) {
                hardware_ = true;
            } else {
                manager_.Reset();
            }
        }
    }
    // The attribute and ICodecAPI are two doors to the same setting; some builds only read one.
    ComPtr<ICodecAPI> api;
    if (SUCCEEDED(mft_.As(&api))) {
        VARIANT v;
        VariantInit(&v);
        v.vt = VT_UI4;
        v.ulVal = TRUE;
        lowLatency_ = SUCCEEDED(api->SetValue(&CODECAPI_AVLowLatencyMode, &v));
    }
    ComPtr<IMFMediaType> in;
    if (FAILED(hr = MFCreateMediaType(&in))) return fail(err, "MFCreateMediaType", hr);
    in->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    in->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    in->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    if (FAILED(hr = mft_->SetInputType(0, in.Get(), 0))) return fail(err, "Set the decoder's input type", hr);
    if (hardware_ && copyMode < 0) {
        ComPtr<IDXGIDevice> dxgi;
        ComPtr<IDXGIAdapter> adapter;
        DXGI_ADAPTER_DESC ad{};
        if (SUCCEEDED(dev_.As(&dxgi)) && SUCCEEDED(dxgi->GetAdapter(&adapter)) && SUCCEEDED(adapter->GetDesc(&ad)))
            copyOut_ = ad.VendorId == 0x5143; // Qualcomm (Adreno): the slow viewer in the 2026-12 tests
    } else {
        copyOut_ = hardware_ && copyMode > 0;
    }
    if (!setOutputType(err)) return false;
    mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    return true;
}

bool H264Decoder::setOutputType(std::string &err) {
    for (DWORD i = 0;; i++) {
        ComPtr<IMFMediaType> t;
        HRESULT hr = mft_->GetOutputAvailableType(0, i, &t);
        if (hr == MF_E_NO_MORE_TYPES) break;
        if (FAILED(hr)) return fail(err, "GetOutputAvailableType", hr);
        GUID sub{};
        if (FAILED(t->GetGUID(MF_MT_SUBTYPE, &sub)) || sub != MFVideoFormat_NV12) continue;
        if (FAILED(hr = mft_->SetOutputType(0, t.Get(), 0))) return fail(err, "Set the decoder's output type", hr);
        MFGetAttributeSize(t.Get(), MF_MT_FRAME_SIZE, &width_, &height_);
        UINT32 stride = 0;
        stride_ = SUCCEEDED(t->GetUINT32(MF_MT_DEFAULT_STRIDE, &stride)) && (int32_t)stride > 0 ? stride : width_;
        MFT_OUTPUT_STREAM_INFO info{};
        if (FAILED(hr = mft_->GetOutputStreamInfo(0, &info))) return fail(err, "GetOutputStreamInfo", hr);
        providesSamples_ = (info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
        outSize_ = info.cbSize;
        staging_.Reset();
        pool_.clear();
        return true;
    }
    err = "the decoder offers no NV12 output";
    return false;
}

bool H264Decoder::Decode(const uint8_t *data, size_t n, int64_t ts, std::vector<DecodedFrame> &out, std::string &err) {
    // Filler after the last slice makes this decoder wait for the next frame before it
    // releases the picture (qr_h264.h): strip it here too, whatever the host sent.
    ComPtr<IMFMediaBuffer> buf;
    HRESULT hr = MFCreateMemoryBuffer((DWORD)n, &buf);
    if (FAILED(hr)) return fail(err, "MFCreateMemoryBuffer", hr);
    BYTE *p = nullptr;
    if (FAILED(hr = buf->Lock(&p, nullptr, nullptr))) return fail(err, "Lock input", hr);
    memcpy(p, data, n);
    const size_t len = qr_h264_strip_filler(p, n);
    buf->Unlock();
    buf->SetCurrentLength((DWORD)len);
    ComPtr<IMFSample> sample;
    if (FAILED(hr = MFCreateSample(&sample))) return fail(err, "MFCreateSample", hr);
    sample->AddBuffer(buf.Get());
    sample->SetSampleTime(ts);
    hr = mft_->ProcessInput(0, sample.Get(), 0);
    if (hr == MF_E_NOTACCEPTING) {
        if (!drain(out, err)) return false;
        hr = mft_->ProcessInput(0, sample.Get(), 0);
    }
    if (FAILED(hr)) return fail(err, "ProcessInput", hr);
    return drain(out, err);
}

bool H264Decoder::drain(std::vector<DecodedFrame> &out, std::string &err) {
    for (;;) {
        MFT_OUTPUT_DATA_BUFFER ob{};
        ComPtr<IMFSample> own;
        if (!providesSamples_) {
            ComPtr<IMFMediaBuffer> b;
            HRESULT hr = MFCreateMemoryBuffer(outSize_ ? outSize_ : width_ * height_ * 3 / 2, &b);
            if (FAILED(hr) || FAILED(hr = MFCreateSample(&own))) return fail(err, "allocate an output sample", hr);
            own->AddBuffer(b.Get());
            ob.pSample = own.Get();
        }
        DWORD status = 0;
        HRESULT hr = mft_->ProcessOutput(0, 1, &ob, &status);
        if (ob.pEvents) ob.pEvents->Release();
        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) return true;
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            if (!setOutputType(err)) return false;
            continue;
        }
        if (FAILED(hr)) return fail(err, "ProcessOutput", hr);
        ComPtr<IMFSample> s;
        if (providesSamples_) s.Attach(ob.pSample); // the decoder's sample, now ours to release
        else s = own;
        if (!s) continue;
        LONGLONG t = 0;
        s->GetSampleTime(&t);
        UINT32 corrupt = 0;
        if (FAILED(s->GetUINT32(MFSampleExtension_FrameCorruption, &corrupt))) corrupt = 0;
        if (hardware_) {
            ComPtr<IMFMediaBuffer> b;
            ComPtr<IMFDXGIBuffer> db;
            DecodedFrame f;
            if (FAILED(hr = s->GetBufferByIndex(0, &b)) || FAILED(hr = b.As(&db)) ||
                FAILED(hr = db->GetResource(IID_PPV_ARGS(&f.tex))) || FAILED(hr = db->GetSubresourceIndex(&f.slice)))
                return fail(err, "read a decoded surface", hr);
            f.sample = s;
            f.ts = t;
            f.corrupt = corrupt != 0;
            if (copyOut_ && !copyOut(f, err)) return false;
            out.push_back(std::move(f));
        } else if (!upload(s.Get(), t, out, err)) {
            return false;
        } else {
            out.back().corrupt = corrupt != 0;
        }
    }
}

// copyOut_: into the next of our own textures (4: the window holds at most the picture it draws
// and the newest; reusing one any sooner only shows a newer picture, as the copy and the draw
// are ordered on the one device), and the decoder's sample is let go.
bool H264Decoder::copyOut(DecodedFrame &f, std::string &err) {
    D3D11_TEXTURE2D_DESC sd{};
    f.tex->GetDesc(&sd);
    D3D11_TEXTURE2D_DESC have{};
    if (!ring_.empty()) ring_[0]->GetDesc(&have);
    if (ring_.empty() || have.Width != sd.Width || have.Height != sd.Height || have.Format != sd.Format) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = sd.Width;
        td.Height = sd.Height;
        td.MipLevels = td.ArraySize = td.SampleDesc.Count = 1;
        td.Format = sd.Format;
        td.Usage = D3D11_USAGE_DEFAULT;
        // The decoder's own bind flags first: a driver may refuse a video processor input view
        // on a texture without them (0.28 drew black on an Adreno that way). Then shader
        // resource, then none (the software path's pool, which the renderer takes everywhere).
        const UINT keep = D3D11_BIND_DECODER | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        bool made = false;
        for (UINT flags : {sd.BindFlags & keep, (UINT)D3D11_BIND_SHADER_RESOURCE, 0u}) {
            td.BindFlags = flags;
            ring_.assign(4, nullptr);
            made = true;
            for (auto &t : ring_)
                if (FAILED(dev_->CreateTexture2D(&td, nullptr, &t))) {
                    made = false;
                    break;
                }
            if (made) break;
        }
        if (!made) {
            ring_.clear();
            copyOut_ = false; // keep the decoder's surface, as before
            return true;
        }
    }
    ComPtr<ID3D11Texture2D> dst = ring_[ringNext_++ % ring_.size()];
    ctx_->CopySubresourceRegion(dst.Get(), 0, 0, 0, 0, f.tex.Get(), f.slice, nullptr);
    f.tex = dst;
    f.slice = 0;
    f.sample.Reset();
    (void)err;
    return true;
}

bool H264Decoder::upload(IMFSample *s, int64_t ts, std::vector<DecodedFrame> &out, std::string &err) {
    HRESULT hr;
    if (!staging_) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = width_;
        td.Height = height_;
        td.MipLevels = td.ArraySize = td.SampleDesc.Count = 1;
        td.Format = DXGI_FORMAT_NV12;
        td.Usage = D3D11_USAGE_STAGING;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(hr = dev_->CreateTexture2D(&td, nullptr, &staging_))) return fail(err, "CreateTexture2D(staging)", hr);
        td.Usage = D3D11_USAGE_DEFAULT;
        td.CPUAccessFlags = 0;
        pool_.resize(4);
        for (auto &t : pool_)
            if (FAILED(hr = dev_->CreateTexture2D(&td, nullptr, &t))) return fail(err, "CreateTexture2D(NV12)", hr);
    }
    ComPtr<IMFMediaBuffer> b;
    if (FAILED(hr = s->ConvertToContiguousBuffer(&b))) return fail(err, "ConvertToContiguousBuffer", hr);
    BYTE *src = nullptr;
    DWORD len = 0;
    if (FAILED(hr = b->Lock(&src, nullptr, &len))) return fail(err, "Lock output", hr);
    const size_t need = (size_t)stride_ * height_ * 3 / 2;
    D3D11_MAPPED_SUBRESOURCE m{};
    if (len < need || FAILED(hr = ctx_->Map(staging_.Get(), 0, D3D11_MAP_WRITE, 0, &m))) {
        b->Unlock();
        return len < need ? (err = "short decoded frame", false) : fail(err, "Map(staging)", hr);
    }
    auto *dst = static_cast<uint8_t *>(m.pData);
    for (UINT32 y = 0; y < height_; y++) memcpy(dst + (size_t)y * m.RowPitch, src + (size_t)y * stride_, width_);
    const uint8_t *uv = src + (size_t)stride_ * height_;
    uint8_t *duv = dst + (size_t)m.RowPitch * height_;
    for (UINT32 y = 0; y < height_ / 2; y++) memcpy(duv + (size_t)y * m.RowPitch, uv + (size_t)y * stride_, width_);
    ctx_->Unmap(staging_.Get(), 0);
    b->Unlock();
    DecodedFrame f;
    f.tex = pool_[poolNext_++ % pool_.size()];
    ctx_->CopyResource(f.tex.Get(), staging_.Get());
    f.ts = ts;
    out.push_back(std::move(f));
    return true;
}

} // namespace qr
