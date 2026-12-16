// Checks platform-signed session tokens (qr_token.h) with CNG. SPDX-License-Identifier: AGPL-3.0-or-later
//
// The host is configured with the platform's public key(s) (two at once while a key is
// rotated) and its own device id. A token is accepted only if it parses, one of the keys signed
// it, and its kind, device and time hold. A host token additionally starts at most one session
// (UseOnce remembers its session id until it expires).
#pragma once
#include <windows.h>

#include <bcrypt.h>

#include <array>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "qr_token.h"

namespace qr {

class GrantVerifier {
public:
    GrantVerifier() = default;
    ~GrantVerifier();
    GrantVerifier(const GrantVerifier &) = delete;
    GrantVerifier &operator=(const GrantVerifier &) = delete;

    // An uncompressed P-256 public key: 65 bytes, 04 || X || Y (Erlang's :crypto gives this), or
    // its hex. At most 4.
    bool AddKey(const uint8_t *pub, size_t n, std::string &err);
    bool AddKeyHex(const std::string &hex, std::string &err);
    // Replaces every key at once (the platform's configure): all of them or, on any error, none.
    // Safe while other threads verify; the used session ids stay remembered.
    bool SetKeysHex(const std::vector<std::string> &hex, std::string &err);
    bool HasKeys() const;

    // Parses buf and checks the signature and claims (nowS = Unix seconds). On success out's
    // pointers point into buf. Else false and why (for the log and the ERROR sent back).
    // checkTime=false leaves out only not-before and expiry: for the host letting the very token
    // it let in before back in after a lost connection (the caller compares its hash first).
    bool Verify(const uint8_t *buf, size_t n, uint64_t kind, uint64_t deviceId, uint64_t nowS, qr_token &out,
                std::string &why, bool checkTime = true) const;

    // For host tokens: true the first time a session id is seen, false (and why) after that.
    bool UseOnce(const qr_token &t, uint64_t nowS, std::string &why);

private:
    bool importKey(const uint8_t *pub, size_t n, BCRYPT_KEY_HANDLE &key, std::string &err); // under mu_
    BCRYPT_ALG_HANDLE alg_ = nullptr;
    std::vector<BCRYPT_KEY_HANDLE> keys_; // under mu_
    mutable std::mutex mu_;
    std::map<std::array<uint8_t, 16>, uint64_t> used_; // session id -> when it can be forgotten
};

// Unix seconds now.
uint64_t UnixNow();

// SHA-256 with CNG; false only if CNG fails.
bool Sha256(const uint8_t *p, size_t n, uint8_t out[32]);

} // namespace qr
