// Draws decoded NV12 frames for the QuicRemote viewer. SPDX-License-Identifier: AGPL-3.0-or-later
//
// The GPU's video processor converts BT.709 studio-range NV12 to RGB and scales, into a
// flip-model swap chain (window) or an offscreen BGRA texture (headless runs and tests).
#pragma once
#include <d3d11_1.h>
#include <dxgi1_3.h>
#include <wrl/client.h>

#include <string>
#include <vector>

namespace qr {
using Microsoft::WRL::ComPtr;

// Where a srcW x srcH picture is drawn inside an outW x outH target: as large as fits with its
// aspect ratio kept, centred. The viewer maps the pointer back through the same rectangle.
RECT FitRect(int outW, int outH, int srcW, int srcH);

class Renderer {
public:
    bool Init(ID3D11Device *dev, std::string &err);
    // Window output. Present() shows what Draw() drew.
    bool AttachWindow(HWND hwnd, std::string &err);
    bool Resize(std::string &err); // after the window's client size changed
    bool Draw(ID3D11Texture2D *nv12, UINT slice, int srcW, int srcH, std::string &err);
    bool Present();
    // Offscreen output into a BGRA render-target texture, scaled to fit it.
    bool DrawTo(ID3D11Texture2D *bgra, ID3D11Texture2D *nv12, UINT slice, int srcW, int srcH, std::string &err);

private:
    bool blit(ID3D11Texture2D *target, ID3D11Texture2D *nv12, UINT slice, int srcW, int srcH, std::string &err);
    bool ensureProcessor(UINT inW, UINT inH, UINT outW, UINT outH, std::string &err);

    ComPtr<ID3D11Device> dev_;
    ComPtr<ID3D11DeviceContext> ctx_;
    ComPtr<ID3D11VideoDevice> vdev_;
    ComPtr<ID3D11VideoContext> vctx_;
    ComPtr<ID3D11VideoProcessorEnumerator> venum_;
    ComPtr<ID3D11VideoProcessor> vp_;
    UINT vpIn_[2] = {0, 0}, vpOut_[2] = {0, 0};
    struct InView {
        ID3D11Texture2D *tex;
        UINT slice;
        ComPtr<ID3D11VideoProcessorInputView> view;
    };
    std::vector<InView> inViews_;
    ID3D11Texture2D *outTex_ = nullptr;
    ComPtr<ID3D11VideoProcessorOutputView> outView_;
    HWND hwnd_ = nullptr;
    ComPtr<IDXGISwapChain1> swap_;
    HANDLE waitable_ = nullptr;
};

} // namespace qr
