// The person at the PC takes it back: Ctrl+Alt+Delete while privacy mode covers the screens.
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Privacy mode blocks the PC's own keyboard and mouse, and covers the notice whose "End session"
// button would otherwise end a session. Someone at the PC who needs it back (the PC's user
// working from home forgot to disconnect, a technician's session is in the way) presses
// Ctrl+Alt+Delete, as the privacy screen says, and every session ends as with that button.
//
// Windows keeps Ctrl+Alt+Delete for itself: no program can block it, and it shows the secure
// desktop at once. A low-level keyboard hook still sees the Ctrl and Alt before it, and may or
// may not see the Delete. So the privacy hook notes when the PC's own Ctrl and Alt are held
// together, and it counts as Ctrl+Alt+Delete when the hook sees the Delete (main or keypad) then,
// or when the secure desktop comes up within kChordMs of it. Only the PC's own keys count: the
// remote user's arrive injected and tagged, and the hook passes them on before this class sees
// them, and their Ctrl+Alt+Delete (SendSAS) presses no keys. The secure desktop alone (a UAC
// prompt, the lock screen) is never enough.
//
// Pure (no Windows, no clock of its own): the privacy thread's hook calls Key and its timer
// calls Desktop, both on that one thread.
#pragma once
#include <cstdint>

namespace qr {

class EscapeWatch {
public:
    static constexpr uint64_t kChordMs = 3000;

    // One of the PC's own key events (a virtual-key code, down or up). True when it is the
    // Delete of Ctrl+Alt+Delete.
    bool Key(uint32_t vk, bool down, uint64_t nowMs) {
        switch (vk) {
        case kVkControl: lctrl_ = rctrl_ = down; break; // the generic code: both sides
        case kVkLControl: lctrl_ = down; break;
        case kVkRControl: rctrl_ = down; break;
        case kVkMenu: lalt_ = ralt_ = down; break;
        case kVkLMenu: lalt_ = down; break;
        case kVkRMenu: ralt_ = down; break;
        default: break;
        }
        const bool chord = (lctrl_ || rctrl_) && (lalt_ || ralt_);
        if (!down || !chord) return false;
        if (vk == kVkDelete || vk == kVkDecimal) {
            Reset();
            return true;
        }
        chordAt_ = nowMs;
        hasChord_ = true;
        return false;
    }

    // The input desktop now: secure (not the user's own) or not. True when the secure desktop
    // came up within kChordMs of the PC's own Ctrl+Alt (Ctrl+Alt+Delete, the Delete unseen).
    bool Desktop(bool secure, uint64_t nowMs) {
        const bool cameUp = secure && !secure_;
        const bool fire = cameUp && hasChord_ && nowMs >= chordAt_ && nowMs - chordAt_ <= kChordMs;
        if (secure != secure_) Reset(); // key-ups are lost while the secure desktop has the keyboard
        secure_ = secure;
        return fire;
    }

private:
    // Virtual-key codes (winuser.h), here so the class needs no Windows headers.
    static constexpr uint32_t kVkControl = 0x11, kVkMenu = 0x12, kVkDelete = 0x2E, kVkDecimal = 0x6E;
    static constexpr uint32_t kVkLControl = 0xA2, kVkRControl = 0xA3, kVkLMenu = 0xA4, kVkRMenu = 0xA5;

    void Reset() {
        lctrl_ = rctrl_ = lalt_ = ralt_ = false;
        hasChord_ = false;
    }

    bool lctrl_ = false, rctrl_ = false, lalt_ = false, ralt_ = false;
    bool hasChord_ = false;
    uint64_t chordAt_ = 0;
    bool secure_ = false;
};

} // namespace qr
