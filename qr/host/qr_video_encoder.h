// The host's video encoders behind one interface (Phase 5d C): upstream's Media Foundation
// encoder (tv::Encoder, unchanged) and FFmpeg's vendor encoders (qr_ffencoder.h). The sender,
// the warm-up and the encoder probe pick one with SelectEncoder.
// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "media/Encoder.h"

#include <memory>
#include <string>
#include <vector>

namespace qr {

class VideoEncoder {
public:
    using Packet = tv::Encoder::Packet;
    virtual ~VideoEncoder() = default;
    // As tv::Encoder: a picture in, every packet ready out through cb. key asks for an IDR;
    // still = the same picture as the last one (a resend that sharpens it).
    virtual bool encode(ID3D11Texture2D *texture, int64_t pts, bool key, const Packet &cb, std::string *err, bool still) = 0;
    virtual bool encodeNv12(const uint8_t *nv12, int64_t pts, bool key, const Packet &cb, std::string *err, bool still) = 0;
    virtual void setBitrate(int bitrate) = 0;
    virtual const char *profileName() const = 0;
    // The NV12 texture the next encode() reads without a copy (the source draws into it), or
    // nullptr when this encoder copies.
    virtual ID3D11Texture2D *inputTarget() = 0;
};

// Upstream's Media Foundation encoder.
class MfVideoEncoder final : public VideoEncoder {
public:
    explicit MfVideoEncoder(std::unique_ptr<tv::Encoder> e) : e_(std::move(e)) {}
    bool encode(ID3D11Texture2D *t, int64_t pts, bool key, const Packet &cb, std::string *err, bool still) override {
        return e_->encode(t, pts, key, cb, err, still);
    }
    bool encodeNv12(const uint8_t *nv12, int64_t pts, bool key, const Packet &cb, std::string *err, bool still) override {
        return e_->encodeNv12(nv12, pts, key, cb, err, still);
    }
    void setBitrate(int bitrate) override { e_->setBitrate(bitrate); }
    const char *profileName() const override { return e_->profileName(); }
    ID3D11Texture2D *inputTarget() override { return e_->inputTarget(); }

private:
    std::unique_ptr<tv::Encoder> e_;
};

// Which of FFmpeg's encoders the host may use (--ffmpeg-encoders): none, NVIDIA's only (NVENC:
// NVIDIA's Media Foundation encoder won't start under the service on some drivers), or AMD's
// too (AMF). Intel's stay on Media Foundation. Set once at start, before any pick.
enum class FfEncoders { Off, Nvidia, All };
void SetFfEncoders(FfEncoders which);
FfEncoders GetFfEncoders();
bool ParseFfEncoders(const std::string &s, FfEncoders &out);

// The rate-control settings every pick opens its encoder with, set before picking as
// tv::setH264GopFrames / tv::setVbvFrames are (the sender sets both).
void SetEncoderRateBuffer(int gopFrames, int vbvFrames);
// Tests only (--ffmpeg-opts): "name=value,name=value" set on FFmpeg's encoder after ours, to
// compare its settings on the loopback bench.
void SetFfExtraOptions(const std::string &opts);
std::string GetFfExtraOptions();

// The pick for the picture in sample: FFmpeg's encoder for the capture GPU's vendor on the same
// device (unless --ffmpeg-encoders rules it out, it failed this session, crashed the probe, or
// the probe picked a Media Foundation one), then tv::selectEncoder's Media Foundation pick.
// implementation gets the label ("h264_nvenc", "h264_mf", ...), which is what failed holds.
std::unique_ptr<VideoEncoder> SelectEncoder(ID3D11Texture2D *sample, UINT vendor, tv::VideoCodec codec, int fps, int bitrate,
                                            std::string &implementation, const std::vector<std::string> &failed, std::string *err,
                                            tv::H264Profile profile);
std::unique_ptr<VideoEncoder> SelectSoftwareEncoder(int width, int height, tv::VideoCodec codec, int fps, int bitrate,
                                                    std::string &implementation, const std::vector<std::string> &failed,
                                                    std::string *err, tv::H264Profile profile);

// FFmpeg's encoder label for this vendor and codec ("h264_nvenc"; "" when there is none or
// --ffmpeg-encoders rules it out).
std::string FfEncoderLabel(UINT vendor, tv::VideoCodec codec);
bool IsFfEncoderLabel(const std::string &label);

// The probe's verdicts for FFmpeg's encoders (qr_encoder_probe.h), beside tv::seedEncoderChoice
// and tv::markEncoderBad for Media Foundation's: the pick for this adapter, size, frame rate
// and codec, and candidates that crashed or hung the probe.
void SeedFfChoice(LUID adapter, int width, int height, int fps, tv::VideoCodec codec, const std::string &label);
void MarkFfBad(LUID adapter, const std::string &label);
// The probe hears FFmpeg candidates' stages too ("open", then "ok" or "failed").
void SetFfObserver(std::function<void(const std::string &label, const char *stage, const std::string &detail)> observer);

} // namespace qr
