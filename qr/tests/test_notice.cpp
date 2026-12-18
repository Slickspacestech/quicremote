// The PC's "connected" notice: what it says (no window is made here). SPDX-License-Identifier: AGPL-3.0-or-later
#include "qr_notice.h"
#include "qr_brand.h"

#include <cstdio>
#include <cstdlib>

#define CHECK(c)                                                                \
    do {                                                                        \
        if (!(c)) {                                                             \
            std::fprintf(stderr, "%s:%d: CHECK(%s)\n", __FILE__, __LINE__, #c); \
            std::exit(1);                                                       \
        }                                                                       \
    } while (0)

using qr::NoticeEntry;
using qr::SessionNotice;

int main() {
    CHECK(SessionNotice::Title({}).empty() && SessionNotice::Detail({}).empty());
    CHECK(SessionNotice::Title({{"Jordan Tech", true}}) == L"Jordan Tech is connected to this PC");
    CHECK(SessionNotice::Detail({{"Jordan Tech", true}}) == L"They can see the screen and use the mouse and keyboard.");
    CHECK(SessionNotice::Detail({{"Jordan Tech", false}}) == L"They can see the screen.");
    CHECK(SessionNotice::Title({{"", false}}) == L"A technician is connected to this PC");
    // The technician's own MSP, from the token (on a shared client it isn't the PC's).
    CHECK(SessionNotice::Title({{"Jordan Tech", true, "Example IT"}}) == L"Jordan Tech from Example IT is connected to this PC");
    CHECK(SessionNotice::Title({{"", true, "Example IT"}}) == L"A technician from Example IT is connected to this PC");
    CHECK(!(NoticeEntry{"Ann", true, "A"} == NoticeEntry{"Ann", true, "B"}));
    // UTF-8 names; line breaks and direction overrides never reach the screen.
    CHECK(SessionNotice::Title({{"Zo\xC3\xAB\r\n\xE2\x80\xAE" "evil", false}}) == L"Zoëevil is connected to this PC");
    const std::vector<NoticeEntry> two = {{"Ann", false}, {"Bo", true}};
    CHECK(SessionNotice::Title(two) == L"2 technicians are connected to this PC");
    CHECK(SessionNotice::Detail(two) == L"Ann, Bo. They can see the screen and use the mouse and keyboard.");
    // The PC's own user working from elsewhere (QR_PERM_OWN_USER): no MSP, never "a technician".
    CHECK(SessionNotice::Title({{"Jordan Lee", true, "Example Co", true}}) == L"Jordan Lee is using this PC remotely");
    CHECK(SessionNotice::Title({{"", true, "", true}}) == L"Someone is using this PC remotely");
    CHECK(!(NoticeEntry{"Ann", true, "", true} == NoticeEntry{"Ann", true, "", false}));
    const std::vector<NoticeEntry> mixed = {{"Jordan Lee", true, "Example Co", true}, {"Bo", true, "Example IT"}};
    CHECK(SessionNotice::Title(mixed) == L"2 people are connected to this PC");
    CHECK(SessionNotice::Detail(mixed) == L"Jordan Lee, Bo from Example IT. They can see the screen and use the mouse and keyboard.");
    // The privacy screen: a technician's hold says so, else the PC's own user's.
    CHECK(qr::PrivacyTitle(L"Example IT", true, "") == L"Your Example IT technician is working on this PC");
    CHECK(qr::PrivacyTitle(L"", true, "Jordan Lee") == L"Your technician is working on this PC");
    CHECK(qr::PrivacyTitle(L"Example IT", false, "Jordan Lee") == L"Jordan Lee is using this PC remotely");
    CHECK(qr::PrivacyTitle(L"Example IT", false, "\xE2\x80\xAE") == L"Someone is using this PC remotely");
    CHECK(qr::PrivacyEscapeHint(true) == L"To end it now, press Ctrl+Alt+Delete.");
    CHECK(qr::PrivacyEscapeHint(false) == L"To end it now and lock this PC, press Ctrl+Alt+Delete.");
    // Nothing to show: no window, no thread.
    {
        SessionNotice n(nullptr);
        n.Update({}, false);
        n.Update({}, true);
    }
    std::printf("test_notice: ok\n");
    return 0;
}
