// Audio: the jitter buffer, and upstream's CELT encoder decoded by libopus. AGPL-3.0-or-later
#include "TailOpus.h"
#include "qr_audio_jitter.h"

#include <opus.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>

#define CHECK(c)                                                         \
    do {                                                                 \
        if (!(c)) {                                                      \
            std::fprintf(stderr, "%s:%d: CHECK(%s)\n", __FILE__, __LINE__, #c); \
            std::exit(1);                                                \
        }                                                                \
    } while (0)

using qr::AudioJitter;
using Next = AudioJitter::Next;

static void push(AudioJitter &j, uint32_t ts, uint8_t tag) { j.Push(ts, &tag, 1); }

static Next pop(AudioJitter &j, int *tag = nullptr) {
    std::vector<uint8_t> out;
    Next n = j.Pop(out);
    if (tag) *tag = n == Next::Packet && !out.empty() ? out[0] : -1;
    return n;
}

static void test_in_order() {
    AudioJitter j(3);
    const uint32_t t0 = 1000;
    push(j, t0, 1);
    push(j, t0 + 960, 2);
    CHECK(pop(j) == Next::Silence); // 2 < target 3
    push(j, t0 + 1920, 3);
    int tag;
    CHECK(pop(j, &tag) == Next::Packet && tag == 1);
    CHECK(pop(j, &tag) == Next::Packet && tag == 2);
    CHECK(pop(j, &tag) == Next::Packet && tag == 3);
    CHECK(pop(j) == Next::Silence); // ran dry
    push(j, t0 + 2880, 4);          // the packet that was due, late: the network's doing
    CHECK(j.GetStats().underruns == 1 && j.GetStats().target == 4);
}

static void test_pause_is_not_underrun() {
    AudioJitter j(3);
    for (uint32_t i = 0; i < 3; i++) push(j, i * 960, 1);
    for (int i = 0; i < 3; i++) CHECK(pop(j) == Next::Packet);
    CHECK(pop(j) == Next::Silence);
    // The PC was quiet for 2 s: loopback sent nothing, and the host's clock moved on.
    push(j, 2880 + 96000, 2);
    CHECK(j.GetStats().underruns == 0 && j.GetStats().pauses == 1 && j.GetStats().target == 3);
}

static void test_loss_and_reorder() {
    AudioJitter j(3);
    const uint32_t t0 = 50;
    push(j, t0, 1);
    push(j, t0 + 1920, 3); // 2 is late
    push(j, t0 + 960, 2);  // ... and comes before the slot is played
    push(j, t0 + 3840, 5); // 4 is lost
    int tag;
    CHECK(pop(j, &tag) == Next::Packet && tag == 1);
    CHECK(pop(j, &tag) == Next::Packet && tag == 2);
    CHECK(pop(j, &tag) == Next::Packet && tag == 3);
    CHECK(pop(j) == Next::Lost);
    push(j, t0 + 2880, 4); // too late now: its slot was concealed
    CHECK(pop(j, &tag) == Next::Packet && tag == 5);
    CHECK(j.GetStats().lost == 1 && j.GetStats().late == 1);
    push(j, t0 + 4800, 6);
    push(j, t0 + 4800, 6);
    CHECK(j.GetStats().duplicate == 1);
}

static void test_wrap() {
    AudioJitter j(2);
    const uint32_t t0 = 0xFFFFFFFFu - 959u; // the next packet's stamp wraps past 2^32
    push(j, t0, 1);
    push(j, t0 + 960u, 2);
    push(j, t0 + 1920u, 3);
    int tag;
    CHECK(pop(j, &tag) == Next::Packet && tag == 1);
    CHECK(pop(j, &tag) == Next::Packet && tag == 2);
    CHECK(pop(j, &tag) == Next::Packet && tag == 3);
}

static void test_clock_jump_and_off_grid() {
    AudioJitter j(2);
    push(j, 0, 1);
    push(j, 960, 2);
    int tag;
    CHECK(pop(j, &tag) == Next::Packet && tag == 1);
    CHECK(pop(j, &tag) == Next::Packet && tag == 2);
    // The host re-synced its clock after a capture gap: 10 s later and off the 960 grid.
    push(j, 480000 + 333, 3);
    push(j, 480000 + 333 + 960, 4);
    CHECK(pop(j, &tag) == Next::Packet && tag == 3);
    CHECK(pop(j, &tag) == Next::Packet && tag == 4);
    // A small jump (within a slot) is the same slot, not a loss.
    push(j, 480000 + 333 + 1920 + 100, 5);
    CHECK(pop(j, &tag) == Next::Packet && tag == 5);
    CHECK(j.GetStats().lost == 0);
}

static void test_too_far_behind() {
    AudioJitter j(3, 2, 8, 12);
    for (uint32_t i = 0; i < 3; i++) push(j, i * 960, (uint8_t)i);
    int tag;
    CHECK(pop(j, &tag) == Next::Packet && tag == 0);
    // A burst: 20 packets at once (a stall on the path). Keeps the newest `target`.
    for (uint32_t i = 3; i < 23; i++) push(j, i * 960, (uint8_t)i);
    CHECK(j.GetStats().skipped > 0);
    CHECK(j.Buffered() <= 12);
    CHECK(pop(j, &tag) == Next::Packet && tag >= 10);
}

static void test_target_falls() {
    AudioJitter j(3, 2, 8);
    push(j, 0, 1);
    CHECK(pop(j) == Next::Silence);
    // Feed a steady stream for 31 s: the target drops from 3 to 2.
    uint32_t ts = 0;
    for (int i = 0; i < 1600; i++) {
        push(j, ts += 960, 1);
        pop(j);
    }
    CHECK(j.GetStats().target == 2);
}

static void test_opus_roundtrip() {
    TailOpusEncoder *enc = tailopus_create(48000, 2, 128000);
    CHECK(enc);
    int err = 0;
    OpusDecoder *dec = opus_decoder_create(48000, 2, &err);
    CHECK(dec && err == OPUS_OK);
    const double kPi = 3.14159265358979323846;
    std::vector<int16_t> in(960 * 2), out(960 * 2);
    double inEnergy = 0, outEnergy = 0;
    int crossings = 0, prevSign = 0;
    uint8_t pkt[480];
    for (int f = 0; f < 50; f++) { // 1 s of a 1 kHz tone at -12 dBFS
        for (int i = 0; i < 960; i++) {
            const double t = (f * 960 + i) / 48000.0;
            const int16_t v = (int16_t)(8192 * std::sin(2 * kPi * 1000 * t));
            in[2 * i] = in[2 * i + 1] = v;
        }
        const int n = tailopus_encode_i16(enc, in.data(), 960, pkt, sizeof pkt);
        CHECK(n > 0);
        CHECK(opus_packet_get_samples_per_frame(pkt, 48000) == 960);
        const int got = opus_decode(dec, pkt, n, out.data(), 960, 0);
        CHECK(got == 960);
        if (f < 10) continue; // let both settle
        for (int i = 0; i < 960; i++) {
            inEnergy += (double)in[2 * i] * in[2 * i];
            outEnergy += (double)out[2 * i] * out[2 * i];
            const int sign = out[2 * i] > 200 ? 1 : out[2 * i] < -200 ? -1 : 0;
            if (sign && prevSign && sign != prevSign) crossings++;
            if (sign) prevSign = sign;
        }
    }
    const double ratio = std::sqrt(outEnergy / inEnergy);
    std::printf("opus: level out/in %.2f, %d sign changes in 0.8 s (1 kHz = 1600)\n", ratio, crossings);
    CHECK(ratio > 0.7 && ratio < 1.3);
    CHECK(crossings > 1500 && crossings < 1700);
    // Concealment for a lost packet: decodes to a full slot.
    CHECK(opus_decode(dec, nullptr, 0, out.data(), 960, 0) == 960);
    opus_decoder_destroy(dec);
    tailopus_destroy(enc);
}

int main() {
    test_in_order();
    test_pause_is_not_underrun();
    test_loss_and_reorder();
    test_wrap();
    test_clock_jump_and_off_grid();
    test_too_far_behind();
    test_target_falls();
    test_opus_roundtrip();
    std::printf("test_audio: ok\n");
    return 0;
}
