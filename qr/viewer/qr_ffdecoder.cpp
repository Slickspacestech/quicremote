// FFmpeg's H.264/HEVC decoders on the GPU (d3d11va). SPDX-License-Identifier: AGPL-3.0-or-later
#include "qr_ffdecoder.h"

#include "qr_wire.h"

#include <mutex>

#ifdef QR_FFMPEG
#pragma warning(push, 0)
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
}
#pragma warning(pop)
#endif

namespace qr {

static GUID profileFor(int codec) {
    return codec == QR_CODEC_HEVC ? D3D11_DECODER_PROFILE_HEVC_VLD_MAIN : D3D11_DECODER_PROFILE_H264_VLD_NOFGT;
}

bool GpuDecodes(ID3D11Device *dev, int codec) {
    if (!dev || (codec != QR_CODEC_H264 && codec != QR_CODEC_HEVC)) return false;
    ComPtr<ID3D11VideoDevice> vd;
    if (FAILED(dev->QueryInterface(IID_PPV_ARGS(&vd)))) return false;
    const GUID want = profileFor(codec);
    const UINT count = vd->GetVideoDecoderProfileCount();
    for (UINT i = 0; i < count; i++) {
        GUID g{};
        if (FAILED(vd->GetVideoDecoderProfile(i, &g)) || g != want) continue;
        BOOL ok = FALSE;
        return SUCCEEDED(vd->CheckVideoDecoderFormat(&g, DXGI_FORMAT_NV12, &ok)) && ok;
    }
    return false;
}

#ifndef QR_FFMPEG

bool FfmpegLoaded(std::string *why) {
    if (why) *why = "this viewer was built without FFmpeg";
    return false;
}
FfDecoder::~FfDecoder() = default;
bool FfDecoder::Open(ID3D11Device *, int, std::string &err) {
    err = "this viewer was built without FFmpeg";
    return false;
}
bool FfDecoder::Decode(const uint8_t *, size_t, int64_t, std::vector<DecodedFrame> &, std::string &err) {
    err = "this viewer was built without FFmpeg";
    return false;
}
bool FfDecoder::receive(std::vector<DecodedFrame> &, std::string &) { return false; }

#else

static std::string averr(const char *what, int code) {
    char msg[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(code, msg, sizeof msg);
    return std::string(what) + " failed (" + msg + ")";
}

bool FfmpegLoaded(std::string *why) {
    static std::once_flag once;
    static bool loaded = false;
    static std::string reason;
    std::call_once(once, [] {
        // Full paths in the viewer's own folder: never the current directory or PATH. avcodec's
        // own import of avutil then finds the avutil already loaded, and the delay-load helper
        // finds both by name when the first FFmpeg function is called.
        wchar_t exe[MAX_PATH];
        const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
        if (n == 0 || n >= MAX_PATH) {
            reason = "can't find the viewer's folder";
            return;
        }
        std::wstring dir(exe, n);
        dir.resize(dir.find_last_of(L"\\/") + 1);
        for (const wchar_t *name : {QR_AVUTIL_DLL, QR_AVCODEC_DLL}) {
            if (!LoadLibraryExW((dir + name).c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH)) {
                char buf[160];
                wsprintfA(buf, "%ls isn't next to the viewer (error %lu)", name, GetLastError());
                reason = buf;
                return;
            }
        }
        if ((avcodec_version() >> 16) != LIBAVCODEC_VERSION_MAJOR || (avutil_version() >> 16) != LIBAVUTIL_VERSION_MAJOR) {
            reason = "FFmpeg's DLLs are another version than this viewer was built with";
            return;
        }
        av_log_set_level(AV_LOG_FATAL); // a damaged frame is counted and resynced, not printed per macroblock
        loaded = true;
    });
    if (!loaded && why) *why = reason;
    return loaded;
}

// Only the GPU's surfaces: a picture FFmpeg would decode in software is the Media Foundation
// decoder's job, and a format list without D3D11 fails the open.
static enum AVPixelFormat pickD3D11(AVCodecContext *, const enum AVPixelFormat *fmts) {
    for (const enum AVPixelFormat *p = fmts; *p != AV_PIX_FMT_NONE; p++)
        if (*p == AV_PIX_FMT_D3D11) return *p;
    return AV_PIX_FMT_NONE;
}

FfDecoder::~FfDecoder() {
    if (FfmpegLoaded()) {
        av_frame_free(&frame_);
        av_packet_free(&pkt_);
        avcodec_free_context(&ctx_);
    }
}

bool FfDecoder::Open(ID3D11Device *dev, int codec, std::string &err) {
    if (!FfmpegLoaded(&err)) return false;
    if (codec != QR_CODEC_H264 && codec != QR_CODEC_HEVC) {
        err = "FFmpeg: not a codec this viewer decodes";
        return false;
    }
    codec_ = codec;
    const AVCodec *c = avcodec_find_decoder(codec == QR_CODEC_HEVC ? AV_CODEC_ID_HEVC : AV_CODEC_ID_H264);
    if (!c) {
        err = "FFmpeg has no decoder for this codec";
        return false;
    }
    ctx_ = avcodec_alloc_context3(c);
    pkt_ = av_packet_alloc();
    frame_ = av_frame_alloc();
    if (!ctx_ || !pkt_ || !frame_) {
        err = "FFmpeg: out of memory";
        return false;
    }
    // Our device, so pictures land where the renderer draws from. It is multithread protected;
    // FFmpeg's own lock (left unset, so it makes one) only orders its own calls.
    AVBufferRef *hw = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA);
    if (!hw) {
        err = "FFmpeg: no d3d11va device context";
        return false;
    }
    auto *d3d = static_cast<AVD3D11VADeviceContext *>(reinterpret_cast<AVHWDeviceContext *>(hw->data)->hwctx);
    d3d->device = dev;
    dev->AddRef(); // released by FFmpeg with the device context
    int r = av_hwdevice_ctx_init(hw);
    if (r < 0) {
        av_buffer_unref(&hw);
        err = averr("FFmpeg d3d11va device", r);
        return false;
    }
    ctx_->hw_device_ctx = hw; // ours to give
    ctx_->get_format = pickD3D11;
    ctx_->flags |= AV_CODEC_FLAG_LOW_DELAY; // out as soon as decoded: the host sends no B-frames
    ctx_->thread_count = 1;                 // frame threads add a frame of delay each
    // Surfaces beyond the references: the window holds the picture it draws and the newest one,
    // and a picture waiting to be drawn must never leave the decoder without a free surface.
    ctx_->extra_hw_frames = 6;
    if ((r = avcodec_open2(ctx_, c, nullptr)) < 0) {
        err = averr("Open FFmpeg's decoder", r);
        return false;
    }
    return true;
}

bool FfDecoder::Decode(const uint8_t *data, size_t n, int64_t ts, std::vector<DecodedFrame> &out, std::string &err) {
    if (!ctx_) {
        err = "FFmpeg decoder not open";
        return false;
    }
    if (n > (size_t)INT32_MAX - AV_INPUT_BUFFER_PADDING_SIZE) {
        err = "frame too large";
        return false;
    }
    buf_.assign(data, data + n);
    buf_.resize(n + AV_INPUT_BUFFER_PADDING_SIZE, 0);
    pkt_->data = buf_.data();
    pkt_->size = (int)n;
    pkt_->pts = ts;
    pkt_->dts = ts;
    int r = avcodec_send_packet(ctx_, pkt_);
    if (r == AVERROR(EAGAIN)) {
        // Full: take what's ready, then the packet goes in.
        if (!receive(out, err)) return false;
        r = avcodec_send_packet(ctx_, pkt_);
    }
    av_packet_unref(pkt_);
    if (r < 0) {
        err = averr("FFmpeg decode", r);
        return false;
    }
    return receive(out, err);
}

bool FfDecoder::receive(std::vector<DecodedFrame> &out, std::string &err) {
    for (;;) {
        const int r = avcodec_receive_frame(ctx_, frame_);
        if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) return true;
        if (r < 0) {
            err = averr("FFmpeg decode", r);
            return false;
        }
        if (frame_->format != AV_PIX_FMT_D3D11 || !frame_->data[0]) {
            av_frame_unref(frame_);
            err = "FFmpeg gave a picture that isn't on the GPU";
            return false;
        }
        DecodedFrame f;
        f.tex = reinterpret_cast<ID3D11Texture2D *>(frame_->data[0]);
        f.slice = (UINT)(intptr_t)frame_->data[1];
        f.ts = frame_->pts != AV_NOPTS_VALUE ? frame_->pts : frame_->best_effort_timestamp;
        f.corrupt = (frame_->flags & AV_FRAME_FLAG_CORRUPT) != 0 || frame_->decode_error_flags != 0;
        AVFrame *held = av_frame_alloc();
        if (!held) {
            av_frame_unref(frame_);
            err = "FFmpeg: out of memory";
            return false;
        }
        av_frame_move_ref(held, frame_);
        f.hold = std::shared_ptr<void>(held, [](void *p) {
            AVFrame *x = static_cast<AVFrame *>(p);
            av_frame_free(&x);
        });
        out.push_back(std::move(f));
    }
}

#endif

} // namespace qr
