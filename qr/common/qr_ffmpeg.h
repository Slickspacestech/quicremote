// FFmpeg's DLLs (the LGPL build from qr/deps/ffmpeg), for the viewer's decoders and the host's
// encoders. They sit next to the program and are delay-loaded, from its own folder only:
// without them the program still runs, on Media Foundation alone.
// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <string>

namespace qr {

// Loads FFmpeg's DLLs from this program's folder, once. False, with the reason, when they're
// missing or don't match the headers this program was built with (or it was built without
// FFmpeg). Nothing of FFmpeg's may be called before this has returned true.
bool FfmpegLoaded(std::string *why = nullptr);

// "<what> failed (<FFmpeg's message for code>)". Only after FfmpegLoaded().
std::string FfError(const char *what, int code);

} // namespace qr
