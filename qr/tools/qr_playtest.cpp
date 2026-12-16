// qr_playtest: plays a tone (or digital silence) on the default speaker, for testing the host's
// sound capture without anyone at the PC. SPDX-License-Identifier: AGPL-3.0-or-later
//
//   qr_playtest [--seconds N] [--level 0..32767] [--hz F]
//
// --level 0 (the default) plays digital silence: nothing is heard, but the speaker has a stream,
// so WASAPI loopback (the host's capture) delivers packets. It works from session 0 too: the
// speaker's mix is shared by every session.
#include <windows.h>

#include <audioclient.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

using Microsoft::WRL::ComPtr;

int main(int argc, char **argv) {
    int seconds = 10, level = 0;
    double hz = 440;
    for (int i = 1; i + 1 < argc; i += 2) {
        std::string k = argv[i];
        if (k == "--seconds") seconds = std::atoi(argv[i + 1]);
        else if (k == "--level") level = std::atoi(argv[i + 1]);
        else if (k == "--hz") hz = std::atof(argv[i + 1]);
        else {
            std::fprintf(stderr, "usage: qr_playtest [--seconds N] [--level 0..32767] [--hz F]\n");
            return 2;
        }
    }
    if (seconds < 1 || seconds > 3600 || level < 0 || level > 32767) return 2;
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ComPtr<IMMDeviceEnumerator> en;
    ComPtr<IMMDevice> dev;
    ComPtr<IAudioClient> client;
    ComPtr<IAudioRenderClient> render;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en));
    if (SUCCEEDED(hr)) hr = en->GetDefaultAudioEndpoint(eRender, eConsole, &dev);
    if (SUCCEEDED(hr)) hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void **)client.GetAddressOf());
    WAVEFORMATEX fmt{WAVE_FORMAT_PCM, 2, 48000, 192000, 4, 16, 0};
    if (SUCCEEDED(hr))
        hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY, 2000000,
                                0, &fmt, nullptr);
    UINT32 frames = 0;
    if (SUCCEEDED(hr)) hr = client->GetBufferSize(&frames);
    if (SUCCEEDED(hr)) hr = client->GetService(IID_PPV_ARGS(&render));
    if (SUCCEEDED(hr)) hr = client->Start();
    if (FAILED(hr)) {
        std::fprintf(stderr, "qr_playtest: speaker failed (0x%08lx)\n", (unsigned long)hr);
        return 1;
    }
    std::printf("qr_playtest: playing %s for %d s\n", level ? "a tone" : "digital silence", seconds);
    std::fflush(stdout);
    const double kPi = 3.14159265358979323846;
    uint64_t sample = 0;
    const ULONGLONG end = GetTickCount64() + (ULONGLONG)seconds * 1000;
    while (GetTickCount64() < end) {
        UINT32 pad = 0;
        if (FAILED(client->GetCurrentPadding(&pad))) break;
        const UINT32 n = frames - pad;
        BYTE *data = nullptr;
        if (n && SUCCEEDED(render->GetBuffer(n, &data))) {
            auto *pcm = reinterpret_cast<int16_t *>(data);
            for (UINT32 i = 0; i < n; i++, sample++) {
                const int16_t v = level ? (int16_t)(level * std::sin(2 * kPi * hz * (double)sample / 48000.0)) : 0;
                pcm[2 * i] = pcm[2 * i + 1] = v;
            }
            render->ReleaseBuffer(n, 0);
        }
        Sleep(20);
    }
    client->Stop();
    std::printf("qr_playtest: done\n");
    return 0;
}
