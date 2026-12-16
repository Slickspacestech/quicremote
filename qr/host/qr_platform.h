// The platform's settings for this PC. SPDX-License-Identifier: AGPL-3.0-or-later
//
// The platform's agent sets them with the service's configure (qr_ctl.h) before each session:
// the keys whose tokens the PC accepts, the platform's id for the PC, and the brand of the PC's
// MSP. The service keeps them in ProgramData\QuicRemote\platform.txt, in the control protocol's
// own key=value format; the host reads that file when it starts (--platform-file) and takes a
// configure from the service while it runs.
//
//   grant_keys    the public keys, hex, comma-separated (at most 4); empty = none (unmanaged)
//   device_id     the platform's id for this PC (decimal); needed with keys
//   brand_name    the PC's MSP as its users know it (UTF-8)
//   brand_color   #RRGGBB
//   brand_logo    a PNG, JPEG, BMP or GIF, at most 1 MB. To the service: any file it can read,
//                 which it copies into its own folder; in the file and to the host: that copy.
//
// A field that is missing changes nothing; brand_* go together (one missing = that part of the
// brand is none), so the agent always sends the whole brand.
#pragma once
#include "qr_brand.h"
#include "qr_ctl.h"

#include <cstdint>
#include <string>
#include <vector>

namespace qr {

constexpr size_t kMaxGrantKeys = 4;

struct PlatformConfig {
    bool hasKeys = false; // grant_keys was given
    std::vector<std::string> keys;
    bool hasDevice = false;
    uint64_t deviceId = 0;
    bool hasBrand = false; // any brand_* was given
    Brand brand;           // name cleaned for the PC's windows; logoPath as given
};

// Checks the fields' shapes (not the keys themselves: GrantVerifier::SetKeysHex does).
bool ParsePlatformConfig(const CtlMsg &m, PlatformConfig &out, std::string &err);

// True when m names any brand_* field.
bool HasBrandFields(const CtlMsg &m);

// The platform file. A file that isn't there reads as no settings.
bool ReadPlatformFile(const std::wstring &path, CtlMsg &out, std::string &err);
// Written to a temporary file and moved over the old one, so a reader sees one or the other.
bool WritePlatformFile(const std::wstring &path, const CtlMsg &m, std::string &err);

// The start of a PNG, JPEG, BMP or GIF.
bool LooksLikePicture(const uint8_t *p, size_t n);

// Copies a logo into the service's folder (at most kBrandMaxLogoBytes, a picture by its first
// bytes), so the host only ever decodes a file that SYSTEM and Administrators alone can change.
// The copy is named for its content (dir\logo-<16 hex>): a new logo is a new path, so a window
// can tell it changed, and a copy the host is reading is never overwritten.
bool CopyLogo(const std::wstring &from, const std::wstring &dir, std::wstring &copy, std::string &err);
// Removes dir's other logo-* copies (best effort).
void RemoveOtherLogos(const std::wstring &dir, const std::wstring &keep);

std::wstring WideOfUtf8(const std::string &s);
std::string Utf8Of(const std::wstring &w);

} // namespace qr
