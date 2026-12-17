// The QuicRemote viewer's session. SPDX-License-Identifier: AGPL-3.0-or-later
#include "qr_receiver.h"

#include "qr_ffdecoder.h"
#include "qr_frame_queue.h"
#include "qr_ycmp.h"

#include <objbase.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace qr {

namespace {
template <class T> T pct(std::vector<T> v, double p) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    size_t i = (size_t)(p * (double)(v.size() - 1) + 0.5);
    return v[std::min(i, v.size() - 1)];
}
double ms(int64_t us) { return (double)us / 1000.0; }
} // namespace

struct Receiver::Pending {
    qr_frame_header h;
    std::vector<uint8_t> data;
    uint64_t arrivalUs;
};

struct Receiver::Stream {
    uint64_t id = 0;
    int displayW = 0, displayH = 0; // WELCOME's size
    std::thread thread;
    std::atomic<bool> stop{false}, hasPicture{false};

    std::mutex qmu;
    std::condition_variable qcv;
    FrameQueue<Pending> queue; // put back in order; where decoding starts again (qr_frame_queue.h)
    uint64_t arrivals = 0;     // frames queued so far: the decode thread waits for the next one

    // The decode thread's own.
    FrameQueue<Pending>::Counters counted; // the queue's counters already in the receiver's totals
    struct Meta {
        uint64_t seq = 0, arrivalUs = 0, captureUs = 0, flags = 0, bytes = 0;
        bool valid = false;
    };
    Meta meta[64]; // recent frames' headers by seq
    Renderer offscreen;
    ComPtr<ID3D11Texture2D> offTarget, stampStage, lumaStage, psnrStage;
    uint64_t lastLumaUs = 0;
    // --psnr: the host's copy of the picture compared last (its capture time, luma, size).
    uint64_t refCaptureUs = 0;
    std::vector<uint8_t> ref;
    int refW = 0, refH = 0;
    qr_stamp_loc stampLoc{0, 0, 0, 0};
};

Receiver::Receiver(const ViewerOptions &o, ID3D11Device *dev, PictureSink *sink)
    : o_(o), dev_(dev), sink_(sink), parked_(o.parked), showRemoteCursor_(o.showRemoteCursor), shareClipboard_(o.shareClipboard) {
    dev_->GetImmediateContext(&ctx_);
}

Receiver::~Receiver() {
    Stop();
    if (csv_) fclose(csv_);
}

bool Receiver::Start(std::string &err) {
    // Each display opens its own decoder on its own thread once it streams, for the codec its
    // frames carry; check now that one opens at all (and which kind), on a thread of its own
    // (COM is per thread). HEVC is offered only when FFmpeg is here and this GPU decodes it.
    std::string decErr, name, hevcWhy;
    bool ok = false, hevc = false, ffH264 = false;
    std::thread([&] {
        HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        {
            H264Decoder probe;
            ok = probe.Open(dev_.Get(), o_.softwareDecode, decErr, o_.decoderCopy);
            name = probe.Hardware() ? (probe.CopiesOut() ? "DXVA (copied out)" : "DXVA") : "software";
            std::string why;
            if (ok && o_.h264Ffmpeg && !o_.softwareDecode) {
                FfDecoder ff;
                ffH264 = GpuDecodes(dev_.Get(), QR_CODEC_H264) && ff.Open(dev_.Get(), QR_CODEC_H264, why);
                if (ffH264) name = "DXVA (FFmpeg)";
                else std::printf("H.264 through FFmpeg isn't possible here (%s): Media Foundation decodes it\n", why.empty() ? "no D3D11 H.264 decoder" : why.c_str());
            }
            if (!o_.hevc) hevcWhy = "--no-hevc";
            else if (o_.softwareDecode) hevcWhy = "software decoding";
            else if (!FfmpegLoaded(&hevcWhy)) {
            } else if (!GpuDecodes(dev_.Get(), QR_CODEC_HEVC)) hevcWhy = "this GPU has no HEVC decoder";
            else {
                FfDecoder ff;
                hevc = ff.Open(dev_.Get(), QR_CODEC_HEVC, hevcWhy);
            }
        }
        if (SUCCEEDED(co)) CoUninitialize();
    }).join();
    if (!ok) {
        err = decErr;
        return false;
    }
    codecs_ = (1u << QR_CODEC_H264) | (hevc ? 1u << QR_CODEC_HEVC : 0u);
    h264Ffmpeg_ = ffH264;
    hevcWhy_ = hevc ? "" : hevcWhy;
    decoderName_ = name;
    return true;
}

void Receiver::Stop() {
    {
        // Their threads use the session: done before it closes. Destroyed outside the lock.
        std::unique_ptr<ClipboardSync> clip;
        std::unique_ptr<FileSender> out;
        std::unique_ptr<FileReceiver> in;
        std::unique_ptr<AudioPlayer> player;
        {
            std::lock_guard lock(xmu_);
            clip.swap(clip_);
            out.swap(filesOut_);
            in.swap(filesIn_);
            player.swap(player_);
        }
        if (player) {
            player->Stop();
            std::lock_guard lock(xmu_);
            soundTotals_ = player->Stats();
        }
    }
    stop_ = true;
    std::vector<std::shared_ptr<Stream>> all;
    {
        std::lock_guard lock(stmu_);
        all.swap(streams_);
        streamCount_ = 0;
    }
    stopStreams(all);
}

void Receiver::stopStreams(std::vector<std::shared_ptr<Stream>> &dropped, bool forget) {
    for (auto &st : dropped) {
        st->stop = true;
        st->qcv.notify_all();
    }
    for (auto &st : dropped) {
        if (st->thread.joinable()) st->thread.join();
        if (sink_ && forget) sink_->Forget(st->id);
    }
    dropped.clear();
}

void Receiver::makeClipboard(Session &s) {
    if (!(perms_ & QR_PERM_CLIPBOARD) || clip_) return;
    Session *sp = &s;
    clip_ = std::make_unique<ClipboardSync>(
        [sp](uint64_t id, uint64_t format, const std::vector<uint8_t> &data) {
            qr_bulk b{QR_BULK_CLIPBOARD, id, format, 0};
            sp->SendBulk(b, data.data(), data.size());
        },
        [this](const std::string &t) { note(t, 8000000); }, "the PC", false);
    // Only what is copied from now on: connecting must not replace what the person at
    // the PC has copied (files they are about to hand over, say).
    clip_->SetEnabled(shareClipboard_);
}

void Receiver::Park() {
    if (parked_.exchange(true)) return;
    if (soundOn_) SetSound(false); // tells the PC on this connection, stops the player
    std::unique_ptr<ClipboardSync> clip;
    {
        std::lock_guard lock(xmu_);
        clip.swap(clip_);
    }
    clip.reset();
    std::vector<std::shared_ptr<Stream>> all;
    {
        std::lock_guard lock(stmu_);
        all.swap(streams_);
        streamCount_ = 0;
    }
    stopStreams(all, false); // the windows keep the picture until the other connection's arrive
}

CarryOn Receiver::State() {
    CarryOn c;
    c.displays = Shown();
    c.sound = soundOn_;
    c.privacy = privacyOn_;
    c.showRemoteCursor = showRemoteCursor_;
    c.shareClipboard = shareClipboard_;
    return c;
}

void Receiver::Resume(const CarryOn &c) {
    if (!session_ || !Welcomed()) return;
    parked_ = false;
    shareClipboard_ = c.shareClipboard;
    {
        std::lock_guard lock(xmu_);
        makeClipboard(*session_);
    }
    // The displays it had, else (unplugged meanwhile) the primary.
    std::vector<uint64_t> ids = c.displays;
    if (!Show(ids)) {
        ids.clear();
        for (const auto &d : Displays())
            if (d.primary) ids.push_back(d.id);
        if (ids.empty() && !Displays().empty()) ids.push_back(Displays().front().id);
        Show(ids);
    }
    SetShowRemoteCursor(c.showRemoteCursor);
    if (c.sound && CanHearSound()) SetSound(true);
    if (c.privacy && CanUsePrivacy()) SetPrivacy(true);
    if (o_.notify) PostMessageW(o_.notify, kMsgPermissions, 0, 0);
}

std::vector<qr_paths> Receiver::TakePaths() {
    std::lock_guard lock(smu_);
    std::vector<qr_paths> out;
    out.swap(pathsIn_);
    return out;
}

void Receiver::OnConnected(Session &s) {
    session_ = &s;
    connected_ = true;
    qr_msg m;
    memset(&m, 0, sizeof m);
    m.type = QR_MSG_HELLO;
    m.u.hello.viewer_name.p = (const uint8_t *)o_.name.data();
    m.u.hello.viewer_name.n = o_.name.size();
    m.u.hello.grant.p = o_.grant.data();
    m.u.hello.grant.n = o_.grant.size();
    m.u.hello.caps = o_.caps;
    s.SendControl(m);
}

void Receiver::Send(const qr_msg &m) {
    if (connected_ && session_) session_->SendControl(m);
}

std::shared_ptr<Receiver::Stream> Receiver::streamFor(uint64_t displayId) {
    std::lock_guard lock(stmu_);
    for (auto &st : streams_)
        if (st->id == displayId) return st;
    return nullptr;
}

bool Receiver::Geometry(uint64_t &displayId, int &displayW, int &displayH) {
    std::lock_guard lock(stmu_);
    for (auto &st : streams_) {
        if (!st->hasPicture) continue;
        displayId = st->id;
        displayW = st->displayW;
        displayH = st->displayH;
        return true;
    }
    return false;
}

std::vector<uint64_t> Receiver::Shown() {
    std::lock_guard lock(stmu_);
    std::vector<uint64_t> ids;
    for (auto &st : streams_) ids.push_back(st->id);
    return ids;
}

uint64_t Receiver::CurrentDisplay() {
    std::lock_guard lock(stmu_);
    return streams_.empty() ? 0 : streams_.front()->id;
}

// Under stmu_. Works out the SUBSCRIBE messages that turn what streams now into ids, makes the
// new displays' streams (so their first frames have somewhere to go), and hands back the ones
// no longer wanted (their threads are joined outside the lock, after the messages are sent).
bool Receiver::showLocked(std::vector<uint64_t> ids, std::vector<qr_msg> &msgs, std::vector<std::shared_ptr<Stream>> &dropped) {
    std::vector<RemoteDisplay> known;
    {
        std::lock_guard lock(smu_);
        known = displays_;
    }
    std::vector<uint64_t> want;
    for (uint64_t id : ids) {
        const bool exists = std::any_of(known.begin(), known.end(), [&](const RemoteDisplay &d) { return d.id == id; });
        if (exists && std::find(want.begin(), want.end(), id) == want.end()) want.push_back(id);
    }
    if (!MultiDisplay() && want.size() > 1) want.resize(1);
    if (want.empty()) return false;
    std::vector<uint64_t> have;
    for (auto &st : streams_) have.push_back(st->id);
    if (have == want) return false;
    auto in = [](const std::vector<uint64_t> &v, uint64_t id) { return std::find(v.begin(), v.end(), id) != v.end(); };
    const bool overlap = std::any_of(want.begin(), want.end(), [&](uint64_t id) { return in(have, id); });
    auto sub = [&](uint64_t id, uint64_t mode) {
        qr_msg m{};
        m.type = QR_MSG_SUBSCRIBE;
        m.u.subscribe.display_id = id;
        m.u.subscribe.codecs = codecs_;
        m.u.subscribe.mode = mode;
        msgs.push_back(m);
    };
    // A display that keeps streaming is never subscribed again: the host would start its
    // numbering over with a new sender.
    if (!overlap) {
        sub(want[0], QR_SUBSCRIBE_ONLY);
        for (size_t i = 1; i < want.size(); i++) sub(want[i], QR_SUBSCRIBE_ADD);
    } else {
        for (uint64_t id : want)
            if (!in(have, id)) sub(id, QR_SUBSCRIBE_ADD);
        for (uint64_t id : have)
            if (!in(want, id)) sub(id, QR_SUBSCRIBE_REMOVE);
    }
    std::vector<std::shared_ptr<Stream>> next;
    for (uint64_t id : want) {
        std::shared_ptr<Stream> st;
        for (auto &x : streams_)
            if (x->id == id) st = x;
        if (!st) {
            st = std::make_shared<Stream>();
            st->id = id;
            for (const auto &d : known)
                if (d.id == id) {
                    st->displayW = d.width;
                    st->displayH = d.height;
                }
            st->thread = std::thread(&Receiver::streamThread, this, st);
        }
        next.push_back(st);
    }
    for (auto &x : streams_)
        if (!in(want, x->id)) dropped.push_back(x);
    streams_.swap(next);
    streamCount_ = (int)streams_.size();
    return true;
}

bool Receiver::Show(std::vector<uint64_t> ids) {
    std::vector<qr_msg> msgs;
    std::vector<std::shared_ptr<Stream>> dropped;
    bool changed;
    {
        std::lock_guard lock(stmu_);
        if (stop_) return false;
        changed = showLocked(std::move(ids), msgs, dropped);
    }
    for (const auto &m : msgs) Send(m);
    stopStreams(dropped);
    return changed;
}

void Receiver::SetShowRemoteCursor(bool show) {
    showRemoteCursor_ = show;
    qr_msg m{};
    m.type = QR_MSG_CURSOR_MODE;
    // A viewer that can't move the pointer still wants to see it.
    m.u.cursor_mode.show = (show || !(perms_ & QR_PERM_CONTROL)) ? 1 : 0;
    Send(m);
}

std::vector<RemoteDisplay> Receiver::Displays() {
    std::lock_guard lock(smu_);
    return displays_;
}

std::string Receiver::CursorShape() {
    std::lock_guard lock(smu_);
    return cursorShape_;
}

bool Receiver::TypeText(uint64_t mode, uint64_t intervalMs, const std::string &utf8) {
    if (!(perms_ & QR_PERM_KEYPASTE) || typing_ || utf8.empty() || utf8.size() > QR_MAX_TYPE_TEXT) return false;
    typing_ = true;
    qr_msg m{};
    m.type = QR_MSG_TYPE_TEXT;
    m.u.type_text.mode = mode;
    m.u.type_text.interval_ms = intervalMs;
    m.u.type_text.text = {(const uint8_t *)utf8.data(), utf8.size()};
    Send(m);
    return true;
}

void Receiver::AbortTyping() {
    qr_msg m{};
    m.type = QR_MSG_TYPE_ABORT;
    Send(m);
}

std::string Receiver::Status() {
    if (typing_) return "typing (Esc stops)";
    {
        std::lock_guard lock(xmu_);
        std::string f = filesOut_ ? filesOut_->Status() : std::string();
        if (f.empty() && filesIn_) f = filesIn_->Status();
        if (!f.empty()) return f;
    }
    std::lock_guard lock(smu_);
    return NowUs() < statusUntilUs_ ? status_ : std::string();
}

void Receiver::note(const std::string &s, uint64_t forUs) {
    std::printf("%s\n", s.c_str());
    std::fflush(stdout);
    std::lock_guard lock(smu_);
    status_ = s;
    statusUntilUs_ = NowUs() + forUs;
    if (notes_.size() >= 200) notes_.erase(notes_.begin());
    notes_.push_back(s);
}

std::vector<std::string> Receiver::Notes() {
    std::lock_guard lock(smu_);
    return notes_;
}

void Receiver::SetShareClipboard(bool on) {
    shareClipboard_ = on;
    std::lock_guard lock(xmu_);
    if (!clip_) return;
    clip_->SetEnabled(on);
    if (on) clip_->SendCurrent();
}

bool Receiver::SendFiles(std::vector<std::wstring> paths) {
    std::lock_guard lock(xmu_);
    if (!filesOut_ || paths.empty()) return false;
    filesOut_->Add(std::move(paths));
    return true;
}

bool Receiver::GetCopiedFiles(const std::wstring &folder) {
    {
        std::lock_guard lock(xmu_);
        if (!filesIn_) return false;
        // Files from the PC are taken only for a while after asking, and only into this folder.
        filesIn_->Open(folder, NowUs() + 60000000ull);
    }
    qr_msg m{};
    m.type = QR_MSG_FILE_REQUEST;
    Send(m);
    note("asked the PC for its copied files", 10000000);
    return true;
}

void Receiver::CancelFiles() {
    std::lock_guard lock(xmu_);
    if (filesOut_) filesOut_->CancelAll();
}

void Receiver::OnBulk(Session &, const qr_bulk &h, const uint8_t *payload, size_t len) {
    std::lock_guard lock(xmu_);
    if (h.kind == QR_BULK_CLIPBOARD) {
        if (clip_) clip_->Apply(h.id, h.format, payload, len);
    } else if (h.kind == QR_BULK_FILE) {
        if (filesIn_) filesIn_->OnPiece(h.id, h.offset, payload, len);
    }
}

void Receiver::OnControl(Session &s, const qr_msg &m) {
    qr_msg r;
    memset(&r, 0, sizeof r);
    switch (m.type) {
    case QR_MSG_DISPLAYS: {
        // A display plugged in, removed or resized. The host already stopped the removed ones;
        // the streams are changed on the owner's thread (never join a decode thread here).
        const qr_displays &dl = m.u.displays;
        std::vector<RemoteDisplay> next;
        for (uint32_t i = 0; i < dl.display_count; i++) {
            const auto &d = dl.displays[i];
            next.push_back({d.id, (int)d.x, (int)d.y, (int)d.width, (int)d.height, d.primary != 0});
        }
        bool welcomed;
        {
            std::lock_guard lock(smu_);
            welcomed = !displays_.empty();
            if (welcomed) displays_ = next;
        }
        if (!welcomed) break;
        {
            std::lock_guard lock(stmu_);
            for (auto &st : streams_)
                for (const auto &d : next)
                    if (d.id == st->id) {
                        st->displayW = d.width;
                        st->displayH = d.height;
                    }
        }
        if (parked_) break; // the connection carrying the session tells the windows
        std::string list;
        for (const auto &d : next) list += (list.empty() ? "" : ", ") + std::to_string(d.width) + "x" + std::to_string(d.height);
        note("the PC's displays changed: " + (list.empty() ? std::string("none") : list), 6000000);
        std::printf("displays changed: %zu (%s)\n", next.size(), list.c_str());
        std::fflush(stdout);
        displaysChanged_ = true;
        if (o_.notify) PostMessageW(o_.notify, kMsgDisplays, 0, 0);
        break;
    }
    case QR_MSG_WELCOME: {
        const qr_welcome &w = m.u.welcome;
        {
            std::lock_guard lock(smu_);
            if (!displays_.empty()) break; // a second WELCOME changes nothing
            for (uint32_t i = 0; i < w.display_count; i++) {
                const auto &d = w.displays[i];
                displays_.push_back({d.id, (int)d.x, (int)d.y, (int)d.width, (int)d.height, d.primary != 0});
            }
        }
        features_ = w.features;
        perms_ = w.permissions;
        {
            std::lock_guard lock(xmu_);
            auto say = [this](const std::string &t) { note(t, 8000000); };
            if (!parked_) makeClipboard(s);
            if ((w.permissions & QR_PERM_FILES) && !filesOut_) {
                filesOut_ = std::make_unique<FileSender>(s, true, say, false);
                filesIn_ = std::make_unique<FileReceiver>(s, say, false); // closed until asked
            }
        }
        if (parked_) { // a direct path's connection: the owner moves the session here (Resume)
            if (o_.notify) PostMessageW(o_.notify, kMsgPermissions, 0, 0);
            break;
        }
        // What to show first: the ones asked for, else the primary; then, for every display, the
        // others in WELCOME's order. The first is the main window's.
        std::vector<uint64_t> ids = o_.displays;
        for (uint32_t i = 0; i < w.display_count && ids.empty(); i++)
            if (w.displays[i].primary) ids.push_back(w.displays[i].id);
        if (ids.empty() && w.display_count) ids.push_back(w.displays[0].id);
        if (o_.allDisplays)
            for (uint32_t i = 0; i < w.display_count; i++)
                if (std::find(ids.begin(), ids.end(), w.displays[i].id) == ids.end()) ids.push_back(w.displays[i].id);
        std::vector<qr_msg> msgs;
        std::vector<std::shared_ptr<Stream>> dropped;
        {
            std::lock_guard lock(stmu_);
            if (!stop_ && !showLocked(ids, msgs, dropped) && w.display_count) {
                // None of the asked-for displays is there any more (unplugged): the primary.
                ids.clear();
                for (uint32_t i = 0; i < w.display_count; i++)
                    if (w.displays[i].primary || (i + 1 == w.display_count && ids.empty())) ids.push_back(w.displays[i].id);
                showLocked(ids, msgs, dropped);
            }
        }
        for (const auto &x : msgs) s.SendControl(x);
        SetShowRemoteCursor(showRemoteCursor_);
        if (o_.sound && CanHearSound()) SetSound(true);
        if (o_.privacy && CanUsePrivacy()) SetPrivacy(true);
        if (o_.notify) PostMessageW(o_.notify, kMsgPermissions, 0, 0);
        break;
    }
    case QR_MSG_AUDIO_STATE: {
        if (parked_) break; // its sound was turned off here; the other connection has it
        const qr_audio_state &a = m.u.audio_state;
        std::string why((const char *)a.message.p, a.message.n);
        if (a.state == QR_AUDIO_ON) {
            note("sound on", 3000000);
        } else if (a.state != QR_AUDIO_OFF || soundOn_) {
            // Failed, refused, or the host stopped it on its own: the player stops too.
            if (soundOn_) SetSound(false);
            note(why.empty() ? std::string("sound off") : "no sound: " + why, 8000000);
        }
        if (o_.notify) PostMessageW(o_.notify, kMsgSound, 0, 0);
        break;
    }
    case QR_MSG_PRIVACY_STATE: {
        if (parked_) break;
        const qr_privacy_state &p = m.u.privacy_state;
        std::string why((const char *)p.message.p, p.message.n);
        const bool was = privacyOn_.exchange(p.state == QR_PRIVACY_ON);
        if (p.state == QR_PRIVACY_ON) {
            if (!was) note("privacy mode on: the PC's screens show a notice and its keyboard and mouse are blocked", 5000000);
        } else if (p.state == QR_PRIVACY_OFF) {
            if (was || !why.empty()) note(why.empty() ? std::string("privacy mode off") : "privacy mode off for you; " + why, 5000000);
        } else {
            note("no privacy mode: " + (why.empty() ? std::string("the PC refused") : why), 8000000);
        }
        if (o_.notify) PostMessageW(o_.notify, kMsgPrivacy, 0, 0);
        break;
    }
    case QR_MSG_CURSOR: {
        {
            std::lock_guard lock(smu_);
            cursorShape_.assign((const char *)m.u.cursor.shape.p, m.u.cursor.shape.n);
        }
        if (o_.notify && !parked_) PostMessageW(o_.notify, kMsgCursor, 0, 0);
        break;
    }
    case QR_MSG_TYPE_DONE: {
        const auto &d = m.u.type_done;
        char buf[96];
        if (d.status == QR_TYPED_DONE) snprintf(buf, sizeof buf, "typed %llu characters", (unsigned long long)d.typed);
        else if (d.status == QR_TYPED_STOPPED) snprintf(buf, sizeof buf, "typing stopped after %llu characters", (unsigned long long)d.typed);
        else if (d.status == QR_TYPED_REFUSED) snprintf(buf, sizeof buf, "this session may not paste keystrokes");
        else snprintf(buf, sizeof buf, "the PC is still typing the last paste");
        if (d.status != QR_TYPED_BUSY) typing_ = false;
        std::printf("%s\n", buf);
        std::fflush(stdout);
        std::lock_guard lock(smu_);
        status_ = buf;
        statusUntilUs_ = NowUs() + 6000000;
        break;
    }
    case QR_MSG_NOTICE: {
        std::string text((const char *)m.u.notice.message.p, m.u.notice.message.n);
        note("the PC: " + text, 12000000);
        break;
    }
    case QR_MSG_PATHS: {
        std::lock_guard lock(smu_);
        if (pathsIn_.size() < 16) pathsIn_.push_back(m.u.paths);
        break;
    }
    case QR_MSG_PONG: {
        uint64_t now = NowUs();
        if (m.u.ping.timestamp_us > now) break;
        lastPongUs_ = now;
        uint64_t rtt = now - m.u.ping.timestamp_us;
        std::lock_guard lock(smu_);
        rtts_.push_back(rtt);
        // The least-delayed exchange gives the best offset estimate; let it age out slowly.
        if (m.u.ping.peer_us && (rtt <= offsetRtt_ || rtts_.size() % 40 == 0)) {
            offsetRtt_ = rtt;
            offset_ = (int64_t)m.u.ping.peer_us - (int64_t)(m.u.ping.timestamp_us + rtt / 2);
        }
        break;
    }
    case QR_MSG_ERROR: {
        std::lock_guard lock(smu_);
        lastError_.assign((const char *)m.u.error.message.p, m.u.error.message.n);
        // Refused (no token, a bad one, Ask first said no) or ended by the platform: the session
        // is over, the PC closes it.
        if (m.u.error.code == QR_ERR_GRANT || m.u.error.code == QR_ERR_DENIED || m.u.error.code == QR_ERR_ENDED) {
            refusedWhy_ = lastError_;
            refused_ = m.u.error.code;
            finished_ = true;
        }
        break;
    }
    case QR_MSG_BYE:
        finished_ = true;
        break;
    case QR_MSG_FILE_OFFER: {
        std::lock_guard lock(xmu_);
        if (filesIn_) {
            filesIn_->OnOffer(m.u.file_offer);
        } else {
            r.type = QR_MSG_FILE_RESULT;
            r.u.file_result.id = m.u.file_offer.id;
            r.u.file_result.status = QR_FILE_REFUSED;
            s.SendControl(r);
        }
        break;
    }
    case QR_MSG_FILE_RESULT: {
        std::lock_guard lock(xmu_);
        if (filesOut_) filesOut_->OnResult(m.u.file_result);
        break;
    }
    case QR_MSG_FILE_CANCEL: {
        std::lock_guard lock(xmu_);
        if (OwnTransferId(m.u.file_cancel.id, true)) {
            if (filesOut_) filesOut_->OnCancel(m.u.file_cancel.id);
        } else if (filesIn_) {
            filesIn_->OnCancel(m.u.file_cancel.id);
        }
        break;
    }
    default:
        break;
    }
}

void Receiver::OnFrame(Session &, const qr_frame_header &h, const uint8_t *payload, size_t len) {
    auto st = streamFor(h.display_id);
    if (!st) return; // a display no longer shown, its last frames still arriving
    Pending p;
    p.h = h;
    p.data.assign(payload, payload + len);
    p.arrivalUs = NowUs();
    {
        std::lock_guard lock(st->qmu);
        st->queue.Push(h.seq, (h.flags & QR_FRAME_KEY) != 0, p.arrivalUs, std::move(p));
        st->arrivals++;
    }
    st->qcv.notify_one();
}

void Receiver::SetSound(bool on) {
    Session *sp = session_;
    if (on && !CanHearSound()) return;
    std::unique_ptr<AudioPlayer> old;
    {
        std::lock_guard lock(xmu_);
        if (on == soundOn_) return;
        soundOn_ = on;
        if (on) {
            player_ = std::make_unique<AudioPlayer>(o_.soundToSpeaker);
            player_->Start();
            soundUsed_ = true;
        } else {
            old.swap(player_);
        }
    }
    if (old) {
        old->Stop();
        std::lock_guard lock(xmu_);
        soundTotals_ = old->Stats();
    }
    if (sp) {
        qr_msg m{};
        m.type = QR_MSG_AUDIO;
        m.u.audio.on = on ? 1 : 0;
        sp->SendControl(m);
    }
}

void Receiver::SetPrivacy(bool on) {
    Session *sp = session_;
    if (!sp || (on && !CanUsePrivacy())) return;
    qr_msg m{};
    m.type = QR_MSG_PRIVACY;
    m.u.privacy.on = on ? 1 : 0;
    sp->SendControl(m);
}

void Receiver::OnDatagram(Session &, const uint8_t *data, size_t len) {
    qr_audio_packet a;
    if (qr_audio_packet_decode(data, len, &a) != QR_OK) return;
    std::lock_guard lock(xmu_);
    if (player_) player_->Push(a.timestamp, a.packet.p, a.packet.n);
}

std::string Receiver::RefusedWhy() {
    std::lock_guard lock(smu_);
    return refusedWhy_;
}

void Receiver::OnClosed(Session &, QUIC_STATUS st, uint64_t appError) {
    closeStatus_ = st;
    if (!refused_ && (appError == QR_ERR_GRANT || appError == QR_ERR_DENIED || appError == QR_ERR_ENDED)) refused_ = appError;
    connected_ = false;
    finished_ = true;
}

void Receiver::SendPing() {
    if (!sink_ && !parked_ && displaysChanged_.exchange(false)) {
        // Keep the displays still there; with every display asked for, add the new ones; with
        // none left, the main one.
        const auto known = Displays();
        auto has = [&](uint64_t id) { return std::any_of(known.begin(), known.end(), [&](const RemoteDisplay &d) { return d.id == id; }); };
        std::vector<uint64_t> ids;
        for (uint64_t id : Shown())
            if (has(id)) ids.push_back(id);
        if (o_.allDisplays)
            for (const auto &d : known)
                if (std::find(ids.begin(), ids.end(), d.id) == ids.end()) ids.push_back(d.id);
        if (ids.empty())
            for (const auto &d : known)
                if (d.primary || (ids.empty() && &d == &known.back())) ids.assign(1, d.id);
        if (!ids.empty()) Show(ids);
    }
    if (!connected_ || !session_) return;
    qr_msg m;
    memset(&m, 0, sizeof m);
    m.type = QR_MSG_PING;
    m.u.ping.timestamp_us = NowUs();
    session_->SendControl(m);
}

// When the queue says so (it spaces the requests: qr_frame_queue.h).
void Receiver::requestKeyframe(Stream &st) {
    if (!session_) return;
    {
        std::lock_guard lock(smu_);
        keyRequests_++;
    }
    qr_msg m;
    memset(&m, 0, sizeof m);
    m.type = QR_MSG_KEYFRAME_REQUEST;
    m.u.keyframe_request.display_id = st.id;
    session_->SendControl(m);
}

int64_t Receiver::offsetUs() {
    if (o_.sameClock) return 0;
    std::lock_guard lock(smu_);
    return offset_;
}

// One display's thread: its decoder lives and dies here (COM is per thread).
void Receiver::streamThread(std::shared_ptr<Stream> st) {
    HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
        decodeLoop(*st);
        st->offTarget.Reset();
        st->stampStage.Reset();
        st->lumaStage.Reset();
        st->psnrStage.Reset();
    }
    if (SUCCEEDED(co)) CoUninitialize();
}

// Decode in sequence order; the queue says when to jump to a keyframe and when to ask for one.
// Between frames the thread sleeps until one arrives or the queue's next deadline, never
// spinning on a hole.
void Receiver::decodeLoop(Stream &st) {
    std::unique_ptr<VideoDecoder> decoder; // opened for the codec the frames carry (handle)
    if (!sink_) {
        std::string err;
        if (!st.offscreen.Init(dev_.Get(), err)) {
            std::lock_guard lock(smu_);
            lastError_ = err;
            return;
        }
    }
    while (!st.stop) {
        Pending f;
        uint64_t seq = 0;
        FrameQueue<Pending>::Result r;
        FrameQueue<Pending>::Counters now;
        {
            std::unique_lock lock(st.qmu);
            const uint64_t seen = st.arrivals;
            r = st.queue.Next(NowUs(), seq, f);
            now = st.queue.Count();
            if (r.step != FrameQueue<Pending>::Step::Decode && !r.askKeyframe) {
                const uint64_t t = NowUs();
                uint64_t waitUs = 50000; // also how soon a stop is seen
                if (r.wakeUs) waitUs = r.wakeUs > t ? std::min<uint64_t>(waitUs, r.wakeUs - t) : 0;
                if (waitUs) st.qcv.wait_for(lock, std::chrono::microseconds(waitUs), [&] { return st.stop || st.arrivals != seen; });
            }
        }
        auto &c = st.counted;
        if (now.jumps != c.jumps || now.sheds != c.sheds || now.skipped != c.skipped || now.stale != c.stale || now.restarts != c.restarts) {
            std::lock_guard lock(smu_);
            jumps_ += now.jumps - c.jumps;
            sheds_ += now.sheds - c.sheds;
            skipped_ += now.skipped - c.skipped;
            stale_ += now.stale - c.stale;
            restarts_ += now.restarts - c.restarts;
            c = now;
        }
        if (r.askKeyframe) requestKeyframe(st);
        if (r.step == FrameQueue<Pending>::Step::Decode) handle(st, decoder, f);
    }
}

void Receiver::DrawFailed(const std::string &err) {
    const bool first = !drawFailed_.exchange(true);
    std::lock_guard lock(smu_);
    drawErrors_++;
    if (first) {
        lastError_ = "draw: " + err;
        std::printf("a picture failed to draw (%s)%s\n", err.c_str(), decoderName_.find("copied out") != std::string::npos ? "; copy-out off" : "");
        std::fflush(stdout);
    }
}

bool Receiver::Link(LinkStats &out) {
    Session *sp = session_;
    return connected_ && sp && sp->Stats(out);
}

// The decoder for codec: FFmpeg's for HEVC (and for H.264 with --decoder ffmpeg, falling back
// to Media Foundation's), else Media Foundation's.
std::unique_ptr<VideoDecoder> Receiver::openDecoder(int codec, std::string &err) {
    if (codec == QR_CODEC_HEVC || (codec == QR_CODEC_H264 && h264Ffmpeg_)) {
        auto ff = std::make_unique<FfDecoder>();
        if (ff->Open(dev_.Get(), codec, err)) return ff;
        if (codec == QR_CODEC_HEVC) return nullptr;
    }
    if (codec != QR_CODEC_H264) {
        err = "the PC sent a codec this viewer doesn't decode";
        return nullptr;
    }
    auto mf = std::make_unique<H264Decoder>();
    if (!mf->Open(dev_.Get(), o_.softwareDecode, err, o_.decoderCopy)) return nullptr;
    return mf;
}

void Receiver::handle(Stream &st, std::unique_ptr<VideoDecoder> &decoder, Pending &f) {
    // Each frame says its codec; a host that changes codec opens a new encoder, so the first
    // frame in the new one is a keyframe.
    const int codec = f.h.codec ? (int)f.h.codec : QR_CODEC_H264;
    if (!decoder || decoder->Codec() != codec) {
        std::string err;
        decoder.reset();
        decoder = openDecoder(codec, err);
        if (!decoder) {
            {
                std::lock_guard lock(smu_);
                decodeErrors_++;
                lastError_ = "decoder: " + err;
            }
            std::lock_guard lock(st.qmu);
            st.queue.Resync();
            return;
        }
        std::lock_guard lock(smu_);
        const char *what = codec == QR_CODEC_HEVC ? "HEVC" : "H.264";
        decoderName_ = std::string(what) + ", " +
                       (decoder->Hardware() ? (decoder->CopiesOut() ? "DXVA (copied out)" : "DXVA") : "software") +
                       (std::strcmp(decoder->Kind(), "FFmpeg") == 0 ? " (FFmpeg)" : "");
    }
    if (drawFailed_ && decoder->CopiesOut()) {
        decoder->StopCopyOut();
        std::lock_guard lock(smu_);
        decoderName_ = "H.264, DXVA (copy-out off: a picture failed to draw)";
    }
    // Remember the frame's header: a decoder may hand a picture back later than the frame that
    // carried it, and each picture is measured against its own capture time (its ts is its seq).
    Stream::Meta &mine = st.meta[f.h.seq & 63u];
    mine = {f.h.seq, f.arrivalUs, f.h.capture_us, f.h.flags, f.data.size(), true};
    {
        std::lock_guard lock(smu_);
        if (!firstUs_) firstUs_ = f.arrivalUs;
    }
    std::vector<DecodedFrame> out;
    std::string err;
    if (!decoder->Decode(f.data.data(), f.data.size(), (int64_t)f.h.seq, out, err)) {
        {
            std::lock_guard lock(smu_);
            decodeErrors_++;
            lastError_ = err;
        }
        std::lock_guard lock(st.qmu);
        st.queue.Resync();
        return;
    }
    const uint64_t decodedUs = NowUs();
    const int w = (int)f.h.width, h = (int)f.h.height;
    const int64_t off = offsetUs();
    bool concealed = false;
    for (auto &d : out) {
        // A picture the decoder patched over (a broken reference): never shown, and decoding
        // starts again at a keyframe, as RustDesk does after a decode error. The window keeps the
        // last good picture meanwhile.
        if (d.corrupt && o_.corruptionCheck) {
            concealed = true;
            continue;
        }
        const Stream::Meta &m = st.meta[(uint64_t)d.ts & 63u];
        Picture p;
        p.displayId = st.id;
        p.frame = d;
        p.width = w;
        p.height = h;
        p.decodedUs = decodedUs;
        p.known = m.valid && m.seq == (uint64_t)d.ts;
        if (p.known) {
            p.seq = m.seq;
            p.captureUs = m.captureUs;
            p.arrivalUs = m.arrivalUs;
            p.flags = m.flags;
            p.bytes = m.bytes;
        }
        const bool fresh = p.known && !(p.flags & QR_FRAME_REPEAT);
        if (o_.readStamp && fresh) readStamp(st, d.tex.Get(), d.slice, w, h, (uint64_t)off, m.arrivalUs >= firstUs_ + 1000000);
        if (!o_.psnrDir.empty() && p.known) checkPsnr(st, d.tex.Get(), d.slice, w, h, p);
        if (sink_) {
            sink_->OnPicture(p);
        } else {
            if (!st.offTarget) {
                D3D11_TEXTURE2D_DESC td{};
                td.Width = (UINT)w;
                td.Height = (UINT)h;
                td.MipLevels = td.ArraySize = td.SampleDesc.Count = 1;
                td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                td.BindFlags = D3D11_BIND_RENDER_TARGET;
                dev_->CreateTexture2D(&td, nullptr, &st.offTarget);
            }
            if (st.offTarget) {
                if (!st.offscreen.DrawTo(st.offTarget.Get(), d.tex.Get(), d.slice, w, h, err)) DrawFailed(err);
                ctx_->Flush();
            }
            if (o_.luma && p.known && NowUs() - st.lastLumaUs >= 1000000) {
                st.lastLumaUs = NowUs();
                readLuma(st, d.tex.Get(), d.slice, w, h);
            }
            RecordShown(p, NowUs());
        }
        if ((uint64_t)d.ts != f.h.seq) {
            std::lock_guard lock(smu_);
            lagged_++;
        }
    }
    if (concealed) {
        {
            std::lock_guard lock(st.qmu);
            st.queue.Resync();
        }
        std::lock_guard lock(smu_);
        concealed_++;
    }
    if (!out.empty()) st.hasPicture = true;
    std::lock_guard lock(smu_);
    lastUs_ = f.arrivalUs;
    frames_++;
    framesBy_[st.id]++;
    bytes_ += f.data.size();
    winFrames_++;
    winBytes_ += f.data.size();
    if (out.empty()) held_++;
    if (f.h.flags & QR_FRAME_KEY) keys_++;
    if (f.h.flags & QR_FRAME_REPEAT) repeats_++;
    width_ = w;
    height_ = h;
    // The host steps the picture down on a thin link (qr_ladder.h): say so in the title.
    reducedPct_ = 100;
    for (const auto &d : displays_)
        if (d.id == st.id && d.width > 0 && w > 0 && w + 2 < d.width) reducedPct_ = (int)std::lround(100.0 * w / d.width);
    if (reducedPct_ < 100 && !(f.h.flags & QR_FRAME_REPEAT)) {
        reduced_++;
        smallestPct_ = std::min(smallestPct_, reducedPct_);
    }
}

void Receiver::RecordShown(const Picture &p, uint64_t shownUs) {
    const bool fresh = p.known && !(p.flags & QR_FRAME_REPEAT);
    if (!fresh) return;
    const int64_t cap = (int64_t)p.captureUs - offsetUs(); // the capture time on our clock
    if (!o_.csvPath.empty()) csvLine(p, cap, shownUs);
    std::lock_guard lock(smu_);
    if (!firstPictureUs_) firstPictureUs_ = (int64_t)shownUs - cap;
    // The first second is the host choosing its encoder (it test-encodes each candidate):
    // reported once as the first picture's delay, kept out of the percentiles.
    if (p.arrivalUs < firstUs_ + 1000000) return;
    arrive_.push_back((int64_t)p.arrivalUs - cap);
    decoded_.push_back((int64_t)p.decodedUs - cap);
    shown_.push_back((int64_t)shownUs - cap);
    winShown_.push_back((int64_t)shownUs - cap);
}

void Receiver::RecordReplaced() {
    std::lock_guard lock(smu_);
    replaced_++;
}

void Receiver::csvLine(const Picture &p, int64_t cap, uint64_t shownUs) {
    std::lock_guard lock(csvmu_);
    if (!csv_) {
        if (o_.csvPath.empty() || fopen_s(&csv_, o_.csvPath.c_str(), "w") != 0 || !csv_) {
            csv_ = nullptr;
            o_.csvPath.clear();
            return;
        }
        fprintf(csv_, "seq,captured_ms,bytes,key,arrived_ms,decoded_ms,drawn_ms,display\n");
        csvStartUs_ = cap;
    }
    fprintf(csv_, "%llu,%.1f,%llu,%d,%.2f,%.2f,%.2f,%llu\n", (unsigned long long)p.seq, (double)(cap - csvStartUs_) / 1000.0,
            (unsigned long long)p.bytes, (p.flags & QR_FRAME_KEY) ? 1 : 0, (double)((int64_t)p.arrivalUs - cap) / 1000.0,
            (double)((int64_t)p.decodedUs - cap) / 1000.0, (double)((int64_t)shownUs - cap) / 1000.0, (unsigned long long)p.displayId);
}

// For tests with nobody watching: how bright the picture is (the mean of a 1-in-16 sample of
// its luma) and how much of it is near black, so a run can tell a desktop from a blank screen.
void Receiver::readLuma(Stream &st, ID3D11Texture2D *tex, UINT slice, int w, int h) {
    const UINT cw = (UINT)w & ~1u, ch = (UINT)h & ~1u;
    D3D11_TEXTURE2D_DESC have{};
    if (st.lumaStage) st.lumaStage->GetDesc(&have);
    if (!st.lumaStage || have.Width != cw || have.Height != ch) {
        st.lumaStage.Reset();
        D3D11_TEXTURE2D_DESC td{};
        td.Width = cw;
        td.Height = ch;
        td.MipLevels = td.ArraySize = td.SampleDesc.Count = 1;
        td.Format = DXGI_FORMAT_NV12;
        td.Usage = D3D11_USAGE_STAGING;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(dev_->CreateTexture2D(&td, nullptr, &st.lumaStage))) return;
    }
    D3D11_TEXTURE2D_DESC sd{};
    tex->GetDesc(&sd);
    D3D11_BOX box{0, 0, 0, cw, ch, 1};
    ctx_->CopySubresourceRegion(st.lumaStage.Get(), 0, 0, 0, 0, tex, D3D11CalcSubresource(0, slice, sd.MipLevels), &box);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(ctx_->Map(st.lumaStage.Get(), 0, D3D11_MAP_READ, 0, &m))) return;
    uint64_t sum = 0, n = 0, dark = 0;
    for (UINT y = 0; y < ch; y += 4) {
        const uint8_t *row = (const uint8_t *)m.pData + (size_t)y * m.RowPitch;
        for (UINT x = 0; x < cw; x += 4) {
            sum += row[x];
            dark += row[x] <= 24; // studio range: black is 16
            n++;
        }
    }
    ctx_->Unmap(st.lumaStage.Get(), 0);
    if (!n) return;
    std::printf("luma: display %llu at %.1f s: mean %.0f, %.0f%% near black\n", (unsigned long long)st.id,
                firstUs_ ? (double)(NowUs() - firstUs_) / 1e6 : 0.0, (double)sum / (double)n, 100.0 * (double)dark / (double)n);
    std::fflush(stdout);
}

// --psnr: compares the decoded picture with the host's copy of it (DIR\<capture_us>.y, written by
// its --dump-y on this PC). A copy is read once and deleted; still resends of that picture are
// compared with it from memory. The first 10 pictures under 30 dB keep both planes in DIR
// (bad-<capture_us>-<seq>.ref.y and .dec.y, same format) for a look.
void Receiver::checkPsnr(Stream &st, ID3D11Texture2D *tex, UINT slice, int w, int h, const Picture &p) {
    if (p.captureUs != st.refCaptureUs) {
        char name[64];
        snprintf(name, sizeof name, "\\%llu.y", (unsigned long long)p.captureUs);
        const std::string path = o_.psnrDir + name;
        FILE *fp = nullptr;
        if (fopen_s(&fp, path.c_str(), "rb") != 0 || !fp) return; // not a picture the host kept
        uint8_t hdr[QR_YDUMP_HEADER];
        int rw = 0, rh = 0;
        bool ok = fread(hdr, 1, sizeof hdr, fp) == sizeof hdr && qr_ydump_parse(hdr, &rw, &rh);
        if (ok) {
            st.ref.resize((size_t)rw * (size_t)rh);
            ok = fread(st.ref.data(), 1, st.ref.size(), fp) == st.ref.size();
        }
        fclose(fp);
        DeleteFileA(path.c_str());
        if (!ok) return;
        st.refCaptureUs = p.captureUs;
        st.refW = rw;
        st.refH = rh;
    }
    D3D11_TEXTURE2D_DESC sd{};
    tex->GetDesc(&sd);
    if (st.refW != w || st.refH != h || sd.Format != DXGI_FORMAT_NV12 || (int)sd.Width < w || (int)sd.Height < h) {
        std::lock_guard lock(smu_);
        psnrSizeMismatch_++;
        return;
    }
    D3D11_TEXTURE2D_DESC have{};
    if (st.psnrStage) st.psnrStage->GetDesc(&have);
    if (!st.psnrStage || have.Width != sd.Width || have.Height != sd.Height) {
        st.psnrStage.Reset();
        D3D11_TEXTURE2D_DESC td{};
        td.Width = sd.Width;
        td.Height = sd.Height;
        td.MipLevels = td.ArraySize = td.SampleDesc.Count = 1;
        td.Format = DXGI_FORMAT_NV12;
        td.Usage = D3D11_USAGE_STAGING;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(dev_->CreateTexture2D(&td, nullptr, &st.psnrStage))) return;
    }
    ctx_->CopySubresourceRegion(st.psnrStage.Get(), 0, 0, 0, 0, tex, D3D11CalcSubresource(0, slice, sd.MipLevels), nullptr);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(ctx_->Map(st.psnrStage.Get(), 0, D3D11_MAP_READ, 0, &m))) return;
    const uint8_t *dec = (const uint8_t *)m.pData;
    const double db = qr_psnr_y(st.ref.data(), (size_t)w, dec, m.RowPitch, w, h);
    const bool repeat = (p.flags & QR_FRAME_REPEAT) != 0;
    bool keep = false;
    {
        std::lock_guard lock(smu_);
        (repeat ? psnrRepeat_ : psnrNew_).push_back(db);
        if (db < 30.0 && psnrKept_ < 10) {
            psnrKept_++;
            keep = true;
        }
    }
    if (keep) {
        auto save = [&](const char *kind, const uint8_t *plane, size_t pitch) {
            char name[96];
            snprintf(name, sizeof name, "\\bad-%llu-%llu.%s.y", (unsigned long long)p.captureUs, (unsigned long long)p.seq, kind);
            FILE *fp = nullptr;
            if (fopen_s(&fp, (o_.psnrDir + name).c_str(), "wb") != 0 || !fp) return;
            uint8_t hdr[QR_YDUMP_HEADER];
            qr_ydump_header(hdr, w, h);
            fwrite(hdr, 1, sizeof hdr, fp);
            for (int y = 0; y < h; y++) fwrite(plane + (size_t)y * pitch, 1, (size_t)w, fp);
            fclose(fp);
        };
        save("ref", st.ref.data(), (size_t)w);
        save("dec", dec, m.RowPitch);
        std::printf("psnr: display %llu seq %llu%s%s: %.1f dB (kept for a look)\n", (unsigned long long)st.id, (unsigned long long)p.seq,
                    (p.flags & QR_FRAME_KEY) ? " keyframe" : "", repeat ? " still resend" : "", db);
        std::fflush(stdout);
    }
    ctx_->Unmap(st.psnrStage.Get(), 0);
}

// Reads the timestamp barcode from the bottom-left of the decoded picture (where the synthetic
// source draws it): copies that corner's luma to the CPU and decodes it.
void Receiver::readStamp(Stream &st, ID3D11Texture2D *tex, UINT slice, int w, int h, uint64_t offsetHostUs, bool count) {
    const UINT rw = (UINT)std::min(w, 1024) & ~1u, rh = (UINT)std::min(h, 256) & ~1u;
    if (!st.stampStage) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = rw;
        td.Height = rh;
        td.MipLevels = td.ArraySize = td.SampleDesc.Count = 1;
        td.Format = DXGI_FORMAT_NV12;
        td.Usage = D3D11_USAGE_STAGING;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(dev_->CreateTexture2D(&td, nullptr, &st.stampStage))) return;
    }
    D3D11_TEXTURE2D_DESC sd{};
    tex->GetDesc(&sd);
    D3D11_BOX box{0, (UINT)(h - (int)rh) & ~1u, 0, rw, ((UINT)(h - (int)rh) & ~1u) + rh, 1};
    ctx_->CopySubresourceRegion(st.stampStage.Get(), 0, 0, 0, 0, tex, D3D11CalcSubresource(0, slice, sd.MipLevels), &box);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(ctx_->Map(st.stampStage.Get(), 0, D3D11_MAP_READ, 0, &m))) return;
    uint32_t value = 0;
    int ok = qr_stamp_read((const uint8_t *)m.pData, (int)rw, (int)rh, (int)m.RowPitch, 1, &st.stampLoc, &value);
    ctx_->Unmap(st.stampStage.Get(), 0);
    uint64_t now = NowUs();
    std::lock_guard lock(smu_);
    if (!ok) {
        stampMisses_++;
        return;
    }
    // The stamp is the host's clock; move our reading onto it before taking the age. Like the
    // other delays, the first second (the host picking its encoder) is left out.
    if (count) stamp_.push_back(qr_stamp_age_us(value, now + offsetHostUs));
}

std::string Receiver::Title() {
    const int streams = streamCount_;
    std::lock_guard lock(smu_);
    uint64_t now = NowUs();
    if (!winStartUs_) winStartUs_ = now;
    double secs = (double)(now - winStartUs_) / 1e6;
    if (secs >= 1.0) {
        char size[48], buf[288];
        if (streams > 1) snprintf(size, sizeof size, "%d displays%s", streams, reducedPct_ < 100 ? ", reduced" : "");
        else if (reducedPct_ < 100) snprintf(size, sizeof size, "%dx%d, reduced to %d%%", width_, height_, reducedPct_);
        else snprintf(size, sizeof size, "%dx%d", width_, height_);
        snprintf(buf, sizeof buf, "%s  %.0f fps  %.1f Mbit/s  delay %.0f ms (p95 %.0f)  rtt %.0f ms  %s", size, (double)winFrames_ / secs,
                 (double)winBytes_ * 8 / secs / 1e6, ms(pct(winShown_, 0.5)), ms(pct(winShown_, 0.95)),
                 ms((int64_t)pct(std::vector<uint64_t>(rtts_.end() - std::min<size_t>(rtts_.size(), 8), rtts_.end()), 0.5)),
                 decoderName_.c_str());
        title_ = buf;
        winStartUs_ = now;
        winFrames_ = winBytes_ = 0;
        winShown_.clear();
    }
    return title_;
}

std::string Receiver::Report() {
    // Sound first, outside smu_ (xmu_ is never taken under it).
    std::string sound;
    {
        std::lock_guard lock(xmu_);
        if (soundUsed_) {
            const AudioPlayStats st = player_ ? player_->Stats() : soundTotals_;
            char abuf[320];
            snprintf(abuf, sizeof abuf,
                     "sound       %llu packets: %llu played, %llu concealed (lost), %llu late, %llu ran dry, %llu pauses, "
                     "%llu skipped; buffer %d ms; %llu slots of silence%s%s\n",
                     (unsigned long long)st.jitter.received, (unsigned long long)st.played, (unsigned long long)st.concealed,
                     (unsigned long long)st.jitter.late, (unsigned long long)st.jitter.underruns, (unsigned long long)st.jitter.pauses,
                     (unsigned long long)st.jitter.skipped,
                     st.jitter.target * 20, (unsigned long long)st.silent, st.device.empty() ? "" : "; speaker: ", st.device.c_str());
            sound = abuf;
        }
    }
    std::lock_guard lock(smu_);
    std::string r;
    char buf[320];
    double secs = lastUs_ > firstUs_ ? (double)(lastUs_ - firstUs_) / 1e6 : 0;
    uint64_t fresh = frames_ - repeats_;
    snprintf(buf, sizeof buf, "decoder     %s%s%s%s\n", decoderName_.c_str(), (codecs_ & (1u << QR_CODEC_HEVC)) ? "; HEVC offered" : "",
             hevcWhy_.empty() ? "" : "; no HEVC: ", hevcWhy_.c_str());
    r += buf;
    r += "percentiles leave out the first second\n";
    snprintf(buf, sizeof buf, "frames      %llu (%llu new pictures, %llu still resends, %llu keyframes), %dx%d\n",
             (unsigned long long)frames_, (unsigned long long)fresh, (unsigned long long)repeats_, (unsigned long long)keys_, width_,
             height_);
    r += buf;
    snprintf(buf, sizeof buf, "rate        %.1f new pictures/s, %.2f Mbit/s\n", secs > 0 ? (double)fresh / secs : 0.0,
             secs > 0 ? (double)bytes_ * 8 / secs / 1e6 : 0.0);
    r += buf;
    if (framesBy_.size() > 1) {
        r += "displays   ";
        for (const auto &[id, n] : framesBy_) {
            snprintf(buf, sizeof buf, " %llu: %llu frames", (unsigned long long)id, (unsigned long long)n);
            r += buf;
        }
        r += "\n";
    }
    auto line = [&](const char *name, const std::vector<int64_t> &v) {
        snprintf(buf, sizeof buf, "%-11s p50 %6.1f ms  p95 %6.1f ms  max %6.1f ms  (%zu)\n", name, ms(pct(v, 0.5)), ms(pct(v, 0.95)),
                 ms(pct(v, 1.0)), v.size());
        r += buf;
    };
    snprintf(buf, sizeof buf, "first       picture on screen %.1f ms after capture (the host was picking its encoder)\n",
             ms(firstPictureUs_));
    r += buf;
    line("arrived", arrive_);
    line("decoded", decoded_);
    line(sink_ ? "on screen" : "drawn", shown_);
    if (sink_) {
        snprintf(buf, sizeof buf, "replaced    %llu pictures were replaced by a newer one before they were drawn\n",
                 (unsigned long long)replaced_);
        r += buf;
    }
    if (o_.readStamp) {
        line("stamp", stamp_);
        snprintf(buf, sizeof buf, "stamp miss  %llu\n", (unsigned long long)stampMisses_);
        r += buf;
    }
    std::vector<int64_t> rtt(rtts_.begin(), rtts_.end());
    line("ping rtt", rtt);
    if (!shown_.empty() && !rtt.empty()) {
        // What the plan's target is about: delay on top of the network's own one-way time.
        int64_t oneWay = pct(rtt, 0.0) / 2;
        std::vector<int64_t> added;
        for (int64_t v : shown_) added.push_back(v - oneWay);
        line("added", added);
    }
    snprintf(buf, sizeof buf, "clock       %s (offset %.2f ms)\n", o_.sameClock ? "same PC" : "estimated from pings", ms(offset_));
    r += buf;
    snprintf(buf, sizeof buf, "decoder lag %llu frames gave no picture at once, %llu pictures came out after a later frame\n",
             (unsigned long long)held_, (unsigned long long)lagged_);
    r += buf;
    snprintf(buf, sizeof buf, "problems    %llu decode errors, %llu draw errors, %llu concealed pictures, %llu keyframes asked for%s%s\n",
             (unsigned long long)decodeErrors_, (unsigned long long)drawErrors_, (unsigned long long)concealed_,
             (unsigned long long)keyRequests_, lastError_.empty() ? "" : ", last: ", lastError_.c_str());
    r += buf;
    if (reduced_) {
        snprintf(buf, sizeof buf, "reduced     %llu new pictures below their display's size (down to %d%%)\n", (unsigned long long)reduced_,
                 smallestPct_);
        r += buf;
    }
    snprintf(buf, sizeof buf,
             "recovery    %llu jumps to a keyframe, %llu times a second behind, %llu frames skipped, %llu late frames dropped, "
             "%llu restarts\n",
             (unsigned long long)jumps_, (unsigned long long)sheds_, (unsigned long long)skipped_, (unsigned long long)stale_,
             (unsigned long long)restarts_);
    r += buf;
    if (!o_.psnrDir.empty()) {
        auto fidelity = [&](const char *name, std::vector<double> v) {
            std::sort(v.begin(), v.end());
            auto at = [&](double q) { return v.empty() ? 0.0 : v[std::min(v.size() - 1, (size_t)(q * (double)(v.size() - 1) + 0.5))]; };
            const size_t low = (size_t)(std::lower_bound(v.begin(), v.end(), 30.0) - v.begin());
            snprintf(buf, sizeof buf, "%-11s p5 %5.1f dB  p50 %5.1f dB  min %5.1f dB  %zu under 30 dB  (%zu)\n", name, at(0.05), at(0.5),
                     at(0.0), low, v.size());
            r += buf;
        };
        fidelity("psnr new", psnrNew_);
        fidelity("psnr still", psnrRepeat_);
        if (psnrSizeMismatch_) {
            snprintf(buf, sizeof buf, "psnr skip   %llu pictures were another size than the host's copy\n", (unsigned long long)psnrSizeMismatch_);
            r += buf;
        }
    }
    r += sound;
    return r;
}

} // namespace qr
