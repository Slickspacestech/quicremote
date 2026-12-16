// Plays the PC's sound in the viewer. SPDX-License-Identifier: AGPL-3.0-or-later
#include "qr_audio_player.h"

#include <windows.h>

#include <audioclient.h>
#include <mmdeviceapi.h>
#include <opus.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <vector>

namespace qr {
using Microsoft::WRL::ComPtr;

namespace {
constexpr UINT32 kRate = 48000, kSlotFrames = 960;
constexpr UINT32 kAheadFrames = 1920; // keep ~40 ms queued at the speaker

std::string hr_text(const char *what, HRESULT hr) {
    char buf[96];
    std::snprintf(buf, sizeof buf, "%s (0x%08lx)", what, (unsigned long)hr);
    return buf;
}

// The default speaker, shared mode, 48 kHz stereo 16-bit (Windows converts to the mix format).
struct Speaker {
    ComPtr<IAudioClient> client;
    ComPtr<IAudioRenderClient> render;
    UINT32 bufferFrames = 0;

    bool open(std::string &err) {
        ComPtr<IMMDeviceEnumerator> en;
        ComPtr<IMMDevice> dev;
        HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en));
        if (FAILED(hr)) return err = hr_text("audio devices", hr), false;
        if (FAILED(hr = en->GetDefaultAudioEndpoint(eRender, eConsole, &dev))) return err = hr_text("no speaker", hr), false;
        if (FAILED(hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void **)client.GetAddressOf())))
            return err = hr_text("speaker", hr), false;
        WAVEFORMATEX fmt{WAVE_FORMAT_PCM, 2, kRate, kRate * 4, 4, 16, 0};
        hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                1000000 /* 100 ms */, 0, &fmt, nullptr);
        if (FAILED(hr)) return err = hr_text("speaker format", hr), false;
        if (FAILED(hr = client->GetBufferSize(&bufferFrames))) return err = hr_text("speaker buffer", hr), false;
        if (FAILED(hr = client->GetService(IID_PPV_ARGS(&render)))) return err = hr_text("speaker output", hr), false;
        if (FAILED(hr = client->Start())) return err = hr_text("speaker start", hr), false;
        return true;
    }
    void close() {
        if (client) client->Stop();
        render.Reset();
        client.Reset();
    }
};
} // namespace

AudioPlayer::AudioPlayer(bool toSpeaker) : toSpeaker_(toSpeaker) {}

AudioPlayer::~AudioPlayer() { Stop(); }

void AudioPlayer::Start() {
    if (thread_.joinable()) return;
    {
        std::lock_guard lock(mu_);
        jitter_.Reset();
    }
    stop_ = false;
    thread_ = std::thread([this] { run(); });
}

void AudioPlayer::Stop() {
    stop_ = true;
    if (thread_.joinable()) thread_.join();
}

void AudioPlayer::Push(uint32_t ts48k, const uint8_t *opus, size_t len) {
    std::lock_guard lock(mu_);
    jitter_.Push(ts48k, opus, len);
}

AudioPlayStats AudioPlayer::Stats() {
    std::lock_guard lock(mu_);
    AudioPlayStats s = stats_;
    s.jitter = jitter_.GetStats();
    return s;
}

void AudioPlayer::run() {
    const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    int err = 0;
    OpusDecoder *dec = opus_decoder_create((opus_int32)kRate, 2, &err);
    Speaker spk;
    bool haveSpeaker = false;
    uint64_t nextTryUs = 0;
    std::vector<int16_t> pending; // decoded, not yet handed to the speaker (interleaved)
    // Without a speaker: a clock stands in for it.
    const auto t0 = std::chrono::steady_clock::now();
    uint64_t clockWritten = 0;
    auto nowUs = [&] { return (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count(); };

    while (!stop_ && dec) {
        if (toSpeaker_ && !haveSpeaker && nowUs() >= nextTryUs) {
            std::string why;
            haveSpeaker = spk.open(why);
            if (!haveSpeaker) {
                spk.close();
                nextTryUs = nowUs() + 2000000;
            }
            std::lock_guard lock(mu_);
            stats_.device = haveSpeaker ? "" : why;
        }
        // Frames still queued at the speaker (or the stand-in clock).
        UINT32 queued = 0;
        if (haveSpeaker) {
            HRESULT hr = spk.client->GetCurrentPadding(&queued);
            if (FAILED(hr)) { // unplugged, or the default speaker changed: open it again
                spk.close();
                haveSpeaker = false;
                nextTryUs = 0;
                continue;
            }
        } else {
            const uint64_t played = nowUs() * kRate / 1000000;
            if (clockWritten < played) clockWritten = played; // ran dry: the clock doesn't wait
            queued = (UINT32)(clockWritten - played);
        }
        // Top up to ~40 ms ahead, one 20 ms slot at a time.
        while ((size_t)queued + pending.size() / 2 < kAheadFrames) {
            std::vector<uint8_t> pkt;
            AudioJitter::Next n;
            {
                std::lock_guard lock(mu_);
                n = jitter_.Pop(pkt);
            }
            int16_t pcm[kSlotFrames * 2];
            int got = 0;
            if (n == AudioJitter::Next::Packet) got = opus_decode(dec, pkt.data(), (opus_int32)pkt.size(), pcm, kSlotFrames, 0);
            else if (n == AudioJitter::Next::Lost) got = opus_decode(dec, nullptr, 0, pcm, kSlotFrames, 0);
            if (got != (int)kSlotFrames) std::memset(pcm, 0, sizeof pcm);
            pending.insert(pending.end(), pcm, pcm + kSlotFrames * 2);
            std::lock_guard lock(mu_);
            if (n == AudioJitter::Next::Packet) stats_.played++;
            else if (n == AudioJitter::Next::Lost) stats_.concealed++;
            else stats_.silent++;
            if (n != AudioJitter::Next::Silence && got != (int)kSlotFrames) stats_.decodeErrors++;
        }
        // Hand over what fits.
        UINT32 frames = (UINT32)(pending.size() / 2);
        if (haveSpeaker) {
            frames = std::min(frames, spk.bufferFrames - std::min(spk.bufferFrames, queued));
            BYTE *data = nullptr;
            if (frames && SUCCEEDED(spk.render->GetBuffer(frames, &data))) {
                std::memcpy(data, pending.data(), (size_t)frames * 4);
                spk.render->ReleaseBuffer(frames, 0);
            } else {
                frames = 0;
            }
        } else {
            clockWritten += frames;
        }
        pending.erase(pending.begin(), pending.begin() + (ptrdiff_t)frames * 2);
        {
            std::lock_guard lock(mu_);
            stats_.delayMs = jitter_.Buffered() * 20.0 + ((double)queued + frames + pending.size() / 2.0) * 1000.0 / kRate;
        }
        Sleep(5);
    }
    if (!dec) {
        std::lock_guard lock(mu_);
        stats_.device = "the Opus decoder did not start";
    }
    spk.close();
    if (dec) opus_decoder_destroy(dec);
    if (SUCCEEDED(co)) CoUninitialize();
}

} // namespace qr
