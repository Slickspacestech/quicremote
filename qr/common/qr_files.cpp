// File transfer: see qr_files.h.
// SPDX-License-Identifier: AGPL-3.0-or-later
#include "qr_files.h"

#include <shellapi.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cwctype>

namespace qr {
namespace {

std::string Utf8(const std::wstring &w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s((size_t)std::max(n, 0), '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring Wide(const std::string &s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w((size_t)std::max(n, 0), L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

// Paths past MAX_PATH: "\\?\C:\..." and "\\?\UNC\server\share\...". Only for the API calls;
// people are shown the plain path.
std::wstring Long(const std::wstring &p) {
    if (p.size() >= 3 && p[1] == L':' && p[2] == L'\\') return L"\\\\?\\" + p;
    if (p.size() >= 2 && p[0] == L'\\' && p[1] == L'\\' && (p.size() < 3 || p[2] != L'?')) return L"\\\\?\\UNC\\" + p.substr(2);
    return p;
}

bool Exists(const std::wstring &p) { return GetFileAttributesW(Long(p).c_str()) != INVALID_FILE_ATTRIBUTES; }

std::string Mb(uint64_t n) {
    char buf[32];
    if (n >= (1ull << 30)) std::snprintf(buf, sizeof buf, "%.2f GB", n / 1073741824.0);
    else if (n >= (1u << 20)) std::snprintf(buf, sizeof buf, "%.1f MB", n / 1048576.0);
    else if (n >= 1024) std::snprintf(buf, sizeof buf, "%.0f KB", n / 1024.0);
    else std::snprintf(buf, sizeof buf, "%llu bytes", (unsigned long long)n);
    return buf;
}

// A protocol string: at most QR_MAX_STRING bytes, cut on a character boundary.
qr_bytes Bytes(const std::string &s) {
    size_t n = std::min<size_t>(s.size(), QR_MAX_STRING);
    while (n < s.size() && n > 0 && ((uint8_t)s[n] & 0xC0) == 0x80) n--;
    return {(const uint8_t *)s.data(), n};
}

std::wstring Parent(const std::wstring &p) {
    size_t i = p.find_last_of(L'\\');
    return i == std::wstring::npos ? std::wstring() : p.substr(0, i);
}

// The deepest folder holding both: "C:\\a\\b" and "C:\\a\\c" -> "C:\\a".
std::string CommonFolder(const std::string &a, const std::string &b) {
    size_t i = 0, sep = std::string::npos;
    for (; i < a.size() && i < b.size() && a[i] == b[i]; i++)
        if (a[i] == '\\') sep = i;
    if ((i == a.size() || a[i] == '\\') && (i == b.size() || b[i] == '\\')) return a.substr(0, i);
    return sep == std::string::npos ? std::string() : a.substr(0, sep);
}

// A failed copy is INVALID_HANDLE_VALUE, never null: impersonating it fails, so the worker
// refuses every file instead of quietly reading and writing as SYSTEM.
HANDLE DupToken(HANDLE t) {
    HANDLE out = nullptr;
    if (t && !DuplicateHandle(GetCurrentProcess(), t, GetCurrentProcess(), &out, 0, FALSE, DUPLICATE_SAME_ACCESS))
        out = INVALID_HANDLE_VALUE;
    return out;
}

void CloseToken(HANDLE t) {
    if (t && t != INVALID_HANDLE_VALUE) CloseHandle(t);
}

// The calling thread acts as the user for its lifetime (see actAs in qr_files.h).
struct ActAs {
    bool asked, ok;
    explicit ActAs(HANDLE t) : asked(t != nullptr), ok(!t || ImpersonateLoggedOnUser(t)) {}
    ~ActAs() {
        if (asked && ok) RevertToSelf();
    }
};

std::vector<std::wstring> ClipboardFiles() {
    std::vector<std::wstring> out;
    bool open = false;
    for (int i = 0; i < 20 && !(open = OpenClipboard(nullptr) != FALSE); i++) Sleep(10);
    if (!open) return out;
    if (HDROP drop = (HDROP)GetClipboardData(CF_HDROP)) {
        UINT n = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
        for (UINT i = 0; i < n; i++) {
            UINT len = DragQueryFileW(drop, i, nullptr, 0);
            std::wstring p(len, L'\0');
            DragQueryFileW(drop, i, p.data(), len + 1);
            out.push_back(p);
        }
    }
    CloseClipboard();
    return out;
}

} // namespace

// ---------------------------------------------------------------- sender

FileSender::FileSender(Session &s, bool viewerSide, FileNotify notify, bool log, HANDLE actAs)
    : s_(s), viewer_(viewerSide), log_(log), notify_(std::move(notify)), actAs_(DupToken(actAs)), nextId_(viewerSide ? 1 : 2) {
    thread_ = std::thread([this] { run(); });
}

FileSender::~FileSender() {
    {
        std::lock_guard lock(mu_);
        stop_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
    CloseToken(actAs_);
}

void FileSender::say(const std::string &s) {
    if (log_) {
        std::printf("files: %s\n", s.c_str());
        std::fflush(stdout);
    }
    if (notify_) notify_(s);
}

void FileSender::Add(std::vector<std::wstring> paths) {
    if (paths.empty()) return;
    {
        std::lock_guard lock(mu_);
        cancelAll_ = false;
        requests_.push_back(std::move(paths));
    }
    cv_.notify_all();
}

void FileSender::AddClipboardFiles() {
    {
        std::lock_guard lock(mu_);
        cancelAll_ = false;
        requests_.push_back({});
    }
    cv_.notify_all();
}

void FileSender::OnResult(const qr_file_result &r) {
    std::string summary;
    {
        std::lock_guard lock(mu_);
        if (!awaiting_.erase(r.id)) return;
        std::string msg((const char *)r.message.p, r.message.n);
        if (r.status == QR_FILE_SAVED) {
            batchSaved_++;
            size_t slash = msg.find_last_of("\\/");
            std::string dir = slash == std::string::npos ? msg : msg.substr(0, slash);
            savedWhere_ = savedWhere_.empty() ? dir : CommonFolder(savedWhere_, dir); // where they all went
        } else {
            batchFailed_++;
            lastProblem_ = msg.empty() ? "refused" : msg;
            cancelled_.insert(r.id); // stop sending its pieces
        }
        summary = finishBatchIfDone();
    }
    if (!summary.empty()) say(summary);
}

void FileSender::OnCancel(uint64_t id) {
    std::string summary;
    {
        std::lock_guard lock(mu_);
        cancelled_.insert(id);
        if (awaiting_.erase(id)) {
            batchFailed_++;
            lastProblem_ = "cancelled by the other side";
        }
        summary = finishBatchIfDone();
    }
    if (!summary.empty()) say(summary);
}

void FileSender::CancelAll() {
    std::vector<uint64_t> ids;
    std::string summary;
    {
        std::lock_guard lock(mu_);
        cancelAll_ = true;
        requests_.clear();
        ids.assign(awaiting_.begin(), awaiting_.end());
        batchFailed_ += awaiting_.size();
        awaiting_.clear();
        if (!ids.empty()) lastProblem_ = "cancelled";
        summary = finishBatchIfDone();
    }
    for (uint64_t id : ids) {
        qr_msg m{};
        m.type = QR_MSG_FILE_CANCEL;
        m.u.file_cancel.id = id;
        s_.SendControl(m);
    }
    if (!summary.empty()) say(summary);
}

std::string FileSender::Status() {
    std::lock_guard lock(mu_);
    char buf[512];
    if (!current_.empty()) {
        std::snprintf(buf, sizeof buf, "Sending %s: %s of %s (%zu of %zu)", current_.c_str(), Mb(curDone_).c_str(), Mb(curSize_).c_str(),
                      batchSent_ + 1, batchFiles_);
        return buf;
    }
    if (expanding_) return "Getting the files ready...";
    if (!awaiting_.empty()) {
        std::snprintf(buf, sizeof buf, "Sent; the other side is saving %zu file%s", awaiting_.size(), awaiting_.size() == 1 ? "" : "s");
        return buf;
    }
    return {};
}

std::string FileSender::finishBatchIfDone() {
    // Over when every file has its answer: between two files nothing is awaited or being sent,
    // and the first file's answer can land right then.
    if (!awaiting_.empty() || !requests_.empty() || expanding_ || !current_.empty() || batchFiles_ == 0 ||
        batchSaved_ + batchFailed_ < batchFiles_)
        return {};
    std::string s;
    char buf[160];
    if (batchFailed_ == 0) {
        std::snprintf(buf, sizeof buf, "Sent %zu file%s (%s)", batchSaved_, batchSaved_ == 1 ? "" : "s", Mb(batchBytes_).c_str());
        s = buf;
        if (!savedWhere_.empty()) s += ", saved in " + savedWhere_;
    } else {
        std::snprintf(buf, sizeof buf, "%zu of %zu files sent; %zu failed: ", batchSaved_, batchFiles_, batchFailed_);
        s = buf + lastProblem_;
    }
    batchFiles_ = batchSent_ = batchSaved_ = batchFailed_ = 0;
    batchBytes_ = 0;
    savedWhere_.clear();
    lastProblem_.clear();
    return s;
}

void FileSender::expand(const std::vector<std::wstring> &roots, std::vector<Item> &out, std::string &skipped) {
    // Folders are walked without following links (a junction can loop back on itself); a
    // file that is a link or a cloud placeholder is read like any other.
    std::function<void(const std::wstring &, const std::string &)> walk = [&](const std::wstring &dir, const std::string &rel) {
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileExW(Long(dir + L"\\*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
        if (h == INVALID_HANDLE_VALUE) return;
        do {
            std::wstring n = fd.cFileName;
            if (n == L"." || n == L"..") continue;
            if (out.size() >= kMaxFiles) {
                skipped = "only the first 10,000 files are sent";
                break;
            }
            std::string r = rel + "/" + Utf8(n);
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) walk(dir + L"\\" + n, r);
            } else {
                out.push_back({0, dir + L"\\" + n, r, ((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow});
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    };
    for (std::wstring p : roots) {
        while (p.size() > 3 && p.back() == L'\\') p.pop_back();
        DWORD attr = GetFileAttributesW(Long(p).c_str());
        if (attr == INVALID_FILE_ATTRIBUTES) {
            skipped = "could not find " + Utf8(p);
            continue;
        }
        size_t slash = p.find_last_of(L'\\');
        std::string leaf = Utf8(slash == std::wstring::npos ? p : p.substr(slash + 1));
        if (leaf.empty() || leaf.find(':') != std::string::npos) leaf = "drive";
        if (attr & FILE_ATTRIBUTE_DIRECTORY) {
            walk(p, leaf);
        } else if (out.size() < kMaxFiles) {
            WIN32_FILE_ATTRIBUTE_DATA fa{};
            GetFileAttributesExW(Long(p).c_str(), GetFileExInfoStandard, &fa);
            out.push_back({0, p, leaf, ((uint64_t)fa.nFileSizeHigh << 32) | fa.nFileSizeLow});
        }
    }
}

bool FileSender::sendOne(Item &it) {
    auto cancelled = [&] {
        if (cancelAll_ || s_.closed()) return true;
        std::lock_guard lock(mu_);
        return stop_ || cancelled_.count(it.id) > 0;
    };
    bool offered = false;
    // A failure is counted once: here, unless the receiver's refusal or cancel already did.
    auto fail = [&](const std::string &why, bool tellReceiver) {
        if (tellReceiver) {
            qr_msg c{};
            c.type = QR_MSG_FILE_CANCEL;
            c.u.file_cancel.id = it.id;
            s_.SendControl(c);
        }
        std::lock_guard lock(mu_);
        if (awaiting_.erase(it.id) || !offered) {
            batchFailed_++;
            if (!why.empty()) lastProblem_ = why;
        }
        current_.clear();
        return false;
    };
    HANDLE f = CreateFileW(Long(it.path).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    {
        std::lock_guard lock(mu_);
        it.id = nextId_;
        nextId_ += 2;
    }
    if (f == INVALID_HANDLE_VALUE) return fail("could not open " + it.name, false);
    LARGE_INTEGER sz{};
    if (GetFileSizeEx(f, &sz)) it.size = (uint64_t)sz.QuadPart;
    qr_msg m{};
    m.type = QR_MSG_FILE_OFFER;
    m.u.file_offer.id = it.id;
    m.u.file_offer.size = it.size;
    m.u.file_offer.name = Bytes(it.name);
    {
        std::lock_guard lock(mu_);
        awaiting_.insert(it.id);
        current_ = it.name;
        curDone_ = 0;
        curSize_ = it.size;
    }
    offered = true;
    if (!s_.SendControl(m)) {
        CloseHandle(f);
        return fail("the connection closed", false);
    }
    std::vector<uint8_t> buf(kPiece);
    uint64_t off = 0;
    const uint64_t startUs = NowUs();
    const int cutsBefore = pacer_.Cuts();
    size_t lowest = pacer_.Window(), highest = lowest;
    uint64_t statsUs = 0;
    while (off < it.size) {
        size_t piece = kPiece;
        for (;;) {
            if (cancelled()) break;
            const size_t inFlight = s_.PendingBulkBytes();
            if (!Pacing) {
                if (inFlight + kPiece <= kWindow) break;
            } else {
                // msquic's statistics cost a trip to its worker thread: every 2 ms is enough.
                const uint64_t now = NowUs();
                LinkStats ls;
                if (now - statsUs >= 2000 && s_.Stats(ls)) {
                    pacer_.Update(now, ls.rttUs, ls.minRttUs, inFlight);
                    statsUs = now;
                } else {
                    pacer_.Saw(inFlight);
                }
                lowest = std::min(lowest, pacer_.Window());
                highest = std::max(highest, pacer_.Window());
                piece = pacer_.Piece();
                if (pacer_.MaySend(inFlight, piece)) break;
            }
            Sleep(1);
        }
        if (cancelled()) {
            CloseHandle(f);
            bool ours;
            {
                std::lock_guard lock(mu_);
                ours = awaiting_.count(it.id) > 0; // false: the receiver refused or cancelled it
            }
            return fail("cancelled", ours);
        }
        const DWORD want = (DWORD)std::min<uint64_t>(piece, it.size - off);
        DWORD got = 0;
        if (!ReadFile(f, buf.data(), want, &got, nullptr) || got != want) {
            CloseHandle(f);
            return fail(it.name + " changed while it was being sent", true);
        }
        qr_bulk h{QR_BULK_FILE, it.id, 0, off};
        if (!s_.SendBulk(h, buf.data(), got)) {
            CloseHandle(f);
            return fail("the connection closed", true);
        }
        off += got;
        std::lock_guard lock(mu_);
        curDone_ = off;
    }
    CloseHandle(f);
    if (it.size >= kPiece) { // how the pacing went, for the logs
        const double secs = (double)(NowUs() - startUs) / 1e6;
        std::fprintf(stderr, "file sent: %.1f MB in %.1f s (%.1f Mbit/s), %s\n", (double)it.size / 1e6, secs,
                     secs > 0 ? (double)it.size * 8 / secs / 1e6 : 0.0,
                     Pacing ? ("paced, window " + std::to_string(lowest >> 10) + "-" + std::to_string(highest >> 10) + " KB, " +
                               std::to_string(pacer_.Cuts() - cutsBefore) + " cuts")
                                  .c_str()
                            : "not paced");
    }
    std::lock_guard lock(mu_);
    batchSent_++;
    current_.clear();
    return true;
}

void FileSender::run() {
    ActAs as(actAs_);
    for (;;) {
        std::vector<std::wstring> req;
        {
            std::unique_lock lock(mu_);
            cv_.wait(lock, [this] { return stop_ || !requests_.empty(); });
            if (stop_) return;
            req = std::move(requests_.front());
            requests_.pop_front();
            expanding_ = true;
        }
        const bool fromClipboard = req.empty();
        if (!as.ok) {
            {
                std::lock_guard lock(mu_);
                expanding_ = false;
            }
            say("Files can't be sent: the PC could not act as its signed-in user");
            continue;
        }
        if (fromClipboard) req = ClipboardFiles();
        std::vector<Item> items;
        std::string skipped;
        expand(req, items, skipped);
        std::string summary;
        {
            std::lock_guard lock(mu_);
            expanding_ = false;
            batchFiles_ += items.size();
            for (const auto &it : items) batchBytes_ += it.size;
            if (items.empty()) summary = finishBatchIfDone();
        }
        if (items.empty()) {
            say(fromClipboard ? "No files are copied on the PC: copy them in File Explorer there first" : "Nothing to send");
            if (!summary.empty()) say(summary);
            continue;
        }
        if (!skipped.empty()) say(skipped);
        for (auto &it : items) {
            if (cancelAll_) break;
            {
                std::lock_guard lock(mu_);
                if (stop_) return;
            }
            sendOne(it);
            if (int gap = testGapMs.load()) Sleep((DWORD)gap);
        }
        if (cancelAll_) {
            std::lock_guard lock(mu_);
            batchFiles_ = batchSaved_ + batchFailed_ + awaiting_.size(); // files never started aren't counted
        }
        {
            std::lock_guard lock(mu_);
            summary = finishBatchIfDone();
        }
        if (!summary.empty()) say(summary);
    }
}

// ---------------------------------------------------------------- receiver

bool FileReceiver::SafeRelative(const std::string &utf8, std::vector<std::wstring> &parts) {
    parts.clear();
    if (utf8.empty() || utf8.size() > 4096 || !qr_utf8_valid((const uint8_t *)utf8.data(), utf8.size())) return false;
    size_t start = 0;
    while (start <= utf8.size()) {
        size_t slash = utf8.find('/', start);
        if (slash == std::string::npos) slash = utf8.size();
        std::wstring p = Wide(utf8.substr(start, slash - start));
        start = slash + 1;
        if (p.empty() || p == L"." || p == L".." || p.size() > 255) return false;
        for (wchar_t &c : p) {
            if (c < 0x20 || c == 0x7F) return false;
            if (wcschr(L"<>:\"\\|?*", c)) c = L'_';
        }
        // Windows drops trailing dots and spaces, so "a." and "a" would be one file.
        for (size_t i = p.size(); i > 0 && (p[i - 1] == L'.' || p[i - 1] == L' '); i--) p[i - 1] = L'_';
        // Device names, with or without an extension: CON, NUL, COM1, LPT1, ...
        std::wstring stem = p.substr(0, p.find(L'.'));
        for (wchar_t &c : stem) c = (wchar_t)towupper(c);
        static const wchar_t *kDevices[] = {L"CON", L"PRN", L"AUX", L"NUL", L"CONIN$", L"CONOUT$"};
        bool device = false;
        for (const wchar_t *d : kDevices) device |= stem == d;
        if (stem.size() == 4 && (stem.rfind(L"COM", 0) == 0 || stem.rfind(L"LPT", 0) == 0) && iswdigit(stem[3])) device = true;
        if (device) p = L"_" + p;
        parts.push_back(p);
        if (parts.size() > 64) return false;
        if (slash == utf8.size()) break;
    }
    return !parts.empty();
}

FileReceiver::FileReceiver(Session &s, FileNotify notify, bool log, HANDLE actAs)
    : s_(s), notify_(std::move(notify)), log_(log), actAs_(DupToken(actAs)) {
    thread_ = std::thread([this] { run(); });
}

FileReceiver::~FileReceiver() {
    {
        std::lock_guard lock(mu_);
        stop_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join(); // it deletes the unfinished parts, as the user
    CloseToken(actAs_);
}

void FileReceiver::say(const std::string &s) {
    if (log_) {
        std::printf("files: %s\n", s.c_str());
        std::fflush(stdout);
    }
    if (notify_) notify_(s);
}

void FileReceiver::Open(const std::wstring &folder, uint64_t untilUs) {
    std::lock_guard lock(mu_);
    folder_ = folder;
    while (folder_.size() > 3 && folder_.back() == L'\\') folder_.pop_back();
    openUntilUs_ = untilUs;
}

void FileReceiver::OnOffer(const qr_file_offer &o) {
    Work w{Work::Offer};
    w.id = o.id;
    w.size = o.size;
    w.name.assign((const char *)o.name.p, o.name.n);
    {
        std::lock_guard lock(mu_);
        queue_.push_back(std::move(w));
    }
    cv_.notify_one();
}

void FileReceiver::OnPiece(uint64_t id, uint64_t offset, const uint8_t *p, size_t n) {
    Work w{Work::Piece};
    w.id = id;
    w.offset = offset;
    {
        std::lock_guard lock(mu_);
        if (queued_ + n > kMaxQueued) {
            w.kind = Work::Fail; // the disk is far behind the network: give up on this file
        } else {
            w.data.assign(p, p + n);
            queued_ += n;
        }
        queue_.push_back(std::move(w));
    }
    cv_.notify_one();
}

void FileReceiver::OnCancel(uint64_t id) {
    Work w{Work::Cancel};
    w.id = id;
    {
        std::lock_guard lock(mu_);
        queue_.push_back(std::move(w));
    }
    cv_.notify_one();
}

std::string FileReceiver::Status() {
    std::lock_guard lock(mu_);
    if (current_.empty()) return {};
    return "Receiving " + current_ + ": " + Mb(curDone_) + " of " + Mb(curSize_);
}

void FileReceiver::result(uint64_t id, uint64_t status, const std::string &msg) {
    qr_msg m{};
    m.type = QR_MSG_FILE_RESULT;
    m.u.file_result.id = id;
    m.u.file_result.status = status;
    m.u.file_result.message = Bytes(msg);
    s_.SendControl(m);
}

void FileReceiver::drop(uint64_t id, uint64_t status, const std::string &why, bool tellSender, const std::string &name) {
    std::string what = name;
    auto it = active_.find(id);
    if (it != active_.end()) {
        CloseHandle(it->second.file);
        DeleteFileW(Long(it->second.part).c_str());
        reserved_.erase(it->second.final_);
        what = it->second.name;
        active_.erase(it);
        std::lock_guard lock(mu_);
        current_.clear();
    }
    auto e = early_.find(id);
    if (e != early_.end()) {
        for (auto &w : e->second) earlyBytes_ -= w.data.size();
        early_.erase(e);
    }
    const bool known = dead_.count(id) > 0;
    dead_.insert(id);
    if (tellSender) result(id, status, why);
    if (!known) say("Did not save " + (what.empty() ? std::string("a file") : what) + ": " + why);
}

void FileReceiver::offer(Work &w) {
    if (dead_.count(w.id) || active_.count(w.id)) return;
    std::wstring folder;
    {
        std::lock_guard lock(mu_);
        const uint64_t now = NowUs();
        if (!folder_.empty() && now < openUntilUs_) {
            folder = folder_;
            if (openUntilUs_ != ~0ull) openUntilUs_ = std::max(openUntilUs_, now + 60000000ull);
        }
    }
    if (folder.empty()) return drop(w.id, QR_FILE_REFUSED, "files are not being accepted now", true, w.name);
    if (noIdentity_) return drop(w.id, QR_FILE_REFUSED, "the PC could not act as its signed-in user", true, w.name);
    std::vector<std::wstring> parts;
    if (!SafeRelative(w.name, parts)) return drop(w.id, QR_FILE_REFUSED, "the file's name is not allowed", true, w.name);
    ULARGE_INTEGER avail{};
    if (GetDiskFreeSpaceExW(Long(folder + L"\\").c_str(), &avail, nullptr, nullptr) && avail.QuadPart < w.size + (64ull << 20))
        return drop(w.id, QR_FILE_REFUSED, "not enough free space (" + Mb(avail.QuadPart) + " free)", true, w.name);
    std::wstring dir = folder;
    for (size_t i = 0; i + 1 < parts.size(); i++) {
        dir += L"\\" + parts[i];
        if (!CreateDirectoryW(Long(dir).c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS)
            return drop(w.id, QR_FILE_FAILED, "could not make the folder " + Utf8(dir), true);
        DWORD attr = GetFileAttributesW(Long(dir).c_str());
        if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY))
            return drop(w.id, QR_FILE_FAILED, Utf8(dir) + " is a file, not a folder", true);
    }
    const std::wstring &leaf = parts.back();
    Incoming in;
    in.folder = dir;
    in.leaf = leaf;
    in.name = w.name;
    in.size = w.size;
    // "name.ext", "name (2).ext", ...: never over an existing file, or one still arriving.
    size_t dot = leaf.find_last_of(L'.');
    if (dot == 0 || dot == std::wstring::npos) dot = leaf.size();
    for (int n = 1; n < 10000 && in.file == INVALID_HANDLE_VALUE; n++) {
        std::wstring cand = dir + L"\\" + (n == 1 ? leaf : leaf.substr(0, dot) + L" (" + std::to_wstring(n) + L")" + leaf.substr(dot));
        if (reserved_.count(cand) || Exists(cand)) continue;
        in.final_ = cand;
        in.part = cand + L".qrpart";
        in.file = CreateFileW(Long(in.part).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (in.file == INVALID_HANDLE_VALUE && GetLastError() != ERROR_FILE_EXISTS)
            return drop(w.id, QR_FILE_FAILED, "could not create " + Utf8(cand), true);
    }
    if (in.file == INVALID_HANDLE_VALUE) return drop(w.id, QR_FILE_FAILED, "no free name for " + w.name, true);
    reserved_.insert(in.final_);
    {
        std::lock_guard lock(mu_);
        current_ = w.name;
        curDone_ = 0;
        curSize_ = w.size;
    }
    auto &slot = active_[w.id] = std::move(in);
    if (slot.size == 0) return finish(w.id, slot);
    auto e = early_.find(w.id);
    if (e != early_.end()) {
        std::vector<Work> waiting = std::move(e->second);
        early_.erase(e);
        for (auto &p : waiting) {
            earlyBytes_ -= p.data.size();
            piece(p);
        }
    }
}

void FileReceiver::piece(Work &w) {
    if (dead_.count(w.id)) return;
    auto it = active_.find(w.id);
    if (it == active_.end()) {
        // Its offer is on the control stream and normally lands first; hold a little meanwhile.
        if (earlyBytes_ + w.data.size() > kMaxEarly) return drop(w.id, QR_FILE_FAILED, "pieces arrived without the file's details", true);
        earlyBytes_ += w.data.size();
        early_[w.id].push_back(std::move(w));
        return;
    }
    Incoming &in = it->second;
    const uint64_t n = w.data.size();
    if (w.offset > in.size || n > in.size - w.offset) return drop(w.id, QR_FILE_FAILED, "a piece past the end of the file", true);
    LARGE_INTEGER pos;
    pos.QuadPart = (LONGLONG)w.offset;
    DWORD wrote = 0;
    if (!SetFilePointerEx(in.file, pos, nullptr, FILE_BEGIN) || !WriteFile(in.file, w.data.data(), (DWORD)n, &wrote, nullptr) || wrote != n)
        return drop(w.id, QR_FILE_FAILED, "could not write " + in.name + " (is the disk full?)", true);
    in.received += n;
    {
        std::lock_guard lock(mu_);
        curDone_ = in.received;
    }
    if (in.received >= in.size) finish(w.id, in);
}

void FileReceiver::finish(uint64_t id, Incoming &in) {
    CloseHandle(in.file);
    in.file = INVALID_HANDLE_VALUE;
    std::wstring final_ = in.final_;
    // Something may have taken the name meanwhile: take the next free one.
    size_t dot = in.leaf.find_last_of(L'.');
    if (dot == 0 || dot == std::wstring::npos) dot = in.leaf.size();
    bool moved = MoveFileExW(Long(in.part).c_str(), Long(final_).c_str(), 0) != FALSE;
    auto taken = [] { DWORD e = GetLastError(); return e == ERROR_ALREADY_EXISTS || e == ERROR_FILE_EXISTS; };
    for (int n = 2; !moved && taken() && n < 10000; n++) {
        final_ = in.folder + L"\\" + in.leaf.substr(0, dot) + L" (" + std::to_wstring(n) + L")" + in.leaf.substr(dot);
        if (reserved_.count(final_)) continue;
        moved = MoveFileExW(Long(in.part).c_str(), Long(final_).c_str(), 0) != FALSE;
    }
    reserved_.erase(in.final_);
    if (!moved) {
        DeleteFileW(Long(in.part).c_str());
        std::string name = in.name;
        active_.erase(id);
        dead_.insert(id);
        result(id, QR_FILE_FAILED, "could not rename " + name + " into place");
        return;
    }
    const std::string where = Utf8(final_), name = in.name;
    active_.erase(id);
    dead_.insert(id); // late duplicates are ignored
    result(id, QR_FILE_SAVED, where);
    {
        std::lock_guard lock(mu_);
        current_.clear();
        saved_++;
    }
    say("Saved " + where);
}

void FileReceiver::run() {
    ActAs as(actAs_);
    noIdentity_ = !as.ok;
    for (;;) {
        Work w{Work::Cancel};
        {
            std::unique_lock lock(mu_);
            cv_.wait(lock, [this] { return stop_ || !queue_.empty(); });
            if (stop_) {
                lock.unlock();
                for (auto &[id, in] : active_) {
                    CloseHandle(in.file);
                    DeleteFileW(Long(in.part).c_str());
                }
                active_.clear();
                return;
            }
            w = std::move(queue_.front());
            queue_.pop_front();
            queued_ -= w.data.size();
        }
        switch (w.kind) {
        case Work::Offer:
            offer(w);
            break;
        case Work::Piece:
            piece(w);
            break;
        case Work::Cancel:
            drop(w.id, QR_FILE_CANCELLED, "cancelled by the other side", false);
            break;
        case Work::Fail:
            drop(w.id, QR_FILE_FAILED, "the disk could not keep up", true);
            break;
        }
    }
}

} // namespace qr
