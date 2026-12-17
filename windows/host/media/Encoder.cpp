#include "Encoder.h"
#include <codecapi.h>
#include <d3d10.h>
#include <d3d11.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <strmif.h>
#include <wmcodecdsp.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <mutex>

// QuicRemote: Encoder::setProp with the property's name for its log line.
#define QR_SET(prop, val) setProp(prop, val, #prop)

namespace tv {
namespace {

std::atomic<int> g_h264GopFrames{0};
std::atomic<int> g_vbvFrames{0};
std::mutex g_tuningMu;
EncoderTuning g_tuning;

// QuicRemote: one outstanding BeginGetEvent at a time; Wait gives up after a time limit. A
// request still pending after a time out stays with this object (MF holds a reference to it
// until it answers, at the latest when the encoder shuts down), and the encoder is given up.
class EventWaiter final : public IMFAsyncCallback {
public:
    explicit EventWaiter(IMFMediaEventGenerator* gen) : gen_(gen), done_(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}
    ~EventWaiter() { if (done_) CloseHandle(done_); }
    // S_OK with evt, HRESULT_FROM_WIN32(WAIT_TIMEOUT), or the failure.
    HRESULT Wait(DWORD ms, ComPtr<IMFMediaEvent>& evt) {
        if (!done_) return E_OUTOFMEMORY;
        if (!pending_) {
            ResetEvent(done_);
            got_.Reset();
            const HRESULT hr = gen_->BeginGetEvent(this, nullptr);
            if (FAILED(hr)) return hr;
            pending_ = true;
        }
        if (WaitForSingleObject(done_, ms) != WAIT_OBJECT_0) return HRESULT_FROM_WIN32(WAIT_TIMEOUT);
        pending_ = false;
        if (FAILED(hr_)) return hr_;
        evt = std::move(got_);
        return evt ? S_OK : E_UNEXPECTED;
    }
    // After the encoder shut down: a request left pending by a time out is answered then
    // (MF_E_SHUTDOWN); wait for that, so nothing of MF runs after MFShutdown.
    void Drain(DWORD ms) {
        if (pending_ && done_) WaitForSingleObject(done_, ms);
        pending_ = false;
    }
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFAsyncCallback)) {
            *ppv = static_cast<IMFAsyncCallback*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&ref_); }
    STDMETHODIMP_(ULONG) Release() override {
        const ULONG n = InterlockedDecrement(&ref_);
        if (!n) delete this;
        return n;
    }
    STDMETHODIMP GetParameters(DWORD*, DWORD*) override { return E_NOTIMPL; }
    STDMETHODIMP Invoke(IMFAsyncResult* result) override {
        ComPtr<IMFMediaEvent> e;
        hr_ = gen_->EndGetEvent(result, &e);
        got_ = std::move(e);
        SetEvent(done_);
        return S_OK;
    }

private:
    LONG ref_ = 1;
    ComPtr<IMFMediaEventGenerator> gen_;
    HANDLE done_;
    ComPtr<IMFMediaEvent> got_;
    HRESULT hr_ = S_OK;
    bool pending_ = false;
};

bool requireHr(HRESULT hr, const char* op, std::string* err) {
    if (SUCCEEDED(hr)) return true;
    if (err) {
        char buf[128];
        std::snprintf(buf, sizeof(buf), "%s (HRESULT 0x%08lX)", op, static_cast<unsigned long>(hr));
        *err = buf;
    }
    return false;
}

bool createDxgiSurfaceBuffer(ID3D11Texture2D* tex, ComPtr<IMFMediaBuffer>& buffer, std::string* err) {
    if (!requireHr(MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), tex, 0, FALSE, &buffer),
                   "MFCreateDXGISurfaceBuffer", err))
        return false;
    ComPtr<IMF2DBuffer> buf2d;
    if (SUCCEEDED(buffer.As(&buf2d))) {
        DWORD len = 0;
        if (SUCCEEDED(buf2d->GetContiguousLength(&len))) buffer->SetCurrentLength(len);
    }
    return true;
}

// {9A3E2D4B-6C15-4D88-9F42-51B7D08A2E31}
constexpr GUID kTextureLeaseKey = {
    0x9a3e2d4b, 0x6c15, 0x4d88, {0x9f, 0x42, 0x51, 0xb7, 0xd0, 0x8a, 0x2e, 0x31}
};

std::string wideToUtf8(const wchar_t* w) {
    if (!w || !*w) return {};
    int len = static_cast<int>(wcslen(w));
    int n = WideCharToMultiByte(CP_UTF8, 0, w, len, nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, len, out.data(), n, nullptr, nullptr);
    return out;
}

HRESULT setU32(ICodecAPI* api, const GUID& prop, UINT32 val) {
    if (!api) return E_POINTER;
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_UI4;
    v.ulVal = val;
    return api->SetValue(&prop, &v);
}

void setBool(ICodecAPI* api, const GUID& prop, bool val) {
    if (!api) return;
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_BOOL;
    v.boolVal = val ? VARIANT_TRUE : VARIANT_FALSE;
    api->SetValue(&prop, &v);
}

bool adapterInfo(ID3D11Device* device, LUID& outLuid, UINT& outVendorId, std::string* err) {
    ComPtr<IDXGIDevice> dxgi;
    if (!requireHr(device->QueryInterface(IID_PPV_ARGS(&dxgi)), "Query IDXGIDevice", err)) return false;
    ComPtr<IDXGIAdapter> adapter;
    if (!requireHr(dxgi->GetAdapter(&adapter), "Get DXGI adapter", err)) return false;
    DXGI_ADAPTER_DESC desc{};
    if (!requireHr(adapter->GetDesc(&desc), "Get adapter desc", err)) return false;
    outLuid = desc.AdapterLuid;
    outVendorId = desc.VendorId;
    return true;
}

} // namespace

void setH264GopFrames(int frames) { g_h264GopFrames.store(frames); }
void setVbvFrames(int frames) { g_vbvFrames.store(frames); }

void setEncoderTuning(const EncoderTuning& tuning) {
    std::lock_guard lock(g_tuningMu);
    g_tuning = tuning;
}

EncoderTuning encoderTuning() {
    std::lock_guard lock(g_tuningMu);
    return g_tuning;
}

// QuicRemote: a codec property, and one line when this encoder refuses it (vendors differ on
// what they take, and on what they take again mid-stream).
bool Encoder::setProp(const GUID& prop, UINT32 val, const char* name) {
    const HRESULT hr = setU32(codecApi_.Get(), prop, val);
    if (SUCCEEDED(hr)) return true;
    if (std::find(refused_.begin(), refused_.end(), name) == refused_.end()) {
        refused_.push_back(name);
        std::fprintf(stderr, "encoder %s: %s %u refused (0x%08lx)\n", friendlyName_.c_str(), name + 9 /* past CODECAPI_ */,
                     (unsigned)val, (unsigned long)hr);
    }
    return false;
}

// QuicRemote: where the capture should draw its next picture: a pool slot the encoder holds no
// sample of. An async MFT keeps the samples it was given, so drawing into a slot still queued
// there would change a picture under it (a garbled frame that later frames build on). Not the
// last picture sent either, while another slot will do: a still resend uses that one. Grows
// like acquirePoolTexture, to 16; past that, none (the source draws into its own texture and
// encode copies it once a slot is free).
ID3D11Texture2D* Encoder::inputTarget() {
    if (!directInput_ || pool_.empty()) return nullptr;
    const size_t n = pool_.size();
    int spare = -1;
    for (size_t i = 0; i < n; ++i) {
        const size_t k = (poolIndex_ + i) % n;
        if (pool_[k].token->inUse()) continue;
        if (static_cast<int>(k) != lastSubmitted_) return pool_[k].texture.Get();
        spare = static_cast<int>(k);
    }
    if (n < 16) {
        ComPtr<ID3D11Texture2D> tex;
        if (createPoolTexture(tex, nullptr)) {
            ComPtr<PoolToken> token;
            token.Attach(new PoolToken());
            pool_.push_back({tex, std::move(token)});
            return tex.Get();
        }
    }
    return spare >= 0 ? pool_[static_cast<size_t>(spare)].texture.Get() : nullptr;
}

bool Encoder::waitEvent(ComPtr<IMFMediaEvent>& evt, const char* op, std::string* err) {
    if (!waitMs_ || !waiter_) return requireHr(events_->GetEvent(0, &evt), op, err);
    const HRESULT hr = static_cast<EventWaiter*>(waiter_.Get())->Wait(waitMs_, evt);
    if (hr == HRESULT_FROM_WIN32(WAIT_TIMEOUT)) {
        if (err) *err = std::string(op) + ": the encoder answered nothing for " + std::to_string(waitMs_) + " ms";
        return false;
    }
    return requireHr(hr, op, err);
}

std::vector<std::string> encoders(UINT /*vendor*/, VideoCodec codec) {
    return {codec == VideoCodec::H265 ? "hevc_mf" : "h264_mf"};
}

Encoder::Encoder() = default;

Encoder::~Encoder() {
    if (mft_) {
        mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
        mft_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
        ComPtr<IMFShutdown> shutdown;
        if (SUCCEEDED(mft_.As(&shutdown))) shutdown->Shutdown();
    }
    if (waiter_) static_cast<EventWaiter*>(waiter_.Get())->Drain(500);
    waiter_.Reset();
    codecApi_.Reset();
    events_.Reset();
    mft_.Reset();
    dxgiManager_.Reset();
    pool_.clear();
    staging_.Reset();
    context_.Reset();
    captureContext_.Reset();
    encodeDevice_.Reset();
    if (mfStarted_) MFShutdown();
}

bool Encoder::open(ID3D11Device* device, const std::string& backend, int w, int h, int fps, int bitrate,
                   ID3D11Device* encodeDevice, std::string* err, H264Profile h264Profile) {
    if (!requireHr(MFStartup(MF_VERSION, MFSTARTUP_LITE), "MFStartup", err)) return false;
    mfStarted_ = true;

    software_ = (backend == "h264_mf_software");
    const EncoderTuning tuning = encoderTuning();
    waitMs_ = tuning.waitMs;
    directInput_ = false;
    lastSubmitted_ = -1;
    lastSource_ = nullptr;
    stillNoCopy_ = tuning.directInput;
    requestedBitrate_ = 0;
    vbrRateControl_ = false;
    nvencVbr_ = false;
    const bool hevc = backend.starts_with("hevc_");
    profileName_ = hevc ? "main" : "";
    if (!encodeDevice) encodeDevice = device;
    encodeDevice_ = encodeDevice;
    if (encodeDevice_) encodeDevice_->GetImmediateContext(&context_);
    width_ = w;
    height_ = h;
    fps_ = std::max(1, fps);
    targetBitrate_ = std::max(1, bitrate);
    appliedBitrate_ = targetBitrate_;
    lastPts_ = 0;
    lastMfTime_ = 0;
    hasLastPts_ = false;
    pendingNeedInput_ = false;
    for (auto& e : ptsRing_) e.valid = false;
    ptsWrite_ = 0;

    if ((software_ && device) || (device && device != encodeDevice)) {
        device->GetImmediateContext(&captureContext_);
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = w;
        desc.Height = h;
        desc.Format = DXGI_FORMAT_NV12;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_STAGING;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (!setHrError(device->CreateTexture2D(&desc, nullptr, &staging_), "Create fallback readback surface", err))
            return false;
    }

    const GUID outSubtype = hevc ? MFVideoFormat_HEVC : MFVideoFormat_H264;
    MFT_REGISTER_TYPE_INFO inInfo{MFMediaType_Video, MFVideoFormat_NV12};
    MFT_REGISTER_TYPE_INFO outInfo{MFMediaType_Video, outSubtype};

    IMFActivate** activates = nullptr;
    UINT32 count = 0;
    if (software_) {
        MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER,
                  MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER,
                  nullptr, &outInfo, &activates, &count);
    } else {
        if (!encodeDevice) {
            if (err) *err = "No D3D11 device for hardware encoder";
            return false;
        }
        ComPtr<IMFAttributes> enumAttrs;
        if (!requireHr(MFCreateAttributes(&enumAttrs, 1), "Create MFT enum attributes", err)) return false;
        LUID luid{};
        UINT vendorId = 0;
        if (!adapterInfo(encodeDevice, luid, vendorId, err)) return false;
        vbrRateControl_ = (vendorId == 0x8086);
        nvencVbr_ = (vendorId == 0x10DE);
        if (!requireHr(enumAttrs->SetBlob(MFT_ENUM_ADAPTER_LUID, reinterpret_cast<const UINT8*>(&luid), sizeof(luid)),
                       "Set adapter LUID", err))
            return false;
        if (!requireHr(MFTEnum2(MFT_CATEGORY_VIDEO_ENCODER,
                                MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER,
                                &inInfo, &outInfo, enumAttrs.Get(), &activates, &count),
                       "Enumerate hardware video encoder for adapter", err))
            return false;
    }

    HRESULT actHr = E_FAIL;
    for (UINT32 i = 0; i < count; ++i) {
        ComPtr<IMFTransform> candidate;
        actHr = activates[i]->ActivateObject(IID_PPV_ARGS(&candidate));
        if (SUCCEEDED(actHr) && candidate) {
            wchar_t* nameBuf = nullptr;
            UINT32 nameLen = 0;
            if (SUCCEEDED(activates[i]->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &nameBuf, &nameLen)) && nameBuf) {
                friendlyName_ = wideToUtf8(nameBuf);
                CoTaskMemFree(nameBuf);
            }
            mft_ = std::move(candidate);
            break;
        }
    }
    for (UINT32 i = 0; i < count; ++i) activates[i]->Release();
    if (activates) CoTaskMemFree(activates);
    if (!mft_ && software_ && !hevc) {
        static constexpr CLSID kMsH264EncoderMft = {
            0x6ca50344, 0x051a, 0x4ded, {0x97, 0x79, 0xa4, 0x33, 0x05, 0x16, 0x5e, 0x35}
        };
        actHr = CoCreateInstance(kMsH264EncoderMft, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&mft_));
        if (SUCCEEDED(actHr) && mft_) {
            friendlyName_ = "H264 Encoder MFT";
        }
    }
    if (!mft_) {
        if (count == 0 && FAILED(actHr)) {
            if (err) *err = "No Media Foundation encoder available for " + backend;
            return false;
        }
        return requireHr(actHr, "Activate video encoder MFT", err);
    }

    ComPtr<IMFAttributes> mftAttrs;
    if (SUCCEEDED(mft_->GetAttributes(&mftAttrs)) && mftAttrs) {
        UINT32 isAsync = 0;
        if (SUCCEEDED(mftAttrs->GetUINT32(MF_TRANSFORM_ASYNC, &isAsync)) && isAsync) {
            if (!requireHr(mftAttrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE), "Unlock async MFT", err)) return false;
            if (!requireHr(mft_.As(&events_), "Query IMFMediaEventGenerator", err)) return false;
            async_ = true;
            if (waitMs_) waiter_.Attach(new EventWaiter(events_.Get()));
        }
    }

    if (!software_) {
        ComPtr<ID3D10Multithread> mt;
        if (SUCCEEDED(encodeDevice_->QueryInterface(IID_PPV_ARGS(&mt)))) mt->SetMultithreadProtected(TRUE);
        UINT resetToken = 0;
        if (!requireHr(MFCreateDXGIDeviceManager(&resetToken, &dxgiManager_), "MFCreateDXGIDeviceManager", err)) return false;
        if (!requireHr(dxgiManager_->ResetDevice(encodeDevice_.Get(), resetToken), "ResetDevice on DXGI manager", err)) return false;
        if (!requireHr(mft_->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, reinterpret_cast<ULONG_PTR>(dxgiManager_.Get())),
                       "Attach D3D11 device manager to MFT", err))
            return false;

        // QuicRemote: render targets the capture's colour pass draws into (no copy), when it
        // runs on this device. A driver that won't make them keeps the copy, as upstream.
        directInput_ = tuning.directInput && !staging_ && device == encodeDevice;
        poolRtv_ = directInput_;
        pool_.clear();
        pool_.reserve(4);
        for (int i = 0; i < 4; ++i) {
            ComPtr<ID3D11Texture2D> tex;
            std::string texErr;
            if (!createPoolTexture(tex, &texErr)) {
                if (poolRtv_) {
                    directInput_ = poolRtv_ = false;
                    pool_.clear();
                    i = -1;
                    continue;
                }
                if (err) *err = texErr;
                return false;
            }
            ComPtr<PoolToken> token;
            token.Attach(new PoolToken());
            pool_.push_back({std::move(tex), std::move(token)});
        }
    }

    DWORD inCount = 0, outCount = 0;
    if (SUCCEEDED(mft_->GetStreamCount(&inCount, &outCount)) && inCount > 0 && outCount > 0) {
        std::vector<DWORD> inIds(inCount), outIds(outCount);
        if (SUCCEEDED(mft_->GetStreamIDs(inCount, inIds.data(), outCount, outIds.data()))) {
            inStreamId_ = inIds[0];
            outStreamId_ = outIds[0];
        }
    }

    mft_.As(&codecApi_);
    const UINT32 rcMode = (vbrRateControl_ || nvencVbr_)
        ? eAVEncCommonRateControlMode_PeakConstrainedVBR
        : eAVEncCommonRateControlMode_CBR;
    QR_SET(CODECAPI_AVEncCommonRateControlMode, rcMode);
    if (vbrRateControl_) {
        QR_SET(CODECAPI_AVEncCommonMaxBitRate, 100000000u);
    } else if (nvencVbr_) {
        QR_SET(CODECAPI_AVEncVideoMinQP, 20u);
        QR_SET(CODECAPI_AVEncCommonBufferSize, static_cast<UINT32>(std::max(1, bitrate / 2)));
    } else {
        QR_SET(CODECAPI_AVEncCommonBufferSize, static_cast<UINT32>(std::max(1, bitrate / 2)));
    }
    vbvFrames_ = g_vbvFrames.load();
    keyBudgetFrames_ = tuning.keyBudgetFrames;
    applyBitrate(targetBitrate_);
    setBool(codecApi_.Get(), CODECAPI_AVLowLatencyMode, true);
    QR_SET(CODECAPI_AVEncMPVDefaultBPictureCount, 0);
    const int h264Gop = g_h264GopFrames.load();
    QR_SET(CODECAPI_AVEncMPVGOPSize,
           static_cast<UINT32>(hevc ? std::min(7200, fps_ * 240) : (h264Gop > 0 ? h264Gop : fps_ * 4)));
    QR_SET(CODECAPI_AVEncCommonQualityVsSpeed,
           static_cast<UINT32>(!software_ && tuning.qualityVsSpeed >= 0 ? std::min(tuning.qualityVsSpeed, 100) : 50));
    if (tuning.displayRemoting) QR_SET(CODECAPI_AVScenarioInfo, eAVScenarioInfo_DisplayRemoting);
    if (tuning.maxQp > 0) QR_SET(CODECAPI_AVEncVideoMaxQP, static_cast<UINT32>(tuning.maxQp)); // QuicRemote

    ComPtr<IMFMediaType> outType;
    if (!requireHr(MFCreateMediaType(&outType), "Create output media type", err) ||
        !requireHr(outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video), "Set output major type", err) ||
        !requireHr(outType->SetGUID(MF_MT_SUBTYPE, outSubtype), "Set output subtype", err) ||
        !requireHr(outType->SetUINT32(MF_MT_AVG_BITRATE, static_cast<UINT32>(bitrate)), "Set output bitrate", err) ||
        !requireHr(MFSetAttributeSize(outType.Get(), MF_MT_FRAME_SIZE, w, h), "Set output frame size", err) ||
        !requireHr(MFSetAttributeRatio(outType.Get(), MF_MT_FRAME_RATE, fps_, 1), "Set output frame rate", err) ||
        !requireHr(MFSetAttributeRatio(outType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1), "Set output PAR", err) ||
        !requireHr(outType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive), "Set output interlace", err))
        return false;
    outType->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
    outType->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
    outType->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_sRGB);
    outType->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
    HRESULT hr = E_FAIL;
    if (hevc) {
        outType->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH265VProfile_Main_420_8);
        hr = mft_->SetOutputType(outStreamId_, outType.Get(), 0);
    } else {
        static constexpr UINT32 kProfiles[] = {
            eAVEncH264VProfile_High,
            eAVEncH264VProfile_Main,
            eAVEncH264VProfile_ConstrainedBase,
            eAVEncH264VProfile_Base
        };
        const size_t start = (h264Profile == H264Profile::High) ? 0
                           : (h264Profile == H264Profile::Main) ? 1 : 2;
        static constexpr const char* kProfileNames[] = {"high", "main", "constrained baseline", "baseline"};
        for (size_t i = start; i < sizeof(kProfiles) / sizeof(kProfiles[0]); ++i) {
            outType->SetUINT32(MF_MT_MPEG2_PROFILE, kProfiles[i]);
            hr = mft_->SetOutputType(outStreamId_, outType.Get(), 0);
            if (SUCCEEDED(hr)) {
                profileName_ = kProfileNames[i];
                break;
            }
        }
    }
    if (FAILED(hr)) {
        outType->DeleteItem(MF_MT_MPEG2_PROFILE);
        hr = mft_->SetOutputType(outStreamId_, outType.Get(), 0);
        profileName_ = "the encoder's default";
    }
    if (FAILED(hr)) return requireHr(hr, ("SetOutputType [" + friendlyName_ + "]").c_str(), err);

    ComPtr<IMFMediaType> inType;
    if (!requireHr(MFCreateMediaType(&inType), "Create input media type", err) ||
        !requireHr(inType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video), "Set input major type", err) ||
        !requireHr(inType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12), "Set input subtype", err) ||
        !requireHr(MFSetAttributeSize(inType.Get(), MF_MT_FRAME_SIZE, w, h), "Set input frame size", err) ||
        !requireHr(MFSetAttributeRatio(inType.Get(), MF_MT_FRAME_RATE, fps_, 1), "Set input frame rate", err) ||
        !requireHr(MFSetAttributeRatio(inType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1), "Set input PAR", err) ||
        !requireHr(inType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive), "Set input interlace", err))
        return false;
    inType->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
    inType->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
    inType->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_sRGB);
    inType->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
    if (!requireHr(mft_->SetInputType(inStreamId_, inType.Get(), 0), "SetInputType", err)) return false;

    QR_SET(CODECAPI_AVEncCommonRateControlMode, rcMode);
    if (vbrRateControl_) {
        QR_SET(CODECAPI_AVEncCommonMaxBitRate, 100000000u);
    } else if (nvencVbr_) {
        QR_SET(CODECAPI_AVEncVideoMinQP, 20u);
        QR_SET(CODECAPI_AVEncCommonBufferSize, static_cast<UINT32>(std::max(1, bitrate / 2)));
    }
    setBool(codecApi_.Get(), CODECAPI_AVLowLatencyMode, true);
    if (tuning.displayRemoting) QR_SET(CODECAPI_AVScenarioInfo, eAVScenarioInfo_DisplayRemoting);
    if (tuning.maxQp > 0) QR_SET(CODECAPI_AVEncVideoMaxQP, static_cast<UINT32>(tuning.maxQp)); // QuicRemote
    applyBitrate(targetBitrate_);

    MFT_OUTPUT_STREAM_INFO streamInfo{};
    if (!requireHr(mft_->GetOutputStreamInfo(outStreamId_, &streamInfo), "GetOutputStreamInfo", err)) return false;
    providesSamples_ = (streamInfo.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
    outBufferSize_ = std::max<DWORD>(streamInfo.cbSize, 1024 * 1024);

    if (!requireHr(mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0), "Begin streaming", err)) return false;
    return requireHr(mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0), "Start of stream", err);
}

void Encoder::applyBitrate(int bitrate) {
    if (!codecApi_ || bitrate <= 0) return;
    requestedBitrate_ = bitrate;
    // An async encoder reads these on its own thread, so it can see them between two calls.
    // Raise the ceiling before the mean and lower it after, so the mean is never above the
    // maximum: Intel's Quick Sync encoder failed the next frame after a raise, now and then.
    const bool raising = bitrate > appliedBitrate_;
    appliedBitrate_ = bitrate;
    auto mean = [&] { QR_SET(CODECAPI_AVEncCommonMeanBitRate, static_cast<UINT32>(bitrate)); };
    auto ceiling = [&] {
        if (!vbrRateControl_) {
            QR_SET(CODECAPI_AVEncCommonMaxBitRate, static_cast<UINT32>(bitrate));
        }
        if (vbvFrames_ > 0) {
            QR_SET(CODECAPI_AVEncCommonBufferSize,
                   static_cast<UINT32>(std::max<int64_t>(1, static_cast<int64_t>(bitrate) * vbvFrames_ / std::max(1, fps_))));
        }
    };
    if (raising) {
        ceiling();
        mean();
    } else {
        mean();
        ceiling();
    }
}

void Encoder::setBitrate(int bitrate) {
    // Applied with the next frame, once the encoder asks for it (submitSample), never while an
    // async encoder may be in the middle of one.
    if (bitrate <= 0) return;
    targetBitrate_ = bitrate;
}

bool Encoder::drainOutput(const Packet& callback, std::string* err) {
    MFT_OUTPUT_DATA_BUFFER outBuf{};
    outBuf.dwStreamID = outStreamId_;
    ComPtr<IMFSample> allocSample;
    if (!providesSamples_) {
        if (!requireHr(MFCreateSample(&allocSample), "Create output sample", err)) return false;
        ComPtr<IMFMediaBuffer> buf;
        if (!requireHr(MFCreateMemoryBuffer(outBufferSize_, &buf), "Create output buffer", err)) return false;
        if (!requireHr(allocSample->AddBuffer(buf.Get()), "Add output buffer", err)) return false;
        outBuf.pSample = allocSample.Get();
    }

    DWORD status = 0;
    HRESULT hr = mft_->ProcessOutput(0, 1, &outBuf, &status);
    if (outBuf.pEvents) outBuf.pEvents->Release();
    if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) return true;
    if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
        ComPtr<IMFMediaType> newType;
        if (SUCCEEDED(mft_->GetOutputAvailableType(outStreamId_, 0, &newType))) {
            mft_->SetOutputType(outStreamId_, newType.Get(), 0);
            MFT_OUTPUT_STREAM_INFO info{};
            if (SUCCEEDED(mft_->GetOutputStreamInfo(outStreamId_, &info))) {
                providesSamples_ = (info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
                outBufferSize_ = std::max<DWORD>(info.cbSize, 1024 * 1024);
            }
        }
        return true;
    }
    if (!requireHr(hr, "ProcessOutput", err)) return false;

    ComPtr<IMFSample> sample;
    if (providesSamples_) {
        sample.Attach(outBuf.pSample);
    } else {
        sample = allocSample;
    }
    if (!sample) return true;

    ComPtr<IMFMediaBuffer> contig;
    if (!requireHr(sample->ConvertToContiguousBuffer(&contig), "ConvertToContiguousBuffer", err)) return false;
    BYTE* ptr = nullptr;
    DWORD curLen = 0;
    if (!requireHr(contig->Lock(&ptr, nullptr, &curLen), "Lock output buffer", err)) return false;

    LONGLONG sampleTime = 0;
    sample->GetSampleTime(&sampleTime);
    int64_t outPts = sampleTime * 9 / 1000;
    for (auto& e : ptsRing_) {
        if (e.valid && e.mfTime == sampleTime) {
            outPts = e.pts;
            e.valid = false;
            break;
        }
    }
    UINT32 cleanPoint = 0;
    sample->GetUINT32(MFSampleExtension_CleanPoint, &cleanPoint);

    EncodedPacket packet{ptr, curLen, outPts, cleanPoint != 0};
    UINT64 qp = 0; // QuicRemote: the frame's QP, from encoders that say (H.264: the low 16 bits)
    if (SUCCEEDED(sample->GetUINT64(MFSampleExtension_VideoEncodeQP, &qp))) packet.qp = static_cast<int>(qp & 0xffff);
    callback(packet);
    contig->Unlock();
    return true;
}

bool Encoder::encode(ID3D11Texture2D* texture, int64_t pts, bool key, const Packet& callback,
                     std::string* err, bool isStaticSettle) {
    ComPtr<IMFSample> sample;
    if (!requireHr(MFCreateSample(&sample), "MFCreateSample", err)) return false;
    ComPtr<IMFMediaBuffer> buffer;

    if (software_) {
        captureContext_->CopyResource(staging_.Get(), texture);
        D3D11_MAPPED_SUBRESOURCE src{};
        if (!setHrError(captureContext_->Map(staging_.Get(), 0, D3D11_MAP_READ, 0, &src), "Read fallback frame", err))
            return false;
        const DWORD nv12Size = static_cast<DWORD>(width_ * height_ * 3 / 2);
        HRESULT hr = MFCreateMemoryBuffer(nv12Size, &buffer);
        if (FAILED(hr)) {
            captureContext_->Unmap(staging_.Get(), 0);
            return requireHr(hr, "MFCreateMemoryBuffer", err);
        }
        BYTE* dst = nullptr;
        hr = buffer->Lock(&dst, nullptr, nullptr);
        if (FAILED(hr)) {
            captureContext_->Unmap(staging_.Get(), 0);
            return requireHr(hr, "Lock software buffer", err);
        }
        auto* row = static_cast<const uint8_t*>(src.pData);
        for (int y = 0; y < height_ * 3 / 2; ++y) {
            memcpy(dst + y * width_, row, width_);
            row += src.RowPitch;
        }
        captureContext_->Unmap(staging_.Get(), 0);
        buffer->Unlock();
        buffer->SetCurrentLength(nv12Size);
    } else {
        // QuicRemote: no copy when the picture is already in our pool: the source drew it there
        // (inputTarget), or it is a still resend of the last picture sent. Either way the slot's
        // lease goes on the sample, so the slot isn't handed out again while the encoder holds
        // it. Anything else is copied into a free slot (acquirePoolTexture), as upstream does.
        int slot = -1;
        for (size_t i = 0; i < pool_.size(); ++i)
            if (pool_[i].texture.Get() == texture) slot = static_cast<int>(i);
        if (slot < 0 && isStaticSettle && stillNoCopy_ && lastSubmitted_ >= 0 && lastSource_ == texture)
            slot = lastSubmitted_; // the same picture as the last one sent, already in the pool
        const bool copy = slot < 0;
        ComPtr<ID3D11Texture2D> dstTex;
        if (!copy) {
            auto& s = pool_[static_cast<size_t>(slot)];
            if (!requireHr(sample->SetUnknown(kTextureLeaseKey, s.token.Get()), "Attach texture lease", err)) return false;
            dstTex = s.texture;
        } else {
            if (!acquirePoolTexture(sample.Get(), dstTex, err)) return false;
            for (size_t i = 0; i < pool_.size(); ++i)
                if (pool_[i].texture.Get() == dstTex.Get()) slot = static_cast<int>(i);
        }
        lastSubmitted_ = slot; // -1: a texture past the pool's 16, never resent from
        lastSource_ = texture;
        if (!copy) {
            // already there
        } else if (staging_) {
            captureContext_->CopyResource(staging_.Get(), texture);
            D3D11_MAPPED_SUBRESOURCE src{};
            if (!setHrError(captureContext_->Map(staging_.Get(), 0, D3D11_MAP_READ, 0, &src), "Read cross-GPU frame", err))
                return false;
            context_->UpdateSubresource(dstTex.Get(), 0, nullptr, src.pData, src.RowPitch, 0);
            captureContext_->Unmap(staging_.Get(), 0);
        } else {
            context_->CopySubresourceRegion(dstTex.Get(), 0, 0, 0, 0, texture, 0, nullptr);
        }
        if (!createDxgiSurfaceBuffer(dstTex.Get(), buffer, err)) return false;
    }

    if (!requireHr(sample->AddBuffer(buffer.Get()), "Add input buffer", err)) return false;
    return submitSample(sample.Get(), pts, key, callback, err, isStaticSettle);
}

bool Encoder::createPoolTexture(ComPtr<ID3D11Texture2D>& out, std::string* err) {
    D3D11_TEXTURE2D_DESC td{};
    td.Width = static_cast<UINT>(width_);
    td.Height = static_cast<UINT>(height_);
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_NV12;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | (poolRtv_ ? D3D11_BIND_RENDER_TARGET : 0u); // QuicRemote: inputTarget
    return requireHr(encodeDevice_->CreateTexture2D(&td, nullptr, &out), "Create encoder NV12 texture", err);
}

bool Encoder::acquirePoolTexture(IMFSample* sample, ComPtr<ID3D11Texture2D>& out, std::string* err) {
    if (!context_ || !encodeDevice_) {
        if (err) *err = "Hardware encoder device context not ready";
        return false;
    }
    const size_t n = pool_.size();
    for (size_t i = 0; i < n; ++i) {
        auto& slot = pool_[(poolIndex_ + i) % n];
        if (!slot.token->inUse()) {
            poolIndex_ = (poolIndex_ + i + 1) % n;
            if (!requireHr(sample->SetUnknown(kTextureLeaseKey, slot.token.Get()), "Attach texture lease", err))
                return false;
            out = slot.texture;
            return true;
        }
    }
    ComPtr<ID3D11Texture2D> tex;
    if (!createPoolTexture(tex, err)) return false;
    if (pool_.size() < 16) {
        ComPtr<PoolToken> token;
        token.Attach(new PoolToken());
        if (!requireHr(sample->SetUnknown(kTextureLeaseKey, token.Get()), "Attach texture lease", err))
            return false;
        pool_.push_back({tex, std::move(token)});
        poolIndex_ = 0;
    }
    out = std::move(tex);
    return true;
}

bool Encoder::encodeNv12(const uint8_t* nv12, int64_t pts, bool key, const Packet& callback,
                         std::string* err, bool isStaticSettle) {
    if (!nv12) {
        if (err) *err = "Missing NV12 frame";
        return false;
    }
    ComPtr<IMFSample> sample;
    if (!requireHr(MFCreateSample(&sample), "MFCreateSample", err)) return false;
    ComPtr<IMFMediaBuffer> buffer;
    if (software_) {
        const DWORD nv12Size = static_cast<DWORD>(width_ * height_ * 3 / 2);
        if (!requireHr(MFCreateMemoryBuffer(nv12Size, &buffer), "MFCreateMemoryBuffer", err)) return false;
        BYTE* dst = nullptr;
        if (!requireHr(buffer->Lock(&dst, nullptr, nullptr), "Lock software buffer", err)) return false;
        memcpy(dst, nv12, nv12Size);
        buffer->Unlock();
        buffer->SetCurrentLength(nv12Size);
    } else {
        ComPtr<ID3D11Texture2D> dstTex;
        if (!acquirePoolTexture(sample.Get(), dstTex, err)) return false;
        context_->UpdateSubresource(dstTex.Get(), 0, nullptr, nv12, static_cast<UINT>(width_), 0);
        if (!createDxgiSurfaceBuffer(dstTex.Get(), buffer, err)) return false;
    }
    if (!requireHr(sample->AddBuffer(buffer.Get()), "Add input buffer", err)) return false;
    return submitSample(sample.Get(), pts, key, callback, err, isStaticSettle);
}

bool Encoder::submitSample(IMFSample* sample, int64_t pts, bool key, const Packet& callback,
                           std::string* err, bool isStaticSettle) {
    const LONGLONG frameDur = 10000000LL / fps_;
    const LONGLONG maxDur = isStaticSettle
        ? std::max<LONGLONG>(frameDur, 2500000LL)
        : (frameDur * 2LL);
    LONGLONG sampleDur = frameDur;
    LONGLONG mfTime = 0;
    if (hasLastPts_) {
        const int64_t deltaPts = static_cast<int32_t>(static_cast<uint32_t>(pts) - static_cast<uint32_t>(lastPts_));
        if (deltaPts > 0) {
            const LONGLONG elapsed100ns = (deltaPts * 1000LL) / 9LL;
            sampleDur = std::clamp<LONGLONG>(elapsed100ns, frameDur, maxDur);
        }
        mfTime = lastMfTime_ + sampleDur;
    }
    lastPts_ = pts;
    lastMfTime_ = mfTime;
    hasLastPts_ = true;
    int effectiveBitrate = 0;
    if (targetBitrate_ > 0) {
        effectiveBitrate = targetBitrate_;
        if (!vbrRateControl_ && isStaticSettle && sampleDur > frameDur) {
            const int64_t scaled = (static_cast<int64_t>(targetBitrate_) * sampleDur) / frameDur;
            const int64_t cap = std::min<int64_t>(static_cast<int64_t>(targetBitrate_) * 8LL, 100000000LL);
            effectiveBitrate = static_cast<int>(std::clamp<int64_t>(scaled, targetBitrate_, cap));
        }
    }
    // QuicRemote (EncoderTuning::keyBudgetFrames): a keyframe may spend that many frames' worth
    // of bits instead of being squeezed into one frame's (blocky until the refinements caught
    // up). The buffer size alone doesn't do it: AMD's first keyframe followed the bitrate and
    // ignored the buffer. The next frame's applyBitrate puts the rate back, as after a settle.
    if (key && keyBudgetFrames_ > 1 && effectiveBitrate > 0)
        effectiveBitrate = static_cast<int>(std::min<int64_t>(static_cast<int64_t>(effectiveBitrate) * keyBudgetFrames_, 100000000LL));
    ptsRing_[ptsWrite_++ & 63u] = {mfTime, pts, true};
    if (!requireHr(sample->SetSampleTime(mfTime), "SetSampleTime", err)) return false;
    if (!requireHr(sample->SetSampleDuration(sampleDur), "SetSampleDuration", err)) return false;

    if (async_) {
        while (!pendingNeedInput_) {
            ComPtr<IMFMediaEvent> evt;
            if (!waitEvent(evt, "GetEvent (wait input)", err)) return false;
            MediaEventType type = MEUnknown;
            if (!requireHr(evt->GetType(&type), "GetEvent type", err)) return false;
            if (type == METransformNeedInput) {
                pendingNeedInput_ = true;
            } else if (type == METransformHaveOutput) {
                if (!drainOutput(callback, err)) return false;
            } else if (type == MEError) {
                HRESULT errHr = E_FAIL;
                evt->GetStatus(&errHr);
                return requireHr(errHr, "Async MFT error event", err);
            }
        }
        pendingNeedInput_ = false;
        if (effectiveBitrate && effectiveBitrate != requestedBitrate_) applyBitrate(effectiveBitrate);
        if (key) QR_SET(CODECAPI_AVEncVideoForceKeyFrame, 1);
        HRESULT inHr = mft_->ProcessInput(inStreamId_, sample, 0);
        if (inHr == MF_E_NOTACCEPTING) {
            // It asked for input and then turned it down (seen mid-session on an Intel Quick Sync
            // encoder). It isn't ready yet: wait up to 250 ms for it to ask again, emptying any
            // output it has meanwhile, then try once more. Failing here reopened the encoder.
            const ULONGLONG until = GetTickCount64() + 250;
            bool ready = false;
            while (!ready && GetTickCount64() < until) {
                ComPtr<IMFMediaEvent> evt;
                const HRESULT evHr = events_->GetEvent(MF_EVENT_FLAG_NO_WAIT, &evt);
                if (evHr == MF_E_NO_EVENTS_AVAILABLE) {
                    Sleep(1);
                    continue;
                }
                if (!requireHr(evHr, "GetEvent (retry input)", err)) return false;
                MediaEventType type = MEUnknown;
                if (!requireHr(evt->GetType(&type), "GetEvent type", err)) return false;
                if (type == METransformNeedInput) {
                    ready = true;
                } else if (type == METransformHaveOutput) {
                    if (!drainOutput(callback, err)) return false;
                } else if (type == MEError) {
                    HRESULT errHr = E_FAIL;
                    evt->GetStatus(&errHr);
                    return requireHr(errHr, "Async MFT error event", err);
                }
            }
            if (ready) inHr = mft_->ProcessInput(inStreamId_, sample, 0);
        }
        if (!requireHr(inHr, "ProcessInput (async)", err)) return false;

        // Wait until either output is ready or MFT asks for the next input (initial priming).
        for (;;) {
            ComPtr<IMFMediaEvent> evt;
            if (!waitEvent(evt, "GetEvent (wait output)", err)) return false;
            MediaEventType type = MEUnknown;
            if (!requireHr(evt->GetType(&type), "GetEvent type", err)) return false;
            if (type == METransformHaveOutput) {
                if (!drainOutput(callback, err)) return false;
                break;
            } else if (type == METransformNeedInput) {
                pendingNeedInput_ = true;
                break;
            } else if (type == MEError) {
                HRESULT errHr = E_FAIL;
                evt->GetStatus(&errHr);
                return requireHr(errHr, "Async MFT error event", err);
            }
        }
    } else {
        if (effectiveBitrate && effectiveBitrate != requestedBitrate_) applyBitrate(effectiveBitrate);
        if (key) QR_SET(CODECAPI_AVEncVideoForceKeyFrame, 1);
        if (!requireHr(mft_->ProcessInput(inStreamId_, sample, 0), "ProcessInput (sync)", err)) return false;
        for (;;) {
            bool got = false;
            if (!drainOutput([&](const EncodedPacket& p) {
                got = true;
                callback(p);
            }, err)) return false;
            if (!got) break;
        }
    }
    return true;
}

} // namespace tv
