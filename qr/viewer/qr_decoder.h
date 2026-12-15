// H.264 decoding for the QuicRemote viewer: Media Foundation's decoder, on the GPU (DXVA)
// when it can, in low-latency mode so each frame comes out as soon as it goes in.
// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once
#include <d3d11.h>
#include <mfidl.h>
#include <mftransform.h>
#include <wrl/client.h>

#include <cstdint>
#include <string>
#include <vector>

namespace qr {
using Microsoft::WRL::ComPtr;

struct DecodedFrame {
    ComPtr<IMFSample> sample;    // keeps the decoder's surface out of its pool while held
    ComPtr<ID3D11Texture2D> tex; // NV12, on the decoder's device
    UINT slice = 0;              // array slice of tex
    int64_t ts = 0;              // the ts given to Decode
};

class H264Decoder {
public:
    ~H264Decoder();
    // dev must be multithread protected (ID3D10Multithread) and created with VIDEO_SUPPORT.
    // softwareOnly skips DXVA (for tests, and machines whose driver misbehaves).
    bool Open(ID3D11Device *dev, bool softwareOnly, std::string &err);
    // One access unit (Annex B, as the host's encoder produced it). Appends what came out.
    bool Decode(const uint8_t *data, size_t n, int64_t ts, std::vector<DecodedFrame> &out, std::string &err);
    bool Hardware() const { return hardware_; }
    bool LowLatency() const { return lowLatency_; }

private:
    bool setOutputType(std::string &err);
    bool drain(std::vector<DecodedFrame> &out, std::string &err);
    bool upload(IMFSample *sample, int64_t ts, std::vector<DecodedFrame> &out, std::string &err);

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
};

} // namespace qr
