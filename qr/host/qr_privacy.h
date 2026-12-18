// Privacy mode for the QuicRemote host. SPDX-License-Identifier: AGPL-3.0-or-later
//
// While it is on, the PC's own screens show a notice instead of the desktop and the PC's own
// keyboard and mouse do nothing. The technician still sees and drives the desktop.
//
// - The notice is a top-most window over every display that capture leaves out
//   (WDA_EXCLUDEFROMCAPTURE). Before Windows 10 2004 that flag acts as WDA_MONITOR (the
//   technician would see the notice's black too), so older Windows is refused, never half on.
// - The window lets clicks through (layered + transparent), so the technician's clicks reach
//   the windows under it. It is 254/255 opaque, not 255: Chromium programs (Chrome, Edge, Teams,
//   VS Code) stop drawing when a fully opaque window covers them, and the technician would see
//   them frozen.
// - The PC's own input: low-level keyboard and mouse hooks drop every event that is not our own
//   injected input (kInjectedTag in dwExtraInfo, set by InputInjector). Ctrl+Alt+Del can't be
//   blocked and still reaches the PC's user, and it is how they take the PC back: the hook and a
//   watch on the input desktop recognise it (qr_escape.h) and call the escape set with
//   SetPrivacyEscape, which ends every session; the notice says so.
// - It covers the process's own desktop (winsta0\default). The secure desktop (the credential
//   prompt, UAC) shows on the PC as usual, and shell surfaces in higher bands (Start,
//   notifications) can show above the notice.
// - Each session that turns it on holds it, and it ends when the last hold goes (PRIVACY off,
//   the viewer leaving, the host stopping). A viewer that lost its connection keeps its hold
//   while the host waits for it to come back, and when the PC's own user's session ends the hold
//   stays until the PC has locked (qr_host_main.cpp).
// - The notice says a technician is working on the PC while any technician holds it, else that
//   the PC's own user is using it remotely (QR_PERM_OWN_USER), by name.
#pragma once
#include <windows.h>

#include <functional>
#include <memory>
#include <string>

namespace qr {

// dwExtraInfo of every input QuicRemote injects ("QRIN").
constexpr ULONG_PTR kInjectedTag = 0x5152494Eu;

// Turns privacy mode on, or keeps it on, until the returned hold is released. nullptr and why
// when it can't be turned on. ownUser: the hold is the PC's own user's (their name, UTF-8), not a
// technician's.
std::shared_ptr<void> HoldPrivacy(std::string &why, bool ownUser = false, const std::string &name = std::string());

// Is privacy mode on now (for the stats line)?
bool PrivacyOn();

// What Ctrl+Alt+Delete at the PC does while privacy mode is on: runs on the privacy thread,
// keep it short (a flag for the main loop). Set once, before any hold.
void SetPrivacyEscape(std::function<void()> escape);

// Locking the PC after the PC's own user's remote session (their desktop must not stay open to
// whoever sits down at it). PcLocked: this process's session is locked, disconnected or has
// nobody signed in. LockPc asks Windows to lock it (LockWorkStation: it locks a moment later);
// DisconnectPcSession disconnects it instead (the sign-in screen), for when locking won't.
bool PcLocked();
bool LockPc(std::string &why);
bool DisconnectPcSession(std::string &why);

} // namespace qr
