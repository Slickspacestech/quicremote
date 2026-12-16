// Loopback tests for the QUIC transport. SPDX-License-Identifier: AGPL-3.0-or-later
#include "qr_quic.h"
#include "qr_relay_bind.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

static int failures;
#define CHECK(c)                                                                  \
    do {                                                                          \
        if (!(c)) {                                                               \
            std::fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #c); \
            failures++;                                                           \
        }                                                                         \
    } while (0)

struct Waiter {
    std::mutex mu;
    std::condition_variable cv;
    template <class Pred> bool wait(Pred p, int ms = 5000) {
        std::unique_lock lock(mu);
        return cv.wait_for(lock, std::chrono::milliseconds(ms), p);
    }
    void notify() { cv.notify_all(); }
};

static void fill(std::vector<uint8_t> &v, uint64_t seq) {
    for (size_t i = 0; i < v.size(); i++) v[i] = (uint8_t)(seq * 31 + i * 7);
}

static const int kFrames = 20;
static size_t frame_size(int i) { return 1000 + (size_t)i * 15000; } // 1 KB .. ~286 KB

struct HostSide : qr::SessionHandler {
    Waiter w;
    int hellos = 0, subscribes = 0, closed = 0;
    std::string viewer;
    void OnControl(qr::Session &s, const qr_msg &m) override {
        if (m.type == QR_MSG_HELLO) {
            {
                std::lock_guard lock(w.mu);
                hellos++;
                viewer.assign((const char *)m.u.hello.viewer_name.p, m.u.hello.viewer_name.n);
            }
            qr_msg r;
            memset(&r, 0, sizeof r);
            r.type = QR_MSG_WELCOME;
            r.u.welcome.permissions = QR_PERM_VIEW;
            r.u.welcome.display_count = 1;
            r.u.welcome.displays[0].id = 1;
            r.u.welcome.displays[0].width = 1920;
            r.u.welcome.displays[0].height = 1080;
            r.u.welcome.displays[0].primary = 1;
            s.SendControl(r);
        } else if (m.type == QR_MSG_SUBSCRIBE) {
            {
                std::lock_guard lock(w.mu);
                subscribes++;
            }
            for (int i = 0; i < kFrames; i++) {
                std::vector<uint8_t> payload(frame_size(i));
                fill(payload, (uint64_t)i);
                qr_frame_header h{};
                h.display_id = m.u.subscribe.display_id;
                h.seq = (uint64_t)i;
                h.codec = QR_CODEC_H264;
                h.flags = i == 0 ? QR_FRAME_KEY : 0;
                h.width = 1920;
                h.height = 1080;
                s.SendFrame(h, payload.data(), payload.size());
            }
        }
        w.notify();
    }
    void OnClosed(qr::Session &, QUIC_STATUS, uint64_t) override {
        {
            std::lock_guard lock(w.mu);
            closed++;
        }
        w.notify();
    }
};

struct ViewerSide : qr::SessionHandler {
    Waiter w;
    bool connected = false, welcomed = false, closed = false;
    QUIC_STATUS closeStatus = 0;
    int frames = 0, bad = 0;
    void OnConnected(qr::Session &s) override {
        {
            std::lock_guard lock(w.mu);
            connected = true;
        }
        qr_msg m;
        memset(&m, 0, sizeof m);
        m.type = QR_MSG_HELLO;
        m.u.hello.version = QR_PROTO_VERSION;
        static const char name[] = "test viewer";
        m.u.hello.viewer_name.p = (const uint8_t *)name;
        m.u.hello.viewer_name.n = sizeof name - 1;
        s.SendControl(m);
        w.notify();
    }
    void OnControl(qr::Session &s, const qr_msg &m) override {
        if (m.type == QR_MSG_WELCOME) {
            {
                std::lock_guard lock(w.mu);
                welcomed = m.u.welcome.display_count == 1 && m.u.welcome.displays[0].width == 1920;
            }
            qr_msg sub;
            memset(&sub, 0, sizeof sub);
            sub.type = QR_MSG_SUBSCRIBE;
            sub.u.subscribe.display_id = 1;
            sub.u.subscribe.codecs = 1u << QR_CODEC_H264;
            s.SendControl(sub);
        }
        w.notify();
    }
    void OnFrame(qr::Session &, const qr_frame_header &h, const uint8_t *p, size_t n) override {
        std::vector<uint8_t> want(frame_size((int)h.seq));
        fill(want, h.seq);
        std::lock_guard lock(w.mu);
        frames++;
        if (h.seq >= (uint64_t)kFrames || n != want.size() || memcmp(p, want.data(), n) != 0) bad++;
        w.notify();
    }
    void OnClosed(qr::Session &, QUIC_STATUS st, uint64_t) override {
        std::lock_guard lock(w.mu);
        closed = true;
        closeStatus = st;
        w.notify();
    }
};

static void test_cert(qr::HostCert &cert) {
    std::string err;
    CHECK(qr::MakeHostCert(cert, 13, err));
    if (!err.empty()) std::fprintf(stderr, "cert: %s\n", err.c_str());
    CHECK(cert.pfx.size() > 300 && cert.pfx[0] == 0x30);
    qr::HostCert tooLong;
    CHECK(!qr::MakeHostCert(tooLong, 14, err)); // WebTransport pinning caps validity at 14 days
}

static void test_session(const qr::HostCert &cert) {
    std::string err;
    HostSide host;
    qr::Server server;
    qr::TransportSettings ts;
    CHECK(server.Start(cert, 0, &host, ts, err));
    if (!err.empty()) std::fprintf(stderr, "server: %s\n", err.c_str());
    uint16_t port = server.Port();
    CHECK(port != 0);

    ViewerSide viewer;
    qr::Client client;
    CHECK(client.Connect("127.0.0.1", port, 0, cert.sha256.data(), &viewer, ts, err));
    if (!err.empty()) std::fprintf(stderr, "client: %s\n", err.c_str());
    CHECK(viewer.w.wait([&] { return viewer.frames == kFrames || viewer.closed; }, 10000));
    CHECK(viewer.connected && viewer.welcomed);
    CHECK(viewer.frames == kFrames && viewer.bad == 0);
    CHECK(host.hellos == 1 && host.subscribes == 1 && host.viewer == "test viewer");
    auto t0 = std::chrono::steady_clock::now();
    client.Close();
    CHECK(host.w.wait([&] { return host.closed == 1; }, 2000)); // the close frame reached the host
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(2));

    // The server freed that session and keeps serving: a second viewer on the same listener.
    ViewerSide again;
    qr::Client client2;
    CHECK(client2.Connect("127.0.0.1", port, 0, cert.sha256.data(), &again, ts, err));
    CHECK(again.w.wait([&] { return again.frames == kFrames || again.closed; }, 10000));
    CHECK(again.frames == kFrames && again.bad == 0);
    CHECK(host.hellos == 2);
    client2.Close();
    CHECK(host.w.wait([&] { return host.closed == 2; }, 2000));
    server.Stop();
}

// Bulk streams go both ways: the viewer sends 3 MB to the host, the host answers with the same
// bytes, the viewer checks them. Both sides drain their pending-bulk count once acknowledged.
static const size_t kBulkBytes = 3u << 20;
struct BulkHost : qr::SessionHandler {
    Waiter w;
    int got = 0, bad = 0;
    void OnBulk(qr::Session &s, const qr_bulk &h, const uint8_t *p, size_t n) override {
        std::vector<uint8_t> want(kBulkBytes);
        fill(want, 5);
        {
            std::lock_guard lock(w.mu);
            got++;
            if (h.kind != QR_BULK_FILE || h.id != 42 || h.offset != 8388608 || n != want.size() || memcmp(p, want.data(), n) != 0) bad++;
        }
        qr_bulk back = h;
        back.id = 43;
        s.SendBulk(back, p, n);
        w.notify();
    }
};
struct BulkViewer : qr::SessionHandler {
    Waiter w;
    bool connected = false;
    int got = 0, bad = 0;
    qr::Session *session = nullptr;
    void OnConnected(qr::Session &s) override {
        std::lock_guard lock(w.mu);
        connected = true;
        session = &s;
        w.notify();
    }
    void OnBulk(qr::Session &, const qr_bulk &h, const uint8_t *p, size_t n) override {
        std::vector<uint8_t> want(kBulkBytes);
        fill(want, 5);
        std::lock_guard lock(w.mu);
        got++;
        if (h.id != 43 || n != want.size() || memcmp(p, want.data(), n) != 0) bad++;
        w.notify();
    }
};

static void test_bulk(const qr::HostCert &cert) {
    std::string err;
    BulkHost host;
    qr::Server server;
    qr::TransportSettings ts;
    CHECK(server.Start(cert, 0, &host, ts, err));
    BulkViewer viewer;
    qr::Client client;
    CHECK(client.Connect("127.0.0.1", server.Port(), 0, cert.sha256.data(), &viewer, ts, err));
    CHECK(viewer.w.wait([&] { return viewer.connected; }));
    std::vector<uint8_t> data(kBulkBytes);
    fill(data, 5);
    qr_bulk h{};
    h.kind = QR_BULK_FILE;
    h.id = 42;
    h.offset = 8388608;
    CHECK(viewer.session->SendBulk(h, data.data(), data.size()));
    CHECK(viewer.w.wait([&] { return viewer.got == 1; }, 10000));
    CHECK(host.got == 1 && host.bad == 0 && viewer.bad == 0);
    bool drained = false;
    for (int i = 0; i < 100 && !drained; i++) {
        drained = viewer.session->PendingBulkBytes() == 0;
        if (!drained) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK(drained);
    client.Close();
    server.Stop();
}

// Datagrams both ways: the viewer sends 50, the host echoes each. Loopback loses none; a
// datagram bigger than the path allows is refused, and nothing is left waiting at the end.
struct DgramHost : qr::SessionHandler {
    Waiter w;
    int got = 0;
    void OnDatagram(qr::Session &s, const uint8_t *p, size_t n) override {
        {
            std::lock_guard lock(w.mu);
            got++;
        }
        s.SendDatagram(p, n);
        w.notify();
    }
};
struct DgramViewer : qr::SessionHandler {
    Waiter w;
    bool connected = false;
    int got = 0, bad = 0;
    qr::Session *session = nullptr;
    void OnConnected(qr::Session &s) override {
        std::lock_guard lock(w.mu);
        connected = true;
        session = &s;
        w.notify();
    }
    void OnDatagram(qr::Session &, const uint8_t *p, size_t n) override {
        std::lock_guard lock(w.mu);
        got++;
        if (n != 300 || p[0] != p[299]) bad++;
        w.notify();
    }
};

static void test_datagrams(const qr::HostCert &cert) {
    std::string err;
    DgramHost host;
    qr::Server server;
    qr::TransportSettings ts;
    CHECK(server.Start(cert, 0, &host, ts, err));
    DgramViewer viewer;
    qr::Client client;
    CHECK(client.Connect("127.0.0.1", server.Port(), 0, cert.sha256.data(), &viewer, ts, err));
    CHECK(viewer.w.wait([&] { return viewer.connected; }));
    // Each side's permission to send (DATAGRAM_STATE_CHANGED) can come just after CONNECTED: probe
    // until one round trip works, then count.
    std::vector<uint8_t> d(300, 0xAB);
    bool echoed = false;
    for (int i = 0; i < 100 && !echoed; i++) {
        viewer.session->SendDatagram(d.data(), d.size());
        echoed = viewer.w.wait([&] { return viewer.got > 0; }, 20);
    }
    CHECK(echoed);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    {
        std::scoped_lock lock(host.w.mu, viewer.w.mu);
        host.got = viewer.got = 0;
    }
    for (int i = 0; i < 50; i++) {
        d.assign(300, (uint8_t)i);
        CHECK(viewer.session->SendDatagram(d.data(), d.size()));
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    viewer.w.wait([&] { return viewer.got == 50; }, 5000);
    CHECK(host.got == 50 && viewer.got == 50 && viewer.bad == 0);
    std::vector<uint8_t> big(8000, 1);
    CHECK(!viewer.session->SendDatagram(big.data(), big.size()));
    bool drained = false;
    for (int i = 0; i < 100 && !drained; i++) {
        drained = viewer.session->PendingDatagrams() == 0;
        if (!drained) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(drained);
    client.Close();
    server.Stop();
}

static void test_wrong_pin(const qr::HostCert &cert) {
    std::string err;
    HostSide host;
    qr::Server server;
    qr::TransportSettings ts;
    CHECK(server.Start(cert, 0, &host, ts, err));
    uint8_t wrong[32];
    memcpy(wrong, cert.sha256.data(), 32);
    wrong[0] ^= 0x01;
    ViewerSide viewer;
    qr::Client client;
    CHECK(client.Connect("127.0.0.1", server.Port(), 0, wrong, &viewer, ts, err));
    CHECK(viewer.w.wait([&] { return viewer.closed; }));
    CHECK(!viewer.connected && viewer.closeStatus != 0);
    CHECK(host.hellos == 0);
    client.Close();
    server.Stop();
}

// A host thread that outlives the callbacks holds the Session; the reaper must wait for it.
struct HoldingHost : qr::SessionHandler {
    Waiter w;
    std::thread worker;
    std::atomic<int> held{0}, closedSeen{0}, released{0};
    void OnConnected(qr::Session &s) override {
        s.Retain();
        held++;
        w.notify();
        worker = std::thread([this, &s] {
            while (!s.closed()) std::this_thread::sleep_for(std::chrono::milliseconds(5));
            std::this_thread::sleep_for(std::chrono::milliseconds(300)); // well past OnClosed + reap
            if (s.closed() && !s.connected()) closedSeen++; // touches the Session: ASan catches a free
            released++;
            s.Release();
            w.notify();
        });
    }
};

static void test_session_hold(const qr::HostCert &cert) {
    std::string err;
    HoldingHost host;
    qr::Server server;
    qr::TransportSettings ts;
    CHECK(server.Start(cert, 0, &host, ts, err));
    ViewerSide viewer;
    qr::Client client;
    CHECK(client.Connect("127.0.0.1", server.Port(), 0, cert.sha256.data(), &viewer, ts, err));
    CHECK(viewer.w.wait([&] { return viewer.connected; }, 5000));
    client.Close();
    CHECK(host.w.wait([&] { return host.released.load() == 1; }, 5000));
    CHECK(host.closedSeen == 1);
    if (host.worker.joinable()) host.worker.join();
    server.Stop();
}

// Stop waits for a holder that is still running when it is called.
static void test_stop_waits_for_hold(const qr::HostCert &cert) {
    std::string err;
    HoldingHost host;
    qr::Server server;
    qr::TransportSettings ts;
    CHECK(server.Start(cert, 0, &host, ts, err));
    ViewerSide viewer;
    qr::Client client;
    CHECK(client.Connect("127.0.0.1", server.Port(), 0, cert.sha256.data(), &viewer, ts, err));
    CHECK(viewer.w.wait([&] { return viewer.connected; }, 5000));
    CHECK(host.w.wait([&] { return host.held.load() == 1; }, 5000)); // the server connects a flight later
    server.Stop(); // closes the session; the worker sees closed() and holds on for 300 ms
    CHECK(host.released == 1 && host.closedSeen == 1);
    if (host.worker.joinable()) host.worker.join();
    client.Close();
}

static void test_relay_bind_no_relay() {
    qr::Endpoint ep;
    std::string err;
    CHECK(qr::ResolveEndpoint("127.0.0.1:9", ep, err)); // discard port: nobody answers
    uint8_t token[58] = {1};
    qr::RelayBindResult r;
    CHECK(!qr::RelayBind(ep, token, sizeof token, 0, r, err, 2, 100));
    CHECK(err == "relay did not answer");
    CHECK(r.local_port != 0);
    CHECK(!qr::RelayBind(ep, token, 57, 0, r, err, 1, 50)); // wrong token length
}

int main(int argc, char **argv) {
    // test_transport [name]: run one case (the rest of main still runs QuicShutdown).
    auto want = [&](const char *name) { return argc < 2 || strcmp(argv[1], name) == 0; };
    std::string err;
    if (!qr::QuicInit(err)) {
        std::fprintf(stderr, "QuicInit: %s\n", err.c_str());
        return 1;
    }
    qr::HostCert cert;
    test_cert(cert);
    if (!cert.pfx.empty()) {
        if (want("session")) test_session(cert);
        if (want("wrong_pin")) test_wrong_pin(cert);
        if (want("bulk")) test_bulk(cert);
        if (want("datagrams")) test_datagrams(cert);
        if (want("hold")) test_session_hold(cert);
        if (want("stop_hold")) test_stop_waits_for_hold(cert);
    }
    if (want("relay_bind")) test_relay_bind_no_relay();
    qr::QuicShutdown();
    if (failures) {
        std::fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    std::printf("test_transport: all checks passed\n");
    return 0;
}
