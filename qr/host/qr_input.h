// Input from the technician, put into the PC as if from its own mouse and keyboard.
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// One thread per viewer does all the injecting, so it can follow the input desktop (the sign-in
// and UAC screens are a different desktop; switching needs SYSTEM, which the service gives the
// host) and so a slow keystroke paste never holds up an msquic callback.
//
// Keys travel as scan codes: the PC's own keyboard layout turns them into characters, the way a
// keyboard plugged into it would. Keystroke paste types text in one of two ways: as Unicode
// characters (any app that reads text), or as the key presses that make each character on the
// PC's layout (VM and iDRAC/iLO consoles, which ignore Unicode input).
#pragma once
#include "qr_wire.h"

#include <windows.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>

namespace qr {

// The service's event for Ctrl+Alt+Del (qr_host --sas-event): Windows takes it only from the
// service process itself, so the host asks the service. Unset = try SendSAS here.
void SetSasEvent(const std::wstring &name);

class InputInjector {
public:
    // send: a message back to the viewer (TYPE_DONE, NOTICE). Called from the injector's thread.
    using Send = std::function<void(const qr_msg &)>;
    // displays: display id -> its rectangle on the virtual desktop, in physical pixels.
    InputInjector(std::map<uint64_t, RECT> displays, Send send, bool log);
    ~InputInjector(); // releases whatever the viewer left held, then stops

    void Mouse(const qr_mouse &m);
    void Key(const qr_key &k);
    void Sas();
    void TypeText(uint64_t mode, uint64_t intervalMs, const uint8_t *utf8, size_t len);
    void AbortTyping();
    void ReleaseAll(); // the viewer lost focus, or is going away
    void SetDisplays(std::map<uint64_t, RECT> displays); // a monitor was plugged in, removed or resized

private:
    struct Event {
        enum Kind { Mouse, Key, Sas, Type, Abort, Release } kind;
        qr_mouse mouse{};
        qr_key key{};
        uint64_t mode = 0, intervalMs = 0;
        std::wstring text;
    };
    void run();
    void handle(Event &e);
    void mouse(const qr_mouse &m);
    void key(const qr_key &k);
    void releaseAll();
    void sas();
    void typeNext();
    void planChar(wchar_t c, wchar_t next, size_t &advance);
    bool sendInputs(UINT n, INPUT *in);
    void sendScan(uint32_t scan, bool up);
    void notice(uint64_t level, const std::string &text);
    void finishTyping(uint64_t status);

    std::mutex dmu_; // displays_
    std::map<uint64_t, RECT> displays_;
    Send send_;
    bool log_;

    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<Event> queue_;
    bool stop_ = false;
    std::atomic<bool> abort_{false};
    std::thread thread_;

    // Injector thread only.
    uint64_t keysDown_[8] = {};   // scan codes 0..0x1FF the viewer holds down
    bool vkPauseDown_ = false;
    uint32_t buttons_ = 0;        // QR_BUTTON_x bits held
    uint64_t lastSyncMs_ = 0;
    // The paste in progress.
    std::wstring typing_;
    size_t typed_ = 0, typedChars_ = 0;
    uint64_t typeMode_ = 0, typeIntervalMs_ = 0, nextCharMs_ = 0;
    // The current character as steps a few milliseconds apart (modifiers down, key down, key
    // up, modifiers up): text boxes that go through the text services (the new Notepad, many
    // XAML and browser fields) drop letters, repeat them and lose Shift when a whole
    // character arrives in one burst.
    struct Step {
        INPUT in[4];
        UINT n = 0;
        uint64_t waitMs = 0; // before the next step
    };
    std::deque<Step> steps_;
    bool typingActive_ = false;
    HKL layout_ = nullptr;
};

} // namespace qr
