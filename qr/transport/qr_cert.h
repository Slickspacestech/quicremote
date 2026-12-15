// Host certificate for the QUIC handshake. SPDX-License-Identifier: AGPL-3.0-or-later
//
// The host presents a self-signed certificate; viewers trust it only because the
// MSP platform hands them its SHA-256 fingerprint (pinning), never through a CA.
// The certificate is short-lived (<= 13 days, so a browser can pin it for
// WebTransport later) and is rotated by the host.
#pragma once
#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace qr {

struct HostCert {
    // PKCS#12 holding the private key, unencrypted and without a MAC: it only ever goes
    // from this process's memory into msquic (OpenSSL) in the same process.
    std::vector<uint8_t> pfx;
    std::array<uint8_t, 32> sha256{}; // of the DER certificate
};

// Makes a fresh ECDSA P-256 key + self-signed certificate valid for validDays.
bool MakeHostCert(HostCert &out, unsigned validDays, std::string &err);

bool Sha256(const void *data, size_t len, uint8_t out[32]);
bool RandomBytes(void *out, size_t len);
std::string Hex(const uint8_t *p, size_t n);
bool ParseHex(const std::string &hex, std::vector<uint8_t> &out);

} // namespace qr
