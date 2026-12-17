// The viewer's windows. SPDX-License-Identifier: AGPL-3.0-or-later
#include "qr_view.h"

#include <algorithm>
#include <cmath>

namespace qr {

// ------------------------------------------------------------------ View

void View::Attach(Receiver *rx) {
    std::lock_guard lock(mu_);
    rx_ = rx;
}

void View::Detach() {
    std::vector<ViewWindow *> ws;
    {
        std::lock_guard lock(mu_);
        rx_ = nullptr;
        pictures_.clear();
        ws = windows_;
    }
    for (auto *w : ws) w->signal(); // draw black, not a picture from the last connection
}

void View::OnPicture(const Picture &p) {
    std::vector<ViewWindow *> ws;
    {
        std::lock_guard lock(mu_);
        Slot &s = pictures_[p.displayId];
        if (s.p.frame.tex && !s.drawn && rx_) rx_->RecordReplaced();
        s.p = p;
        s.drawn = false;
        ws = windows_;
    }
    for (auto *w : ws)
        if (w->Shows(p.displayId)) w->signal();
}

void View::Forget(uint64_t displayId) {
    std::lock_guard lock(mu_);
    pictures_.erase(displayId);
}

void View::Add(ViewWindow *w) {
    std::lock_guard lock(mu_);
    windows_.push_back(w);
}

void View::Remove(ViewWindow *w) {
    std::lock_guard lock(mu_);
    windows_.erase(std::remove(windows_.begin(), windows_.end(), w), windows_.end());
}

// ------------------------------------------------------------- ViewWindow

ViewWindow::ViewWindow(HWND hwnd, View &view) : hwnd_(hwnd), view_(view) { dirty_ = CreateEventW(nullptr, FALSE, FALSE, nullptr); }

ViewWindow::~ViewWindow() {
    view_.Remove(this);
    stop_ = true;
    if (dirty_) SetEvent(dirty_);
    if (thread_.joinable()) thread_.join();
    if (dirty_) CloseHandle(dirty_);
}

bool ViewWindow::Start(ID3D11Device *dev, std::string &err) {
    if (!renderer_.Init(dev, err) || !renderer_.AttachWindow(hwnd_, err)) return false;
    view_.Add(this);
    thread_ = std::thread(&ViewWindow::renderLoop, this);
    return true;
}

void ViewWindow::SetDisplays(const std::vector<RemoteDisplay> &shown) {
    {
        std::lock_guard lock(mu_);
        shown_ = shown;
    }
    signal();
}

std::vector<uint64_t> ViewWindow::DisplayIds() {
    std::lock_guard lock(mu_);
    std::vector<uint64_t> ids;
    for (const auto &d : shown_) ids.push_back(d.id);
    return ids;
}

bool ViewWindow::Shows(uint64_t displayId) {
    std::lock_guard lock(mu_);
    return std::any_of(shown_.begin(), shown_.end(), [&](const RemoteDisplay &d) { return d.id == displayId; });
}

void ViewWindow::SetScale(ViewScale s) {
    {
        std::lock_guard lock(mu_);
        if (scale_ == s) return;
        scale_ = s;
    }
    signal();
}

ViewScale ViewWindow::Scale() {
    std::lock_guard lock(mu_);
    return scale_;
}

void ViewWindow::Resized() {
    resized_ = true;
    signal();
}

void ViewWindow::Redraw() { signal(); }

ViewLayout ViewWindow::layout(int w, int h, const std::vector<RemoteDisplay> &shown, ViewScale scale, double fx, double fy) {
    ViewLayout L;
    if (shown.empty() || w <= 0 || h <= 0) return L;
    LONG x0 = LONG_MAX, y0 = LONG_MAX, x1 = LONG_MIN, y1 = LONG_MIN;
    for (const auto &d : shown) {
        x0 = std::min<LONG>(x0, d.x);
        y0 = std::min<LONG>(y0, d.y);
        x1 = std::max<LONG>(x1, d.x + d.width);
        y1 = std::max<LONG>(y1, d.y + d.height);
    }
    const double cw = std::max<LONG>(1, x1 - x0), ch = std::max<LONG>(1, y1 - y0);
    if (scale == ViewScale::Fit) {
        L.scale = std::min(w / cw, h / ch);
    } else {
        // One picture pixel per screen pixel. Pictures are the display's size unless the host
        // scaled them; the first display with a picture says by how much.
        L.scale = 1;
        std::lock_guard lock(view_.mu_);
        for (const auto &d : shown) {
            auto it = view_.pictures_.find(d.id);
            if (it != view_.pictures_.end() && it->second.p.width > 0 && d.width > 0) {
                L.scale = (double)it->second.p.width / d.width;
                break;
            }
        }
    }
    const double sw = cw * L.scale, sh = ch * L.scale;
    L.scrollX = sw > w + 0.5;
    L.scrollY = sh > h + 0.5;
    L.tx = (L.scrollX ? -fx * (sw - w) : (w - sw) / 2) - x0 * L.scale;
    L.ty = (L.scrollY ? -fy * (sh - h) : (h - sh) / 2) - y0 * L.scale;
    return L;
}

void ViewWindow::PointerAt(int cx, int cy) {
    RECT cr;
    GetClientRect(hwnd_, &cr);
    if (cr.right <= 0 || cr.bottom <= 0) return;
    // A margin at each edge reaches the screen's edge without having to hit the window's last pixel.
    auto frac = [](int p, int size) {
        const double m = size * 0.05;
        return std::clamp((p - m) / std::max(1.0, size - 2 * m), 0.0, 1.0);
    };
    const double fx = frac(cx, cr.right), fy = frac(cy, cr.bottom);
    bool changed;
    {
        std::lock_guard lock(mu_);
        if (scale_ != ViewScale::Actual) return;
        changed = std::fabs(fx - fx_) > 1e-4 || std::fabs(fy - fy_) > 1e-4;
        fx_ = fx;
        fy_ = fy;
    }
    if (changed) signal();
}

bool ViewWindow::Map(int cx, int cy, bool clamp, uint64_t clampDisplay, qr_mouse &m) {
    RECT cr;
    GetClientRect(hwnd_, &cr);
    std::vector<RemoteDisplay> shown;
    ViewScale scale;
    double fx, fy;
    {
        std::lock_guard lock(mu_);
        shown = shown_;
        scale = scale_;
        fx = fx_;
        fy = fy_;
    }
    if (shown.empty()) return false;
    const ViewLayout L = layout(cr.right, cr.bottom, shown, scale, fx, fy);
    if (L.scale <= 0) return false;
    const double X = (cx + 0.5 - L.tx) / L.scale, Y = (cy + 0.5 - L.ty) / L.scale;
    const RemoteDisplay *hit = nullptr;
    for (const auto &d : shown)
        if (X >= d.x && X < d.x + d.width && Y >= d.y && Y < d.y + d.height) hit = &d;
    if (!hit) {
        if (!clamp) return false;
        for (const auto &d : shown)
            if (d.id == clampDisplay) hit = &d;
        if (!hit) hit = &shown.front();
    }
    if (hit->width <= 0 || hit->height <= 0) return false;
    m.display_id = hit->id;
    m.x = (uint64_t)std::clamp((int)std::floor(X - hit->x), 0, hit->width - 1);
    m.y = (uint64_t)std::clamp((int)std::floor(Y - hit->y), 0, hit->height - 1);
    return true;
}

void ViewWindow::renderLoop() {
    while (!stop_) {
        WaitForSingleObject(dirty_, 250);
        if (stop_) break;
        RECT cr;
        GetClientRect(hwnd_, &cr);
        if (cr.right <= 0 || cr.bottom <= 0) continue; // minimized: nothing to draw into
        std::string err;
        if (resized_.exchange(false)) {
            std::lock_guard d(view_.drawMu);
            renderer_.Resize(err);
        }
        renderer_.WaitReady(); // until the swap chain takes a frame: then the newest pictures
        std::vector<RemoteDisplay> shown;
        ViewScale scale;
        double fx, fy;
        {
            std::lock_guard lock(mu_);
            shown = shown_;
            scale = scale_;
            fx = fx_;
            fy = fy_;
        }
        std::vector<Picture> pics, fresh;
        std::string drawErr;
        {
            std::lock_guard lock(view_.mu_);
            for (const auto &d : shown) {
                auto it = view_.pictures_.find(d.id);
                if (it == view_.pictures_.end() || !it->second.p.frame.tex) continue;
                pics.push_back(it->second.p);
                if (!it->second.drawn) {
                    it->second.drawn = true;
                    fresh.push_back(it->second.p);
                }
            }
        }
        {
            std::lock_guard d(view_.drawMu);
            int w = 0, h = 0;
            if (!renderer_.BeginFrame(w, h, err)) continue;
            const ViewLayout L = layout(w, h, shown, scale, fx, fy);
            for (const auto &p : pics) {
                const RemoteDisplay *disp = nullptr;
                for (const auto &x : shown)
                    if (x.id == p.displayId) disp = &x;
                if (!disp || p.width <= 0 || p.height <= 0) continue;
                // The display's rectangle in the window, and the part of it inside the window.
                const double l = disp->x * L.scale + L.tx, t = disp->y * L.scale + L.ty;
                const double r = (disp->x + disp->width) * L.scale + L.tx, b = (disp->y + disp->height) * L.scale + L.ty;
                RECT dst{(LONG)std::lround(l), (LONG)std::lround(t), (LONG)std::lround(r), (LONG)std::lround(b)};
                RECT vis{std::max<LONG>(dst.left, 0), std::max<LONG>(dst.top, 0), std::min<LONG>(dst.right, w), std::min<LONG>(dst.bottom, h)};
                if (vis.right <= vis.left || vis.bottom <= vis.top) continue;
                const double kx = p.width / std::max(1.0, r - l), ky = p.height / std::max(1.0, b - t);
                RECT src{(LONG)std::lround((vis.left - l) * kx), (LONG)std::lround((vis.top - t) * ky), (LONG)std::lround((vis.right - l) * kx),
                         (LONG)std::lround((vis.bottom - t) * ky)};
                if (!renderer_.DrawPicture(p.frame.tex.Get(), p.frame.slice, src, vis, err) && drawErr.empty()) drawErr = err;
            }
            renderer_.Present();
        }
        const uint64_t shownUs = NowUs();
        std::lock_guard lock(view_.mu_);
        if (view_.rx_) {
            if (!drawErr.empty()) view_.rx_->DrawFailed(drawErr); // black otherwise, and nobody would know
            for (const auto &p : fresh) view_.rx_->RecordShown(p, shownUs);
        }
    }
}

} // namespace qr
