// quicremote:// session links: parsing, and the checks that keep a web page from pointing the
// viewer at a host of its choosing. Uses the token vectors (gen_token_vectors.exs).
// SPDX-License-Identifier: AGPL-3.0-or-later
#include "qr_link.h"
#include "qr_relay.h"
#include "token_vectors.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#define CHECK(c)                                                                \
    do {                                                                        \
        if (!(c)) {                                                             \
            std::fprintf(stderr, "%s:%d: CHECK(%s)\n", __FILE__, __LINE__, #c); \
            std::exit(1);                                                       \
        }                                                                       \
    } while (0)

using qr::SessionLink;

namespace {

constexpr uint64_t kNow = 1765000000 + 100, kExpires = 1765043200;

std::string Hex(const uint8_t *p, size_t n) {
    std::string s;
    char x[3];
    for (size_t i = 0; i < n; i++) {
        std::snprintf(x, sizeof x, "%02x", p[i]);
        s += x;
    }
    return s;
}

const std::string kSession = "000102030405060708090a0b0c0d0e0f";
const std::string kPin = std::string(64, 'a');
const std::string kKey1 = Hex(kKey1Pub, sizeof kKey1Pub);
const std::string kKey2 = Hex(kKey2Pub, sizeof kKey2Pub);

// A relay token's shape (the relay checks its MAC, the viewer doesn't): version, role, session,
// expiry, MAC.
std::string RelayToken(uint8_t role = QR_RELAY_ROLE_VIEWER, uint8_t first = 0) {
    uint8_t t[QR_RELAY_TOKEN_LEN] = {1, role};
    for (int i = 0; i < 16; i++) t[2 + i] = (uint8_t)(first + i);
    for (int i = 0; i < 8; i++) t[18 + i] = (uint8_t)(i == 7 ? 0x10 : 0);
    return Hex(t, sizeof t);
}

std::string Link(const std::string &grant, const std::string &extra = "", const std::string &relayToken = RelayToken(),
                 const std::string &session = kSession) {
    return "quicremote://connect?relay=relay.example:51922&relay_token=" + relayToken + "&pin=" + kPin + "&grant=" + grant +
           "&session=" + session + "&name=PC-01" + extra;
}

const std::string kGrant = Hex(kViewerOk, sizeof kViewerOk);

bool Opens(const std::string &url, std::string *whyOut = nullptr, const std::string &keys = kKey1, uint64_t now = kNow,
           SessionLink *out = nullptr) {
    SessionLink l;
    std::string why;
    const bool ok = qr::ParseSessionLink(url, l, why) && qr::CheckSessionLink(l, keys, now, why);
    if (whyOut) *whyOut = why;
    if (out) *out = l;
    return ok;
}

void test_good_link() {
    SessionLink l;
    std::string why;
    CHECK(Opens(Link(kGrant), &why, kKey1, kNow, &l));
    CHECK(l.relay == "relay.example:51922");
    CHECK(l.relayToken.size() == QR_RELAY_TOKEN_LEN && l.relayToken[1] == QR_RELAY_ROLE_VIEWER);
    CHECK(l.pin == kPin);
    CHECK(l.grant.size() == sizeof kViewerOk);
    CHECK(l.session[0] == 0 && l.session[15] == 15);
    CHECK(l.name == "PC-01");
    CHECK(l.deviceId == 228);
    CHECK(l.tech == "Test Tech");

    // Either of two keys (a rotation), a trailing slash, any case in the scheme, unknown keys
    // ignored, a fragment dropped.
    CHECK(Opens(Link(kGrant), nullptr, kKey2 + "," + kKey1));
    std::string slash = Link(kGrant);
    slash.replace(0, std::strlen("quicremote://connect"), "QuicRemote://CONNECT/");
    CHECK(Opens(slash));
    CHECK(Opens(Link(kGrant, "&later=1&=&&")));
    CHECK(Opens(Link(kGrant, "#frag")));
}

void test_not_a_link() {
    std::string why;
    CHECK(!Opens("https://example.com/?relay=x", &why));
    CHECK(!Opens("quicremote://connectx?relay=a:1", &why));
    CHECK(!Opens("quicremote://other?relay=a:1", &why));
    CHECK(!Opens("quicremote://connect", &why));
    CHECK(!Opens(Link(kGrant) + std::string(17000, 'x'), &why));
    CHECK(why == "the link is too long");
    CHECK(!Opens(Link(kGrant, "&name=twice"), &why));
    CHECK(why == "the link gives name twice");
    CHECK(!Opens(Link(kGrant, "&x=%zz"), &why));
    CHECK(why == "the link is garbled");
    CHECK(!Opens(Link(kGrant, "&x=%4"), &why));
    std::string noGrant = Link(kGrant);
    noGrant.replace(noGrant.find("&grant="), 7 + kGrant.size(), "");
    CHECK(!Opens(noGrant, &why));
    CHECK(why == "the link has no grant");
}

void test_fields() {
    std::string why;
    for (const char *relay : {"relay.example:0x1", "relay example:1", "relay.example:", ":1", "relay.example:123456", "relay.example:65536", "relay.example:0", "r;calc:1"}) {
        std::string url = Link(kGrant);
        url.replace(url.find("relay.example:51922"), std::strlen("relay.example:51922"), relay);
        CHECK(!Opens(url, &why));
    }
    std::string v6 = Link(kGrant);
    v6.replace(v6.find("relay.example:51922"), std::strlen("relay.example:51922"), "[2001:db8::1]:51922");
    CHECK(Opens(v6, &why));

    CHECK(!Opens(Link(kGrant, "", RelayToken(QR_RELAY_ROLE_HOST)), &why));
    CHECK(why == "the link's relay token is not a viewer's");
    CHECK(!Opens(Link(kGrant, "", RelayToken().substr(2)), &why));
    CHECK(!Opens(Link(kGrant, "", "02" + RelayToken().substr(2)), &why));
    CHECK(!Opens(Link(kGrant, "", RelayToken(QR_RELAY_ROLE_VIEWER, 1)), &why));
    CHECK(why == "the link's relay token is for another session");

    std::string badPin = Link(kGrant);
    badPin.replace(badPin.find(kPin), kPin.size(), std::string(62, 'a'));
    CHECK(!Opens(badPin, &why));
    CHECK(!Opens(Link("zz" + kGrant), &why));
    CHECK(!Opens(Link(kGrant, "", RelayToken(), "00"), &why));
}

void test_grant() {
    std::string why;
    // Not the platform's key, tampered, the host's kind, expired, not yet valid, no key at all.
    CHECK(!Opens(Link(Hex(kOtherKey, sizeof kOtherKey)), &why));
    CHECK(why == "the link's grant: the token's signature is not the platform's");
    CHECK(!Opens(Link(Hex(kTampered, sizeof kTampered)), &why));
    CHECK(!Opens(Link(Hex(kHostOk, sizeof kHostOk)), &why));
    CHECK(!Opens(Link(kGrant), &why, kKey1, kExpires + 3600));
    CHECK(!Opens(Link(kGrant), &why, kKey1, 1765000000 - 3600));
    CHECK(!Opens(Link(kGrant), &why, ""));
    CHECK(why == "this viewer has no platform key (QuicRemoteViewer --register-links KEY)");
    CHECK(!Opens(Link(kGrant), &why, "04zz"));
    CHECK(!Opens(Link("00" + kGrant), &why));

    // A genuine grant for another session than the link's (and its relay token's).
    uint8_t other[QR_RELAY_TOKEN_LEN] = {1, QR_RELAY_ROLE_VIEWER};
    for (int i = 0; i < 16; i++) other[2 + i] = (uint8_t)(0xA0 + i);
    const std::string otherSession = Hex(other + 2, 16);
    CHECK(!Opens(Link(kGrant, "", Hex(other, sizeof other), otherSession), &why));
    CHECK(why == "the link's grant is for another session");

    SessionLink l;
    CHECK(Opens(Link(Hex(kUnicodeTech, sizeof kUnicodeTech)), &why, kKey1, kNow, &l));
    CHECK(l.tech == "Zo\xC3\xAB \xC3\x85ngstr\xC3\xB6m");
}

void test_name() {
    SessionLink l;
    std::string why;
    std::string url = Link(kGrant);
    url.replace(url.find("name=PC-01"), std::strlen("name=PC-01"), "name=Front+desk%0d%0a%1b%5b2J%e2%80%94PC");
    CHECK(Opens(url, &why, kKey1, kNow, &l));
    CHECK(l.name == "Front desk[2J\xE2\x80\x94PC");

    // At most 128 bytes, never half a character: 127 ASCII, then a 3-byte dash.
    url = Link(kGrant);
    url.replace(url.find("name=PC-01"), std::strlen("name=PC-01"), "name=" + std::string(127, 'x') + "%e2%80%94");
    CHECK(Opens(url, &why, kKey1, kNow, &l));
    CHECK(l.name == std::string(127, 'x'));

    url = Link(kGrant);
    url.replace(url.find("&name=PC-01"), std::strlen("&name=PC-01"), "");
    CHECK(Opens(url, &why, kKey1, kNow, &l));
    CHECK(l.name.empty());
}

void test_command() {
    CHECK(qr::LinkCommand(L"C:\\Program Files\\QuicRemote\\QuicRemoteViewer.exe", "04ab,04cd") ==
          L"\"C:\\Program Files\\QuicRemote\\QuicRemoteViewer.exe\" --trust-key 04ab,04cd --link \"%1\"");
    std::string err;
    CHECK(!qr::RegisterLinks(L"C:\\x.exe", "", err));
    CHECK(!qr::RegisterLinks(L"C:\\x.exe", kKey1 + ", " + kKey2, err)); // a space would split the command line
}

} // namespace

int main() {
    test_good_link();
    test_not_a_link();
    test_fields();
    test_grant();
    test_name();
    test_command();
    std::printf("test_link: ok\n");
    return 0;
}
