// The PC's sound for one viewer. SPDX-License-Identifier: AGPL-3.0-or-later
#include "qr_audio_sender.h"

#include "TailOpus.h"
#include "rtc/Loopback.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <vector>

namespace qr {

AudioSender::AudioSender(Session &s, bool tone, std::function<void(uint64_t, const std::string &)> notify)
    : s_(s), tone_(tone), notify_(std::move(notify)) {
    thread_ = std::thread([this] { run(); });
}

AudioSender::~AudioSender() {
    {
        std::lock_guard lock(mu_);
        stop_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
}

void AudioSender::Set(bool on) {
    {
        std::lock_guard lock(mu_);
        want_ = on;
    }
    cv_.notify_all();
}

AudioStats AudioSender::Stats() {
    std::lock_guard lock(mu_);
    return stats_;
}

void AudioSender::send(const uint8_t *opus, size_t len, uint32_t ts48k) {
    // Datagrams wait in msquic while the congestion window is full, and audio that waited is no
    // use: past ~200 ms queued, drop new packets until the queue drains.
    bool ok = false;
    if (s_.PendingDatagrams() < 10) {
        qr_audio_packet a{ts48k, QR_AUDIO_OPUS, {opus, len}};
        uint8_t buf[QR_MAX_AUDIO_PACKET + 32];
        qr_writer w;
        qr_writer_init(&w, buf, sizeof buf);
        ok = qr_audio_packet_encode(&w, &a) == QR_OK && s_.SendDatagram(buf, w.len);
    }
    std::lock_guard lock(mu_);
    if (ok) {
        stats_.packets++;
        stats_.bytes += len;
    } else {
        stats_.dropped++;
    }
}

namespace {
// A 440 Hz tone, then a 660 Hz one, a second each, at -12 dBFS: for benchmarks without a speaker.
class Tone {
public:
    bool start(std::function<void(const uint8_t *, size_t, uint32_t)> onPacket) {
        enc_ = tailopus_create(48000, 2, 128000);
        if (!enc_) return false;
        thread_ = std::jthread([this, onPacket = std::move(onPacket)](std::stop_token stop) {
            const double kPi = 3.14159265358979323846;
            std::vector<int16_t> pcm(960 * 2);
            uint8_t pkt[480];
            uint64_t sample = 0;
            uint32_t ts = 0;
            auto next = std::chrono::steady_clock::now();
            while (!stop.stop_requested()) {
                for (int i = 0; i < 960; i++, sample++) {
                    const double hz = (sample / 48000) % 2 ? 660.0 : 440.0;
                    const int16_t v = (int16_t)(8192 * std::sin(2 * kPi * hz * (double)sample / 48000.0));
                    pcm[2 * i] = pcm[2 * i + 1] = v;
                }
                const int n = tailopus_encode_i16(enc_, pcm.data(), 960, pkt, sizeof pkt);
                if (n > 0) onPacket(pkt, (size_t)n, ts);
                ts += 960;
                next += std::chrono::milliseconds(20);
                std::this_thread::sleep_until(next);
            }
        });
        return true;
    }
    ~Tone() {
        thread_ = {}; // request stop + join before the encoder goes
        if (enc_) tailopus_destroy(enc_);
    }

private:
    TailOpusEncoder *enc_ = nullptr;
    std::jthread thread_;
};
} // namespace

void AudioSender::run() {
    std::unique_ptr<tv::Loopback> loop;
    std::unique_ptr<Tone> tone;
    bool running = false;
    auto onPacket = [this](const uint8_t *p, size_t n, uint32_t ts) { send(p, n, ts); };
    for (;;) {
        bool want;
        {
            std::unique_lock lock(mu_);
            cv_.wait(lock, [&] { return stop_ || want_ != running; });
            if (stop_) break;
            want = want_;
        }
        if (want) {
            bool ok;
            if (tone_) {
                tone = std::make_unique<Tone>();
                ok = tone->start(onPacket);
            } else {
                loop = std::make_unique<tv::Loopback>();
                ok = loop->start(onPacket); // false only if the encoder could not start; a missing
                                            // speaker is retried every 500 ms inside
            }
            running = true; // even on failure: only a new AUDIO on tries again
            std::printf("audio: %s\n", ok ? (tone_ ? "on (test tone)" : "on (the PC's speaker)") : "failed to start");
            std::fflush(stdout);
            {
                std::lock_guard lock(mu_);
                stats_.on = ok;
            }
            notify_(ok ? QR_AUDIO_ON : QR_AUDIO_FAILED, ok ? "" : "the PC's sound could not be captured");
        } else {
            loop.reset(); // stops and joins
            tone.reset();
            running = false;
            AudioStats st = Stats();
            std::printf("audio: off (%llu packets, %llu dropped)\n", (unsigned long long)st.packets, (unsigned long long)st.dropped);
            std::fflush(stdout);
            {
                std::lock_guard lock(mu_);
                stats_.on = false;
            }
            notify_(QR_AUDIO_OFF, "");
        }
    }
    loop.reset();
    tone.reset();
}

} // namespace qr
