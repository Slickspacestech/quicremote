// The QuicRemote viewer's session. SPDX-License-Identifier: AGPL-3.0-or-later
#include "qr_receiver.h"

#include <objbase.h>

#include <algorithm>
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

Receiver::Receiver(const ViewerOptions &o, ID3D11Device *dev, Renderer *renderer)
    : o_(o), dev_(dev), renderer_(renderer), showRemoteCursor_(o.showRemoteCursor), shareClipboard_(o.shareClipboard) {
    dev_->GetImmediateContext(&ctx_);
}

Receiver::~Receiver() {
    Stop();
    if (csv_) fclose(csv_);
}

bool Receiver::Start(std::string &err) {
    if (!offscreen_.Init(dev_.Get(), err)) return false;
    std::string decErr;
    // Opened on the decode thread (COM is per thread); wait for the answer here.
    std::mutex m;
    std::condition_variable cv;
    int state = 0; // 1 ok, 2 failed
    thread_ = std::thread([&, this] {
        HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        bool ok = decoder_.Open(dev_.Get(), o_.softwareDecode, decErr);
        {
            // Notify under the lock: Start's locals (m, cv) end as soon as it sees the state.
            std::lock_guard lock(m);
            state = ok ? 1 : 2;
            cv.notify_all();
        }
        if (ok) {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
            decodeLoop();
        }
        if (SUCCEEDED(co)) CoUninitialize();
    });
    std::unique_lock lock(m);
    cv.wait(lock, [&] { return state != 0; });
    if (state == 2) {
        lock.unlock();
        thread_.join();
        err = decErr;
        return false;
    }
    decoderName_ = decoder_.Hardware() ? "DXVA" : "software";
    return true;
}

void Receiver::Stop() {
    {
        // Their threads use the session: done before it closes. Destroyed outside the lock.
        std::unique_ptr<ClipboardSync> clip;
        std::unique_ptr<FileSender> out;
        std::unique_ptr<FileReceiver> in;
        {
            std::lock_guard lock(xmu_);
            clip.swap(clip_);
            out.swap(filesOut_);
            in.swap(filesIn_);
        }
    }
    stop_ = true;
    qcv_.notify_all();
    if (thread_.joinable()) thread_.join();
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
    s.SendControl(m);
}

void Receiver::Send(const qr_msg &m) {
    if (connected_ && session_) session_->SendControl(m);
}

bool Receiver::Geometry(int &pictureW, int &pictureH, uint64_t &displayId, int &displayW, int &displayH) {
    std::lock_guard lock(smu_);
    if (width_ <= 0 || height_ <= 0) return false;
    pictureW = width_;
    pictureH = height_;
    displayId = subscribed_;
    displayW = displayW_ > 0 ? displayW_ : width_;
    displayH = displayH_ > 0 ? displayH_ : height_;
    return true;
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

bool Receiver::SwitchDisplay(uint64_t id) {
    {
        std::lock_guard lock(smu_);
        if (id == subscribed_) return false;
        const RemoteDisplay *d = nullptr;
        for (const auto &x : displays_)
            if (x.id == id) d = &x;
        if (!d) return false;
        subscribed_ = id;
        displayW_ = d->width;
        displayH_ = d->height;
        width_ = height_ = 0; // no pointer mapping until the new display's first picture
    }
    {
        // What is queued is the old display's: start again at the new one's first keyframe.
        std::lock_guard lock(qmu_);
        queue_.clear();
        expected_ = -1;
        gapSinceUs_ = 0;
        lastKeyReqUs_ = NowUs(); // the new stream starts with a keyframe anyway
    }
    qr_msg m{};
    m.type = QR_MSG_SUBSCRIBE;
    m.u.subscribe.display_id = id;
    m.u.subscribe.codecs = 1u << QR_CODEC_H264;
    Send(m);
    return true;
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
    case QR_MSG_WELCOME: {
        const qr_welcome &w = m.u.welcome;
        uint64_t pick = 0;
        for (uint32_t i = 0; i < w.display_count; i++) {
            if (o_.displayId ? w.displays[i].id == o_.displayId : w.displays[i].primary) pick = w.displays[i].id;
        }
        if (!pick && w.display_count) pick = w.displays[0].id;
        {
            std::lock_guard lock(smu_);
            subscribed_ = pick;
            displays_.clear();
            for (uint32_t i = 0; i < w.display_count; i++) {
                const auto &d = w.displays[i];
                displays_.push_back({d.id, (int)d.x, (int)d.y, (int)d.width, (int)d.height, d.primary != 0});
                if (d.id == pick) {
                    displayW_ = (int)d.width;
                    displayH_ = (int)d.height;
                }
            }
        }
        perms_ = w.permissions;
        {
            std::lock_guard lock(xmu_);
            Session *sp = &s;
            auto say = [this](const std::string &t) { note(t, 8000000); };
            if ((w.permissions & QR_PERM_CLIPBOARD) && !clip_) {
                clip_ = std::make_unique<ClipboardSync>(
                    [sp](uint64_t id, uint64_t format, const std::vector<uint8_t> &data) {
                        qr_bulk b{QR_BULK_CLIPBOARD, id, format, 0};
                        sp->SendBulk(b, data.data(), data.size());
                    },
                    say, "the PC", false);
                // Only what is copied from now on: connecting must not replace what the person at
                // the PC has copied (files they are about to hand over, say).
                clip_->SetEnabled(shareClipboard_);
            }
            if ((w.permissions & QR_PERM_FILES) && !filesOut_) {
                filesOut_ = std::make_unique<FileSender>(s, true, say, false);
                filesIn_ = std::make_unique<FileReceiver>(s, say, false); // closed until asked
            }
        }
        r.type = QR_MSG_SUBSCRIBE;
        r.u.subscribe.display_id = pick;
        r.u.subscribe.codecs = 1u << QR_CODEC_H264;
        s.SendControl(r);
        SetShowRemoteCursor(showRemoteCursor_);
        if (o_.notify) PostMessageW(o_.notify, kMsgPermissions, 0, 0);
        break;
    }
    case QR_MSG_CURSOR: {
        {
            std::lock_guard lock(smu_);
            cursorShape_.assign((const char *)m.u.cursor.shape.p, m.u.cursor.shape.n);
        }
        if (o_.notify) PostMessageW(o_.notify, kMsgCursor, 0, 0);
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
    case QR_MSG_PONG: {
        uint64_t now = NowUs();
        if (m.u.ping.timestamp_us > now) break;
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
    if (h.display_id != subscribed_) return; // the display before a switch, still arriving
    Pending p;
    p.h = h;
    p.data.assign(payload, payload + len);
    p.arrivalUs = NowUs();
    {
        std::lock_guard lock(qmu_);
        if (expected_ >= 0 && (int64_t)h.seq < expected_) return; // already skipped past it
        queue_[h.seq] = std::move(p);
    }
    qcv_.notify_one();
}

void Receiver::OnClosed(Session &, QUIC_STATUS st, uint64_t) {
    closeStatus_ = st;
    connected_ = false;
    finished_ = true;
    qcv_.notify_all();
}

void Receiver::SendPing() {
    if (!connected_ || !session_) return;
    qr_msg m;
    memset(&m, 0, sizeof m);
    m.type = QR_MSG_PING;
    m.u.ping.timestamp_us = NowUs();
    session_->SendControl(m);
}

void Receiver::RequestRedraw() {
    redraw_ = true;
    qcv_.notify_one();
}

void Receiver::requestKeyframe() {
    uint64_t now = NowUs();
    if (!session_ || now - lastKeyReqUs_ < 300000) return;
    lastKeyReqUs_ = now;
    qr_msg m;
    memset(&m, 0, sizeof m);
    m.type = QR_MSG_KEYFRAME_REQUEST;
    m.u.keyframe_request.display_id = subscribed_;
    session_->SendControl(m);
}

int64_t Receiver::offsetUs() {
    if (o_.sameClock) return 0;
    std::lock_guard lock(smu_);
    return offset_;
}

// Decode in sequence order. A frame missing for 500 ms means its stream was lost for good
// (the host reset it, or it never came): skip to the next keyframe, asking for one if needed.
void Receiver::decodeLoop() {
    while (!stop_) {
        Pending f;
        bool have = false;
        {
            std::unique_lock lock(qmu_);
            qcv_.wait_for(lock, std::chrono::milliseconds(50), [&] { return stop_ || redraw_ || !queue_.empty(); });
            if (stop_) break;
            uint64_t now = NowUs();
            if (expected_ < 0) {
                // Start (or restart) at a keyframe; anything before one can't be decoded.
                for (auto it = queue_.begin(); it != queue_.end();) {
                    if (it->second.h.flags & QR_FRAME_KEY) {
                        expected_ = (int64_t)it->first;
                        break;
                    }
                    it = queue_.erase(it);
                }
                if (expected_ < 0 && session_) requestKeyframe();
            }
            if (expected_ >= 0) {
                auto it = queue_.find((uint64_t)expected_);
                if (it != queue_.end()) {
                    f = std::move(it->second);
                    queue_.erase(it);
                    expected_++;
                    gapSinceUs_ = 0;
                    have = true;
                } else if (!queue_.empty()) {
                    if (!gapSinceUs_) gapSinceUs_ = now;
                    if (now - gapSinceUs_ > 500000) {
                        std::lock_guard s(smu_);
                        gaps_++;
                        expected_ = -1; // resync at the next keyframe
                        gapSinceUs_ = 0;
                    }
                }
            }
        }
        if (have) handle(f);
        if (redraw_.exchange(false) && renderer_ && last_.tex) {
            std::string err;
            renderer_->Resize(err);
            if (renderer_->Draw(last_.tex.Get(), last_.slice, lastW_, lastH_, err)) renderer_->Present();
        }
    }
    last_ = DecodedFrame{};
}

void Receiver::handle(Pending &f) {
    if (f.h.display_id != subscribed_) return; // taken off the queue just before a switch
    // Remember the frame's header: a decoder may hand a picture back later than the frame that
    // carried it, and each picture is measured against its own capture time (its ts is its seq).
    Meta &mine = meta_[f.h.seq & 63u];
    mine = {f.h.seq, f.arrivalUs, f.h.capture_us, f.h.flags, f.data.size(), true};
    {
        std::lock_guard lock(smu_);
        if (!firstUs_) firstUs_ = f.arrivalUs;
    }
    std::vector<DecodedFrame> out;
    std::string err;
    if (!decoder_.Decode(f.data.data(), f.data.size(), (int64_t)f.h.seq, out, err)) {
        {
            std::lock_guard lock(smu_);
            decodeErrors_++;
            lastError_ = err;
        }
        std::lock_guard lock(qmu_);
        expected_ = -1;
        return;
    }
    const uint64_t decodedUs = NowUs();
    const int w = (int)f.h.width, h = (int)f.h.height;
    const int64_t off = offsetUs();
    for (auto &d : out) {
        if (renderer_) {
            if (redraw_.exchange(false)) renderer_->Resize(err);
            if (renderer_->Draw(d.tex.Get(), d.slice, w, h, err)) renderer_->Present();
        } else {
            if (!offTarget_) {
                D3D11_TEXTURE2D_DESC td{};
                td.Width = (UINT)w;
                td.Height = (UINT)h;
                td.MipLevels = td.ArraySize = td.SampleDesc.Count = 1;
                td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                td.BindFlags = D3D11_BIND_RENDER_TARGET;
                dev_->CreateTexture2D(&td, nullptr, &offTarget_);
            }
            if (offTarget_) {
                offscreen_.DrawTo(offTarget_.Get(), d.tex.Get(), d.slice, w, h, err);
                ctx_->Flush();
            }
        }
        const uint64_t shownUs = NowUs();
        const Meta &m = meta_[(uint64_t)d.ts & 63u];
        const bool known = m.valid && m.seq == (uint64_t)d.ts;
        const bool fresh = known && !(m.flags & QR_FRAME_REPEAT);
        if (o_.readStamp && fresh) readStamp(d.tex.Get(), d.slice, w, h, (uint64_t)off, m.arrivalUs >= firstUs_ + 1000000);
        if (fresh && !o_.csvPath.empty()) csvLine(m, (int64_t)m.captureUs - off, decodedUs, shownUs);
        std::lock_guard lock(smu_);
        if ((uint64_t)d.ts != f.h.seq) lagged_++;
        if (!fresh) continue;
        const int64_t cap = (int64_t)m.captureUs - off; // the capture time on our clock
        if (!firstPictureUs_) firstPictureUs_ = (int64_t)shownUs - cap;
        // The first second is the host choosing its encoder (it test-encodes each candidate):
        // reported once as the first picture's delay, kept out of the percentiles.
        if (m.arrivalUs < firstUs_ + 1000000) continue;
        arrive_.push_back((int64_t)m.arrivalUs - cap);
        decoded_.push_back((int64_t)decodedUs - cap);
        shown_.push_back((int64_t)shownUs - cap);
        winShown_.push_back((int64_t)shownUs - cap);
    }
    if (!out.empty()) {
        last_ = out.back();
        lastW_ = w;
        lastH_ = h;
    }
    std::lock_guard lock(smu_);
    lastUs_ = f.arrivalUs;
    frames_++;
    bytes_ += f.data.size();
    winFrames_++;
    winBytes_ += f.data.size();
    if (out.empty()) held_++;
    if (f.h.flags & QR_FRAME_KEY) keys_++;
    if (f.h.flags & QR_FRAME_REPEAT) repeats_++;
    width_ = w;
    height_ = h;
}

void Receiver::csvLine(const Meta &m, int64_t cap, uint64_t decodedUs, uint64_t shownUs) {
    if (!csv_) {
        if (fopen_s(&csv_, o_.csvPath.c_str(), "w") != 0 || !csv_) {
            csv_ = nullptr;
            o_.csvPath.clear();
            return;
        }
        fprintf(csv_, "seq,captured_ms,bytes,key,arrived_ms,decoded_ms,drawn_ms\n");
        csvStartUs_ = cap;
    }
    fprintf(csv_, "%llu,%.1f,%llu,%d,%.2f,%.2f,%.2f\n", (unsigned long long)m.seq, (double)(cap - csvStartUs_) / 1000.0,
            (unsigned long long)m.bytes, (m.flags & QR_FRAME_KEY) ? 1 : 0, (double)((int64_t)m.arrivalUs - cap) / 1000.0,
            (double)((int64_t)decodedUs - cap) / 1000.0, (double)((int64_t)shownUs - cap) / 1000.0);
}

// Reads the timestamp barcode from the bottom-left of the decoded picture (where the synthetic
// source draws it): copies that corner's luma to the CPU and decodes it.
void Receiver::readStamp(ID3D11Texture2D *tex, UINT slice, int w, int h, uint64_t offsetHostUs, bool count) {
    const UINT rw = (UINT)std::min(w, 1024) & ~1u, rh = (UINT)std::min(h, 256) & ~1u;
    if (!stampStage_) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = rw;
        td.Height = rh;
        td.MipLevels = td.ArraySize = td.SampleDesc.Count = 1;
        td.Format = DXGI_FORMAT_NV12;
        td.Usage = D3D11_USAGE_STAGING;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(dev_->CreateTexture2D(&td, nullptr, &stampStage_))) return;
    }
    D3D11_TEXTURE2D_DESC sd{};
    tex->GetDesc(&sd);
    D3D11_BOX box{0, (UINT)(h - (int)rh) & ~1u, 0, rw, ((UINT)(h - (int)rh) & ~1u) + rh, 1};
    ctx_->CopySubresourceRegion(stampStage_.Get(), 0, 0, 0, 0, tex, D3D11CalcSubresource(0, slice, sd.MipLevels), &box);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(ctx_->Map(stampStage_.Get(), 0, D3D11_MAP_READ, 0, &m))) return;
    uint32_t value = 0;
    int ok = qr_stamp_read((const uint8_t *)m.pData, (int)rw, (int)rh, (int)m.RowPitch, 1, &stampLoc_, &value);
    ctx_->Unmap(stampStage_.Get(), 0);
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
    std::lock_guard lock(smu_);
    uint64_t now = NowUs();
    if (!winStartUs_) winStartUs_ = now;
    double secs = (double)(now - winStartUs_) / 1e6;
    if (secs >= 1.0) {
        char buf[256];
        snprintf(buf, sizeof buf, "%dx%d  %.0f fps  %.1f Mbit/s  delay %.0f ms (p95 %.0f)  rtt %.0f ms  %s", width_, height_,
                 (double)winFrames_ / secs, (double)winBytes_ * 8 / secs / 1e6, ms(pct(winShown_, 0.5)), ms(pct(winShown_, 0.95)),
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
    std::lock_guard lock(smu_);
    std::string r;
    char buf[320];
    double secs = lastUs_ > firstUs_ ? (double)(lastUs_ - firstUs_) / 1e6 : 0;
    uint64_t fresh = frames_ - repeats_;
    snprintf(buf, sizeof buf, "decoder     %s\n", decoderName_.c_str());
    r += buf;
    r += "percentiles leave out the first second\n";
    snprintf(buf, sizeof buf, "frames      %llu (%llu new pictures, %llu still resends, %llu keyframes), %dx%d\n",
             (unsigned long long)frames_, (unsigned long long)fresh, (unsigned long long)repeats_, (unsigned long long)keys_, width_,
             height_);
    r += buf;
    snprintf(buf, sizeof buf, "rate        %.1f new pictures/s, %.2f Mbit/s\n", secs > 0 ? (double)fresh / secs : 0.0,
             secs > 0 ? (double)bytes_ * 8 / secs / 1e6 : 0.0);
    r += buf;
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
    line(renderer_ ? "on screen" : "drawn", shown_);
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
    snprintf(buf, sizeof buf, "problems    %llu decode errors, %llu gaps skipped%s%s\n", (unsigned long long)decodeErrors_,
             (unsigned long long)gaps_, lastError_.empty() ? "" : ", last: ", lastError_.c_str());
    r += buf;
    return r;
}

} // namespace qr
