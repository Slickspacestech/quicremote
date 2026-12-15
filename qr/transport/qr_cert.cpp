// Host certificate for the QUIC handshake. SPDX-License-Identifier: AGPL-3.0-or-later
#include "qr_cert.h"

#include <windows.h>
#include <bcrypt.h>
#include <ncrypt.h>
#include <wincrypt.h>

namespace qr {

bool Sha256(const void *data, size_t len, uint8_t out[32]) {
    return BCRYPT_SUCCESS(BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, (PUCHAR)data, (ULONG)len, out, 32));
}

bool RandomBytes(void *out, size_t len) {
    return BCRYPT_SUCCESS(BCryptGenRandom(nullptr, (PUCHAR)out, (ULONG)len, BCRYPT_USE_SYSTEM_PREFERRED_RNG));
}

std::string Hex(const uint8_t *p, size_t n) {
    static const char digits[] = "0123456789abcdef";
    std::string s(n * 2, '0');
    for (size_t i = 0; i < n; i++) {
        s[2 * i] = digits[p[i] >> 4];
        s[2 * i + 1] = digits[p[i] & 15];
    }
    return s;
}

bool ParseHex(const std::string &hex, std::vector<uint8_t> &out) {
    auto nib = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    if (hex.size() % 2) return false;
    out.clear();
    for (size_t i = 0; i < hex.size(); i += 2) {
        int hi = nib(hex[i]), lo = nib(hex[i + 1]);
        if (hi < 0 || lo < 0) return false;
        out.push_back((uint8_t)(hi << 4 | lo));
    }
    return true;
}

namespace {
std::string winerr(const char *what, long code) {
    char buf[96];
    wsprintfA(buf, "%s failed (0x%08lx)", what, (unsigned long)code);
    return buf;
}

SYSTEMTIME shifted(long long seconds) {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER u;
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    u.QuadPart += (ULONGLONG)(seconds * 10000000LL);
    ft.dwLowDateTime = u.LowPart;
    ft.dwHighDateTime = u.HighPart;
    SYSTEMTIME st;
    FileTimeToSystemTime(&ft, &st);
    return st;
}

// ---- minimal DER writer, just enough for the PKCS#12 below ----
using Bytes = std::vector<uint8_t>;

Bytes tlv(uint8_t tag, const Bytes &content) {
    Bytes out{tag};
    size_t n = content.size();
    if (n < 0x80) {
        out.push_back((uint8_t)n);
    } else {
        uint8_t len[sizeof(size_t)];
        int k = 0;
        for (size_t v = n; v; v >>= 8) len[k++] = (uint8_t)v;
        out.push_back((uint8_t)(0x80 | k));
        while (k) out.push_back(len[--k]);
    }
    out.insert(out.end(), content.begin(), content.end());
    return out;
}

Bytes cat(std::initializer_list<Bytes> parts) {
    Bytes out;
    for (const Bytes &p : parts) out.insert(out.end(), p.begin(), p.end());
    return out;
}

Bytes seq(std::initializer_list<Bytes> parts) { return tlv(0x30, cat(parts)); }
Bytes explicit0(const Bytes &inner) { return tlv(0xA0, inner); }
Bytes octets(const Bytes &content) { return tlv(0x04, content); }

const Bytes kOidData{0x06, 0x09, 0x2A, 0x86, 0x48, 0x86, 0xF7, 0x0D, 0x01, 0x07, 0x01};                // 1.2.840.113549.1.7.1
const Bytes kOidKeyBag{0x06, 0x0B, 0x2A, 0x86, 0x48, 0x86, 0xF7, 0x0D, 0x01, 0x0C, 0x0A, 0x01, 0x01};  // 1.2.840.113549.1.12.10.1.1
const Bytes kOidCertBag{0x06, 0x0B, 0x2A, 0x86, 0x48, 0x86, 0xF7, 0x0D, 0x01, 0x0C, 0x0A, 0x01, 0x03}; // 1.2.840.113549.1.12.10.1.3
const Bytes kOidX509Cert{0x06, 0x0A, 0x2A, 0x86, 0x48, 0x86, 0xF7, 0x0D, 0x01, 0x09, 0x16, 0x01};     // 1.2.840.113549.1.9.22.1

// PFX { v3, ContentInfo(data: AuthenticatedSafe [ ContentInfo(data: SafeContents [keyBag, certBag]) ]) }
// with no encryption and no MAC (RFC 7292). OpenSSL's PKCS12_parse accepts that when it is given
// no password, and pairs the key with the certificate by X509_check_private_key.
Bytes buildPkcs12(const Bytes &pkcs8, const Bytes &certDer) {
    Bytes keyBag = seq({kOidKeyBag, explicit0(pkcs8)});
    Bytes certBag = seq({kOidCertBag, explicit0(seq({kOidX509Cert, explicit0(octets(certDer))}))});
    Bytes safeContents = seq({keyBag, certBag});
    Bytes authSafe = seq({seq({kOidData, explicit0(octets(safeContents))})});
    Bytes version{0x02, 0x01, 0x03};
    return seq({version, seq({kOidData, explicit0(octets(authSafe))})});
}

void wipe(Bytes &b) {
    if (!b.empty()) SecureZeroMemory(b.data(), b.size());
    b.clear();
}
} // namespace

bool MakeHostCert(HostCert &out, unsigned validDays, std::string &err) {
    if (validDays == 0 || validDays > 13) {
        err = "validDays must be 1..13";
        return false;
    }
    bool ok = false;
    NCRYPT_PROV_HANDLE prov = 0;
    NCRYPT_KEY_HANDLE key = 0;
    PCCERT_CONTEXT cert = nullptr;
    BYTE nameBuf[256];
    DWORD nameLen = sizeof nameBuf;
    CERT_NAME_BLOB subject{};
    CRYPT_ALGORITHM_IDENTIFIER alg{};
    SYSTEMTIME start, end;
    Bytes pkcs8;
    DWORD pkcs8Len = 0;

    SECURITY_STATUS ss = NCryptOpenStorageProvider(&prov, MS_KEY_STORAGE_PROVIDER, 0);
    if (ss != ERROR_SUCCESS) { err = winerr("NCryptOpenStorageProvider", ss); goto done; }
    // No key name: the key lives only in this process and is never written to disk.
    ss = NCryptCreatePersistedKey(prov, &key, NCRYPT_ECDSA_P256_ALGORITHM, nullptr, 0, 0);
    if (ss != ERROR_SUCCESS) { err = winerr("NCryptCreatePersistedKey", ss); goto done; }
    {
        DWORD policy = NCRYPT_ALLOW_EXPORT_FLAG | NCRYPT_ALLOW_PLAINTEXT_EXPORT_FLAG;
        ss = NCryptSetProperty(key, NCRYPT_EXPORT_POLICY_PROPERTY, (PBYTE)&policy, sizeof policy, 0);
        if (ss != ERROR_SUCCESS) { err = winerr("NCryptSetProperty(export policy)", ss); goto done; }
    }
    ss = NCryptFinalizeKey(key, 0);
    if (ss != ERROR_SUCCESS) { err = winerr("NCryptFinalizeKey", ss); goto done; }

    if (!CertStrToNameW(X509_ASN_ENCODING, L"CN=QuicRemote host", CERT_X500_NAME_STR, nullptr, nameBuf, &nameLen, nullptr)) {
        err = winerr("CertStrToName", (long)GetLastError());
        goto done;
    }
    subject.pbData = nameBuf;
    subject.cbData = nameLen;
    alg.pszObjId = (LPSTR)szOID_ECDSA_SHA256;
    start = shifted(-3600); // tolerate a viewer clock that is a little behind
    end = shifted((long long)validDays * 86400);
    // NO_KEY_INFO: an unnamed key has no provider info to record.
    cert = CertCreateSelfSignCertificate(key, &subject, CERT_CREATE_SELFSIGN_NO_KEY_INFO, nullptr, &alg, &start, &end, nullptr);
    if (!cert) { err = winerr("CertCreateSelfSignCertificate", (long)GetLastError()); goto done; }

    // PFXExportCertStoreEx silently leaves an unnamed key out, so the PKCS#12 is built here.
    ss = NCryptExportKey(key, 0, NCRYPT_PKCS8_PRIVATE_KEY_BLOB, nullptr, nullptr, 0, &pkcs8Len, 0);
    if (ss != ERROR_SUCCESS) { err = winerr("NCryptExportKey(size)", ss); goto done; }
    pkcs8.resize(pkcs8Len);
    ss = NCryptExportKey(key, 0, NCRYPT_PKCS8_PRIVATE_KEY_BLOB, nullptr, pkcs8.data(), pkcs8Len, &pkcs8Len, 0);
    if (ss != ERROR_SUCCESS) { err = winerr("NCryptExportKey", ss); goto done; }
    pkcs8.resize(pkcs8Len);
    out.pfx = buildPkcs12(pkcs8, Bytes(cert->pbCertEncoded, cert->pbCertEncoded + cert->cbCertEncoded));
    if (!Sha256(cert->pbCertEncoded, cert->cbCertEncoded, out.sha256.data())) { err = "SHA-256 failed"; goto done; }
    ok = true;

done:
    wipe(pkcs8);
    if (cert) CertFreeCertificateContext(cert);
    if (key) NCryptFreeObject(key);
    if (prov) NCryptFreeObject(prov);
    if (!ok) wipe(out.pfx);
    return ok;
}

} // namespace qr
