// The QuicRemote host as a Windows service: see qr_service.h.
// SPDX-License-Identifier: AGPL-3.0-or-later
#include "qr_service.h"

#include "qr_carry.h"
#include "qr_cert.h"
#include "qr_ctl.h"
#include "qr_firewall.h"
#include "qr_grant.h"
#include "qr_platform.h"

#include <aclapi.h>
#include <sddl.h>
#include <shlobj.h>
#include <share.h>
#include <wtsapi32.h>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <mutex>
#include <thread>

namespace qr {
namespace {

constexpr wchar_t kServiceName[] = L"QuicRemoteHost";
constexpr wchar_t kServiceDisplay[] = L"QuicRemote host";
constexpr wchar_t kServiceDesc[] = L"Lets a QuicRemote technician see and use this PC, including the sign-in screen, "
                                   L"the lock screen and UAC prompts.";
// SYSTEM and Administrators only, inherited: the logs hold the control secret.
constexpr wchar_t kDataSddl[] = L"D:PAI(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)";
constexpr wchar_t kSystemOnlySddl[] = L"D:P(A;;GA;;;SY)";
constexpr uint64_t kCertDays = 13, kCertRenewMs = 12ull * 86400 * 1000;

struct Handle {
    HANDLE h = nullptr;
    Handle() = default;
    explicit Handle(HANDLE x) : h(x == INVALID_HANDLE_VALUE ? nullptr : x) {}
    ~Handle() { reset(); }
    Handle(const Handle &) = delete;
    Handle &operator=(const Handle &) = delete;
    void reset(HANDLE x = nullptr) {
        if (h) CloseHandle(h);
        h = x;
    }
    operator HANDLE() const { return h; }
};

struct ScHandle {
    SC_HANDLE h = nullptr;
    explicit ScHandle(SC_HANDLE x) : h(x) {}
    ~ScHandle() {
        if (h) CloseServiceHandle(h);
    }
    ScHandle(const ScHandle &) = delete;
    ScHandle &operator=(const ScHandle &) = delete;
    operator SC_HANDLE() const { return h; }
};

std::string Narrow(const std::wstring &w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s((size_t)std::max(n, 0), '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring KnownFolder(REFKNOWNFOLDERID id, HANDLE token = nullptr) {
    PWSTR p = nullptr;
    std::wstring out;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, token, &p))) out = p;
    CoTaskMemFree(p);
    return out;
}

std::wstring OwnPath() {
    std::wstring p(32768, L'\0');
    DWORD n = GetModuleFileNameW(nullptr, p.data(), (DWORD)p.size());
    p.resize(n);
    return p;
}

std::wstring DirOf(const std::wstring &path) {
    size_t s = path.find_last_of(L"\\/");
    return s == std::wstring::npos ? std::wstring() : path.substr(0, s);
}

// One argument as CommandLineToArgvW and the CRT read it back.
std::wstring QuoteArg(const std::wstring &a) {
    if (!a.empty() && a.find_first_of(L" \t\n\v\"") == std::wstring::npos) return a;
    std::wstring out = L"\"";
    for (size_t i = 0;; i++) {
        size_t slashes = 0;
        while (i < a.size() && a[i] == L'\\') {
            i++;
            slashes++;
        }
        if (i == a.size()) {
            out.append(slashes * 2, L'\\');
            break;
        }
        if (a[i] == L'"') {
            out.append(slashes * 2 + 1, L'\\');
            out.push_back(L'"');
        } else {
            out.append(slashes, L'\\');
            out.push_back(a[i]);
        }
    }
    out.push_back(L'"');
    return out;
}

bool ApplySddl(const std::wstring &path, const wchar_t *sddl) {
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl, SDDL_REVISION_1, &sd, nullptr)) return false;
    BOOL present = FALSE, defaulted = FALSE;
    PACL dacl = nullptr;
    bool ok = GetSecurityDescriptorDacl(sd, &present, &dacl, &defaulted) && present &&
              SetNamedSecurityInfoW(const_cast<LPWSTR>(path.c_str()), SE_FILE_OBJECT,
                                    DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, nullptr, nullptr, dacl,
                                    nullptr) == ERROR_SUCCESS;
    LocalFree(sd);
    return ok;
}

// A named event only SYSTEM can open. Refuses a name someone else made first.
HANDLE SystemOnlyEvent(const std::wstring &name, bool manualReset) {
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(kSystemOnlySddl, SDDL_REVISION_1, &sd, nullptr)) return nullptr;
    SECURITY_ATTRIBUTES sa{sizeof sa, sd, FALSE};
    HANDLE h = CreateEventW(&sa, manualReset, FALSE, name.c_str());
    const DWORD e = GetLastError();
    LocalFree(sd);
    if (h && e == ERROR_ALREADY_EXISTS) {
        CloseHandle(h);
        return nullptr;
    }
    return h;
}

void EnablePrivilege(HANDLE token, const wchar_t *name) {
    LUID luid{};
    if (!LookupPrivilegeValueW(nullptr, name, &luid)) return;
    TOKEN_PRIVILEGES tp{};
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Luid = luid;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    AdjustTokenPrivileges(token, FALSE, &tp, sizeof tp, nullptr, nullptr);
}

// ---------------------------------------------------------------- the service process

SERVICE_STATUS_HANDLE gStatusHandle = nullptr;
SERVICE_STATUS gStatus{};
HANDLE gStop = nullptr, gSessionChanged = nullptr;
std::vector<std::wstring> gHostArgs;
FILE *gLog = nullptr;

// The host child's end of the control channel (qr_ctl.h), and what status reports about it.
std::mutex gChildMu;
HANDLE gChildCtl = nullptr; // overlapped; ours to close when the child goes
std::string gChildBuf;      // bytes read past the last reply
DWORD gChildPid = 0, gChildSession = 0xFFFFFFFF;
std::string gFingerprint; // under gChildMu: a renewed certificate changes it
// The platform's settings (qr_platform.h): the host's arguments, then platform.txt, then each
// configure. Managed = keys and an id: platform sessions only, with the platform's tokens.
GrantVerifier gGrants;
std::atomic<uint64_t> gDeviceId{0};
std::mutex gPlatformMu;   // one configure at a time
CtlMsg gPlatform;         // under gPlatformMu: what platform.txt says
std::wstring gDataDir;    // ProgramData\QuicRemote, set before the control thread starts

// Platform sessions carried across a host restart (qr_carry.h). gCarryOpMu holds one "ask the
// host, then record what it said" at a time (before gChildMu), so a reply is never recorded over
// a newer one. gRejoinNow: a new host started, so the rejoin thread makes the carried ones again.
SessionCarry gCarry;
std::mutex gCarryOpMu;
HANDLE gRejoinNow = nullptr;

bool Managed() { return gGrants.HasKeys() && gDeviceId != 0; }
std::wstring PlatformFile() { return gDataDir + L"\\platform.txt"; }

std::mutex gLogMu; // the control thread logs too

void Log(const char *fmt, ...) {
    std::lock_guard lock(gLogMu);
    if (!gLog) return;
    time_t t = time(nullptr);
    tm lt{};
    localtime_s(&lt, &t);
    char stamp[32];
    strftime(stamp, sizeof stamp, "%Y-%m-%d %H:%M:%S", &lt);
    std::fprintf(gLog, "%s ", stamp);
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(gLog, fmt, ap);
    va_end(ap);
    std::fputc('\n', gLog);
    std::fflush(gLog);
}

void Report(DWORD state, DWORD exitCode = NO_ERROR, DWORD waitHint = 0) {
    gStatus.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    gStatus.dwCurrentState = state;
    gStatus.dwWin32ExitCode = exitCode;
    gStatus.dwWaitHint = waitHint;
    gStatus.dwControlsAccepted = state == SERVICE_RUNNING ? (SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN | SERVICE_ACCEPT_SESSIONCHANGE) : 0;
    if (gStatusHandle) SetServiceStatus(gStatusHandle, &gStatus);
}

DWORD WINAPI Control(DWORD control, DWORD eventType, LPVOID, LPVOID) {
    switch (control) {
    case SERVICE_CONTROL_STOP:
    case SERVICE_CONTROL_SHUTDOWN:
        Report(SERVICE_STOP_PENDING, NO_ERROR, 5000);
        if (gStop) SetEvent(gStop);
        return NO_ERROR;
    case SERVICE_CONTROL_SESSIONCHANGE:
        if (eventType == WTS_CONSOLE_CONNECT || eventType == WTS_CONSOLE_DISCONNECT || eventType == WTS_SESSION_LOGON ||
            eventType == WTS_SESSION_LOGOFF)
            if (gSessionChanged) SetEvent(gSessionChanged);
        return NO_ERROR;
    case SERVICE_CONTROL_INTERROGATE:
        return NO_ERROR;
    default:
        return ERROR_CALL_NOT_IMPLEMENTED;
    }
}

// HKLM\...\Policies\System\SoftwareSASGeneration bit 1 lets services send Ctrl+Alt+Del. Set
// when absent (as upstream does); a value someone chose is left alone.
const char *EnsureSasPolicy() {
    const wchar_t *key = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Policies\\System";
    DWORD v = 0, size = sizeof v;
    LSTATUS st = RegGetValueW(HKEY_LOCAL_MACHINE, key, L"SoftwareSASGeneration", RRF_RT_REG_DWORD, nullptr, &v, &size);
    if (st == ERROR_SUCCESS) return (v & 1) ? "allows services" : "set by someone else and does not allow services: Ctrl+Alt+Del won't work";
    if (st != ERROR_FILE_NOT_FOUND) return "unreadable";
    const DWORD one = 1;
    return RegSetKeyValueW(HKEY_LOCAL_MACHINE, key, L"SoftwareSASGeneration", REG_DWORD, &one, sizeof one) == ERROR_SUCCESS
               ? "was not set; now allows services"
               : "could not be set";
}

void SendSas() {
    HMODULE lib = LoadLibraryExW(L"sas.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    using SendSasFn = VOID(WINAPI *)(BOOL);
    if (auto fn = lib ? reinterpret_cast<SendSasFn>(GetProcAddress(lib, "SendSAS")) : nullptr) {
        fn(FALSE);
        Log("Ctrl+Alt+Del sent");
    } else {
        Log("Ctrl+Alt+Del: no SendSAS on this PC");
    }
    if (lib) FreeLibrary(lib);
}

// qr_host as SYSTEM in the session, with the certificate in an inherited pipe.
HANDLE LaunchChild(DWORD session, const std::wstring &args, const HostCert &cert, HANDLE &ctl, std::string &err) {
    auto fail = [&](const char *what) {
        err = std::string(what) + " failed (" + std::to_string(GetLastError()) + ")";
        return nullptr;
    };
    Handle own, token;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_DUPLICATE | TOKEN_QUERY | TOKEN_ADJUST_PRIVILEGES, &own.h)) return fail("OpenProcessToken");
    EnablePrivilege(own, SE_TCB_NAME);
    EnablePrivilege(own, SE_ASSIGNPRIMARYTOKEN_NAME);
    EnablePrivilege(own, SE_INCREASE_QUOTA_NAME);
    if (!DuplicateTokenEx(own, MAXIMUM_ALLOWED, nullptr, SecurityIdentification, TokenPrimary, &token.h)) return fail("DuplicateTokenEx");
    if (!SetTokenInformation(token, TokenSessionId, &session, sizeof session)) return fail("SetTokenInformation(session)");

    SECURITY_ATTRIBUTES inherit{sizeof inherit, nullptr, TRUE};
    Handle rd, wr;
    if (!CreatePipe(&rd.h, &wr.h, &inherit, 64 * 1024)) return fail("CreatePipe");
    SetHandleInformation(wr, HANDLE_FLAG_INHERIT, 0);
    std::vector<uint8_t> blob(cert.sha256.begin(), cert.sha256.end());
    blob.insert(blob.end(), cert.pfx.begin(), cert.pfx.end());
    DWORD wrote = 0;
    const bool written = WriteFile(wr, blob.data(), (DWORD)blob.size(), &wrote, nullptr) && wrote == blob.size();
    SecureZeroMemory(blob.data(), blob.size());
    if (!written) return fail("WriteFile(certificate)");
    wr.reset();

    // The control channel: a pipe instance only SYSTEM can open, under a name nobody can guess,
    // created first-instance (so nobody got there first), whose client end the child inherits.
    uint8_t rnd[16];
    RandomBytes(rnd, sizeof rnd);
    const std::string tag = Hex(rnd, sizeof rnd);
    const std::wstring ctlName = L"\\\\.\\pipe\\QuicRemoteHost.child." + std::to_wstring(GetCurrentProcessId()) + L"." + std::wstring(tag.begin(), tag.end());
    PSECURITY_DESCRIPTOR sd = nullptr;
    ConvertStringSecurityDescriptorToSecurityDescriptorW(kSystemOnlySddl, SDDL_REVISION_1, &sd, nullptr);
    SECURITY_ATTRIBUTES pipeSa{sizeof pipeSa, sd, FALSE};
    Handle server(CreateNamedPipeW(ctlName.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
                                   PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 16384, 16384, 0,
                                   sd ? &pipeSa : nullptr));
    if (sd) LocalFree(sd);
    if (!server) return fail("CreateNamedPipe(control)");
    Handle client(CreateFileW(ctlName.c_str(), GENERIC_READ | GENERIC_WRITE, 0, &inherit, OPEN_EXISTING, 0, nullptr));
    if (!client) return fail("CreateFile(control)");

    const std::wstring exe = OwnPath(), dir = DirOf(exe);
    std::wstring cmd = QuoteArg(exe) + args + L" --cert-handle " + std::to_wstring((uintptr_t)rd.h) + L" --control-handle " +
                       std::to_wstring((uintptr_t)client.h);

    SIZE_T attrSize = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
    std::vector<uint8_t> attrBuf(attrSize);
    auto *attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrBuf.data());
    if (!InitializeProcThreadAttributeList(attrs, 1, 0, &attrSize)) return fail("InitializeProcThreadAttributeList");
    HANDLE only[2] = {rd.h, client.h}; // the child inherits these two handles and nothing else
    if (!UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, only, sizeof only, nullptr, nullptr)) {
        DeleteProcThreadAttributeList(attrs);
        return fail("UpdateProcThreadAttribute");
    }
    wchar_t desktop[] = L"winsta0\\default";
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof si;
    si.StartupInfo.lpDesktop = desktop;
    si.lpAttributeList = attrs;
    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessAsUserW(token, exe.c_str(), cmd.data(), nullptr, nullptr, TRUE,
                                         CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, nullptr, dir.c_str(), &si.StartupInfo, &pi);
    const DWORD e = GetLastError();
    DeleteProcThreadAttributeList(attrs);
    if (!ok) {
        SetLastError(e);
        return fail("CreateProcessAsUser");
    }
    CloseHandle(pi.hThread);
    ctl = server.h;
    server.h = nullptr;
    return pi.hProcess;
}

// One request to the host child and its reply, under gChildMu. 15 s at most (a relay
// registration takes up to 2 s).
bool AskChild(const CtlMsg &req, CtlMsg &reply, std::string &err) {
    std::lock_guard lock(gChildMu);
    if (!gChildCtl) return err = "the host isn't running (nobody at the console yet, or it is restarting)", false;
    Handle ev(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    auto io = [&](bool write, void *buf, DWORD len, DWORD &done) {
        OVERLAPPED ov{};
        ov.hEvent = ev;
        ResetEvent(ev);
        BOOL ok = write ? WriteFile(gChildCtl, buf, len, nullptr, &ov) : ReadFile(gChildCtl, buf, len, nullptr, &ov);
        if (!ok && GetLastError() != ERROR_IO_PENDING) return false;
        if (WaitForSingleObject(ev, 15000) != WAIT_OBJECT_0) {
            CancelIoEx(gChildCtl, &ov);
            GetOverlappedResult(gChildCtl, &ov, &done, TRUE);
            SetLastError(WAIT_TIMEOUT);
            return false;
        }
        return GetOverlappedResult(gChildCtl, &ov, &done, FALSE) != FALSE;
    };
    std::string out = CtlEncode(req);
    DWORD done = 0;
    if (!io(true, out.data(), (DWORD)out.size(), done) || done != out.size())
        return err = "the host didn't take the request (" + std::to_string(GetLastError()) + ")", false;
    for (;;) {
        const int rc = CtlParse(gChildBuf, reply);
        if (rc == 1) return true;
        if (rc < 0) {
            gChildBuf.clear();
            return err = "the host's reply was unreadable", false;
        }
        char chunk[4096];
        if (!io(false, chunk, sizeof chunk, done) || done == 0)
            return err = "the host didn't answer (" + std::to_string(GetLastError()) + ")", false;
        gChildBuf.append(chunk, done);
    }
}

// configure (qr_platform.h): checked, kept in platform.txt, then given to the host if it runs
// (a host that starts later reads the file). The agent sends it before every session, so the
// same settings again write nothing.
CtlMsg Configure(const CtlMsg &req) {
    PlatformConfig c;
    std::string err;
    if (!ParsePlatformConfig(req, c, err)) return CtlError(err);
    std::lock_guard lock(gPlatformMu);
    if (gDataDir.empty()) return CtlError("the service has no ProgramData\\QuicRemote folder");
    CtlMsg next = gPlatform;
    if (c.hasKeys) next["grant_keys"] = req.at("grant_keys");
    if (c.hasDevice) next["device_id"] = c.deviceId ? std::to_string(c.deviceId) : "";
    std::wstring logo;
    if (c.hasBrand) {
        next["brand_name"] = Utf8Of(c.brand.name);
        auto color = req.find("brand_color");
        next["brand_color"] = color == req.end() ? "" : color->second;
        next["brand_logo"] = "";
        if (!c.brand.logoPath.empty()) {
            if (!CopyLogo(c.brand.logoPath, gDataDir, logo, err)) return CtlError(err);
            next["brand_logo"] = Utf8Of(logo);
        }
    }
    // Everything checked before anything changes: the keys on a verifier of their own.
    PlatformConfig all;
    if (!ParsePlatformConfig(next, all, err)) return CtlError(err);
    if (!all.keys.empty() && !all.deviceId) return CtlError("grant_keys need a device_id");
    GrantVerifier check;
    if (!check.SetKeysHex(all.keys, err)) return CtlError("grant_keys: " + err);
    const bool changed = next != gPlatform;
    if (changed && !WritePlatformFile(PlatformFile(), next, err)) return CtlError("platform.txt: " + err);
    gGrants.SetKeysHex(all.keys, err); // checked above
    gDeviceId = all.deviceId;
    gPlatform = next;
    if (changed)
        Log("configure: %zu key(s), device %llu, brand \"%s\"%s", all.keys.size(), (unsigned long long)all.deviceId,
            next["brand_name"].c_str(), next["brand_logo"].empty() ? "" : " with a logo");
    CtlMsg reply{{"ok", "1"}, {"changed", changed ? "1" : "0"}, {"managed", Managed() ? "1" : "0"}};
    bool running;
    {
        std::lock_guard child(gChildMu);
        running = gChildCtl != nullptr;
    }
    if (running) {
        CtlMsg fwd = next, answer;
        fwd["op"] = "configure";
        if (!AskChild(fwd, answer, err)) reply["host_error"] = err;
        else if (answer["ok"] != "1") reply["host_error"] = answer["error"];
        if (reply.count("host_error")) Log("configure: the host: %s", reply["host_error"].c_str());
    }
    if (changed) RemoveOtherLogos(gDataDir, WideOfUtf8(next["brand_logo"]));
    return reply;
}

std::wstring OwnProgram() {
    wchar_t buf[MAX_PATH * 2];
    const DWORD n = GetModuleFileNameW(nullptr, buf, (DWORD)(sizeof buf / sizeof buf[0]));
    return n && n < sizeof buf / sizeof buf[0] ? std::wstring(buf, n) : std::wstring();
}

// Before a session listens: the firewall lets the relay in (qr_firewall.h). Only logged when it
// fails: a PC without the firewall, or with a policy rule, needs none.
void AllowRelay(const std::string &relay) {
    std::string addr, err, note;
    if (!RelayAddress(relay, addr, err)) {
        Log("firewall: the relay %s: %s", relay.c_str(), err.c_str());
        return;
    }
    if (!AllowRelayIn(OwnProgram(), addr, err, note)) Log("firewall: %s", err.c_str());
    else if (!note.empty()) Log("firewall: %s", note.c_str());
}

// What the running host has now, for gCarry (its ports and admitted tokens), before it stops.
void RecordHostSessions() {
    std::lock_guard carryOp(gCarryOpMu);
    CtlMsg reply;
    std::string err;
    if (AskChild({{"op", "sessions"}}, reply, err) && reply["ok"] == "1") gCarry.Update(reply);
}

// After a host restart: each carried session's listener again, in the new host (qr_carry.h).
void RejoinThread(HANDLE stop) {
    HANDLE waits[2] = {stop, gRejoinNow};
    while (WaitForMultipleObjects(2, waits, FALSE, INFINITE) == WAIT_OBJECT_0 + 1) {
        std::lock_guard carryOp(gCarryOpMu);
        for (const auto &it : gCarry.ToRejoin()) {
            AllowRelay(it.relay);
            CtlMsg req{{"op", "listen"},         {"session", it.session},         {"relay", it.relay},
                       {"relay_token", it.relayToken}, {"permissions", it.permissions}, {"approval", it.approval},
                       {"port", it.port},       {"rejoin", "1"}};
            if (!it.grant.empty()) req["grant"] = it.grant;
            CtlMsg reply;
            std::string err;
            if (!AskChild(req, reply, err)) { // that host went too: the next one gets it
                Log("session %s: the new host didn't take it: %s", it.session.c_str(), err.c_str());
                break;
            }
            const bool ok = reply["ok"] == "1";
            gCarry.Rejoined(it.session, ok, reply["port"], GetTickCount64());
            if (ok) Log("session %s: carried over to the new host (local port %s)", it.session.c_str(), reply["port"].c_str());
            else Log("session %s: the new host refused it: %s", it.session.c_str(), reply["error"].c_str());
        }
    }
}

// What the agent (or an administrator's qr_ctl) asks the service.
CtlMsg HandleRequest(const CtlMsg &req) {
    auto get = [&](const char *k) {
        auto it = req.find(k);
        return it == req.end() ? std::string() : it->second;
    };
    const std::string op = get("op");
    std::string err;
    if (op == "status") {
        CtlMsg r{{"ok", "1"}, {"version", QR_VERSION}, {"managed", Managed() ? "1" : "0"}, {"device_id", std::to_string(gDeviceId.load())}};
        {
            std::lock_guard lock(gPlatformMu);
            r["brand_name"] = gPlatform.count("brand_name") ? gPlatform["brand_name"] : "";
        }
        {
            std::lock_guard lock(gChildMu);
            r["fingerprint"] = gFingerprint;
            r["host_pid"] = std::to_string(gChildPid);
            r["host_session"] = gChildSession == 0xFFFFFFFF ? "" : std::to_string(gChildSession);
        }
        CtlMsg child;
        if (AskChild({{"op", "status"}}, child, err)) {
            r["sessions"] = child["sessions"];
            r["listeners"] = child["listeners"];
        } else {
            r["host_error"] = err;
        }
        return r;
    }
    if (op == "session_start") {
        if (!Managed()) return CtlError("this PC's QuicRemote service has no platform key, so it takes no platform sessions");
        std::vector<uint8_t> tokBytes;
        if (!BytesOfHex(get("host_token"), tokBytes)) return CtlError("host_token must be hex");
        qr_token tok{};
        std::string why;
        const uint64_t now = UnixNow();
        if (!gGrants.Verify(tokBytes.data(), tokBytes.size(), QR_TOKEN_HOST, gDeviceId, now, tok, why)) {
            Log("session refused: %s", why.c_str());
            return CtlError(why);
        }
        const std::string session = HexOf(tok.session, 16), tech((const char *)tok.tech.p, tok.tech.n);
        if (!gGrants.UseOnce(tok, now, why)) {
            Log("session %s refused: %s", session.c_str(), why.c_str());
            return CtlError(why);
        }
        AllowRelay(get("relay"));
        std::lock_guard carryOp(gCarryOpMu);
        CtlMsg reply;
        if (!AskChild({{"op", "listen"},
                       {"session", session},
                       {"relay", get("relay")},
                       {"relay_token", get("relay_token")},
                       {"permissions", std::to_string(tok.permissions)},
                       {"approval", std::to_string(tok.approval)}},
                      reply, err)) {
            Log("session %s: %s", session.c_str(), err.c_str());
            return CtlError(err);
        }
        if (reply["ok"] == "1")
            gCarry.Started(session, get("relay"), get("relay_token"), std::to_string(tok.permissions), std::to_string(tok.approval),
                           reply["port"]);
        if (reply["ok"] == "1") {
            // The platform gives the viewer this pin. Read after the reply: the host that
            // answered is the one this fingerprint belongs to (a renewal restarts it).
            std::lock_guard lock(gChildMu);
            reply["fingerprint"] = gFingerprint;
            reply["version"] = QR_VERSION;
        }
        if (reply["ok"] == "1")
            Log("session %s for %s: listening through the relay %s", session.c_str(), tech.c_str(), get("relay").c_str());
        else
            Log("session %s: the host refused: %s", session.c_str(), reply["error"].c_str());
        return reply;
    }
    if (op == "sessions") {
        // While a new console user's host starts, the sessions of the one before are carried
        // (qr_carry.h) and listed as open. No host and nothing carried = no sessions: host=0, and
        // the agent says so to the platform.
        std::lock_guard carryOp(gCarryOpMu);
        bool running;
        {
            std::lock_guard lock(gChildMu);
            running = gChildCtl != nullptr;
        }
        CtlMsg reply;
        if (!running) return gCarry.Reply(nullptr, GetTickCount64());
        if (!AskChild({{"op", "sessions"}}, reply, err)) {
            if (gCarry.ToRejoin().empty()) return CtlError(err);
            return gCarry.Reply(nullptr, GetTickCount64()); // that host is going: what is carried
        }
        if (reply["ok"] == "1") gCarry.Update(reply);
        return gCarry.Reply(&reply, GetTickCount64());
    }
    if (op == "configure") return Configure(req);
    if (op == "session_end") {
        std::lock_guard carryOp(gCarryOpMu);
        const bool carried = gCarry.Forget(get("session")); // no host listens for it yet: it just ends
        CtlMsg reply;
        if (!AskChild({{"op", "end"}, {"session", get("session")}}, reply, err)) {
            if (!carried) return CtlError(err);
            reply = {{"ok", "1"}};
        } else if (carried && reply["ok"] != "1") {
            reply = {{"ok", "1"}};
        }
        Log("session %s: ended by the platform (%s)", get("session").c_str(), reply["ok"] == "1" ? "done" : reply["error"].c_str());
        return reply;
    }
    return CtlError("unknown op \"" + op + "\"");
}

// \\.\pipe\QuicRemoteHost: SYSTEM and Administrators, this PC only, one request per connection.
// One instance, kept for the service's life (disconnected and reconnected, never closed), so
// nobody can take the name between two clients.
void ControlServer(HANDLE stop) {
    PSECURITY_DESCRIPTOR sd = nullptr;
    ConvertStringSecurityDescriptorToSecurityDescriptorW(CtlSddl().c_str(), SDDL_REVISION_1, &sd, nullptr);
    SECURITY_ATTRIBUTES sa{sizeof sa, sd, FALSE};
    Handle pipe(CreateNamedPipeW(kCtlPipeName, PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
                                 PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 16384, 16384, 0,
                                 sd ? &sa : nullptr));
    if (sd) LocalFree(sd);
    if (!pipe) {
        Log("control pipe: cannot create it (%lu); is another QuicRemote service running?", GetLastError());
        return;
    }
    Handle ev(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    // Waits for an overlapped operation, the service's stop or a timeout. True = it finished.
    auto wait = [&](OVERLAPPED &ov, DWORD ms, DWORD &done) {
        HANDLE w[2] = {ev, stop};
        const DWORD r = WaitForMultipleObjects(2, w, FALSE, ms);
        if (r != WAIT_OBJECT_0) {
            CancelIoEx(pipe, &ov);
            GetOverlappedResult(pipe, &ov, &done, TRUE);
            return false;
        }
        return GetOverlappedResult(pipe, &ov, &done, FALSE) != FALSE;
    };
    while (WaitForSingleObject(stop, 0) != WAIT_OBJECT_0) {
        OVERLAPPED ov{};
        ov.hEvent = ev;
        ResetEvent(ev);
        DWORD done = 0;
        if (!ConnectNamedPipe(pipe, &ov)) {
            const DWORD e = GetLastError();
            if (e == ERROR_PIPE_CONNECTED) SetEvent(ev);
            else if (e != ERROR_IO_PENDING) {
                Log("control pipe: connect failed (%lu)", e);
                Sleep(1000);
                DisconnectNamedPipe(pipe);
                continue;
            }
            if (!wait(ov, INFINITE, done)) break; // the service is stopping
        }
        ULONG clientPid = 0;
        GetNamedPipeClientProcessId(pipe, &clientPid);
        std::string buf;
        CtlMsg req;
        bool got = false;
        while (!got) {
            const int rc = CtlParse(buf, req);
            if (rc != 0) {
                got = rc == 1;
                break;
            }
            char chunk[4096];
            OVERLAPPED rov{};
            rov.hEvent = ev;
            ResetEvent(ev);
            if (!ReadFile(pipe, chunk, sizeof chunk, nullptr, &rov) && GetLastError() != ERROR_IO_PENDING) break;
            if (!wait(rov, 10000, done) || done == 0) break;
            buf.append(chunk, done);
        }
        if (got) {
            const CtlMsg reply = HandleRequest(req);
            const std::string out = CtlEncode(reply);
            OVERLAPPED wov{};
            wov.hEvent = ev;
            ResetEvent(ev);
            if (WriteFile(pipe, out.data(), (DWORD)out.size(), nullptr, &wov) || GetLastError() == ERROR_IO_PENDING) wait(wov, 10000, done);
            FlushFileBuffers(pipe);
            if (req["op"] != "status") Log("control: %s from pid %lu -> %s", req["op"].c_str(), clientPid, reply.count("error") ? reply.at("error").c_str() : "ok");
        }
        DisconnectNamedPipe(pipe);
    }
}

void DropChildChannel() {
    std::lock_guard lock(gChildMu);
    if (gChildCtl) CloseHandle(gChildCtl);
    gChildCtl = nullptr;
    gChildBuf.clear();
    gChildPid = 0;
    gChildSession = 0xFFFFFFFF;
}

void StopChild(Handle &child, HANDLE stopEvent) {
    DropChildChannel();
    if (!child) return;
    SetEvent(stopEvent);
    if (WaitForSingleObject(child, 5000) == WAIT_TIMEOUT) {
        Log("the host did not stop within 5 s: ending it");
        TerminateProcess(child, 1);
        WaitForSingleObject(child, 2000);
    }
    child.reset();
    ResetEvent(stopEvent);
}

bool HasArg(const std::vector<std::wstring> &args, const wchar_t *name) {
    return std::find(args.begin(), args.end(), std::wstring(name)) != args.end();
}

void Rotate(const std::wstring &path, uint64_t maxBytes) {
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa)) return;
    if ((((uint64_t)fa.nFileSizeHigh << 32) | fa.nFileSizeLow) < maxBytes) return;
    std::wstring old = path.substr(0, path.size() - 4) + L".old.txt";
    MoveFileExW(path.c_str(), old.c_str(), MOVEFILE_REPLACE_EXISTING);
}

// host-flags.txt beside the logs: tuning flags added to the host's, for side-by-side tests on
// a PC without installing the service again (read when the service starts; the last of a flag
// given twice wins). Only the tuning flags below are taken, anything else is logged and left
// out; the folder is SYSTEM's and Administrators' only, as installing the service is.
std::wstring ExtraHostFlags(const std::wstring &data) {
    static const struct {
        const char *name;
        bool value;
    } kAllowed[] = {{"--ladder", true},         {"--bpp-target", true},      {"--max-qp", true},          {"--key-budget", true},
                    {"--h264-profile", true},   {"--quality-vs-speed", true}, {"--still-refines", true},  {"--vbv-frames", true},
                    {"--encoder-wait-ms", true}, {"--no-direct-input", false}, {"--no-scenario", false},   {"--hw-boost", false},
                    {"--refine-done-bytes", true}, {"--log-adapt", false},       {"--codec", true},
                    {"--ffmpeg-encoders", true}};
    if (data.empty()) return {};
    FILE *f = nullptr;
    if (_wfopen_s(&f, (data + L"\\host-flags.txt").c_str(), L"rb") != 0 || !f) return {};
    char buf[4096];
    const size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    std::vector<std::string> tokens;
    for (char *ctx = nullptr, *t = strtok_s(buf, " \t\r\n", &ctx); t; t = strtok_s(nullptr, " \t\r\n", &ctx)) tokens.push_back(t);
    std::wstring out;
    std::string taken, ignored;
    for (size_t i = 0; i < tokens.size(); i++) {
        const auto *a = std::find_if(std::begin(kAllowed), std::end(kAllowed), [&](const auto &k) { return tokens[i] == k.name; });
        if (a == std::end(kAllowed) || (a->value && (i + 1 >= tokens.size() || tokens[i + 1].rfind("--", 0) == 0))) {
            ignored += " " + tokens[i];
            continue;
        }
        std::string flag = tokens[i];
        if (a->value) flag += " " + tokens[++i];
        taken += " " + flag;
        out += L" " + std::wstring(flag.begin(), flag.end());
    }
    if (!taken.empty()) Log("host-flags.txt:%s", taken.c_str());
    if (!ignored.empty()) Log("host-flags.txt: not a tuning flag, left out:%s", ignored.c_str());
    return out;
}

void WINAPI ServiceMain(DWORD, LPWSTR *) {
    gStatusHandle = RegisterServiceCtrlHandlerExW(kServiceName, Control, nullptr);
    if (!gStatusHandle) return;
    Report(SERVICE_START_PENDING, NO_ERROR, 5000);

    const std::wstring data = ServiceDataFolder();
    if (!data.empty()) {
        Rotate(data + L"\\service.txt", 4u << 20);
        gLog = _wfsopen((data + L"\\service.txt").c_str(), L"a", _SH_DENYWR); // others may read it while we run
    }
    Log("===== service started (pid %lu)", GetCurrentProcessId());

    const std::wstring suffix = L"." + std::to_wstring(GetCurrentProcessId());
    const std::wstring stopName = L"Global\\QuicRemoteHost.Stop" + suffix, sasName = L"Global\\QuicRemoteHost.SendSAS" + suffix;
    Handle stop(CreateEventW(nullptr, TRUE, FALSE, nullptr)), session(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    Handle childStop(SystemOnlyEvent(stopName, true)), sas(SystemOnlyEvent(sasName, false));
    gStop = stop;
    gSessionChanged = session;
    if (!stop || !session || !childStop || !sas) {
        Log("cannot make the service's events (%lu)", GetLastError());
        Report(SERVICE_STOPPED, ERROR_GEN_FAILURE);
        return;
    }
    Log("Ctrl+Alt+Del policy (SoftwareSASGeneration): %s", EnsureSasPolicy());

    HostCert cert;
    std::string err;
    if (!MakeHostCert(cert, (unsigned)kCertDays, err)) {
        Log("certificate: %s", err.c_str());
        Report(SERVICE_STOPPED, ERROR_GEN_FAILURE);
        return;
    }
    uint64_t certMadeMs = GetTickCount64();
    Log("fingerprint %s", Hex(cert.sha256.data(), 32).c_str());
    {
        std::lock_guard lock(gChildMu);
        gFingerprint = Hex(cert.sha256.data(), 32);
    }

    // Managed: the platform's keys and this PC's id, from the host's own arguments, then from
    // platform.txt (the agent's configure), which wins.
    for (size_t i = 0; i + 1 < gHostArgs.size(); i++) {
        const std::string v = Narrow(gHostArgs[i + 1]);
        if (gHostArgs[i] == L"--device-id") gDeviceId = _strtoui64(v.c_str(), nullptr, 10);
        if (gHostArgs[i] == L"--grant-key" && !gGrants.AddKeyHex(v, err)) Log("--grant-key: %s", err.c_str());
    }
    gDataDir = data;
    if (!data.empty()) {
        CtlMsg saved;
        PlatformConfig c;
        if (!ReadPlatformFile(PlatformFile(), saved, err) || !ParsePlatformConfig(saved, c, err)) {
            Log("platform.txt: %s (ignored)", err.c_str());
        } else {
            if (c.hasKeys && !gGrants.SetKeysHex(c.keys, err)) Log("platform.txt: grant_keys: %s", err.c_str());
            if (c.hasDevice) gDeviceId = c.deviceId;
            std::lock_guard lock(gPlatformMu);
            gPlatform = saved;
        }
    }
    if (Managed()) Log("managed: platform sessions for device %llu", (unsigned long long)gDeviceId.load());
    std::thread control(ControlServer, (HANDLE)stop);
    Handle rejoinNow(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    gRejoinNow = rejoinNow;
    std::thread rejoiner(RejoinThread, (HANDLE)stop);

    std::wstring args;
    for (const auto &a : gHostArgs) args += L" " + QuoteArg(a);
    if (HasArg(gHostArgs, L"--control") && !HasArg(gHostArgs, L"--secret")) {
        uint8_t secret[16];
        RandomBytes(secret, sizeof secret);
        const std::string hex = Hex(secret, sizeof secret);
        SecureZeroMemory(secret, sizeof secret);
        args += L" --secret " + std::wstring(hex.begin(), hex.end());
        Log("control-secret %s", hex.c_str());
    }
    args += ExtraHostFlags(data);
    args += L" --log " + QuoteArg(data + L"\\host.txt") + L" --stop-event " + stopName + L" --sas-event " + sasName;
    if (!data.empty()) args += L" --platform-file " + QuoteArg(PlatformFile());
    Report(SERVICE_RUNNING);

    Handle child;
    DWORD childSession = 0xFFFFFFFF;
    uint64_t childStartMs = 0, lastSasMs = 0, retryAtMs = 0;
    int quickExits = 0;
    for (;;) {
        const uint64_t now = GetTickCount64();
        if (child && now - certMadeMs >= kCertRenewMs) {
            HostCert fresh;
            if (MakeHostCert(fresh, (unsigned)kCertDays, err)) {
                cert = std::move(fresh);
                certMadeMs = now;
                Log("certificate renewed: fingerprint %s; restarting the host", Hex(cert.sha256.data(), 32).c_str());
                StopChild(child, childStop); // first: the old host must not answer with the new pin
                gCarry.HostStopped(now, false); // a new pin: no viewer could come back to them
                std::lock_guard lock(gChildMu);
                gFingerprint = Hex(cert.sha256.data(), 32);
            }
        }
        const DWORD active = WTSGetActiveConsoleSessionId();
        if (child && active != childSession) {
            Log("console session %lu -> %lu: restarting the host", childSession, active);
            RecordHostSessions(); // what the next host needs to take its sessions over
            StopChild(child, childStop);
            gCarry.HostStopped(GetTickCount64(), true);
        }
        if (!child && active != 0xFFFFFFFF && now >= retryAtMs) {
            HANDLE ctl = nullptr;
            RemoveDirectRule(); // a host before this one may have left its direct listeners' rule
            child.reset(LaunchChild(active, args, cert, ctl, err));
            if (child) {
                childSession = active;
                childStartMs = now;
                {
                    std::lock_guard lock(gChildMu);
                    gChildCtl = ctl;
                    gChildBuf.clear();
                    gChildPid = GetProcessId(child);
                    gChildSession = active;
                }
                Log("host started in session %lu (pid %lu)", active, GetProcessId(child));
                if (!gCarry.ToRejoin().empty()) SetEvent(rejoinNow);
            } else {
                Log("cannot start the host in session %lu: %s", active, err.c_str());
                retryAtMs = now + 5000;
            }
        }
        HANDLE waits[4] = {stop, session, sas, child.h};
        const DWORD n = child ? 4 : 3;
        const DWORD r = WaitForMultipleObjects(n, waits, FALSE, child ? 5000 : 1000);
        if (r == WAIT_OBJECT_0) break;
        if (r == WAIT_FAILED) {
            Log("wait failed (%lu)", GetLastError());
            Sleep(1000);
            continue;
        }
        if (r == WAIT_OBJECT_0 + 2) {
            const uint64_t t = GetTickCount64();
            if (t - lastSasMs >= 500) { // one per half second, however often the host asks
                lastSasMs = t;
                SendSas();
            }
            continue;
        }
        if (child && r == WAIT_OBJECT_0 + 3) {
            DWORD code = 0;
            GetExitCodeProcess(child, &code);
            const uint64_t ran = GetTickCount64() - childStartMs;
            Log("the host exited with code %lu after %llu s", code, (unsigned long long)(ran / 1000));
            DropChildChannel();
            child.reset();
            gCarry.HostStopped(GetTickCount64(), true); // what the last op=sessions said it had
            quickExits = ran < 10000 ? quickExits + 1 : 0;
            retryAtMs = GetTickCount64() + std::min<uint64_t>(30000, 1000ull << std::min(quickExits, 5));
        }
    }
    StopChild(child, childStop);
    if (control.joinable()) control.join(); // it ends on the stop event
    if (rejoiner.joinable()) rejoiner.join();
    gRejoinNow = nullptr;
    RemoveRelayRule(); // added again before the next session
    RemoveDirectRule();
    Log("service stopped");
    {
        std::lock_guard lock(gLogMu);
        if (gLog) fclose(gLog);
        gLog = nullptr;
    }
    gStop = gSessionChanged = nullptr;
    Report(SERVICE_STOPPED);
}

bool WaitState(SC_HANDLE svc, DWORD want, DWORD timeoutMs) {
    const uint64_t deadline = GetTickCount64() + timeoutMs;
    for (;;) {
        SERVICE_STATUS_PROCESS st{};
        DWORD needed = 0;
        if (!QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, (LPBYTE)&st, sizeof st, &needed)) return false;
        if (st.dwCurrentState == want) return true;
        if (GetTickCount64() >= deadline) return false;
        Sleep(200);
    }
}

void StopService(SC_HANDLE svc) {
    SERVICE_STATUS st{};
    if (ControlService(svc, SERVICE_CONTROL_STOP, &st) || GetLastError() == ERROR_SERVICE_CANNOT_ACCEPT_CTRL) WaitState(svc, SERVICE_STOPPED, 20000);
}

} // namespace

bool RunningAsSystem() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    alignas(TOKEN_USER) uint8_t buf[256];
    DWORD len = 0;
    bool system = false;
    if (GetTokenInformation(token, TokenUser, buf, sizeof buf, &len))
        system = IsWellKnownSid(reinterpret_cast<TOKEN_USER *>(buf)->User.Sid, WinLocalSystemSid) != FALSE;
    CloseHandle(token);
    return system;
}

std::wstring ServiceDataFolder() {
    const std::wstring base = KnownFolder(FOLDERID_ProgramData);
    if (base.empty()) return {};
    const std::wstring dir = base + L"\\QuicRemote";
    if (!CreateDirectoryW(dir.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) return {};
    // Applied every time: a folder someone made first (ProgramData lets users create folders)
    // must not keep their access.
    if (!ApplySddl(dir, kDataSddl)) return {};
    return dir;
}

HANDLE SessionUserToken() {
    DWORD session = 0;
    HANDLE token = nullptr;
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &session) || !WTSQueryUserToken(session, &token)) return nullptr;
    return token;
}

std::wstring DownloadsFolderOf(HANDLE userToken) { return KnownFolder(FOLDERID_Downloads, userToken); }

bool ReadServiceCert(uintptr_t handle, std::vector<uint8_t> &pfx, std::array<uint8_t, 32> &sha256, std::string &err) {
    Handle h((HANDLE)handle);
    std::vector<uint8_t> blob;
    uint8_t buf[4096];
    for (;;) {
        DWORD got = 0;
        if (!ReadFile(h, buf, sizeof buf, &got, nullptr) || got == 0) break;
        blob.insert(blob.end(), buf, buf + got);
        if (blob.size() > (1u << 20)) break;
    }
    SecureZeroMemory(buf, sizeof buf);
    if (blob.size() <= 32 || blob.size() > (1u << 20)) {
        SecureZeroMemory(blob.data(), blob.size());
        err = "no certificate from the service";
        return false;
    }
    std::copy(blob.begin(), blob.begin() + 32, sha256.begin());
    pfx.assign(blob.begin() + 32, blob.end());
    SecureZeroMemory(blob.data(), blob.size());
    return true;
}

int InstallService(const std::vector<std::wstring> &hostArgs) {
    ScHandle scm(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT | SC_MANAGER_CREATE_SERVICE));
    if (!scm) {
        std::fprintf(stderr, "install: the Service Control Manager refused (%lu): run as an administrator\n", GetLastError());
        return 1;
    }
    {
        ScHandle old(OpenServiceW(scm, kServiceName, SERVICE_STOP | SERVICE_QUERY_STATUS));
        if (old) StopService(old);
    }
    const std::wstring pf = KnownFolder(FOLDERID_ProgramFiles), data = ServiceDataFolder();
    if (pf.empty() || data.empty()) {
        std::fprintf(stderr, "install: cannot find or prepare Program Files / ProgramData\n");
        return 1;
    }
    const std::wstring dir = pf + L"\\QuicRemote", from = DirOf(OwnPath());
    if (!CreateDirectoryW(dir.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) {
        std::fprintf(stderr, "install: cannot make %s (%lu)\n", Narrow(dir).c_str(), GetLastError());
        return 1;
    }
    if (_wcsicmp(dir.c_str(), from.c_str()) != 0) {
        std::vector<const wchar_t *> names{L"qr_host.exe", L"msquic.dll"};
#ifdef QR_FFMPEG
        // FFmpeg's DLLs when they're beside us: without them the host encodes with Media
        // Foundation only (qr_video_encoder.h).
        for (const wchar_t *dll : {QR_AVCODEC_DLL, QR_AVUTIL_DLL})
            if (GetFileAttributesW((from + L"\\" + dll).c_str()) != INVALID_FILE_ATTRIBUTES) names.push_back(dll);
#endif
        for (const wchar_t *name : names) {
            const std::wstring src = from + L"\\" + name, dst = dir + L"\\" + name;
            bool copied = false;
            for (int i = 0; i < 25 && !(copied = CopyFileW(src.c_str(), dst.c_str(), FALSE) != FALSE); i++) Sleep(200); // a host still exiting
            if (!copied) {
                std::fprintf(stderr, "install: cannot copy %s to %s (%lu)\n", Narrow(src).c_str(), Narrow(dst).c_str(), GetLastError());
                return 1;
            }
        }
    }
    std::wstring bin = QuoteArg(dir + L"\\qr_host.exe") + L" --service";
    for (const auto &a : hostArgs) bin += L" " + QuoteArg(a);

    ScHandle svc(OpenServiceW(scm, kServiceName, SERVICE_ALL_ACCESS));
    if (svc) {
        if (!ChangeServiceConfigW(svc, SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START, SERVICE_ERROR_NORMAL, bin.c_str(), nullptr, nullptr,
                                  L"Tcpip\0", nullptr, nullptr, kServiceDisplay)) {
            std::fprintf(stderr, "install: cannot update the service (%lu)\n", GetLastError());
            return 1;
        }
    } else {
        svc.h = CreateServiceW(scm, kServiceName, kServiceDisplay, SERVICE_ALL_ACCESS, SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START,
                               SERVICE_ERROR_NORMAL, bin.c_str(), nullptr, nullptr, L"Tcpip\0", nullptr, nullptr);
        if (!svc) {
            std::fprintf(stderr, "install: cannot create the service (%lu)\n", GetLastError());
            return 1;
        }
    }
    SERVICE_DESCRIPTIONW desc{const_cast<LPWSTR>(kServiceDesc)};
    ChangeServiceConfig2W(svc, SERVICE_CONFIG_DESCRIPTION, &desc);
    SC_ACTION restart[3] = {{SC_ACTION_RESTART, 5000}, {SC_ACTION_RESTART, 5000}, {SC_ACTION_RESTART, 30000}};
    SERVICE_FAILURE_ACTIONSW fa{};
    fa.dwResetPeriod = 86400;
    fa.cActions = 3;
    fa.lpsaActions = restart;
    ChangeServiceConfig2W(svc, SERVICE_CONFIG_FAILURE_ACTIONS, &fa);
    if (!StartServiceW(svc, 0, nullptr) && GetLastError() != ERROR_SERVICE_ALREADY_RUNNING) {
        std::fprintf(stderr, "install: the service did not start (%lu)\n", GetLastError());
        return 1;
    }
    const bool running = WaitState(svc, SERVICE_RUNNING, 15000);
    std::printf("installed: %s\n%s; logs in %s\n", Narrow(bin).c_str(), running ? "running" : "not running yet", Narrow(data).c_str());
    return running ? 0 : 1;
}

int UninstallService() {
    ScHandle scm(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT));
    if (!scm) {
        std::fprintf(stderr, "uninstall: the Service Control Manager refused (%lu): run as an administrator\n", GetLastError());
        return 1;
    }
    ScHandle svc(OpenServiceW(scm, kServiceName, SERVICE_STOP | SERVICE_QUERY_STATUS | DELETE));
    if (!svc) {
        std::printf("uninstall: not installed\n");
        return 0;
    }
    StopService(svc);
    if (!DeleteService(svc)) {
        std::fprintf(stderr, "uninstall: cannot remove the service (%lu)\n", GetLastError());
        return 1;
    }
    std::printf("uninstalled (the files in Program Files\\QuicRemote and ProgramData\\QuicRemote stay)\n");
    return 0;
}

int RunService(const std::vector<std::wstring> &hostArgs) {
    gHostArgs = hostArgs;
    SERVICE_TABLE_ENTRYW table[] = {{const_cast<LPWSTR>(kServiceName), ServiceMain}, {nullptr, nullptr}};
    if (!StartServiceCtrlDispatcherW(table)) {
        std::fprintf(stderr, "--service is for the Service Control Manager (%lu); use --install-service\n", GetLastError());
        return 1;
    }
    return 0;
}

} // namespace qr
