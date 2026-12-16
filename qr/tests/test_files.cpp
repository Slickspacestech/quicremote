// File transfer over a loopback QUIC session, real files on disk. SPDX-License-Identifier: AGPL-3.0-or-later
#include "qr_bulk_pacer.h"
#include "qr_files.h"

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace fs = std::filesystem;

static int failures;
#define CHECK(c)                                                                       \
    do {                                                                               \
        if (!(c)) {                                                                    \
            std::fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #c); \
            failures++;                                                                \
        }                                                                              \
    } while (0)

struct Waiter {
    std::mutex mu;
    std::condition_variable cv;
    template <class Pred> bool wait(Pred p, int ms = 10000) {
        std::unique_lock lock(mu);
        return cv.wait_for(lock, std::chrono::milliseconds(ms), p);
    }
};

static bool parts(const char *in, std::vector<std::wstring> want) {
    std::vector<std::wstring> got;
    if (!qr::FileReceiver::SafeRelative(in, got)) return want.empty();
    return got == want;
}

static void test_names() {
    CHECK(parts("a/b.txt", {L"a", L"b.txt"}));
    CHECK(parts("report.pdf", {L"report.pdf"}));
    CHECK(parts("../x", {}));
    CHECK(parts("a/../b", {}));
    CHECK(parts("a/./b", {}));
    CHECK(parts("/abs", {}));
    CHECK(parts("a//b", {}));
    CHECK(parts("a/", {}));
    CHECK(parts("", {}));
    CHECK(parts("a\x01" "b", {}));
    CHECK(parts("\xff", {}));
    CHECK(parts("C:/x", {L"C_", L"x"}));             // never a drive
    CHECK(parts("x\\..\\y", {L"x_.._y"}));           // a backslash is not a separator
    CHECK(parts("CON", {L"_CON"}));
    CHECK(parts("nul.txt", {L"_nul.txt"}));
    CHECK(parts("dir/com1.log", {L"dir", L"_com1.log"}));
    CHECK(parts("COM10", {L"COM10"}));
    CHECK(parts("a.", {L"a_"}));
    CHECK(parts("b ", {L"b_"}));
    CHECK(parts("q?.txt", {L"q_.txt"}));
    CHECK(parts("caf\xc3\xa9/\xe2\x9c\x93.txt", {L"caf\u00e9", L"\u2713.txt"}));
}

struct FilesHost : qr::SessionHandler {
    Waiter w;
    std::wstring folder;
    HANDLE actAs = nullptr;
    qr::Session *s = nullptr;
    std::unique_ptr<qr::FileReceiver> in;
    std::vector<std::string> notes;
    void OnConnected(qr::Session &ss) override {
        ss.Retain();
        s = &ss;
        in = std::make_unique<qr::FileReceiver>(ss, [this](const std::string &t) {
            std::lock_guard lock(w.mu);
            notes.push_back(t);
            w.cv.notify_all();
        }, false, actAs);
        in->Open(folder, folder.empty() ? 0 : ~0ull);
    }
    void OnControl(qr::Session &, const qr_msg &m) override {
        if (m.type == QR_MSG_FILE_OFFER) in->OnOffer(m.u.file_offer);
        else if (m.type == QR_MSG_FILE_CANCEL) in->OnCancel(m.u.file_cancel.id);
    }
    void OnBulk(qr::Session &, const qr_bulk &h, const uint8_t *p, size_t n) override {
        if (h.kind == QR_BULK_FILE) in->OnPiece(h.id, h.offset, p, n);
    }
    void done() {
        in.reset();
        if (s) s->Release();
    }
};

struct FilesViewer : qr::SessionHandler {
    Waiter w;
    HANDLE actAs = nullptr;
    bool connected = false;
    qr::Session *session = nullptr;
    std::unique_ptr<qr::FileSender> out;
    std::vector<std::string> notes;
    void OnConnected(qr::Session &s) override {
        std::lock_guard lock(w.mu);
        connected = true;
        session = &s;
        w.cv.notify_all();
    }
    void OnControl(qr::Session &, const qr_msg &m) override {
        if (m.type == QR_MSG_FILE_RESULT && out) out->OnResult(m.u.file_result);
        else if (m.type == QR_MSG_FILE_CANCEL && out) out->OnCancel(m.u.file_cancel.id);
    }
    void start() {
        out = std::make_unique<qr::FileSender>(*session, true, [this](const std::string &t) {
            std::lock_guard lock(w.mu);
            notes.push_back(t);
            w.cv.notify_all();
        }, false, actAs);
    }
    bool said(const char *prefix) {
        for (const auto &n : notes)
            if (n.rfind(prefix, 0) == 0) return true;
        return false;
    }
};

static std::vector<uint8_t> pattern(size_t n, unsigned seed) {
    std::vector<uint8_t> v(n);
    for (size_t i = 0; i < n; i++) v[i] = (uint8_t)(i * 131 + seed + (i >> 12));
    return v;
}

static void put(const fs::path &p, const std::vector<uint8_t> &data) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    FILE *f = nullptr;
    if (_wfopen_s(&f, p.c_str(), L"wb") || !f) return;
    if (!data.empty()) fwrite(data.data(), 1, data.size(), f);
    fclose(f);
}

static std::vector<uint8_t> get(const fs::path &p) {
    std::vector<uint8_t> v;
    FILE *f = nullptr;
    if (_wfopen_s(&f, p.c_str(), L"rb") || !f) return {0xEE}; // never equal to a real file's bytes here
    uint8_t buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) v.insert(v.end(), buf, buf + n);
    fclose(f);
    return v;
}

static void test_transfer(const qr::HostCert &cert, const fs::path &root) {
    std::error_code ec;
    const fs::path src = root / L"src", dst = root / L"dst";
    fs::create_directories(dst, ec);
    const auto big = pattern((5u << 20) + 123, 1), a = pattern(1000, 2), b = pattern(70000, 3);
    put(src / L"big.bin", big);
    put(src / L"empty.txt", {});
    put(src / L"sub" / L"a.txt", a);
    put(src / L"sub" / L"deep" / L"b.txt", b);
    put(dst / L"big.bin", {1, 2, 3}); // already there: the new one is "big (2).bin"
    for (int i = 0; i < 20; i++) put(src / L"many" / (L"f" + std::to_wstring(i) + L".txt"), pattern(100 + i, (unsigned)i));

    std::string err;
    FilesHost host;
    host.folder = dst.wstring();
    qr::Server server;
    qr::TransportSettings ts;
    CHECK(server.Start(cert, 0, &host, ts, err));
    FilesViewer viewer;
    qr::Client client;
    CHECK(client.Connect("127.0.0.1", server.Port(), 0, cert.sha256.data(), &viewer, ts, err));
    CHECK(viewer.w.wait([&] { return viewer.connected; }));
    viewer.start();
    // Small files first, with a pause after each: its answer arrives before the next one starts,
    // which must not end the batch early.
    viewer.out->testGapMs = 30;
    viewer.out->Add({(src / L"many").wstring(), (src / L"big.bin").wstring(), (src / L"empty.txt").wstring(), (src / L"sub").wstring() + L"\\"});
    CHECK(viewer.w.wait([&] { return viewer.said("Sent ") || viewer.said("0 of") || viewer.said("1 of") || viewer.said("2 of") || viewer.said("3 of"); }, 20000));
    for (const auto &n : viewer.notes) std::printf("  viewer: %s\n", n.c_str());
    CHECK(viewer.said("Sent 24 files"));
    for (int i = 0; i < 20; i++) CHECK(get(dst / L"many" / (L"f" + std::to_wstring(i) + L".txt")) == pattern(100 + i, (unsigned)i));
    CHECK(viewer.notes.size() == 1 && viewer.notes[0].size() > dst.string().size() &&
          viewer.notes[0].compare(viewer.notes[0].size() - dst.string().size(), std::string::npos, dst.string()) == 0);
    CHECK(get(dst / L"big (2).bin") == big);
    CHECK(get(dst / L"big.bin") == std::vector<uint8_t>({1, 2, 3}));
    CHECK(fs::exists(dst / L"empty.txt") && fs::file_size(dst / L"empty.txt", ec) == 0);
    CHECK(get(dst / L"sub" / L"a.txt") == a);
    CHECK(get(dst / L"sub" / L"deep" / L"b.txt") == b);
    size_t parts = 0;
    for (auto it = fs::recursive_directory_iterator(dst, ec); it != fs::recursive_directory_iterator(); it.increment(ec))
        if (it->path().extension() == L".qrpart") parts++;
    CHECK(parts == 0);
    CHECK(viewer.out->Status().empty());

    viewer.out.reset();
    client.Close();
    host.done();
    server.Stop();
}

static void test_refused(const qr::HostCert &cert, const fs::path &root) {
    const fs::path src = root / L"src";
    std::string err;
    FilesHost host; // no folder: refuses every offer
    qr::Server server;
    qr::TransportSettings ts;
    CHECK(server.Start(cert, 0, &host, ts, err));
    FilesViewer viewer;
    qr::Client client;
    CHECK(client.Connect("127.0.0.1", server.Port(), 0, cert.sha256.data(), &viewer, ts, err));
    CHECK(viewer.w.wait([&] { return viewer.connected; }));
    viewer.start();
    viewer.out->Add({(src / L"big.bin").wstring()});
    CHECK(viewer.w.wait([&] { return viewer.said("0 of 1 files sent"); }, 10000));
    for (const auto &n : viewer.notes) std::printf("  viewer: %s\n", n.c_str());
    CHECK(viewer.said("0 of 1 files sent; 1 failed: files are not being accepted now"));
    CHECK(host.w.wait([&] { return !host.notes.empty(); }, 2000));
    viewer.out.reset();
    client.Close();
    host.done();
    server.Stop();
}

// As the service: both ends read and write as a user's token (here this process's own), and
// a token that can't be impersonated refuses the files instead of writing as itself.
static void test_act_as(const qr::HostCert &cert, const fs::path &root) {
    std::error_code ec;
    const fs::path src = root / L"as-src", dst = root / L"as-dst";
    fs::create_directories(dst, ec);
    const auto a = pattern(3000, 7);
    put(src / L"a.bin", a);
    HANDLE self = nullptr;
    CHECK(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_DUPLICATE | TOKEN_IMPERSONATE, &self));
    HANDLE notAToken = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    for (int round = 0; round < 2; round++) {
        std::string err;
        FilesHost host;
        host.folder = dst.wstring();
        host.actAs = round == 0 ? self : notAToken;
        qr::Server server;
        qr::TransportSettings ts;
        CHECK(server.Start(cert, 0, &host, ts, err));
        FilesViewer viewer;
        viewer.actAs = self;
        qr::Client client;
        CHECK(client.Connect("127.0.0.1", server.Port(), 0, cert.sha256.data(), &viewer, ts, err));
        CHECK(viewer.w.wait([&] { return viewer.connected; }));
        viewer.start();
        viewer.out->Add({(src / L"a.bin").wstring()});
        CHECK(viewer.w.wait([&] { return viewer.said("Sent ") || viewer.said("0 of"); }, 10000));
        for (const auto &n : viewer.notes) std::printf("  viewer (%s): %s\n", round == 0 ? "as self" : "bad token", n.c_str());
        if (round == 0) {
            CHECK(viewer.said("Sent 1 file"));
            CHECK(get(dst / L"a.bin") == a);
        } else {
            CHECK(viewer.said("0 of 1 files sent; 1 failed: the PC could not act as its signed-in user"));
        }
        viewer.out.reset();
        client.Close();
        host.done();
        server.Stop();
    }
    CloseHandle(notAToken);
    CloseHandle(self);
}

// BulkPacer, step by step: a clean path grows the window only while it is filled, a queue past
// twice the target cuts it (once per round trip, never below the floor), between the two it holds.
static void test_pacer() {
    using qr::BulkPacer;
    BulkPacer p;
    uint64_t t = 1000000;
    p.Update(t, 0, 0, 0); // no RTT sample yet
    CHECK(p.Window() == BulkPacer::kStart);
    CHECK(p.Piece() == BulkPacer::kStart / 4);
    // Clean 20 ms path, nothing being sent: no growth.
    for (int i = 0; i < 10; i++) p.Update(t += 20000, 20000, 20000, 0);
    CHECK(p.Window() == BulkPacer::kStart);
    // Filled: +25% a round trip, but not more often than once a round trip.
    p.Update(t += 20000, 20000, 20000, BulkPacer::kStart);
    CHECK(p.Window() == BulkPacer::kStart + BulkPacer::kStart / 4);
    p.Update(t += 1000, 20000, 20000, p.Window());
    CHECK(p.Window() == BulkPacer::kStart + BulkPacer::kStart / 4);
    // Saw() between updates counts as filling it.
    p.Saw(p.Window());
    const size_t before = p.Window();
    p.Update(t += 20000, 20000, 20000, 0);
    CHECK(p.Window() == before + before / 4);
    for (int i = 0; i < 100; i++) p.Update(t += 20000, 20000, 20000, p.Window());
    CHECK(p.Window() == BulkPacer::kMax);
    CHECK(p.Piece() == BulkPacer::kMaxPiece);
    // Target at 20 ms min RTT: 5 ms. A 7 ms queue holds the window.
    CHECK(BulkPacer::TargetUs(20000) == 5000);
    CHECK(BulkPacer::TargetUs(80000) == 10000);
    p.Update(t += 20000, 27000, 20000, p.Window());
    CHECK(p.Window() == BulkPacer::kMax);
    // A 30 ms queue: cut to 70%, and not again until a smoothed RTT (50 ms) has passed.
    p.Update(t += 20000, 50000, 20000, p.Window());
    CHECK(p.Window() == BulkPacer::kMax * 7 / 10);
    CHECK(p.Cuts() == 1);
    p.Update(t += 20000, 50000, 20000, p.Window());
    CHECK(p.Cuts() == 1);
    p.Update(t += 40000, 50000, 20000, p.Window());
    CHECK(p.Cuts() == 2);
    CHECK(p.QueueUs() == 30000);
    // A queue that stays: down to the floor, never below.
    for (int i = 0; i < 200; i++) p.Update(t += 60000, 50000, 20000, p.Window());
    CHECK(p.Window() == BulkPacer::kMin);
    CHECK(p.Lowest() == BulkPacer::kMin && p.Highest() == BulkPacer::kMax);
    CHECK(p.Piece() == BulkPacer::kMinPiece);
    // At the floor a piece goes only when nothing is in flight.
    CHECK(p.MaySend(0, p.Piece()));
    CHECK(!p.MaySend(1, p.Piece()));
    // An RTT below the minimum reads as no queue.
    p.Update(t += 60000, 15000, 20000, p.Window());
    CHECK(p.QueueUs() == 0);
    CHECK(p.Window() == BulkPacer::kMin + BulkPacer::kMin / 4);
}

int main() {
    test_names();
    test_pacer();
    std::string err;
    if (!qr::QuicInit(err)) {
        std::fprintf(stderr, "QuicInit: %s\n", err.c_str());
        return 1;
    }
    qr::HostCert cert;
    CHECK(qr::MakeHostCert(cert, 13, err));
    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    const fs::path root = fs::path(tmp) / (L"qr_test_files_" + std::to_wstring(GetCurrentProcessId()));
    std::error_code ec;
    fs::remove_all(root, ec);
    test_transfer(cert, root);
    test_refused(cert, root);
    test_act_as(cert, root);
    fs::remove_all(root, ec);
    qr::QuicShutdown();
    if (failures) {
        std::fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    std::printf("test_files: all checks passed\n");
    return 0;
}
