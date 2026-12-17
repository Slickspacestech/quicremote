// QuicRemoteViewer: the technicians' viewer. Phase 3: the PC's displays one at a time, all in one
// window or a window each; mouse and keyboard, clipboard and files.
// SPDX-License-Identifier: AGPL-3.0-or-later
//
//   QuicRemoteViewer (--connect H:P | --relay H:P --token HEX) --pin HEX
//                    [--display N] [--layout one|all|windows] [--scale fit|actual]
//                    [--headless --seconds N] [--same-clock] [--stamp]
//                    [--software-decode] [--decoder-copy | --no-decoder-copy] [--bbr] [--name TEXT] [--csv FILE]
//                    [--secret HEX] [--remote-cursor] [--input-test] [--no-clipboard]
//                    [--send PATH]... [--get FOLDER] [--clip-picture]
//                    [--device KEY] [--no-remember] [--send-at S] [--status-log] [--no-bulk-pacing]
//                    [--sound] [--sound-to-speaker] [--grant-file FILE]
//   QuicRemoteViewer [--app-name NAME] --trust-key HEX[,HEX] --link quicremote://connect?...
//   QuicRemoteViewer --register-links HEX[,HEX] | --unregister-links
//
// --app-name NAME (before --link): the name in the window titles and messages, for a viewer
// installed under another name (default QuicRemote). At most 64 bytes, no control characters.
//
// --link: a session link from the platform (qr_link.h), opened only when its grant is signed with
// a --trust-key key and current; it must be the last argument, so nothing a link holds can add
// options. --register-links makes this viewer open quicremote:// links for the current user
// (HKCU\Software\Classes\quicremote), trusting those keys; --unregister-links removes that.
//
// --secret: the host's control secret (qr_host --control prints it); without it the session
// only watches. --grant-file: the platform's token for the session instead (a host started
// with --grant-key takes nothing else; the token says what the technician may do). --remote-cursor: start with the PC's pointer drawn into the picture (the menu
// turns it on and off). --input-test: once the picture arrives, move the pointer to the
// corners, click the middle, type two lines (Unicode, then as key presses) and press Ctrl+S,
// then end; with the host's --log-input, for checking input on a test PC without a person.
// --test-interval MS: the typing speed it uses (default 20). --send PATH (repeatable) and
// --get FOLDER add file transfers to the input test: send those files and folders to the PC,
// then take the files copied on the PC into FOLDER. --clip-picture copies a test picture on this
// PC during the test, so the PC receives a picture. --send-at S sends the --send paths S seconds
// after connecting, without the input test (file transfers beside video, headless too).
// --status-log prints the title's figures (fps, Mbit/s, delay) once a second and the file
// progress. --no-bulk-pacing sends files with the old fixed window (A/B, qr_bulk_pacer.h).
//
// Files: drop files or folders on the window, or Actions > Send files to the PC; they land in
// the PC user's Downloads. Actions > Get the files copied on the PC brings back what was copied
// in File Explorer there. Text and pictures copied on either side, once connected, can be pasted
// on the other (Options > Share the clipboard).
//
// View: Fit to window, or Actual size (one picture pixel per screen pixel; when that is bigger
// than the window the view follows the pointer, so its place across the window is its place
// across the PC's screen). One display at a time, all displays in one window (placed as they are
// on the PC), or a window per display (on this PC's other monitors when it has them; closing one
// stops that display). --layout and --scale start in those modes; --display N with the N-th.
//
// The view mode, the display shown and where each window was are remembered per device (--device
// KEY, else the address connected to) and used the next time; anything given on the command line
// wins. --no-remember leaves them alone (tests).
//
// Sound: off at the start of every session. "Sound: off" on the menu bar turns the PC's sound on
// (the host captures nothing until then) and off again; a reconnect keeps the choice. --sound
// starts with it on; headless, it is decoded and counted but not played unless
// --sound-to-speaker.
//
// Privacy mode: "Privacy: off" on the menu bar blanks the PC's own screens (a notice that the
// picture leaves out) and blocks its keyboard and mouse, until "Privacy: on" or the session ends;
// a reconnect keeps the choice. --privacy starts with it on. Tests: --privacy-at S and
// --privacy-off-at S turn it on and off S seconds after connecting, and --luma prints the
// picture's brightness about once a second (headless), so a run can tell a desktop from black.
//
// Shortcuts (Options > Viewer shortcuts turns them off, so the PC gets these keys too):
// Ctrl+Shift+V types the clipboard, Ctrl+Shift+1..9 show the PC's first to ninth display (in a
// window per display: bring its window to the front), Ctrl+Shift+0 all displays in one window.
//
// While the window is in front, every key goes to the PC, the Windows key and Alt+Tab too
// (Options turns the Windows key off). Ctrl+Alt+Del can't be caught: Actions sends it.
// Esc stops a keystroke paste.
//
// --pin is the host's certificate fingerprint. --headless decodes and draws offscreen with no
// window and prints a report when it ends (the benchmark mode). --same-clock: the host runs
// on this PC, so delays are measured on one clock. --stamp: also read the timestamp barcode
// (the host's synthetic source draws it). --csv: a line per picture, for plotting.
// --psnr DIR: compare each decoded picture with the host's --dump-y DIR copy of it (same PC)
// and report how faithful the pictures were (qr_ycmp.h).
// A picture the decoder says it patched over (a lost reference) is not shown, and decoding
// starts again at the next keyframe; --no-corruption-check shows it anyway (an A/B switch).
// --vp-quality: ask the GPU's video processor for quality rather than speed when it scales the
// picture (Fit), an A/B switch for text sharpness.
// HEVC (Phase 5d): when FFmpeg's DLLs sit next to the viewer and this GPU has an HEVC decoder,
// the viewer offers HEVC and the PC may send it (qr_ffdecoder.h); --no-hevc offers H.264 only.
// --decoder ffmpeg decodes H.264 with FFmpeg too (default: Media Foundation), an A/B switch.
// --reconnect: a headless run reconnects after a lost connection as a window does (tests).
//
// Through a relay, the viewer also looks for a direct connection when the PC allows it
// (qr_direct_path.h): the session moves onto it, and back to the relay if it fails, and the
// title says which carries it. --no-direct stays on the relay.
//
// Through a relay, msquic talks to a local proxy (qr_relay_proxy.h), which reaches the relay
// over UDP or, when this PC's network merges UDP datagrams (a Wi-Fi driver doing receive
// segment coalescing on UDP), over a TCP leg on the relay's port. Merging seen on a direct path
// (its packets stop decrypting) moves the session back to the relay, onto TCP, and direct
// connections are not tried again. --relay-tcp uses TCP from the start.
//
// Started without a console (the windowed build, from a link), the output goes to
// %TEMP%\QuicRemote\viewer.txt (the previous run's to viewer.prev.txt), with a status line
// every 10 s.
#include "qr_direct_path.h"
#include "qr_grant.h"
#include "qr_link.h"
#include "qr_receiver.h"
#include "qr_relay_bind.h"
#include "qr_relay_proxy.h"
#include "qr_view.h"

#include <d3d10.h>
#include <shellapi.h>
#include <shellscalingapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <timeapi.h>
#include <windowsx.h>

#include <algorithm>
#include <chrono>
#include <map>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>
#include <thread>
#include <tuple>

using namespace qr;

namespace {
// A 1 ms timer for the whole run. The decoder's Media Foundation transform waits on its own
// threads, and at Windows' default 15.6 ms tick every wait rounds up (the host's AMD encoder
// went from 12 to 31 ms a frame that way). Windows 11 also ignores the request for a process
// it thinks nobody sees (a minimized viewer, a headless bench run) unless the process opts out.
void KeepFineTimers() {
    PROCESS_POWER_THROTTLING_STATE state{};
    state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    state.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED | PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
    state.StateMask = 0; // throttle neither
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &state, sizeof state);
    timeBeginPeriod(1);
}
// No console and no redirect (the windowed build, started from a link): the output goes to
// %TEMP%\QuicRemote\viewer.txt, the previous run's kept as viewer.prev.txt. A second viewer
// running at once writes viewer-<pid>.txt. True when it does.
bool LogToFileIfNoConsole() {
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    if (h && h != INVALID_HANDLE_VALUE && GetFileType(h) != FILE_TYPE_UNKNOWN) return false;
    wchar_t tmp[MAX_PATH];
    const DWORD n = GetTempPathW(MAX_PATH, tmp);
    if (n == 0 || n >= MAX_PATH - 40) return false;
    const std::wstring dir = std::wstring(tmp) + L"QuicRemote";
    CreateDirectoryW(dir.c_str(), nullptr);
    std::wstring path = dir + L"\\viewer.txt";
    if (!MoveFileExW(path.c_str(), (dir + L"\\viewer.prev.txt").c_str(), MOVEFILE_REPLACE_EXISTING)) {
        const DWORD e = GetLastError();
        if (e == ERROR_SHARING_VIOLATION || e == ERROR_ACCESS_DENIED) path = dir + L"\\viewer-" + std::to_wstring(GetCurrentProcessId()) + L".txt";
    }
    FILE *f = nullptr;
    if (_wfreopen_s(&f, path.c_str(), L"w", stdout) != 0) return false;
    _wfreopen_s(&f, path.c_str(), L"a", stderr);
    setvbuf(stdout, nullptr, _IONBF, 0);
    setvbuf(stderr, nullptr, _IONBF, 0);
    SYSTEMTIME t;
    GetLocalTime(&t);
    std::printf("QuicRemote viewer %s, started %04u-%02u-%02u %02u:%02u:%02u\n", QR_VERSION, t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    return true;
}

struct Args {
    std::string connect, relay, token, pin, name = "QuicRemote viewer", csv, secret;
    std::string psnrDir; // --psnr DIR (tests)
    bool corruptionCheck = true; // --no-corruption-check
    bool vpQuality = false;      // --vp-quality
    bool noHevc = false;         // --no-hevc
    bool h264Ffmpeg = false;     // --decoder ffmpeg
    std::string grantFile; // the platform's session token: raw bytes or hex
    std::string link, trustKey, registerLinks; // --link, --trust-key, --register-links
    bool unregisterLinks = false;
    uint64_t display = 0;
    std::string layout = "one", scale = "fit";
    std::string device;             // --device KEY: what the view is remembered under
    bool layoutGiven = false, scaleGiven = false, remember = true;
    int seconds = 0;
    bool headless = false, sameClock = false, stamp = false, softwareDecode = false, bbr = false;
    int decoderCopy = -1; // --decoder-copy / --no-decoder-copy (qr_decoder.h); default: Qualcomm GPUs
    bool remoteCursor = false, inputTest = false, noClipboard = false, clipPicture = false;
    bool sound = false, soundToSpeaker = false;
    bool privacy = false, luma = false;
    bool reconnect = false; // --reconnect: reconnect headless too (tests); a window always does
    bool noDirect = false;  // --no-direct: a relayed session stays on the relay
    bool relayTcp = false;  // --relay-tcp: reach the relay over TCP from the start
    int privacyAt = 0, privacyOffAt = 0; // --privacy-at S / --privacy-off-at S (tests)
    int testIntervalMs = 20;
    int sasAt = 0;                 // --sas-at S: send Ctrl+Alt+Del S seconds after connecting (tests)
    int sendAt = 0;                // --send-at S: send the --send paths S seconds after connecting
    bool statusLog = false;
    // --show-at "S:ID+ID,S:ID": S seconds after connecting, show those displays (tests).
    std::vector<std::pair<int, std::vector<uint64_t>>> showAt;
    std::vector<std::string> send; // --send, for the input test
    std::string appName;           // --app-name
    std::string get;               // --get
};

// The name the windows and messages show (--app-name).
std::wstring g_appName = L"QuicRemote";

bool GoodAppName(const std::string &v) {
    if (v.empty() || v.size() > 64) return false;
    for (char c : v)
        if ((unsigned char)c < 0x20 || c == 0x7f) return false;
    return true;
}

// A token as the platform hands it over: its bytes, or the same in hex (spaces and line breaks
// ignored). Too long or empty: false.
bool ReadGrantFile(const std::string &path, std::vector<uint8_t> &out) {
    FILE *f = nullptr;
    if (fopen_s(&f, path.c_str(), "rb") || !f) return false;
    std::vector<uint8_t> raw(2 * QR_MAX_GRANT + 64);
    const size_t n = fread(raw.data(), 1, raw.size(), f);
    fclose(f);
    if (n == 0 || n == raw.size()) return false;
    raw.resize(n);
    std::string hex;
    bool isHex = true;
    for (uint8_t c : raw) {
        if (isxdigit(c)) hex += (char)c;
        else if (!isspace(c)) {
            isHex = false;
            break;
        }
    }
    if (isHex && !hex.empty()) {
        if (!ParseHex(hex, out)) return false;
    } else {
        out = raw;
    }
    return !out.empty() && out.size() <= QR_MAX_GRANT;
}

bool parse(int argc, char **argv, Args &a) {
    for (int i = 1; i < argc; i++) {
        std::string k = argv[i];
        auto val = [&](std::string &out) {
            if (i + 1 >= argc) return false;
            out = argv[++i];
            return true;
        };
        std::string v;
        if (k == "--headless") a.headless = true;
        else if (k == "--same-clock") a.sameClock = true;
        else if (k == "--stamp") a.stamp = true;
        else if (k == "--software-decode") a.softwareDecode = true;
        else if (k == "--decoder-copy") a.decoderCopy = 1;
        else if (k == "--no-decoder-copy") a.decoderCopy = 0;
        else if (k == "--bbr") a.bbr = true;
        else if (k == "--remote-cursor") a.remoteCursor = true;
        else if (k == "--input-test") a.inputTest = true;
        else if (k == "--no-clipboard") a.noClipboard = true;
        else if (k == "--sound") a.sound = true;
        else if (k == "--sound-to-speaker") a.soundToSpeaker = true;
        else if (k == "--privacy") a.privacy = true;
        else if (k == "--luma") a.luma = true;
        else if (k == "--no-corruption-check") a.corruptionCheck = false;
        else if (k == "--no-hevc") a.noHevc = true;
        else if (k == "--decoder" && i + 1 < argc) {
            const std::string dec = argv[++i];
            if (dec == "ffmpeg") a.h264Ffmpeg = true;
            else if (dec == "mf") a.h264Ffmpeg = false;
            else {
                std::fprintf(stderr, "--decoder takes mf or ffmpeg\n");
                return false;
            }
        }
        else if (k == "--vp-quality") a.vpQuality = true;
        else if (k == "--clip-picture") a.clipPicture = true;
        else if (k == "--reconnect") a.reconnect = true;
        else if (k == "--no-direct") a.noDirect = true;
        else if (k == "--relay-tcp") a.relayTcp = true;
        else if (k == "--no-remember") a.remember = false;
        else if (k == "--status-log") a.statusLog = true;
        else if (k == "--no-bulk-pacing") FileSender::Pacing = false;
        else if (k == "--unregister-links") a.unregisterLinks = true;
        else if (!val(v)) return false;
        else if (k == "--link") {
            // Last, always: a browser hands the link over as one argument, so whatever a link
            // could smuggle in lands after it and is refused.
            if (i != argc - 1 || !a.link.empty()) return false;
            a.link = v;
        }
        else if (k == "--trust-key") a.trustKey = v;
        else if (k == "--app-name") {
            if (!GoodAppName(v)) return false;
            a.appName = v;
        }
        else if (k == "--register-links") a.registerLinks = v;
        else if (k == "--secret") a.secret = v;
        else if (k == "--grant-file") a.grantFile = v;
        else if (k == "--send") a.send.push_back(v);
        else if (k == "--get") a.get = v;
        else if (k == "--test-interval") a.testIntervalMs = atoi(v.c_str());
        else if (k == "--sas-at") a.sasAt = atoi(v.c_str());
        else if (k == "--privacy-at") a.privacyAt = atoi(v.c_str());
        else if (k == "--privacy-off-at") a.privacyOffAt = atoi(v.c_str());
        else if (k == "--send-at") a.sendAt = atoi(v.c_str());
        else if (k == "--show-at") {
            size_t i0 = 0;
            while (i0 < v.size()) {
                size_t comma = v.find(',', i0), colon = v.find(':', i0);
                if (comma == std::string::npos) comma = v.size();
                if (colon == std::string::npos || colon > comma) return false;
                std::pair<int, std::vector<uint64_t>> step{atoi(v.substr(i0, colon - i0).c_str()), {}};
                for (size_t j = colon + 1; j < comma;) {
                    size_t plus = std::min(v.find('+', j), comma);
                    step.second.push_back(strtoull(v.substr(j, plus - j).c_str(), nullptr, 10));
                    j = plus + 1;
                }
                a.showAt.push_back(step);
                i0 = comma + 1;
            }
        }
        else if (k == "--connect") a.connect = v;
        else if (k == "--relay") a.relay = v;
        else if (k == "--token") a.token = v;
        else if (k == "--pin") a.pin = v;
        else if (k == "--name") a.name = v;
        else if (k == "--csv") a.csv = v;
        else if (k == "--psnr") a.psnrDir = v;
        else if (k == "--display") a.display = strtoull(v.c_str(), nullptr, 10);
        else if (k == "--layout") a.layout = v, a.layoutGiven = true;
        else if (k == "--scale") a.scale = v, a.scaleGiven = true;
        else if (k == "--device") a.device = v;
        else if (k == "--seconds") a.seconds = atoi(v.c_str());
        else return false;
    }
    if (a.unregisterLinks || !a.registerLinks.empty()) return argc == (a.unregisterLinks ? 2 : 3);
    if (!a.link.empty())
        return a.connect.empty() && a.relay.empty() && a.token.empty() && a.pin.empty() && a.secret.empty() && a.grantFile.empty() &&
               (!a.headless || a.seconds > 0) && (a.layout == "one" || a.layout == "all" || a.layout == "windows") &&
               (a.scale == "fit" || a.scale == "actual");
    return (!a.connect.empty() || !a.relay.empty()) && !a.pin.empty() && (!a.headless || a.seconds > 0) &&
           (a.layout == "one" || a.layout == "all" || a.layout == "windows") && (a.scale == "fit" || a.scale == "actual");
}

bool split(const std::string &hp, std::string &host, uint16_t &port) {
    size_t c = hp.rfind(':');
    if (c == std::string::npos) return false;
    host = hp.substr(0, c);
    if (host.size() > 2 && host.front() == '[' && host.back() == ']') host = host.substr(1, host.size() - 2);
    port = (uint16_t)atoi(hp.c_str() + c + 1);
    return port != 0;
}

Receiver *g_receiver = nullptr;

// ------------------------------------------------------------------ input

enum : UINT {
    kCmdSas = 100,
    kCmdTypeUnicode,
    kCmdTypeKeys,
    kCmdStopTyping,
    kCmdSpeedFast,
    kCmdSpeedNormal,
    kCmdSpeedSlow,
    kCmdRemoteCursor,
    kCmdWindowsKey,
    kCmdShareClipboard,
    kCmdShortcuts,
    kCmdSendFiles,
    kCmdGetFiles,
    kCmdCancelFiles,
    kCmdFit,
    kCmdActual,
    kCmdArrangeOne,
    kCmdArrangeAll,
    kCmdArrangeWindows,
    kCmdToggleAll,
    kCmdSound,
    kCmdPrivacy,
    kCmdDisplayFirst = 200, // + index in the PC's display list, up to QR_MAX_DISPLAYS
};

constexpr UINT kMsgLayout = WM_APP + 10; // apply the layout again (a display's window was closed)

enum class Arrange { One, All, Windows };

struct Ui {
    HWND hwnd = nullptr;
    HMENU menu = nullptr, displayMenu = nullptr;
    HHOOK hook = nullptr;
    bool sendWindowsKey = true;
    bool shareClipboard = true;
    bool shortcuts = true;
    std::set<uint32_t> swallowed; // virtual keys of shortcuts: their releases stay here too
    bool remoteCursor = false;
    bool sound = false; // the technician's choice; the receiver says whether it is really on
    bool privacy = false; // the same for privacy mode
    uint64_t typeIntervalMs = 20;
    std::set<uint32_t> keysDown; // scan codes (0x1000 | vk for Pause) the PC has as held
    uint32_t buttons = 0;        // QR_BUTTON_x bits the PC has as held
    qr_mouse lastMove{};
    // The windows. The main one has the menu; in a window per display, extras shows the others.
    View view;
    ID3D11Device *dev = nullptr;
    std::unique_ptr<ViewWindow> mainWin;
    std::map<uint64_t, std::unique_ptr<ViewWindow>> extras;
    HMENU viewMenu = nullptr;
    Arrange arrange = Arrange::One;
    ViewScale scale = ViewScale::Fit;
    uint64_t oneDisplay = 0;   // the display shown alone, and first in the main window
    std::set<uint64_t> closed; // displays whose own window was closed (a window per display)
} g_ui;

bool CanControl() { return g_receiver && (g_receiver->Permissions() & QR_PERM_CONTROL); }

ViewWindow *WindowOf(HWND h) {
    if (!h) return nullptr;
    if (g_ui.mainWin && g_ui.mainWin->Hwnd() == h) return g_ui.mainWin.get();
    for (auto &[id, w] : g_ui.extras)
        if (w && w->Hwnd() == h) return w.get();
    return nullptr;
}
bool IsOurs(HWND h) { return WindowOf(h) != nullptr; }

// A point in a window's client area -> one of the PC's displays, through where the window draws
// it. Outside every display: false, unless clamp (a drag that left its display).
bool ToDisplay(HWND hwnd, int cx, int cy, bool clamp, qr_mouse &m) {
    ViewWindow *w = WindowOf(hwnd);
    return w && w->Map(cx, cy, clamp, g_ui.lastMove.display_id, m);
}

void SendMouse(HWND hwnd, uint64_t action, int cx, int cy, uint64_t button = 0, int64_t delta = 0) {
    if (!CanControl()) return;
    qr_mouse m{};
    if (!ToDisplay(hwnd, cx, cy, g_ui.buttons != 0 || action == QR_MOUSE_UP, m)) return;
    m.action = action;
    m.button = button;
    m.delta = delta;
    if (action == QR_MOUSE_MOVE) {
        if (m.display_id == g_ui.lastMove.display_id && m.x == g_ui.lastMove.x && m.y == g_ui.lastMove.y) return;
        g_ui.lastMove = m;
    }
    qr_msg msg{};
    msg.type = QR_MSG_MOUSE;
    msg.u.mouse = m;
    g_receiver->Send(msg);
}

void SendKey(uint32_t scan, uint32_t vk, bool down) {
    const uint32_t id = scan ? scan : 0x1000 | vk;
    if (down) g_ui.keysDown.insert(id);
    else if (!g_ui.keysDown.erase(id)) return;
    qr_msg m{};
    m.type = QR_MSG_KEY;
    m.u.key.scan = scan;
    m.u.key.vk = vk & 0xFF;
    m.u.key.down = down ? 1 : 0;
    g_receiver->Send(m);
}

// Everything the PC has as held goes back up: the window lost the keyboard (another window,
// the sign-in screen after Ctrl+Alt+Del, Win+L), so the releases would never reach us.
void ReleaseAll() {
    if (!g_receiver) return;
    auto keys = g_ui.keysDown;
    for (uint32_t id : keys) SendKey(id & 0x1000 ? 0 : id, id & 0x1000 ? id & 0xFF : 0, false);
    g_ui.keysDown.clear();
    for (uint64_t b = 0; b < QR_BUTTON_COUNT; b++) {
        if (!(g_ui.buttons & (1u << b))) continue;
        qr_msg m{};
        m.type = QR_MSG_MOUSE;
        m.u.mouse = g_ui.lastMove;
        m.u.mouse.action = QR_MOUSE_UP;
        m.u.mouse.button = b;
        g_receiver->Send(m);
    }
    g_ui.buttons = 0;
}

LRESULT CALLBACK KeyboardHook(int code, WPARAM wp, LPARAM lp) {
    if (code == HC_ACTION && g_ui.hwnd && IsOurs(GetForegroundWindow()) && CanControl()) {
        const auto *k = reinterpret_cast<const KBDLLHOOKSTRUCT *>(lp);
        const bool up = (k->flags & LLKHF_UP) != 0;
        // Injected keys stay here: with the host on this PC, the host's own would loop back.
        if (!(k->flags & LLKHF_INJECTED)) {
            if (k->vkCode == VK_ESCAPE && g_receiver->Typing()) {
                if (!up) g_receiver->AbortTyping();
                return 1;
            }
            // Viewer shortcuts. Ctrl and Shift already went to the PC; the action lets them go
            // there (typing) or they come back up when released. The key itself stays here.
            if (up && g_ui.swallowed.erase(k->vkCode)) return 1;
            if (!up && g_ui.shortcuts) {
                auto held = [](uint32_t a, uint32_t b) { return g_ui.keysDown.count(a) || g_ui.keysDown.count(b); };
                if (held(0x1D, 0x11D) && held(0x2A, 0x36) && !held(0x38, 0x138) && !held(0x15B, 0x15C)) {
                    UINT cmd = 0;
                    if (k->vkCode == 'V') cmd = kCmdTypeUnicode;
                    else if (k->vkCode >= '1' && k->vkCode <= '9') cmd = kCmdDisplayFirst + (k->vkCode - '1');
                    else if (k->vkCode == '0') cmd = kCmdToggleAll;
                    if (cmd) {
                        g_ui.swallowed.insert(k->vkCode);
                        PostMessageW(g_ui.hwnd, WM_COMMAND, cmd, 0); // never a dialog inside the hook
                        return 1;
                    }
                }
            }
            const bool windowsKey = k->vkCode == VK_LWIN || k->vkCode == VK_RWIN;
            if (!windowsKey || g_ui.sendWindowsKey) {
                // The Ctrl Windows adds in front of AltGr (scan 0x21D): the PC's layout adds its own.
                if (k->scanCode & 0x200) return 1;
                uint32_t scan = (k->scanCode & 0xFF) | ((k->flags & LLKHF_EXTENDED) ? 0x100u : 0u);
                if (k->vkCode == VK_PAUSE) scan = 0; // E1 1D 45: only its virtual key can be sent
                else if (k->vkCode == VK_RSHIFT) scan = 0x36;
                else if (k->vkCode == VK_NUMLOCK) scan = 0x145;
                if (scan || k->vkCode == VK_PAUSE) SendKey(scan, k->vkCode, !up);
                return 1;
            }
        }
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

LPCWSTR CursorFor(const std::string &css) {
    static const struct {
        const char *css;
        LPCWSTR idc;
    } map[] = {{"text", IDC_IBEAM},         {"pointer", IDC_HAND},       {"ew-resize", IDC_SIZEWE},  {"ns-resize", IDC_SIZENS},
               {"nwse-resize", IDC_SIZENWSE}, {"nesw-resize", IDC_SIZENESW}, {"move", IDC_SIZEALL},      {"wait", IDC_WAIT},
               {"progress", IDC_APPSTARTING}, {"crosshair", IDC_CROSS},     {"not-allowed", IDC_NO}};
    for (const auto &e : map)
        if (css == e.css) return e.idc;
    return IDC_ARROW;
}

void ApplyCursor() {
    if (!CanControl()) {
        SetCursor(LoadCursorW(nullptr, IDC_ARROW));
        return;
    }
    SetCursor(LoadCursorW(nullptr, CursorFor(g_receiver->CursorShape())));
}

std::string ClipboardText(HWND hwnd) {
    std::string out;
    if (!OpenClipboard(hwnd)) return out;
    if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) {
        if (const auto *w = static_cast<const wchar_t *>(GlobalLock(h))) {
            int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
            if (n > 1) {
                out.resize((size_t)n);
                WideCharToMultiByte(CP_UTF8, 0, w, -1, out.data(), n, nullptr, nullptr);
                out.resize((size_t)n - 1);
            }
            GlobalUnlock(h);
        }
    }
    CloseClipboard();
    return out;
}

void TypeClipboard(uint64_t mode) {
    if (!g_receiver || !(g_receiver->Permissions() & QR_PERM_KEYPASTE)) return;
    if (g_receiver->Typing()) return;
    std::string text = ClipboardText(g_ui.hwnd);
    if (text.empty()) {
        MessageBoxW(g_ui.hwnd, L"The clipboard has no text to type.", g_appName.c_str(), MB_OK | MB_ICONINFORMATION);
        return;
    }
    bool cut = false;
    if (text.size() > QR_MAX_TYPE_TEXT) {
        size_t n = QR_MAX_TYPE_TEXT;
        while (n > 0 && ((uint8_t)text[n] & 0xC0) == 0x80) n--; // not inside a character
        text.resize(n);
        cut = true;
    }
    const int chars = MultiByteToWideChar(CP_UTF8, 0, text.data(), (int)text.size(), nullptr, 0);
    const double seconds = (double)chars * (double)(g_ui.typeIntervalMs + 1) / 1000.0;
    if (cut || seconds > 20) {
        wchar_t msg[256];
        swprintf_s(msg, L"Type %d characters on the PC? At this speed it takes about %.0f %s.%s\n\nEsc stops it.", chars,
                   seconds >= 120 ? seconds / 60 : seconds, seconds >= 120 ? L"minutes" : L"seconds",
                   cut ? L"\n\nThe clipboard is longer than one paste: only the first part will be typed." : L"");
        if (MessageBoxW(g_ui.hwnd, msg, g_appName.c_str(), MB_OKCANCEL | MB_ICONQUESTION) != IDOK) return;
    }
    ReleaseAll();
    g_receiver->TypeText(mode, g_ui.typeIntervalMs, text);
}

std::vector<std::wstring> PickFiles(HWND owner) {
    std::vector<std::wstring> out;
    ComPtr<IFileOpenDialog> dlg;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) return out;
    FILEOPENDIALOGOPTIONS opts = 0;
    dlg->GetOptions(&opts);
    dlg->SetOptions(opts | FOS_ALLOWMULTISELECT | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST);
    dlg->SetTitle(L"Send files to the PC (they go to its Downloads folder)");
    dlg->SetOkButtonLabel(L"Send");
    ComPtr<IShellItemArray> items;
    if (FAILED(dlg->Show(owner)) || FAILED(dlg->GetResults(&items))) return out;
    DWORD n = 0;
    items->GetCount(&n);
    for (DWORD i = 0; i < n; i++) {
        ComPtr<IShellItem> it;
        PWSTR path = nullptr;
        if (SUCCEEDED(items->GetItemAt(i, &it)) && SUCCEEDED(it->GetDisplayName(SIGDN_FILESYSPATH, &path))) out.push_back(path);
        CoTaskMemFree(path);
    }
    return out;
}

std::wstring PickFolder(HWND owner) {
    std::wstring out;
    ComPtr<IFileOpenDialog> dlg;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) return out;
    FILEOPENDIALOGOPTIONS opts = 0;
    dlg->GetOptions(&opts);
    dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
    dlg->SetTitle(L"Save the files copied on the PC in");
    dlg->SetOkButtonLabel(L"Save here");
    ComPtr<IShellItem> downloads;
    if (SUCCEEDED(SHGetKnownFolderItem(FOLDERID_Downloads, KF_FLAG_DEFAULT, nullptr, IID_PPV_ARGS(&downloads)))) dlg->SetFolder(downloads.Get());
    ComPtr<IShellItem> pick;
    PWSTR path = nullptr;
    if (SUCCEEDED(dlg->Show(owner)) && SUCCEEDED(dlg->GetResult(&pick)) && SUCCEEDED(pick->GetDisplayName(SIGDN_FILESYSPATH, &path))) out = path;
    CoTaskMemFree(path);
    return out;
}

// The Display menu: one item per display of the PC, the ones shown checked.
void UpdateDisplayMenu() {
    if (!g_ui.displayMenu) return;
    while (GetMenuItemCount(g_ui.displayMenu) > 0) DeleteMenu(g_ui.displayMenu, 0, MF_BYPOSITION);
    const auto displays = g_receiver ? g_receiver->Displays() : std::vector<RemoteDisplay>{};
    const auto shown = g_receiver ? g_receiver->Shown() : std::vector<uint64_t>{};
    if (displays.empty()) {
        AppendMenuW(g_ui.displayMenu, MF_STRING | MF_GRAYED, 0, L"(connecting)");
        return;
    }
    for (size_t i = 0; i < displays.size() && i < QR_MAX_DISPLAYS; i++) {
        wchar_t label[96];
        swprintf_s(label, L"Display %zu: %d x %d%s%s", i + 1, displays[i].width, displays[i].height, displays[i].primary ? L" (main)" : L"",
                   i < 9 ? L"\tCtrl+Shift+" : L"");
        std::wstring text = label;
        if (i < 9) text += (wchar_t)(L'1' + i);
        const bool on = std::find(shown.begin(), shown.end(), displays[i].id) != shown.end();
        AppendMenuW(g_ui.displayMenu, MF_STRING | (on ? MF_CHECKED : 0), kCmdDisplayFirst + i, text.c_str());
    }
}

const RemoteDisplay *FindDisplay(const std::vector<RemoteDisplay> &displays, uint64_t id) {
    for (const auto &d : displays)
        if (d.id == id) return &d;
    return nullptr;
}

// The PC's name from a --link, for the titles (empty otherwise).
std::string g_titleName;

std::wstring DisplayTitle(const std::vector<RemoteDisplay> &displays, uint64_t id) {
    for (size_t i = 0; i < displays.size(); i++)
        if (displays[i].id == id) {
            wchar_t t[96];
            swprintf_s(t, L"  Display %zu (%d x %d)", i + 1, displays[i].width, displays[i].height);
            return g_appName + t;
        }
    return g_appName;
}

// ------------------------------------------------------------------ remembered per device
// HKCU\Software\QuicRemote\Viewer\Devices\KEY: "layout" and "scale" (strings), "display" (the
// display shown alone), "window" and "window N" (WINDOWPLACEMENT of the main window and of
// display N's own window).
std::wstring g_rememberKey; // empty: remember nothing

HKEY DeviceKey(bool write) {
    if (g_rememberKey.empty()) return nullptr;
    const std::wstring path = L"Software\\QuicRemote\\Viewer\\Devices\\" + g_rememberKey;
    HKEY k = nullptr;
    const LSTATUS st = write ? RegCreateKeyExW(HKEY_CURRENT_USER, path.c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr)
                             : RegOpenKeyExW(HKEY_CURRENT_USER, path.c_str(), 0, KEY_QUERY_VALUE, &k);
    return st == ERROR_SUCCESS ? k : nullptr;
}

bool ReadValue(const wchar_t *name, DWORD type, void *out, DWORD size) {
    HKEY k = DeviceKey(false);
    if (!k) return false;
    DWORD t = 0, n = size;
    const bool ok = RegQueryValueExW(k, name, nullptr, &t, static_cast<BYTE *>(out), &n) == ERROR_SUCCESS && t == type && n == size;
    RegCloseKey(k);
    return ok;
}

std::wstring ReadText(const wchar_t *name) {
    HKEY k = DeviceKey(false);
    if (!k) return {};
    wchar_t buf[64]{};
    DWORD t = 0, n = sizeof buf - sizeof(wchar_t);
    const bool ok = RegQueryValueExW(k, name, nullptr, &t, reinterpret_cast<BYTE *>(buf), &n) == ERROR_SUCCESS && t == REG_SZ;
    RegCloseKey(k);
    return ok ? std::wstring(buf) : std::wstring();
}

void WriteValue(const wchar_t *name, DWORD type, const void *data, DWORD size) {
    if (HKEY k = DeviceKey(true)) {
        RegSetValueExW(k, name, 0, type, static_cast<const BYTE *>(data), size);
        RegCloseKey(k);
    }
}

std::wstring PlacementName(uint64_t display) { return display ? L"window " + std::to_wstring(display) : L"window"; }

void SavePlacement(HWND h, uint64_t display) {
    if (g_rememberKey.empty() || !h || !IsWindow(h)) return;
    WINDOWPLACEMENT wp{sizeof wp};
    if (!GetWindowPlacement(h, &wp)) return;
    if (wp.showCmd != SW_SHOWMAXIMIZED) wp.showCmd = SW_SHOWNORMAL; // never come back minimized
    wp.flags = 0;
    WriteValue(PlacementName(display).c_str(), REG_BINARY, &wp, sizeof wp);
}

// Puts the window where it was and shows it (true), or does nothing (false). Windows moves a
// window that would be off every monitor (one unplugged since) back onto one.
bool RestorePlacement(HWND h, uint64_t display, bool activate) {
    WINDOWPLACEMENT wp{};
    if (!ReadValue(PlacementName(display).c_str(), REG_BINARY, &wp, sizeof wp) || wp.length != sizeof wp) return false;
    wp.flags = 0;
    if (wp.showCmd != SW_SHOWMAXIMIZED) wp.showCmd = activate ? SW_SHOWNORMAL : SW_SHOWNOACTIVATE;
    if (!SetWindowPlacement(h, &wp)) return false;
    std::printf("window%s placed as last time (%ld,%ld %ldx%ld%s)\n", display ? (" " + std::to_string(display)).c_str() : "",
                wp.rcNormalPosition.left, wp.rcNormalPosition.top, wp.rcNormalPosition.right - wp.rcNormalPosition.left,
                wp.rcNormalPosition.bottom - wp.rcNormalPosition.top, wp.showCmd == SW_SHOWMAXIMIZED ? ", maximized" : "");
    return true;
}

const wchar_t *ArrangeName(Arrange a) { return a == Arrange::All ? L"all" : a == Arrange::Windows ? L"windows" : L"one"; }

// The view mode and the display shown; the windows' places are saved as they move and close.
void SaveView() {
    if (g_rememberKey.empty()) return;
    const std::wstring arrange = ArrangeName(g_ui.arrange), scale = g_ui.scale == ViewScale::Actual ? L"actual" : L"fit";
    WriteValue(L"layout", REG_SZ, arrange.c_str(), (DWORD)((arrange.size() + 1) * sizeof(wchar_t)));
    WriteValue(L"scale", REG_SZ, scale.c_str(), (DWORD)((scale.size() + 1) * sizeof(wchar_t)));
    if (g_ui.oneDisplay) WriteValue(L"display", REG_QWORD, &g_ui.oneDisplay, sizeof g_ui.oneDisplay);
}

// A registry key name from the device key: no backslashes, at most 200 characters.
std::wstring RememberKeyFor(const std::wstring &device) {
    std::wstring k = device.substr(0, 200);
    for (auto &c : k)
        if (c == L'\\' || c < 32) c = L'_';
    return k;
}

// A window of its own for a display (a window per display): where it was last time, else on
// another of this PC's monitors when there is one, else stepped down from the main window.
std::unique_ptr<ViewWindow> MakeDisplayWindow(size_t index, uint64_t display, const std::wstring &title) {
    std::vector<HMONITOR> others;
    const HMONITOR mainMon = MonitorFromWindow(g_ui.hwnd, MONITOR_DEFAULTTONEAREST);
    EnumDisplayMonitors(
        nullptr, nullptr,
        [](HMONITOR m, HDC, LPRECT, LPARAM lp) -> BOOL {
            reinterpret_cast<std::vector<HMONITOR> *>(lp)->push_back(m);
            return TRUE;
        },
        (LPARAM)&others);
    others.erase(std::remove(others.begin(), others.end(), mainMon), others.end());
    RECT r{};
    if (index >= 1 && index - 1 < others.size()) {
        MONITORINFO mi{sizeof mi};
        GetMonitorInfoW(others[index - 1], &mi);
        r = mi.rcWork;
        const LONG dx = (r.right - r.left) / 20, dy = (r.bottom - r.top) / 20;
        InflateRect(&r, -dx, -dy);
    } else {
        GetWindowRect(g_ui.hwnd, &r);
        OffsetRect(&r, 40 * (LONG)index, 40 * (LONG)index);
    }
    HWND h = CreateWindowExW(0, L"QuicRemoteViewerDisplay", title.c_str(), WS_OVERLAPPEDWINDOW, r.left, r.top, r.right - r.left,
                             r.bottom - r.top, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!h) return nullptr;
    auto w = std::make_unique<ViewWindow>(h, g_ui.view);
    std::string err;
    if (!w->Start(g_ui.dev, err)) {
        std::fprintf(stderr, "display window: %s\n", err.c_str());
        w.reset();
        DestroyWindow(h);
        return nullptr;
    }
    DragAcceptFiles(h, g_receiver && g_receiver->CanTransferFiles());
    if (!RestorePlacement(h, display, false)) ShowWindow(h, SW_SHOWNA); // the main window keeps the keyboard
    else if (GetForegroundWindow() == h && g_ui.hwnd) SetForegroundWindow(g_ui.hwnd); // maximized: it took the keyboard
    return w;
}

void DropWindow(uint64_t display, std::unique_ptr<ViewWindow> &w) {
    if (!w) return;
    HWND h = w->Hwnd();
    SavePlacement(h, display);
    w.reset(); // its render thread stops first
    DestroyWindow(h);
}

void UpdateMenu();
void ReleaseAll();

// Streams the displays the layout needs and puts each in its window.
void ApplyLayout() {
    if (!g_receiver || !g_ui.mainWin) return;
    const auto displays = g_receiver->Displays();
    if (displays.empty()) return;
    const bool multi = g_receiver->MultiDisplay() && displays.size() > 1;
    const Arrange arr = multi ? g_ui.arrange : Arrange::One;
    uint64_t one = g_ui.oneDisplay;
    if (!FindDisplay(displays, one)) one = g_receiver->CurrentDisplay();
    if (!FindDisplay(displays, one)) {
        one = displays.front().id;
        for (const auto &d : displays)
            if (d.primary) one = d.id;
    }
    std::vector<uint64_t> ids{one};
    if (arr != Arrange::One)
        for (const auto &d : displays)
            if (d.id != one && !(arr == Arrange::Windows && g_ui.closed.count(d.id))) ids.push_back(d.id);
    if (g_receiver->Show(ids)) ReleaseAll(); // buttons held on one display don't carry over
    const auto shown = g_receiver->Shown();
    if (!shown.empty()) ids = shown;
    g_ui.oneDisplay = ids.front();
    std::vector<RemoteDisplay> inMain;
    for (size_t i = 0; i < ids.size(); i++)
        if (const RemoteDisplay *d = FindDisplay(displays, ids[i]); d && (i == 0 || arr != Arrange::Windows)) inMain.push_back(*d);
    g_ui.mainWin->SetDisplays(inMain);
    g_ui.mainWin->SetScale(g_ui.scale);
    std::vector<uint64_t> own; // displays with a window of their own
    if (arr == Arrange::Windows) own.assign(ids.begin() + 1, ids.end());
    for (auto it = g_ui.extras.begin(); it != g_ui.extras.end();) {
        if (std::find(own.begin(), own.end(), it->first) == own.end()) {
            DropWindow(it->first, it->second);
            it = g_ui.extras.erase(it);
        } else {
            ++it;
        }
    }
    for (size_t i = 0; i < own.size(); i++) {
        const RemoteDisplay *d = FindDisplay(displays, own[i]);
        if (!d) continue;
        // Into the map only once made: creating it sends messages that look windows up there.
        if (!g_ui.extras.count(own[i]))
            if (auto made = MakeDisplayWindow(i + 1, own[i], DisplayTitle(displays, own[i]))) g_ui.extras[own[i]] = std::move(made);
        auto it = g_ui.extras.find(own[i]);
        if (it == g_ui.extras.end()) continue;
        SetWindowTextW(it->second->Hwnd(), DisplayTitle(displays, own[i]).c_str()); // its number may have changed
        it->second->SetDisplays({*d});
        it->second->SetScale(g_ui.scale);
    }
    std::string list, desc = arr == Arrange::One ? "one display" : arr == Arrange::All ? "all displays in one window" : "a window per display";
    for (uint64_t id : ids) list += (list.empty() ? "" : ",") + std::to_string(id);
    SaveView(); // the chosen mode (g_ui.arrange), not the "one" a one-display PC is held to
    const std::string line = desc + " (" + list + "), " + (g_ui.scale == ViewScale::Fit ? "fit" : "actual size") + ", " +
                             std::to_string(1 + g_ui.extras.size()) + " window(s)";
    static std::string lastLine;
    if (line != lastLine) {
        lastLine = line;
        std::printf("view: %s\n", line.c_str());
        std::fflush(stdout);
    }
    UpdateMenu();
}

void ShowDisplay(size_t index) {
    if (!g_receiver) return;
    const auto displays = g_receiver->Displays();
    if (index >= displays.size()) return;
    const uint64_t id = displays[index].id;
    if (g_ui.arrange == Arrange::Windows && g_receiver->MultiDisplay() && displays.size() > 1) {
        // Each display has its window: bring that one forward (open it again if it was closed).
        if (g_ui.closed.erase(id)) ApplyLayout();
        auto it = g_ui.extras.find(id);
        SetForegroundWindow(it != g_ui.extras.end() ? it->second->Hwnd() : g_ui.hwnd);
        return;
    }
    g_ui.arrange = Arrange::One;
    g_ui.oneDisplay = id;
    ApplyLayout();
}

void UpdateMenu() {
    if (!g_ui.menu) return;
    const bool control = CanControl();
    const bool paste = g_receiver && (g_receiver->Permissions() & QR_PERM_KEYPASTE);
    const UINT c = control ? MF_ENABLED : MF_GRAYED, p = paste ? MF_ENABLED : MF_GRAYED;
    EnableMenuItem(g_ui.menu, kCmdSas, c);
    EnableMenuItem(g_ui.menu, kCmdTypeUnicode, p);
    EnableMenuItem(g_ui.menu, kCmdTypeKeys, p);
    EnableMenuItem(g_ui.menu, kCmdStopTyping, p);
    EnableMenuItem(g_ui.menu, kCmdRemoteCursor, c);
    EnableMenuItem(g_ui.menu, kCmdWindowsKey, c);
    CheckMenuItem(g_ui.menu, kCmdRemoteCursor, (g_ui.remoteCursor || !control) ? MF_CHECKED : MF_UNCHECKED);
    CheckMenuItem(g_ui.menu, kCmdWindowsKey, g_ui.sendWindowsKey ? MF_CHECKED : MF_UNCHECKED);
    const bool clip = g_receiver && g_receiver->CanShareClipboard(), files = g_receiver && g_receiver->CanTransferFiles();
    EnableMenuItem(g_ui.menu, kCmdShareClipboard, clip ? MF_ENABLED : MF_GRAYED);
    CheckMenuItem(g_ui.menu, kCmdShareClipboard, g_ui.shareClipboard ? MF_CHECKED : MF_UNCHECKED);
    CheckMenuItem(g_ui.menu, kCmdShortcuts, g_ui.shortcuts ? MF_CHECKED : MF_UNCHECKED);
    for (UINT id : {kCmdSendFiles, kCmdGetFiles, kCmdCancelFiles}) EnableMenuItem(g_ui.menu, id, files ? MF_ENABLED : MF_GRAYED);
    if (g_ui.hwnd) DragAcceptFiles(g_ui.hwnd, files);
    for (auto &[id, w] : g_ui.extras) DragAcceptFiles(w->Hwnd(), files);
    const bool multi = g_receiver && g_receiver->MultiDisplay() && g_receiver->Displays().size() > 1;
    for (UINT id : {kCmdArrangeAll, kCmdArrangeWindows}) EnableMenuItem(g_ui.menu, id, multi ? MF_ENABLED : MF_GRAYED);
    CheckMenuRadioItem(g_ui.menu, kCmdFit, kCmdActual, g_ui.scale == ViewScale::Fit ? kCmdFit : kCmdActual, MF_BYCOMMAND);
    const Arrange arr = multi ? g_ui.arrange : Arrange::One;
    CheckMenuRadioItem(g_ui.menu, kCmdArrangeOne, kCmdArrangeWindows,
                       arr == Arrange::One ? kCmdArrangeOne : arr == Arrange::All ? kCmdArrangeAll : kCmdArrangeWindows, MF_BYCOMMAND);
    UpdateDisplayMenu();
    const UINT speed = g_ui.typeIntervalMs <= 5 ? kCmdSpeedFast : g_ui.typeIntervalMs >= 60 ? kCmdSpeedSlow : kCmdSpeedNormal;
    CheckMenuRadioItem(g_ui.menu, kCmdSpeedFast, kCmdSpeedSlow, speed, MF_BYCOMMAND);
    const bool hear = g_receiver && g_receiver->CanHearSound();
    ModifyMenuW(g_ui.menu, kCmdSound, MF_BYCOMMAND | MF_STRING | (hear ? MF_ENABLED : MF_GRAYED), kCmdSound,
                hear && g_receiver->SoundOn() ? L"Sound: on" : L"Sound: off");
    const bool priv = g_receiver && g_receiver->CanUsePrivacy();
    ModifyMenuW(g_ui.menu, kCmdPrivacy, MF_BYCOMMAND | MF_STRING | (priv ? MF_ENABLED : MF_GRAYED), kCmdPrivacy,
                priv && g_receiver->PrivacyOn() ? L"Privacy: on" : L"Privacy: off");
    DrawMenuBar(g_ui.hwnd);
}

HMENU BuildMenu() {
    HMENU bar = CreateMenu(), actions = CreatePopupMenu(), speed = CreatePopupMenu(), options = CreatePopupMenu();
    g_ui.displayMenu = CreatePopupMenu();
    g_ui.viewMenu = CreatePopupMenu();
    AppendMenuW(g_ui.viewMenu, MF_STRING, kCmdFit, L"Fit to window");
    AppendMenuW(g_ui.viewMenu, MF_STRING, kCmdActual, L"Actual size (the view follows the pointer)");
    AppendMenuW(g_ui.viewMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(g_ui.viewMenu, MF_STRING, kCmdArrangeOne, L"One display at a time");
    AppendMenuW(g_ui.viewMenu, MF_STRING, kCmdArrangeAll, L"All displays in one window\tCtrl+Shift+0");
    AppendMenuW(g_ui.viewMenu, MF_STRING, kCmdArrangeWindows, L"A window per display");
    AppendMenuW(actions, MF_STRING, kCmdSas, L"Send Ctrl+Alt+Del");
    AppendMenuW(actions, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(actions, MF_STRING, kCmdTypeUnicode, L"Type the clipboard\tCtrl+Shift+V");
    AppendMenuW(actions, MF_STRING, kCmdTypeKeys, L"Type the clipboard as key presses (VM, iDRAC and iLO consoles)");
    AppendMenuW(actions, MF_STRING, kCmdStopTyping, L"Stop typing\tEsc");
    AppendMenuW(speed, MF_STRING, kCmdSpeedFast, L"Fast");
    AppendMenuW(speed, MF_STRING, kCmdSpeedNormal, L"Normal");
    AppendMenuW(speed, MF_STRING, kCmdSpeedSlow, L"Slow (for consoles that drop keys)");
    AppendMenuW(actions, MF_POPUP, (UINT_PTR)speed, L"Typing speed");
    AppendMenuW(actions, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(actions, MF_STRING, kCmdSendFiles, L"Send files to the PC...");
    AppendMenuW(actions, MF_STRING, kCmdGetFiles, L"Get the files copied on the PC...");
    AppendMenuW(actions, MF_STRING, kCmdCancelFiles, L"Stop sending files");
    AppendMenuW(options, MF_STRING, kCmdRemoteCursor, L"Show the PC's mouse pointer");
    AppendMenuW(options, MF_STRING, kCmdWindowsKey, L"Send the Windows key to the PC");
    AppendMenuW(options, MF_STRING, kCmdShareClipboard, L"Share the clipboard");
    AppendMenuW(options, MF_STRING, kCmdShortcuts, L"Viewer shortcuts (Ctrl+Shift+V, Ctrl+Shift+1-9)");
    AppendMenuW(bar, MF_POPUP, (UINT_PTR)actions, L"Actions");
    AppendMenuW(bar, MF_POPUP, (UINT_PTR)g_ui.displayMenu, L"Display");
    AppendMenuW(bar, MF_POPUP, (UINT_PTR)g_ui.viewMenu, L"View");
    AppendMenuW(bar, MF_POPUP, (UINT_PTR)options, L"Options");
    AppendMenuW(bar, MF_STRING | MF_GRAYED, kCmdSound, L"Sound: off"); // a button on the bar, not a menu
    AppendMenuW(bar, MF_STRING | MF_GRAYED, kCmdPrivacy, L"Privacy: off");
    return bar;
}

void OnCommand(UINT id) {
    switch (id) {
    case kCmdSas:
        if (CanControl()) {
            qr_msg m{};
            m.type = QR_MSG_SAS;
            g_receiver->Send(m);
        }
        break;
    case kCmdTypeUnicode: TypeClipboard(QR_TYPE_UNICODE); break;
    case kCmdTypeKeys: TypeClipboard(QR_TYPE_KEYCODES); break;
    case kCmdStopTyping:
        if (g_receiver) g_receiver->AbortTyping();
        break;
    case kCmdSpeedFast: g_ui.typeIntervalMs = 5; break;
    case kCmdSpeedNormal: g_ui.typeIntervalMs = 20; break;
    case kCmdSpeedSlow: g_ui.typeIntervalMs = 60; break;
    case kCmdRemoteCursor:
        g_ui.remoteCursor = !g_ui.remoteCursor;
        if (g_receiver) g_receiver->SetShowRemoteCursor(g_ui.remoteCursor);
        break;
    case kCmdWindowsKey: g_ui.sendWindowsKey = !g_ui.sendWindowsKey; break;
    case kCmdShareClipboard:
        g_ui.shareClipboard = !g_ui.shareClipboard;
        if (g_receiver) g_receiver->SetShareClipboard(g_ui.shareClipboard);
        break;
    case kCmdShortcuts: g_ui.shortcuts = !g_ui.shortcuts; break;
    case kCmdSound:
        if (g_receiver && g_receiver->CanHearSound()) {
            g_ui.sound = !g_receiver->SoundOn();
            g_receiver->SetSound(g_ui.sound);
            UpdateMenu();
        }
        break;
    case kCmdPrivacy:
        if (g_receiver && g_receiver->CanUsePrivacy()) {
            g_ui.privacy = !g_receiver->PrivacyOn();
            g_receiver->SetPrivacy(g_ui.privacy);
        }
        break;
    case kCmdSendFiles:
        if (g_receiver && g_receiver->CanTransferFiles()) {
            auto files = PickFiles(g_ui.hwnd);
            if (!files.empty()) g_receiver->SendFiles(std::move(files));
        }
        break;
    case kCmdGetFiles:
        if (g_receiver && g_receiver->CanTransferFiles()) {
            std::wstring folder = PickFolder(g_ui.hwnd);
            if (!folder.empty()) g_receiver->GetCopiedFiles(folder);
        }
        break;
    case kCmdCancelFiles:
        if (g_receiver) g_receiver->CancelFiles();
        break;
    case kCmdFit:
    case kCmdActual:
        g_ui.scale = id == kCmdFit ? ViewScale::Fit : ViewScale::Actual;
        ApplyLayout();
        break;
    case kCmdArrangeOne:
    case kCmdArrangeAll:
    case kCmdArrangeWindows:
        g_ui.arrange = id == kCmdArrangeOne ? Arrange::One : id == kCmdArrangeAll ? Arrange::All : Arrange::Windows;
        g_ui.closed.clear();
        ApplyLayout();
        break;
    case kCmdToggleAll:
        g_ui.arrange = g_ui.arrange == Arrange::All ? Arrange::One : Arrange::All;
        g_ui.closed.clear();
        ApplyLayout();
        break;
    default:
        if (id >= kCmdDisplayFirst && id < kCmdDisplayFirst + QR_MAX_DISPLAYS) ShowDisplay(id - kCmdDisplayFirst);
        else return;
    }
    UpdateMenu();
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_SIZE:
        if (ViewWindow *w = WindowOf(hwnd)) w->Resized();
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_EXITSIZEMOVE:
        if (hwnd == g_ui.hwnd) SavePlacement(hwnd, 0);
        else
            for (auto &[id, w] : g_ui.extras)
                if (w->Hwnd() == hwnd) SavePlacement(hwnd, id);
        return 0;
    case WM_MOUSEMOVE:
        if (ViewWindow *w = WindowOf(hwnd)) w->PointerAt(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
        SendMouse(hwnd, QR_MOUSE_MOVE, GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
        return 0;
    case WM_LBUTTONDOWN:
    case WM_MBUTTONDOWN:
    case WM_RBUTTONDOWN:
    case WM_XBUTTONDOWN:
    case WM_LBUTTONUP:
    case WM_MBUTTONUP:
    case WM_RBUTTONUP:
    case WM_XBUTTONUP: {
        const bool down = msg == WM_LBUTTONDOWN || msg == WM_MBUTTONDOWN || msg == WM_RBUTTONDOWN || msg == WM_XBUTTONDOWN;
        uint64_t b = QR_BUTTON_LEFT;
        if (msg == WM_MBUTTONDOWN || msg == WM_MBUTTONUP) b = QR_BUTTON_MIDDLE;
        else if (msg == WM_RBUTTONDOWN || msg == WM_RBUTTONUP) b = QR_BUTTON_RIGHT;
        else if (msg == WM_XBUTTONDOWN || msg == WM_XBUTTONUP) b = GET_XBUTTON_WPARAM(wp) == XBUTTON2 ? QR_BUTTON_X2 : QR_BUTTON_X1;
        const uint32_t bit = 1u << b;
        if (down) {
            qr_mouse probe{};
            if (CanControl() && ToDisplay(hwnd, GET_X_LPARAM(lp), GET_Y_LPARAM(lp), false, probe)) {
                SendMouse(hwnd, QR_MOUSE_DOWN, GET_X_LPARAM(lp), GET_Y_LPARAM(lp), b);
                g_ui.buttons |= bit;
                SetCapture(hwnd); // a drag keeps going outside the window
            }
        } else if (g_ui.buttons & bit) {
            SendMouse(hwnd, QR_MOUSE_UP, GET_X_LPARAM(lp), GET_Y_LPARAM(lp), b);
            g_ui.buttons &= ~bit;
            if (!g_ui.buttons) ReleaseCapture();
        }
        return msg == WM_XBUTTONDOWN || msg == WM_XBUTTONUP ? TRUE : 0;
    }
    case WM_MOUSEWHEEL:
    case WM_MOUSEHWHEEL: {
        POINT p{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)}; // screen coordinates for wheel messages
        ScreenToClient(hwnd, &p);
        SendMouse(hwnd, msg == WM_MOUSEWHEEL ? QR_MOUSE_WHEEL : QR_MOUSE_HWHEEL, p.x, p.y, 0, GET_WHEEL_DELTA_WPARAM(wp));
        return 0;
    }
    case WM_CAPTURECHANGED:
        if (g_ui.buttons && (HWND)lp != hwnd) ReleaseAll();
        return 0;
    case WM_ACTIVATE:
        // Moving to another of the viewer's windows keeps what is held (Shift while clicking there).
        if (LOWORD(wp) == WA_INACTIVE && !IsOurs((HWND)lp)) ReleaseAll();
        return DefWindowProcW(hwnd, msg, wp, lp);
    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT) {
            ApplyCursor();
            return TRUE;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    case kMsgCursor: {
        POINT p;
        RECT cr;
        GetCursorPos(&p);
        if (HWND under = WindowFromPoint(p); IsOurs(under)) {
            ScreenToClient(under, &p);
            GetClientRect(under, &cr);
            if (PtInRect(&cr, p)) ApplyCursor();
        }
        return 0;
    }
    case kMsgPermissions: // WELCOME: the displays are known, and what this session may do
        ApplyLayout();
        UpdateMenu();
        return 0;
    case kMsgSound: // the host turned the sound on, off, or couldn't
        if (g_receiver && !g_receiver->SoundOn()) g_ui.sound = false;
        UpdateMenu();
        return 0;
    case kMsgPrivacy: // privacy mode went on, off, or couldn't
        if (g_receiver) g_ui.privacy = g_receiver->PrivacyOn();
        UpdateMenu();
        return 0;
    case kMsgLayout:
    case kMsgDisplays: // a display plugged in, removed or resized: streams and windows follow
        ApplyLayout();
        return 0;
    case WM_DROPFILES: {
        HDROP drop = (HDROP)wp;
        std::vector<std::wstring> paths;
        UINT n = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
        for (UINT i = 0; i < n; i++) {
            UINT len = DragQueryFileW(drop, i, nullptr, 0);
            std::wstring p(len, L'\0');
            DragQueryFileW(drop, i, p.data(), len + 1);
            paths.push_back(p);
        }
        DragFinish(drop);
        if (g_receiver && !paths.empty()) g_receiver->SendFiles(std::move(paths));
        return 0;
    }
    case WM_KEYDOWN:
        // Watching only: the hook isn't taking keys, so the display shortcuts arrive here.
        if (g_ui.shortcuts && !CanControl() && wp >= '0' && wp <= '9' && (GetKeyState(VK_CONTROL) & 0x8000) && (GetKeyState(VK_SHIFT) & 0x8000)) {
            if (wp == '0') PostMessageW(g_ui.hwnd, WM_COMMAND, kCmdToggleAll, 0);
            else ShowDisplay((size_t)(wp - '1'));
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    case WM_COMMAND:
        if (HIWORD(wp) == 0) OnCommand(LOWORD(wp));
        return 0;
    case WM_CLOSE:
        if (hwnd != g_ui.hwnd) {
            // A display's own window: stop showing that display (Ctrl+Shift+N opens it again).
            for (auto &[id, w] : g_ui.extras)
                if (w->Hwnd() == hwnd) g_ui.closed.insert(id);
            PostMessageW(g_ui.hwnd, kMsgLayout, 0, 0);
            return 0;
        }
        SavePlacement(hwnd, 0);
        for (auto &[id, w] : g_ui.extras) SavePlacement(w->Hwnd(), id);
        return DefWindowProcW(hwnd, msg, wp, lp);
    case WM_DESTROY:
        if (hwnd == g_ui.hwnd) PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

// --clip-picture: a 320x200 test picture (colour bands and a diagonal) on this PC's clipboard.
void PutTestPicture(HWND owner) {
    const int w = 320, h = 200;
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, sizeof(BITMAPINFOHEADER) + (size_t)w * h * 4);
    if (!g) return;
    auto *bi = (BITMAPINFOHEADER *)GlobalLock(g);
    *bi = BITMAPINFOHEADER{sizeof(BITMAPINFOHEADER), w, h, 1, 32, BI_RGB};
    auto *px = (uint32_t *)(bi + 1);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) px[(size_t)(h - 1 - y) * w + x] = (x == y) ? 0xFFFFFF : (0xFF0000u >> ((x / 40) % 3 * 8));
    GlobalUnlock(g);
    if (OpenClipboard(owner)) {
        EmptyClipboard();
        if (!SetClipboardData(CF_DIB, g)) GlobalFree(g);
        CloseClipboard();
    } else {
        GlobalFree(g);
    }
}

// --input-test: a fixed sequence, one step at a time from the main loop.
struct InputTest {
    int step = 0;
    uint64_t intervalMs = 20;
    std::vector<std::wstring> send;
    std::wstring get;
    bool clipPicture = false;
    size_t notesBefore = 0;
    uint64_t atUs = 0, startUs = 0;
    bool finished = false, failed = false;

    void mouse(uint64_t action, uint64_t id, int x, int y, uint64_t button = 0) {
        qr_msg m{};
        m.type = QR_MSG_MOUSE;
        m.u.mouse.display_id = id;
        m.u.mouse.action = action;
        m.u.mouse.x = (uint64_t)x;
        m.u.mouse.y = (uint64_t)y;
        m.u.mouse.button = button;
        g_receiver->Send(m);
    }
    void key(uint32_t scan, bool down) {
        qr_msg m{};
        m.type = QR_MSG_KEY;
        m.u.key.scan = scan;
        m.u.key.down = down ? 1 : 0;
        g_receiver->Send(m);
    }
    void tick() {
        const uint64_t now = NowUs();
        if (finished) return;
        if (!startUs) startUs = now;
        if (now - startUs > 240000000) {
            std::printf("input test: gave up at step %d\n", step);
            finished = failed = true;
            return;
        }
        int dw, dh;
        uint64_t id;
        if (!g_receiver->Geometry(id, dw, dh) || !(g_receiver->Permissions() & QR_PERM_CONTROL)) return;
        if (now < atUs) return;
        auto next = [&](uint64_t waitMs) {
            step++;
            atUs = now + waitMs * 1000;
        };
        static const char unicodeText[] = "QuicRemote input test\tcaf\xc3\xa9 na\xc3\xafve r\xc3\xa9sum\xc3\xa9 \xe2\x9c\x93 \xf0\x9f\x98\x80\nline 2\n";
        static const char keyText[] = "keycodes: P@ss_w0rd! {[]} ~`'\"<>|\\ end\n";
        switch (step) {
        case 0:
            std::printf("input test: display %llu is %dx%d\n", (unsigned long long)id, dw, dh);
            next(1000);
            break;
        case 1: mouse(QR_MOUSE_MOVE, id, 10, 10); std::printf("input test: pointer to 10,10\n"); next(400); break;
        case 2: mouse(QR_MOUSE_MOVE, id, dw / 2, dh / 2); std::printf("input test: pointer to %d,%d\n", dw / 2, dh / 2); next(400); break;
        case 3: mouse(QR_MOUSE_MOVE, id, dw - 11, dh - 11); std::printf("input test: pointer to %d,%d\n", dw - 11, dh - 11); next(400); break;
        case 4: mouse(QR_MOUSE_MOVE, id, dw / 2, dh / 2); next(400); break;
        case 5:
            mouse(QR_MOUSE_DOWN, id, dw / 2, dh / 2, QR_BUTTON_LEFT);
            mouse(QR_MOUSE_UP, id, dw / 2, dh / 2, QR_BUTTON_LEFT);
            std::printf("input test: clicked the middle; the PC's pointer is \"%s\"\n", g_receiver->CursorShape().c_str());
            next(600);
            break;
        case 6:
            g_receiver->TypeText(QR_TYPE_UNICODE, intervalMs, unicodeText);
            std::printf("input test: typing Unicode\n");
            next(200);
            break;
        case 7:
            if (g_receiver->Typing()) break;
            g_receiver->TypeText(QR_TYPE_KEYCODES, intervalMs, keyText);
            std::printf("input test: typing key presses\n");
            next(200);
            break;
        case 8:
            if (g_receiver->Typing()) break;
            key(0x1D, true); // Ctrl+S
            key(0x1F, true);
            key(0x1F, false);
            key(0x1D, false);
            std::printf("input test: pressed Ctrl+S\n");
            next(1500);
            break;
        // Files from the PC first: the clipboard steps after it replace the PC's copied files.
        case 9:
            notesBefore = g_receiver->Notes().size();
            if (get.empty() || !g_receiver->CanTransferFiles()) {
                step = 11;
                break;
            }
            g_receiver->GetCopiedFiles(get);
            std::printf("input test: asked for the PC's copied files\n");
            next(200);
            break;
        case 11:
            notesBefore = g_receiver->Notes().size();
            if (send.empty() || !g_receiver->CanTransferFiles()) {
                step = 13;
                break;
            }
            g_receiver->SendFiles(send);
            std::printf("input test: sending %zu path(s)\n", send.size());
            next(200);
            break;
        case 10:
        case 12:
        case 16: {
            // Wait for the batch's summary (the PC's, "the PC: ...", or ours, "Sent ..."), then
            // for the PC's clipboard.
            const auto notes = g_receiver->Notes();
            bool done = false;
            for (size_t i = notesBefore; i < notes.size(); i++) {
                const std::string &n = notes[i];
                if (step == 10)
                    done |= n.rfind("the PC: Sent ", 0) == 0 || n.rfind("the PC: No files", 0) == 0 || n.rfind("the PC: 0 of", 0) == 0 ||
                            n.find(" files sent; ") != std::string::npos;
                else if (step == 12) done |= n.rfind("Sent ", 0) == 0 || n.find(" files sent; ") != std::string::npos;
                else done |= n.rfind("text copied on the PC", 0) == 0;
            }
            if (done || (step == 16 && now - atUs > 5000000)) next(500);
            break;
        }
        case 13:
            if (clipPicture) {
                PutTestPicture(g_ui.hwnd); // the PC should get it as a picture
                std::printf("input test: copied a test picture here\n");
            }
            next(clipPicture ? 2000 : 0);
            break;
        case 14:
            notesBefore = g_receiver->Notes().size();
            key(0x1D, true); // Ctrl+A, Ctrl+C: the PC's clipboard should come here
            key(0x1E, true);
            key(0x1E, false);
            key(0x2E, true);
            key(0x2E, false);
            key(0x1D, false);
            std::printf("input test: pressed Ctrl+A, Ctrl+C\n");
            next(200);
            break;
        case 15:
            step = 16;
            break;
        default:
            std::printf("input test: finished\n");
            finished = true;
            break;
        }
        std::fflush(stdout);
    }
};

std::wstring widen(const std::string &s) {
    std::wstring w(s.size() + 1, L'\0');
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), (int)w.size());
    w.resize(n > 0 ? (size_t)n : 0);
    return w;
}

// The box over the window while a lost connection is tried again: how long it keeps trying, and
// Cancel. Main thread only; its messages go through the main loop's pump.
class ReconnectBox {
  public:
    ~ReconnectBox() { Hide(); }
    bool Visible() const { return box_ != nullptr; }
    bool Cancelled() const { return cancelled_; }

    // Shows it over owner (once), then says how many seconds are left.
    void Show(HWND owner, const std::wstring &pc, int secondsLeft) {
        if (!box_ && owner) create(owner);
        if (!box_ || secondsLeft == shown_) return;
        shown_ = secondsLeft;
        wchar_t left[32];
        swprintf_s(left, L"%d:%02d", secondsLeft / 60, secondsLeft % 60);
        const std::wstring text = L"Reconnecting" + (pc.empty() ? std::wstring() : L" to " + pc) +
                                  L"…\n\nThe connection to the PC was lost. It may be switching to another user or "
                                  L"restarting. Trying again for another " +
                                  left + L".";
        SetWindowTextW(label_, text.c_str());
    }

    void Hide() {
        if (box_) DestroyWindow(box_);
        box_ = label_ = nullptr;
        if (font_) DeleteObject(font_);
        font_ = nullptr;
        shown_ = -1;
    }

  private:
    static constexpr int kCancel = 1;

    static LRESULT CALLBACK Proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
        auto *self = reinterpret_cast<ReconnectBox *>(GetWindowLongPtrW(h, GWLP_USERDATA));
        if (msg == WM_NCCREATE) {
            self = static_cast<ReconnectBox *>(reinterpret_cast<CREATESTRUCTW *>(lp)->lpCreateParams);
            SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        if (self && ((msg == WM_COMMAND && LOWORD(wp) == kCancel) || msg == WM_CLOSE)) {
            self->cancelled_ = true;
            return 0;
        }
        if (msg == WM_CTLCOLORSTATIC) return reinterpret_cast<LRESULT>(GetSysColorBrush(COLOR_WINDOW));
        return DefWindowProcW(h, msg, wp, lp);
    }

    void create(HWND owner) {
        static bool registered = false;
        HINSTANCE inst = GetModuleHandleW(nullptr);
        if (!registered) {
            WNDCLASSEXW wc{sizeof wc};
            wc.lpfnWndProc = Proc;
            wc.hInstance = inst;
            wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
            wc.hbrBackground = GetSysColorBrush(COLOR_WINDOW);
            wc.lpszClassName = L"QuicRemoteReconnect";
            registered = RegisterClassExW(&wc) != 0;
        }
        const UINT dpi = GetDpiForWindow(owner) ? GetDpiForWindow(owner) : 96;
        auto px = [dpi](int v) { return MulDiv(v, (int)dpi, 96); };
        NONCLIENTMETRICSW ncm{sizeof ncm};
        if (SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof ncm, &ncm, 0, dpi)) font_ = CreateFontIndirectW(&ncm.lfMessageFont);
        const int w = px(420), h = px(170);
        RECT r{};
        GetWindowRect(owner, &r);
        const int x = r.left + ((r.right - r.left) - w) / 2, y = r.top + ((r.bottom - r.top) - h) / 2;
        box_ = CreateWindowExW(WS_EX_DLGMODALFRAME, L"QuicRemoteReconnect", g_appName.c_str(), WS_POPUP | WS_CAPTION | WS_SYSMENU,
                               x, y, w, h, owner, nullptr, inst, this);
        if (!box_) return;
        RECT c{};
        GetClientRect(box_, &c);
        label_ = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_LEFT, px(16), px(14), c.right - px(32),
                                 c.bottom - px(64), box_, nullptr, inst, nullptr);
        HWND cancel = CreateWindowExW(0, L"BUTTON", L"Cancel", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
                                      c.right - px(16 + 88), c.bottom - px(12 + 28), px(88), px(28), box_,
                                      reinterpret_cast<HMENU>(static_cast<INT_PTR>(kCancel)), inst, nullptr);
        for (HWND ctl : {label_, cancel})
            if (font_) SendMessageW(ctl, WM_SETFONT, reinterpret_cast<WPARAM>(font_), TRUE);
        ShowWindow(box_, SW_SHOWNORMAL);
    }

    HWND box_ = nullptr, label_ = nullptr;
    HFONT font_ = nullptr;
    bool cancelled_ = false;
    int shown_ = -1;
};
} // namespace

int main(int argc, char **argv) {
    const bool logFile = LogToFileIfNoConsole();
    Args a;
    if (!parse(argc, argv, a)) {
        bool linkGiven = false; // most likely from a browser: no console to read the usage on
        bool headless = false;
        for (int i = 1; i < argc; i++) {
            linkGiven = linkGiven || std::strcmp(argv[i], "--link") == 0;
            headless = headless || std::strcmp(argv[i], "--headless") == 0;
            if (std::strcmp(argv[i], "--app-name") == 0 && i + 1 < argc && GoodAppName(argv[i + 1])) g_appName = widen(argv[i + 1]);
        }
        if (linkGiven && !headless)
            MessageBoxW(nullptr, (L"This " + g_appName + L" link can't be opened: the viewer was started the wrong way.").c_str(),
                        g_appName.c_str(), MB_OK | MB_ICONERROR);
        std::fprintf(stderr, "usage: QuicRemoteViewer (--connect H:P | --relay H:P --token HEX) --pin HEX [--display N]\n"
                             "       [--layout one|all|windows] [--scale fit|actual]\n"
                             "       [--headless --seconds N] [--same-clock] [--stamp] [--software-decode] [--decoder-copy | --no-decoder-copy]\n"
                             "       [--decoder mf|ffmpeg] [--no-hevc]\n"
                             "       [--no-direct] [--relay-tcp] [--reconnect]\n"
                             "       [--bbr] [--name TEXT]\n"
                             "       [--csv FILE] [--psnr DIR] [--no-corruption-check] [--vp-quality] [--secret HEX | --grant-file FILE] [--remote-cursor] [--no-clipboard]\n"
                             "       [--input-test [--test-interval MS] [--send PATH]... [--get FOLDER] [--clip-picture]]\n"
                             "       [--device KEY] [--no-remember] [--send-at S] [--status-log] [--no-bulk-pacing]\n"
                             "       [--sound] [--sound-to-speaker] [--privacy] [--privacy-at S] [--privacy-off-at S] [--luma]\n"
                             "   or: QuicRemoteViewer [--headless --seconds N] [--app-name NAME] --trust-key HEX[,HEX] --link quicremote://connect?...\n"
                             "   or: QuicRemoteViewer --register-links HEX[,HEX] | --unregister-links\n");
        return 2;
    }
    SetScalingQuality(a.vpQuality);
    if (!a.appName.empty()) g_appName = widen(a.appName);
    if (a.unregisterLinks || !a.registerLinks.empty()) {
        std::string err;
        if (a.unregisterLinks) {
            if (!qr::UnregisterLinks(err)) return std::fprintf(stderr, "%s\n", err.c_str()), 1;
            std::printf("quicremote:// links: removed for this user\n");
            return 0;
        }
        wchar_t exe[MAX_PATH];
        const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
        if (n == 0 || n >= MAX_PATH) return std::fprintf(stderr, "cannot find this program's path\n"), 1;
        if (!qr::RegisterLinks(exe, a.registerLinks, err)) return std::fprintf(stderr, "%s\n", err.c_str()), 1;
        std::printf("quicremote:// links now open %ls for this user\n", exe);
        return 0;
    }
    qr::SessionLink link;
    if (!a.link.empty()) {
        std::string why;
        if (!qr::ParseSessionLink(a.link, link, why) || !qr::CheckSessionLink(link, a.trustKey, qr::UnixNow(), why)) {
            std::fprintf(stderr, "link: %s\n", why.c_str());
            if (!a.headless)
                MessageBoxW(nullptr, (L"This " + g_appName + L" link can't be opened:\n\n" + widen(why)).c_str(), g_appName.c_str(), MB_OK | MB_ICONERROR);
            return 2;
        }
        std::printf("link: %s, device %llu, session for %s\n", link.relay.c_str(), (unsigned long long)link.deviceId, link.tech.c_str());
        a.relay = link.relay;
        for (uint8_t b : link.relayToken) {
            char x[3];
            std::snprintf(x, sizeof x, "%02x", b);
            a.token += x;
        }
        a.pin = link.pin;
        if (!link.tech.empty()) a.name = link.tech; // what the PC shows: the signed technician's name
        if (a.device.empty()) a.device = "device-" + std::to_string(link.deviceId);
        g_titleName = link.name;
    }
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    KeepFineTimers();
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED); // the file dialogs
    std::vector<uint8_t> pin, secret;
    if (!ParseHex(a.pin, pin) || pin.size() != 32) {
        std::fprintf(stderr, "--pin must be the host's 64-hex-digit fingerprint\n");
        return 2;
    }
    if (!a.grantFile.empty()) {
        if (!a.secret.empty()) {
            std::fprintf(stderr, "--grant-file and --secret: one or the other\n");
            return 2;
        }
        if (!ReadGrantFile(a.grantFile, secret)) {
            std::fprintf(stderr, "--grant-file: cannot read a token from %s\n", a.grantFile.c_str());
            return 2;
        }
    }
    if (!a.link.empty()) secret = link.grant;
    if (!a.secret.empty() && (!ParseHex(a.secret, secret) || secret.size() > QR_MAX_GRANT)) {
        std::fprintf(stderr, "--secret must be hex\n");
        return 2;
    }
    std::string host, err;
    uint16_t port = 0, localPort = 0;
    if (!split(a.relay.empty() ? a.connect : a.relay, host, port)) {
        std::fprintf(stderr, "bad address\n");
        return 2;
    }
    if (!QuicInit(err)) {
        std::fprintf(stderr, "QuicInit: %s\n", err.c_str());
        return 1;
    }

    // One device for decoding and drawing; MF uses it from its own threads.
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                                   nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    if (FAILED(hr))
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                               nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    if (FAILED(hr)) {
        std::fprintf(stderr, "D3D11CreateDevice failed (0x%08lx)\n", (unsigned long)hr);
        return 1;
    }
    ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(dev.As(&mt))) mt->SetMultithreadProtected(TRUE);

    HWND hwnd = nullptr;
    g_ui.dev = dev.Get();
    g_ui.arrange = a.layout == "all" ? Arrange::All : a.layout == "windows" ? Arrange::Windows : Arrange::One;
    g_ui.scale = a.scale == "actual" ? ViewScale::Actual : ViewScale::Fit;
    if (a.remember && !a.headless) {
        g_rememberKey = RememberKeyFor(widen(!a.device.empty() ? a.device : !a.connect.empty() ? a.connect : ""));
        const std::wstring layout = ReadText(L"layout"), scale = ReadText(L"scale");
        uint64_t display = 0;
        if (!a.layoutGiven && !layout.empty()) g_ui.arrange = layout == L"all" ? Arrange::All : layout == L"windows" ? Arrange::Windows : Arrange::One;
        if (!a.scaleGiven && !scale.empty()) g_ui.scale = scale == L"actual" ? ViewScale::Actual : ViewScale::Fit;
        if (!a.display && ReadValue(L"display", REG_QWORD, &display, sizeof display)) a.display = display;
        if (!layout.empty())
            std::printf("remembered for this device: %ls, %ls, display %llu\n", layout.c_str(), scale.c_str(), (unsigned long long)display);
    }
    if (!a.headless) {
        WNDCLASSEXW wc{sizeof wc};
        wc.lpfnWndProc = WndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"QuicRemoteViewer";
        RegisterClassExW(&wc);
        wc.lpszClassName = L"QuicRemoteViewerDisplay"; // a display's own window: no menu
        RegisterClassExW(&wc);
        g_ui.menu = BuildMenu();
        hwnd = CreateWindowExW(0, L"QuicRemoteViewer", g_appName.c_str(), WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 1280, 760, nullptr,
                               g_ui.menu, wc.hInstance, nullptr);
        g_ui.hwnd = hwnd;
        g_ui.remoteCursor = a.remoteCursor;
        g_ui.shareClipboard = !a.noClipboard;
        if (hwnd) {
            g_ui.mainWin = std::make_unique<ViewWindow>(hwnd, g_ui.view);
            if (!g_ui.mainWin->Start(dev.Get(), err)) g_ui.mainWin.reset();
        }
        if (!g_ui.mainWin) {
            std::fprintf(stderr, "window: %s\n", err.c_str());
            return 1;
        }
        if (!RestorePlacement(hwnd, 0, true)) ShowWindow(hwnd, SW_SHOWNORMAL);
    }

    ViewerOptions vo;
    vo.name = a.name;
    if (a.display) vo.displays = {a.display};
    vo.allDisplays = g_ui.arrange != Arrange::One;
    vo.softwareDecode = a.softwareDecode;
    vo.decoderCopy = a.decoderCopy;
    vo.sameClock = a.sameClock;
    vo.readStamp = a.stamp;
    vo.csvPath = a.csv;
    vo.psnrDir = a.psnrDir;
    vo.corruptionCheck = a.corruptionCheck;
    vo.hevc = !a.noHevc;
    vo.h264Ffmpeg = a.h264Ffmpeg;
    vo.grant = secret;
    vo.showRemoteCursor = a.remoteCursor;
    vo.notify = hwnd;
    vo.shareClipboard = !a.noClipboard;
    vo.sound = a.sound;
    vo.soundToSpeaker = !a.headless || a.soundToSpeaker;
    g_ui.sound = a.sound;
    vo.privacy = a.privacy;
    vo.luma = a.luma && a.headless;
    g_ui.privacy = a.privacy;
    if (hwnd) {
        // Every key while the window is in front, the Windows key and Alt+Tab included.
        g_ui.hook = SetWindowsHookExW(WH_KEYBOARD_LL, KeyboardHook, GetModuleHandleW(nullptr), 0);
    }
    // A window whose connection drops after it worked (the PC's host restarted: a sign-out, a new
    // console user, the service updated; or the network) connects again every 2 s, with the same
    // pin and secret, for 5 minutes, or 2 through a relay. Through a relay it goes from the same
    // local port, which the relay still has registered (its token may have expired by then), and
    // the PC listens again on its own registered port and lets the same token back in.
    const bool reconnect = ((hwnd && !a.seconds) || a.reconnect) && !a.inputTest;
    const auto reconnectFor = a.relay.empty() ? std::chrono::seconds(300) : std::chrono::seconds(120);
    // Through a relay: msquic's datagrams go by the proxy, which keeps the registered socket (and
    // the TCP leg) for the whole run, reconnects included.
    std::unique_ptr<RelayProxy> proxy;
    bool udpMangled = false; // merging seen: no more direct paths
    ReconnectBox box;
    const auto start = std::chrono::steady_clock::now();
    auto lostAt = start;
    bool everConnected = false, quit = false, gaveUp = false;
    // Seconds of reconnecting left (0: none).
    auto secondsLeft = [&] {
        const auto left = reconnectFor - (std::chrono::steady_clock::now() - lostAt);
        return left.count() > 0 ? (int)std::chrono::duration_cast<std::chrono::seconds>(left).count() + 1 : 0;
    };
    std::string linkTrouble; // why a link's session never started, for the message
    int rc = 0;
    QUIC_STATUS closeStatus = 0;
    InputTest test;
    test.intervalMs = (uint64_t)std::clamp(a.testIntervalMs, 0, 1000);
    for (const auto &p : a.send) test.send.push_back(widen(p));
    test.get = widen(a.get);
    test.clipPicture = a.clipPicture;
    // Waits ms with the window answering; false once it is closed.
    auto pump = [&](int ms) {
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        while (std::chrono::steady_clock::now() < until) {
            MSG msg;
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) return false;
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            MsgWaitForMultipleObjects(0, nullptr, FALSE, 50, QS_ALLINPUT);
        }
        return true;
    };

    for (int attempt = 0; !quit; attempt++) {
        if (attempt > 0) {
            if (!reconnect || !everConnected) break;
            if (!secondsLeft()) {
                gaveUp = true;
                break;
            }
            SetWindowTextW(hwnd, (widen(g_titleName.empty() ? "" : g_titleName + "  -  ") + g_appName + L"  connection lost: reconnecting...").c_str());
            box.Show(hwnd, widen(g_titleName), secondsLeft());
            bool open = true;
            for (int i = 0; i < 8 && open && !box.Cancelled(); i++) {
                open = pump(250);
                box.Show(hwnd, widen(g_titleName), secondsLeft());
            }
            if (!open) break;
            if (box.Cancelled()) {
                quit = true;
                break;
            }
        }
        if (hwnd) { // carry the window's choices into the new connection
            vo.showRemoteCursor = g_ui.remoteCursor;
            vo.shareClipboard = g_ui.shareClipboard;
            vo.sound = g_ui.sound;
            vo.privacy = g_ui.privacy;
        }
        Receiver rx(vo, dev.Get(), a.headless ? nullptr : &g_ui.view);
        g_receiver = &rx;
        g_ui.view.Attach(&rx);
        if (hwnd) UpdateMenu();
        if (!rx.Start(err)) {
            std::fprintf(stderr, "decoder: %s\n", err.c_str());
            g_ui.view.Detach();
            g_receiver = nullptr;
            rc = 1;
            break;
        }
        localPort = 0;
        std::string connectHost = host;
        uint16_t connectPort = port;
        if (!a.relay.empty()) {
            if (proxy) {
                // Reconnecting: the proxy still holds the registered socket. A good token refreshes
                // the registration; an expired one is refused, and the relay still has it.
                proxy->Rebind();
            } else {
                RelayProxy::Config pc;
                RelayBindResult r;
                pc.forceTcp = a.relayTcp;
                pc.log = [](const std::string &line) {
                    std::printf("%s\n", line.c_str());
                    std::fflush(stdout);
                };
                proxy = std::make_unique<RelayProxy>();
                if (!ParseHex(a.token, pc.token) || !ResolveEndpoint(a.relay, pc.relay, err) || !proxy->Start(std::move(pc), r, err)) {
                    std::fprintf(stderr, "relay bind failed: %s\n", err.empty() ? "bad --token" : err.c_str());
                    linkTrouble = "The relay didn't take the session (" + (err.empty() ? std::string("bad token") : err) + ").";
                    proxy.reset();
                    rx.Stop();
                    g_ui.view.Detach();
                    g_receiver = nullptr;
                    rc = 1;
                    break;
                }
            }
            connectHost = "127.0.0.1";
            connectPort = proxy->LoopbackPort();
        }
        Client client;
        TransportSettings ts;
        ts.bbr = a.bbr;
        if (!client.Connect(connectHost, connectPort, localPort, pin.data(), &rx, ts, err)) {
            std::fprintf(stderr, "connect: %s\n", err.c_str());
            rx.Stop();
            g_ui.view.Detach();
            g_receiver = nullptr;
            if (attempt == 0) {
                rc = 1;
                break;
            }
            continue;
        }

        // The receiver carrying the session: the relayed one, or a direct path's (qr_direct_path.h).
        Receiver *act = &rx;
        std::unique_ptr<DirectPath> direct;
        if (proxy && proxy->Merged()) udpMangled = true;
        if (!a.relay.empty() && !a.noDirect && !udpMangled) {
            DirectPath::Config dc;
            std::vector<uint8_t> token;
            if (ParseHex(a.token, token) && ResolveEndpoint(a.relay, dc.relay, err)) {
                dc.token = token;
                memcpy(dc.pin.data(), pin.data(), 32);
                dc.ts = ts;
                dc.vo = vo;
                dc.dev = dev.Get();
                dc.sink = a.headless ? nullptr : &g_ui.view;
                direct = std::make_unique<DirectPath>(std::move(dc));
            }
        }
        auto carryTo = [&](Receiver *to, const char *what) {
            const CarryOn c = act->State();
            act->Park();
            to->Resume(c);
            act = to;
            g_receiver = to;
            g_ui.view.Attach(to);
            if (hwnd) UpdateMenu();
            std::printf("%s\n", what);
            std::fflush(stdout);
        };
        auto lastPing = std::chrono::steady_clock::now();
        auto lastLogLine = lastPing, lastLinkCheck = lastPing;
        uint64_t directDecryptBase = UINT64_MAX; // the direct connection's undecryptable count when it took over
        std::string lastTitle;
        bool connected = false, sasSent = false, filesSent = false, privacySent = false, privacyOffSent = false;
        std::string lastStatusLine;
        size_t showStep = 0;
        auto connectedAt = std::chrono::steady_clock::time_point{};
        for (;;) {
            if (hwnd) {
                MSG msg;
                while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                    if (msg.message == WM_QUIT) quit = true;
                    TranslateMessage(&msg);
                    DispatchMessageW(&msg);
                }
                if (quit) break;
                MsgWaitForMultipleObjects(0, nullptr, FALSE, 50, QS_ALLINPUT);
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            if (!connected && act->Connected()) connectedAt = std::chrono::steady_clock::now();
            connected |= act->Connected();
            if (box.Visible()) { // reconnecting: back, cancelled, or out of time
                if (connected) {
                    box.Hide();
                } else if (box.Cancelled()) {
                    quit = true;
                    break;
                } else if (const int left = secondsLeft()) {
                    box.Show(hwnd, widen(g_titleName), left);
                } else {
                    gaveUp = true;
                    quit = true;
                    break;
                }
            }
            if (a.sasAt && connected && !sasSent && act->Permissions() &&
                std::chrono::steady_clock::now() - connectedAt >= std::chrono::seconds(a.sasAt)) {
                sasSent = true;
                qr_msg m{};
                m.type = QR_MSG_SAS;
                act->Send(m);
                std::printf("sent Ctrl+Alt+Del\n");
            }
            for (auto [at, on, done] : {std::tuple{a.privacyAt, true, &privacySent}, std::tuple{a.privacyOffAt, false, &privacyOffSent}}) {
                if (at && connected && !*done && act->Permissions() &&
                    std::chrono::steady_clock::now() - connectedAt >= std::chrono::seconds(at)) {
                    *done = true;
                    act->SetPrivacy(on);
                    std::printf("asked for privacy mode %s\n", on ? "on" : "off");
                    std::fflush(stdout);
                }
            }
            if (a.sendAt && !filesSent && connected && act->CanTransferFiles() &&
                std::chrono::steady_clock::now() - connectedAt >= std::chrono::seconds(a.sendAt)) {
                filesSent = true;
                std::vector<std::wstring> paths;
                for (const auto &p : a.send) paths.push_back(widen(p));
                act->SendFiles(std::move(paths));
                std::printf("sending %zu path(s)\n", a.send.size());
                std::fflush(stdout);
            }
            if (showStep < a.showAt.size() && connected && act->Permissions() &&
                std::chrono::steady_clock::now() - connectedAt >= std::chrono::seconds(a.showAt[showStep].first)) {
                const auto &ids = a.showAt[showStep++].second;
                if (hwnd) {
                    g_ui.arrange = ids.size() > 1 ? Arrange::All : Arrange::One;
                    g_ui.oneDisplay = ids.front();
                    ApplyLayout();
                } else {
                    act->Show(ids);
                }
                std::string list;
                for (uint64_t id : act->Shown()) list += (list.empty() ? "" : ",") + std::to_string(id);
                std::printf("showing display(s) %s\n", list.c_str());
                std::fflush(stdout);
            }
            // In front no more without a deactivation (the secure desktop after Ctrl+Alt+Del,
            // Win+L): the key releases go to the other desktop, so let go of everything now.
            if (hwnd && !IsOurs(GetForegroundWindow()) && !g_ui.keysDown.empty()) ReleaseAll();
            if (a.inputTest && act->Connected()) {
                test.tick();
                if (test.finished) {
                    quit = true;
                    break;
                }
            }
            if (direct && proxy && proxy->Merged() && !udpMangled) {
                // The relayed connection saw merged datagrams: a direct path is UDP too.
                udpMangled = true;
                if (act != &rx && !rx.Finished()) carryTo(&rx, "the session moved back to the relay: this PC's network merges UDP packets");
                direct->Drop("this PC's network merges UDP packets");
                direct->Stop();
                direct.reset();
                std::printf("direct connections off: this PC's network merges UDP packets\n");
            }
            if (direct && act != &rx && !rx.Finished()) {
                // Merging on the direct path: its packets stop decrypting. (Link() waits for
                // msquic's thread: twice a second is enough.)
                LinkStats ls;
                const auto t = std::chrono::steady_clock::now();
                if (t - lastLinkCheck >= std::chrono::milliseconds(500) && (lastLinkCheck = t, act->Link(ls))) {
                    if (directDecryptBase == UINT64_MAX) directDecryptBase = ls.recvDecryptFailures;
                    if (ls.recvDecryptFailures - directDecryptBase >= 3) {
                        udpMangled = true;
                        std::printf("the direct connection: %llu undecryptable datagrams: this PC's network merges UDP packets\n",
                                    (unsigned long long)(ls.recvDecryptFailures - directDecryptBase));
                        carryTo(&rx, "the session moved back to the relay: this PC's network merges UDP packets");
                        direct->Drop("this PC's network merges UDP packets");
                        direct->Stop();
                        direct.reset();
                        if (proxy) proxy->UseTcp("the direct connection showed this PC's network merges UDP packets");
                    }
                }
            } else {
                directDecryptBase = UINT64_MAX;
            }
            if (direct) {
                direct->Tick(rx);
                if (Receiver *d = direct->Ready()) {
                    carryTo(d, "the session moved to the direct connection; the relayed one waits as the standby");
                    direct->Took();
                } else if (direct->Active() && act != &rx && !rx.Finished()) {
                    // The direct connection closed, or stopped answering while the relayed one
                    // still does: back to the relay at once.
                    const uint64_t t = NowUs(), heard = std::max(act->LastPongUs(), direct->ActiveSinceUs());
                    const bool stalled = t - heard > 3000000 && rx.LastPongUs() && t - rx.LastPongUs() < 1500000;
                    if ((act->Finished() && act->Refused() != QR_ERR_ENDED) || stalled) {
                        carryTo(&rx, "the session moved back to the relay");
                        direct->Drop(stalled ? "stopped answering" : "closed");
                    }
                }
            }
            auto now = std::chrono::steady_clock::now();
            if (now - lastPing >= std::chrono::milliseconds(250)) {
                act->SendPing();
                if (act != &rx && !rx.Finished()) rx.SendPing(); // the standby: is it still there?
                lastPing = now;
                const std::string relayLabel = proxy && act == &rx ? proxy->Label() : "";
                if ((a.statusLog || (logFile && now - lastLogLine >= std::chrono::seconds(10))) && act->Connected()) {
                    const std::string line = act->Title() + (direct && act != &rx ? "  " + direct->Label() : "") +
                                             (relayLabel.empty() ? "" : "  " + relayLabel) +
                                             (act->Status().empty() ? "" : "  |  " + act->Status());
                    if (line != lastStatusLine || !a.statusLog) {
                        lastStatusLine = line;
                        lastLogLine = now;
                        std::printf("%5.1f s  %s\n", std::chrono::duration<double>(now - start).count(), line.c_str());
                        std::fflush(stdout);
                    }
                }
                if (hwnd) {
                    std::string t = act->Title(), status = act->Status();
                    if (direct && act != &rx) t += "  " + direct->Label();
                    if (!relayLabel.empty()) t += "  " + relayLabel;
                    if (!status.empty()) t = status + "  |  " + t;
                    if (!CanControl() && act->Connected() && act->Permissions()) t = "view only  |  " + t;
                    if (t != lastTitle) {
                        lastTitle = t;
                        SetWindowTextW(hwnd, (widen(g_titleName.empty() ? "" : g_titleName + "  -  ") + g_appName + widen("  " + t)).c_str());
                    }
                }
            }
            if (act->Finished()) break;
            if (a.seconds && now - start >= std::chrono::seconds(a.seconds)) {
                quit = true;
                break;
            }
        }
        ReleaseAll();
        // Reconnect to the same displays (all of them, if that was the layout, plugged in since or not).
        if (!act->Shown().empty()) vo.displays = act->Shown();
        vo.allDisplays = g_ui.arrange == Arrange::All;
        // What ended it: the connection carrying it, or the other one (the PC ends both).
        Receiver *ender = act->Refused() ? act : rx.Refused() ? &rx : act;
        closeStatus = ender->CloseStatus();
        const uint64_t why = ender->Refused();
        const std::string refusedWhy = ender->RefusedWhy();
        rx.Stop(); // the decode threads use the session (keyframe requests): stop them first
        if (direct) direct->Stop();
        client.Close();
        g_ui.view.Detach();
        g_receiver = nullptr;
        if (hwnd) UpdateMenu();
        std::printf("%s", rx.Report().c_str());
        if (direct && direct->Rx()) std::printf("the direct connection: %s", direct->Rx()->Report().c_str());
        if (proxy) {
            const RelayProxy::Counters c = proxy->Stats();
            std::printf("relay proxy %llu/%llu datagrams up (UDP/TCP), %llu/%llu down, %llu merged, %llu dropped%s\n",
                        (unsigned long long)c.upUdp, (unsigned long long)c.upTcp, (unsigned long long)c.downUdp, (unsigned long long)c.downTcp,
                        (unsigned long long)c.merged, (unsigned long long)c.dropped, proxy->OnTcp() ? "; on TCP" : "");
        }
        direct.reset();
        if (why) {
            // Refused by the PC, or ended by the platform: say why, and don't knock again (a
            // reconnect would get the same).
            std::string text = refusedWhy;
            if (text.empty())
                text = why == QR_ERR_DENIED  ? "refused at the PC"
                       : why == QR_ERR_ENDED ? "the session was ended from the platform"
                                             : "the session token was not accepted";
            const bool ended = why == QR_ERR_ENDED;
            std::fprintf(stderr, "%s: %s\n", ended ? "the session ended" : "the PC refused the session", text.c_str());
            if (hwnd)
                MessageBoxW(hwnd, widen(std::string(ended ? "The session ended:" : "The PC refused the session:") + "\n\n" + text).c_str(),
                            g_appName.c_str(), MB_OK | (ended ? MB_ICONINFORMATION : MB_ICONWARNING));
            quit = true;
            if (ended) everConnected = true; // a normal end: exit code 0
            else rc = 5;
            break;
        }
        if (connected) {
            everConnected = true;
            lostAt = std::chrono::steady_clock::now();
            if (!quit && reconnect) std::printf("connection lost: reconnecting\n");
        }
    }
    if (g_ui.hook) UnhookWindowsHookEx(g_ui.hook);
    box.Hide();
    if (hwnd && IsWindow(hwnd)) SavePlacement(hwnd, 0); // ended by --seconds or a lost connection
    for (auto &[id, w] : g_ui.extras) DropWindow(id, w);
    g_ui.extras.clear();
    g_ui.mainWin.reset();
    if (hwnd) DestroyWindow(hwnd);
    if (!everConnected && rc == 0) std::fprintf(stderr, "never connected (transport status 0x%08lx)\n", (unsigned long)closeStatus);
    // From a link, the window would just vanish: say what happened.
    if (!a.link.empty() && !a.headless && !everConnected && rc != 5) {
        if (linkTrouble.empty()) linkTrouble = "The viewer couldn't reach the PC.";
        MessageBoxW(nullptr, widen(linkTrouble + "\n\nThe PC waits 45 seconds for the viewer. Connect again from the device's page.").c_str(),
                    g_appName.c_str(), MB_OK | MB_ICONWARNING);
    } else if (gaveUp && !a.headless) {
        std::fprintf(stderr, "the connection was lost and didn't come back\n");
        MessageBoxW(nullptr, L"The connection to the PC was lost and didn't come back.\n\nConnect again from the device's page.",
                    g_appName.c_str(), MB_OK | MB_ICONWARNING);
    }
    QuicShutdown();
    return rc ? rc : test.failed ? 4 : 0;
}
