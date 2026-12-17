#pragma once
#include "Desktop.h"
#include "EncoderSelection.h"
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

struct IMFTransform;
struct IMFSample;
struct IMFMediaEvent;
struct IMFAsyncCallback;
struct IMFMediaEventGenerator;
struct IMFDXGIDeviceManager;
struct ICodecAPI;

namespace tv {
enum class VideoCodec { H264, H265 };

struct EncodedPacket {
    const uint8_t* data = nullptr;
    size_t size = 0;
    int64_t pts = 0;
    bool key = false;
    int qp = -1; // QuicRemote: MFSampleExtension_VideoEncodeQP where the encoder sets it, else -1
};

class Encoder {
public:
    Encoder();
    Encoder(const Encoder&) = delete;
    ~Encoder();

    bool open(ID3D11Device* device, const std::string& backend, int width, int height, int fps, int bitrate,
              ID3D11Device* encodeDevice = nullptr, std::string* err = nullptr,
              H264Profile h264Profile = H264Profile::Baseline);
    using Packet = std::function<void(const EncodedPacket&)>;
    bool encode(ID3D11Texture2D* texture, int64_t pts, bool key, const Packet& callback,
                std::string* err = nullptr, bool isStaticSettle = false);
    bool encodeNv12(const uint8_t* nv12, int64_t pts, bool key, const Packet& callback,
                    std::string* err = nullptr, bool isStaticSettle = false);
    void setBitrate(int bitrate);
    const std::string& friendlyName() const { return friendlyName_; }
    const char* profileName() const { return profileName_; } // QuicRemote: the H.264 profile the MFT took
    // QuicRemote (EncoderTuning::directInput): the NV12 texture the next encode() reads without
    // a copy, on the encoder's device, so a source can draw the next picture straight into it;
    // nullptr when this encoder copies (software, another GPU, or the tuning is off).
    ID3D11Texture2D* inputTarget();

private:
    bool createPoolTexture(ComPtr<ID3D11Texture2D>& out, std::string* err);
    bool acquirePoolTexture(IMFSample* sample, ComPtr<ID3D11Texture2D>& out, std::string* err);
    bool submitSample(IMFSample* sample, int64_t pts, bool key, const Packet& callback,
                      std::string* err, bool isStaticSettle);
    bool drainOutput(const Packet& callback, std::string* err);
    void applyBitrate(int bitrate);

    ComPtr<IMFTransform> mft_;
    ComPtr<IMFMediaEventGenerator> events_;
    ComPtr<IMFDXGIDeviceManager> dxgiManager_;
    ComPtr<ICodecAPI> codecApi_;
    ComPtr<ID3D11Device> encodeDevice_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<ID3D11DeviceContext> captureContext_;
    ComPtr<ID3D11Texture2D> staging_;
    struct PoolToken final : IUnknown {
        std::atomic<ULONG> refs{1};
        bool inUse() const { return refs.load(std::memory_order_acquire) > 1; }
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
            if (!ppv) return E_POINTER;
            if (riid == IID_IUnknown) {
                *ppv = static_cast<IUnknown*>(this);
                AddRef();
                return S_OK;
            }
            *ppv = nullptr;
            return E_NOINTERFACE;
        }
        ULONG STDMETHODCALLTYPE AddRef() override { return refs.fetch_add(1, std::memory_order_relaxed) + 1; }
        ULONG STDMETHODCALLTYPE Release() override {
            const ULONG n = refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
            if (n == 0) delete this;
            return n;
        }
    };
    struct PoolSlot {
        ComPtr<ID3D11Texture2D> texture;
        ComPtr<PoolToken> token;
    };
    std::vector<PoolSlot> pool_;
    size_t poolIndex_ = 0;
    struct PtsEntry {
        int64_t mfTime = 0;
        int64_t pts = 0;
        bool valid = false;
    };
    PtsEntry ptsRing_[64]{};
    size_t ptsWrite_ = 0;
    std::string friendlyName_;
    DWORD inStreamId_ = 0;
    DWORD outStreamId_ = 0;
    DWORD outBufferSize_ = 0;
    int width_ = 0;
    int height_ = 0;
    int fps_ = 60;
    int targetBitrate_ = 0;
    int appliedBitrate_ = 0;
    int64_t lastPts_ = 0;
    int64_t lastMfTime_ = 0;
    bool hasLastPts_ = false;
    bool async_ = false;
    bool software_ = false;
    bool vbrRateControl_ = false;
    bool nvencVbr_ = false;
    int vbvFrames_ = 0;
    bool providesSamples_ = false;
    bool pendingNeedInput_ = false;
    bool mfStarted_ = false;
    // QuicRemote
    bool waitEvent(ComPtr<IMFMediaEvent>& evt, const char* op, std::string* err);
    bool directInput_ = false;          // pool_ textures are render targets a source draws into
    bool poolRtv_ = false;              // new pool_ textures are made render targets (directInput_)
    const char* profileName_ = "";
    int lastSubmitted_ = -1;            // pool_ index the last encode() sent, for a still resend
    const void* lastSource_ = nullptr;  // the texture it came from (compared, never used)
    bool stillNoCopy_ = false;          // a still resend of that picture sends lastSubmitted_ again
    int requestedBitrate_ = 0;          // the last bitrate applyBitrate was given
    unsigned waitMs_ = 0;               // async waits give up after this (0: never)
    ComPtr<IMFAsyncCallback> waiter_; // waitEvent's BeginGetEvent callback
    bool setProp(const GUID& prop, UINT32 val, const char* name);
    std::vector<const char*> refused_;  // properties this encoder refused (setProp says so once)
    int keyBudgetFrames_ = 0;           // EncoderTuning::keyBudgetFrames
};

// QuicRemote: tuning taken from RustDesk's hwcodec, for encoders opened after this call. Every
// field off by default (upstream's behaviour).
struct EncoderTuning {
    bool displayRemoting = false; // CODECAPI_AVScenarioInfo = DisplayRemoting (the encoder tunes for screen content)
    int qualityVsSpeed = -1;      // hardware encoders' CODECAPI_AVEncCommonQualityVsSpeed (-1 keeps 50; 0 = fastest)
    unsigned waitMs = 0;          // an async encoder that answers nothing for this long has failed (0: wait for ever)
    bool directInput = false;     // inputTarget(): the source draws into the encoder's own textures
    H264Profile h264Profile = H264Profile::Baseline; // what the host's callers ask selectEncoder for
    int keyBudgetFrames = 0;      // a forced keyframe may use this many frames' worth of bits (0 or 1: one frame's)
    int maxQp = 0;                // CODECAPI_AVEncVideoMaxQP: no picture coarser than this, bitrate or not (0: the encoder's own)
};
void setEncoderTuning(const EncoderTuning& tuning);
EncoderTuning encoderTuning();

// QuicRemote: frames between periodic H.264 keyframes, for encoders opened after this call
// (0 keeps fps * 4). A client that asks for keyframes when it needs one wants few others.
void setH264GopFrames(int frames);
// QuicRemote: the rate control buffer in frames at the current bitrate (0 keeps bitrate / 2,
// half a second). A small one keeps every frame near its share, so none takes several frame
// intervals to cross the link.
void setVbvFrames(int frames);

std::vector<std::string> encoders(UINT vendor, VideoCodec codec = VideoCodec::H264);
std::unique_ptr<Encoder> selectEncoder(ID3D11Texture2D* sample, UINT vendor, VideoCodec codec, int fps, int bitrate,
                                      std::string& implementation, const std::vector<std::string>& failed,
                                      std::string* err = nullptr,
                                      H264Profile h264Profile = H264Profile::Baseline);
std::unique_ptr<Encoder> selectSoftwareEncoder(int width, int height, VideoCodec codec, int fps, int bitrate,
                                               std::string& implementation, const std::vector<std::string>& failed,
                                               std::string* err = nullptr,
                                               H264Profile h264Profile = H264Profile::Baseline);
std::unique_ptr<Encoder> selectNv12Encoder(int width, int height, VideoCodec codec, int fps, int bitrate,
                                           std::string& implementation, const std::vector<std::string>& failed,
                                           std::string* err = nullptr,
                                           H264Profile h264Profile = H264Profile::Baseline);
bool supportsHardwareHEVC();

// QuicRemote: an out-of-process encoder probe (qr_encoder_probe.h) feeds selectEncoder.
// The observer hears each candidate's stages: "open" before it is opened, then "ok" (detail:
// its measurements) or "failed" (detail: why). A candidate whose "open" is never followed by
// either took the process down. Process-wide; nullptr removes it.
void setEncoderObserver(std::function<void(const std::string& label, const char* stage, const std::string& detail)> observer);
// The pick for this adapter, size, frame rate and codec, as a pick in this process would have
// cached it: selectEncoder opens that candidate without measuring the others again.
void seedEncoderChoice(LUID adapter, int width, int height, int fps, VideoCodec codec, H264Profile profile, const std::string& label);
// Never open this candidate on this adapter (it crashed or hung the probe).
void markEncoderBad(LUID adapter, const std::string& label);
} // namespace tv
