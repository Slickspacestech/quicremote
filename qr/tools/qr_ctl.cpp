// Talks the local control protocol (qr_ctl.h) to the QuicRemote service or a test host.
// SPDX-License-Identifier: AGPL-3.0-or-later
//
//   qr_ctl [--pipe NAME] op=status
//   qr_ctl op=session_start host_token=@token.hex relay=relay.example:51822 relay_token=HEX
//   qr_ctl op=session_end session=HEX
//   qr_ctl op=sessions                   (what is open, what ended lately and why)
//   qr_ctl op=configure grant_keys=HEX device_id=228 brand_name=@name.txt brand_color=#336699
//          brand_logo=C:\ProgramData\Agent\branding\logo.png
//                                        (the platform's settings, qr_platform.h; name in UTF-8)
//
// KEY=@FILE reads the value from a file (whitespace trimmed). Prints the reply's lines; exits 0
// when the reply says ok=1. The agent speaks the same protocol on \\.\pipe\QuicRemoteHost.
#include <windows.h>

#include <cstdio>
#include <cstring>
#include <string>

#include "qr_ctl.h"

using namespace qr;

namespace {

bool readFile(const std::string &path, std::string &out) {
    FILE *f = nullptr;
    if (fopen_s(&f, path.c_str(), "rb") || !f) return false;
    char buf[8192];
    size_t n;
    out.clear();
    while ((n = fread(buf, 1, sizeof buf, f)) > 0 && out.size() < kCtlMaxBytes) out.append(buf, n);
    fclose(f);
    while (!out.empty() && isspace((unsigned char)out.back())) out.pop_back();
    while (!out.empty() && isspace((unsigned char)out.front())) out.erase(0, 1);
    return true;
}

} // namespace

int main(int argc, char **argv) {
    std::wstring pipe = kCtlPipeName;
    CtlMsg req;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--pipe") && i + 1 < argc) {
            const std::string p = argv[++i];
            pipe.assign(p.begin(), p.end());
            continue;
        }
        const std::string kv = argv[i];
        const size_t eq = kv.find('=');
        if (eq == std::string::npos) {
            std::fprintf(stderr, "usage: qr_ctl [--pipe NAME] op=... key=value|key=@file ...\n");
            return 2;
        }
        std::string v = kv.substr(eq + 1);
        if (!v.empty() && v[0] == '@' && !readFile(v.substr(1), v)) {
            std::fprintf(stderr, "cannot read %s\n", v.c_str() + 1);
            return 2;
        }
        req[kv.substr(0, eq)] = v;
    }
    if (!req.count("op")) {
        std::fprintf(stderr, "op= is required\n");
        return 2;
    }
    HANDLE h = INVALID_HANDLE_VALUE;
    for (int i = 0; i < 50; i++) {
        h = CreateFileW(pipe.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h != INVALID_HANDLE_VALUE || GetLastError() != ERROR_PIPE_BUSY) break;
        WaitNamedPipeW(pipe.c_str(), 200);
    }
    if (h == INVALID_HANDLE_VALUE) {
        std::fprintf(stderr, "cannot open the control pipe (%lu)\n", GetLastError());
        return 3;
    }
    CtlMsg reply;
    std::string buf;
    if (!CtlWriteMsg(h, req) || !CtlReadMsg(h, buf, reply)) {
        std::fprintf(stderr, "no reply (%lu)\n", GetLastError());
        CloseHandle(h);
        return 3;
    }
    CloseHandle(h);
    for (const auto &[k, v] : reply) std::printf("%s=%s\n", k.c_str(), v.c_str());
    return reply["ok"] == "1" ? 0 : 1;
}
