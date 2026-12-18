// While technicians are connected: a notice on the PC's screen. SPDX-License-Identifier: AGPL-3.0-or-later
#include "qr_notice.h"

#include <windows.h>

#include "qr_brand.h"

#include <atomic>
#include <cstdio>
#include <mutex>
#include <thread>

namespace qr {
namespace {

constexpr wchar_t kClass[] = L"QuicRemoteNotice";
constexpr int kTitleId = 1, kDetailId = 2, kEndId = 101;
constexpr UINT kRefresh = WM_APP + 1;
// Layout at 96 DPI: the brand's strip, its header (logo or name), then what the notice says.
constexpr int kStrip = 5, kLeft = 18, kWidth = 372, kHeaderTop = 10, kHeaderH = 32, kHeight = 150;

std::wstring Name(const NoticeEntry &e) { return e.ownUser ? OwnUserText(e.tech) : WhoText(e.tech, e.org); }

} // namespace

std::wstring SessionNotice::Title(const std::vector<NoticeEntry> &entries) {
    if (entries.empty()) return L"";
    if (entries.size() == 1)
        return Name(entries[0]) + (entries[0].ownUser ? L" is using this PC remotely" : L" is connected to this PC");
    bool users = false;
    for (const auto &e : entries) users = users || e.ownUser;
    return std::to_wstring(entries.size()) + (users ? L" people are connected to this PC" : L" technicians are connected to this PC");
}

std::wstring SessionNotice::Detail(const std::vector<NoticeEntry> &entries) {
    if (entries.empty()) return L"";
    bool control = false;
    for (const auto &e : entries) control = control || e.control;
    std::wstring what = control ? L"They can see the screen and use the mouse and keyboard." : L"They can see the screen.";
    if (entries.size() == 1) return what;
    std::wstring names;
    for (size_t i = 0; i < entries.size(); i++) names += (i ? L", " : L"") + Name(entries[i]);
    return names + L". " + what;
}

struct SessionNotice::Impl {
    std::function<void()> onEnd;
    std::mutex mu;
    std::vector<NoticeEntry> entries; // under mu: what to show
    bool hidden = false;
    uint64_t brandAsked = 0;          // under mu: the brand version Update last saw
    bool posted = false; // a refresh is on its way
    std::vector<NoticeEntry> shown;   // the window thread's: what it shows
    bool visible = false;
    std::atomic<DWORD> tid{0};
    std::thread thread;
    HANDLE ready = nullptr;
    HWND hwnd = nullptr, title = nullptr, detail = nullptr, end = nullptr;
    HFONT font = nullptr, bold = nullptr, header = nullptr;
    std::shared_ptr<const Brand> brand = std::make_shared<Brand>(); // the window thread's: what it shows
    std::unique_ptr<BrandLogo> logo;
    uint64_t brandShown = 0;
    bool placed = false; // put in the corner once; after that the user may move it
    DWORD error = 0;     // why the window couldn't be made

    static LRESULT CALLBACK WndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_NCCREATE)
            SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)reinterpret_cast<CREATESTRUCTW *>(lp)->lpCreateParams);
        auto *p = reinterpret_cast<Impl *>(GetWindowLongPtrW(h, GWLP_USERDATA));
        switch (msg) {
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(h, &ps);
            if (p) p->paint(dc);
            EndPaint(h, &ps);
            return 0;
        }
        case WM_CTLCOLORSTATIC: {
            HDC dc = (HDC)wp;
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, GetSysColor(COLOR_WINDOWTEXT));
            return (LRESULT)GetSysColorBrush(COLOR_WINDOW);
        }
        case WM_COMMAND:
            if (p && LOWORD(wp) == kEndId) {
                EnableWindow(p->end, FALSE);
                SetWindowTextW(p->end, L"Ending...");
                if (p->onEnd) p->onEnd();
            }
            return 0;
        case WM_CLOSE:
            return 0; // no closing it: End is the way
        case kRefresh:
            if (p) p->refresh();
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        }
        return DefWindowProcW(h, msg, wp, lp);
    }

    bool create() {
        HINSTANCE inst = GetModuleHandleW(nullptr);
        static std::once_flag registered;
        std::call_once(registered, [inst] {
            WNDCLASSEXW wc{sizeof wc};
            wc.lpfnWndProc = WndProc;
            wc.hInstance = inst;
            wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
            wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
            wc.lpszClassName = kClass;
            RegisterClassExW(&wc);
        });
        // A caption to drag it by, no buttons; no taskbar button; never activated.
        const DWORD style = WS_POPUP | WS_CAPTION | WS_BORDER;
        const DWORD ex = WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW;
        hwnd = CreateWindowExW(ex, kClass, BrandTitle(*brand).c_str(), style, 0, 0, 100, 100, nullptr, nullptr, inst, this);
        if (!hwnd) return false;
        const UINT dpi = GetDpiForWindow(hwnd);
        auto px = [dpi](int v) { return MulDiv(v, (int)dpi, 96); };
        NONCLIENTMETRICSW ncm{sizeof ncm};
        SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof ncm, &ncm, 0, dpi);
        font = CreateFontIndirectW(&ncm.lfMessageFont);
        LOGFONTW big = ncm.lfMessageFont;
        big.lfWeight = FW_SEMIBOLD;
        bold = CreateFontIndirectW(&big);
        LOGFONTW head = ncm.lfMessageFont;
        head.lfHeight = head.lfHeight * 3 / 2;
        head.lfWeight = FW_SEMIBOLD;
        header = CreateFontIndirectW(&head);
        auto child = [&](const wchar_t *cls, DWORD extra, int x, int y, int cx, int cy, int id, HFONT f) {
            HWND c = CreateWindowExW(0, cls, L"", WS_CHILD | WS_VISIBLE | extra, px(x), px(y), px(cx), px(cy), hwnd,
                                     (HMENU)(INT_PTR)id, inst, nullptr);
            SendMessageW(c, WM_SETFONT, (WPARAM)f, TRUE);
            return c;
        };
        const int textW = kWidth - kLeft - 14;
        title = child(L"STATIC", SS_LEFT | SS_NOPREFIX | SS_ENDELLIPSIS, kLeft, kHeaderTop + kHeaderH + 8, textW, 20, kTitleId, bold);
        detail = child(L"STATIC", SS_LEFT | SS_NOPREFIX, kLeft, kHeaderTop + kHeaderH + 30, textW, 36, kDetailId, font);
        // Not a default button: Enter or Space can't press it.
        end = child(L"BUTTON", BS_PUSHBUTTON, kWidth - 14 - 110, kHeight - 10 - 28, 110, 28, kEndId, font);
        SetWindowTextW(end, L"End session");
        RECT r{0, 0, px(kWidth), px(kHeight)};
        AdjustWindowRectExForDpi(&r, style, FALSE, ex, dpi);
        SetWindowPos(hwnd, nullptr, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        return true;
    }

    int scale(int v) const { return MulDiv(v, (int)GetDpiForWindow(hwnd), 96); }

    void paint(HDC dc) {
        RECT client;
        GetClientRect(hwnd, &client);
        DrawBrandStrip(dc, client, *brand, scale(kStrip));
        const RECT head{scale(kLeft), scale(kHeaderTop), client.right - scale(14), scale(kHeaderTop + kHeaderH)};
        DrawBrandHeader(dc, head, *brand, logo.get(), header);
    }

    // A new brand (configure): the title bar, the logo and the strip follow.
    void applyBrand() {
        const uint64_t v = BrandVersion();
        if (v == brandShown) return;
        brandShown = v;
        brand = CurrentBrand();
        logo = LoadBrandLogo(brand->logoPath, scale(kWidth - kLeft - 14), scale(kHeaderH));
        SetWindowTextW(hwnd, BrandTitle(*brand).c_str());
        InvalidateRect(hwnd, nullptr, TRUE);
    }

    void refresh() {
        applyBrand();
        std::vector<NoticeEntry> want;
        bool hide;
        {
            std::lock_guard lock(mu);
            want = entries;
            hide = hidden;
            posted = false;
        }
        if (want.empty() || hide) {
            if (visible) ShowWindow(hwnd, SW_HIDE);
            visible = false;
            if (want.empty()) { // the next session starts with a working button
                EnableWindow(end, TRUE);
                SetWindowTextW(end, L"End session");
            }
            shown = want;
            return;
        }
        if (want != shown) {
            SetWindowTextW(title, SessionNotice::Title(want).c_str());
            SetWindowTextW(detail, SessionNotice::Detail(want).c_str());
            shown = want;
        }
        if (!placed) {
            MONITORINFO mi{sizeof mi};
            GetMonitorInfoW(MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY), &mi);
            RECT wr;
            GetWindowRect(hwnd, &wr);
            const int margin = MulDiv(12, (int)GetDpiForWindow(hwnd), 96);
            SetWindowPos(hwnd, nullptr, mi.rcWork.right - (wr.right - wr.left) - margin, mi.rcWork.bottom - (wr.bottom - wr.top) - margin, 0,
                         0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
            placed = true;
        }
        if (!visible) ShowWindow(hwnd, SW_SHOWNOACTIVATE);
        SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        visible = true;
    }

    void run() {
        MSG msg;
        PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE); // the queue, for WM_QUIT
        tid = GetCurrentThreadId();
        const bool ok = create();
        if (!ok) error = GetLastError();
        SetEvent(ready);
        if (ok) {
            while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            if (IsWindow(hwnd)) DestroyWindow(hwnd);
        }
        logo.reset();
        if (font) DeleteObject(font);
        if (bold) DeleteObject(bold);
        if (header) DeleteObject(header);
    }
};

SessionNotice::SessionNotice(std::function<void()> onEnd) : p_(std::make_shared<Impl>()) { p_->onEnd = std::move(onEnd); }

SessionNotice::~SessionNotice() {
    if (DWORD tid = p_->tid) PostThreadMessageW(tid, WM_QUIT, 0, 0);
    if (p_->thread.joinable()) p_->thread.join();
}

// Called from one thread (the host's main loop), as the destructor is.
void SessionNotice::Update(const std::vector<NoticeEntry> &entries, bool hidden) {
    const bool started = p_->thread.joinable();
    const uint64_t brand = BrandVersion();
    {
        std::lock_guard lock(p_->mu);
        if (entries == p_->entries && hidden == p_->hidden && brand == p_->brandAsked) return;
        p_->entries = entries;
        p_->hidden = hidden;
        p_->brandAsked = brand;
        if (!started && entries.empty()) return; // nothing to show yet
        if (p_->posted) return;                  // the refresh on its way reads the new state
        p_->posted = true;
    }
    if (!started) { // the window thread starts with the first technician
        p_->ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        Impl *raw = p_.get();
        p_->thread = std::thread([raw] { raw->run(); });
        WaitForSingleObject(p_->ready, INFINITE);
        CloseHandle(p_->ready);
        p_->ready = nullptr;
        if (!p_->hwnd) {
            std::printf("session notice: couldn't be shown on the PC (error %lu)\n", (unsigned long)p_->error);
            std::fflush(stdout);
        }
    }
    if (!p_->hwnd || !PostMessageW(p_->hwnd, kRefresh, 0, 0)) {
        std::lock_guard lock(p_->mu);
        p_->posted = false;
    }
}

} // namespace qr
