// Plays the PC's sound in the viewer. SPDX-License-Identifier: AGPL-3.0-or-later
//
// Datagrams in (Push, from msquic's thread) -> AudioJitter -> libopus (concealment for a lost
// packet) -> WASAPI shared mode on the default speaker, 48 kHz stereo, kept about 40 ms ahead.
// Without a speaker (toSpeaker false: headless tests) the same loop runs against the clock, so
// the counts are what a speaker would have played.
#pragma once
#include "qr_audio_jitter.h"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>

namespace qr {

struct AudioPlayStats {
    AudioJitter::Stats jitter;
    uint64_t played = 0, concealed = 0, silent = 0, decodeErrors = 0; // 20 ms slots
    double delayMs = 0;  // buffered + queued at the speaker, now
    std::string device;  // the speaker's problem, if any
};

class AudioPlayer {
public:
    explicit AudioPlayer(bool toSpeaker);
    ~AudioPlayer();
    void Start();
    void Stop();
    void Push(uint32_t ts48k, const uint8_t *opus, size_t len);
    AudioPlayStats Stats();

private:
    void run();

    const bool toSpeaker_;
    std::atomic<bool> stop_{false};
    std::thread thread_;
    std::mutex mu_; // jitter_ and stats_
    AudioJitter jitter_;
    AudioPlayStats stats_;
};

} // namespace qr
