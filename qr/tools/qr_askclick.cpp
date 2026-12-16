// Tests the Ask-first prompt with nobody at the PC. SPDX-License-Identifier: AGPL-3.0-or-later
//
//   qr_askclick [--wait S] [allow|deny|none]
//
// Waits up to S seconds (default 30) for qr_host's prompt, prints where it is and what it says,
// then clicks Allow or Don't allow with a real mouse click (SendInput at the button's middle),
// the way a person would: the prompt never takes the focus, so this also checks that a click
// still answers it. Run it in the PC user's session, never on a PC someone is using.
#include <windows.h>

#include <cstdio>
#include <cstring>
#include <string>

namespace {

std::string text(HWND h) {
    wchar_t buf[512] = {};
    GetWindowTextW(h, buf, 512);
    char out[1024] = {};
    WideCharToMultiByte(CP_UTF8, 0, buf, -1, out, sizeof out, nullptr, nullptr);
    return out;
}

void clickAt(int x, int y) {
    const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN), vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN), vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    INPUT in[3] = {};
    in[0].type = INPUT_MOUSE;
    in[0].mi.dx = (LONG)(((x - vx) * 65535.0) / (vw - 1));
    in[0].mi.dy = (LONG)(((y - vy) * 65535.0) / (vh - 1));
    in[0].mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
    in[1].type = INPUT_MOUSE;
    in[1].mi.dwFlags = MOUSEEVENTF_LEFTDOWN;
    in[2].type = INPUT_MOUSE;
    in[2].mi.dwFlags = MOUSEEVENTF_LEFTUP;
    SendInput(3, in, sizeof(INPUT));
}

} // namespace

int main(int argc, char **argv) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    int waitS = 30;
    std::string what = "none";
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--wait") && i + 1 < argc) waitS = atoi(argv[++i]);
        else what = argv[i];
    }
    HWND prompt = nullptr;
    for (int i = 0; i < waitS * 10 && !prompt; i++) {
        prompt = FindWindowW(L"QuicRemoteAsk", nullptr);
        if (!prompt) Sleep(100);
    }
    if (!prompt) {
        std::printf("askclick: no prompt within %d s\n", waitS);
        return 1;
    }
    Sleep(500);
    RECT r{};
    GetWindowRect(prompt, &r);
    const LONG_PTR ex = GetWindowLongPtrW(prompt, GWL_EXSTYLE);
    std::printf("askclick: prompt \"%s\" at %ld,%ld %ldx%ld, visible %d, topmost %d, foreground %d\n", text(prompt).c_str(), r.left,
                r.top, r.right - r.left, r.bottom - r.top, IsWindowVisible(prompt) ? 1 : 0, (ex & WS_EX_TOPMOST) ? 1 : 0,
                GetForegroundWindow() == prompt ? 1 : 0);
    HWND button = nullptr;
    for (HWND c = GetWindow(prompt, GW_CHILD); c; c = GetWindow(c, GW_HWNDNEXT)) {
        std::printf("askclick:   \"%s\"\n", text(c).c_str());
        const std::string t = text(c);
        if ((what == "allow" && t == "Allow") || (what == "deny" && t == "Don't allow")) button = c;
    }
    if (what == "none") return 0;
    if (!button) {
        std::printf("askclick: no %s button\n", what.c_str());
        return 2;
    }
    RECT b{};
    GetWindowRect(button, &b);
    const HWND before = GetForegroundWindow();
    clickAt((b.left + b.right) / 2, (b.top + b.bottom) / 2);
    for (int i = 0; i < 30 && IsWindow(prompt); i++) Sleep(100);
    std::printf("askclick: clicked %s; prompt %s; foreground %s\n", what.c_str(), IsWindow(prompt) ? "still there" : "gone",
                GetForegroundWindow() == before ? "unchanged" : "changed");
    return IsWindow(prompt) ? 3 : 0;
}
