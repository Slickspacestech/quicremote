// Input from the technician, put into the PC. SPDX-License-Identifier: AGPL-3.0-or-later
#include "qr_input.h"

#include "qr_privacy.h"
#include "qr_service.h"

#include "media/DesktopSync.h"

#include <algorithm>
#include <chrono>
#include <cstdio>

namespace qr {
namespace {

uint64_t NowMs() { return GetTickCount64(); }

constexpr DWORD kButtonDown[QR_BUTTON_COUNT] = {MOUSEEVENTF_LEFTDOWN, MOUSEEVENTF_MIDDLEDOWN, MOUSEEVENTF_RIGHTDOWN,
                                                 MOUSEEVENTF_XDOWN, MOUSEEVENTF_XDOWN};
constexpr DWORD kButtonUp[QR_BUTTON_COUNT] = {MOUSEEVENTF_LEFTUP, MOUSEEVENTF_MIDDLEUP, MOUSEEVENTF_RIGHTUP, MOUSEEVENTF_XUP,
                                               MOUSEEVENTF_XUP};
constexpr DWORD kButtonData[QR_BUTTON_COUNT] = {0, 0, 0, XBUTTON1, XBUTTON2};
constexpr uint32_t kExtended = 0x100;
constexpr uint64_t kMinTypeIntervalMs = 5;
constexpr uint32_t kScanEnter = 0x1C, kScanTab = 0x0F, kScanSpace = 0x39;
constexpr uint32_t kScanLShift = 0x2A, kScanLCtrl = 0x1D, kScanLAlt = 0x38, kScanRAlt = 0x38 | kExtended;

// The absolute coordinate (0..65535 across the virtual desktop) that Windows turns back into
// pixel p: the middle of the pixel, so it lands there however Windows rounds.
LONG Normalize(LONG p, LONG origin, LONG extent) {
    if (extent <= 1) return 0;
    const long long v = ((2LL * (p - origin) + 1) * 65536) / (2LL * extent);
    return (LONG)std::clamp<long long>(v, 0, 65535);
}

std::mutex g_sasMu;
std::wstring g_sasEvent;

// Follow the input desktop; say when it changes (the sign-in screen, a UAC prompt, and back).
void FollowInputDesktop() {
    if (!tv::syncThreadInputDesktop()) return;
    const std::wstring name = tv::desktopObjectName(GetThreadDesktop(GetCurrentThreadId()));
    std::printf("input: now on the %ls desktop\n", name.empty() ? L"?" : name.c_str());
    std::fflush(stdout);
}

// HKLM\...\Policies\System\SoftwareSASGeneration: 1 = services may send Ctrl+Alt+Del,
// 2 = ease-of-access apps, 3 = both. Absent: neither, and SendSAS does nothing.
DWORD SasPolicy() {
    DWORD v = 0, size = sizeof v;
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Policies\\System", L"SoftwareSASGeneration",
                     RRF_RT_REG_DWORD, nullptr, &v, &size) != ERROR_SUCCESS)
        return 0;
    return v;
}

std::wstring Widen(const uint8_t *p, size_t n) {
    if (!n) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, (const char *)p, (int)n, nullptr, 0);
    std::wstring w((size_t)std::max(len, 0), L'\0');
    if (len > 0) MultiByteToWideChar(CP_UTF8, 0, (const char *)p, (int)n, w.data(), len);
    w.erase(std::remove(w.begin(), w.end(), L'\0'), w.end());
    return w;
}

INPUT ScanInput(uint32_t scan, bool up) {
    INPUT in{};
    in.type = INPUT_KEYBOARD;
    in.ki.wScan = (WORD)(scan & 0xFF);
    in.ki.dwFlags = KEYEVENTF_SCANCODE | ((scan & kExtended) ? KEYEVENTF_EXTENDEDKEY : 0u) | (up ? KEYEVENTF_KEYUP : 0u);
    return in;
}

INPUT VkInput(WORD vk, bool up) {
    INPUT in{};
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = vk;
    in.ki.dwFlags = up ? KEYEVENTF_KEYUP : 0u;
    return in;
}

INPUT UnicodeInput(wchar_t c, bool up) {
    INPUT in{};
    in.type = INPUT_KEYBOARD;
    in.ki.wScan = (WORD)c;
    in.ki.dwFlags = KEYEVENTF_UNICODE | (up ? KEYEVENTF_KEYUP : 0u);
    return in;
}

} // namespace

InputInjector::InputInjector(std::map<uint64_t, RECT> displays, Send send, bool log)
    : displays_(std::move(displays)), send_(std::move(send)), log_(log) {
    thread_ = std::thread([this] { run(); });
}

InputInjector::~InputInjector() {
    {
        std::lock_guard lock(mu_);
        stop_ = true;
    }
    cv_.notify_all();
    thread_.join();
}

void InputInjector::Mouse(const qr_mouse &m) {
    Event e{Event::Mouse};
    e.mouse = m;
    std::lock_guard lock(mu_);
    // A move waiting behind another move replaces it: only where the pointer ends up matters.
    if (m.action == QR_MOUSE_MOVE && !queue_.empty() && queue_.back().kind == Event::Mouse &&
        queue_.back().mouse.action == QR_MOUSE_MOVE) {
        queue_.back() = e;
        return;
    }
    queue_.push_back(e);
    cv_.notify_one();
}

void InputInjector::Key(const qr_key &k) {
    Event e{Event::Key};
    e.key = k;
    std::lock_guard lock(mu_);
    queue_.push_back(e);
    cv_.notify_one();
}

void InputInjector::Sas() {
    std::lock_guard lock(mu_);
    queue_.push_back(Event{Event::Sas});
    cv_.notify_one();
}

void InputInjector::TypeText(uint64_t mode, uint64_t intervalMs, const uint8_t *utf8, size_t len) {
    Event e{Event::Type};
    e.mode = mode;
    e.intervalMs = intervalMs;
    e.text = Widen(utf8, len);
    std::lock_guard lock(mu_);
    queue_.push_back(std::move(e));
    cv_.notify_one();
}

void InputInjector::AbortTyping() {
    // In the queue, not a flag: it then stops the paste it was sent after, never the next one.
    std::lock_guard lock(mu_);
    queue_.push_back(Event{Event::Abort});
    cv_.notify_one();
}

void InputInjector::ReleaseAll() {
    std::lock_guard lock(mu_);
    queue_.push_back(Event{Event::Release});
    cv_.notify_one();
}

void InputInjector::run() {
    FollowInputDesktop();
    lastSyncMs_ = NowMs();
    std::unique_lock lock(mu_);
    for (;;) {
        if (!queue_.empty()) {
            Event e = std::move(queue_.front());
            queue_.pop_front();
            lock.unlock();
            handle(e);
            lock.lock();
            continue;
        }
        if (stop_) break;
        if (typingActive_) {
            const uint64_t now = NowMs();
            if (now >= nextCharMs_) {
                lock.unlock();
                typeNext();
                lock.lock();
            } else {
                cv_.wait_for(lock, std::chrono::milliseconds(nextCharMs_ - now));
            }
        } else {
            cv_.wait(lock);
        }
    }
    lock.unlock();
    if (typingActive_) finishTyping(QR_TYPED_STOPPED);
    releaseAll();
}

void InputInjector::handle(Event &e) {
    switch (e.kind) {
    case Event::Mouse: mouse(e.mouse); break;
    case Event::Key:
        // The technician's own key presses would mix into a paste (a held Shift turns it into
        // capitals); only releases get through while one is typing.
        if (typingActive_ && e.key.down) break;
        key(e.key);
        break;
    case Event::Sas: sas(); break;
    case Event::Release: releaseAll(); break;
    case Event::Abort:
        if (typingActive_) finishTyping(QR_TYPED_STOPPED);
        break;
    case Event::Type:
        if (typingActive_) {
            qr_msg m{};
            m.type = QR_MSG_TYPE_DONE;
            m.u.type_done.status = QR_TYPED_BUSY;
            send_(m);
            break;
        }
        releaseAll(); // a modifier the viewer still holds would turn letters into shortcuts
        typing_ = std::move(e.text);
        typed_ = typedChars_ = 0;
        typeMode_ = e.mode;
        // Under 5 ms a character's steps run together and text boxes garble it (measured in
        // the new Notepad: 5 ms types every character, 0 ms types nonsense).
        typeIntervalMs_ = std::max<uint64_t>(e.intervalMs, kMinTypeIntervalMs);
        nextCharMs_ = NowMs();
        // The layout the PC types with: the one of the window that will receive the keys.
        {
            HWND fg = GetForegroundWindow();
            layout_ = GetKeyboardLayout(fg ? GetWindowThreadProcessId(fg, nullptr) : 0);
        }
        typingActive_ = true;
        if (log_)
            std::printf("input: typing %zu characters as %s, %llu ms apart\n", typing_.size(),
                        typeMode_ == QR_TYPE_KEYCODES ? "key presses" : "Unicode", (unsigned long long)typeIntervalMs_);
        break;
    }
}

bool InputInjector::sendInputs(UINT n, INPUT *in) {
    if (!n) return true;
    for (UINT i = 0; i < n; i++) { // ours: privacy mode's hooks let it through
        if (in[i].type == INPUT_MOUSE) in[i].mi.dwExtraInfo = kInjectedTag;
        else if (in[i].type == INPUT_KEYBOARD) in[i].ki.dwExtraInfo = kInjectedTag;
    }
    const uint64_t now = NowMs();
    if (now - lastSyncMs_ >= 500) { // follow the input desktop (sign-in screen, UAC)
        FollowInputDesktop();
        lastSyncMs_ = now;
    }
    if (SendInput(n, in, sizeof(INPUT)) == n) return true;
    FollowInputDesktop();
    lastSyncMs_ = NowMs();
    return SendInput(n, in, sizeof(INPUT)) == n;
}

void InputInjector::SetDisplays(std::map<uint64_t, RECT> displays) {
    std::lock_guard lock(dmu_);
    displays_ = std::move(displays);
}

void InputInjector::mouse(const qr_mouse &m) {
    RECT r;
    {
        std::lock_guard lock(dmu_);
        auto it = displays_.find(m.display_id);
        if (it == displays_.end()) return;
        r = it->second;
    }
    const LONG x = r.left + (LONG)std::min<uint64_t>(m.x, (uint64_t)std::max<LONG>(0, r.right - r.left - 1));
    const LONG y = r.top + (LONG)std::min<uint64_t>(m.y, (uint64_t)std::max<LONG>(0, r.bottom - r.top - 1));
    POINT before{};
    if (log_) GetCursorPos(&before);

    INPUT in[2]{};
    UINT n = 0;
    // Every action carries the position, so a click always lands where the technician clicked.
    in[n].type = INPUT_MOUSE;
    in[n].mi.dx = Normalize(x, GetSystemMetrics(SM_XVIRTUALSCREEN), GetSystemMetrics(SM_CXVIRTUALSCREEN));
    in[n].mi.dy = Normalize(y, GetSystemMetrics(SM_YVIRTUALSCREEN), GetSystemMetrics(SM_CYVIRTUALSCREEN));
    in[n].mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
    n++;
    const uint32_t bit = 1u << m.button;
    switch (m.action) {
    case QR_MOUSE_DOWN:
        if (!(buttons_ & bit)) {
            buttons_ |= bit;
            in[n].type = INPUT_MOUSE;
            in[n].mi.dwFlags = kButtonDown[m.button];
            in[n].mi.mouseData = kButtonData[m.button];
            n++;
        }
        break;
    case QR_MOUSE_UP:
        if (buttons_ & bit) {
            buttons_ &= ~bit;
            in[n].type = INPUT_MOUSE;
            in[n].mi.dwFlags = kButtonUp[m.button];
            in[n].mi.mouseData = kButtonData[m.button];
            n++;
        }
        break;
    case QR_MOUSE_WHEEL:
    case QR_MOUSE_HWHEEL:
        if (m.delta) {
            in[n].type = INPUT_MOUSE;
            in[n].mi.dwFlags = m.action == QR_MOUSE_WHEEL ? MOUSEEVENTF_WHEEL : MOUSEEVENTF_HWHEEL;
            in[n].mi.mouseData = (DWORD)(LONG)std::clamp<int64_t>(m.delta, -120 * 50, 120 * 50);
            n++;
        }
        break;
    default: break;
    }
    sendInputs(n, in);
    if (log_) {
        static const char *names[] = {"?", "move", "down", "up", "wheel", "hwheel"};
        std::printf("input: mouse %s %llu,%llu on display %llu -> %ld,%ld (cursor was at %ld,%ld)\n", names[m.action],
                    (unsigned long long)m.x, (unsigned long long)m.y, (unsigned long long)m.display_id, x, y, before.x, before.y);
        std::fflush(stdout);
    }
}

void InputInjector::sendScan(uint32_t scan, bool up) {
    INPUT in = ScanInput(scan, up);
    sendInputs(1, &in);
}

void InputInjector::key(const qr_key &k) {
    const bool down = k.down != 0;
    if (k.scan == 0) {
        // No scan code to send (Pause: its make code is E1 1D 45, which SendInput can't carry).
        if (k.vk != VK_PAUSE) return;
        if (!down && !vkPauseDown_) return;
        vkPauseDown_ = down;
        INPUT in = VkInput(VK_PAUSE, !down);
        sendInputs(1, &in);
        return;
    }
    const uint32_t s = (uint32_t)k.scan & 0x1FF;
    uint64_t &word = keysDown_[s >> 6];
    const uint64_t bit = 1ull << (s & 63);
    if (down) word |= bit;
    else if (word & bit) word &= ~bit;
    else return; // a release we never pressed (the key went down before this session)
    sendScan(s, !down);
    if (log_) {
        std::printf("input: key %03x %s\n", s, down ? "down" : "up");
        std::fflush(stdout);
    }
}

void InputInjector::releaseAll() {
    INPUT in[600];
    UINT n = 0;
    for (uint32_t w = 0; w < 8; w++) {
        for (uint32_t b = 0; b < 64; b++)
            if (keysDown_[w] & (1ull << b)) in[n++] = ScanInput(w * 64 + b, true);
        keysDown_[w] = 0;
    }
    if (vkPauseDown_) in[n++] = VkInput(VK_PAUSE, true);
    vkPauseDown_ = false;
    for (uint32_t b = 0; b < QR_BUTTON_COUNT; b++) {
        if (!(buttons_ & (1u << b))) continue;
        in[n] = INPUT{};
        in[n].type = INPUT_MOUSE;
        in[n].mi.dwFlags = kButtonUp[b];
        in[n].mi.mouseData = kButtonData[b];
        n++;
    }
    buttons_ = 0;
    sendInputs(n, in);
}

void InputInjector::notice(uint64_t level, const std::string &text) {
    qr_msg m{};
    m.type = QR_MSG_NOTICE;
    m.u.notice.level = level;
    m.u.notice.message = {(const uint8_t *)text.data(), text.size()};
    send_(m);
    std::printf("notice: %s\n", text.c_str());
    std::fflush(stdout);
}

void SetSasEvent(const std::wstring &name) {
    std::lock_guard lock(g_sasMu);
    g_sasEvent = name;
}

void InputInjector::sas() {
    std::wstring event;
    {
        std::lock_guard lock(g_sasMu);
        event = g_sasEvent;
    }
    if (!event.empty()) { // the service sends it
        HANDLE e = OpenEventW(EVENT_MODIFY_STATE, FALSE, event.c_str());
        const bool asked = e && SetEvent(e);
        if (e) CloseHandle(e);
        if (!asked) notice(QR_NOTICE_WARNING, "Ctrl+Alt+Del: the QuicRemote service did not answer.");
        else if (log_) std::printf("input: Ctrl+Alt+Del asked of the service\n");
        return;
    }
    // Windows only takes Ctrl+Alt+Del from a service (SYSTEM), and only when policy allows it.
    if (!RunningAsSystem()) {
        notice(QR_NOTICE_WARNING, "Ctrl+Alt+Del needs QuicRemote to run as a service; this host runs as the signed-in user. "
                                  "Ctrl+Shift+Esc still opens Task Manager.");
        return;
    }
    if (!(SasPolicy() & 1))
        notice(QR_NOTICE_WARNING, "Windows may ignore Ctrl+Alt+Del: the SoftwareSASGeneration policy does not allow services to send it.");
    using SendSasFn = VOID(WINAPI *)(BOOL);
    HMODULE lib = LoadLibraryExW(L"sas.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    auto fn = lib ? reinterpret_cast<SendSasFn>(GetProcAddress(lib, "SendSAS")) : nullptr;
    if (!fn) {
        notice(QR_NOTICE_WARNING, "Ctrl+Alt+Del is not available on this PC (no sas.dll).");
        if (lib) FreeLibrary(lib);
        return;
    }
    fn(FALSE);
    FreeLibrary(lib);
    if (log_) std::printf("input: Ctrl+Alt+Del sent\n");
}

void InputInjector::finishTyping(uint64_t status) {
    // Whatever the current character still has to release (a held Shift) goes out first.
    for (auto &st : steps_) sendInputs(st.n, st.in);
    steps_.clear();
    qr_msg m{};
    m.type = QR_MSG_TYPE_DONE;
    m.u.type_done.status = status;
    m.u.type_done.typed = typedChars_;
    send_(m);
    if (log_) {
        std::printf("input: typed %zu characters (%s)\n", typedChars_, status == QR_TYPED_DONE ? "done" : "stopped");
        std::fflush(stdout);
    }
    typingActive_ = false;
    typing_.clear();
    typed_ = 0;
}

void InputInjector::typeNext() {
    if (steps_.empty()) {
        if (typed_ >= typing_.size()) {
            finishTyping(QR_TYPED_DONE);
            return;
        }
        size_t advance = 1;
        const wchar_t c = typing_[typed_];
        const wchar_t next = typed_ + 1 < typing_.size() ? typing_[typed_ + 1] : 0;
        planChar(c, next, advance);
        typed_ += advance;
        typedChars_++;
        if (!steps_.empty()) steps_.back().waitMs = typeIntervalMs_;
    }
    if (steps_.empty()) return;
    Step st = steps_.front();
    steps_.pop_front();
    sendInputs(st.n, st.in);
    nextCharMs_ = NowMs() + st.waitMs;
}

void InputInjector::planChar(wchar_t c, wchar_t next, size_t &advance) {
    // How long a key stays down, and the gap around a modifier: a third of the interval,
    // 1..15 ms (a person holds a key 50 ms and more; nothing needs that much).
    const uint64_t hold = typeIntervalMs_ ? std::clamp<uint64_t>(typeIntervalMs_ / 3, 1, 15) : 0;
    auto step = [&](std::initializer_list<INPUT> in) {
        Step st;
        for (const INPUT &i : in) st.in[st.n++] = i;
        st.waitMs = hold;
        steps_.push_back(st);
    };
    auto press = [&](uint32_t scan) {
        step({ScanInput(scan, false)});
        step({ScanInput(scan, true)});
    };
    // Line breaks and tabs are keys in both modes: many apps ignore them as Unicode characters.
    if (c == L'\r' || c == L'\n') {
        if (c == L'\r' && next == L'\n') advance = 2;
        press(kScanEnter);
        return;
    }
    if (c == L'\t') {
        press(kScanTab);
        return;
    }
    if (typeMode_ == QR_TYPE_KEYCODES) {
        const SHORT r = VkKeyScanExW(c, layout_);
        if (r != -1) {
            const UINT vk = LOBYTE(r);
            UINT mods = HIBYTE(r);
            // Caps Lock flips the case of letters typed this way (not of Unicode input).
            if ((GetKeyState(VK_CAPITAL) & 1) && IsCharAlphaW(c)) mods ^= 1;
            const UINT sc = MapVirtualKeyExW(vk, MAPVK_VK_TO_VSC_EX, layout_);
            if (sc) {
                const uint32_t scan = (sc & 0xFF) | (((sc >> 8) == 0xE0 || (sc >> 8) == 0xE1) ? kExtended : 0);
                uint32_t held[3];
                UINT h = 0;
                if (mods & 1) held[h++] = kScanLShift;
                if ((mods & 6) == 6) held[h++] = kScanRAlt; // AltGr: what a real keyboard sends
                else {
                    if (mods & 2) held[h++] = kScanLCtrl;
                    if (mods & 4) held[h++] = kScanLAlt;
                }
                for (UINT i = 0; i < h; i++) step({ScanInput(held[i], false)});
                press(scan);
                for (UINT i = h; i-- > 0;) step({ScanInput(held[i], true)});
                // A dead key (´ ` ^ ~ ¨ on many layouts) waits for the next key: a space makes
                // it type itself.
                if (MapVirtualKeyExW(vk, MAPVK_VK_TO_CHAR, layout_) & 0x80000000u) press(kScanSpace);
                return;
            }
        }
        // No key on this layout makes it: fall through to Unicode, the best left to try.
    }
    if (IS_HIGH_SURROGATE(c) && IS_LOW_SURROGATE(next)) {
        // Both halves down, then both up: an app that waits for the pair sees it together.
        advance = 2;
        step({UnicodeInput(c, false), UnicodeInput(next, false)});
        step({UnicodeInput(next, true), UnicodeInput(c, true)});
        return;
    }
    step({UnicodeInput(c, false)});
    step({UnicodeInput(c, true)});
}

} // namespace qr
