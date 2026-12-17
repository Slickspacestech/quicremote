// The host's encoder pick: FFmpeg's vendor encoder first, then Media Foundation's.
// SPDX-License-Identifier: AGPL-3.0-or-later
#include "qr_video_encoder.h"

#include "qr_ffencoder.h"
#include "qr_ffmpeg.h"

#include <algorithm>
#include <cstdio>
#include <map>
#include <mutex>
#include <set>
#include <tuple>

using Microsoft::WRL::ComPtr;

namespace qr {
namespace {

std::mutex g_mu;
FfEncoders g_which = FfEncoders::Nvidia;
int g_gopFrames = 0, g_vbvFrames = 1;
std::string g_extraOpts;
using SeedKey = std::tuple<LONG, DWORD, int, int, int, int>; // adapter, width, height, fps, codec
std::map<SeedKey, std::string> g_seeds;
std::set<std::tuple<LONG, DWORD, std::string>> g_bad;
std::function<void(const std::string &, const char *, const std::string &)> g_observer;

void Notify(const std::string &label, const char *stage, const std::string &detail = {}) {
    std::function<void(const std::string &, const char *, const std::string &)> o;
    {
        std::lock_guard lock(g_mu);
        o = g_observer;
    }
    if (o) o(label, stage, detail);
}

} // namespace

void SetFfEncoders(FfEncoders which) {
    std::lock_guard lock(g_mu);
    g_which = which;
}

FfEncoders GetFfEncoders() {
    std::lock_guard lock(g_mu);
    return g_which;
}

bool ParseFfEncoders(const std::string &s, FfEncoders &out) {
    if (s == "off") out = FfEncoders::Off;
    else if (s == "nvidia") out = FfEncoders::Nvidia;
    else if (s == "all") out = FfEncoders::All;
    else return false;
    return true;
}

void SetEncoderRateBuffer(int gopFrames, int vbvFrames) {
    std::lock_guard lock(g_mu);
    g_gopFrames = gopFrames;
    g_vbvFrames = vbvFrames;
}

void SetFfExtraOptions(const std::string &opts) {
    std::lock_guard lock(g_mu);
    g_extraOpts = opts;
}

std::string GetFfExtraOptions() {
    std::lock_guard lock(g_mu);
    return g_extraOpts;
}

std::string FfEncoderLabel(UINT vendor, tv::VideoCodec codec) {
    const FfEncoders which = GetFfEncoders();
    const char *prefix = codec == tv::VideoCodec::H265 ? "hevc" : "h264";
    if (vendor == 0x10DE && which != FfEncoders::Off) return std::string(prefix) + "_nvenc";
    if (vendor == 0x1002 && which == FfEncoders::All) return std::string(prefix) + "_amf";
    return {};
}

bool IsFfEncoderLabel(const std::string &label) {
    return label.ends_with("_nvenc") || label.ends_with("_amf");
}

void SeedFfChoice(LUID adapter, int width, int height, int fps, tv::VideoCodec codec, const std::string &label) {
    std::lock_guard lock(g_mu);
    g_seeds[{adapter.HighPart, adapter.LowPart, width, height, fps, (int)codec}] = label;
}

void MarkFfBad(LUID adapter, const std::string &label) {
    std::lock_guard lock(g_mu);
    g_bad.insert({adapter.HighPart, adapter.LowPart, label});
}

void SetFfObserver(std::function<void(const std::string &, const char *, const std::string &)> observer) {
    std::lock_guard lock(g_mu);
    g_observer = std::move(observer);
}

std::unique_ptr<VideoEncoder> SelectEncoder(ID3D11Texture2D *sample, UINT vendor, tv::VideoCodec codec, int fps, int bitrate,
                                            std::string &implementation, const std::vector<std::string> &failed, std::string *err,
                                            tv::H264Profile profile) {
    const std::string label = sample ? FfEncoderLabel(vendor, codec) : std::string();
    if (!label.empty() && std::find(failed.begin(), failed.end(), label) == failed.end()) {
        ComPtr<ID3D11Device> dev;
        sample->GetDevice(&dev);
        D3D11_TEXTURE2D_DESC desc{};
        sample->GetDesc(&desc);
        LUID luid{};
        ComPtr<IDXGIDevice> dxgi;
        ComPtr<IDXGIAdapter> adapter;
        DXGI_ADAPTER_DESC ad{};
        if (SUCCEEDED(dev.As(&dxgi)) && SUCCEEDED(dxgi->GetAdapter(&adapter)) && SUCCEEDED(adapter->GetDesc(&ad))) luid = ad.AdapterLuid;
        bool skip = false;
        int gop, vbv;
        {
            std::lock_guard lock(g_mu);
            skip = g_bad.count({luid.HighPart, luid.LowPart, label}) > 0;
            // The probe picked something else here (FFmpeg's failed in its child): don't try again.
            auto it = g_seeds.find({luid.HighPart, luid.LowPart, (int)desc.Width, (int)desc.Height, fps, (int)codec});
            if (it != g_seeds.end() && it->second != label) skip = true;
            gop = g_gopFrames;
            vbv = g_vbvFrames;
        }
        std::string why;
        if (!skip && FfmpegLoaded(&why)) {
            Notify(label, "open");
            auto enc = std::make_unique<FfEncoder>();
            std::string ferr;
            if (enc->Open(dev.Get(), label, (int)desc.Width, (int)desc.Height, fps, bitrate, gop, vbv, profile, ferr) &&
                enc->SelfTest(sample, ferr)) {
                Notify(label, "ok", "FFmpeg");
                implementation = label;
                return enc;
            }
            std::fprintf(stderr, "%s: %s\n", label.c_str(), ferr.c_str());
            Notify(label, "failed", ferr);
        }
    }
    auto mf = sample ? tv::selectEncoder(sample, vendor, codec, fps, bitrate, implementation, failed, err, profile) : nullptr;
    return mf ? std::make_unique<MfVideoEncoder>(std::move(mf)) : nullptr;
}

std::unique_ptr<VideoEncoder> SelectSoftwareEncoder(int width, int height, tv::VideoCodec codec, int fps, int bitrate,
                                                    std::string &implementation, const std::vector<std::string> &failed,
                                                    std::string *err, tv::H264Profile profile) {
    auto mf = tv::selectSoftwareEncoder(width, height, codec, fps, bitrate, implementation, failed, err, profile);
    return mf ? std::make_unique<MfVideoEncoder>(std::move(mf)) : nullptr;
}

} // namespace qr
