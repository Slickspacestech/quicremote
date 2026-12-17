// SPDX-License-Identifier: AGPL-3.0-or-later
#include "qr_encoder_probe.h"

#include "media/Encoder.h"
#include "qr_video_encoder.h"

#include <windows.h>
#include <d3d11.h>
#include <d3d10.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <sstream>

namespace qr {
namespace {
using Microsoft::WRL::ComPtr;

constexpr int kMaxRuns = 4;       // a crash takes one candidate out; a few more and we stop
constexpr size_t kMaxEntries = 64;

std::mutex g_mu;
std::wstring g_file;
std::vector<std::wstring> g_childArgs;
int g_timeoutSeconds = 30; // per child: opening every candidate on every GPU, measured

struct Entry {
    std::string choice;            // "-": nothing worth seeding (only the software encoder)
    std::vector<std::string> bad;  // crashed or hung the probe
};

std::wstring Widen(const std::string &s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n > 0 ? (size_t)n : 0, L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

std::wstring Quote(const std::wstring &a) {
    if (!a.empty() && a.find_first_of(L" \t\"") == std::wstring::npos) return a;
    std::wstring q = L"\"";
    for (wchar_t c : a)
        if (c != L'"') q += c; // labels and flags never hold quotes; drop any rather than escape
    return q + L"\"";
}

std::vector<std::string> Split(const std::string &s, char sep) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : s) {
        if (c == sep) {
            out.push_back(cur);
            cur.clear();
        } else {
            cur += c;
        }
    }
    out.push_back(cur);
    return out;
}

// encoders.txt: "<key>\t<choice>\t<bad>|<bad>" lines. Written only by this process (the
// folder is SYSTEM and Administrators only under the service); a label read from it is only
// ever compared with the encoder's own candidate names.
std::map<std::string, Entry> Load() {
    std::map<std::string, Entry> m;
    FILE *f = nullptr;
    if (_wfopen_s(&f, g_file.c_str(), L"rb") || !f) return m;
    char line[1024];
    while (fgets(line, sizeof line, f)) {
        std::string s(line);
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
        auto parts = Split(s, '\t');
        if (parts.size() < 2 || parts[0].empty() || parts[1].empty()) continue;
        Entry e;
        e.choice = parts[1];
        if (parts.size() > 2 && !parts[2].empty())
            for (auto &b : Split(parts[2], '|'))
                if (!b.empty()) e.bad.push_back(b);
        m[parts[0]] = std::move(e);
        if (m.size() >= kMaxEntries) break;
    }
    fclose(f);
    return m;
}

void Save(const std::map<std::string, Entry> &m) {
    const std::wstring tmp = g_file + L".tmp";
    FILE *f = nullptr;
    if (_wfopen_s(&f, tmp.c_str(), L"wb") || !f) return;
    for (const auto &[k, e] : m) {
        std::string bad;
        for (const auto &b : e.bad) bad += (bad.empty() ? "" : "|") + b;
        std::fprintf(f, "%s\t%s\t%s\n", k.c_str(), e.choice.c_str(), bad.c_str());
    }
    fclose(f);
    MoveFileExW(tmp.c_str(), g_file.c_str(), MOVEFILE_REPLACE_EXISTING);
}

struct RunResult {
    bool exited = false, clean = false, timedOut = false;
    std::string choice, suspect; // suspect: the candidate open when it died or went quiet
    std::string log;             // the child's own lines, for the host log
};

RunResult RunChild(const LUID &luid, int w, int h, int fps, int vbv, const std::vector<std::string> &skip, tv::VideoCodec codec) {
    RunResult r;
    wchar_t exe[MAX_PATH];
    if (!GetModuleFileNameW(nullptr, exe, MAX_PATH)) return r;
    std::wstring cmd = Quote(exe) + L" --probe-encoders --luid " + std::to_wstring(luid.HighPart) + L":" + std::to_wstring(luid.LowPart) +
                       L" --size " + std::to_wstring(w) + L"x" + std::to_wstring(h) + L" --fps " + std::to_wstring(fps) + L" --vbv-frames " +
                       std::to_wstring(vbv);
    if (codec == tv::VideoCodec::H265) cmd += L" --codec hevc";
    for (const auto &s : skip) cmd += L" --skip " + Quote(Widen(s));
    int timeoutSeconds = 30;
    {
        std::lock_guard lock(g_mu);
        for (const auto &a : g_childArgs) cmd += L" " + Quote(a);
        timeoutSeconds = g_timeoutSeconds;
    }

    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return r;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    // Only these two handles reach the child: the host holds others that are inheritable (the
    // service's certificate and control pipes).
    HANDLE inherit[2] = {wr, nul};
    SIZE_T attrSize = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
    std::vector<uint8_t> attrBuf(attrSize);
    auto *attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrBuf.data());
    bool ok = nul != INVALID_HANDLE_VALUE && InitializeProcThreadAttributeList(attrs, 1, 0, &attrSize) &&
              UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof inherit, nullptr, nullptr);
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof si;
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = nul;
    si.StartupInfo.hStdOutput = wr;
    si.StartupInfo.hStdError = wr;
    si.lpAttributeList = attrs;
    PROCESS_INFORMATION pi{};
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION;
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof li);
    }
    ok = ok && job && CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_SUSPENDED | CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT,
                                     nullptr, nullptr, &si.StartupInfo, &pi);
    if (attrSize) DeleteProcThreadAttributeList(attrs);
    CloseHandle(wr);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (!ok) {
        CloseHandle(rd);
        if (job) CloseHandle(job);
        r.log = "cannot start the probe (error " + std::to_string(GetLastError()) + ")";
        return r;
    }
    if (!AssignProcessToJobObject(job, pi.hProcess)) {
        TerminateProcess(pi.hProcess, 1);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        CloseHandle(rd);
        CloseHandle(job);
        r.log = "cannot contain the probe";
        return r;
    }
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);

    std::string buf, current;
    auto onLine = [&](const std::string &line) {
        auto p = Split(line, '\t');
        if (p.size() < 3 || p[0] != "probe") return;
        if (p[1] == "open") current = p[2];
        else if (p[1] == "ok" || p[1] == "failed") {
            if (p[2] == current) current.clear();
            r.log += "\n  " + p[2] + ": " + p[1] + (p.size() > 3 && !p[3].empty() ? " (" + p[3] + ")" : "");
        } else if (p[1] == "choice") r.choice = p[2];
    };
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeoutSeconds);
    for (;;) {
        DWORD avail = 0;
        char chunk[4096];
        if (PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr) && avail) {
            DWORD got = 0;
            if (ReadFile(rd, chunk, std::min<DWORD>(avail, sizeof chunk), &got, nullptr) && got) {
                buf.append(chunk, got);
                for (size_t nl; (nl = buf.find('\n')) != std::string::npos; buf.erase(0, nl + 1)) {
                    std::string line = buf.substr(0, nl);
                    if (!line.empty() && line.back() == '\r') line.pop_back();
                    onLine(line);
                }
                if (buf.size() > 65536) buf.clear();
                continue;
            }
        }
        if (WaitForSingleObject(pi.hProcess, 20) == WAIT_OBJECT_0) {
            // what it wrote before it ended
            DWORD got = 0;
            while (PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr) && avail && ReadFile(rd, chunk, std::min<DWORD>(avail, sizeof chunk), &got, nullptr) && got)
                buf.append(chunk, got);
            for (auto &line : Split(buf, '\n')) {
                if (!line.empty() && line.back() == '\r') line.pop_back();
                onLine(line);
            }
            DWORD code = 1;
            GetExitCodeProcess(pi.hProcess, &code);
            r.exited = true;
            r.clean = code == 0 && current.empty();
            if (code != 0) {
                char hex[48];
                std::snprintf(hex, sizeof hex, "\n  the probe ended with 0x%08lx", (unsigned long)code);
                r.log += hex;
            }
            break;
        }
        if (std::chrono::steady_clock::now() > deadline) {
            TerminateJobObject(job, 1);
            WaitForSingleObject(pi.hProcess, 2000);
            r.timedOut = true;
            r.log += "\n  the probe answered nothing for " + std::to_string(timeoutSeconds) + " s";
            break;
        }
    }
    if (!r.clean) r.suspect = current;
    CloseHandle(pi.hProcess);
    CloseHandle(rd);
    CloseHandle(job);
    return r;
}

bool ParseLuid(const char *s, LUID &l) {
    long hi = 0;
    unsigned long lo = 0;
    if (sscanf_s(s, "%ld:%lu", &hi, &lo) != 2) return false;
    l.HighPart = hi;
    l.LowPart = lo;
    return true;
}
} // namespace

std::string GpuSignature(IDXGIAdapter1 *adapter) {
    DXGI_ADAPTER_DESC1 d{};
    if (!adapter || FAILED(adapter->GetDesc1(&d))) return {};
    LARGE_INTEGER umd{};
    const bool haveDriver = SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &umd));
    char sig[96];
    if (haveDriver)
        std::snprintf(sig, sizeof sig, "%04x-%04x-%08x-%02x-%u.%u.%u.%u", d.VendorId, d.DeviceId, d.SubSysId, d.Revision,
                      HIWORD(umd.HighPart), LOWORD(umd.HighPart), HIWORD(umd.LowPart), LOWORD(umd.LowPart));
    else
        std::snprintf(sig, sizeof sig, "%04x-%04x-%08x-%02x-?", d.VendorId, d.DeviceId, d.SubSysId, d.Revision);
    return sig;
}

void SetEncoderProbe(const std::wstring &dir, const std::vector<std::wstring> &childArgs, int timeoutSeconds) {
    if (dir.empty()) return;
    CreateDirectoryW(dir.c_str(), nullptr);
    std::lock_guard lock(g_mu);
    g_file = dir + L"\\encoders.txt";
    g_childArgs = childArgs;
    g_timeoutSeconds = std::max(1, timeoutSeconds);
}

void ProbeEncoders(IDXGIAdapter1 *adapter, int width, int height, int fps, int vbvFrames, tv::VideoCodec codec) {
    {
        std::lock_guard lock(g_mu);
        if (g_file.empty()) return;
    }
    DXGI_ADAPTER_DESC1 d{};
    if (!adapter || FAILED(adapter->GetDesc1(&d))) return;
    // The profile is part of the pick: selectEncoder's cache is keyed by it, and a seed for
    // another profile would be ignored (the host would measure every candidate itself).
    const tv::H264Profile profile = tv::encoderTuning().h264Profile;
    const char *profileTag = codec == tv::VideoCodec::H265         ? "|hevc"
                             : profile == tv::H264Profile::High ? "|h264-high"
                             : profile == tv::H264Profile::Main ? "|h264-main"
                                                                : "|h264";
    // Which of FFmpeg's encoders may be picked is part of it too (--ffmpeg-encoders): a verdict
    // from before they were candidates would never try them.
    const FfEncoders ff = GetFfEncoders();
    const char *ffTag = ff == FfEncoders::All ? "|ff-all" : ff == FfEncoders::Nvidia ? "|ff-nvidia" : "";
    const std::string key = GpuSignature(adapter) + "|" + std::to_string(width) + "x" + std::to_string(height) + "|" + std::to_string(fps) +
                            profileTag + ffTag;
    auto apply = [&](const Entry &e) {
        for (const auto &b : e.bad) {
            if (IsFfEncoderLabel(b)) MarkFfBad(d.AdapterLuid, b);
            else tv::markEncoderBad(d.AdapterLuid, b);
        }
        if (!e.choice.empty() && e.choice != "-") {
            SeedFfChoice(d.AdapterLuid, width, height, fps, codec, e.choice); // a Media Foundation pick rules FFmpeg's out
            if (!IsFfEncoderLabel(e.choice)) tv::seedEncoderChoice(d.AdapterLuid, width, height, fps, codec, profile, e.choice);
        }
    };
    auto describe = [](const Entry &e) {
        std::string s = e.choice == "-" ? "no hardware pick" : e.choice;
        for (size_t i = 0; i < e.bad.size(); i++) s += (i ? ", " : "; never ") + e.bad[i];
        return s;
    };
    std::map<std::string, Entry> all;
    {
        std::lock_guard lock(g_mu);
        all = Load();
    }
    if (auto it = all.find(key); it != all.end()) {
        apply(it->second);
        std::fprintf(stderr, "encoder probe: %s: %s (from encoders.txt)\n", key.c_str(), describe(it->second).c_str());
        return;
    }
    const auto t0 = std::chrono::steady_clock::now();
    Entry e;
    std::string log;
    bool done = false;
    for (int run = 0; run < kMaxRuns && !done; run++) {
        RunResult r = RunChild(d.AdapterLuid, width, height, fps, vbvFrames, e.bad, codec);
        log += r.log;
        if (r.clean) {
            e.choice = r.choice.empty() || r.choice.find("software") != std::string::npos ? "-" : r.choice;
            done = true;
        } else if (!r.suspect.empty()) {
            e.bad.push_back(r.suspect); // and again without it
            log += "\n  " + r.suspect + (r.timedOut ? " hung" : " crashed") + " the probe: never used on this GPU and driver";
        } else {
            break; // died before any encoder opened, or could not start: nothing learned, nothing kept
        }
    }
    const long long ms = (long long)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    if (!done && e.bad.empty()) {
        std::fprintf(stderr, "encoder probe: %s: no answer in %lld ms; picking in this process%s\n", key.c_str(), ms, log.c_str());
        return;
    }
    if (!done) e.choice = "-";
    apply(e);
    {
        std::lock_guard lock(g_mu);
        all = Load(); // another display's probe may have written meanwhile
        if (all.size() >= kMaxEntries) all.erase(all.begin());
        all[key] = e;
        Save(all);
    }
    std::fprintf(stderr, "encoder probe: %s: %s in %lld ms%s\n", key.c_str(), describe(e).c_str(), ms, log.c_str());
}

int RunEncoderProbe(int argc, char **argv, std::function<void(const std::string &label, const char *stage)> test) {
    LUID luid{};
    int w = 0, h = 0, fps = 60, vbv = 1;
    std::vector<std::string> skip;
    tv::EncoderTuning t;
    t.displayRemoting = true;
    t.qualityVsSpeed = 50;
    t.waitMs = 1000;
    t.directInput = true;
    t.h264Profile = tv::H264Profile::High;
    bool haveLuid = false;
    tv::VideoCodec codec = tv::VideoCodec::H264;
    for (int i = 2; i < argc; i++) {
        const std::string k = argv[i];
        const char *v = i + 1 < argc ? argv[i + 1] : nullptr;
        if (k == "--no-scenario") t.displayRemoting = false;
        else if (k == "--no-direct-input") t.directInput = false;
        else if (!v) return 2;
        else if (k == "--luid") haveLuid = ParseLuid(argv[++i], luid);
        else if (k == "--size") {
            if (sscanf_s(argv[++i], "%dx%d", &w, &h) != 2) return 2;
        } else if (k == "--fps") fps = atoi(argv[++i]);
        else if (k == "--vbv-frames") vbv = atoi(argv[++i]);
        else if (k == "--skip") skip.push_back(argv[++i]);
        else if (k == "--codec") {
            const std::string c = argv[++i];
            if (c == "hevc") codec = tv::VideoCodec::H265;
            else if (c != "h264") return 2;
        }
        else if (k == "--quality-vs-speed") t.qualityVsSpeed = atoi(argv[++i]);
        else if (k == "--ffmpeg-encoders") {
            FfEncoders which;
            if (!ParseFfEncoders(argv[++i], which)) return 2;
            SetFfEncoders(which);
        }
        else if (k == "--encoder-wait-ms") t.waitMs = (unsigned)atoi(argv[++i]);
        else if (k == "--h264-profile") {
            if (!ParseH264Profile(argv[++i], t.h264Profile)) return 2;
        } else return 2;
    }
    if (!haveLuid || w < 2 || h < 2 || fps < 1 || fps > 240) return 2;
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX); // a crash ends it at once, no dialog
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    tv::setEncoderTuning(t);
    tv::setH264GopFrames(fps * 120); // as the sender sets them before it picks
    tv::setVbvFrames(vbv);
    SetEncoderRateBuffer(fps * 120, vbv);
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return 3;
    ComPtr<IDXGIAdapter1> adapter;
    for (UINT i = 0; factory->EnumAdapters1(i, &adapter) == S_OK; i++) {
        DXGI_ADAPTER_DESC1 d{};
        adapter->GetDesc1(&d);
        if (d.AdapterLuid.HighPart == luid.HighPart && d.AdapterLuid.LowPart == luid.LowPart) break;
        adapter.Reset();
    }
    if (!adapter) return 4;
    DXGI_ADAPTER_DESC1 ad{};
    adapter->GetDesc1(&ad);
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    if (FAILED(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                                 nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx)))
        return 5;
    ComPtr<ID3D10Multithread> guard;
    if (SUCCEEDED(ctx.As(&guard))) guard->SetMultithreadProtected(TRUE);
    D3D11_TEXTURE2D_DESC td{};
    td.Width = (UINT)w;
    td.Height = (UINT)h;
    td.MipLevels = td.ArraySize = td.SampleDesc.Count = 1;
    td.Format = DXGI_FORMAT_NV12;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE; // as the capture surface
    ComPtr<ID3D11Texture2D> tex;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &tex))) {
        td.BindFlags = D3D11_BIND_RENDER_TARGET;
        if (FAILED(dev->CreateTexture2D(&td, nullptr, &tex))) return 6;
    }
    auto observe = [test](const std::string &label, const char *stage, const std::string &detail) {
        std::printf("probe\t%s\t%s\t%s\n", stage, label.c_str(), detail.c_str());
        if (test) test(label, stage);
    };
    tv::setEncoderObserver(observe);
    SetFfObserver(observe); // FFmpeg's candidates (qr_video_encoder.h) report the same stages
    std::string impl, err;
    auto enc = SelectEncoder(tex.Get(), ad.VendorId, codec, fps, 6000000, impl, skip, &err, tv::encoderTuning().h264Profile);
    std::printf("probe\tchoice\t%s\t%s\n", enc ? impl.c_str() : "", enc ? "" : err.c_str());
    enc.reset();
    tv::setEncoderObserver(nullptr);
    SetFfObserver(nullptr);
    return 0;
}

} // namespace qr
