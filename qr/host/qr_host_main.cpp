// qr_host: the QuicRemote host. Run by hand it is a console program in the signed-in user's
// session (the phase 2 measurements); installed as a service (qr_service.h) it runs as SYSTEM
// in the console session and also reaches the sign-in screen, the lock screen and UAC.
// SPDX-License-Identifier: AGPL-3.0-or-later
//
//   qr_host [--source desktop|synthetic] [--port N | --relay H:P --token HEX]
//           [--fps 60] [--bitrate 6000000] [--fixed-bitrate] [--size 1920x1080] [--no-stamp] [--displays N]
//           [--max-bitrate 20000000] [--vbv-frames 1] [--capture-min-ms MS] [--source-fps N] [--synthetic-gpu nvidia|amd|intel]
//           [--once] [--seconds N] [--bbr] [--log-adapt] [--gpu-priority normal|high|realtime]
//           [--control | --secret HEX] [--log-input] [--copy-files PATH;PATH] [--log PATH]
//           [--files-to DIR] [--no-bulk-pacing] [--displays-change S:N] [--audio-tone] [--no-encoder-warmup]
//           [--no-notice] [--no-direct] [--no-scenario] [--quality-vs-speed N] [--no-direct-input]
//           [--encoder-wait-ms N] [--hw-boost] [--still-refines N] [--refine-done-bytes N] [--no-encoder-probe]
//           [--h264-profile high|main|baseline] [--key-budget N] [--max-qp N]
//           [--ladder full|fps|off] [--bpp-target X] [--dump-y N DIR] [--codec h264|hevc]
//           [--ffmpeg-encoders off|nvidia|all] [--ffmpeg-opts NAME=VALUE,...] [--no-lock-after]
//   qr_host --install-service ARGS | --uninstall-service      (see qr_service.h)
//
// --control: let a viewer drive the mouse and keyboard, paste keystrokes, share the clipboard
// and send files both ways, if it presents the secret printed at start ("control-secret <hex>")
// as its --secret; --secret HEX sets that secret instead of making one. Without either, every
// viewer only watches. This stands in for the platform's signed grants until phase 4.
// While a technician is connected the PC shows who, with an "End session" button (qr_notice.h);
// --no-notice leaves it out (the synthetic source never shows it). Under privacy mode, which
// covers that button, Ctrl+Alt+Delete at the PC does the same (qr_escape.h). When the PC's own
// user's session (QR_PERM_OWN_USER) is over, the PC locks, privacy mode staying on until it has
// (desktop source; --no-lock-after: not). --log-input prints each input event, clipboard change and file. Files from the viewer go to
// the signed-in user's Downloads folder (as the service: read and written as that user, and
// refused at the sign-in screen, where nobody is). --log appends everything printed to PATH. --copy-files puts those files on this PC's clipboard
// as File Explorer's Copy does, for testing the viewer's "get the copied files". --files-to saves
// a viewer's files in DIR instead, and allows files with the synthetic source too (benchmarks of
// file transfers beside video). --no-bulk-pacing sends files with the old fixed 16 MB window
// instead of pacing them by the round trip (A/B tests; see qr_bulk_pacer.h).
//
// Direct connections: a platform session that came through the relay may also try a direct one
// (QR_PERM_DIRECT in its tokens; qr_wire.h PATHS, qr_direct.h). Asked by the viewer, the host
// takes a fresh UDP port, learns where the relay sees it, punches towards the viewer's address,
// lets that address in with the "QuicRemote host (direct)" firewall rule and listens on the port.
// The viewer's second connection (HELLO caps QR_CAP_PATH, the same token) joins the session
// beside the relayed one, which stays as the standby: the one the viewer last subscribed on
// carries the picture. A direct listener nobody used goes after 20 s. --no-direct offers none;
// --no-firewall leaves the rule alone (tests on one PC, where loopback needs none).
//
// Every 2 s while a viewer streams, the log has a line per display (fps, bitrate, encode and
// ACK times) and a "net" line per viewer connection: msquic's RTT, packets lost and coming back,
// and how long the acknowledged frames waited on congestion, pacing, flow control or stream credit.
//
// Encoder tuning taken from RustDesk's hwcodec (each flag turns one off, for A/B tests): the
// encoder is told it carries a remote desktop (--no-scenario: not); hardware encoders run at
// upstream's balanced setting (--quality-vs-speed N, 0-100, 0 = fastest, which builds 28-29 used;
// default 50); H.264 High profile (--h264-profile high|main|baseline, default high: CABAC and 8x8
// transforms, where builds before 30 used constrained baseline; an encoder that won't take it
// falls back to main, then baseline, and the log says which it took); the
// capture draws its NV12 picture straight into the encoder's own texture (--no-direct-input:
// a copy, as upstream); an encoder that answers nothing for --encoder-wait-ms (default 1000,
// 0 = wait for ever) has failed and is reopened. --hw-boost: a hardware encoder that keeps busy
// pictures well under budget at 4 Mbit/s or less is asked for more, up to hwcodec's 2x (off:
// AMD's encoder fills its budget, and the measured boost chased easy pictures instead).
// Each display's encoder is picked at start in a child process (qr_encoder_probe.h), so a
// driver that crashes opening one doesn't take the host with it; the verdicts are kept in
// encoders.txt beside the log. --no-encoder-probe picks in this process, as upstream.
// A keyframe asked for (or an encoder's first) may use --key-budget frames' worth of bits
// (default 4, twice that for NVENC, which holds a keyframe to its buffer; 1 = one frame's, as
// before), so it isn't squeezed into one frame's budget, which
// made it blocky until refinements caught up; the frame after it gets the normal rate back. A frame is flagged as a keyframe only when it holds an IDR,
// and a keyframe asked for that doesn't come out as one reopens the encoder (RustDesk always
// starts again with a new encoder). Each viewer connection numbers a display's frames on one
// line that a replacement sender carries on (a re-subscribe, a moved display); a sender being
// retired sends nothing more. A frame that cannot be sent is followed by a keyframe.
// On a thin link the frame rate gives way (60, 30, 20, 15, 10) and the picture keeps its size,
// as WebRTC does for screen content and RustDesk always does: static text stays sharp.
// --ladder full (an experiment, for side-by-side tests) lets the size give way too (qr_ladder.h):
// while busy pictures get under --bpp-target bits per pixel (default 0.04, counted at 30
// pictures a second) for a second, it captures at 75% or 50% of the display's size, which the
// viewer scales back up, and goes back up a step after 10 busy seconds with room to spare.
// --ladder off keeps the frame rate too. --max-qp N (0 = the encoder's own, the default) caps how coarse a
// picture may get, bitrate or not, where the encoder takes it.
// --codec hevc: HEVC to a viewer that says it decodes it (one with the FFmpeg decoder and a GPU
// that decodes HEVC), from the PC's hardware HEVC encoder, which costs fewer bits for the same
// picture than H.264. Without one, or to an older viewer, H.264 as before. Default h264.
// --ffmpeg-encoders: which GPU vendors' own encoders are driven through FFmpeg (qr_ffencoder.h)
// ahead of Media Foundation's: nvidia (the default: NVENC, where NVIDIA's Media Foundation
// encoder won't start under the service on some drivers), all (AMD's AMF too) or off. Intel's
// always use Media Foundation. FFmpeg's DLLs sit next to the host; without them, Media Foundation.
// --ffmpeg-opts: tests only, more of FFmpeg's encoder options over ours (e.g. qmin=16, rc=cbr); a name
//   the encoder lacks is tried as a codec option (g, bf).
// After a change, a still picture is resent 6 times quickly, then up to --still-refines times
// every 250 ms (default 30; -1 = for as long as nothing changes, as upstream), then every 2 s.
// The 250 ms resends stop sooner once one comes out under --refine-done-bytes (default: 1 byte
// per 1000 pixels, about 2 KB at 1080p; 0 = never sooner): the picture has stopped sharpening.
// Build 29's fixed 8 is --still-refines 8 --refine-done-bytes 0.
// --dump-y N DIR (tests): the luma of every Nth new picture, as the encoder gets it, to
// DIR\<capture_us>.y, for the viewer's --psnr DIR on the same PC (qr_ycmp.h).
//
// Sound: a viewer with the secret may turn on the PC's sound (AUDIO); it is off at the start of
// every session and nothing is captured until then (qr_audio_sender.h). --audio-tone sends a
// test tone instead of the speaker, and allows sound with the synthetic source too.
//
// Displays plugged in, removed or resized during a session: the host lists them again every 2 s
// and sends viewers DISPLAYS. A display keeps its id while it is plugged in (ids follow Windows'
// display names, never list positions); a removed one stops streaming, a resized one is captured
// again at its new size. --displays-change S:N tests this with the synthetic source: after S
// seconds there are N synthetic displays instead of --displays.
//
// --gpu-priority: the GPU scheduling class of this process (D3DKMTSetProcessSchedulingPriorityClass)
// and the capture device's GPU thread priority, so a game or a browser scrolling at 165 Hz does
// not starve capture and encoding (OBS does the same when it runs elevated). high and realtime
// need SeIncreaseBasePriorityPrivilege: run elevated, or as the service. Default normal.
//
// --capture-min-ms: the shortest interval Windows Graphics Capture may deliver frames at.
// Default: half a frame interval, so a 100 or 144 Hz screen is not held to Windows' own
// 16.7 ms minimum (which gives 50 or 48 pictures a second). 0 keeps Windows' default.
// --source-fps: how often the synthetic scene is redrawn (default --fps), to stand in for a
// screen that refreshes faster than the host sends. --displays N: the synthetic source offers N
// displays side by side (default 1), for testing a viewer that shows several at once.
// --steady-caret: the synthetic scene's caret doesn't blink, so its idle seconds (with
// --no-stamp) are a still screen, for testing still refinement. --synthetic-gpu: draw the scene
// on that vendor's GPU instead of the first one, to test its encoder on a PC with two.
//
// A viewer may stream several displays at once (WELCOME's QR_FEATURE_DISPLAYS, SUBSCRIBE ADD):
// each gets its own capture, encoder and rate control.
//
// Prints the certificate fingerprint (the viewer's --pin), then stats every 2 s: frames,
// bitrate, encode and acknowledgement delay, and this process's CPU use.
#include "qr_audio_sender.h"
#include "qr_ask.h"
#include "qr_ctl.h"
#include "qr_direct.h"
#include "qr_firewall.h"
#include "qr_relay.h"
#include "qr_grant.h"
#include "qr_notice.h"
#include "qr_platform.h"
#include "qr_privacy.h"
#include "qr_clipboard.h"
#include "qr_files.h"
#include "qr_input.h"
#include "qr_relay_bind.h"
#include "qr_ladder.h"
#include "qr_sender.h"
#include "qr_service.h"

#include "media/Encoder.h"
#include "qr_encoder_probe.h"
#include "qr_video_encoder.h"

#include <bcrypt.h>
#include <shellapi.h>

#include <shellscalingapi.h>
#include <sddl.h>
#include <shlobj.h>
#include <timeapi.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

using namespace qr;

namespace {
// A 1 ms timer for the whole run. The encoder Media Foundation transform waits on its own
// threads, and at Windows' default 15.6 ms tick every wait rounds up: on a loopback bench the
// AMD encoder went from 12 to 31 ms a frame a few seconds into a run (two ticks) and the host
// fell to 32 frames a second. Windows 11 also ignores the request for a process it thinks
// nobody sees (hidden, minimized, occluded) unless the process opts out, as this one does.
// Upstream's host does the same per session (timeBeginPeriod in windows/host/rtc/Session.cpp).
void KeepFineTimers() {
    PROCESS_POWER_THROTTLING_STATE state{};
    state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    state.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED | PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
    state.StateMask = 0; // throttle neither
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &state, sizeof state);
    timeBeginPeriod(1);
}

// D3DKMT_SCHEDULINGPRIORITYCLASS values (d3dkmthk.h is in the WDK, not the SDK).
constexpr int kGpuClassNormal = 2, kGpuClassHigh = 4, kGpuClassRealtime = 5;

// Returns what happened, for the log.
std::string SetGpuPriority(const std::string &mode) {
    if (mode == "normal") return "normal";
    HANDLE token = nullptr;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) {
        TOKEN_PRIVILEGES tp{};
        tp.PrivilegeCount = 1;
        tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
        if (LookupPrivilegeValueW(nullptr, SE_INC_BASE_PRIORITY_NAME, &tp.Privileges[0].Luid))
            AdjustTokenPrivileges(token, FALSE, &tp, sizeof tp, nullptr, nullptr);
        CloseHandle(token);
    }
    using SetClass = LONG(APIENTRY *)(HANDLE, int);
    auto fn = reinterpret_cast<SetClass>(GetProcAddress(GetModuleHandleW(L"gdi32.dll"), "D3DKMTSetProcessSchedulingPriorityClass"));
    if (!fn) return mode + " unavailable";
    const LONG status = fn(GetCurrentProcess(), mode == "realtime" ? kGpuClassRealtime : kGpuClassHigh);
    char buf[64];
    std::snprintf(buf, sizeof buf, "%s (status 0x%08lx)", mode.c_str(), (unsigned long)status);
    return status == 0 ? mode : std::string("refused: ") + buf;
}

struct Args {
    std::string source = "desktop", relay, token;
    int port = 0, fps = 60, bitrate = 6000000, maxBitrate = 20000000, vbvFrames = 1, seconds = 0, width = 1920, height = 1080;
    int sourceFps = 0;
    int syntheticDisplays = 1;
    double captureMinMs = -1; // -1: half a frame interval
    std::string gpuPriority = "normal";
    std::string secret; // hex; empty = view only
    uint64_t deviceId = 0;              // the platform's id for this PC (with --grant-key)
    std::vector<std::string> grantKeys; // the platform's public keys (hex): sessions need its token
    std::string copyFiles;
    std::string filesTo;              // tests: save files here, and allow them with --source synthetic
    int displaysChangeAt = 0, displaysChangeTo = 0; // tests: --displays-change S:N
    std::string log;                  // append stdout and stderr here
    std::string stopEvent, sasEvent;  // from the service: when to exit; how to ask for Ctrl+Alt+Del
    uintptr_t certHandle = 0;         // from the service: the pipe with the certificate
    bool steadyCaret = false;
    std::string syntheticGpu;         // --synthetic-gpu
    bool fixed = false, stamp = true, once = false, bbr = false, logAdapt = false, control = false, logInput = false;
    bool audioTone = false;
    bool encoderWarmup = true; // pick each display's encoder at start, not when the first viewer comes
    int askSeconds = 45;       // Ask first: how long the PC's user has to answer
    bool noListen = false;     // no listener of its own: sessions only through op=listen (managed)
    bool noNotice = false;     // --no-notice: no "connected" notice on the PC
    bool noLockAfter = false;  // --no-lock-after: the PC doesn't lock after its own user's session
    bool noDirect = false;     // --no-direct: platform sessions stay relayed (no PATHS)
    bool noFirewall = false;   // --no-firewall: leave the direct rule alone (tests on one PC)
    bool scenario = true, directInput = true, hwBoost = false; // encoder tuning (see the header)
    bool encoderProbe = true;  // --no-encoder-probe: pick encoders in this process (qr_encoder_probe.h)
    int qualityVsSpeed = 50, encoderWaitMs = 1000, stillRefines = 30, refineDoneBytes = -1, keyBudgetFrames = 4, maxQp = 0;
    std::string h264Profile = "high"; // --h264-profile
    std::string ladder = "fps";       // --ladder
    std::string codec = "h264";       // --codec
    std::string ffmpegEncoders = "nvidia"; // --ffmpeg-encoders
    std::string ffmpegOpts;          // --ffmpeg-opts
    double bppTarget = 0.04;          // --bpp-target
    int dumpYEvery = 0;        // --dump-y N DIR (tests)
    std::string dumpYDir;
    uintptr_t controlHandle = 0; // from the service: its end of the control pipe (qr_ctl.h)
    std::string controlPipe;   // tests: serve the control protocol on this pipe name
    std::string platformFile;  // from the service: the platform's keys, device id and brand (qr_ctl.h)
};

bool parse(int argc, char **argv, Args &a) {
    for (int i = 1; i < argc; i++) {
        std::string k = argv[i];
        auto val = [&](std::string &out) {
            if (i + 1 >= argc) return false;
            out = argv[++i];
            return true;
        };
        std::string v;
        if (k == "--fixed-bitrate") a.fixed = true;
        else if (k == "--no-stamp") a.stamp = false;
        else if (k == "--steady-caret") a.steadyCaret = true;
        else if (k == "--once") a.once = true;
        else if (k == "--bbr") a.bbr = true;
        else if (k == "--log-adapt") a.logAdapt = true;
        else if (k == "--control") a.control = true;
        else if (k == "--log-input") a.logInput = true;
        else if (k == "--no-bulk-pacing") FileSender::Pacing = false;
        else if (k == "--audio-tone") a.audioTone = true;
        else if (k == "--no-encoder-warmup") a.encoderWarmup = false;
        else if (k == "--no-listen") a.noListen = true;
        else if (k == "--no-notice") a.noNotice = true;
        else if (k == "--no-lock-after") a.noLockAfter = true;
        else if (k == "--no-direct") a.noDirect = true;
        else if (k == "--no-firewall") a.noFirewall = true;
        else if (k == "--no-scenario") a.scenario = false;
        else if (k == "--no-direct-input") a.directInput = false;
        else if (k == "--hw-boost") a.hwBoost = true;
        else if (k == "--no-encoder-probe") a.encoderProbe = false;
        else if (!val(v)) return false;
        else if (k == "--secret") a.secret = v;
        else if (k == "--device-id") a.deviceId = _strtoui64(v.c_str(), nullptr, 10);
        else if (k == "--grant-key") a.grantKeys.push_back(v);
        else if (k == "--ask-seconds") a.askSeconds = atoi(v.c_str());
        else if (k == "--control-handle") a.controlHandle = (uintptr_t)_strtoui64(v.c_str(), nullptr, 10);
        else if (k == "--control-pipe") a.controlPipe = v;
        else if (k == "--platform-file") a.platformFile = v;
        else if (k == "--copy-files") a.copyFiles = v;
        else if (k == "--files-to") a.filesTo = v;
        else if (k == "--displays-change") {
            if (sscanf_s(v.c_str(), "%d:%d", &a.displaysChangeAt, &a.displaysChangeTo) != 2 || a.displaysChangeTo < 1 ||
                a.displaysChangeTo > QR_MAX_DISPLAYS)
                return false;
        }
        else if (k == "--log") a.log = v;
        else if (k == "--stop-event") a.stopEvent = v;
        else if (k == "--sas-event") a.sasEvent = v;
        else if (k == "--cert-handle") a.certHandle = (uintptr_t)_strtoui64(v.c_str(), nullptr, 10);
        else if (k == "--source") a.source = v;
        else if (k == "--relay") a.relay = v;
        else if (k == "--token") a.token = v;
        else if (k == "--port") a.port = atoi(v.c_str());
        else if (k == "--fps") a.fps = atoi(v.c_str());
        else if (k == "--bitrate") a.bitrate = atoi(v.c_str());
        else if (k == "--max-bitrate") a.maxBitrate = atoi(v.c_str());
        else if (k == "--vbv-frames") a.vbvFrames = atoi(v.c_str());
        else if (k == "--seconds") a.seconds = atoi(v.c_str());
        else if (k == "--source-fps") a.sourceFps = atoi(v.c_str());
        else if (k == "--displays") a.syntheticDisplays = atoi(v.c_str());
        else if (k == "--capture-min-ms") a.captureMinMs = atof(v.c_str());
        else if (k == "--gpu-priority") a.gpuPriority = v;
        else if (k == "--quality-vs-speed") a.qualityVsSpeed = atoi(v.c_str());
        else if (k == "--encoder-wait-ms") a.encoderWaitMs = atoi(v.c_str());
        else if (k == "--still-refines") a.stillRefines = atoi(v.c_str());
        else if (k == "--refine-done-bytes") a.refineDoneBytes = atoi(v.c_str());
        else if (k == "--h264-profile") a.h264Profile = v;
        else if (k == "--key-budget") a.keyBudgetFrames = atoi(v.c_str());
        else if (k == "--max-qp") a.maxQp = atoi(v.c_str());
        else if (k == "--ladder") a.ladder = v;
        else if (k == "--codec") a.codec = v;
        else if (k == "--ffmpeg-encoders") a.ffmpegEncoders = v;
        else if (k == "--ffmpeg-opts") a.ffmpegOpts = v;
        else if (k == "--synthetic-gpu") a.syntheticGpu = v;
        else if (k == "--bpp-target") a.bppTarget = atof(v.c_str());
        else if (k == "--dump-y") {
            a.dumpYEvery = atoi(v.c_str());
            if (a.dumpYEvery < 1 || !val(a.dumpYDir)) return false;
        }
        else if (k == "--size") {
            if (sscanf_s(v.c_str(), "%dx%d", &a.width, &a.height) != 2) return false;
        } else return false;
    }
    return (a.source == "desktop" || a.source == "synthetic") && a.fps > 0 && a.fps <= 240 && a.sourceFps >= 0 && a.sourceFps <= 1000 &&
           a.syntheticDisplays >= 1 && a.syntheticDisplays <= (int)QR_MAX_DISPLAYS && a.qualityVsSpeed >= -1 &&
           a.qualityVsSpeed <= 100 && a.encoderWaitMs >= 0 && a.stillRefines >= -1 && a.refineDoneBytes >= -1 && a.keyBudgetFrames >= 0 && a.keyBudgetFrames <= 30 && a.maxQp >= 0 && a.maxQp <= 51 &&
           (a.h264Profile == "high" || a.h264Profile == "main" || a.h264Profile == "baseline") &&
           (a.ladder == "full" || a.ladder == "fps" || a.ladder == "off") && a.bppTarget > 0 && a.bppTarget < 1 &&
           (a.codec == "h264" || a.codec == "hevc") &&
           (a.syntheticGpu.empty() || a.syntheticGpu == "nvidia" || a.syntheticGpu == "amd" || a.syntheticGpu == "intel") &&
           (a.ffmpegEncoders == "off" || a.ffmpegEncoders == "nvidia" || a.ffmpegEncoders == "all") &&
           (a.gpuPriority == "normal" || a.gpuPriority == "high" || a.gpuPriority == "realtime");
}

// CPU use of this process since the last call: total = share of the whole machine (what Task
// Manager shows), core = share of one core.
struct CpuMeter {
    uint64_t lastWall = 0, lastCpu = 0;
    void sample(double &total, double &core) {
        FILETIME c, e, k, u;
        GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u);
        auto ft = [](FILETIME f) { return ((uint64_t)f.dwHighDateTime << 32 | f.dwLowDateTime) / 10; };
        uint64_t cpu = ft(k) + ft(u), wall = NowUs();
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        if (lastWall && wall > lastWall) {
            core = 100.0 * (double)(cpu - lastCpu) / (double)(wall - lastWall);
            total = core / std::max<DWORD>(1, si.dwNumberOfProcessors);
        } else {
            total = core = 0;
        }
        lastWall = wall;
        lastCpu = cpu;
    }
};

// Files on the clipboard as File Explorer's Copy leaves them (CF_HDROP). paths: UTF-8, ';' between.
bool CopyFilesToClipboard(const std::string &paths) {
    std::wstring list;
    size_t start = 0;
    while (start < paths.size()) {
        size_t end = paths.find(';', start);
        if (end == std::string::npos) end = paths.size();
        std::string one = paths.substr(start, end - start);
        start = end + 1;
        if (one.empty()) continue;
        int n = MultiByteToWideChar(CP_UTF8, 0, one.data(), (int)one.size(), nullptr, 0);
        std::wstring w((size_t)n, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, one.data(), (int)one.size(), w.data(), n);
        list += w;
        list += L'\0';
    }
    if (list.empty()) return false;
    list += L'\0';
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, sizeof(DROPFILES) + list.size() * sizeof(wchar_t));
    if (!g) return false;
    auto *df = (DROPFILES *)GlobalLock(g);
    df->pFiles = sizeof(DROPFILES);
    df->fWide = TRUE;
    memcpy(df + 1, list.data(), list.size() * sizeof(wchar_t));
    GlobalUnlock(g);
    if (!OpenClipboard(nullptr)) {
        GlobalFree(g);
        return false;
    }
    EmptyClipboard();
    const bool ok = SetClipboardData(CF_HDROP, g) != nullptr;
    if (!ok) GlobalFree(g);
    CloseClipboard();
    return ok;
}

std::wstring DownloadsFolder() {
    PWSTR p = nullptr;
    std::wstring out;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Downloads, 0, nullptr, &p))) out = p;
    CoTaskMemFree(p);
    return out;
}

// Equal without telling, through timing, how much of a guess was right.
bool SameSecret(const std::vector<uint8_t> &want, const qr_bytes &got) {
    if (want.empty() || got.n != want.size()) return false;
    uint8_t diff = 0;
    for (size_t i = 0; i < want.size(); i++) diff |= (uint8_t)(want[i] ^ got.p[i]);
    return diff == 0;
}

struct Host : SessionHandler {
    Args a;
    std::vector<DisplayInfo> displays; // under mu: the watcher replaces it
    int syntheticCount = 1;            // under mu: the synthetic source's displays
    std::map<std::wstring, uint64_t> idByName; // a display's id, kept while the host runs
    uint64_t nextDisplayId = 1;
    std::vector<uint8_t> secret; // the control secret; empty = nobody gets control
    GrantVerifier grants;        // with the platform's keys, only its tokens get in (the secret is not used)
    std::atomic<uint64_t> deviceId{0}; // the platform's id for this PC: its tokens must name it
    std::wstring downloads;      // where files from a viewer are saved (run by hand)
    bool system = false;         // the service's host: files go as the session's user
    HostCert cert;               // for the session listeners
    TransportSettings ts;
    std::mutex mu;
    // A listener for one platform session, registered with the relay (op=listen). One viewer,
    // and only with a viewer token for this session; it goes when that session ends, or when
    // nobody came within kListenerWait (the relay forgets an idle registration after 60 s).
    //
    // The viewer it let in may come back with the same token, expired or not (its hash is kept):
    // after a lost connection, for kRejoinWait while the listener waits, and after the host
    // restarted (a new console user), when the service makes the listener again on the same
    // local port (op=listen port= grant= rejoin=1), which the relay still has registered.
    struct Listener {
        std::array<uint8_t, 16> session{};
        std::unique_ptr<Server> server;
        uint64_t perms = ~0ull;                        // from the host token: never more than this
        uint64_t approval = QR_APPROVAL_UNATTENDED;    // from the host token: ASK wins over the viewer's
        std::chrono::steady_clock::time_point started;
        bool connected = false, ending = false;
        std::string endReason; // kEndReasons; the first one set wins (reap picks one if none was)
        uint16_t port = 0;     // its local port, registered with the relay
        bool hasAdmitted = false;
        std::array<uint8_t, 32> admitted{}; // SHA-256 of the viewer token let in (granted)
        bool rejoin = false;                // made again after the host restarted
        bool ownUser = false;               // its viewer is the PC's own user: the PC locks when it ends
        // Its viewer's privacy hold, a copy of the session's: kept while the viewer is away (a lost
        // connection may come back), until privacy goes off or the listener ends. Released outside mu.
        std::shared_ptr<void> heldPrivacy;
        std::chrono::steady_clock::time_point lostAt{}; // its viewer's connection was lost (not closed by it)
        // A direct path (PATHS): where the relay is and the host's token, for PROBE (expired is
        // fine); the listener on a fresh port while one is offered, and what it lets in.
        Endpoint relay;
        std::vector<uint8_t> relayToken;
        std::unique_ptr<Server> direct;
        uint16_t directPort = 0;
        uint64_t directAttempt = 0;
        Endpoint directSeen;                         // where the relay sees directPort
        std::vector<Endpoint> directLan;             // this PC's addresses on it, when on one site
        std::vector<std::string> directAllowed;      // the viewer's addresses the firewall lets in
        std::chrono::steady_clock::time_point directSince{};
        bool directUsed = false;                     // a viewer was let in through it
        bool preparing = false;                      // its thread is making one (under mu)
        std::thread prep;                            // joined by reap or at exit, never under mu
    };
    static constexpr auto kListenerWait = std::chrono::seconds(45);
    static constexpr auto kRejoinWait = std::chrono::seconds(90);
    static constexpr auto kDirectWait = std::chrono::seconds(20);
    // Direct listeners taken from their session (unused, replaced, its connection gone): stopped
    // by reap once no connection of theirs is left. Under mu.
    std::vector<std::unique_ptr<Server>> retiredDirect;
    std::mutex fwMu;             // one firewall update at a time (prep threads and the reaper); never inside mu
    std::string directRuleError; // the last one logged, so a PC without the firewall says it once (fwMu)
    bool directRuleTouched = false; // this host changed the direct rule: remove it at the end (fwMu)
    std::vector<std::shared_ptr<Listener>> listeners; // under mu
    EndedSessions ended;                              // under mu: op=sessions' ended list
    struct Entry {
        Session *s;
        std::map<uint64_t, std::shared_ptr<VideoSender>> senders; // by display id
        std::map<uint64_t, std::shared_ptr<FrameLine>> lines;      // by display id: frame numbers every sender carries on
        uint64_t perms = 0;                  // QR_PERM_x granted at HELLO
        std::shared_ptr<InputInjector> input; // when perms has CONTROL
        bool showCursor = true;              // the viewer's choice (CURSOR_MODE)
        std::shared_ptr<ClipboardSync> clip;  // when perms has CLIPBOARD
        std::shared_ptr<FileSender> filesOut; // when perms has FILES
        std::shared_ptr<FileReceiver> filesIn;
        std::shared_ptr<void> user;           // the files' identity, as the service (a token)
        std::shared_ptr<AudioSender> audio;   // when perms has AUDIO
        std::shared_ptr<void> privacy;        // a hold on privacy mode while this viewer has it on
        bool refused = false;                 // HELLO refused: nothing more is answered
        std::chrono::steady_clock::time_point closeAt{}; // when main closes a refused session
        uint64_t closeCode = 0;
        std::string tech, org;                // the technician and their MSP, from the platform's token
        std::shared_ptr<void> ask;            // Ask first: the prompt on the PC (dropped in reap, before Release)
        std::shared_ptr<Listener> via;        // the session listener it came through, if any
        bool hasGrant = false;
        std::array<uint8_t, 32> grantSha{};   // SHA-256 of its HELLO's token (the listener keeps it when granted)
        bool lost = false;                    // closed by the transport (timeout, unreachable), not by either end
        bool direct = false;                  // came through its listener's direct server, not the relay
        // Its sibling (the same viewer's other connection) carries the session: the viewer last
        // subscribed there. Its clipboard sends nothing meanwhile.
        std::shared_ptr<std::atomic<bool>> standby = std::make_shared<std::atomic<bool>>(false);
    };
    // The same viewer's other connection of one session (a direct path beside the relayed one).
    static bool siblings(const Entry &x, const Entry &y) {
        return x.s != y.s && x.via && x.via == y.via && x.hasGrant && y.hasGrant && x.grantSha == y.grantSha;
    }
    std::vector<Entry> sessions; // each held (Retain) until main drops it
    std::atomic<int> connections{0}, closedCount{0};
    std::unique_ptr<SessionNotice> sessionNotice; // the PC's "connected" notice (desktop source)
    std::atomic<bool> endAtPc{false};             // its End was clicked, or Ctrl+Alt+Delete under privacy mode
    // The PC's own user's session is over: the PC locks (lockTick), privacy mode staying on (the
    // session's holds) until it has. Under mu.
    struct PendingLock {
        bool on = false;
        std::chrono::steady_clock::time_point since{}, lastTry{};
        int tries = 0;
        bool disconnected = false;
        std::vector<std::shared_ptr<void>> holds;
    };
    PendingLock lockAfter;
    bool locksAfter() const { return a.source == "desktop" && !a.noLockAfter; }

    // Main thread: the person at the PC ended the sessions (endAtPc), the way the platform's end
    // does: each viewer is told why, then closed, and one whose connection was lost isn't let back.
    void endSessionsAtPc() {
        if (!endAtPc.exchange(false)) return;
        std::lock_guard lock(mu);
        const std::string why = "the person at the PC ended the session";
        qr_msg x{};
        x.type = QR_MSG_ERROR;
        x.u.error.code = QR_ERR_ENDED;
        x.u.error.message = {(const uint8_t *)why.data(), why.size()};
        for (auto &e : sessions)
            if (e.perms && e.closeAt == std::chrono::steady_clock::time_point{}) {
                e.s->SendControl(x);
                e.refused = true;
                e.closeCode = QR_ERR_ENDED;
                e.closeAt = std::chrono::steady_clock::now() + std::chrono::seconds(2);
                if (e.via) {
                    e.via->ending = true;
                    if (e.via->endReason.empty()) e.via->endReason = "ended_at_pc";
                }
            }
        for (auto &l : listeners) // a viewer away after a lost connection, which may come back
            if (l->hasAdmitted && !l->ending) {
                l->ending = true;
                if (l->endReason.empty()) l->endReason = "ended_at_pc";
            }
        std::printf("the person at the PC ended the session\n");
        std::fflush(stdout);
    }

    // Main thread: locking the PC after its own user's session (lockAfter). LockWorkStation every
    // second; if Windows hasn't locked it after 10 tries, the session is disconnected instead (the
    // sign-in screen). The held privacy goes once the PC is locked, or after a minute regardless
    // (a PC that can't be locked mustn't stay black with its keyboard blocked).
    void lockTick() {
        {
            std::lock_guard lock(mu);
            if (!lockAfter.on) return;
        }
        const auto now = std::chrono::steady_clock::now();
        const bool locked = PcLocked();
        bool tryLock = false, tryDisconnect = false, gaveUp = false;
        int tries = 0;
        double took = 0;
        std::vector<std::shared_ptr<void>> release;
        {
            std::lock_guard lock(mu);
            if (!lockAfter.on) return;
            took = std::chrono::duration<double>(now - lockAfter.since).count();
            if (!locked && now - lockAfter.since > std::chrono::seconds(60)) gaveUp = true;
            else if (!locked && now - lockAfter.lastTry >= std::chrono::seconds(1)) {
                lockAfter.lastTry = now;
                if (lockAfter.tries < 10) tryLock = true;
                else if (!lockAfter.disconnected) tryDisconnect = lockAfter.disconnected = true;
                tries = ++lockAfter.tries;
            }
            if (locked || gaveUp) {
                release.swap(lockAfter.holds);
                lockAfter = PendingLock{};
            }
        }
        std::string why;
        if (tryLock && !LockPc(why) && tries == 1) std::printf("lock after the session: %s\n", why.c_str());
        if (tryDisconnect) {
            if (DisconnectPcSession(why)) std::printf("lock after the session: Windows didn't lock the PC; its session is disconnected\n");
            else std::printf("lock after the session: Windows didn't lock the PC, and %s\n", why.c_str());
        }
        if (locked) std::printf("lock after the session: the PC is locked (%.1f s)\n", took);
        if (gaveUp) std::printf("lock after the session: the PC didn't lock within a minute; privacy mode goes\n");
        std::fflush(stdout);
        release.clear(); // privacy mode off, if this was its last hold (outside mu: joins its thread)
    }

    // Main thread: the notice shows who is connected now (granted, not being closed).
    void updateNotice() {
        if (!sessionNotice) return;
        std::vector<NoticeEntry> now;
        {
            std::lock_guard lock(mu);
            for (size_t i = 0; i < sessions.size(); i++) {
                const Entry &e = sessions[i];
                if (!e.perms || e.refused) continue;
                bool shown = false; // one viewer on two connections is one line
                for (size_t j = 0; j < i; j++)
                    if (sessions[j].perms && !sessions[j].refused && siblings(sessions[j], e)) shown = true;
                if (!shown) now.push_back({e.tech, (e.perms & QR_PERM_CONTROL) != 0, e.org, (e.perms & QR_PERM_OWN_USER) != 0});
            }
        }
        sessionNotice->Update(now, PrivacyOn());
    }

    // Each display gets the id it had before (by Windows' name for it), a new one if it is new.
    void nameDisplays(std::vector<DisplayInfo> &list) {
        for (size_t i = 0; i < list.size(); i++) {
            const std::wstring key = list[i].display.name.empty() ? L"#" + std::to_wstring(i) : list[i].display.name;
            auto it = idByName.find(key);
            if (it == idByName.end()) it = idByName.emplace(key, nextDisplayId++).first;
            list[i].id = it->second;
        }
    }

    // The display list of WELCOME and DISPLAYS. Under mu.
    uint32_t fillDisplays(qr_display *out) {
        uint32_t n = 0;
        if (a.source == "synthetic") {
            for (int i = 0; i < syntheticCount && n < QR_MAX_DISPLAYS; i++) {
                qr_display &d = out[n++];
                d = qr_display{};
                d.id = (uint64_t)i + 1;
                d.x = (int64_t)i * a.width;
                d.width = (uint64_t)a.width;
                d.height = (uint64_t)a.height;
                d.dpi = 96;
                d.primary = i == 0 ? 1 : 0;
            }
            return n;
        }
        for (const auto &di : displays) {
            if (n >= QR_MAX_DISPLAYS) break;
            qr_display &d = out[n++];
            d = qr_display{};
            d.id = di.id;
            d.x = di.display.bounds.left;
            d.y = di.display.bounds.top;
            d.width = (uint64_t)(di.display.bounds.right - di.display.bounds.left);
            d.height = (uint64_t)(di.display.bounds.bottom - di.display.bounds.top);
            d.dpi = di.display.dpi;
            d.primary = di.display.primary ? 1 : 0;
        }
        return n;
    }

    VideoSender::OpenSource openFor(const DisplayInfo &di) {
        tv::Display d = di.display;
        return [d](std::string &err, int scalePct) { return OpenDesktopSource(d, err, scalePct); };
    }

    // Main thread, every 2 s: list the displays again; when anything changed, stop the senders
    // of displays that are gone, capture resized or moved ones again, move the input's map and
    // tell every viewer (DISPLAYS).
    void watchDisplays(double elapsedSec) {
        std::vector<DisplayInfo> now;
        bool synthetic = a.source == "synthetic";
        int count = 0;
        if (synthetic) {
            std::lock_guard lock(mu);
            if (!a.displaysChangeAt || elapsedSec < a.displaysChangeAt || syntheticCount == a.displaysChangeTo) return;
            count = a.displaysChangeTo;
        } else {
            std::string err;
            if (!ListDisplays(now, err)) return; // a moment between modes: try again in 2 s
            nameDisplays(now);
        }
        auto same = [](const DisplayInfo &x, const DisplayInfo &y) {
            return x.id == y.id && EqualRect(&x.display.bounds, &y.display.bounds) && x.display.primary == y.display.primary &&
                   x.display.dpi == y.display.dpi;
        };
        std::lock_guard lock(mu);
        if (!synthetic) {
            bool changed = now.size() != displays.size();
            for (size_t i = 0; !changed && i < now.size(); i++) changed = !same(now[i], displays[i]);
            if (!changed) return;
        }
        std::vector<DisplayInfo> before = displays;
        if (synthetic) syntheticCount = count;
        else displays = now;
        if (!synthetic && a.encoderWarmup) WarmEncoders(now, a.fps, a.vbvFrames, a.ladder == "full", a.codec == "hevc"); // a new display or size
        qr_msg m;
        memset(&m, 0, sizeof m);
        m.type = QR_MSG_DISPLAYS;
        m.u.displays.display_count = fillDisplays(m.u.displays.displays);
        std::string list;
        for (uint32_t i = 0; i < m.u.displays.display_count; i++) {
            const qr_display &d = m.u.displays.displays[i];
            char buf[96];
            std::snprintf(buf, sizeof buf, "%s%llu %llux%llu at %lld,%lld%s", i ? ", " : "", (unsigned long long)d.id,
                          (unsigned long long)d.width, (unsigned long long)d.height, (long long)d.x, (long long)d.y,
                          d.primary ? " (main)" : "");
            list += buf;
        }
        std::printf("displays changed: %s\n", list.empty() ? "none" : list.c_str());
        std::fflush(stdout);
        std::map<uint64_t, RECT> rects;
        for (const auto &di : displays) rects[di.id] = di.display.bounds;
        for (auto &e : sessions) {
            if (!e.perms) continue; // no WELCOME yet: it will carry the new list
            for (auto it = e.senders.begin(); it != e.senders.end();) {
                bool gone = false;
                if (synthetic) {
                    gone = it->first > (uint64_t)syntheticCount;
                } else {
                    const DisplayInfo *now_ = nullptr, *was = nullptr;
                    for (const auto &d : displays)
                        if (d.id == it->first) now_ = &d;
                    for (const auto &d : before)
                        if (d.id == it->first) was = &d;
                    gone = !now_;
                    if (now_ && (!was || !same(*now_, *was))) it->second->Reopen(openFor(*now_));
                }
                if (gone) { // stopped by reap(), never under the lock
                    retire(it->second);
                    it = e.senders.erase(it);
                } else {
                    ++it;
                }
            }
            if (e.input && !synthetic) e.input->SetDisplays(rects);
            e.s->SendControl(m);
        }
    }

    std::shared_ptr<VideoSender> senderFor(Session &s, uint64_t displayId) {
        std::lock_guard lock(mu);
        for (auto &e : sessions)
            if (e.s == &s) {
                auto it = e.senders.find(displayId);
                return it == e.senders.end() ? nullptr : it->second;
            }
        return nullptr;
    }

    // The session's input, if it was granted this permission.
    std::shared_ptr<InputInjector> inputFor(Session &s, uint64_t perm) {
        std::lock_guard lock(mu);
        for (auto &e : sessions)
            if (e.s == &s && (e.perms & perm)) return e.input;
        return nullptr;
    }

    // The session's clipboard and files, if it was granted them.
    std::shared_ptr<ClipboardSync> clipFor(Session &s) {
        std::lock_guard lock(mu);
        for (auto &e : sessions)
            if (e.s == &s && (e.perms & QR_PERM_CLIPBOARD)) return e.clip;
        return nullptr;
    }
    bool filesFor(Session &s, std::shared_ptr<FileSender> &out, std::shared_ptr<FileReceiver> &in) {
        std::lock_guard lock(mu);
        for (auto &e : sessions)
            if (e.s == &s && (e.perms & QR_PERM_FILES)) {
                out = e.filesOut;
                in = e.filesIn;
                return out && in;
            }
        return false;
    }

    // Says why in an ERROR and has main close the session 2 s later: closing now would throw away
    // the ERROR still on its way (a QUIC close aborts every stream). The viewer ends on the ERROR.
    void refuse(Session &s, uint64_t code, const std::string &why, const std::string &viewer) {
        qr_msg e{};
        e.type = QR_MSG_ERROR;
        e.u.error.code = code;
        e.u.error.message = {(const uint8_t *)why.data(), std::min<size_t>(why.size(), QR_MAX_STRING)};
        s.SendControl(e);
        std::printf("HELLO from %s refused: %s\n", viewer.c_str(), why.c_str());
        std::fflush(stdout);
        std::lock_guard lock(mu);
        for (auto &en : sessions)
            if (en.s == &s) {
                en.refused = true;
                en.closeCode = code;
                en.closeAt = std::chrono::steady_clock::now() + std::chrono::seconds(2);
                // A platform session has one viewer: refusing it ends the session. Once one was
                // let in, whoever else is refused changes nothing (the session is its viewer's).
                if (en.via && !en.via->hasAdmitted && en.via->endReason.empty())
                    en.via->endReason = code == QR_ERR_DENIED ? "denied" : "refused";
            }
    }

    // Accepts a HELLO: the session gets its permissions and what goes with them, then WELCOME.
    // From a callback, or from the Ask-first prompt's thread (the session is alive: reap joins
    // that thread before releasing it). Nothing if the session is gone or was refused meanwhile.
    // Privacy mode on or off for a session (its PRIVACY, or PRIVACY_START when it is let in).
    void privacy(Session &s, bool on) {
        auto state = [&](uint64_t st, const std::string &why) {
            qr_msg x{};
            x.type = QR_MSG_PRIVACY_STATE;
            x.u.privacy_state.state = st;
            x.u.privacy_state.message = {(const uint8_t *)why.data(), why.size()};
            s.SendControl(x);
        };
        uint64_t perms = 0;
        std::string who;
        std::shared_ptr<void> hold, siblingHold, viaHold;
        {
            std::lock_guard lock(mu);
            for (auto &e : sessions)
                if (e.s == &s) {
                    perms = e.perms;
                    who = e.tech;
                    if (!on) hold.swap(e.privacy);
                    else hold = e.privacy;
                    // Off is off for the viewer: the hold its other connection took goes too, and
                    // the one its listener keeps.
                    if (!on) {
                        for (auto &o : sessions)
                            if (siblings(o, e) && o.privacy) siblingHold.swap(o.privacy);
                        if (e.via) viaHold.swap(e.via->heldPrivacy);
                    }
                }
        }
        if (!on) {
            siblingHold.reset();
            viaHold.reset();
            hold.reset(); // the last hold ends it (joins the privacy thread: never under mu)
            state(QR_PRIVACY_OFF, PrivacyOn() ? "another technician still has privacy mode on" : "");
            return;
        }
        if (!(perms & QR_PERM_PRIVACY)) {
            state(QR_PRIVACY_REFUSED, "this session may not use privacy mode");
            return;
        }
        if (hold) { // on already
            state(QR_PRIVACY_ON, "");
            return;
        }
        std::string why;
        hold = HoldPrivacy(why, (perms & QR_PERM_OWN_USER) != 0, who);
        if (!hold) {
            state(QR_PRIVACY_FAILED, why);
            return;
        }
        bool kept = false;
        std::shared_ptr<void> replaced; // a hold the listener kept for this viewer before (outside mu)
        {
            std::lock_guard lock(mu);
            for (auto &e : sessions)
                if (e.s == &s && !s.closed()) {
                    e.privacy = hold;
                    if (e.via) {
                        replaced.swap(e.via->heldPrivacy);
                        e.via->heldPrivacy = hold; // kept if the connection is lost (reap)
                    }
                    kept = true;
                }
        }
        if (kept) state(QR_PRIVACY_ON, "");
        replaced.reset();
        hold.reset(); // gone meanwhile: this releases it again
    }

    // first: the token's first viewer here (not one back after a lost connection or a host
    // restart, which keeps its own choice, nor a second path), for PRIVACY_START.
    void grant(Session &s, uint64_t perms, const std::string &tech, const std::string &org, const std::string &viewer,
               std::shared_ptr<void> user, const std::wstring &folder, bool first) {
        qr_msg r;
        memset(&r, 0, sizeof r);
        std::printf("HELLO from %s%s%s: %s (permissions 0x%llx)\n", viewer.c_str(),
                    tech.empty() ? "" : (perms & QR_PERM_OWN_USER) ? ", the PC's own user " : ", technician ", tech.c_str(),
                    (perms & QR_PERM_CONTROL) ? "view and control" : "view only", (unsigned long long)perms);
        std::fflush(stdout);
        bool found = false;
        {
            std::lock_guard lock(mu);
            for (auto &e : sessions) {
                if (e.s != &s || e.perms || e.refused) continue;
                found = true;
                e.perms = perms;
                e.tech = tech;
                e.org = org;
                if (e.via && e.hasGrant) { // this token may come back after a lost connection
                    e.via->hasAdmitted = true;
                    e.via->admitted = e.grantSha;
                    e.via->lostAt = {};
                    e.via->rejoin = false; // let in (and asked, if Ask first) by this host
                }
                if (e.direct && e.via) e.via->directUsed = true;
                if (e.via && (perms & QR_PERM_OWN_USER)) e.via->ownUser = true;
                Session *sp = &s;
                if (perms & QR_PERM_CONTROL) {
                    std::map<uint64_t, RECT> rects;
                    for (const auto &di : displays) rects[di.id] = di.display.bounds;
                    e.input = std::make_shared<InputInjector>(rects, [sp](const qr_msg &msg) { sp->SendControl(msg); }, a.logInput);
                }
                if (perms & QR_PERM_CLIPBOARD) {
                    e.clip = std::make_shared<ClipboardSync>(
                        [sp, standby = e.standby](uint64_t id, uint64_t format, const std::vector<uint8_t> &data) {
                            if (standby->load()) return; // its sibling sends it
                            qr_bulk b{QR_BULK_CLIPBOARD, id, format, 0};
                            sp->SendBulk(b, data.data(), data.size());
                        },
                        nullptr, "the technician's PC", a.logInput);
                }
                if (perms & QR_PERM_FILES) {
                    // What the PC sends is the technician's to read: say it in the viewer too.
                    const bool log = a.logInput;
                    HANDLE as = (HANDLE)user.get();
                    e.filesOut = std::make_shared<FileSender>(s, false, [sp, log](const std::string &t) { notice(*sp, t); }, log, as);
                    e.filesIn = std::make_shared<FileReceiver>(s, nullptr, log, as);
                    e.filesIn->Open(folder, ~0ull);
                    e.user = user;
                    std::printf("files: saved to %ls%s\n", folder.c_str(), as ? " as the signed-in user" : "");
                }
                if (perms & QR_PERM_AUDIO) {
                    e.audio = std::make_shared<AudioSender>(s, a.audioTone, [sp](uint64_t state, const std::string &why) {
                        qr_msg st{};
                        st.type = QR_MSG_AUDIO_STATE;
                        st.u.audio_state.state = state;
                        st.u.audio_state.message = {(const uint8_t *)why.data(), why.size()};
                        sp->SendControl(st);
                    });
                }
            }
        }
        if (!found) return;
        r.type = QR_MSG_WELCOME;
        r.u.welcome.permissions = perms;
        r.u.welcome.features = QR_FEATURE_DISPLAYS | QR_FEATURE_AUDIO | QR_FEATURE_PRIVACY;
        {
            std::lock_guard lock(mu);
            r.u.welcome.display_count = fillDisplays(r.u.welcome.displays);
        }
        s.SendControl(r);
        if (first && (perms & QR_PERM_PRIVACY_START)) privacy(s, true);
    }

    // Before a HELLO the host accepted, a session gets nothing (not even the picture: with the
    // platform's keys, seeing the screen needs a token too). Pings are answered.
    bool accepted(Session &s) {
        std::lock_guard lock(mu);
        for (const auto &e : sessions)
            if (e.s == &s) return e.perms != 0;
        return false;
    }

    static void notice(Session &s, const std::string &text) {
        qr_msg n{};
        n.type = QR_MSG_NOTICE;
        n.u.notice.level = QR_NOTICE_INFO;
        n.u.notice.message = {(const uint8_t *)text.data(), std::min<size_t>(text.size(), QR_MAX_STRING)};
        s.SendControl(n);
    }

    void OnBulk(Session &s, const qr_bulk &h, const uint8_t *payload, size_t len) override {
        if (h.kind == QR_BULK_CLIPBOARD) {
            if (auto c = clipFor(s)) c->Apply(h.id, h.format, payload, len);
        } else if (h.kind == QR_BULK_FILE) {
            std::shared_ptr<FileSender> out;
            std::shared_ptr<FileReceiver> in;
            if (filesFor(s, out, in)) in->OnPiece(h.id, h.offset, payload, len);
        }
    }

    void OnConnected(Session &s) override {
        connections++;
        s.Retain(); // main releases it once the session is closed and its sender stopped
        std::lock_guard lock(mu);
        std::shared_ptr<Listener> via;
        bool direct = false;
        for (auto &l : listeners) {
            if (l->server.get() == s.owner) via = l;
            if (l->direct && l->direct.get() == s.owner) via = l, direct = true;
        }
        bool second = false;
        if (via) {
            for (const auto &e : sessions)
                if (e.via == via && !e.s->closed()) second = true;
            via->connected = true;
        }
        sessions.push_back({&s, {}});
        Entry &e = sessions.back();
        e.via = via;
        e.direct = direct;
        // One viewer per platform session. Once one was let in, its HELLO decides instead: the
        // same viewer back from a lost connection this host hasn't noticed yet replaces it.
        const bool refuse = (second && !via->hasAdmitted) || (via && via->ending);
        if (refuse) {
            e.refused = true;
            e.closeCode = QR_ERR_GRANT;
            e.closeAt = std::chrono::steady_clock::now();
        }
        if (via)
            std::printf("viewer connected %s for session %s%s\n", direct ? "directly" : "through the relay", HexOf(via->session.data(), 16).c_str(),
                        refuse && second ? ": refused, the session has its viewer"
                        : second         ? ": the session has a viewer, its HELLO decides"
                                         : "");
        else
            std::printf("viewer connected\n");
        std::fflush(stdout);
    }

    // The platform's settings (qr_platform.h), from the service's file or its configure: the
    // keys first, which can still fail; then nothing else can.
    bool applyConfig(const CtlMsg &m, std::string &err) {
        PlatformConfig c;
        if (!ParsePlatformConfig(m, c, err)) return false;
        if (c.hasKeys && !c.keys.empty() && !(c.hasDevice ? c.deviceId : deviceId.load()))
            return err = "grant_keys need a device_id", false;
        if (c.hasKeys && !grants.SetKeysHex(c.keys, err)) return err = "grant_keys: " + err, false;
        if (c.hasDevice) deviceId = c.deviceId;
        if (c.hasBrand) {
            // The same brand again (configure comes before every session) redraws nothing.
            const auto now = CurrentBrand();
            if (now->name != c.brand.name || now->hasColor != c.brand.hasColor || (c.brand.hasColor && now->color != c.brand.color) ||
                now->logoPath != c.brand.logoPath)
                SetBrand(c.brand);
        }
        std::printf("platform settings:%s%s%s\n", c.hasKeys ? (" " + std::to_string(c.keys.size()) + " key(s)").c_str() : "",
                    c.hasDevice ? (" device " + std::to_string(c.deviceId)).c_str() : "",
                    c.hasBrand ? (" brand \"" + Utf8Of(c.brand.name) + "\"" + (c.brand.logoPath.empty() ? "" : " with a logo")).c_str() : "");
        std::fflush(stdout);
        return true;
    }

    // The control protocol (qr_ctl.h): from the service (checked already), or a test's pipe.
    CtlMsg control(const CtlMsg &req) {
        auto get = [&](const char *k) {
            auto it = req.find(k);
            return it == req.end() ? std::string() : it->second;
        };
        const std::string op = get("op");
        if (op == "status") {
            std::lock_guard lock(mu);
            return {{"ok", "1"},
                    {"sessions", std::to_string(sessions.size())},
                    {"listeners", std::to_string(listeners.size())},
                    {"managed", grants.HasKeys() ? "1" : "0"},
                    {"device_id", std::to_string(deviceId.load())},
                    {"brand_name", Utf8Of(CurrentBrand()->name)}};
        }
        if (op == "configure") {
            std::string err;
            if (!applyConfig(req, err)) return CtlError(err);
            return {{"ok", "1"}};
        }
        if (op == "sessions") {
            // A listener is listed until reap closes it, then it is in ended: never in neither.
            // connected: the ones whose viewer the host let in (its HELLO was granted).
            // rejoin (for the service, which takes it out): "HEX:port:sha,…", what it needs to make
            // a listener again in a restarted host; sha is empty until a viewer was let in.
            // direct: the ones a direct connection carries now (the viewer subscribed on it).
            std::lock_guard lock(mu);
            std::string active, connected, rejoin, direct;
            size_t n = 0;
            for (const auto &l : listeners) {
                if (n++ == 100) break; // stays well inside kCtlMaxBytes
                const std::string hex = HexOf(l->session.data(), 16);
                if (!active.empty()) active += ',';
                active += hex;
                for (const auto &e : sessions)
                    if (e.via == l && e.perms && !e.refused) {
                        if (!connected.empty()) connected += ',';
                        connected += hex;
                        break;
                    }
                for (const auto &e : sessions)
                    if (e.via == l && e.direct && e.perms && !e.refused && !e.s->closed() && !e.standby->load() && !e.senders.empty()) {
                        if (!direct.empty()) direct += ',';
                        direct += hex;
                        break;
                    }
                if (l->port && !l->ending) {
                    if (!rejoin.empty()) rejoin += ',';
                    rejoin += hex + ":" + std::to_string(l->port) + ":" + (l->hasAdmitted ? HexOf(l->admitted.data(), 32) : "");
                }
            }
            return {{"ok", "1"},
                    {"host", "1"},
                    {"active", active},
                    {"connected", connected},
                    {"direct", direct},
                    {"rejoin", rejoin},
                    {"ended", ended.List(std::chrono::steady_clock::now())}};
        }
        if (op == "listen") {
            if (!grants.HasKeys()) return CtlError("this host has no platform key, so it takes no platform sessions");
            std::vector<uint8_t> sid, rtok;
            if (!BytesOfHex(get("session"), sid) || sid.size() != 16) return CtlError("session must be 32 hex digits");
            if (!BytesOfHex(get("relay_token"), rtok) || rtok.size() != QR_RELAY_TOKEN_LEN) return CtlError("relay_token must be the relay's token in hex");
            {
                std::lock_guard lock(mu);
                for (const auto &l : listeners)
                    if (!memcmp(l->session.data(), sid.data(), 16) && !l->ending) return CtlError("already listening for this session");
            }
            // rejoin=1 port=N [grant=SHA]: the service makes a session's listener again after the
            // host restarted, on the port the relay has registered. Its token has expired by
            // then, so the BIND is only a refresh and its refusal no reason to stop.
            const bool rejoin = get("rejoin") == "1";
            uint16_t port = 0;
            if (!get("port").empty()) {
                const uint64_t p = _strtoui64(get("port").c_str(), nullptr, 10);
                if (p == 0 || p > 65535) return CtlError("port must be 1-65535");
                port = (uint16_t)p;
            }
            if (rejoin && !port) return CtlError("rejoin needs the port");
            std::vector<uint8_t> admitted;
            if (!get("grant").empty() && (!BytesOfHex(get("grant"), admitted) || admitted.size() != 32))
                return CtlError("grant must be a SHA-256 in hex");
            std::string err;
            Endpoint ep;
            if (!ResolveEndpoint(get("relay"), ep, err)) return CtlError("relay: " + err);
            RelayBindResult r;
            if (!RelayBind(ep, rtok.data(), rtok.size(), port, r, err)) {
                if (!rejoin) return CtlError("relay: " + err);
                std::printf("session %s: relay %s: %s; its registration of port %u should still be there\n", get("session").c_str(),
                            ep.text.c_str(), err.c_str(), port);
                r = RelayBindResult{};
                r.local_port = port;
            } else {
                if (r.role != QR_RELAY_ROLE_HOST) return CtlError("the relay token isn't a host's");
                if (memcmp(r.session_id, sid.data(), 16)) return CtlError("the relay token is for another session");
            }
            auto l = std::make_shared<Listener>();
            memcpy(l->session.data(), sid.data(), 16);
            if (!get("permissions").empty()) l->perms = _strtoui64(get("permissions").c_str(), nullptr, 10);
            if (!get("approval").empty()) l->approval = _strtoui64(get("approval").c_str(), nullptr, 10);
            l->started = std::chrono::steady_clock::now();
            l->port = r.local_port;
            l->rejoin = rejoin;
            l->relay = ep;
            l->relayToken = rtok;
            if (admitted.size() == 32) {
                l->hasAdmitted = true;
                memcpy(l->admitted.data(), admitted.data(), 32);
            }
            l->server = std::make_unique<Server>();
            // Listed before the listener starts, so a viewer that is quick finds it in OnConnected.
            {
                std::lock_guard lock(mu);
                listeners.push_back(l);
            }
            if (!l->server->Start(cert, r.local_port, this, ts, err)) {
                std::lock_guard lock(mu);
                listeners.erase(std::remove(listeners.begin(), listeners.end(), l), listeners.end());
                return CtlError("listen: " + err);
            }
            std::printf("session %s: %s through the relay %s (local port %u%s)\n", get("session").c_str(),
                        rejoin ? "listening again" : "listening", ep.text.c_str(), r.local_port,
                        r.peer_bound ? ", the viewer is there already" : "");
            std::fflush(stdout);
            return {{"ok", "1"}, {"session", get("session")}, {"port", std::to_string(r.local_port)}};
        }
        if (op == "end") {
            std::vector<uint8_t> sid;
            if (!BytesOfHex(get("session"), sid) || sid.size() != 16) return CtlError("session must be 32 hex digits");
            std::lock_guard lock(mu);
            bool found = false;
            for (auto &l : listeners)
                if (!memcmp(l->session.data(), sid.data(), 16)) {
                    found = true;
                    l->ending = true;
                    if (l->endReason.empty()) l->endReason = "ended_by_platform";
                    // The viewer is told why, then closed 2 s later (as a refusal is): an
                    // immediate close would abort the ERROR still in flight.
                    const std::string why = "the session was ended from the platform";
                    qr_msg x{};
                    x.type = QR_MSG_ERROR;
                    x.u.error.code = QR_ERR_ENDED;
                    x.u.error.message = {(const uint8_t *)why.data(), why.size()};
                    for (auto &e : sessions)
                        if (e.via == l && e.closeAt == std::chrono::steady_clock::time_point{}) {
                            e.s->SendControl(x); // under mu, as the display updates are
                            e.refused = true;
                            e.closeCode = QR_ERR_ENDED;
                            e.closeAt = std::chrono::steady_clock::now() + std::chrono::seconds(2);
                        }
                }
            if (!found) return CtlError("no such session");
            std::printf("session %s: ended by the platform\n", get("session").c_str());
            std::fflush(stdout);
            return {{"ok", "1"}};
        }
        return CtlError("unknown op \"" + op + "\"");
    }

    // ---- Direct paths (PATHS): see the comment at the top and qr_direct.h ----

    static std::wstring OwnProgram() {
        wchar_t buf[MAX_PATH * 2];
        const DWORD n = GetModuleFileNameW(nullptr, buf, (DWORD)(sizeof buf / sizeof buf[0]));
        return n && n < sizeof buf / sizeof buf[0] ? std::wstring(buf, n) : std::wstring();
    }

    // The firewall lets in exactly the viewers of the direct listeners there are now, to their
    // ports. Never under mu (COM). A host that may not change the firewall (run by hand, not
    // elevated) says so once; a PC with the firewall off, or a rule of its own, needs none.
    void updateDirectRule() {
        if (a.noFirewall) return;
        std::lock_guard fw(fwMu);
        directRuleTouched = true;
        std::vector<std::string> addrs;
        std::vector<uint16_t> ports;
        {
            std::lock_guard lock(mu);
            for (const auto &l : listeners) {
                if (!l->direct || !l->directPort) continue;
                ports.push_back(l->directPort);
                for (const auto &x : l->directAllowed)
                    if (std::find(addrs.begin(), addrs.end(), x) == addrs.end()) addrs.push_back(x);
            }
        }
        std::string err, note;
        if (!SetDirectRule(OwnProgram(), addrs, ports, err, note)) {
            if (err != directRuleError) std::printf("firewall (direct): %s; a direct path may be blocked\n", err.c_str());
            directRuleError = err;
        } else {
            directRuleError.clear();
            if (!note.empty()) std::printf("firewall (direct): %s\n", note.c_str());
        }
        std::fflush(stdout);
    }

    // The answer to a PATHS: READY with where this host listens, or GIVE_UP.
    static void sendPaths(Session &s, uint64_t attempt, uint64_t flags, const std::vector<qr_path> &paths) {
        qr_msg r{};
        r.type = QR_MSG_PATHS;
        r.u.paths.attempt = attempt;
        r.u.paths.flags = flags;
        for (const auto &p : paths)
            if (r.u.paths.path_count < QR_MAX_PATHS) r.u.paths.paths[r.u.paths.path_count++] = p;
        s.SendControl(r);
    }

    // Under mu: the paths a READY offers for this listener's direct port.
    static std::vector<qr_path> offered(const Listener &l) {
        std::vector<qr_path> out;
        for (const auto &e : l.directLan) out.push_back(PathOf(e, QR_PATH_LAN));
        out.push_back(PathOf(l.directSeen, QR_PATH_PUBLIC));
        return out;
    }

    // A viewer's PATHS (from a callback): the work goes to the listener's own thread, since it
    // waits for the relay and the firewall.
    void onPaths(Session &s, const qr_paths &m) {
        std::shared_ptr<Listener> via;
        uint64_t perms = 0;
        bool direct = false;
        {
            std::lock_guard lock(mu);
            for (const auto &e : sessions)
                if (e.s == &s) via = e.via, perms = e.perms, direct = e.direct;
        }
        if (m.flags & QR_PATHS_GIVE_UP) { // the viewer stopped trying: its listener goes now
            std::lock_guard lock(mu);
            if (via && via->direct && via->directAttempt == m.attempt && !via->directUsed) {
                std::printf("session %s: the viewer gave up on the direct listener on port %u\n", HexOf(via->session.data(), 16).c_str(),
                            via->directPort);
                std::fflush(stdout);
                retiredDirect.push_back(std::move(via->direct));
                via->directPort = 0;
                via->directAllowed.clear();
            }
            return;
        }
        if (m.flags & QR_PATHS_READY) return; // a host's answer: not ours to take
        if (!via || direct || !(perms & QR_PERM_DIRECT) || a.noDirect) {
            sendPaths(s, m.attempt, QR_PATHS_GIVE_UP, {});
            return;
        }
        std::vector<Endpoint> to;
        for (uint32_t i = 0; i < m.path_count; i++) {
            Endpoint e;
            const uint64_t kind = m.paths[i].kind;
            if ((kind == QR_PATH_PUBLIC || kind == QR_PATH_LAN) && EndpointOfPath(m.paths[i], e)) to.push_back(e);
        }
        const bool lan = (m.flags & QR_PATHS_SAME_SITE) != 0;
        std::thread old;
        {
            std::lock_guard lock(mu);
            if (via->preparing || via->ending) return; // one at a time: the viewer asks again later
            if (lan && (!via->direct || via->directAttempt != m.attempt)) {
                sendPaths(s, m.attempt, QR_PATHS_GIVE_UP, {});
                return;
            }
            if (!lan && via->direct && via->directUsed) {
                // The viewer asks again only when it isn't on its direct path: the one it had is
                // dead to it (it moved back to the relay), so that connection goes now.
                for (auto &e : sessions)
                    if (e.s->owner == via->direct.get() && !e.s->closed() && !e.refused) {
                        e.refused = true;
                        e.closeCode = 0;
                        e.closeAt = std::chrono::steady_clock::now();
                    }
                retiredDirect.push_back(std::move(via->direct));
                via->directPort = 0;
                via->directAllowed.clear();
                std::printf("session %s: the viewer looks for a new direct path; the old one goes\n", HexOf(via->session.data(), 16).c_str());
                std::fflush(stdout);
            }
            via->preparing = true;
            old.swap(via->prep); // finished: preparing was false
        }
        if (old.joinable()) old.join();
        s.Retain(); // the thread answers on it; released when it is done
        std::thread t([this, via, sp = &s, attempt = m.attempt, to, lan] {
            prepareDirect(via, *sp, attempt, to, lan);
            sp->Release();
        });
        std::lock_guard lock(mu);
        via->prep = std::move(t);
    }

    // The listener's thread. First (the viewer's public address): a fresh port, where the relay
    // sees it, a punch towards the viewer, the firewall, a listener on it, READY. Then, only when
    // both ends were seen at one public address (SAME_SITE), the viewer's LAN addresses get in too.
    void prepareDirect(const std::shared_ptr<Listener> &via, Session &s, uint64_t attempt, const std::vector<Endpoint> &to, bool lan) {
        const std::string sid = HexOf(via->session.data(), 16);
        auto done = [&] {
            std::lock_guard lock(mu);
            via->preparing = false;
        };
        std::vector<std::string> theirs;
        for (const auto &e : to) theirs.push_back(AddressText(e));
        if (lan) {
            std::vector<qr_path> paths;
            {
                std::lock_guard lock(mu);
                for (const auto &x : theirs)
                    if (via->directAllowed.size() < 8 && std::find(via->directAllowed.begin(), via->directAllowed.end(), x) == via->directAllowed.end())
                        via->directAllowed.push_back(x);
                paths = offered(*via);
            }
            updateDirectRule();
            std::printf("session %s: the viewer's own network addresses may reach the direct listener too\n", sid.c_str());
            std::fflush(stdout);
            sendPaths(s, attempt, QR_PATHS_READY | QR_PATHS_SAME_SITE, paths);
            done();
            return;
        }
        std::string err;
        DirectPort dp;
        auto srv = std::make_unique<Server>();
        const bool ok = PrepareDirectPort(via->relay, via->relayToken.data(), via->relayToken.size(), to, dp, err) &&
                        srv->Start(cert, dp.localPort, this, ts, err);
        if (!ok) {
            std::printf("session %s: no direct path: %s\n", sid.c_str(), err.c_str());
            std::fflush(stdout);
            sendPaths(s, attempt, QR_PATHS_GIVE_UP, {});
            done();
            return;
        }
        bool sameSite = false;
        for (const auto &e : to) sameSite |= SameAddress(e, dp.seen);
        std::vector<qr_path> paths;
        {
            std::lock_guard lock(mu);
            if (via->ending) {
                retiredDirect.push_back(std::move(srv));
                via->preparing = false;
                return;
            }
            if (via->direct) retiredDirect.push_back(std::move(via->direct)); // an earlier try nobody used
            via->direct = std::move(srv);
            via->directPort = dp.localPort;
            via->directAttempt = attempt;
            via->directSeen = dp.seen;
            via->directLan = sameSite ? LocalAddresses(dp.localPort) : std::vector<Endpoint>{};
            via->directAllowed = theirs;
            via->directSince = std::chrono::steady_clock::now();
            via->directUsed = false;
            paths = offered(*via);
        }
        updateDirectRule();
        std::string list;
        for (const auto &p : paths) {
            Endpoint e;
            if (EndpointOfPath(p, e)) list += (list.empty() ? "" : ", ") + EndpointText(e);
        }
        std::printf("session %s: direct listener on port %u (%s)%s\n", sid.c_str(), dp.localPort, list.c_str(),
                    sameSite ? "; the viewer is on this PC's network" : "");
        std::fflush(stdout);
        sendPaths(s, attempt, QR_PATHS_READY | (sameSite ? QR_PATHS_SAME_SITE : 0), paths);
        done();
    }

    void OnControl(Session &s, const qr_msg &m) override {
        qr_msg r;
        memset(&r, 0, sizeof r);
        if (m.type != QR_MSG_HELLO && m.type != QR_MSG_PING && !accepted(s)) return;
        switch (m.type) {
        case QR_MSG_HELLO: {
            const std::string viewer((const char *)m.u.hello.viewer_name.p, m.u.hello.viewer_name.n);
            {
                std::lock_guard lock(mu);
                bool again = false;
                for (const auto &e : sessions)
                    if (e.s == &s) again = e.perms || e.refused || e.ask;
                if (again) break; // a second HELLO changes nothing
            }
            // With the platform's keys: its token for this PC, or no session. The token says what
            // the technician may do and whether the PC's user is asked first; the secret is not used.
            qr_token tok{};
            std::string tech, org;
            bool ask = false;
            bool first = true; // the token's first viewer here, not one back or a second path
            std::shared_ptr<Listener> helloVia; // the platform session's listener, if it came through one
            if (grants.HasKeys()) {
                std::string why;
                std::shared_ptr<Listener> via;
                bool direct = false;
                {
                    std::lock_guard lock(mu);
                    for (const auto &e : sessions)
                        if (e.s == &s) via = e.via, direct = e.direct;
                }
                helloVia = via;
                // A direct path's connection says so: the viewer's other one (through the relay) stays.
                const bool path = (m.u.hello.caps & QR_CAP_PATH) != 0;
                // The viewer this listener let in, back after a lost connection or a restarted
                // host: its own token, which may have expired since (everything else is checked).
                uint8_t sha[32] = {};
                const bool hashed = Sha256(m.u.hello.grant.p, m.u.hello.grant.n, sha);
                bool back = false, approvedHere = false;
                first = !path;
                if (via) {
                    std::lock_guard lock(mu);
                    back = hashed && via->hasAdmitted && !memcmp(sha, via->admitted.data(), 32);
                    approvedHere = back && !via->rejoin; // let in by this host, not one before a restart
                }
                if (!grants.Verify(m.u.hello.grant.p, m.u.hello.grant.n, QR_TOKEN_VIEWER, deviceId, UnixNow(), tok, why, !back)) {
                    refuse(s, QR_ERR_GRANT, why, viewer);
                    break;
                }
                if (!(tok.permissions & QR_PERM_VIEW)) {
                    refuse(s, QR_ERR_GRANT, "the token doesn't allow seeing the screen", viewer);
                    break;
                }
                if (via) {
                    if (memcmp(tok.session, via->session.data(), 16)) {
                        refuse(s, QR_ERR_GRANT, "the token is for another session", viewer);
                        break;
                    }
                    // One viewer per session: a connection still open through this listener is,
                    // for the viewer that is back, its own old one, which this host hasn't seen
                    // drop yet. It goes; anyone else is refused. A direct path keeps the viewer's
                    // connection that came the other way (relayed, or direct) as its sibling.
                    bool taken = false, joined = false;
                    {
                        std::lock_guard lock(mu);
                        for (auto &e : sessions) {
                            if (e.s == &s) {
                                e.hasGrant = hashed;
                                memcpy(e.grantSha.data(), sha, 32);
                            }
                            if (e.via != via || e.s == &s || e.s->closed() || e.refused) continue;
                            if (!back) {
                                taken = true;
                                continue;
                            }
                            if (path && e.direct != direct) {
                                std::printf("a direct path joins the session beside the viewer's %s connection\n",
                                            e.direct ? "direct" : "relayed");
                                joined = true;
                                continue;
                            }
                            e.refused = true; // answers nothing more; not "lost": the listener has its viewer
                            e.closeCode = 0;
                            e.closeAt = std::chrono::steady_clock::now();
                            std::printf("the viewer is back: its old connection goes\n");
                        }
                    }
                    if (taken) {
                        refuse(s, QR_ERR_GRANT, "the session has its viewer", viewer);
                        break;
                    }
                    if (back && !joined) std::printf("the viewer of session %s is back\n", HexOf(via->session.data(), 16).c_str());
                    if (back) first = false;
                    tok.permissions &= via->perms;
                    if (via->approval == QR_APPROVAL_ASK) tok.approval = QR_APPROVAL_ASK;
                }
                // Asked once per host: not again for a viewer back from a lost connection.
                if (approvedHere) tok.approval = QR_APPROVAL_UNATTENDED;
                if (tok.approval == QR_APPROVAL_ASK) {
                    if (!CanAsk(why)) {
                        refuse(s, QR_ERR_DENIED, why, viewer);
                        break;
                    }
                    ask = true;
                }
                tech.assign((const char *)tok.tech.p, tok.tech.n);
                org.assign((const char *)tok.org.p, tok.org.n);
            }
            const bool full = grants.HasKeys() || SameSecret(secret, m.u.hello.grant);
            uint64_t perms = QR_PERM_VIEW;
            // Files go as whoever is signed in now: as the service, that's the session's user
            // (none at the sign-in screen, so no files there), else this process's own.
            std::wstring folder = downloads;
            std::shared_ptr<void> user;
            if (system) {
                folder.clear();
                if (HANDLE t = SessionUserToken()) {
                    user.reset(t, CloseHandle);
                    folder = DownloadsFolderOf(t);
                }
            }
            // Input needs a real desktop: the synthetic source's picture isn't the PC's screen.
            if (a.source == "desktop" && full)
                perms |= QR_PERM_CONTROL | QR_PERM_KEYPASTE | QR_PERM_CLIPBOARD | (folder.empty() ? 0 : QR_PERM_FILES);
            else if (!a.filesTo.empty() && !folder.empty() && full)
                perms |= QR_PERM_FILES; // a benchmark: files beside the synthetic picture
            if (full && (a.source == "desktop" || a.audioTone)) perms |= QR_PERM_AUDIO;
            if (perms & QR_PERM_CONTROL) perms |= QR_PERM_PRIVACY; // whoever may drive the PC may blank it
            // A session through the relay may look for a direct path too (PATHS), if its tokens say so.
            if (helloVia && !a.noDirect && helloVia->relayToken.size() == QR_RELAY_TOKEN_LEN) perms |= QR_PERM_DIRECT;
            if (grants.HasKeys()) {
                perms &= tok.permissions; // never more than the platform allowed
                // The session's flags: who is connecting, and privacy mode from the start.
                perms |= tok.permissions & (QR_PERM_OWN_USER | ((perms & QR_PERM_PRIVACY) ? QR_PERM_PRIVACY_START : 0));
            }
            if (!ask) {
                grant(s, perms, tech, org, viewer, user, folder, first);
                break;
            }
            // Ask first: nothing for the viewer (not even the picture) until a click on Allow.
            std::printf("HELLO from %s, technician %s%s%s: asking the person at the PC (up to %d s)\n", viewer.c_str(),
                        tech.empty() ? "(no name)" : tech.c_str(), org.empty() ? "" : " from ", org.c_str(), a.askSeconds);
            std::fflush(stdout);
            notice(s, "Waiting for the person at the PC to allow the session");
            Session *sp = &s;
            // Both run on the prompt's thread, which reap joins before releasing the session.
            auto prompt = AskUser(
                tech, org, perms, a.askSeconds,
                [this, sp, perms, tech, org, viewer, user, folder, first](AskAnswer answer, const std::string &why) {
                    if (answer != AskAnswer::Allowed) {
                        refuse(*sp, QR_ERR_DENIED, why, viewer);
                        return;
                    }
                    std::printf("the person at the PC allowed the session\n");
                    grant(*sp, perms, tech, org, viewer, user, folder, first);
                },
                [sp](int left) {
                    if (left % 10 == 0)
                        notice(*sp, "Waiting for the person at the PC to allow the session (" + std::to_string(left) + " s left)");
                });
            std::lock_guard lock(mu);
            for (auto &e : sessions)
                if (e.s == &s) e.ask = prompt;
            break;
        }
        case QR_MSG_SUBSCRIBE: {
            const uint64_t id = m.u.subscribe.display_id, mode = m.u.subscribe.mode;
            if (mode == QR_SUBSCRIBE_REMOVE) {
                // Stopped by main, never here (a sender's thread can't be joined in a callback).
                std::lock_guard lock(mu);
                for (auto &e : sessions)
                    if (e.s == &s) {
                        auto it = e.senders.find(id);
                        if (it != e.senders.end()) {
                            retire(it->second);
                            e.senders.erase(it);
                        }
                    }
                break;
            }
            if (mode != QR_SUBSCRIBE_ONLY && mode != QR_SUBSCRIBE_ADD) break; // a mode from a newer viewer
            VideoSender::OpenSource open;
            // A display that isn't there (unplugged just before the viewer asked): the list
            // again instead of an error, which would end the session.
            auto noSuchDisplay = [&] {
                std::lock_guard lock(mu);
                r.type = QR_MSG_DISPLAYS;
                r.u.displays.display_count = fillDisplays(r.u.displays.displays);
                s.SendControl(r);
            };
            if (a.source == "synthetic") {
                int count;
                {
                    std::lock_guard lock(mu);
                    count = syntheticCount;
                }
                if (id < 1 || id > (uint64_t)count) {
                    noSuchDisplay();
                    break;
                }
                SyntheticOptions so;
                so.width = a.width;
                so.height = a.height;
                so.fps = a.sourceFps ? a.sourceFps : a.fps;
                so.stamp = a.stamp;
                so.blink = !a.steadyCaret;
                so.vendor = a.syntheticGpu == "nvidia" ? 0x10DE : a.syntheticGpu == "amd" ? 0x1002 : a.syntheticGpu == "intel" ? 0x8086 : 0;
                open = [so](std::string &err, int scalePct) {
                    SyntheticOptions o = so;
                    o.scalePct = scalePct;
                    return OpenSyntheticSource(o, err);
                };
            } else {
                {
                    std::lock_guard lock(mu);
                    for (const auto &d : displays)
                        if (d.id == id) open = openFor(d);
                }
                if (!open) {
                    noSuchDisplay();
                    break;
                }
            }
            SenderConfig cfg;
            cfg.fps = a.fps;
            cfg.bitrate = a.bitrate;
            cfg.adapt = !a.fixed;
            cfg.maxBitrate = std::max(a.maxBitrate, a.bitrate);
            cfg.vbvFrames = a.vbvFrames;
            cfg.logAdapt = a.logAdapt;
            cfg.gpuThreadPriority = a.gpuPriority == "normal" ? 0 : 7;
            cfg.stillRefines = a.stillRefines;
            cfg.refineDoneBytes = a.refineDoneBytes;
            cfg.boostLowRates = a.hwBoost;
            ParseLadderMode(a.ladder, cfg.ladder); // checked by parse
            cfg.bppTarget = a.bppTarget;
            cfg.dumpYEvery = a.dumpYEvery;
            cfg.dumpYDir = a.dumpYDir;
            cfg.hevc = a.codec == "hevc" && (m.u.subscribe.codecs & (1ull << QR_CODEC_HEVC));
            std::shared_ptr<FrameLine> line;
            {
                std::lock_guard lock(mu);
                for (auto &e : sessions)
                    if (e.s == &s) {
                        cfg.showCursor = e.showCursor;
                        auto &l = e.lines[id];
                        if (!l) l = std::make_shared<FrameLine>();
                        line = l;
                    }
            }
            // ONLY replaces every display the viewer had; ADD keeps them. A display already streaming
            // gets a new sender too (a fresh keyframe), which carries on the display's frame
            // numbers and mutes the old one. Old senders are stopped by main, never here.
            auto sender = std::make_shared<VideoSender>(s, id, open, cfg, line);
            std::lock_guard lock(mu);
            Entry *own = nullptr;
            for (auto &e : sessions)
                if (e.s == &s) {
                    own = &e;
                    if (mode == QR_SUBSCRIBE_ONLY) {
                        for (auto &kv : e.senders) retire(kv.second);
                        e.senders.clear();
                    } else if (auto it = e.senders.find(id); it != e.senders.end()) {
                        retire(it->second);
                    }
                    e.senders[id] = sender;
                }
            // The viewer subscribes on the connection that carries its session: the other one
            // (a direct path's sibling) stops streaming and waits as the standby.
            if (own) {
                own->standby->store(false);
                for (auto &e : sessions)
                    if (siblings(e, *own) && !e.standby->exchange(true)) {
                        for (auto &kv : e.senders) retire(kv.second);
                        e.senders.clear();
                        std::printf("session %s: carried by the viewer's %s connection now\n", HexOf(own->via->session.data(), 16).c_str(),
                                    own->direct ? "direct" : "relayed");
                        std::fflush(stdout);
                    }
            }
            break;
        }
        case QR_MSG_KEYFRAME_REQUEST:
            if (auto snd = senderFor(s, m.u.keyframe_request.display_id)) snd->RequestKeyframe();
            break;
        case QR_MSG_CURSOR_MODE: {
            std::lock_guard lock(mu);
            for (auto &e : sessions)
                if (e.s == &s) {
                    e.showCursor = m.u.cursor_mode.show != 0;
                    for (auto &kv : e.senders) kv.second->SetShowCursor(e.showCursor);
                }
            if (a.logInput) std::printf("input: remote cursor %s\n", m.u.cursor_mode.show ? "drawn" : "not drawn");
            break;
        }
        case QR_MSG_MOUSE:
            if (auto in = inputFor(s, QR_PERM_CONTROL)) in->Mouse(m.u.mouse);
            break;
        case QR_MSG_KEY:
            if (auto in = inputFor(s, QR_PERM_CONTROL)) in->Key(m.u.key);
            break;
        case QR_MSG_SAS:
            if (auto in = inputFor(s, QR_PERM_CONTROL)) in->Sas();
            break;
        case QR_MSG_TYPE_TEXT:
            if (auto in = inputFor(s, QR_PERM_KEYPASTE)) {
                in->TypeText(m.u.type_text.mode, m.u.type_text.interval_ms, m.u.type_text.text.p, m.u.type_text.text.n);
            } else {
                r.type = QR_MSG_TYPE_DONE;
                r.u.type_done.status = QR_TYPED_REFUSED;
                s.SendControl(r);
            }
            break;
        case QR_MSG_TYPE_ABORT:
            if (auto in = inputFor(s, QR_PERM_KEYPASTE)) in->AbortTyping();
            break;
        case QR_MSG_FILE_OFFER: {
            std::shared_ptr<FileSender> out;
            std::shared_ptr<FileReceiver> in;
            if (filesFor(s, out, in)) {
                in->OnOffer(m.u.file_offer);
            } else {
                r.type = QR_MSG_FILE_RESULT;
                r.u.file_result.id = m.u.file_offer.id;
                r.u.file_result.status = QR_FILE_REFUSED;
                static const char msg[] = "this session may not send files";
                r.u.file_result.message = {(const uint8_t *)msg, sizeof msg - 1};
                s.SendControl(r);
            }
            break;
        }
        case QR_MSG_FILE_RESULT: {
            std::shared_ptr<FileSender> out;
            std::shared_ptr<FileReceiver> in;
            if (filesFor(s, out, in)) out->OnResult(m.u.file_result);
            break;
        }
        case QR_MSG_FILE_CANCEL: {
            std::shared_ptr<FileSender> out;
            std::shared_ptr<FileReceiver> in;
            if (filesFor(s, out, in)) {
                if (OwnTransferId(m.u.file_cancel.id, false)) out->OnCancel(m.u.file_cancel.id);
                else in->OnCancel(m.u.file_cancel.id);
            }
            break;
        }
        case QR_MSG_AUDIO: {
            std::shared_ptr<AudioSender> au;
            {
                std::lock_guard lock(mu);
                for (auto &e : sessions)
                    if (e.s == &s) au = e.audio;
            }
            if (au) {
                au->Set(m.u.audio.on != 0);
            } else if (m.u.audio.on) {
                static const char why[] = "this session may not hear the PC";
                r.type = QR_MSG_AUDIO_STATE;
                r.u.audio_state.state = QR_AUDIO_REFUSED;
                r.u.audio_state.message = {(const uint8_t *)why, sizeof why - 1};
                s.SendControl(r);
            }
            break;
        }
        case QR_MSG_PRIVACY:
            privacy(s, m.u.privacy.on != 0);
            break;
        case QR_MSG_FILE_REQUEST: {
            std::shared_ptr<FileSender> out;
            std::shared_ptr<FileReceiver> in;
            if (filesFor(s, out, in)) out->AddClipboardFiles();
            else notice(s, "this session may not take files from the PC");
            break;
        }
        case QR_MSG_PATHS:
            onPaths(s, m.u.paths);
            break;
        case QR_MSG_PING:
            r.type = QR_MSG_PONG;
            r.u.ping.timestamp_us = m.u.ping.timestamp_us;
            r.u.ping.peer_us = NowUs();
            s.SendControl(r);
            break;
        default:
            break;
        }
    }

    void OnFrameAcked(Session &s, uint64_t displayId, uint64_t seq, uint64_t sentUs, size_t bytes, bool delivered) override {
        if (auto snd = senderFor(s, displayId)) snd->OnAcked(seq, sentUs, bytes, delivered);
    }

    void OnClosed(Session &s, QUIC_STATUS st, uint64_t app) override {
        std::printf("viewer gone (transport 0x%08lx, app %llu)\n", (unsigned long)st, (unsigned long long)app);
        std::fflush(stdout);
        closedCount++;
        // The transport gave up on it (idle timeout, unreachable): the viewer didn't close it, and
        // neither did this host, so it may come back. A close by either end leaves st at 0.
        if (st != 0) {
            std::lock_guard lock(mu);
            for (auto &e : sessions)
                if (e.s == &s) e.lost = true;
        }
    }

    std::vector<std::shared_ptr<VideoSender>> retired;
    // Under mu: snd sends nothing more from now on; reap stops it (never in a callback).
    void retire(std::shared_ptr<VideoSender> snd) {
        snd->Mute();
        retired.push_back(std::move(snd));
    }
    uint64_t idleReports = 0; // printStats: idle passes since a viewer was last streaming
    AudioStats lastAudio;     // printStats: the audio counters at the last pass
    std::map<const Session *, LinkStats> lastNet; // printStats: each connection's counters at the last pass

    // Main thread, while a viewer streams: what QUIC sees on each viewer connection since the
    // last pass. A slow picture is then either the path (RTT, losses, ACKs that come back late)
    // or the sending (frames waiting on congestion, pacing, flow control or stream credit).
    void printNet() {
        struct Row {
            Session *s;
            bool direct, standby;
        };
        std::vector<Row> rows;
        {
            std::lock_guard lock(mu);
            for (const auto &e : sessions)
                if (e.perms && !e.refused && !e.s->closed()) rows.push_back({e.s, e.direct, e.standby->load()});
        }
        std::map<const Session *, LinkStats> now;
        for (const auto &r : rows) { // outside mu: GetParam waits for msquic's thread
            LinkStats cur;
            if (!r.s->Stats(cur)) continue;
            LinkStats was;
            if (auto it = lastNet.find(r.s); it != lastNet.end() && it->second.sentPackets <= cur.sentPackets) was = it->second;
            now[r.s] = cur;
            auto d = [](uint64_t a, uint64_t b) { return a >= b ? a - b : 0; };
            const uint64_t frames = d(cur.ackedFrames, was.ackedFrames);
            auto avg = [&](uint64_t a, uint64_t b) { return frames ? (double)d(a, b) / (double)frames / 1000.0 : 0.0; };
            std::printf("net %s%s | rtt %.1f ms (min %.1f, var %.1f) cwnd %u KB mtu %u | sent %llu pkts, lost %llu, back %llu pkts "
                        "(%llu acks) | %llu frames acked, waited avg: congestion %.1f, pacing %.1f, flow %.1f, stream ids %.1f, "
                        "stream flow %.1f, scheduling %.1f ms | congestion events %u, persistent %u\n",
                        r.direct ? "direct" : "relayed", r.standby ? " (standby)" : "", cur.rttUs / 1000.0, cur.minRttUs / 1000.0,
                        cur.rttVarUs / 1000.0, cur.cwnd / 1024, (unsigned)cur.mtu,
                        (unsigned long long)d(cur.sentPackets, was.sentPackets), (unsigned long long)d(cur.lostPackets, was.lostPackets),
                        (unsigned long long)d(cur.recvPackets, was.recvPackets), (unsigned long long)d(cur.recvAcks, was.recvAcks),
                        (unsigned long long)frames, avg(cur.waitCongestionUs, was.waitCongestionUs), avg(cur.waitPacingUs, was.waitPacingUs),
                        avg(cur.waitConnFlowUs, was.waitConnFlowUs), avg(cur.waitStreamIdsUs, was.waitStreamIdsUs),
                        avg(cur.waitStreamFlowUs, was.waitStreamFlowUs), avg(cur.waitSchedulingUs, was.waitSchedulingUs),
                        cur.congestionEvents - std::min(cur.congestionEvents, was.congestionEvents),
                        cur.persistentCongestion - std::min(cur.persistentCongestion, was.persistentCongestion));
        }
        lastNet.swap(now);
    }

    // Main thread: stop senders of closed sessions, then let the sessions go.
    void reap() {
        std::vector<Entry> done;
        std::vector<std::shared_ptr<VideoSender>> old;
        {
            std::lock_guard lock(mu);
            old.swap(retired);
            const auto now = std::chrono::steady_clock::now();
            for (auto &e : sessions)
                if (e.closeAt != std::chrono::steady_clock::time_point{} && now >= e.closeAt) {
                    e.closeAt = {};
                    e.s->Close(e.closeCode);
                }
            for (size_t i = 0; i < sessions.size();) {
                if (sessions[i].s->closed()) {
                    const Entry &e = sessions[i];
                    // Its other connection (a direct path's sibling) still carries the viewer.
                    bool sibling = false;
                    for (const auto &o : sessions)
                        if (siblings(o, e) && !o.s->closed() && o.perms && !o.refused) sibling = true;
                    if (sibling) {
                        std::printf("session %s: the viewer's %s connection is gone; its %s one goes on\n",
                                    HexOf(e.via->session.data(), 16).c_str(), e.direct ? "direct" : "relayed", e.direct ? "relayed" : "direct");
                        std::fflush(stdout);
                    }
                    // A viewer that was in and lost its connection may come back (kRejoinWait).
                    if (!sibling && e.lost && e.perms && !e.refused && e.via && !e.via->ending && e.via->hasAdmitted &&
                        e.via->lostAt == std::chrono::steady_clock::time_point{}) {
                        e.via->lostAt = now;
                        std::printf("session %s: its viewer lost the connection; waiting up to %lld s for it to come back\n",
                                    HexOf(e.via->session.data(), 16).c_str(), (long long)kRejoinWait.count());
                        std::fflush(stdout);
                    }
                    done.push_back(sessions[i]);
                    sessions.erase(sessions.begin() + (ptrdiff_t)i);
                } else {
                    i++;
                }
            }
        }
        old.clear();
        for (auto &e : done) {
            e.ask.reset();    // closes the prompt and joins its thread, which may still use the session
            e.input.reset();  // releases held keys and buttons, joins its thread
            e.clip.reset();   // these three join their threads too
            e.filesOut.reset();
            e.filesIn.reset(); // and deletes unfinished parts
            e.audio.reset();   // stops capture, joins its thread
            e.privacy.reset(); // the last hold ends privacy mode
            e.senders.clear(); // joins their threads
            e.s->Release();
        }
        done.clear(); // drops their hold on a listener too
        std::vector<std::shared_ptr<Listener>> stopping;
        std::vector<std::unique_ptr<Server>> stopDirect;
        bool directChanged = false;
        {
            std::lock_guard lock(mu);
            const auto now = std::chrono::steady_clock::now();
            // A direct listener goes once nobody used it for kDirectWait, or its connection is gone.
            for (auto &l : listeners) {
                if (!l->direct || l->preparing) continue;
                bool live = false;
                for (const auto &e : sessions)
                    if (e.s->owner == l->direct.get()) live = true;
                if ((l->directUsed && !live) || (!l->directUsed && !live && now - l->directSince > kDirectWait)) {
                    std::printf("session %s: direct listener on port %u closed (%s)\n", HexOf(l->session.data(), 16).c_str(), l->directPort,
                                l->directUsed ? "its connection is gone" : "nobody came");
                    std::fflush(stdout);
                    retiredDirect.push_back(std::move(l->direct));
                    l->directPort = 0;
                    l->directAllowed.clear();
                    directChanged = true;
                }
            }
            for (auto it = retiredDirect.begin(); it != retiredDirect.end();) {
                bool live = false;
                for (const auto &e : sessions)
                    if (e.s->owner == it->get()) live = true;
                if (live) {
                    ++it;
                } else {
                    stopDirect.push_back(std::move(*it));
                    it = retiredDirect.erase(it);
                }
            }
            for (auto it = listeners.begin(); it != listeners.end();) {
                const auto &l = *it;
                bool live = false;
                for (const auto &e : sessions)
                    if (e.via == l) live = true;
                const bool nobody = !l->connected && now - l->started > kListenerWait;
                // A viewer that was let in waits kRejoinWait to come back: since its connection
                // was lost, or since a restarted host made the listener again.
                const bool lost = l->lostAt != std::chrono::steady_clock::time_point{};
                const bool comingBack = l->hasAdmitted && (lost || l->rejoin);
                const auto since = lost ? l->lostAt : l->started;
                const bool waiting = comingBack && !l->ending && now - since < kRejoinWait;
                if (live || waiting || (!l->connected && !l->ending && !nobody)) {
                    ++it;
                    continue;
                }
                const std::string reason = !l->endReason.empty() ? l->endReason
                                           : comingBack           ? "viewer_gone"
                                           : nobody               ? "no_viewer"
                                                                  : "viewer_gone";
                std::printf("session %s: %s (%s)\n", HexOf(l->session.data(), 16).c_str(),
                            comingBack && !l->ending ? "its viewer didn't come back"
                            : nobody                 ? "no viewer came through the relay in time"
                                                     : "over, its listener is closed",
                            reason.c_str());
                std::fflush(stdout);
                ended.Add(HexOf(l->session.data(), 16), reason, now);
                // The PC's own user's session is over: their desktop mustn't stay open to whoever
                // sits down at the PC. It locks (lockTick), and privacy mode stays on until then.
                if (l->ownUser && l->hasAdmitted && locksAfter()) {
                    if (!lockAfter.on) {
                        lockAfter = PendingLock{};
                        lockAfter.on = true;
                        lockAfter.since = now;
                        std::printf("lock after the session: the PC's own user's session is over; locking the PC\n");
                        std::fflush(stdout);
                    }
                    if (l->heldPrivacy) lockAfter.holds.push_back(std::move(l->heldPrivacy));
                }
                l->ending = true; // its thread making a direct listener gives it up
                if (l->direct) {
                    stopDirect.push_back(std::move(l->direct));
                    directChanged = true;
                }
                stopping.push_back(l);
                it = listeners.erase(it);
            }
        }
        for (auto &l : stopping) {
            l->heldPrivacy.reset(); // outside mu (the last hold joins the privacy thread)
            l->server->Stop(); // outside mu: it waits for msquic
            if (l->prep.joinable()) l->prep.join(); // before the listener can go
        }
        for (auto &d : stopDirect) d->Stop();
        if (directChanged && !a.noDirect) updateDirectRule();
    }

    void printStats(CpuMeter &cpu) {
        double total, core;
        cpu.sample(total, core);
        std::map<uint64_t, std::shared_ptr<VideoSender>> snds;
        std::shared_ptr<AudioSender> au;
        {
            std::lock_guard lock(mu);
            for (const auto &e : sessions) // the connection carrying the picture (not a standby)
                if (!e.senders.empty() || &e == &sessions.back()) {
                    snds = e.senders;
                    au = e.audio;
                    break;
                }
        }
        // Idle: once, then every 10 minutes (the service's host runs for days; its log is a file).
        if (snds.empty() && idleReports++ % 300 == 0) std::printf("cpu %.1f%% (%.0f%% of a core), waiting for a viewer\n", total, core);
        if (!snds.empty()) idleReports = 0;
        for (const auto &[id, snd] : snds) {
            SenderStats st = snd->Stats();
            char cap[32] = "", which[32] = "", boost[24] = "", keys[160] = "", qp[24] = "", scaled[24] = "";
            if (st.fpsCap && st.fpsCap < a.fps) std::snprintf(cap, sizeof cap, " (max %d)", st.fpsCap);
            if (st.boost > 1.01) std::snprintf(boost, sizeof boost, ", asked x%.2f", st.boost);
            if (snds.size() > 1) std::snprintf(which, sizeof which, "display %llu: ", (unsigned long long)id);
            if (st.qp >= 0) std::snprintf(qp, sizeof qp, " qp %.1f", st.qp);
            if (st.scalePct < 100) std::snprintf(scaled, sizeof scaled, " (%d%%)", st.scalePct);
            int k = std::snprintf(keys, sizeof keys, " | keyframes %llu (asked %llu)", (unsigned long long)st.keyframes,
                                  (unsigned long long)st.keyAsks);
            if (st.noIdr || st.idrReopens)
                k += std::snprintf(keys + k, sizeof keys - k, ", %llu without an IDR, %llu reopens", (unsigned long long)st.noIdr,
                                   (unsigned long long)st.idrReopens);
            if (st.sendFailures) std::snprintf(keys + k, sizeof keys - k, ", %llu not sent", (unsigned long long)st.sendFailures);
            std::printf("%s%s %dx%d%s via %s | %.0f fps%s %.2f Mbit/s (target %.1f%s)%s | encode p50 %.1f p95 %.1f ms | ack p50 %.1f p95 %.1f ms | "
                        "skipped %llu%s | cpu %.1f%% (%.0f%% of a core)%s%s\n",
                        which, st.source.c_str(), st.width, st.height, scaled, st.encoder.empty() ? "-" : st.encoder.c_str(), st.fps, cap,
                        st.mbps,
                        st.bitrate / 1e6, boost, qp, st.encodeMsP50, st.encodeMsP95, st.ackMsP50, st.ackMsP95, (unsigned long long)st.skipped,
                        keys, total, core, st.error.empty() ? "" : " | ", st.error.c_str());
        }
        if (!snds.empty()) printNet();
        else lastNet.clear();
        if (au) {
            const AudioStats st = au->Stats();
            if (st.on || st.packets != lastAudio.packets)
                std::printf("audio | %.0f packets/s %.0f kbit/s | dropped %llu\n", (st.packets - lastAudio.packets) / 2.0,
                            (double)(st.bytes - lastAudio.bytes) * 8 / 2000.0, (unsigned long long)(st.dropped - lastAudio.dropped));
            lastAudio = st;
        } else {
            lastAudio = {};
        }
        std::fflush(stdout);
    }
};

// --log PATH: everything printed goes there too (the service's host has no console).
void LogTo(const std::string &path) {
    int n = MultiByteToWideChar(CP_ACP, 0, path.c_str(), -1, nullptr, 0);
    std::wstring w((size_t)std::max(n, 1), L'\0');
    MultiByteToWideChar(CP_ACP, 0, path.c_str(), -1, w.data(), n);
    w.resize(wcslen(w.c_str()));
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (GetFileAttributesExW(w.c_str(), GetFileExInfoStandard, &fa) && (((uint64_t)fa.nFileSizeHigh << 32) | fa.nFileSizeLow) > (32ull << 20))
        MoveFileExW(w.c_str(), (w + L".old").c_str(), MOVEFILE_REPLACE_EXISTING);
    // _wfreopen, not _wfreopen_s: the secure one denies other writers, and stdout and stderr are
    // two writers here (a process without a console has no descriptor to _dup2 stderr onto).
#pragma warning(push)
#pragma warning(disable : 4996)
    if (!_wfreopen(w.c_str(), L"a", stdout)) return;
    _wfreopen(w.c_str(), L"a", stderr);
#pragma warning(pop)
    setvbuf(stdout, nullptr, _IONBF, 0);
    setvbuf(stderr, nullptr, _IONBF, 0);
    DWORD session = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &session);
    SYSTEMTIME t;
    GetLocalTime(&t);
    std::printf("===== qr_host %04u-%02u-%02u %02u:%02u:%02u, pid %lu, session %lu, %s\n", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute,
                t.wSecond, GetCurrentProcessId(), session, RunningAsSystem() ? "SYSTEM" : "the signed-in user");
}
} // namespace

int main(int argc, char **argv) {
    if (argc >= 2 && !strcmp(argv[1], "--probe-encoders")) return RunEncoderProbe(argc, argv); // a child of WarmEncoders
    // The service's own modes take the rest of the command line as the host's arguments.
    if (argc >= 2 && (!strcmp(argv[1], "--install-service") || !strcmp(argv[1], "--service") || !strcmp(argv[1], "--uninstall-service"))) {
        if (!strcmp(argv[1], "--uninstall-service")) return UninstallService();
        std::vector<char *> rest{argv[0]};
        for (int i = 2; i < argc; i++) rest.push_back(argv[i]);
        Args check;
        if (!parse((int)rest.size(), rest.data(), check) || !check.log.empty() || check.certHandle || !check.stopEvent.empty() ||
            !check.sasEvent.empty() || check.controlHandle || !check.controlPipe.empty() || !check.platformFile.empty()) {
            std::fprintf(stderr, "%s: bad host arguments (the service sets --log, --cert-handle, --control-handle, --stop-event, --sas-event and --platform-file)\n", argv[1]);
            return 2;
        }
        int wargc = 0;
        LPWSTR *wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
        std::vector<std::wstring> hostArgs;
        for (int i = 2; wargv && i < wargc; i++) hostArgs.push_back(wargv[i]);
        LocalFree(wargv);
        return !strcmp(argv[1], "--service") ? RunService(hostArgs) : InstallService(hostArgs);
    }
    Args a;
    if (!parse(argc, argv, a)) {
        std::fprintf(stderr, "usage: qr_host [--source desktop|synthetic] [--port N | --relay H:P --token HEX] [--fps 60]\n"
                             "               [--bitrate 6000000] [--fixed-bitrate] [--size 1920x1080] [--no-stamp] [--steady-caret] [--once]\n"
                             "               [--seconds N] [--bbr] [--log-adapt] [--max-bitrate 20000000]\n"
                             "               [--vbv-frames 1] [--capture-min-ms MS] [--source-fps N] [--synthetic-gpu nvidia|amd|intel]\n"
                             "               [--gpu-priority normal|high|realtime] [--control | --secret HEX] [--log-input]\n"
                             "               [--copy-files PATH;PATH] [--device-id N --grant-key HEX [--grant-key HEX]]\n"
                             "               [--platform-file PATH] [--control-pipe NAME] [--no-notice] [--no-direct]\n"
                             "               [--no-firewall] [--no-scenario] [--quality-vs-speed N] [--no-direct-input]\n"
                             "               [--encoder-wait-ms N] [--hw-boost] [--still-refines N] [--refine-done-bytes N] [--no-encoder-probe]\n"
                             "               [--h264-profile high|main|baseline] [--key-budget N] [--max-qp N]\n"
                             "               [--ladder full|fps|off] [--bpp-target X] [--dump-y N DIR] [--codec h264|hevc]\n"
                             "               [--ffmpeg-encoders off|nvidia|all] [--ffmpeg-opts NAME=VALUE,...]\n");
        return 2;
    }
    if (!a.log.empty()) LogTo(a.log);
    {
        tv::EncoderTuning t; // before WarmEncoders opens any
        t.displayRemoting = a.scenario;
        t.qualityVsSpeed = a.qualityVsSpeed;
        t.waitMs = (unsigned)a.encoderWaitMs;
        t.directInput = a.directInput;
        t.keyBudgetFrames = a.keyBudgetFrames;
        t.maxQp = a.maxQp;
        ParseH264Profile(a.h264Profile, t.h264Profile); // checked by parse
        tv::setEncoderTuning(t);
        FfEncoders ff = FfEncoders::Nvidia;
        ParseFfEncoders(a.ffmpegEncoders, ff); // checked by parse
        SetFfEncoders(ff);
        SetFfExtraOptions(a.ffmpegOpts);
        // Encoder picks in a child process (qr_encoder_probe.h), cached beside the log: the
        // service's ProgramData\QuicRemote, else this user's LocalAppData\QuicRemote.
        std::vector<std::wstring> childArgs = {L"--quality-vs-speed", std::to_wstring(a.qualityVsSpeed), L"--encoder-wait-ms",
                                               std::to_wstring(a.encoderWaitMs), L"--h264-profile",
                                               std::wstring(a.h264Profile.begin(), a.h264Profile.end()), L"--ffmpeg-encoders",
                                               std::wstring(a.ffmpegEncoders.begin(), a.ffmpegEncoders.end())};
        if (!a.scenario) childArgs.push_back(L"--no-scenario");
        if (!a.directInput) childArgs.push_back(L"--no-direct-input");
        std::wstring dir;
        if (!a.log.empty()) {
            wchar_t full[MAX_PATH];
            const std::wstring log(a.log.begin(), a.log.end());
            if (GetFullPathNameW(log.c_str(), MAX_PATH, full, nullptr)) {
                dir = full;
                dir.resize(dir.find_last_of(L"\\/") == std::wstring::npos ? 0 : dir.find_last_of(L"\\/"));
            }
        } else if (PWSTR local = nullptr; SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local))) {
            dir = std::wstring(local) + L"\\QuicRemote";
            CoTaskMemFree(local);
        }
        if (a.encoderProbe) SetEncoderProbe(dir, childArgs);
    }
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    KeepFineTimers();
    if (a.gpuPriority != "normal") std::printf("GPU priority: %s\n", SetGpuPriority(a.gpuPriority).c_str());
    tv::setCaptureMinUpdateInterval(a.captureMinMs < 0 ? 500000 / a.fps : (int)(a.captureMinMs * 1000));
    std::string err;
    Host host;
    host.a = a;
    host.system = RunningAsSystem();
    if (!host.system) {
        host.downloads = DownloadsFolder();
        if (!a.filesTo.empty()) {
            const int n = MultiByteToWideChar(CP_UTF8, 0, a.filesTo.c_str(), -1, nullptr, 0);
            host.downloads.assign(n > 0 ? (size_t)n - 1 : 0, L'\0');
            if (n > 1) MultiByteToWideChar(CP_UTF8, 0, a.filesTo.c_str(), -1, host.downloads.data(), n);
        }
    }
    if (!a.sasEvent.empty()) SetSasEvent(std::wstring(a.sasEvent.begin(), a.sasEvent.end()));
    HANDLE stopEvent = nullptr;
    if (!a.stopEvent.empty()) {
        stopEvent = OpenEventA(SYNCHRONIZE, FALSE, a.stopEvent.c_str());
        if (!stopEvent) {
            std::fprintf(stderr, "--stop-event: cannot open %s (%lu)\n", a.stopEvent.c_str(), GetLastError());
            return 1;
        }
    }
    if (!a.copyFiles.empty()) std::printf("copy-files: %s\n", CopyFilesToClipboard(a.copyFiles) ? "on the clipboard" : "failed");
    host.syntheticCount = a.syntheticDisplays;
    if (a.source == "desktop" && (!ListDisplays(host.displays, err) || host.displays.empty())) {
        std::fprintf(stderr, "no displays: %s\n", err.c_str());
        return 1;
    }
    host.nameDisplays(host.displays);
    if (a.source == "desktop" && a.encoderWarmup) WarmEncoders(host.displays, a.fps, a.vbvFrames, a.ladder == "full", a.codec == "hevc");
    if (!QuicInit(err)) {
        std::fprintf(stderr, "QuicInit: %s\n", err.c_str());
        return 1;
    }
    HostCert cert;
    if (a.certHandle ? !ReadServiceCert(a.certHandle, cert.pfx, cert.sha256, err) : !MakeHostCert(cert, 13, err)) {
        std::fprintf(stderr, "cert: %s\n", err.c_str());
        return 1;
    }
    std::printf("fingerprint %s\n", Hex(cert.sha256.data(), 32).c_str());
    if (!a.secret.empty()) {
        if (!ParseHex(a.secret, host.secret) || host.secret.size() < 16) {
            std::fprintf(stderr, "--secret must be at least 32 hex digits\n");
            return 2;
        }
    } else if (a.control) {
        host.secret.resize(16);
        BCryptGenRandom(nullptr, host.secret.data(), (ULONG)host.secret.size(), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
        std::printf("control-secret %s\n", Hex(host.secret.data(), host.secret.size()).c_str());
    }
    if (!host.secret.empty() && a.source != "desktop") std::printf("control: the synthetic source is view only\n");
    for (const auto &k : a.grantKeys)
        if (!host.grants.AddKeyHex(k, err)) {
            std::fprintf(stderr, "--grant-key: %s\n", err.c_str());
            return 2;
        }
    host.deviceId = a.deviceId;
    // The service's platform file, written by configure: it wins over the arguments (argv is in
    // the ANSI code page, which a brand's name may not fit). A bad one is ignored, as the service
    // ignores it: refusing to start would only restart the host over and over.
    if (!a.platformFile.empty()) {
        CtlMsg conf;
        const int n = MultiByteToWideChar(CP_ACP, 0, a.platformFile.c_str(), -1, nullptr, 0);
        std::wstring path((size_t)std::max(n, 1), L'\0');
        MultiByteToWideChar(CP_ACP, 0, a.platformFile.c_str(), -1, path.data(), n);
        path.resize(wcslen(path.c_str()));
        if (!ReadPlatformFile(path, conf, err) || !host.applyConfig(conf, err))
            std::fprintf(stderr, "--platform-file: %s (ignored)\n", err.c_str());
    }
    if (host.grants.HasKeys()) {
        if (!host.deviceId) {
            std::fprintf(stderr, "--grant-key needs --device-id (the platform's id for this PC)\n");
            return 2;
        }
        std::printf("sessions need the platform's token for device %llu%s\n", (unsigned long long)host.deviceId.load(),
                    host.secret.empty() ? "" : "; the secret is not used");
    }
    uint16_t port = (uint16_t)a.port;
    if (!a.relay.empty()) {
        std::vector<uint8_t> token;
        Endpoint ep;
        RelayBindResult r;
        if (!ParseHex(a.token, token) || !ResolveEndpoint(a.relay, ep, err) || !RelayBind(ep, token.data(), token.size(), 0, r, err)) {
            std::fprintf(stderr, "relay bind failed: %s\n", err.empty() ? "bad --token" : err.c_str());
            return 1;
        }
        port = r.local_port;
        std::printf("relay: bound from local port %u\n", port);
    }
    Server server;
    TransportSettings ts;
    ts.bbr = a.bbr;
    host.cert = cert;
    host.ts = ts;
    if (a.noListen && a.relay.empty()) {
        std::printf("no listener of its own: sessions come through the relay (op=listen)\n");
    } else if (!server.Start(cert, port, &host, ts, err)) {
        std::fprintf(stderr, "server: %s\n", err.c_str());
        return 1;
    } else {
        std::printf("listening on UDP %u\n", server.Port());
    }
    std::fflush(stdout);
    // The control channel: the service's pipe, or for tests a pipe of our own.
    std::thread control;
    std::atomic<bool> controlStop{false}, controlDone{false};
    if (a.controlHandle) {
        control = std::thread([&host, &controlStop, &controlDone, h = (HANDLE)a.controlHandle] {
            std::string buf;
            CtlMsg req;
            while (!controlStop && CtlReadMsg(h, buf, req))
                if (!CtlWriteMsg(h, host.control(req))) break;
            controlDone = true;
        });
    } else if (!a.controlPipe.empty()) {
        const std::wstring name(a.controlPipe.begin(), a.controlPipe.end());
        control = std::thread([&host, &controlStop, &controlDone, name] {
            PSECURITY_DESCRIPTOR sd = nullptr;
            ConvertStringSecurityDescriptorToSecurityDescriptorW(CtlSddl(CurrentUserSid()).c_str(), SDDL_REVISION_1, &sd, nullptr);
            SECURITY_ATTRIBUTES sa{sizeof sa, sd, FALSE};
            while (!controlStop) {
                HANDLE p = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                                            1, 16384, 16384, 0, sd ? &sa : nullptr);
                if (p == INVALID_HANDLE_VALUE) break;
                if (ConnectNamedPipe(p, nullptr) || GetLastError() == ERROR_PIPE_CONNECTED) {
                    std::string buf;
                    CtlMsg req;
                    while (CtlReadMsg(p, buf, req))
                        if (!CtlWriteMsg(p, host.control(req))) break;
                    DisconnectNamedPipe(p);
                }
                CloseHandle(p);
            }
            if (sd) LocalFree(sd);
            controlDone = true;
        });
        std::printf("control pipe %s\n", a.controlPipe.c_str());
    }

    CpuMeter cpu;
    double t, c;
    cpu.sample(t, c);
    const auto start = std::chrono::steady_clock::now();
    auto lastStats = start;
    int rc = 0;
    if (a.source == "desktop" && !a.noNotice) host.sessionNotice = std::make_unique<SessionNotice>([&host] { host.endAtPc = true; });
    SetPrivacyEscape([&host] { host.endAtPc = true; }); // Ctrl+Alt+Delete at the PC under privacy mode
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        host.endSessionsAtPc();
        host.reap();
        host.updateNotice();
        host.lockTick();
        auto now = std::chrono::steady_clock::now();
        if (now - lastStats >= std::chrono::seconds(2)) {
            host.printStats(cpu);
            host.watchDisplays(std::chrono::duration<double>(now - start).count());
            lastStats = now;
        }
        if (a.once && host.closedCount > 0) break;
        if (stopEvent && WaitForSingleObject(stopEvent, 0) == WAIT_OBJECT_0) {
            std::printf("the service asked the host to stop\n");
            break;
        }
        if (a.seconds && now - start >= std::chrono::seconds(a.seconds)) break;
        // The relay forgets a registration after 60 s without traffic, and msquic now owns the
        // port, so a relayed host that nobody reached gives up well before that.
        if (!a.relay.empty() && host.connections == 0 && now - start >= std::chrono::seconds(45)) {
            std::fprintf(stderr, "no viewer arrived through the relay within 45 s\n");
            rc = 3;
            break;
        }
    }
    SetPrivacyEscape(nullptr); // it points at host
    {
        std::lock_guard lock(host.mu);
        for (auto &e : host.sessions) e.s->Close(0);
    }
    for (int i = 0; i < 30; i++) { // let the closes land, then stop senders and release
        host.reap();
        {
            std::lock_guard lock(host.mu);
            if (host.sessions.empty()) break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    {
        // Anything still open: stop its sender and release it so Stop doesn't wait on our hold.
        std::vector<Host::Entry> left;
        {
            std::lock_guard lock(host.mu);
            left.swap(host.sessions);
            host.retired.clear();
        }
        std::vector<std::shared_ptr<Host::Listener>> listeners;
        std::vector<std::unique_ptr<Server>> direct;
        {
            std::lock_guard lock(host.mu);
            listeners.swap(host.listeners);
            direct.swap(host.retiredDirect);
            for (auto &l : listeners) {
                l->ending = true;
                if (l->direct) direct.push_back(std::move(l->direct));
            }
        }
        for (auto &l : listeners)
            if (l->prep.joinable()) l->prep.join();
        // The host stops before the lock after the PC's own user's session was done: lock the PC
        // once before privacy mode goes. Not for a session still on: the service also stops the
        // host when the console user changes (qr_carry.h), and the PC's own user signing in from
        // home at the sign-in screen is such a change, in the same Windows session.
        bool lockNow = false;
        std::vector<std::shared_ptr<void>> lockHolds;
        {
            std::lock_guard lock(host.mu);
            lockNow = host.lockAfter.on;
            lockHolds.swap(host.lockAfter.holds);
            host.lockAfter = Host::PendingLock{};
        }
        if (lockNow && !PcLocked()) {
            std::string why;
            std::printf("lock after the session: the host is stopping; %s\n", LockPc(why) ? "locking the PC" : why.c_str());
            std::fflush(stdout);
        }
        for (auto &l : listeners) l->heldPrivacy.reset();
        lockHolds.clear();
        for (auto &e : left) {
            e.ask.reset(); // before the release: the prompt's thread may still use the session
            e.input.reset();
            e.clip.reset();
            e.filesOut.reset();
            e.filesIn.reset();
            e.audio.reset();
            e.privacy.reset();
            e.senders.clear();
            e.s->Release();
        }
        for (auto &d : direct) d->Stop();
        {
            std::lock_guard lock(host.mu); // a thread that was making one may have left it there
            direct.swap(host.retiredDirect);
        }
        for (auto &d : direct) d->Stop();
        if (!a.noDirect && !a.noFirewall) {
            std::lock_guard fw(host.fwMu);
            if (host.directRuleTouched) RemoveDirectRule();
        }
    }
    if (control.joinable()) {
        // Cancel a blocked read or ConnectNamedPipe, again until the thread notices (it may be
        // between two calls the first time).
        controlStop = true;
        for (int i = 0; i < 40 && !controlDone; i++) {
            CancelSynchronousIo(control.native_handle());
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        if (controlDone) control.join();
        else control.detach();
    }
    server.Stop();
    QuicShutdown();
    return rc;
}
