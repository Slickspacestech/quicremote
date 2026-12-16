// Clipboard sharing for QuicRemote, the same code on the host and in the viewer.
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// A hidden window on its own thread listens for clipboard changes. Text goes as UTF-8, a picture
// as PNG (a copied bitmap is encoded; a PNG on the clipboard is passed as it is). What arrives
// from the other side is put on the clipboard as text, or as a PNG plus a bitmap for programs
// that only take bitmaps, and is never sent back: the clipboard's sequence number and a hash of
// what was applied both say "that one came from the other side".
//
// One per session: the change numbers (newer wins) belong to that session's peer.
#pragma once
#include <windows.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace qr {

class ClipboardSync {
public:
    // The local clipboard changed. id: this side's change number. Runs on the clipboard thread.
    using Send = std::function<void(uint64_t id, uint64_t format, const std::vector<uint8_t> &data)>;
    // Something to tell the person ("Copied a picture from the PC"). Clipboard thread.
    using Notify = std::function<void(const std::string &)>;
    static constexpr size_t kMaxBytes = 15u << 20; // under the transport's 16 MB per stream

    // peer: the other side, as people call it ("the PC", "the technician").
    ClipboardSync(Send send, Notify notify, std::string peer, bool log);
    ~ClipboardSync();
    ClipboardSync(const ClipboardSync &) = delete;
    ClipboardSync &operator=(const ClipboardSync &) = delete;

    // From the other side; any thread. id: its change number: an older one than the last
    // applied is dropped (bulk streams can finish out of order).
    void Apply(uint64_t id, uint64_t format, const uint8_t *data, size_t len);
    // Send what is on the clipboard now, even if it was sent before (sharing turned back on).
    void SendCurrent();
    void SetEnabled(bool on) { enabled_ = on; } // off: neither sends nor applies
    bool Enabled() const { return enabled_; }

private:
    static LRESULT CALLBACK WndProc(HWND, UINT, WPARAM, LPARAM);
    void run();
    void readAndSend(bool force);
    void applyPending();
    void say(const std::string &s);

    Send send_;
    Notify notify_;
    std::string peer_;
    bool log_;
    std::atomic<bool> enabled_{true};
    std::thread thread_;
    std::atomic<HWND> hwnd_{nullptr};
    std::mutex mu_;
    std::condition_variable started_;
    bool up_ = false; // under mu_: the window exists (or failed to)

    struct Pending {
        uint64_t id = 0, format = 0;
        std::vector<uint8_t> data;
        bool set = false;
    } pending_;                  // under mu_
    uint64_t lastAppliedId_ = 0; // under mu_

    // Clipboard thread only.
    uint64_t nextId_ = 1;
    DWORD appliedSeq_ = 0;
    uint64_t lastHash_ = 0;
};

} // namespace qr
