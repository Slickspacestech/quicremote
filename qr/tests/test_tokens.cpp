// Session tokens: vectors signed by Erlang's :crypto (as the platform will sign them), checked by
// the host's CNG verifier. SPDX-License-Identifier: AGPL-3.0-or-later
#include "qr_grant.h"
#include "qr_token.h"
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

using qr::GrantVerifier;

namespace {

constexpr uint64_t kNotBefore = 1765000000, kExpires = 1765043200, kDevice = 228;
constexpr uint64_t kNow = kNotBefore + 100;

bool Ok(const GrantVerifier &v, const uint8_t *t, size_t n, uint64_t kind = QR_TOKEN_VIEWER, uint64_t dev = kDevice,
        uint64_t now = kNow, std::string *whyOut = nullptr) {
    qr_token tok;
    std::string why;
    const bool ok = v.Verify(t, n, kind, dev, now, tok, why);
    if (whyOut) *whyOut = why;
    return ok;
}

void test_keys() {
    GrantVerifier v;
    std::string err;
    CHECK(!v.HasKeys());
    CHECK(!v.AddKey(kKey1Pub, 64, err));
    uint8_t compressed[65];
    std::memcpy(compressed, kKey1Pub, 65);
    compressed[0] = 0x02;
    CHECK(!v.AddKey(compressed, 65, err));
    CHECK(!v.AddKeyHex("04zz", err));
    std::string hex;
    for (uint8_t b : kKey1Pub) {
        char x[3];
        std::snprintf(x, sizeof x, "%02x", b);
        hex += x;
    }
    CHECK(v.AddKeyHex(hex, err));
    CHECK(v.HasKeys());
    std::string why;
    CHECK(Ok(v, kViewerOk, sizeof kViewerOk, QR_TOKEN_VIEWER, kDevice, kNow, &why));
}

void test_viewer_token() {
    GrantVerifier v;
    std::string err, why;
    CHECK(v.AddKey(kKey1Pub, sizeof kKey1Pub, err));
    qr_token t;
    CHECK(v.Verify(kViewerOk, sizeof kViewerOk, QR_TOKEN_VIEWER, kDevice, kNow, t, why));
    CHECK(t.kind == QR_TOKEN_VIEWER && t.device_id == kDevice && t.permissions == 0x7F && t.approval == QR_APPROVAL_UNATTENDED);
    CHECK(t.not_before == kNotBefore && t.expires == kExpires);
    CHECK(t.tech.n == 9 && std::memcmp(t.tech.p, "Test Tech", 9) == 0);
    for (int i = 0; i < 16; i++) CHECK(t.session[i] == i);
    // Claims.
    CHECK(!Ok(v, kViewerOk, sizeof kViewerOk, QR_TOKEN_VIEWER, kDevice + 1, kNow, &why) && why.find("another PC") != std::string::npos);
    CHECK(!Ok(v, kViewerOk, sizeof kViewerOk, QR_TOKEN_HOST, kDevice, kNow, &why));
    CHECK(Ok(v, kViewerOk, sizeof kViewerOk, QR_TOKEN_VIEWER, kDevice, kExpires + QR_TOKEN_SKEW_S - 1));
    CHECK(!Ok(v, kViewerOk, sizeof kViewerOk, QR_TOKEN_VIEWER, kDevice, kExpires + QR_TOKEN_SKEW_S, &why) &&
          why.find("expired") != std::string::npos);
    CHECK(Ok(v, kViewerOk, sizeof kViewerOk, QR_TOKEN_VIEWER, kDevice, kNotBefore - QR_TOKEN_SKEW_S));
    CHECK(!Ok(v, kViewerOk, sizeof kViewerOk, QR_TOKEN_VIEWER, kDevice, kNotBefore - QR_TOKEN_SKEW_S - 1, &why) &&
          why.find("not valid yet") != std::string::npos);
}

void test_signatures() {
    GrantVerifier v;
    std::string err, why;
    CHECK(v.AddKey(kKey1Pub, sizeof kKey1Pub, err));
    CHECK(!Ok(v, kTampered, sizeof kTampered, QR_TOKEN_VIEWER, kDevice, kNow, &why) && why.find("signature") != std::string::npos);
    CHECK(!Ok(v, kTampered, sizeof kTampered, QR_TOKEN_VIEWER, 484, kNow, &why)); // the device it now names
    CHECK(!Ok(v, kOtherKey, sizeof kOtherKey, QR_TOKEN_VIEWER, kDevice, kNow, &why));
    CHECK(v.AddKey(kKey2Pub, sizeof kKey2Pub, err)); // a key being rotated in
    CHECK(Ok(v, kOtherKey, sizeof kOtherKey));
    CHECK(Ok(v, kViewerOk, sizeof kViewerOk));
    // Every single-bit change anywhere in the token is refused.
    std::vector<uint8_t> t(kViewerOk, kViewerOk + sizeof kViewerOk);
    for (size_t i = 0; i < t.size(); i++)
        for (int bit = 0; bit < 8; bit++) {
            t[i] ^= (uint8_t)(1 << bit);
            CHECK(!Ok(v, t.data(), t.size()));
            t[i] ^= (uint8_t)(1 << bit);
        }
    // And every truncation or extension.
    for (size_t n = 0; n < t.size(); n++) CHECK(!Ok(v, t.data(), n));
    t.push_back(0);
    CHECK(!Ok(v, t.data(), t.size()));
    CHECK(!Ok(v, nullptr, 0));
}

void test_other_vectors() {
    GrantVerifier v;
    std::string err, why;
    CHECK(v.AddKey(kKey1Pub, sizeof kKey1Pub, err));
    qr_token t;
    // No org: an older platform's token.
    CHECK(v.Verify(kViewerOk, sizeof kViewerOk, QR_TOKEN_VIEWER, kDevice, kNow, t, why));
    CHECK(t.org.n == 0);
    // The technician's MSP.
    CHECK(v.Verify(kWithOrg, sizeof kWithOrg, QR_TOKEN_VIEWER, kDevice, kNow, t, why));
    CHECK(t.org.n == 10 && std::memcmp(t.org.p, "Example IT", 10) == 0);
    CHECK(t.tech.n == 9 && std::memcmp(t.tech.p, "Test Tech", 9) == 0);
    // A later platform's fields after org: signed, ignored.
    CHECK(v.Verify(kExtraFields, sizeof kExtraFields, QR_TOKEN_VIEWER, kDevice, kNow, t, why));
    CHECK(t.org.n == 10 && std::memcmp(t.org.p, "Example IT", 10) == 0);
    // An org too long, or one whose length runs past the payload, is no token at all.
    CHECK(qr_token_parse(kOrgTooLong, sizeof kOrgTooLong, &t) == QR_E_INVALID);
    CHECK(qr_token_parse(kOrgPastEnd, sizeof kOrgPastEnd, &t) == QR_E_INVALID);
    // A newer version is refused, not guessed at.
    CHECK(qr_token_parse(kVersion2, sizeof kVersion2, &t) == QR_E_UNKNOWN);
    CHECK(!Ok(v, kVersion2, sizeof kVersion2, QR_TOKEN_VIEWER, kDevice, kNow, &why) && why.find("newer") != std::string::npos);
    // UTF-8 names.
    CHECK(v.Verify(kUnicodeTech, sizeof kUnicodeTech, QR_TOKEN_VIEWER, kDevice, kNow, t, why));
    CHECK(t.tech.n == std::strlen("Zo\xc3\xab \xc3\x85ngstr\xc3\xb6m") && std::memcmp(t.tech.p, "Zo\xc3\xab \xc3\x85ngstr\xc3\xb6m", t.tech.n) == 0);
    // Large device ids (4-byte varints).
    CHECK(v.Verify(kBigDevice, sizeof kBigDevice, QR_TOKEN_VIEWER, 4000000000ull, kNow, t, why));
}

void test_host_token_once() {
    GrantVerifier v;
    std::string err, why;
    CHECK(v.AddKey(kKey1Pub, sizeof kKey1Pub, err));
    qr_token t;
    CHECK(v.Verify(kHostOk, sizeof kHostOk, QR_TOKEN_HOST, kDevice, kNotBefore + 10, t, why));
    CHECK(t.approval == QR_APPROVAL_ASK && t.expires == kNotBefore + 120);
    CHECK(!Ok(v, kHostOk, sizeof kHostOk, QR_TOKEN_VIEWER, kDevice, kNotBefore + 10));
    CHECK(!Ok(v, kHostOk, sizeof kHostOk, QR_TOKEN_HOST, kDevice, kNotBefore + 120 + QR_TOKEN_SKEW_S, &why)); // the start window is over
    CHECK(v.UseOnce(t, kNotBefore + 10, why));
    CHECK(!v.UseOnce(t, kNotBefore + 20, why) && why.find("started already") != std::string::npos);
    // Forgotten only once it can no longer be used anyway.
    CHECK(!v.UseOnce(t, kNotBefore + 120 + QR_TOKEN_SKEW_S, why));
    CHECK(v.UseOnce(t, kNotBefore + 120 + QR_TOKEN_SKEW_S + 1, why));
}

} // namespace

// configure replaces the keys while sessions may be verifying: all or nothing, used ids kept.
void test_set_keys() {
    auto hex = [](const uint8_t *p, size_t n) {
        static const char d[] = "0123456789abcdef";
        std::string s;
        for (size_t i = 0; i < n; i++) s += d[p[i] >> 4], s += d[p[i] & 15];
        return s;
    };
    GrantVerifier v;
    std::string err, why;
    qr_token t;
    CHECK(!v.HasKeys());
    CHECK(v.SetKeysHex({hex(kKey2Pub, sizeof kKey2Pub)}, err) && v.HasKeys());
    CHECK(!Ok(v, kViewerOk, sizeof kViewerOk)); // signed with key 1
    CHECK(v.SetKeysHex({hex(kKey2Pub, sizeof kKey2Pub), hex(kKey1Pub, sizeof kKey1Pub)}, err));
    CHECK(Ok(v, kViewerOk, sizeof kViewerOk));
    // A bad key changes nothing.
    CHECK(!v.SetKeysHex({hex(kKey2Pub, sizeof kKey2Pub), "zz"}, err));
    CHECK(Ok(v, kViewerOk, sizeof kViewerOk));
    CHECK(!v.SetKeysHex({"a", "b", "c", "d", "e"}, err) && err.find("4") != std::string::npos);
    // A used host token stays used across a key change.
    CHECK(v.Verify(kHostOk, sizeof kHostOk, QR_TOKEN_HOST, kDevice, kNotBefore + 10, t, why));
    CHECK(v.UseOnce(t, kNotBefore + 10, why));
    CHECK(v.SetKeysHex({hex(kKey1Pub, sizeof kKey1Pub)}, err));
    CHECK(!v.UseOnce(t, kNotBefore + 20, why));
    // No keys at all: nothing verifies.
    CHECK(v.SetKeysHex({}, err) && !v.HasKeys());
    CHECK(!Ok(v, kViewerOk, sizeof kViewerOk));
}

int main() {
    test_keys();
    test_viewer_token();
    test_signatures();
    test_other_vectors();
    test_host_token_once();
    test_set_keys();
    std::printf("test_tokens: ok\n");
    return 0;
}
