// FFmpeg's DLLs, loaded once from the program's own folder. SPDX-License-Identifier: AGPL-3.0-or-later
#include "qr_ffmpeg.h"

#include <windows.h>

#include <mutex>

#ifdef QR_FFMPEG
#pragma warning(push, 0)
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/error.h>
#include <libavutil/log.h>
}
#pragma warning(pop)
#endif

namespace qr {

#ifndef QR_FFMPEG

bool FfmpegLoaded(std::string *why) {
    if (why) *why = "this program was built without FFmpeg";
    return false;
}

std::string FfError(const char *what, int) { return std::string(what) + " failed"; }

#else

bool FfmpegLoaded(std::string *why) {
    static std::once_flag once;
    static bool loaded = false;
    static std::string reason;
    std::call_once(once, [] {
        // Full paths in the program's own folder: never the current directory or PATH.
        // avcodec's own import of avutil then finds the avutil already loaded, and the
        // delay-load helper finds both by name when the first FFmpeg function is called.
        wchar_t exe[MAX_PATH];
        const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
        if (n == 0 || n >= MAX_PATH) {
            reason = "can't find this program's folder";
            return;
        }
        std::wstring dir(exe, n);
        dir.resize(dir.find_last_of(L"\\/") + 1);
        for (const wchar_t *name : {QR_AVUTIL_DLL, QR_AVCODEC_DLL}) {
            if (!LoadLibraryExW((dir + name).c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH)) {
                char buf[160];
                wsprintfA(buf, "%ls isn't next to this program (error %lu)", name, GetLastError());
                reason = buf;
                return;
            }
        }
        if ((avcodec_version() >> 16) != LIBAVCODEC_VERSION_MAJOR || (avutil_version() >> 16) != LIBAVUTIL_VERSION_MAJOR) {
            reason = "FFmpeg's DLLs are another version than this program was built with";
            return;
        }
        av_log_set_level(AV_LOG_FATAL); // a damaged frame is counted and resynced, not printed per macroblock
        loaded = true;
    });
    if (!loaded && why) *why = reason;
    return loaded;
}

std::string FfError(const char *what, int code) {
    char msg[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(code, msg, sizeof msg);
    return std::string(what) + " failed (" + msg + ")";
}

#endif

} // namespace qr
