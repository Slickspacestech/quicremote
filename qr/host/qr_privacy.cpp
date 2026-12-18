// Privacy mode for the QuicRemote host. SPDX-License-Identifier: AGPL-3.0-or-later
#include "qr_privacy.h"

#include "qr_brand.h"
#include "qr_escape.h"

#include <wtsapi32.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <future>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif

namespace qr {
namespace {

constexpr wchar_t kClass[] = L"QuicRemotePrivacy";
constexpr UINT_PTR kTimer = 1;
constexpr UINT kRedraw = WM_APP + 1; // to the privacy thread: who holds it changed

std::mutex g_mu;
int g_holds = 0;
std::thread g_thread;
DWORD g_threadId = 0;
std::atomic<bool> g_on{false};
std::atomic<uint64_t> g_blockedKeys{0}, g_blockedMouse{0};
// Ctrl+Alt+Delete at the PC (qr_escape.h): the watch is the privacy thread's (its hook and timer).
EscapeWatch g_escapeWatch;
std::mutex g_escapeMu;
std::function<void()> g_escape; // under g_escapeMu
// The privacy thread's: the PC's MSP's brand while the notice is up (read when it starts).
std::shared_ptr<const Brand> g_brand;
std::unique_ptr<BrandLogo> g_logo;
// Who holds it, for what the notice says.
std::mutex g_whoMu;
int g_techHolds = 0;              // under g_whoMu
std::vector<std::string> g_users; // under g_whoMu: the PC's own users' holds, their names

bool OurInput(DWORD flags, DWORD injectedFlag, ULONG_PTR extra) { return (flags & injectedFlag) && extra == kInjectedTag; }

uint64_t NowMs() { return GetTickCount64(); }

// The person at the PC pressed Ctrl+Alt+Delete: every session ends (the host's escape).
void Escape(const char *how) {
    std::printf("privacy: Ctrl+Alt+Delete at the PC (%s): ending the sessions\n", how);
    std::fflush(stdout);
    std::function<void()> fn;
    {
        std::lock_guard lock(g_escapeMu);
        fn = g_escape;
    }
    if (fn) fn();
}

LRESULT CALLBACK KeyboardHook(int code, WPARAM w, LPARAM l) {
    if (code == HC_ACTION) {
        const auto *k = reinterpret_cast<const KBDLLHOOKSTRUCT *>(l);
        if (!OurInput(k->flags, LLKHF_INJECTED, k->dwExtraInfo)) {
            g_blockedKeys++;
            if (g_escapeWatch.Key(k->vkCode, !(k->flags & LLKHF_UP), NowMs())) Escape("the hook saw it");
            return 1;
        }
    }
    return CallNextHookEx(nullptr, code, w, l);
}

// Is the input desktop a secure one (Ctrl+Alt+Delete's, UAC's, the lock screen's), not the
// user's own? A host that isn't SYSTEM can't open the secure desktop: that counts as secure.
bool SecureDesktopUp() {
    HDESK d = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    if (!d) return true;
    wchar_t name[64]{};
    DWORD n = 0;
    const bool ok = GetUserObjectInformationW(d, UOI_NAME, name, sizeof name - sizeof name[0], &n) != FALSE;
    CloseDesktop(d);
    return ok && _wcsicmp(name, L"Default") != 0;
}

LRESULT CALLBACK MouseHook(int code, WPARAM w, LPARAM l) {
    if (code == HC_ACTION) {
        const auto *m = reinterpret_cast<const MSLLHOOKSTRUCT *>(l);
        if (!OurInput(m->flags, LLMHF_INJECTED, m->dwExtraInfo)) {
            g_blockedMouse++;
            return 1;
        }
    }
    return CallNextHookEx(nullptr, code, w, l);
}

// Windows' own build number (GetVersionEx lies to programs without a manifest entry).
DWORD WindowsBuild() {
    using RtlGetVersionFn = LONG(WINAPI *)(OSVERSIONINFOW *);
    auto fn = reinterpret_cast<RtlGetVersionFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion"));
    OSVERSIONINFOW v{sizeof v};
    return fn && fn(&v) == 0 ? v.dwBuildNumber : 0;
}

RECT VirtualScreen() {
    const int x = GetSystemMetrics(SM_XVIRTUALSCREEN), y = GetSystemMetrics(SM_YVIRTUALSCREEN);
    return RECT{x, y, x + GetSystemMetrics(SM_CXVIRTUALSCREEN), y + GetSystemMetrics(SM_CYVIRTUALSCREEN)};
}

// Over every display, above other top-most windows (re-asserted: a program that makes itself
// top-most afterwards would otherwise show above the notice).
void Place(HWND hwnd) {
    const RECT r = VirtualScreen();
    SetWindowPos(hwnd, HWND_TOPMOST, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

struct PaintCtx {
    HDC dc;
    POINT origin; // the window's top-left in screen coordinates
};

BOOL CALLBACK PaintMonitor(HMONITOR, HDC, LPRECT screen, LPARAM p) {
    const auto *c = reinterpret_cast<const PaintCtx *>(p);
    RECT r = *screen;
    OffsetRect(&r, -c->origin.x, -c->origin.y);
    const int h = r.bottom - r.top;
    HFONT big = CreateFontW(-std::max(18, h / 24), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                            CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    HFONT small = CreateFontW(-std::max(14, h / 48), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                              CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    std::wstring title;
    {
        std::lock_guard lock(g_whoMu);
        title = PrivacyTitle(g_brand ? g_brand->name : std::wstring(), g_techHolds > 0 || g_users.empty(),
                             g_users.empty() ? std::string() : g_users.front());
    }
    static const wchar_t body[] = L"The screen, keyboard and mouse come back when they finish.";
    std::wstring hint;
    {
        std::lock_guard lock(g_whoMu);
        hint = PrivacyEscapeHint(g_techHolds > 0 || g_users.empty());
    }
    SetBkMode(c->dc, TRANSPARENT);
    RECT top = r, bottom = r;
    top.bottom = r.top + h / 2;
    bottom.top = r.top + h / 2 + h / 60;
    RECT last = bottom; // the hint, a line under the body
    HGDIOBJ old = SelectObject(c->dc, big);
    SetTextColor(c->dc, RGB(220, 220, 220));
    RECT measure = top;
    DrawTextW(c->dc, title.c_str(), -1, &measure, DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
    top.top = top.bottom - (measure.bottom - measure.top);
    DrawTextW(c->dc, title.c_str(), -1, &top, DT_CENTER | DT_SINGLELINE | DT_NOPREFIX);
    // The MSP's logo above, on a light panel (logos are made for white pages, not this black).
    if (g_logo && g_logo->bmp) {
        const int pad = std::max(12, h / 90), gap = std::max(16, h / 30);
        const int cx = (r.left + r.right) / 2, panelW = g_logo->w + 2 * pad, panelH = g_logo->h + 2 * pad;
        RECT panel{cx - panelW / 2, top.top - gap - panelH, cx - panelW / 2 + panelW, top.top - gap};
        if (panel.top > r.top) {
            HBRUSH light = CreateSolidBrush(RGB(245, 245, 245));
            FillRect(c->dc, &panel, light);
            DeleteObject(light);
            DrawLogo(c->dc, *g_logo, panel.left + pad, panel.top + pad);
        }
    }
    if (g_brand && g_brand->hasColor) { // the brand's colour as a rule between the two lines
        const int w = std::min<int>(r.right - r.left, (int)(measure.right - measure.left)) / 3, t = std::max(3, h / 300);
        RECT rule{(r.left + r.right) / 2 - w / 2, r.top + h / 2 + h / 240, (r.left + r.right) / 2 + w / 2, r.top + h / 2 + h / 240 + t};
        HBRUSH br = CreateSolidBrush(g_brand->color);
        FillRect(c->dc, &rule, br);
        DeleteObject(br);
    }
    SelectObject(c->dc, small);
    SetTextColor(c->dc, RGB(150, 150, 150));
    DrawTextW(c->dc, body, -1, &bottom, DT_CENTER | DT_SINGLELINE | DT_NOPREFIX);
    RECT line = bottom;
    DrawTextW(c->dc, body, -1, &line, DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
    last.top = bottom.top + (line.bottom - line.top) * 3 / 2;
    DrawTextW(c->dc, hint.c_str(), -1, &last, DT_CENTER | DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(c->dc, old);
    DeleteObject(big);
    DeleteObject(small);
    return TRUE;
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM w, LPARAM l) {
    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        RECT client;
        GetClientRect(hwnd, &client);
        FillRect(dc, &client, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
        RECT wr;
        GetWindowRect(hwnd, &wr);
        PaintCtx c{dc, {wr.left, wr.top}};
        EnumDisplayMonitors(nullptr, nullptr, PaintMonitor, reinterpret_cast<LPARAM>(&c));
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_ERASEBKGND: return 1;
    case WM_TIMER:
        Place(hwnd);
        // Ctrl+Alt+Delete whose Delete the hook didn't see: the secure desktop came up after the
        // PC's own Ctrl+Alt.
        if (g_escapeWatch.Desktop(SecureDesktopUp(), NowMs())) Escape("the secure desktop came up");
        return 0;
    case WM_DISPLAYCHANGE:
        Place(hwnd);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_NCHITTEST: return HTTRANSPARENT;
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
    case WM_CLOSE: return 0; // only privacy mode ending closes it
    }
    return DefWindowProcW(hwnd, msg, w, l);
}

// The privacy thread: the window and the hooks live here, and its message loop runs the hooks
// (a hook whose thread doesn't answer within LowLevelHooksTimeout is dropped by Windows).
void Run(std::promise<std::string> *ready) {
    const DWORD build = WindowsBuild();
    if (build && build < 19041) {
        ready->set_value("this PC's Windows is too old for privacy mode (needs Windows 10 2004 or later)");
        return;
    }
    g_brand = CurrentBrand();
    g_logo = LoadBrandLogo(g_brand->logoPath, 420, 140);
    HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{sizeof wc};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kClass;
    RegisterClassExW(&wc); // fails harmlessly when a previous privacy thread registered it
    const RECT r = VirtualScreen();
    HWND hwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED | WS_EX_TRANSPARENT, kClass,
                                L"QuicRemote privacy", WS_POPUP, r.left, r.top, r.right - r.left, r.bottom - r.top, nullptr, nullptr,
                                inst, nullptr);
    if (!hwnd) {
        ready->set_value("cannot make the privacy window (error " + std::to_string(GetLastError()) + ")");
        return;
    }
    SetLayeredWindowAttributes(hwnd, 0, 254, LWA_ALPHA);
    if (!SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE)) {
        const DWORD e = GetLastError();
        DestroyWindow(hwnd);
        ready->set_value("Windows refused to leave the privacy window out of the picture (error " + std::to_string(e) + ")");
        return;
    }
    HHOOK kb = SetWindowsHookExW(WH_KEYBOARD_LL, KeyboardHook, inst, 0);
    HHOOK mouse = SetWindowsHookExW(WH_MOUSE_LL, MouseHook, inst, 0);
    if (!kb || !mouse) {
        const DWORD e = GetLastError();
        if (kb) UnhookWindowsHookEx(kb);
        if (mouse) UnhookWindowsHookEx(mouse);
        DestroyWindow(hwnd);
        ready->set_value("cannot block the PC's keyboard and mouse (error " + std::to_string(e) + ")");
        return;
    }
    Place(hwnd);
    g_escapeWatch = EscapeWatch();
    g_escapeWatch.Desktop(SecureDesktopUp(), NowMs()); // where it starts, so only a change counts
    SetTimer(hwnd, kTimer, 250, nullptr);
    g_on = true;
    ready->set_value(std::string());
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!msg.hwnd && msg.message == kRedraw) {
            InvalidateRect(hwnd, nullptr, FALSE);
            continue;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    g_on = false;
    g_logo.reset();
    KillTimer(hwnd, kTimer);
    UnhookWindowsHookEx(kb);
    UnhookWindowsHookEx(mouse);
    DestroyWindow(hwnd);
}

void Release() {
    std::thread t;
    {
        std::lock_guard lock(g_mu);
        if (--g_holds > 0) return;
        PostThreadMessageW(g_threadId, WM_QUIT, 0, 0);
        t = std::move(g_thread);
    }
    if (t.joinable()) t.join();
    std::printf("privacy: off (%llu of the PC's own key events and %llu mouse events blocked)\n",
                (unsigned long long)g_blockedKeys.exchange(0), (unsigned long long)g_blockedMouse.exchange(0));
    std::fflush(stdout);
}

// Who holds it changed: the notice says so (when it is up).
void Redraw() {
    std::lock_guard lock(g_mu);
    if (g_holds > 0 && g_threadId) PostThreadMessageW(g_threadId, kRedraw, 0, 0);
}

void Who(bool ownUser, const std::string &name, bool add) {
    {
        std::lock_guard lock(g_whoMu);
        if (!ownUser) g_techHolds += add ? 1 : -1;
        else if (add) g_users.push_back(name);
        else if (auto it = std::find(g_users.begin(), g_users.end(), name); it != g_users.end()) g_users.erase(it);
    }
    Redraw();
}

std::shared_ptr<void> Hold(std::string &why) {
    std::lock_guard lock(g_mu);
    if (g_holds == 0) {
        std::promise<std::string> ready;
        auto result = ready.get_future();
        g_thread = std::thread(Run, &ready);
        why = result.get();
        if (!why.empty()) {
            g_thread.join();
            std::printf("privacy: refused (%s)\n", why.c_str());
            std::fflush(stdout);
            return nullptr;
        }
        g_threadId = GetThreadId(g_thread.native_handle());
        std::printf("privacy: on (the PC's screens show a notice; its keyboard and mouse are blocked)\n");
        std::fflush(stdout);
    }
    g_holds++;
    static int token;
    return std::shared_ptr<void>(&token, [](void *) { Release(); });
}

} // namespace

std::shared_ptr<void> HoldPrivacy(std::string &why, bool ownUser, const std::string &name) {
    Who(ownUser, name, true); // before the window draws for the first time
    auto hold = Hold(why);
    if (!hold) {
        Who(ownUser, name, false);
        return nullptr;
    }
    return std::shared_ptr<void>(hold.get(), [hold, ownUser, name](void *) mutable {
        Who(ownUser, name, false);
        hold.reset();
    });
}

bool PrivacyOn() { return g_on; }

void SetPrivacyEscape(std::function<void()> escape) {
    std::lock_guard lock(g_escapeMu);
    g_escape = std::move(escape);
}

bool PcLocked() {
    DWORD sid = 0;
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &sid)) return false;
    WTS_CONNECTSTATE_CLASS *state = nullptr;
    DWORD bytes = 0;
    if (WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, sid, WTSConnectState, reinterpret_cast<LPWSTR *>(&state), &bytes) &&
        state) {
        const bool gone = *state != WTSActive;
        WTSFreeMemory(state);
        if (gone) return true; // disconnected: the sign-in screen
    }
    LPWSTR buf = nullptr;
    if (!WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, sid, WTSSessionInfoEx, &buf, &bytes) || !buf) return false;
    const auto *info = reinterpret_cast<const WTSINFOEXW *>(buf);
    const bool locked = info->Level == 1 && (!info->Data.WTSInfoExLevel1.UserName[0] ||
                                             info->Data.WTSInfoExLevel1.SessionFlags == WTS_SESSIONSTATE_LOCK);
    WTSFreeMemory(buf);
    return locked;
}

bool LockPc(std::string &why) {
    if (LockWorkStation()) return true;
    why = "LockWorkStation failed (error " + std::to_string(GetLastError()) + ")";
    return false;
}

bool DisconnectPcSession(std::string &why) {
    if (WTSDisconnectSession(WTS_CURRENT_SERVER_HANDLE, WTS_CURRENT_SESSION, FALSE)) return true;
    why = "WTSDisconnectSession failed (error " + std::to_string(GetLastError()) + ")";
    return false;
}

} // namespace qr
