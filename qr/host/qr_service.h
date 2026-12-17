// The QuicRemote host as a Windows service. SPDX-License-Identifier: AGPL-3.0-or-later
//
// Only a SYSTEM process inside the console session can capture and drive the sign-in screen,
// the lock screen and UAC prompts (Winlogon's "secure desktop"), and only a service may send
// Ctrl+Alt+Del. So the service runs as LocalSystem in session 0 and keeps one qr_host child
// running as SYSTEM in the console session, on winsta0\default, starting it again when the
// console session changes (sign-out, fast user switching) or when it exits. The pattern is
// upstream's (windows/host/Service.cpp).
//
// The service makes the host certificate and the control secret once and hands both to every
// child, so a viewer's --pin and --secret keep working across a sign-out. The certificate goes
// through an inherited pipe, never a file or a command line.
//
//   qr_host --install-service HOST-ARGS   copy qr_host.exe and msquic.dll (and FFmpeg's DLLs
//                                         when they're beside it) to
//                                         %ProgramFiles%\QuicRemote, register the service to
//                                         run HOST-ARGS, start it (administrator)
//   qr_host --uninstall-service           stop and remove it (the files stay)
//   qr_host --service HOST-ARGS           the service process; the Service Control Manager runs it
//
// Logs: %ProgramData%\QuicRemote\service.txt and host.txt, readable by SYSTEM and
// Administrators only (service.txt holds the control secret).
#pragma once
#include <windows.h>

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace qr {

bool RunningAsSystem();

// %ProgramData%\QuicRemote, made if missing, with SYSTEM and Administrators as its only users.
std::wstring ServiceDataFolder();

int InstallService(const std::vector<std::wstring> &hostArgs);
int UninstallService();
int RunService(const std::vector<std::wstring> &hostArgs);

// The child: the certificate the service wrote into the inherited pipe (its SHA-256, then the
// PKCS#12). Closes the handle.
bool ReadServiceCert(uintptr_t handle, std::vector<uint8_t> &pfx, std::array<uint8_t, 32> &sha256, std::string &err);

// The user signed in to this process's session (WTSQueryUserToken: SYSTEM only), or null at
// the sign-in screen. The caller closes it.
HANDLE SessionUserToken();

// Their Downloads folder; with a null token, this process's own.
std::wstring DownloadsFolderOf(HANDLE userToken);

} // namespace qr
