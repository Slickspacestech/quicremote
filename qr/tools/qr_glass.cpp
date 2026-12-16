// qr_glass: the viewer PC's half of a glass-to-glass measurement (see qr_stampwin).
// SPDX-License-Identifier: AGPL-3.0-or-later
//
//   qr_glass --clock HOST[:50577] [--seconds 30] [--monitor N] [--csv FILE]
//
// Watches this PC's own screen through desktop duplication, finds qr_stampwin's barcode
// wherever a remote viewer shows it, and for every new stamp reports how old it was when
// this PC composed it: host draw -> host capture -> encode -> network -> decode -> present
// -> composition here. The host's clock comes from qr_stampwin over UDP, so the PCs' clocks
// need not agree; the offset error is at most half the best of 20 round trips, printed.
//
// The viewer window must show the host's screen at a size where a cell is at least ~4 px
// (use a bigger --cell on qr_stampwin when the viewer scales the picture down).
#include "qr_clock.h"
#include "qr_stamp.h"

#include <d3d11.h>
#include <dxgi1_2.h>
#include <shellscalingapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;
using namespace qrtool;

namespace {

struct Args {
    std::string clock, csv;
    int seconds = 30, monitor = 0;
};

// The host clock minus ours, from the quickest of a burst of requests.
struct ClockSync {
    SOCKET s = INVALID_SOCKET;
    sockaddr_storage to{};
    int toLen = 0;
    std::mutex mu;
    int64_t offset = 0;
    uint64_t rtt = UINT64_MAX;

    bool burst(int n) {
        int64_t bestOffset = 0;
        uint64_t best = UINT64_MAX;
        for (int i = 0; i < n; i++) {
            char req[12], ans[64];
            uint64_t nonce = now_us() ^ ((uint64_t)i << 48);
            memcpy(req, kClockMagic, 4);
            memcpy(req + 4, &nonce, 8);
            uint64_t t0 = now_us();
            if (sendto(s, req, 12, 0, (sockaddr *)&to, toLen) != 12) continue;
            for (;;) {
                int got = recv(s, ans, sizeof ans, 0);
                if (got == SOCKET_ERROR) break; // timeout
                if (got == 20 && memcmp(ans, kClockMagic, 4) == 0 && memcmp(ans + 4, &nonce, 8) == 0) {
                    uint64_t t1 = now_us(), host;
                    memcpy(&host, ans + 12, 8);
                    if (t1 - t0 < best) {
                        best = t1 - t0;
                        bestOffset = (int64_t)host - (int64_t)(t0 + (t1 - t0) / 2);
                    }
                    break;
                }
            }
            Sleep(15);
        }
        if (best == UINT64_MAX) return false;
        std::lock_guard lock(mu);
        // Keep the sharper estimate unless it is stale: clocks drift a few us/s at most.
        if (rtt == UINT64_MAX || best <= rtt * 2 || best < 2000) {
            offset = bestOffset;
            rtt = best;
        }
        return true;
    }
    int64_t get(uint64_t *rttOut = nullptr) {
        std::lock_guard lock(mu);
        if (rttOut) *rttOut = rtt;
        return offset;
    }
};

double pct(std::vector<double> v, double p) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return v[std::min(v.size() - 1, (size_t)(p * (double)v.size()))];
}

// One monitor's desktop duplication, re-created when the desktop switches (UAC, lock).
struct Duplicator {
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<IDXGIOutputDuplication> dup;
    int width = 0, height = 0;

    bool open(int monitor, std::string &err) {
        dup.Reset();
        ComPtr<IDXGIFactory1> factory;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return err = "no DXGI", false;
        int index = 0;
        ComPtr<IDXGIAdapter1> adapter;
        for (UINT a = 0; factory->EnumAdapters1(a, &adapter) != DXGI_ERROR_NOT_FOUND; a++) {
            ComPtr<IDXGIOutput> out;
            for (UINT o = 0; adapter->EnumOutputs(o, &out) != DXGI_ERROR_NOT_FOUND; o++, index++) {
                if (index != monitor) continue;
                ComPtr<IDXGIOutput1> out1;
                if (FAILED(out.As(&out1))) return err = "output has no duplication", false;
                if (!dev && FAILED(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
                                                     &dev, nullptr, &ctx)))
                    return err = "no D3D11 device", false;
                HRESULT hr = out1->DuplicateOutput(dev.Get(), &dup);
                if (FAILED(hr)) {
                    char b[96];
                    snprintf(b, sizeof b, "DuplicateOutput failed (0x%08lx)", (unsigned long)hr);
                    return err = b, false;
                }
                DXGI_OUTDUPL_DESC d;
                dup->GetDesc(&d);
                width = (int)d.ModeDesc.Width;
                height = (int)d.ModeDesc.Height;
                if (d.Rotation != DXGI_MODE_ROTATION_IDENTITY && d.Rotation != DXGI_MODE_ROTATION_UNSPECIFIED)
                    return err = "rotated monitors are not supported", false;
                return true;
            }
        }
        return err = "no monitor " + std::to_string(monitor), false;
    }
};

} // namespace

int main(int argc, char **argv) {
    Args a;
    for (int i = 1; i < argc; i++) {
        std::string k = argv[i];
        bool hasV = i + 1 < argc;
        if (k == "--clock" && hasV) a.clock = argv[++i];
        else if (k == "--seconds" && hasV) a.seconds = atoi(argv[++i]);
        else if (k == "--monitor" && hasV) a.monitor = atoi(argv[++i]);
        else if (k == "--csv" && hasV) a.csv = argv[++i];
        else {
            a.clock.clear();
            break;
        }
    }
    if (a.clock.empty() || a.seconds <= 0) {
        fprintf(stderr, "usage: qr_glass --clock HOST[:50577] [--seconds 30] [--monitor N] [--csv FILE]\n");
        return 2;
    }
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);

    ClockSync clk;
    if (!parse_addr(a.clock, kClockPort, clk.to, clk.toLen)) {
        fprintf(stderr, "can't resolve %s\n", a.clock.c_str());
        return 1;
    }
    clk.s = socket(clk.to.ss_family, SOCK_DGRAM, IPPROTO_UDP);
    DWORD timeoutMs = 200;
    setsockopt(clk.s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&timeoutMs, sizeof timeoutMs);
    if (!clk.burst(20)) {
        fprintf(stderr, "no answer from qr_stampwin at %s (is it running, and the UDP port open?)\n", a.clock.c_str());
        return 1;
    }
    uint64_t rtt0;
    int64_t off0 = clk.get(&rtt0);
    printf("host clock: offset %+.3f ms, best round trip %.2f ms (error at most %.2f ms)\n", off0 / 1000.0, rtt0 / 1000.0,
           rtt0 / 2000.0);
    std::atomic<bool> done{false};
    std::thread resync([&] {
        while (!done) {
            for (int i = 0; i < 50 && !done; i++) Sleep(100);
            if (!done) clk.burst(10);
        }
    });

    FILE *csv = nullptr;
    if (!a.csv.empty() && (fopen_s(&csv, a.csv.c_str(), "w") != 0 || !csv)) {
        fprintf(stderr, "can't write %s\n", a.csv.c_str());
        return 1;
    }
    if (csv) fprintf(csv, "t_s,age_ms\n");

    Duplicator d;
    std::string err;
    if (!d.open(a.monitor, err)) {
        fprintf(stderr, "%s\n", err.c_str());
        return 1;
    }
    printf("watching monitor %d (%dx%d) for %d s\n", a.monitor, d.width, d.height, a.seconds);

    ComPtr<ID3D11Texture2D> stage;
    int stageW = 0, stageH = 0, rx = 0, ry = 0; // the region last read, in screen pixels
    qr_stamp_loc loc{0, 0, 0, 0};
    bool found = false;
    int misses = 0;
    uint32_t lastValue = 0;
    uint64_t composed = 0, stamps = 0, repeats = 0, unread = 0, implausible = 0, lastPrint = now_us();
    // A misread that still passes the CRC (1 in 65,536) decodes to any time at all, so an age
    // below the clock's error or over 10 s is a misread, not a measurement.
    const double minAgeMs = -(double)rtt0 / 2000.0 - 5.0, maxAgeMs = 10000.0;
    const uint64_t start = lastPrint, end = start + (uint64_t)a.seconds * 1000000;
    std::vector<double> ages, window;

    auto ensureStage = [&](int w, int h) {
        if (stage && stageW == w && stageH == h) return true;
        D3D11_TEXTURE2D_DESC td{};
        td.Width = (UINT)w;
        td.Height = (UINT)h;
        td.MipLevels = td.ArraySize = td.SampleDesc.Count = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.Usage = D3D11_USAGE_STAGING;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        stage.Reset();
        if (FAILED(d.dev->CreateTexture2D(&td, nullptr, &stage))) return false;
        stageW = w;
        stageH = h;
        return true;
    };

    while (now_us() < end) {
        DXGI_OUTDUPL_FRAME_INFO fi{};
        ComPtr<IDXGIResource> res;
        HRESULT hr = d.dup->AcquireNextFrame(200, &fi, &res);
        if (hr == DXGI_ERROR_WAIT_TIMEOUT) continue;
        if (hr == DXGI_ERROR_ACCESS_LOST) {
            if (!d.open(a.monitor, err)) Sleep(200);
            continue;
        }
        if (FAILED(hr)) {
            fprintf(stderr, "AcquireNextFrame failed (0x%08lx)\n", (unsigned long)hr);
            break;
        }
        if (fi.LastPresentTime.QuadPart != 0) { // 0: only the pointer moved
            composed++;
            const uint64_t glassUs = ticks_to_us(fi.LastPresentTime.QuadPart);
            ComPtr<ID3D11Texture2D> tex;
            res.As(&tex);
            // Read a band around where the stamp was, or the whole screen to find it.
            int x0 = 0, y0 = 0, w = d.width, h = d.height;
            if (found) {
                const int cell = (int)(loc.cell + 0.5);
                x0 = std::max(0, (int)(rx + loc.x) - 3 * cell);
                y0 = std::max(0, (int)(ry + loc.y) - 4 * cell);
                w = std::min(d.width - x0, (QR_STAMP_CELLS + 6) * cell);
                h = std::min(d.height - y0, 8 * cell);
            }
            bool read = false;
            uint32_t value = 0;
            if (tex && w > 0 && h > 0 && ensureStage(w, h)) {
                D3D11_BOX box{(UINT)x0, (UINT)y0, 0, (UINT)(x0 + w), (UINT)(y0 + h), 1};
                d.ctx->CopySubresourceRegion(stage.Get(), 0, 0, 0, 0, tex.Get(), 0, &box);
                D3D11_MAPPED_SUBRESOURCE m{};
                if (SUCCEEDED(d.ctx->Map(stage.Get(), 0, D3D11_MAP_READ, 0, &m))) {
                    qr_stamp_loc l = loc;
                    if (found) {
                        l.x += rx - x0;
                        l.y += ry - y0;
                    }
                    read = qr_stamp_read((const uint8_t *)m.pData, w, h, (int)m.RowPitch, 4, &l, &value) != 0;
                    d.ctx->Unmap(stage.Get(), 0);
                    if (read) {
                        loc = l;
                        rx = x0;
                        ry = y0;
                    }
                }
            }
            if (read) {
                found = true;
                misses = 0;
                if (value == lastValue) {
                    repeats++; // something else on screen changed; the stamp did not
                } else {
                    lastValue = value;
                    double age = qr_stamp_age_us(value, glassUs + clk.get()) / 1000.0;
                    if (age < minAgeMs || age > maxAgeMs) {
                        implausible++;
                    } else {
                        stamps++;
                        ages.push_back(age);
                        window.push_back(age);
                        if (csv) fprintf(csv, "%.3f,%.2f\n", (glassUs - start) / 1e6, age);
                    }
                }
            } else {
                unread++;
                if (found && ++misses >= 30) { // moved or gone: look everywhere again
                    found = false;
                    loc = qr_stamp_loc{0, 0, 0, 0};
                }
            }
        }
        d.dup->ReleaseFrame();
        uint64_t now = now_us();
        if (now - lastPrint >= 2000000) {
            if (window.empty() && stamps)
                printf("no new stamp for 2 s (%llu screen updates)%s\n", (unsigned long long)composed,
                       found ? "" : ": is the viewer still showing qr_stampwin's barcode?");
            else if (window.empty())
                printf("no stamp seen yet (%llu screen updates)%s\n", (unsigned long long)composed,
                       found ? "" : ": is qr_stampwin's barcode visible in the viewer?");
            else
                printf("%5.1f stamps/s | age p50 %6.1f p95 %6.1f max %6.1f ms\n", window.size() * 1e6 / (double)(now - lastPrint),
                       pct(window, 0.5), pct(window, 0.95), pct(window, 1.0));
            window.clear();
            lastPrint = now;
        }
    }
    done = true;
    resync.join();
    if (csv) fclose(csv);
    uint64_t rtt;
    int64_t off = clk.get(&rtt);
    printf("\nglass-to-glass, %llu stamps over %d s (%llu screen updates, %llu unreadable, %llu without a new stamp)\n",
           (unsigned long long)stamps, a.seconds, (unsigned long long)composed, (unsigned long long)unread, (unsigned long long)repeats);
    if (!ages.empty())
        printf("age        p50 %6.1f  p95 %6.1f  p99 %6.1f  max %6.1f ms\n", pct(ages, 0.5), pct(ages, 0.95), pct(ages, 0.99),
               pct(ages, 1.0));
    if (implausible)
        printf("misread    %llu stamp(s) decoded to an impossible time and were left out\n", (unsigned long long)implausible);
    printf("clock      offset %+.3f ms, error at most %.2f ms\n", off / 1000.0, rtt / 2000.0);
    closesocket(clk.s);
    WSACleanup();
    return ages.empty() ? 1 : 0;
}
