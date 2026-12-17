// FFmpeg's H.264 and HEVC decoders on the GPU (d3d11va), for the QuicRemote viewer (Phase 5d D).
//
// HEVC is why it's here. Media Foundation's HEVC decoder is a Store add-on that many PCs lack,
// while the GPU's own HEVC decoding (a D3D11 video decoder profile) is there on any PC whose GPU
// has it, and FFmpeg drives it. FFmpeg's DLLs (an LGPL build, qr/deps/ffmpeg) sit next to the
// viewer and are delay-loaded, from the viewer's own folder only: without them the viewer still
// works, with Media Foundation's H.264 decoder, and doesn't offer HEVC.
//
// Pictures stay on the GPU: each DecodedFrame is a slice of FFmpeg's texture array, kept out of
// its pool by the frame reference in DecodedFrame::hold. There's no software fallback here (the
// Media Foundation decoder is that).
// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once
#include "qr_decoder.h"

struct AVCodecContext;
struct AVPacket;
struct AVFrame;

namespace qr {

// Loads FFmpeg's DLLs from the viewer's folder, once. False, with the reason, when they're
// missing or don't match the headers this viewer was built with.
bool FfmpegLoaded(std::string *why = nullptr);

// Whether this GPU decodes codec (QR_CODEC_H264 or QR_CODEC_HEVC) through a D3D11 video decoder
// with NV12 output, which is what FFmpeg's d3d11va needs.
bool GpuDecodes(ID3D11Device *dev, int codec);

class FfDecoder final : public VideoDecoder {
public:
    ~FfDecoder() override;
    // dev as for H264Decoder::Open (multithread protected, VIDEO_SUPPORT).
    bool Open(ID3D11Device *dev, int codec, std::string &err);
    bool Decode(const uint8_t *data, size_t n, int64_t ts, std::vector<DecodedFrame> &out, std::string &err) override;
    bool Hardware() const override { return true; }
    bool LowLatency() const override { return true; }
    bool CopiesOut() const override { return false; }
    void StopCopyOut() override {}
    int Codec() const override { return codec_; }
    const char *Kind() const override { return "FFmpeg"; }

private:
    bool receive(std::vector<DecodedFrame> &out, std::string &err);

    AVCodecContext *ctx_ = nullptr;
    AVPacket *pkt_ = nullptr;
    AVFrame *frame_ = nullptr;
    std::vector<uint8_t> buf_; // the access unit plus the zeroed padding FFmpeg reads past its end
    int codec_ = 0;
};

} // namespace qr
