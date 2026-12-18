// FFmpeg's vendor encoders on the capture GPU. SPDX-License-Identifier: AGPL-3.0-or-later
#include "qr_ffencoder.h"

#include "qr_ffmpeg.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>

#ifdef QR_FFMPEG
#pragma warning(push, 0)
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/avutil.h>
#include <libavutil/buffer.h>
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
#include <libavutil/opt.h>
}
#pragma warning(pop)
#endif

using Microsoft::WRL::ComPtr;

namespace qr {

#ifndef QR_FFMPEG

FfEncoder::~FfEncoder() = default;
bool FfEncoder::Open(ID3D11Device *, const std::string &, int, int, int, int, int, int, tv::H264Profile, std::string &err) {
    err = "this host was built without FFmpeg";
    return false;
}
bool FfEncoder::SelfTest(ID3D11Texture2D *, std::string &err) {
    err = "this host was built without FFmpeg";
    return false;
}
bool FfEncoder::encode(ID3D11Texture2D *, int64_t, bool, const Packet &, std::string *err, bool) {
    if (err) *err = "this host was built without FFmpeg";
    return false;
}
bool FfEncoder::encodeNv12(const uint8_t *, int64_t, bool, const Packet &, std::string *err, bool) {
    if (err) *err = "this host was built without FFmpeg";
    return false;
}
void FfEncoder::setBitrate(int) {}
ID3D11Texture2D *FfEncoder::inputTarget() { return nullptr; }
bool FfEncoder::addSlot(std::string *) { return false; }
int FfEncoder::slotOf(ID3D11Texture2D *) const { return -1; }
bool FfEncoder::submit(int, int64_t, bool, bool, const Packet &, std::string *) { return false; }
bool FfEncoder::drain(const Packet &, std::string *, bool) { return false; }
void FfEncoder::applyRate(int) {}

#else

namespace {

constexpr size_t kMaxSlots = 16;

// The lease a frame given to FFmpeg holds on its slot: FFmpeg frees the frame's buffer when the
// encoder lets the frame go, which ends the lease.
struct Lease {
    std::shared_ptr<std::atomic<int>> leases;
};
void EndLease(void *opaque, uint8_t *) {
    auto *l = static_cast<Lease *>(opaque);
    l->leases->fetch_sub(1, std::memory_order_acq_rel);
    delete l;
}

// The encoder's own option first (NVENC's qmin is its own, not the codec context's), else the
// codec context's (g, bf...).
bool SetOpt(AVCodecContext *ctx, const char *name, const char *value, std::string &err) {
    int r = av_opt_set(ctx->priv_data, name, value, 0);
    if (r == AVERROR_OPTION_NOT_FOUND) r = av_opt_set(ctx, name, value, 0);
    if (r < 0) {
        err = FfError((std::string("Set ") + name + "=" + value).c_str(), r);
        return false;
    }
    return true;
}

} // namespace

FfEncoder::~FfEncoder() {
    if (!FfmpegLoaded()) return;
    avcodec_free_context(&ctx_); // ends the leases of every frame the encoder still held
    av_frame_free(&frame_);
    av_packet_free(&pkt_);
    av_buffer_unref(&hwFrames_);
    av_buffer_unref(&hwDevice_);
}

bool FfEncoder::Open(ID3D11Device *device, const std::string &label, int width, int height, int fps, int bitrate, int gopFrames,
                     int vbvFrames, tv::H264Profile profile, std::string &err) {
    if (!FfmpegLoaded(&err)) return false;
    if (!device || width < 2 || height < 2 || (width & 1) || (height & 1)) {
        err = "FFmpeg encoder: no device, or an odd picture size";
        return false;
    }
    const AVCodec *codec = avcodec_find_encoder_by_name(label.c_str());
    if (!codec) {
        err = "this FFmpeg build has no " + label;
        return false;
    }
    nvenc_ = label.find("nvenc") != std::string::npos;
    const bool hevc = codec->id == AV_CODEC_ID_HEVC;
    dev_ = device;
    dev_->GetImmediateContext(&imm_);
    width_ = width;
    height_ = height;
    fps_ = std::max(1, fps);
    bitrate_ = std::max(100000, bitrate);
    vbvFrames_ = std::max(1, vbvFrames);
    // NVENC holds a keyframe to its buffer, where NVIDIA's Media Foundation encoder lets one run
    // over: at the same --key-budget its first keyframe was 27.8 dB to Media Foundation's 34.0.
    // Twice the budget gave 34.5, still on screen ~350 ms sooner on a 2 Mbit/s link, since NVENC
    // opens in 40 ms to Media Foundation's 270 (docs/quicremote/measurements.md).
    const int budget = std::max(1, tv::encoderTuning().keyBudgetFrames);
    keyBudget_ = nvenc_ && budget > 1 ? budget * 2 : budget;

    // The capture's own device, through FFmpeg's D3D11 contexts: a frames context with no pool
    // of its own (initial_pool_size 0), since every frame wraps one of our textures.
    hwDevice_ = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA);
    if (!hwDevice_) {
        err = "FFmpeg: no D3D11 device context";
        return false;
    }
    auto *dc = reinterpret_cast<AVHWDeviceContext *>(hwDevice_->data);
    auto *d3d = static_cast<AVD3D11VADeviceContext *>(dc->hwctx);
    d3d->device = device;
    device->AddRef(); // FFmpeg releases it with the context
    int r = av_hwdevice_ctx_init(hwDevice_);
    if (r < 0) {
        err = FfError("FFmpeg D3D11 device", r);
        return false;
    }
    hwFrames_ = av_hwframe_ctx_alloc(hwDevice_);
    if (!hwFrames_) {
        err = "FFmpeg: no D3D11 frames context";
        return false;
    }
    auto *fc = reinterpret_cast<AVHWFramesContext *>(hwFrames_->data);
    fc->format = AV_PIX_FMT_D3D11;
    fc->sw_format = AV_PIX_FMT_NV12;
    fc->width = width;
    fc->height = height;
    fc->initial_pool_size = 0;
    if ((r = av_hwframe_ctx_init(hwFrames_)) < 0) {
        err = FfError("FFmpeg D3D11 frames", r);
        return false;
    }

    ctx_ = avcodec_alloc_context3(codec);
    frame_ = av_frame_alloc();
    pkt_ = av_packet_alloc();
    if (!ctx_ || !frame_ || !pkt_) {
        err = "FFmpeg: out of memory";
        return false;
    }
    ctx_->width = width;
    ctx_->height = height;
    ctx_->pix_fmt = AV_PIX_FMT_D3D11;
    ctx_->hw_frames_ctx = av_buffer_ref(hwFrames_);
    ctx_->time_base = AVRational{1, 90000}; // the sender's pts
    ctx_->framerate = AVRational{fps_, 1};
    ctx_->gop_size = gopFrames > 0 ? gopFrames : fps_ * 120;
    ctx_->max_b_frames = 0;
    ctx_->flags |= AV_CODEC_FLAG_LOW_DELAY;
    ctx_->colorspace = AVCOL_SPC_BT709; // as the colour pass converts, and the viewer assumes
    ctx_->color_primaries = AVCOL_PRI_BT709;
    ctx_->color_trc = AVCOL_TRC_BT709;
    ctx_->color_range = AVCOL_RANGE_MPEG;
    if (tv::encoderTuning().maxQp > 0) ctx_->qmax = tv::encoderTuning().maxQp;
    // Opened at the first frame's rate, a keyframe's (submit): our AMF patch takes the rate the
    // first frame carries as what init set, so a first keyframe asking for more than init gave
    // would never get it.
    applyRate((int)std::min<int64_t>((int64_t)bitrate_ * std::max(1, keyBudget_), 100000000));

    const char *h264Profile = profile == tv::H264Profile::High ? "high" : profile == tv::H264Profile::Main ? "main" : "baseline";
    profile_ = hevc ? "main" : h264Profile;
    bool ok;
    if (nvenc_) {
        // hwcodec's NVENC settings: a fast preset, ultra-low-latency tuning, nothing that holds a
        // frame back (lookahead, B-frames, output delay), and every forced key an IDR. But VBR
        // with a QP floor of 20 instead of its CBR, as upstream's Media Foundation encoder runs
        // NVIDIA's: CBR spent the whole budget on a still screen (QP 2, 6x Media Foundation's
        // bits), and on a 2 Mbit/s link its frames queued (19 fps, p95 on screen 0.58 s), where
        // the floor matched Media Foundation (docs/quicremote/measurements.md, "HEVC and FFmpeg's
        // encoders").
        // FFmpeg applies qmin only in VBR.
        ok = SetOpt(ctx_, "preset", "p3", err) && SetOpt(ctx_, "tune", "ull", err) && SetOpt(ctx_, "rc", "vbr", err) &&
             SetOpt(ctx_, "qmin", "20", err) &&
             SetOpt(ctx_, "zerolatency", "1", err) && SetOpt(ctx_, "delay", "0", err) && SetOpt(ctx_, "rc-lookahead", "0", err) &&
             SetOpt(ctx_, "no-scenecut", "1", err) && SetOpt(ctx_, "forced-idr", "1", err) && SetOpt(ctx_, "profile", profile_, err);
    } else {
        // AMF: low-latency high-quality usage, high-quality CBR held to the HRD buffer, no filler
        // (we'd strip it), no skipped frames, every forced key an IDR. Plain CBR (hwcodec's) kept
        // every picture inside the one-frame buffer at the cost of the picture: half the bitrate
        // used and 20-30 dB keyframes on the loopback bench, where hqcbr matched AMD's Media
        // Foundation encoder (docs/quicremote/measurements.md, "HEVC and FFmpeg's encoders").
        ok = SetOpt(ctx_, "usage", "lowlatency_high_quality", err) && SetOpt(ctx_, "quality", "balanced", err) &&
             SetOpt(ctx_, "rc", "hqcbr", err) && SetOpt(ctx_, "enforce_hrd", "1", err) && SetOpt(ctx_, "filler_data", "0", err) &&
             SetOpt(ctx_, "forced_idr", "1", err) && SetOpt(ctx_, "latency", "1", err) &&
             SetOpt(ctx_, "profile", hevc || profile != tv::H264Profile::Baseline ? profile_ : "constrained_baseline", err);
        if (ok && !hevc) ok = SetOpt(ctx_, "frame_skipping", "0", err);
    }
    // Tests only (--ffmpeg-opts): more settings, over ours.
    const std::string extra = GetFfExtraOptions();
    for (size_t at = 0; ok && at < extra.size();) {
        size_t end = extra.find(',', at);
        if (end == std::string::npos) end = extra.size();
        const std::string kv = extra.substr(at, end - at);
        const size_t eq = kv.find('=');
        if (eq == std::string::npos || eq == 0) {
            err = "--ffmpeg-opts: not name=value: " + kv;
            return false;
        }
        ok = SetOpt(ctx_, kv.substr(0, eq).c_str(), kv.substr(eq + 1).c_str(), err);
        at = end + 1;
    }
    if (!ok) return false;
    gop_ = std::max(0, ctx_->gop_size); // as the encoder will use it (--ffmpeg-opts g=N included)
    if ((r = avcodec_open2(ctx_, codec, nullptr)) < 0) {
        err = FfError(("Open " + label).c_str(), r);
        return false;
    }
    for (int i = 0; i < 4; i++)
        if (!addSlot(&err)) return false;
    return true;
}

// The bitrate as mean and ceiling, with a buffer of vbvFrames frames at that rate (as
// upstream's Media Foundation encoder sets them). The encoder takes a change before its next frame: our FFmpeg
// is patched so neither NVENC nor AMF makes an IDR of it.
void FfEncoder::applyRate(int bitrate) {
    ctx_->bit_rate = bitrate;
    ctx_->rc_max_rate = bitrate;
    ctx_->rc_buffer_size = (int)std::min<int64_t>((int64_t)bitrate * vbvFrames_ / fps_, INT32_MAX);
}

bool FfEncoder::addSlot(std::string *err) {
    D3D11_TEXTURE2D_DESC td{};
    td.Width = (UINT)width_;
    td.Height = (UINT)height_;
    td.MipLevels = td.ArraySize = td.SampleDesc.Count = 1;
    td.Format = DXGI_FORMAT_NV12;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE; // the colour pass draws into it
    Slot s;
    HRESULT hr = dev_->CreateTexture2D(&td, nullptr, &s.tex);
    if (FAILED(hr)) {
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE; // copies only, then
        hr = dev_->CreateTexture2D(&td, nullptr, &s.tex);
    }
    if (FAILED(hr)) {
        if (err) {
            char buf[80];
            std::snprintf(buf, sizeof buf, "Create an NV12 texture for FFmpeg (0x%08lx)", (unsigned long)hr);
            *err = buf;
        }
        return false;
    }
    s.leases = std::make_shared<std::atomic<int>>(0);
    slots_.push_back(std::move(s));
    return true;
}

int FfEncoder::slotOf(ID3D11Texture2D *tex) const {
    for (size_t i = 0; i < slots_.size(); i++)
        if (slots_[i].tex.Get() == tex) return (int)i;
    return -1;
}

// As upstream's: a free slot other than the last picture's (a still resend may still read it),
// growing to 16, else the last picture's own once the encoder has let it go.
ID3D11Texture2D *FfEncoder::inputTarget() {
    int spare = -1;
    for (size_t i = 0; i < slots_.size(); i++) {
        const size_t k = (next_ + i) % slots_.size();
        if (slots_[k].leases->load(std::memory_order_acquire) > 0) continue;
        if ((int)k != last_) {
            next_ = k;
            return slots_[k].tex.Get();
        }
        spare = (int)k;
    }
    if (slots_.size() < kMaxSlots && addSlot(nullptr)) {
        next_ = slots_.size() - 1;
        return slots_.back().tex.Get();
    }
    return spare >= 0 ? slots_[(size_t)spare].tex.Get() : nullptr;
}

bool FfEncoder::encode(ID3D11Texture2D *texture, int64_t pts, bool key, const Packet &cb, std::string *err, bool still) {
    // No copy when the picture is in a slot already: the source drew it there (inputTarget), or
    // it's a still resend of the last picture. Anything else is copied into a free slot.
    int slot = slotOf(texture);
    if (slot < 0 && still && last_ >= 0 && lastSource_ == texture) slot = last_;
    if (slot < 0) {
        ID3D11Texture2D *target = inputTarget();
        slot = target ? slotOf(target) : -1;
        if (slot < 0 || slots_[(size_t)slot].leases->load(std::memory_order_acquire) > 0) {
            if (err) *err = "FFmpeg encoder: every input texture is still in use";
            return false;
        }
        imm_->CopyResource(slots_[(size_t)slot].tex.Get(), texture);
    }
    last_ = slot;
    lastSource_ = texture;
    next_ = ((size_t)slot + 1) % slots_.size();
    return submit(slot, pts, key, still, cb, err);
}

bool FfEncoder::encodeNv12(const uint8_t *, int64_t, bool, const Packet &, std::string *err, bool) {
    if (err) *err = "FFmpeg's encoders here take GPU pictures only";
    return false;
}

void FfEncoder::setBitrate(int bitrate) {
    bitrate_ = std::max(100000, bitrate);
    applyRate(bitrate_);
}

bool FfEncoder::submit(int slot, int64_t pts, bool key, bool still, const Packet &cb, std::string *err) {
    // This frame's rate, as upstream's Media Foundation encoder works it out (Encoder::encode):
    // a still resend after a pause may spend the frames not sent, up to 8 (a settle sharpens the
    // picture), and a keyframe keyBudget frames' worth (tv::EncoderTuning::keyBudgetFrames). A
    // bigger buffer alone isn't enough: squeezed into one frame's bits a keyframe is blocky, and
    // stays soft until refinements catch up. The next frame puts the rate back.
    int64_t rate = bitrate_;
    const int64_t frameTicks = 90000 / fps_;
    if (still && lastPts_ >= 0) {
        const int64_t delta = static_cast<int32_t>(static_cast<uint32_t>(pts) - static_cast<uint32_t>(lastPts_));
        if (delta > frameTicks) {
            const int64_t elapsed = std::min<int64_t>(delta, std::max<int64_t>(frameTicks, 90000 / 4));
            rate = std::clamp<int64_t>(rate * elapsed / frameTicks, bitrate_, std::min<int64_t>(rate * 8, 100000000));
        }
    }
    lastPts_ = pts;
    // The encoder's own periodic keyframe gets no budget (25 dB in a test with g=600, where an
    // asked-for one gets 34.5), so ask for it ourselves on the frame it would come on.
    if (!key && gop_ > 0 && sinceKey_ + 1 >= gop_) key = true;
    if (key && keyBudget_ > 1) rate = std::min<int64_t>(rate * keyBudget_, 100000000);
    applyRate((int)rate);

    Slot &s = slots_[(size_t)slot];
    auto *lease = new Lease{s.leases};
    AVBufferRef *buf = av_buffer_create(nullptr, 0, EndLease, lease, 0);
    if (!buf) {
        delete lease;
        if (err) *err = "FFmpeg: out of memory";
        return false;
    }
    s.leases->fetch_add(1, std::memory_order_acq_rel);
    av_frame_unref(frame_);
    frame_->buf[0] = buf; // the frame's lease: freed when every reference to the frame is gone
    frame_->format = AV_PIX_FMT_D3D11;
    frame_->width = width_;
    frame_->height = height_;
    frame_->data[0] = reinterpret_cast<uint8_t *>(s.tex.Get());
    frame_->data[1] = reinterpret_cast<uint8_t *>((intptr_t)0); // the slice: our textures aren't arrays
    frame_->hw_frames_ctx = av_buffer_ref(hwFrames_);
    frame_->pts = pts;
    frame_->pict_type = key ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
    frame_->colorspace = ctx_->colorspace;
    frame_->color_primaries = ctx_->color_primaries;
    frame_->color_trc = ctx_->color_trc;
    frame_->color_range = ctx_->color_range;
    int r = avcodec_send_frame(ctx_, frame_);
    if (r == AVERROR(EAGAIN)) {
        // Its queue is full (it shouldn't be, at zero delay): take what's ready, send again.
        if (!drain(cb, err, false)) {
            av_frame_unref(frame_);
            return false;
        }
        r = avcodec_send_frame(ctx_, frame_);
    }
    av_frame_unref(frame_); // the encoder holds its own reference for as long as it reads the texture
    if (r < 0) {
        if (err) *err = FfError("FFmpeg encode", r);
        return false;
    }
    pending_++;
    return drain(cb, err, true);
}

// Every packet the encoder has ready, through cb. With wait, also the packets of every frame
// sent: each frame makes exactly one here (no B-frames, no lookahead, no delay), but FFmpeg's AMF
// encoder polls its output with a 1 ms wait and answers "not yet" while the GPU still encodes,
// which would put every picture a frame late (and a still's until the next frame).
bool FfEncoder::drain(const Packet &cb, std::string *err, bool wait) {
    const unsigned waitMs = tv::encoderTuning().waitMs ? tv::encoderTuning().waitMs : 2000;
    const ULONGLONG deadline = GetTickCount64() + waitMs;
    for (;;) {
        const int r = avcodec_receive_packet(ctx_, pkt_);
        if (r == AVERROR(EAGAIN)) {
            if (!wait || pending_ <= 0) return true;
            if (GetTickCount64() > deadline) {
                if (err) {
                    char buf[96];
                    std::snprintf(buf, sizeof buf, "FFmpeg encoder: no picture out after %u ms", waitMs);
                    *err = buf;
                }
                return false;
            }
            SwitchToThread();
            continue;
        }
        if (r == AVERROR_EOF) return true;
        if (r < 0) {
            if (err) *err = FfError("FFmpeg encode", r);
            return false;
        }
        if (pending_ > 0) pending_--;
        tv::EncodedPacket p;
        p.data = pkt_->data;
        p.size = (size_t)pkt_->size;
        p.pts = pkt_->pts;
        p.key = (pkt_->flags & AV_PKT_FLAG_KEY) != 0;
        sinceKey_ = p.key ? 0 : sinceKey_ + 1;
        // NVENC reports each frame's average QP (minus one), scaled by FF_QP2LAMBDA.
        size_t sdSize = 0;
        const uint8_t *sd = av_packet_get_side_data(pkt_, AV_PKT_DATA_QUALITY_STATS, &sdSize);
        if (sd && sdSize >= 4 && nvenc_) {
            const uint32_t q = (uint32_t)sd[0] | (uint32_t)sd[1] << 8 | (uint32_t)sd[2] << 16 | (uint32_t)sd[3] << 24;
            p.qp = (int)(q / FF_QP2LAMBDA) + 1;
        }
        cb(p);
        av_packet_unref(pkt_);
    }
}

bool FfEncoder::SelfTest(ID3D11Texture2D *sample, std::string &err) {
    if (!sample) return true;
    D3D11_TEXTURE2D_DESC d{};
    sample->GetDesc(&d);
    if (d.Format != DXGI_FORMAT_NV12 || (int)d.Width != width_ || (int)d.Height != height_) return true; // nothing to test with
    size_t packets = 0, bytes = 0;
    auto count = [&](const tv::EncodedPacket &p) {
        packets++;
        bytes += p.size;
    };
    std::string e;
    if (!encode(sample, 0, true, count, &e, false) || !encode(sample, 1500, false, count, &e, true)) {
        err = "test encode: " + e;
        return false;
    }
    if (packets == 0 || bytes == 0) {
        err = "test encode: no packets out";
        return false;
    }
    return true;
}

#endif

} // namespace qr
