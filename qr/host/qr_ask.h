// Ask first: the person at the PC allows or refuses a technician's session. SPDX-License-Identifier: AGPL-3.0-or-later
//
// The prompt is a small top-most window on this process's desktop (the console session's Default
// desktop, for the service's host too). It never takes the keyboard focus and has no default
// button, so a key pressed while the user types elsewhere can't answer it; only a click does.
// Nobody answering within the time is a refusal.
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace qr {

enum class AskAnswer { Allowed, Denied, NoAnswer, Failed };

// Whether someone can answer: a user is signed in to this process's session and it isn't locked.
// Else false and why (sent to the technician).
bool CanAsk(std::string &why);

// Shows the prompt for a technician (tech: UTF-8, may be empty) of an MSP (org: UTF-8, may be
// empty: "Jordan Tech from Example IT wants to connect") who would get perms (QR_PERM_x), under
// the PC's MSP's brand (qr_brand.h),
// and calls done once from the prompt's own thread with the answer and, for a refusal, why.
// tick(seconds left) is called each second from that thread. Dropping the returned handle closes
// the prompt and joins its thread; done is then never called (or has already returned).
std::shared_ptr<void> AskUser(const std::string &tech, const std::string &org, uint64_t perms, int timeoutS,
                              std::function<void(AskAnswer, const std::string &why)> done,
                              std::function<void(int left)> tick = nullptr);

} // namespace qr
