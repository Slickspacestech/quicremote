// Checks platform-signed session tokens with CNG. SPDX-License-Identifier: AGPL-3.0-or-later
#include "qr_grant.h"

#include <cstring>
#include <ctime>

namespace qr {

GrantVerifier::~GrantVerifier() {
    for (auto k : keys_) BCryptDestroyKey(k);
    if (alg_) BCryptCloseAlgorithmProvider(alg_, 0);
}

bool GrantVerifier::importKey(const uint8_t *pub, size_t n, BCRYPT_KEY_HANDLE &key, std::string &err) {
    if (n != 65 || pub[0] != 0x04) return err = "a public key is 65 bytes: 04, X, Y (uncompressed P-256)", false;
    if (!alg_ && BCryptOpenAlgorithmProvider(&alg_, BCRYPT_ECDSA_P256_ALGORITHM, nullptr, 0) != 0) {
        alg_ = nullptr;
        return err = "CNG has no ECDSA P-256", false;
    }
    uint8_t blob[sizeof(BCRYPT_ECCKEY_BLOB) + 64];
    auto *h = reinterpret_cast<BCRYPT_ECCKEY_BLOB *>(blob);
    h->dwMagic = BCRYPT_ECDSA_PUBLIC_P256_MAGIC;
    h->cbKey = 32;
    std::memcpy(blob + sizeof *h, pub + 1, 64);
    key = nullptr;
    const NTSTATUS st = BCryptImportKeyPair(alg_, nullptr, BCRYPT_ECCPUBLIC_BLOB, &key, blob, sizeof blob, 0);
    if (st != 0) return err = "not a P-256 public key (CNG refused it)", false;
    return true;
}

bool GrantVerifier::AddKey(const uint8_t *pub, size_t n, std::string &err) {
    std::lock_guard lock(mu_);
    if (keys_.size() >= 4) return err = "at most 4 keys", false;
    BCRYPT_KEY_HANDLE key = nullptr;
    if (!importKey(pub, n, key, err)) return false;
    keys_.push_back(key);
    return true;
}

namespace {
bool PubOfHex(const std::string &hex, uint8_t (&pub)[65], std::string &err) {
    if (hex.size() != 130) return err = "a public key is 130 hex digits (65 bytes)", false;
    for (size_t i = 0; i < 65; i++) {
        auto nib = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; };
        const int a = nib(hex[2 * i]), b = nib(hex[2 * i + 1]);
        if (a < 0 || b < 0) return err = "a public key is hex", false;
        pub[i] = (uint8_t)(a << 4 | b);
    }
    return true;
}
} // namespace

bool GrantVerifier::AddKeyHex(const std::string &hex, std::string &err) {
    uint8_t pub[65];
    return PubOfHex(hex, pub, err) && AddKey(pub, sizeof pub, err);
}

bool GrantVerifier::SetKeysHex(const std::vector<std::string> &hex, std::string &err) {
    if (hex.size() > 4) return err = "at most 4 keys", false;
    std::vector<BCRYPT_KEY_HANDLE> fresh;
    std::lock_guard lock(mu_);
    for (const auto &h : hex) {
        uint8_t pub[65];
        BCRYPT_KEY_HANDLE key = nullptr;
        if (!PubOfHex(h, pub, err) || !importKey(pub, sizeof pub, key, err)) {
            for (auto k : fresh) BCryptDestroyKey(k);
            return false;
        }
        fresh.push_back(key);
    }
    for (auto k : keys_) BCryptDestroyKey(k);
    keys_ = std::move(fresh);
    return true;
}

bool GrantVerifier::HasKeys() const {
    std::lock_guard lock(mu_);
    return !keys_.empty();
}

bool GrantVerifier::Verify(const uint8_t *buf, size_t n, uint64_t kind, uint64_t deviceId, uint64_t nowS, qr_token &out,
                           std::string &why, bool checkTime) const {
    if (n == 0) return why = "no session token: this PC takes sessions started from the platform", false;
    const int rc = qr_token_parse(buf, n, &out);
    if (rc == QR_E_UNKNOWN) return why = "the token is from a newer platform than this host understands", false;
    if (rc != QR_OK) return why = "not a session token", false;
    std::lock_guard lock(mu_);
    if (keys_.empty()) return why = "this host has no platform key", false;
    uint8_t hash[32];
    if (BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, const_cast<PUCHAR>(out.payload), (ULONG)out.payload_len, hash, sizeof hash) != 0)
        return why = "cannot hash the token", false;
    bool signedOk = false;
    for (auto key : keys_)
        if (BCryptVerifySignature(key, nullptr, hash, sizeof hash, const_cast<PUCHAR>(out.sig), QR_TOKEN_SIG_LEN, 0) == 0) {
            signedOk = true;
            break;
        }
    if (!signedOk) return why = "the token's signature is not the platform's", false;
    if (const char *bad = qr_token_check(&out, kind, deviceId, checkTime ? nowS : out.not_before)) return why = bad, false;
    return true;
}

bool Sha256(const uint8_t *p, size_t n, uint8_t out[32]) {
    return BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, const_cast<PUCHAR>(p), (ULONG)n, out, 32) == 0;
}

bool GrantVerifier::UseOnce(const qr_token &t, uint64_t nowS, std::string &why) {
    std::array<uint8_t, 16> id;
    std::memcpy(id.data(), t.session, id.size());
    std::lock_guard lock(mu_);
    for (auto it = used_.begin(); it != used_.end();) it = it->second < nowS ? used_.erase(it) : std::next(it);
    if (!used_.emplace(id, t.expires + QR_TOKEN_SKEW_S).second) return why = "this session was started already", false;
    return true;
}

uint64_t UnixNow() { return (uint64_t)std::time(nullptr); }

} // namespace qr
