// qr_stampwin: the host PC's half of a glass-to-glass measurement. A small always-on-top
// window that shows the timestamp barcode (qr_stamp.h) with this PC's clock, redrawn every
// refresh, and answers qr_glass's clock requests on UDP (qr_clock.h).
// SPDX-License-Identifier: AGPL-3.0-or-later
//
//   qr_stampwin [--cell 12] [--port 50577] [--at X,Y]
//
// Run it on the host, open any remote viewer on another PC (QuicRemote, TailRemote's browser
// viewer, RustDesk), and run qr_glass there: it finds the barcode on its own screen and
// reports how old each one was when it got there. Every viewer is measured the same way.
// The stamp is the time the picture was drawn, just before it is presented, so the host's
// own composition (up to a refresh) counts in the result; the viewer PC's scan-out does not.
//
// Windows Firewall asks once about the UDP port: allow it on the network the viewer PC is on.
#include "qr_clock.h"
#include "qr_stamp.h"

#include <d3d11.h>
#include <dxgi1_3.h>
#include <shellscalingapi.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;
using namespace qrtool;

namespace {

std::atomic<bool> g_quit{false};
std::atomic<uint64_t> g_answered{0};

LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_NCHITTEST: { // drag it anywhere
        LRESULT r = DefWindowProcW(h, m, w, l);
        return r == HTCLIENT ? HTCAPTION : r;
    }
    case WM_DESTROY:
        g_quit = true;
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

void clock_server(SOCKET s) {
    char buf[64];
    for (;;) {
        sockaddr_storage from{};
        int flen = sizeof from;
        int n = recvfrom(s, buf, sizeof buf, 0, (sockaddr *)&from, &flen);
        if (n == SOCKET_ERROR) {
            if (g_quit) return;
            continue;
        }
        if (n != 12 || memcmp(buf, kClockMagic, 4) != 0) continue;
        uint64_t t = now_us();
        memcpy(buf + 12, &t, 8);
        sendto(s, buf, 20, 0, (sockaddr *)&from, flen);
        g_answered++;
    }
}

} // namespace

int wmain(int argc, wchar_t **argv) {
    int cell = 12, port = kClockPort, atX = -1, atY = -1;
    for (int i = 1; i < argc; i++) {
        std::wstring k = argv[i];
        const wchar_t *v = i + 1 < argc ? argv[i + 1] : nullptr;
        if (k == L"--cell" && v) cell = _wtoi(argv[++i]);
        else if (k == L"--port" && v) port = _wtoi(argv[++i]);
        else if (k == L"--at" && v) {
            if (swscanf_s(argv[++i], L"%d,%d", &atX, &atY) != 2) atX = atY = -1;
        } else {
            fwprintf(stderr, L"usage: qr_stampwin [--cell 12] [--port 50577] [--at X,Y]\n");
            return 2;
        }
    }
    if (cell < 2 || cell > 64 || port <= 0 || port > 65535) {
        fwprintf(stderr, L"bad --cell or --port\n");
        return 2;
    }
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    SOCKET us = socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
    DWORD v6only = 0;
    setsockopt(us, IPPROTO_IPV6, IPV6_V6ONLY, (const char *)&v6only, sizeof v6only);
    sockaddr_in6 bindAddr{};
    bindAddr.sin6_family = AF_INET6;
    bindAddr.sin6_port = htons((u_short)port);
    if (us == INVALID_SOCKET || bind(us, (sockaddr *)&bindAddr, sizeof bindAddr) != 0) {
        fprintf(stderr, "can't listen on UDP %d (%d)\n", port, WSAGetLastError());
        return 1;
    }
    std::thread server(clock_server, us);

    // The window is exactly the stamp, quiet zone included, at 100% of the monitor's pixels.
    const int w = (QR_STAMP_CELLS + 2) * cell, h = (QR_STAMP_HEIGHT_CELLS + 2) * cell;
    WNDCLASSW wc{};
    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_SIZEALL);
    wc.lpszClassName = L"QuicRemoteStamp";
    RegisterClassW(&wc);
    RECT r{0, 0, w, h};
    const DWORD style = WS_POPUP | WS_BORDER, exStyle = WS_EX_TOPMOST | WS_EX_TOOLWINDOW;
    AdjustWindowRectEx(&r, style, FALSE, exStyle);
    if (atX < 0) {
        atX = 32;
        atY = GetSystemMetrics(SM_CYSCREEN) - (r.bottom - r.top) - 96;
    }
    HWND hwnd = CreateWindowExW(exStyle, wc.lpszClassName, L"QuicRemote stamp", style, atX, atY, r.right - r.left,
                                r.bottom - r.top, nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd) return 1;

    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx)) &&
        FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx))) {
        fprintf(stderr, "no D3D11 device\n");
        return 1;
    }
    ComPtr<IDXGIDevice> dxgiDev;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIFactory2> factory;
    dev.As(&dxgiDev);
    dxgiDev->GetAdapter(&adapter);
    adapter->GetParent(IID_PPV_ARGS(&factory));
    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width = (UINT)w;
    sd.Height = (UINT)h;
    sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 2;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    ComPtr<IDXGISwapChain1> sc1;
    ComPtr<IDXGISwapChain2> sc;
    if (FAILED(factory->CreateSwapChainForHwnd(dev.Get(), hwnd, &sd, nullptr, nullptr, &sc1)) || FAILED(sc1.As(&sc))) {
        fprintf(stderr, "no swap chain\n");
        return 1;
    }
    sc->SetMaximumFrameLatency(1);
    HANDLE waitable = sc->GetFrameLatencyWaitableObject();
    D3D11_TEXTURE2D_DESC td{};
    td.Width = (UINT)w;
    td.Height = (UINT)h;
    td.MipLevels = td.ArraySize = td.SampleDesc.Count = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.Usage = D3D11_USAGE_DEFAULT;
    ComPtr<ID3D11Texture2D> canvas;
    dev->CreateTexture2D(&td, nullptr, &canvas);
    std::vector<uint8_t> pixels((size_t)w * h * 4);
    ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    printf("stamp %dx%d px (cell %d) at %d,%d; clock on UDP %d. Close the window or Ctrl+C to stop.\n", w, h, cell, atX, atY, port);

    uint64_t frames = 0, lastReport = now_us();
    while (!g_quit) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (g_quit) break;
        WaitForSingleObjectEx(waitable, 100, TRUE);
        qr_stamp_draw(pixels.data(), w, h, w * 4, 4, 0, 0, cell, qr_stamp_value(now_us()));
        ctx->UpdateSubresource(canvas.Get(), 0, nullptr, pixels.data(), (UINT)w * 4, 0);
        ComPtr<ID3D11Texture2D> back;
        if (SUCCEEDED(sc->GetBuffer(0, IID_PPV_ARGS(&back)))) ctx->CopyResource(back.Get(), canvas.Get());
        sc->Present(1, 0);
        frames++;
        uint64_t now = now_us();
        if (now - lastReport >= 5000000) {
            printf("%.1f stamps/s, %llu clock requests answered\n", frames * 1e6 / (double)(now - lastReport),
                   (unsigned long long)g_answered.load());
            frames = 0;
            lastReport = now;
        }
    }
    closesocket(us); // ends the server's recvfrom
    server.join();
    WSACleanup();
    return 0;
}
