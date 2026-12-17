// SPDX-License-Identifier: AGPL-3.0-or-later
// The out-of-process encoder probe (qr_encoder_probe.h) end to end: this program is its own
// child (--probe-encoders), so the real parent and child run, on a blank picture (no screen
// capture). Checks the pick is cached, then that a candidate which crashes or hangs the child
// is marked bad and the pick goes on without it. Skipped with no vendor GPU (CI runners); with
// a GPU but no hardware encoder only the first part runs.
#include "qr_encoder_probe.h"

#include <windows.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>

using Microsoft::WRL::ComPtr;

namespace {
int failures = 0;
#define CHECK(c)                                                                                                                   \
    do {                                                                                                                           \
        if (!(c)) {                                                                                                                \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                                                    \
            failures++;                                                                                                            \
        }                                                                                                                          \
    } while (0)

std::string Env(const char *name) {
    char buf[256];
    const DWORD n = GetEnvironmentVariableA(name, buf, sizeof buf);
    return n && n < sizeof buf ? std::string(buf, n) : std::string();
}

std::string ReadAll(const std::wstring &path) {
    std::ifstream f(path, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

// The encoders.txt line for this size, or "".
std::string LineFor(const std::string &text, int w, int h) {
    const std::string needle = "|" + std::to_string(w) + "x" + std::to_string(h) + "|";
    std::istringstream in(text);
    for (std::string line; std::getline(in, line);)
        if (line.find(needle) != std::string::npos) return line;
    return {};
}
} // namespace

int main(int argc, char **argv) {
    if (argc >= 2 && !strcmp(argv[1], "--probe-encoders")) {
        const std::string crash = Env("QR_TEST_PROBE_CRASH"), hang = Env("QR_TEST_PROBE_HANG");
        return qr::RunEncoderProbe(argc, argv, [&](const std::string &label, const char *stage) {
            if (strcmp(stage, "open")) return;
            if (!crash.empty() && label == crash) __fastfail(7);
            if (!hang.empty() && label == hang) Sleep(INFINITE);
        });
    }

    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return 1;
    ComPtr<IDXGIAdapter1> adapter;
    for (UINT i = 0; factory->EnumAdapters1(i, &adapter) == S_OK; i++) {
        DXGI_ADAPTER_DESC1 d{};
        adapter->GetDesc1(&d);
        // Microsoft's basic display adapter (CI runners, VMs) isn't always flagged software, and
        // makes no video device: the probe rightly learns nothing there.
        if (!(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) && d.VendorId != 0x1414) break;
        adapter.Reset();
    }
    if (!adapter) {
        std::printf("SKIP: no vendor GPU\n");
        return 0;
    }
    const std::string sig = qr::GpuSignature(adapter.Get());
    CHECK(sig.size() > 20);

    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    const std::wstring dir = std::wstring(tmp) + L"qr_test_encoder_probe_" + std::to_wstring(GetCurrentProcessId());
    const std::wstring file = dir + L"\\encoders.txt";
    qr::SetEncoderProbe(dir, {}, 4);

    // 1. A pick is made in the child and kept.
    qr::ProbeEncoders(adapter.Get(), 640, 480, 30, 1);
    std::string text = ReadAll(file);
    const std::string first = LineFor(text, 640, 480);
    CHECK(!first.empty());
    // The default --ffmpeg-encoders (nvidia) is part of the key: a verdict from a host that
    // couldn't try FFmpeg's encoders isn't reused by one that can.
    CHECK(first.rfind(sig + "|640x480|30|h264|ff-nvidia\t", 0) == 0);
    const bool hardware = first.find("\th264_mf\t") != std::string::npos;
    std::printf("first pick: %s\n", first.c_str());

    // 2. Asked again: answered from the file, which stays as it was.
    FILETIME before{}, after{};
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (GetFileAttributesExW(file.c_str(), GetFileExInfoStandard, &fa)) before = fa.ftLastWriteTime;
    qr::ProbeEncoders(adapter.Get(), 640, 480, 30, 1);
    if (GetFileAttributesExW(file.c_str(), GetFileExInfoStandard, &fa)) after = fa.ftLastWriteTime;
    CHECK(CompareFileTime(&before, &after) == 0);

    if (!hardware) {
        std::printf("SKIP crash/hang: no hardware encoder here\n");
    } else {
        // 3. The hardware encoder crashes the child: never used, the software one is left.
        SetEnvironmentVariableA("QR_TEST_PROBE_CRASH", "h264_mf");
        qr::ProbeEncoders(adapter.Get(), 800, 600, 30, 1);
        SetEnvironmentVariableA("QR_TEST_PROBE_CRASH", nullptr);
        const std::string crashed = LineFor(ReadAll(file), 800, 600);
        std::printf("after a crash: %s\n", crashed.c_str());
        CHECK(crashed.find("\t-\th264_mf") != std::string::npos);

        // 4. It hangs: ended after the time limit, likewise never used.
        SetEnvironmentVariableA("QR_TEST_PROBE_HANG", "h264_mf");
        const DWORD t0 = GetTickCount();
        qr::ProbeEncoders(adapter.Get(), 1024, 768, 30, 1);
        const DWORD took = GetTickCount() - t0;
        SetEnvironmentVariableA("QR_TEST_PROBE_HANG", nullptr);
        const std::string hung = LineFor(ReadAll(file), 1024, 768);
        std::printf("after a hang (%lu ms): %s\n", took, hung.c_str());
        CHECK(hung.find("\t-\th264_mf") != std::string::npos);
        CHECK(took >= 3500 && took < 30000);

        // 5. The first pick is still there.
        CHECK(LineFor(ReadAll(file), 640, 480) == first);
    }

    DeleteFileW(file.c_str());
    RemoveDirectoryW(dir.c_str());
    std::printf(failures ? "FAILED (%d)\n" : "OK\n", failures);
    return failures ? 1 : 0;
}
