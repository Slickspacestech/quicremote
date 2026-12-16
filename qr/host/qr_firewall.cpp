// The Windows Firewall rules that let the relay and a direct viewer reach the host (see qr_firewall.h).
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
#include <functional>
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

namespace {

// Makes or puts right the rule called name: UDP in to program from remote ("a,b"), to localPorts
// when not empty. read gets the addresses the rule had before (empty when it was new).
bool PutRule(const wchar_t *name, const wchar_t *description, const std::wstring &program, const std::string &remote,
             const std::string &localPorts, std::string &err, std::string &note,
             const std::function<std::string(const std::string &)> &addresses) {
    note.clear();
    Com com;
    if (!com.ok) return err = "COM", false;
    ComPtr<INetFwPolicy2> policy = Policy(err);
    if (!policy) return false;
    ComPtr<INetFwRules> rules;
    HRESULT hr = policy->get_Rules(&rules);
    if (FAILED(hr) || !rules) return err = Hr("the firewall rules", hr), false;

    Bstr bname(name);
    ComPtr<INetFwRule> rule;
    std::string existing;
    const bool found = SUCCEEDED(rules->Item(bname.p, &rule)) && rule;
    if (found) {
        Bstr have;
        if (SUCCEEDED(rule->get_RemoteAddresses(have.put()))) existing = Narrow(have.p);
    } else {
        hr = CoCreateInstance(__uuidof(NetFwRule), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&rule));
        if (FAILED(hr)) return err = Hr("a new firewall rule", hr), false;
    }
    const std::string list = addresses ? addresses(existing) : remote;
    Bstr app(program), bremote(Wide(list)), group(L"QuicRemote"), bdescription(description);
    // Every field, every time: an older rule (another path, switched off) is put right.
    if (!found) {
        rule->put_Name(bname.p);
        rule->put_Grouping(group.p);
    }
    rule->put_Description(bdescription.p);
    rule->put_ApplicationName(app.p);
    rule->put_Protocol(NET_FW_IP_PROTOCOL_UDP);
    rule->put_Direction(NET_FW_RULE_DIR_IN);
    rule->put_Action(NET_FW_ACTION_ALLOW);
    rule->put_Profiles(kAllProfiles);
    rule->put_InterfaceTypes(Bstr(L"All").p);
    hr = rule->put_LocalPorts(Bstr(localPorts.empty() ? std::wstring(L"*") : Wide(localPorts)).p);
    if (FAILED(hr)) return err = Hr("setting the rule's ports", hr), false;
    hr = rule->put_RemoteAddresses(bremote.p);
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
            note = "Group Policy keeps this PC's own firewall rules out: packets from " + list +
                   " get in only if a policy rule lets UDP in to the QuicRemote host";
        else if (state == NET_FW_MODIFY_STATE_INBOUND_BLOCKED)
            note = "the firewall blocks all inbound connections on the current network: packets from " + list + " won't get in";
    }
    return true;
}

void RemoveRule(const wchar_t *name) {
    Com com;
    if (!com.ok) return;
    std::string err;
    ComPtr<INetFwPolicy2> policy = Policy(err);
    ComPtr<INetFwRules> rules;
    if (!policy || FAILED(policy->get_Rules(&rules)) || !rules) return;
    Bstr bname(name);
    for (int i = 0; i < 8; i++) { // one, unless someone made copies by hand
        ComPtr<INetFwRule> rule;
        if (FAILED(rules->Item(bname.p, &rule)) || !rule) break;
        rule.Reset();
        if (FAILED(rules->Remove(bname.p))) break;
    }
}

} // namespace

bool AllowRelayIn(const std::wstring &program, const std::string &addr, std::string &err, std::string &note) {
    return PutRule(kRelayRuleName, L"Lets the remote desktop relay reach this PC's QuicRemote host. Kept by the QuicRemote service.", program,
                   {}, {}, err, note, [&](const std::string &existing) { return MergeRemoteAddresses(existing, addr); });
}

bool SetDirectRule(const std::wstring &program, const std::vector<std::string> &addrs, const std::vector<uint16_t> &ports,
                   std::string &err, std::string &note) {
    note.clear();
    if (addrs.empty() || ports.empty()) {
        RemoveDirectRule();
        return true;
    }
    std::string remote, local;
    for (const auto &a : addrs) remote += (remote.empty() ? "" : ",") + a;
    for (uint16_t p : ports) local += (local.empty() ? "" : ",") + std::to_string(p);
    return PutRule(kDirectRuleName,
                   L"Lets a technician's viewer reach this PC's QuicRemote host directly, for the session it is in. Kept by the "
                   L"QuicRemote host while the session lasts.",
                   program, remote, local, err, note, nullptr);
}

void RemoveDirectRule() { RemoveRule(kDirectRuleName); }

void RemoveRelayRule() { RemoveRule(kRelayRuleName); }

} // namespace qr
