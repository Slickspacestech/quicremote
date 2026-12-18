// FFmpeg's vendor encoders on the capture GPU (Phase 5d C): NVIDIA's NVENC and AMD's AMF, H.264
// and HEVC, fed D3D11 textures on the capture's own device.
//
// Why: NVIDIA's Media Foundation encoder won't start under the service on some drivers
// (0x8000FFFF), which left such PCs encoding on another GPU or in software. FFmpeg drives the
// vendor's own API, as RustDesk's hwcodec does, with its low-latency settings: NVENC p3 +
// ultra-low-latency tuning, no lookahead, no B-frames, zero delay (but VBR with a QP floor of 20,
// as Media Foundation runs NVIDIA's, not hwcodec's CBR); AMF low-latency high quality, CBR with
// HRD, no filler, no frame skipping. Our FFmpeg build is patched so both take a
// new bitrate in place, without an IDR (qr/deps/ffmpeg/patches).
//
// Input is ours: up to 16 NV12 textures, the capture's colour pass drawing straight into the
// next free one (inputTarget, as upstream's Media Foundation encoder). Each frame given to
// FFmpeg carries a lease on its texture, released when the encoder lets the frame go, so a
// texture is never drawn into while the encoder still reads it.
// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "qr_video_encoder.h"

#include <d3d11.h>
#include <wrl/client.h>

#include <atomic>
#include <memory>
#include <string>
#include <vector>

struct AVCodecContext;
struct AVBufferRef;
struct AVFrame;
struct AVPacket;

namespace qr {

class FfEncoder final : public VideoEncoder {
public:
    FfEncoder() = default;
    FfEncoder(const FfEncoder &) = delete;
    FfEncoder &operator=(const FfEncoder &) = delete;
    ~FfEncoder() override;

    // label: h264_nvenc, hevc_nvenc, h264_amf or hevc_amf. Needs FfmpegLoaded().
    bool Open(ID3D11Device *device, const std::string &label, int width, int height, int fps, int bitrate, int gopFrames,
              int vbvFrames, tv::H264Profile profile, std::string &err);
    // Two frames of sample (a key, then a still resend), which must come out as packets: an
    // encoder that opens but can't encode on this GPU fails here, in the pick, not in a session.
    bool SelfTest(ID3D11Texture2D *sample, std::string &err);

    bool encode(ID3D11Texture2D *texture, int64_t pts, bool key, const Packet &cb, std::string *err, bool still) override;
    bool encodeNv12(const uint8_t *nv12, int64_t pts, bool key, const Packet &cb, std::string *err, bool still) override;
    void setBitrate(int bitrate) override;
    const char *profileName() const override { return profile_; }
    ID3D11Texture2D *inputTarget() override;

private:
    struct Slot {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
        std::shared_ptr<std::atomic<int>> leases; // frames FFmpeg still holds that read tex
    };
    bool addSlot(std::string *err);
    int slotOf(ID3D11Texture2D *tex) const;
    bool submit(int slot, int64_t pts, bool key, bool still, const Packet &cb, std::string *err);
    bool drain(const Packet &cb, std::string *err, bool wait);
    void applyRate(int bitrate);

    Microsoft::WRL::ComPtr<ID3D11Device> dev_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> imm_;
    AVCodecContext *ctx_ = nullptr;
    AVBufferRef *hwDevice_ = nullptr, *hwFrames_ = nullptr;
    AVFrame *frame_ = nullptr;
    AVPacket *pkt_ = nullptr;
    std::vector<Slot> slots_;
    size_t next_ = 0;
    int last_ = -1;                           // the slot the last picture went in
    ID3D11Texture2D *lastSource_ = nullptr;   // ...and the texture it came from
    int width_ = 0, height_ = 0, fps_ = 60, bitrate_ = 0, vbvFrames_ = 1, keyBudget_ = 1;
    int64_t lastPts_ = -1;                    // the last frame's pts (90 kHz), for a still's budget
    int pending_ = 0;                         // frames sent whose packet hasn't come out yet
    int gop_ = 0, sinceKey_ = 0;              // the encoder's keyframe interval; frames since its last keyframe
    bool nvenc_ = false;
    const char *profile_ = "";
};

} // namespace qr
