// The QuicRemote host as a Windows service: see qr_service.h.
// SPDX-License-Identifier: AGPL-3.0-or-later
#include "qr_service.h"

#include "qr_cert.h"

#include <aclapi.h>
#include <sddl.h>
#include <shlobj.h>
#include <share.h>
#include <wtsapi32.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <ctime>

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

void Log(const char *fmt, ...) {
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
HANDLE LaunchChild(DWORD session, const std::wstring &args, const HostCert &cert, std::string &err) {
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

    const std::wstring exe = OwnPath(), dir = DirOf(exe);
    std::wstring cmd = QuoteArg(exe) + args + L" --cert-handle " + std::to_wstring((uintptr_t)rd.h);

    SIZE_T attrSize = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
    std::vector<uint8_t> attrBuf(attrSize);
    auto *attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrBuf.data());
    if (!InitializeProcThreadAttributeList(attrs, 1, 0, &attrSize)) return fail("InitializeProcThreadAttributeList");
    HANDLE only[1] = {rd.h}; // the child inherits this one handle and nothing else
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
    return pi.hProcess;
}

void StopChild(Handle &child, HANDLE stopEvent) {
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
    args += L" --log " + QuoteArg(data + L"\\host.txt") + L" --stop-event " + stopName + L" --sas-event " + sasName;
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
                StopChild(child, childStop);
            }
        }
        const DWORD active = WTSGetActiveConsoleSessionId();
        if (child && active != childSession) {
            Log("console session %lu -> %lu: restarting the host", childSession, active);
            StopChild(child, childStop);
        }
        if (!child && active != 0xFFFFFFFF && now >= retryAtMs) {
            child.reset(LaunchChild(active, args, cert, err));
            if (child) {
                childSession = active;
                childStartMs = now;
                Log("host started in session %lu (pid %lu)", active, GetProcessId(child));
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
            child.reset();
            quickExits = ran < 10000 ? quickExits + 1 : 0;
            retryAtMs = GetTickCount64() + std::min<uint64_t>(30000, 1000ull << std::min(quickExits, 5));
        }
    }
    StopChild(child, childStop);
    Log("service stopped");
    if (gLog) fclose(gLog);
    gLog = nullptr;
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
        for (const wchar_t *name : {L"qr_host.exe", L"msquic.dll"}) {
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
