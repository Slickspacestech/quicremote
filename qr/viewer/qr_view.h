// The viewer's windows: which of the PC's displays each one shows, how, and drawing them.
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// A window shows one or more of the PC's displays, placed as they are on the PC (its virtual
// desktop). Fit scales them all into the window; actual size draws one picture pixel per screen
// pixel, and when that is bigger than the window the view follows the pointer: the pointer's
// place across the window is its place across the PC's screen (as RustDesk's auto scroll), so
// moving to the window's edge reaches the screen's edge.
//
// Each window has a render thread. Decode threads hand over pictures (View::OnPicture); the
// window draws the newest of each display once its swap chain takes another frame, so pictures
// that arrive within one refresh cost one draw, and tells the session when each reached the
// screen.
#pragma once
#include "qr_receiver.h"

#include <atomic>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

namespace qr {

enum class ViewScale { Fit, Actual };

// Window pixels = canvas (the PC's virtual-desktop pixels) * scale + offset.
struct ViewLayout {
    double scale = 1, tx = 0, ty = 0;
    bool scrollX = false, scrollY = false; // bigger than the window that way: follows the pointer
};

class View;

class ViewWindow {
public:
    ViewWindow(HWND hwnd, View &view);
    ~ViewWindow(); // stops the render thread
    ViewWindow(const ViewWindow &) = delete;
    bool Start(ID3D11Device *dev, std::string &err);
    HWND Hwnd() const { return hwnd_; }

    // UI thread.
    void SetDisplays(const std::vector<RemoteDisplay> &shown); // in the PC's virtual-desktop pixels
    std::vector<uint64_t> DisplayIds();
    bool Shows(uint64_t displayId);
    void SetScale(ViewScale s);
    ViewScale Scale();
    void PointerAt(int cx, int cy); // the local pointer is here (client pixels): actual size follows it
    // A client point -> a display and a point on it (the display's own pixels). Outside every
    // display: false, unless clamp, then onto clampDisplay (a drag that left its display).
    bool Map(int cx, int cy, bool clamp, uint64_t clampDisplay, qr_mouse &m);
    void Resized(); // after WM_SIZE
    void Redraw();  // draw again with the pictures held

private:
    friend class View;
    void signal() { SetEvent(dirty_); }
    void renderLoop();
    ViewLayout layout(int w, int h, const std::vector<RemoteDisplay> &shown, ViewScale scale, double fx, double fy);

    HWND hwnd_;
    View &view_;
    Renderer renderer_;
    HANDLE dirty_ = nullptr;
    std::thread thread_;
    std::atomic<bool> stop_{false}, resized_{false};
    std::mutex mu_; // what follows
    std::vector<RemoteDisplay> shown_;
    ViewScale scale_ = ViewScale::Fit;
    double fx_ = 0.5, fy_ = 0.5; // where the pointer is across the window, for actual size
};

class View : public PictureSink {
public:
    // The session whose pictures these are; null between connections. UI thread.
    void Attach(Receiver *rx);
    void Detach(); // also drops every picture

    void OnPicture(const Picture &p) override;
    void Forget(uint64_t displayId) override;

    // Windows register themselves (Start) and leave (destructor).
    void Add(ViewWindow *w);
    void Remove(ViewWindow *w);
    // One draw at a time on the shared device: a video processor's state is set, then used.
    std::mutex drawMu;

private:
    friend class ViewWindow;
    struct Slot {
        Picture p;
        bool drawn = false;
    };
    std::mutex mu_; // what follows
    Receiver *rx_ = nullptr;
    std::map<uint64_t, Slot> pictures_;
    std::vector<ViewWindow *> windows_;
};

} // namespace qr
