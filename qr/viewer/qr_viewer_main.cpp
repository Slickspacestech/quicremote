// QuicRemoteViewer: the technicians' viewer. Phase 2: one monitor, view only.
// SPDX-License-Identifier: AGPL-3.0-or-later
//
//   QuicRemoteViewer (--connect H:P | --relay H:P --token HEX) --pin HEX
//                    [--display N] [--headless --seconds N] [--same-clock] [--stamp]
//                    [--software-decode] [--bbr] [--name TEXT] [--csv FILE]
//
// --pin is the host's certificate fingerprint. --headless decodes and draws offscreen with no
// window and prints a report when it ends (the benchmark mode). --same-clock: the host runs
// on this PC, so delays are measured on one clock. --stamp: also read the timestamp barcode
// (the host's synthetic source draws it). --csv: a line per picture, for plotting.
#include "qr_receiver.h"
#include "qr_relay_bind.h"

#include <d3d10.h>
#include <shellscalingapi.h>
#include <timeapi.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

using namespace qr;

namespace {
// A 1 ms timer for the whole run. The decoder's Media Foundation transform waits on its own
// threads, and at Windows' default 15.6 ms tick every wait rounds up (the host's AMD encoder
// went from 12 to 31 ms a frame that way). Windows 11 also ignores the request for a process
// it thinks nobody sees (a minimized viewer, a headless bench run) unless the process opts out.
void KeepFineTimers() {
    PROCESS_POWER_THROTTLING_STATE state{};
    state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    state.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED | PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
    state.StateMask = 0; // throttle neither
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &state, sizeof state);
    timeBeginPeriod(1);
}
struct Args {
    std::string connect, relay, token, pin, name = "QuicRemote viewer", csv;
    uint64_t display = 0;
    int seconds = 0;
    bool headless = false, sameClock = false, stamp = false, softwareDecode = false, bbr = false;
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
        if (k == "--headless") a.headless = true;
        else if (k == "--same-clock") a.sameClock = true;
        else if (k == "--stamp") a.stamp = true;
        else if (k == "--software-decode") a.softwareDecode = true;
        else if (k == "--bbr") a.bbr = true;
        else if (!val(v)) return false;
        else if (k == "--connect") a.connect = v;
        else if (k == "--relay") a.relay = v;
        else if (k == "--token") a.token = v;
        else if (k == "--pin") a.pin = v;
        else if (k == "--name") a.name = v;
        else if (k == "--csv") a.csv = v;
        else if (k == "--display") a.display = strtoull(v.c_str(), nullptr, 10);
        else if (k == "--seconds") a.seconds = atoi(v.c_str());
        else return false;
    }
    return (!a.connect.empty() || !a.relay.empty()) && !a.pin.empty() && (!a.headless || a.seconds > 0);
}

bool split(const std::string &hp, std::string &host, uint16_t &port) {
    size_t c = hp.rfind(':');
    if (c == std::string::npos) return false;
    host = hp.substr(0, c);
    if (host.size() > 2 && host.front() == '[' && host.back() == ']') host = host.substr(1, host.size() - 2);
    port = (uint16_t)atoi(hp.c_str() + c + 1);
    return port != 0;
}

const UINT WM_APP_TITLE = WM_APP + 1;
Receiver *g_receiver = nullptr;

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_SIZE:
        if (g_receiver) g_receiver->RequestRedraw();
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

std::wstring widen(const std::string &s) {
    std::wstring w(s.size() + 1, L'\0');
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), (int)w.size());
    w.resize(n > 0 ? (size_t)n : 0);
    return w;
}
} // namespace

int main(int argc, char **argv) {
    Args a;
    if (!parse(argc, argv, a)) {
        std::fprintf(stderr, "usage: QuicRemoteViewer (--connect H:P | --relay H:P --token HEX) --pin HEX [--display N]\n"
                             "       [--headless --seconds N] [--same-clock] [--stamp] [--software-decode] [--bbr] [--name TEXT]\n"
                             "       [--csv FILE]\n");
        return 2;
    }
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    KeepFineTimers();
    std::vector<uint8_t> pin;
    if (!ParseHex(a.pin, pin) || pin.size() != 32) {
        std::fprintf(stderr, "--pin must be the host's 64-hex-digit fingerprint\n");
        return 2;
    }
    std::string host, err;
    uint16_t port = 0, localPort = 0;
    if (!split(a.relay.empty() ? a.connect : a.relay, host, port)) {
        std::fprintf(stderr, "bad address\n");
        return 2;
    }
    if (!QuicInit(err)) {
        std::fprintf(stderr, "QuicInit: %s\n", err.c_str());
        return 1;
    }

    // One device for decoding and drawing; MF uses it from its own threads.
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                                   nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    if (FAILED(hr))
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                               nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    if (FAILED(hr)) {
        std::fprintf(stderr, "D3D11CreateDevice failed (0x%08lx)\n", (unsigned long)hr);
        return 1;
    }
    ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(dev.As(&mt))) mt->SetMultithreadProtected(TRUE);

    HWND hwnd = nullptr;
    Renderer windowRenderer;
    if (!a.headless) {
        WNDCLASSEXW wc{sizeof wc};
        wc.lpfnWndProc = WndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"QuicRemoteViewer";
        RegisterClassExW(&wc);
        hwnd = CreateWindowExW(0, wc.lpszClassName, L"QuicRemote", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 1280, 760, nullptr,
                               nullptr, wc.hInstance, nullptr);
        if (!hwnd || !windowRenderer.Init(dev.Get(), err) || !windowRenderer.AttachWindow(hwnd, err)) {
            std::fprintf(stderr, "window: %s\n", err.c_str());
            return 1;
        }
        ShowWindow(hwnd, SW_SHOWNORMAL);
    }

    ViewerOptions vo;
    vo.name = a.name;
    vo.displayId = a.display;
    vo.softwareDecode = a.softwareDecode;
    vo.sameClock = a.sameClock;
    vo.readStamp = a.stamp;
    vo.headless = a.headless;
    vo.csvPath = a.csv;
    Receiver rx(vo, dev.Get(), a.headless ? nullptr : &windowRenderer);
    g_receiver = &rx;
    if (!rx.Start(err)) {
        std::fprintf(stderr, "decoder: %s\n", err.c_str());
        return 1;
    }

    if (!a.relay.empty()) {
        std::vector<uint8_t> token;
        Endpoint ep;
        RelayBindResult r;
        if (!ParseHex(a.token, token) || !ResolveEndpoint(a.relay, ep, err) || !RelayBind(ep, token.data(), token.size(), 0, r, err)) {
            std::fprintf(stderr, "relay bind failed: %s\n", err.empty() ? "bad --token" : err.c_str());
            return 1;
        }
        localPort = r.local_port;
    }
    Client client;
    TransportSettings ts;
    ts.bbr = a.bbr;
    if (!client.Connect(host, port, localPort, pin.data(), &rx, ts, err)) {
        std::fprintf(stderr, "connect: %s\n", err.c_str());
        return 1;
    }

    const auto start = std::chrono::steady_clock::now();
    auto lastPing = start;
    std::string lastTitle;
    bool everConnected = false;
    for (;;) {
        if (hwnd) {
            MSG msg;
            bool quit = false;
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) quit = true;
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            if (quit) break;
            MsgWaitForMultipleObjects(0, nullptr, FALSE, 50, QS_ALLINPUT);
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        everConnected |= rx.Connected();
        auto now = std::chrono::steady_clock::now();
        if (now - lastPing >= std::chrono::milliseconds(250)) {
            rx.SendPing();
            lastPing = now;
            if (hwnd) {
                std::string t = rx.Title();
                if (t != lastTitle) {
                    lastTitle = t;
                    SetWindowTextW(hwnd, widen("QuicRemote  " + t).c_str());
                }
            }
        }
        if (rx.Finished()) break;
        if (a.seconds && now - start >= std::chrono::seconds(a.seconds)) break;
    }
    rx.Stop(); // the decode thread uses the session (keyframe requests): stop it first
    client.Close();
    g_receiver = nullptr;
    if (hwnd) DestroyWindow(hwnd);
    std::printf("%s", rx.Report().c_str());
    if (!everConnected) std::fprintf(stderr, "never connected (transport status 0x%08lx)\n", (unsigned long)rx.CloseStatus());
    QuicShutdown();
    return 0;
}
