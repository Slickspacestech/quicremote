// Video decoding for the QuicRemote viewer. VideoDecoder is what a display's thread decodes
// with; H264Decoder is Media Foundation's H.264 decoder, on the GPU (DXVA) when it can, in
// low-latency mode so each frame comes out as soon as it goes in. FFmpeg's (H.264 and HEVC) is
// FfDecoder, in qr_ffdecoder.h.
// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once
#include <d3d11.h>
#include <mfidl.h>
#include <mftransform.h>
#include <wrl/client.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace qr {
using Microsoft::WRL::ComPtr;

struct DecodedFrame {
    ComPtr<IMFSample> sample;    // keeps the decoder's surface out of its pool while held (null when copied out)
    ComPtr<ID3D11Texture2D> tex; // NV12, on the decoder's device
    UINT slice = 0;              // array slice of tex
    std::shared_ptr<void> hold;  // FFmpeg: the frame's reference, which keeps its surface (as sample does)
    int64_t ts = 0;              // the ts given to Decode
    bool corrupt = false;        // the decoder concealed damage (MFSampleExtension_FrameCorruption, AV_FRAME_FLAG_CORRUPT)
};

class VideoDecoder {
public:
    virtual ~VideoDecoder() = default;
    // One access unit (Annex B, as the host's encoder produced it). Appends what came out.
    virtual bool Decode(const uint8_t *data, size_t n, int64_t ts, std::vector<DecodedFrame> &out, std::string &err) = 0;
    virtual bool Hardware() const = 0;
    virtual bool LowLatency() const = 0;
    virtual bool CopiesOut() const = 0;
    // A copied-out picture failed to draw: hand out the decoder's own surfaces from now on.
    virtual void StopCopyOut() = 0;
    virtual int Codec() const = 0;          // QR_CODEC_x
    virtual const char *Kind() const = 0;   // for the status line: "Media Foundation", "FFmpeg"
};

class H264Decoder final : public VideoDecoder {
public:
    ~H264Decoder() override;
    // dev must be multithread protected (ID3D10Multithread) and created with VIDEO_SUPPORT.
    // softwareOnly skips DXVA (for tests, and machines whose driver misbehaves). copyMode: each
    // GPU picture is copied into a texture of our own and the decoder's surface goes back to it
    // at once (1 on, 0 off, -1 on for Qualcomm GPUs): a picture held downstream then never
    // leaves the decoder waiting for a free surface, which stops the stream being read.
    bool Open(ID3D11Device *dev, bool softwareOnly, std::string &err, int copyMode = -1);
    bool Decode(const uint8_t *data, size_t n, int64_t ts, std::vector<DecodedFrame> &out, std::string &err) override;
    bool Hardware() const override { return hardware_; }
    bool LowLatency() const override { return lowLatency_; }
    bool CopiesOut() const override { return copyOut_; }
    void StopCopyOut() override {
        copyOut_ = false;
        ring_.clear();
    }
    int Codec() const override { return 1; } // QR_CODEC_H264
    const char *Kind() const override { return "Media Foundation"; }

private:
    bool setOutputType(std::string &err);
    bool drain(std::vector<DecodedFrame> &out, std::string &err);
    bool upload(IMFSample *sample, int64_t ts, std::vector<DecodedFrame> &out, std::string &err);
    bool copyOut(DecodedFrame &f, std::string &err);

    ComPtr<ID3D11Device> dev_;
    ComPtr<ID3D11DeviceContext> ctx_;
    ComPtr<IMFTransform> mft_;
    ComPtr<IMFDXGIDeviceManager> manager_;
    UINT resetToken_ = 0;
    bool hardware_ = false;
    bool lowLatency_ = false;
    bool providesSamples_ = false;
    bool mfStarted_ = false;
    DWORD outSize_ = 0;
    UINT32 width_ = 0, height_ = 0, stride_ = 0;
    // Software path: system-memory NV12 goes through a staging texture into a pool of GPU ones.
    ComPtr<ID3D11Texture2D> staging_;
    std::vector<ComPtr<ID3D11Texture2D>> pool_;
    size_t poolNext_ = 0;
    // copyOut: the GPU pictures' own textures, as big as the decoder's surfaces.
    bool copyOut_ = false;
    std::vector<ComPtr<ID3D11Texture2D>> ring_;
    size_t ringNext_ = 0;
};

} // namespace qr
