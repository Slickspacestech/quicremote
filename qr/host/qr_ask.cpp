// Ask first: the prompt on the PC. SPDX-License-Identifier: AGPL-3.0-or-later
#include "qr_ask.h"

#include <windows.h>

#include <wtsapi32.h>

#include <atomic>
#include <mutex>
#include <thread>

#include "qr_brand.h"
#include "qr_wire.h"

namespace qr {
namespace {

constexpr UINT_PTR kTimer = 1;
constexpr int kCountdownId = 1, kAllowId = 101, kDenyId = 102;
constexpr wchar_t kClass[] = L"QuicRemoteAsk";
// Layout at 96 DPI: the brand's strip, its header (logo or name), then the question.
constexpr int kStrip = 5, kLeft = 22, kWidth = 480, kHeaderTop = 14, kHeaderH = 32, kHeight = 236;

struct State {
    std::wstring who; // "Jordan Tech from Example IT"
    uint64_t perms = 0;
    int timeoutS = 45, left = 45;
    std::function<void(AskAnswer, const std::string &)> done;
    std::function<void(int)> tick;
    std::atomic<bool> answered{false}; // done called, or the handle dropped: never again
    std::atomic<DWORD> tid{0};
    HANDLE ready = nullptr;
    HWND hwnd = nullptr, countdown = nullptr;
    HFONT font = nullptr, bold = nullptr, header = nullptr;
    std::shared_ptr<const Brand> brand;
    std::unique_ptr<BrandLogo> logo;
};

std::wstring countdownText(int left) {
    return L"If nobody answers, the session is refused in " + std::to_wstring(left) + L" s.";
}

// Once: the window goes, then the answer. From the prompt's thread only.
void finish(State *st, AskAnswer a, const std::string &why) {
    if (st->answered.exchange(true)) return;
    if (st->hwnd) DestroyWindow(st->hwnd);
    if (st->done) st->done(a, why);
}

LRESULT CALLBACK WndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE)
        SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)reinterpret_cast<CREATESTRUCTW *>(lp)->lpCreateParams);
    auto *st = reinterpret_cast<State *>(GetWindowLongPtrW(h, GWLP_USERDATA));
    switch (msg) {
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE; // a click answers without taking the keyboard from what the user was doing
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        if (st && st->brand) {
            const UINT dpi = GetDpiForWindow(h);
            auto px = [dpi](int v) { return MulDiv(v, (int)dpi, 96); };
            RECT client;
            GetClientRect(h, &client);
            DrawBrandStrip(dc, client, *st->brand, px(kStrip));
            const RECT head{px(kLeft), px(kHeaderTop), client.right - px(20), px(kHeaderTop + kHeaderH)};
            DrawBrandHeader(dc, head, *st->brand, st->logo.get(), st->header);
        }
        EndPaint(h, &ps);
        return 0;
    }
    case WM_CTLCOLORSTATIC: {
        HDC dc = (HDC)wp;
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, GetSysColor(GetDlgCtrlID((HWND)lp) == kCountdownId ? COLOR_GRAYTEXT : COLOR_WINDOWTEXT));
        return (LRESULT)GetSysColorBrush(COLOR_WINDOW);
    }
    case WM_COMMAND:
        if (!st) break;
        if (LOWORD(wp) == kAllowId) finish(st, AskAnswer::Allowed, "");
        else if (LOWORD(wp) == kDenyId) finish(st, AskAnswer::Denied, "the person at the PC didn't allow the session");
        return 0;
    case WM_CLOSE:
        if (st) finish(st, AskAnswer::Denied, "the person at the PC closed the prompt");
        return 0;
    case WM_WTSSESSION_CHANGE:
        // Locked or signed out while asking (the user walked away): nobody may answer at the lock screen.
        if (st && (wp == WTS_SESSION_LOCK || wp == WTS_SESSION_LOGOFF || wp == WTS_CONSOLE_DISCONNECT ||
                   wp == WTS_REMOTE_DISCONNECT))
            finish(st, AskAnswer::Denied, "the PC was locked before anyone answered");
        return 0;
    case WM_TIMER:
        if (st && wp == kTimer) {
            std::string why;
            if (!CanAsk(why)) { // the same, should the notification not come
                finish(st, AskAnswer::Denied, why);
            } else if (--st->left <= 0) {
                finish(st, AskAnswer::NoAnswer, "nobody at the PC answered within " + std::to_string(st->timeoutS) + " s");
            } else {
                SetWindowTextW(st->countdown, countdownText(st->left).c_str());
                if (st->tick) st->tick(st->left);
            }
        }
        return 0;
    case WM_DESTROY:
        KillTimer(h, kTimer);
        WTSUnRegisterSessionNotification(h);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

HWND createPrompt(State *st) {
    HINSTANCE inst = GetModuleHandleW(nullptr);
    static std::once_flag registered;
    std::call_once(registered, [inst] {
        WNDCLASSEXW wc{sizeof wc};
        wc.lpfnWndProc = WndProc;
        wc.hInstance = inst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hIcon = LoadIconW(nullptr, IDI_INFORMATION);
        wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
        wc.lpszClassName = kClass;
        RegisterClassExW(&wc);
    });
    MONITORINFO mi{sizeof mi};
    GetMonitorInfoW(MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY), &mi);
    const DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU;
    const DWORD ex = WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_APPWINDOW | WS_EX_DLGMODALFRAME;
    st->brand = CurrentBrand();
    const std::wstring caption = BrandTitle(*st->brand) + L": a technician wants to connect";
    HWND h = CreateWindowExW(ex, kClass, caption.c_str(), style, mi.rcWork.left + 100, mi.rcWork.top + 100, 100, 100, nullptr,
                             nullptr, inst, st);
    if (!h) return nullptr;
    st->hwnd = h;
    const UINT dpi = GetDpiForWindow(h);
    auto px = [dpi](int v) { return MulDiv(v, (int)dpi, 96); };
    RECT r{0, 0, px(kWidth), px(kHeight)};
    AdjustWindowRectExForDpi(&r, style, FALSE, ex, dpi);
    const int w = r.right - r.left, ht = r.bottom - r.top;
    SetWindowPos(h, HWND_TOPMOST, (mi.rcWork.left + mi.rcWork.right - w) / 2, (mi.rcWork.top + mi.rcWork.bottom - ht) / 2, w,
                 ht, SWP_NOACTIVATE);

    NONCLIENTMETRICSW ncm{sizeof ncm};
    SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof ncm, &ncm, 0, dpi);
    st->font = CreateFontIndirectW(&ncm.lfMessageFont);
    LOGFONTW big = ncm.lfMessageFont;
    big.lfHeight = big.lfHeight * 4 / 3;
    big.lfWeight = FW_SEMIBOLD;
    st->bold = CreateFontIndirectW(&big);
    LOGFONTW head = ncm.lfMessageFont;
    head.lfHeight = head.lfHeight * 3 / 2;
    head.lfWeight = FW_SEMIBOLD;
    st->header = CreateFontIndirectW(&head);
    st->logo = LoadBrandLogo(st->brand->logoPath, px(kWidth - kLeft - 20), px(kHeaderH));

    auto child = [&](const wchar_t *cls, const std::wstring &text, DWORD extra, int x, int y, int cx, int cy, int id, HFONT f) {
        HWND c = CreateWindowExW(0, cls, text.c_str(), WS_CHILD | WS_VISIBLE | extra, px(x), px(y), px(cx), px(cy), h,
                                 (HMENU)(INT_PTR)id, inst, nullptr);
        SendMessageW(c, WM_SETFONT, (WPARAM)f, TRUE);
        return c;
    };
    std::wstring title = st->who + L" wants to connect to this PC";
    std::wstring body = (st->perms & QR_PERM_CONTROL) ? L"They will see the screen and can use the mouse and keyboard."
                                                      : L"They will see the screen.";
    if (st->perms & QR_PERM_FILES) body += L" Files can be copied to and from this PC.";
    const int textW = kWidth - kLeft - 20, top = kHeaderTop + kHeaderH + 10;
    child(L"STATIC", title, SS_LEFT | SS_NOPREFIX | SS_ENDELLIPSIS, kLeft, top, textW, 30, 0, st->bold);
    child(L"STATIC", body, SS_LEFT | SS_NOPREFIX, kLeft, top + 38, textW, 44, 0, st->font);
    st->countdown = child(L"STATIC", countdownText(st->left), SS_LEFT | SS_NOPREFIX, kLeft, top + 88, textW, 22, kCountdownId, st->font);
    // No default button: Enter or Space can't answer.
    child(L"BUTTON", L"Allow", BS_PUSHBUTTON, kWidth - 20 - 100 - 8 - 104, kHeight - 18 - 32, 104, 32, kAllowId, st->font);
    child(L"BUTTON", L"Don't allow", BS_PUSHBUTTON, kWidth - 20 - 100, kHeight - 18 - 32, 100, 32, kDenyId, st->font);

    WTSRegisterSessionNotification(h, NOTIFY_FOR_THIS_SESSION);
    SetTimer(h, kTimer, 1000, nullptr);
    ShowWindow(h, SW_SHOWNOACTIVATE);
    FLASHWINFO fi{sizeof fi, h, FLASHW_TRAY | FLASHW_TIMERNOFG, 0, 0};
    FlashWindowEx(&fi);
    return h;
}

void run(std::shared_ptr<State> st) {
    MSG msg;
    PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE); // the thread's queue, for the handle's WM_QUIT
    st->tid = GetCurrentThreadId();
    HWND h = createPrompt(st.get());
    const DWORD err = h ? 0 : GetLastError();
    SetEvent(st->ready);
    if (!h) {
        finish(st.get(), AskAnswer::Failed, "the prompt couldn't be shown on the PC (error " + std::to_string(err) + ")");
    } else {
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (IsWindow(h)) DestroyWindow(h);
    }
    st->logo.reset();
    if (st->font) DeleteObject(st->font);
    if (st->bold) DeleteObject(st->bold);
    if (st->header) DeleteObject(st->header);
}

class AskPrompt {
public:
    explicit AskPrompt(std::shared_ptr<State> st) : st_(std::move(st)) {
        st_->ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        thread_ = std::thread(run, st_);
        WaitForSingleObject(st_->ready, INFINITE); // set once the window is up (or failed)
        CloseHandle(st_->ready);
        st_->ready = nullptr;
    }
    ~AskPrompt() {
        st_->answered = true; // done never runs from now on (one already running finishes first)
        if (DWORD tid = st_->tid) PostThreadMessageW(tid, WM_QUIT, 0, 0);
        if (thread_.joinable()) {
            // Dropped from done itself: the thread holds the state, so it may run on alone.
            if (thread_.get_id() == std::this_thread::get_id()) thread_.detach();
            else thread_.join();
        }
    }

private:
    std::shared_ptr<State> st_;
    std::thread thread_;
};

} // namespace

bool CanAsk(std::string &why) {
    DWORD sid = 0;
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &sid) || sid == 0)
        return why = "the host isn't running in the PC's session, so nobody can be asked", false;
    LPWSTR buf = nullptr;
    DWORD bytes = 0;
    if (!WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, sid, WTSSessionInfoEx, &buf, &bytes) || !buf)
        return why = "the PC's session couldn't be read, so nobody can be asked", false;
    const auto *info = reinterpret_cast<const WTSINFOEXW *>(buf);
    bool ok = true;
    if (info->Level != 1) {
        why = "the PC's session couldn't be read, so nobody can be asked";
        ok = false;
    } else if (!info->Data.WTSInfoExLevel1.UserName[0]) {
        why = "nobody is signed in at the PC to ask";
        ok = false;
    } else if (info->Data.WTSInfoExLevel1.SessionFlags == WTS_SESSIONSTATE_LOCK) {
        why = "the PC is locked: its user has to unlock it, then connect again";
        ok = false;
    }
    WTSFreeMemory(buf);
    return ok;
}

std::shared_ptr<void> AskUser(const std::string &tech, const std::string &org, uint64_t perms, int timeoutS,
                              std::function<void(AskAnswer, const std::string &why)> done, std::function<void(int left)> tick) {
    auto st = std::make_shared<State>();
    st->who = WhoText(tech, org);
    st->perms = perms;
    st->timeoutS = st->left = timeoutS > 0 ? timeoutS : 45;
    st->done = std::move(done);
    st->tick = std::move(tick);
    return std::shared_ptr<void>(new AskPrompt(std::move(st)), [](void *p) { delete static_cast<AskPrompt *>(p); });
}

} // namespace qr
