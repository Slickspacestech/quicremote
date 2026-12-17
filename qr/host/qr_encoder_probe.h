// SPDX-License-Identifier: AGPL-3.0-or-later
// Encoder picks in a child process, after RustDesk's hwcodec (its start_check_process): a
// graphics driver that crashes or hangs while an encoder opens takes the child down, not the
// host. The child (qr_host --probe-encoders) runs tv::selectEncoder on a blank picture of the
// display's size on that adapter and reports each candidate as it opens and finishes; the one
// it was on when it died or went quiet for 30 s is marked bad, and the child runs again
// without it. The verdict is kept in encoders.txt per GPU (vendor, device, subsystem,
// revision and driver version, so a driver update probes again), size and frame rate, and is
// handed to tv::seedEncoderChoice / tv::markEncoderBad: the host itself opens only the pick
// and never a candidate that crashed the child.
#pragma once

#include <dxgi.h>

#include "media/Encoder.h" // tv::VideoCodec (and EncoderSelection.h)

#include <functional>
#include <string>
#include <vector>

namespace qr {

// --h264-profile: high, main or baseline (constrained baseline).
inline bool ParseH264Profile(const std::string &s, tv::H264Profile &out) {
    if (s == "high") out = tv::H264Profile::High;
    else if (s == "main") out = tv::H264Profile::Main;
    else if (s == "baseline") out = tv::H264Profile::Baseline;
    else return false;
    return true;
}

// Turns probing on: the cache lives in dir (created if missing), and the child gets
// childArgs as well (the encoder tuning flags, so it opens encoders as the host will).
// timeoutSeconds: a child that answers nothing for this long is ended (tests shorten it).
void SetEncoderProbe(const std::wstring &dir, const std::vector<std::wstring> &childArgs, int timeoutSeconds = 30);
// Before a pick for this adapter, size, frame rate and codec: from encoders.txt, else from a
// child. Does nothing unless SetEncoderProbe was called. Blocks for as long as the child runs.
void ProbeEncoders(IDXGIAdapter1 *adapter, int width, int height, int fps, int vbvFrames, tv::VideoCodec codec = tv::VideoCodec::H264);
// The child: qr_host --probe-encoders --luid HIGH:LOW --size WxH --fps N --vbv-frames N [--codec hevc]
// [--skip LABEL]... [tuning flags, --h264-profile among them]. Prints "probe\t<stage>\t<label>\t<detail>" lines.
// test also hears every stage, after it is printed (test_encoder_probe crashes or hangs there).
int RunEncoderProbe(int argc, char **argv, std::function<void(const std::string &label, const char *stage)> test = {});
// "vendor-device-subsystem-revision-driver", e.g. 8086-a7a0-30c917aa-04-31.0.101.5186.
std::string GpuSignature(IDXGIAdapter1 *adapter);

} // namespace qr
