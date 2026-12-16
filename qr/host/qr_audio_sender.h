// The PC's sound for one viewer. SPDX-License-Identifier: AGPL-3.0-or-later
//
// Off until the viewer asks (AUDIO on): nothing is captured before that, and capture stops at
// AUDIO off or when the viewer leaves, so a session's sound is never recorded unasked. Capture
// is upstream's WASAPI loopback of the default speaker (windows/host/rtc/Loopback.cpp), which
// encodes 20 ms Opus packets; each goes to the viewer as one QUIC datagram.
// A test tone (--audio-tone) stands in for the speaker in benchmarks.
#pragma once
#include "qr_quic.h"

#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace qr {

struct AudioStats {
    uint64_t packets = 0, bytes = 0, dropped = 0; // dropped: SendDatagram refused (too big, peer gone)
    bool on = false;
};

class AudioSender {
public:
    // s must stay valid until this is destroyed (the host holds every session it serves).
    // notify sends AUDIO_STATE to the viewer.
    AudioSender(Session &s, bool tone, std::function<void(uint64_t state, const std::string &why)> notify);
    ~AudioSender();
    // The viewer's AUDIO message. Returns at once; the capture thread starts or stops.
    void Set(bool on);
    AudioStats Stats();

private:
    void run();
    void send(const uint8_t *opus, size_t len, uint32_t ts48k);

    Session &s_;
    const bool tone_;
    std::function<void(uint64_t, const std::string &)> notify_;
    std::mutex mu_;
    std::condition_variable cv_;
    bool want_ = false, stop_ = false;
    AudioStats stats_;
    std::thread thread_;
};

} // namespace qr
