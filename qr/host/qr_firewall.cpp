// The Windows Firewall rule that lets the relay reach the host (see qr_firewall.h).
// SPDX-License-Identifier: AGPL-3.0-or-later
#include "qr_firewall.h"

#include "qr_relay_bind.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <netfw.h>
#include <oleauto.h>
#include <wrl/client.h>

#include <cstdio>
#include <cstring>
#include <vector>

namespace qr {
namespace {

using Microsoft::WRL::ComPtr;

constexpr long kAllProfiles = NET_FW_PROFILE2_DOMAIN | NET_FW_PROFILE2_PRIVATE | NET_FW_PROFILE2_PUBLIC;

std::string Trim(const std::string &s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t')) a++;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t')) b--;
    return s.substr(a, b - a);
}

// One entry of a rule's address list, as written: a single address loses its full mask.
std::string Plain(const std::string &entry) {
    std::string e = Trim(entry);
    for (const char *suffix : {"/255.255.255.255", "/32", "/128"}) {
        const size_t n = strlen(suffix);
        if (e.size() > n && _stricmp(e.c_str() + e.size() - n, suffix) == 0) return e.substr(0, e.size() - n);
    }
    return e;
}

struct Com {
    bool uninit = false, ok = false;
    Com() {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        uninit = hr == S_OK || hr == S_FALSE;
        ok = uninit || hr == RPC_E_CHANGED_MODE;
    }
    ~Com() {
        if (uninit) CoUninitialize();
    }
    Com(const Com &) = delete;
    Com &operator=(const Com &) = delete;
};

struct Bstr {
    BSTR p = nullptr;
    Bstr() = default;
    explicit Bstr(const std::wstring &s) : p(SysAllocStringLen(s.data(), (UINT)s.size())) {}
    ~Bstr() {
        if (p) SysFreeString(p);
    }
    Bstr(const Bstr &) = delete;
    Bstr &operator=(const Bstr &) = delete;
    BSTR *put() {
        if (p) SysFreeString(p);
        p = nullptr;
        return &p;
    }
};

std::wstring Wide(const std::string &s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

std::string Narrow(const wchar_t *w) {
    if (!w || !*w) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? n - 1 : 0, '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    return s;
}

std::string Hr(const char *what, HRESULT hr) {
    char buf[96];
    snprintf(buf, sizeof buf, "%s failed (0x%08lx)", what, (unsigned long)hr);
    return buf;
}

ComPtr<INetFwPolicy2> Policy(std::string &err) {
    ComPtr<INetFwPolicy2> policy;
    const HRESULT hr = CoCreateInstance(__uuidof(NetFwPolicy2), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&policy));
    if (FAILED(hr)) err = Hr("the firewall policy", hr);
    return policy;
}

} // namespace

std::string MergeRemoteAddresses(const std::string &existing, const std::string &addr, size_t max) {
    std::vector<std::string> out{addr};
    size_t start = 0;
    while (start <= existing.size()) {
        size_t comma = existing.find(',', start);
        if (comma == std::string::npos) comma = existing.size();
        const std::string e = Plain(existing.substr(start, comma - start));
        start = comma + 1;
        if (e.empty() || e == "*" || _stricmp(e.c_str(), addr.c_str()) == 0) continue;
        if (out.size() < max) out.push_back(e);
    }
    std::string list;
    for (const auto &e : out) list += (list.empty() ? "" : ",") + e;
    return list;
}

bool RelayAddress(const std::string &relay, std::string &addr, std::string &err) {
    Endpoint ep;
    if (!ResolveEndpoint(relay, ep, err)) return false;
    char buf[INET6_ADDRSTRLEN] = {};
    const void *a = ep.addr.ss_family == AF_INET6 ? (const void *)&((const sockaddr_in6 &)ep.addr).sin6_addr
                                                   : (const void *)&((const sockaddr_in &)ep.addr).sin_addr;
    if (!inet_ntop(ep.addr.ss_family, a, buf, sizeof buf)) return err = "cannot write the relay's address", false;
    addr = buf;
    return true;
}

bool AllowRelayIn(const std::wstring &program, const std::string &addr, std::string &err, std::string &note) {
    note.clear();
    Com com;
    if (!com.ok) return err = "COM", false;
    ComPtr<INetFwPolicy2> policy = Policy(err);
    if (!policy) return false;
    ComPtr<INetFwRules> rules;
    HRESULT hr = policy->get_Rules(&rules);
    if (FAILED(hr) || !rules) return err = Hr("the firewall rules", hr), false;

    Bstr name(kRelayRuleName);
    ComPtr<INetFwRule> rule;
    std::string existing;
    const bool found = SUCCEEDED(rules->Item(name.p, &rule)) && rule;
    if (found) {
        Bstr have;
        if (SUCCEEDED(rule->get_RemoteAddresses(have.put()))) existing = Narrow(have.p);
    } else {
        hr = CoCreateInstance(__uuidof(NetFwRule), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&rule));
        if (FAILED(hr)) return err = Hr("a new firewall rule", hr), false;
    }
    const std::string list = MergeRemoteAddresses(existing, addr);
    Bstr app(program), remote(Wide(list)), group(L"QuicRemote"),
        description(L"Lets the remote desktop relay reach this PC's QuicRemote host. Kept by the QuicRemote service.");
    // Every field, every time: an older rule (another path, switched off) is put right.
    if (!found) {
        rule->put_Name(name.p);
        rule->put_Grouping(group.p);
    }
    rule->put_Description(description.p);
    rule->put_ApplicationName(app.p);
    rule->put_Protocol(NET_FW_IP_PROTOCOL_UDP);
    rule->put_Direction(NET_FW_RULE_DIR_IN);
    rule->put_Action(NET_FW_ACTION_ALLOW);
    rule->put_Profiles(kAllProfiles);
    rule->put_InterfaceTypes(Bstr(L"All").p);
    hr = rule->put_RemoteAddresses(remote.p);
    if (FAILED(hr)) return err = Hr("setting the rule's addresses", hr), false;
    rule->put_Enabled(VARIANT_TRUE);
    if (!found) {
        hr = rules->Add(rule.Get());
        if (FAILED(hr)) return err = Hr("adding the firewall rule", hr), false;
    }

    // Windows may still not use it.
    NET_FW_MODIFY_STATE state = NET_FW_MODIFY_STATE_OK;
    if (SUCCEEDED(policy->get_LocalPolicyModifyState(&state))) {
        if (state == NET_FW_MODIFY_STATE_GP_OVERRIDE)
            note = "Group Policy keeps this PC's own firewall rules out: the relay's packets get in only if a policy rule lets UDP from " +
                   addr + " in to the QuicRemote host";
        else if (state == NET_FW_MODIFY_STATE_INBOUND_BLOCKED)
            note = "the firewall blocks all inbound connections on the current network: the relay's packets won't get in";
    }
    return true;
}

void RemoveRelayRule() {
    Com com;
    if (!com.ok) return;
    std::string err;
    ComPtr<INetFwPolicy2> policy = Policy(err);
    ComPtr<INetFwRules> rules;
    if (!policy || FAILED(policy->get_Rules(&rules)) || !rules) return;
    Bstr name(kRelayRuleName);
    for (int i = 0; i < 8; i++) { // one, unless someone made copies by hand
        ComPtr<INetFwRule> rule;
        if (FAILED(rules->Item(name.p, &rule)) || !rule) break;
        rule.Reset();
        if (FAILED(rules->Remove(name.p))) break;
    }
}

} // namespace qr
