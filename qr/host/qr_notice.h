// While technicians are connected: a notice on the PC's screen. SPDX-License-Identifier: AGPL-3.0-or-later
//
// A small top-most window at the bottom right of the main display says who is connected (the
// technician and their MSP, from the platform's token: "Jordan Tech from Example IT", or the
// PC's own user connecting from elsewhere: "Jordan Lee is using this PC remotely") and
// whether they can use the mouse and keyboard, under the PC's MSP's brand (qr_brand.h),
// with an "End session" button for the person at the PC. Like the Ask-first prompt it never takes
// the keyboard focus and has no default button, so only a click ends anything. It stays in the
// picture, so the technician sees it too and doesn't click it by accident. It is hidden while
// privacy mode covers the screens (that notice says a technician is working) and goes away when
// the last technician leaves.
#pragma once
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace qr {

struct NoticeEntry {
    std::string tech; // UTF-8, may be empty
    bool control = false;
    std::string org;  // the technician's MSP, UTF-8, may be empty
    bool ownUser = false; // the PC's own user, not a technician (QR_PERM_OWN_USER): tech is their name
    bool operator==(const NoticeEntry &o) const {
        return tech == o.tech && control == o.control && org == o.org && ownUser == o.ownUser;
    }
};

class SessionNotice {
public:
    // onEnd runs on the notice's own thread when "End session" is clicked: keep it short.
    explicit SessionNotice(std::function<void()> onEnd);
    ~SessionNotice();
    SessionNotice(const SessionNotice &) = delete;
    SessionNotice &operator=(const SessionNotice &) = delete;

    // Who is connected now; empty (or hidden) takes the notice away. Cheap when nothing changed
    // (a new brand, SetBrand, counts as a change: the notice redraws).
    void Update(const std::vector<NoticeEntry> &entries, bool hidden);

    // What it says, for the log and tests: the title and the line under it.
    static std::wstring Title(const std::vector<NoticeEntry> &entries);
    static std::wstring Detail(const std::vector<NoticeEntry> &entries);

private:
    struct Impl;
    std::shared_ptr<Impl> p_;
};

} // namespace qr
