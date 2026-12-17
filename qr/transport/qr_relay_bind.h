// Register a local UDP port with the relay (see qr_relay.h for the wire format).
// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once
#include <cstdint>
#include <string>

#include <winsock2.h>
#include <ws2tcpip.h>

namespace qr {

struct Endpoint {
    sockaddr_storage addr{};
    int len = 0;
    std::string text; // "ip:port" as given
};

// Starts Winsock for this process (once; the functions here call it themselves).
void EnsureWinsock();

// Resolves "host:port" or "[v6]:port".
bool ResolveEndpoint(const std::string &hostport, Endpoint &out, std::string &err);

struct RelayBindResult {
    uint16_t local_port = 0; // the port msquic must now bind
    bool peer_bound = false;
    uint8_t session_id[16]{};
    uint8_t role = 0;
    int reject_code = 0; // set when the relay refused
};

// Sends BIND (token is QR_RELAY_TOKEN_LEN bytes) from a UDP socket on localPort
// (0 = pick one), waits for BOUND, then closes the socket so the QUIC stack can
// take the port over. Retries `attempts` times, `timeoutMs` apart.
bool RelayBind(const Endpoint &relay, const uint8_t *token, size_t tokenLen, uint16_t localPort,
               RelayBindResult &out, std::string &err, int attempts = 5, int timeoutMs = 400);

// The exchange alone, on a UDP socket the caller has bound and keeps (the relay proxy).
bool RelayBindOn(SOCKET s, const Endpoint &relay, const uint8_t *token, size_t tokenLen, RelayBindResult &out,
                 std::string &err, int attempts = 5, int timeoutMs = 400);

// Is a the same address and port as b?
bool SameEndpoint(const sockaddr_storage &a, const sockaddr_storage &b);

} // namespace qr
