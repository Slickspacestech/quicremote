// Draws decoded NV12 frames for the QuicRemote viewer. SPDX-License-Identifier: AGPL-3.0-or-later
//
// The GPU's video processor converts BT.709 studio-range NV12 to RGB and scales, into a
// flip-model swap chain (window) or an offscreen BGRA texture (headless runs and tests). A
// window's frame may hold several pictures (the PC's displays side by side), each from its own
// source rectangle into its own destination rectangle.
#pragma once
#include <d3d11_1.h>
#include <dxgi1_3.h>
#include <wrl/client.h>

#include <memory>
#include <string>
#include <vector>

namespace qr {
using Microsoft::WRL::ComPtr;

// Where a srcW x srcH picture is drawn inside an outW x outH target: as large as fits with its
// aspect ratio kept, centred.
RECT FitRect(int outW, int outH, int srcW, int srcH);

// The video processors' hint (a test switch, set before any picture is drawn): quality instead of
// speed when scaling, which some drivers answer with a better filter (sharper text in Fit).
void SetScalingQuality(bool quality);

class Renderer {
public:
    Renderer();
    ~Renderer();
    Renderer(const Renderer &) = delete;
    Renderer &operator=(const Renderer &) = delete;
    bool Init(ID3D11Device *dev, std::string &err);
    // Window output: BeginFrame, DrawPicture for each picture, Present.
    bool AttachWindow(HWND hwnd, std::string &err);
    bool Resize(std::string &err); // after the window's client size changed
    // Waits (up to 100 ms) until the swap chain takes another frame: at most one is queued.
    void WaitReady();
    // Gets the back buffer and fills it with black. width/height: its size.
    bool BeginFrame(int &width, int &height, std::string &err);
    // src: the part of the picture to draw (picture pixels); dst: where (back-buffer pixels).
    // dst must lie inside the back buffer.
    bool DrawPicture(ID3D11Texture2D *nv12, UINT slice, const RECT &src, const RECT &dst, std::string &err);
    bool Present();
    // Offscreen output into a BGRA render-target texture, the picture scaled to fit it.
    bool DrawTo(ID3D11Texture2D *bgra, ID3D11Texture2D *nv12, UINT slice, int srcW, int srcH, std::string &err);

private:
    struct Proc; // a video processor for one input size and one output size
    Proc *procFor(UINT inW, UINT inH, UINT outW, UINT outH, std::string &err);
    bool blit(ID3D11Texture2D *target, ID3D11Texture2D *nv12, UINT slice, const RECT &src, const RECT &dst, bool fillRest,
              std::string &err);

    ComPtr<ID3D11Device> dev_;
    ComPtr<ID3D11DeviceContext> ctx_;
    ComPtr<ID3D11VideoDevice> vdev_;
    ComPtr<ID3D11VideoContext> vctx_;
    std::vector<std::unique_ptr<Proc>> procs_;
    HWND hwnd_ = nullptr;
    ComPtr<IDXGISwapChain1> swap_;
    HANDLE waitable_ = nullptr;
    ComPtr<ID3D11Texture2D> back_; // between BeginFrame and Present
    struct Rtv {
        ID3D11Texture2D *tex;
        ComPtr<ID3D11RenderTargetView> view;
    };
    std::vector<Rtv> rtvs_; // one per swap-chain buffer
};

} // namespace qr
