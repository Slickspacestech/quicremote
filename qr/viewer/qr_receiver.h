// The QuicRemote viewer's session: frames in, decoded and drawn, delay measured.
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Frames arrive on their own QUIC streams, so a later one can finish first; the decode thread
// puts them back in order. Delay is measured against the frame's capture time on the host:
// directly when both run on one PC (sameClock), otherwise through the clock offset estimated
// from PING/PONG (the least-delayed exchange wins, so the error is about half the asymmetry
// of the path). readStamp also reads the timestamp barcode out of each decoded picture, which
// checks the header's capture time against the picture itself.
#pragma once
#include "qr_clipboard.h"
#include "qr_decoder.h"
#include "qr_files.h"
#include "qr_quic.h"
#include "qr_render.h"
#include "qr_stamp.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace qr {

struct ViewerOptions {
    std::string name = "QuicRemote viewer";
    uint64_t displayId = 0; // 0 = the host's primary display
    bool softwareDecode = false;
    bool sameClock = false;
    bool readStamp = false;
    bool headless = false; // draw into an offscreen texture instead of a window
    std::string csvPath;   // one line per picture: when it arrived, decoded and was drawn
    std::vector<uint8_t> grant;    // sent in HELLO; for now the host's control secret
    bool showRemoteCursor = false; // ask the host to draw its pointer into the picture
    HWND notify = nullptr;         // gets kMsgCursor / kMsgPermissions when those change
    bool shareClipboard = true;    // copy and paste both ways, when the host allows it
};

// One of the PC's displays, as WELCOME described it (the PC's pixels, virtual-desktop position).
struct RemoteDisplay {
    uint64_t id = 0;
    int x = 0, y = 0, width = 0, height = 0;
    bool primary = false;
};

// Posted to ViewerOptions::notify.
constexpr UINT kMsgCursor = WM_APP + 2;      // the PC's pointer shape changed
constexpr UINT kMsgPermissions = WM_APP + 3; // the host said what this viewer may do

class Receiver : public SessionHandler {
public:
    // dev: multithread protected, VIDEO_SUPPORT. renderer: window renderer, or null when headless.
    Receiver(const ViewerOptions &o, ID3D11Device *dev, Renderer *renderer);
    ~Receiver() override;
    bool Start(std::string &err); // opens the decoder, starts the decode thread
    void Stop();

    void OnConnected(Session &s) override;
    void OnControl(Session &s, const qr_msg &m) override;
    void OnFrame(Session &s, const qr_frame_header &h, const uint8_t *payload, size_t len) override;
    void OnBulk(Session &s, const qr_bulk &h, const uint8_t *payload, size_t len) override;
    void OnClosed(Session &s, QUIC_STATUS transportStatus, uint64_t appError) override;

    void SendPing();           // every ~250 ms from the owner's thread
    void RequestRedraw();      // after a window resize
    bool Finished() const { return finished_; }
    bool Connected() const { return connected_; }
    QUIC_STATUS CloseStatus() const { return closeStatus_; }
    std::string Title();       // one-line status for the window title
    std::string Report();      // the run's totals and percentiles

    // Input, from the window's thread. The host ignores what it didn't grant; the viewer
    // doesn't send it in the first place.
    uint64_t Permissions() const { return perms_; }
    void Send(const qr_msg &m);
    // What the pointer maps through: the picture's size, and the display it shows (WELCOME's
    // size, in the PC's pixels). False until the first picture.
    bool Geometry(int &pictureW, int &pictureH, uint64_t &displayId, int &displayW, int &displayH);
    void SetShowRemoteCursor(bool show);
    std::vector<RemoteDisplay> Displays(); // the PC's displays, in WELCOME's order
    uint64_t CurrentDisplay() { return subscribed_; }
    bool SwitchDisplay(uint64_t id); // false: already showing it, or there is no such display
    std::string CursorShape(); // a CSS cursor name
    bool TypeText(uint64_t mode, uint64_t intervalMs, const std::string &utf8); // false: not allowed, or busy
    void AbortTyping();
    bool Typing() const { return typing_; }
    std::string Status(); // typing, files, or the last notice; empty when there is nothing to say

    // Clipboard and files, from the window's thread.
    bool CanShareClipboard() const { return (perms_ & QR_PERM_CLIPBOARD) != 0; }
    bool CanTransferFiles() const { return (perms_ & QR_PERM_FILES) != 0; }
    void SetShareClipboard(bool on);
    bool SendFiles(std::vector<std::wstring> paths);  // into the PC's Downloads
    bool GetCopiedFiles(const std::wstring &folder); // what is copied in Explorer on the PC, into folder
    void CancelFiles();
    std::vector<std::string> Notes(); // every status line so far (the last 200), for tests

private:
    struct Pending {
        qr_frame_header h;
        std::vector<uint8_t> data;
        uint64_t arrivalUs;
    };
    void decodeLoop();
    void handle(Pending &f);
    void readStamp(ID3D11Texture2D *tex, UINT slice, int w, int h, uint64_t offsetHostUs, bool count);
    struct Meta;
    void csvLine(const Meta &m, int64_t captureOurClockUs, uint64_t decodedUs, uint64_t shownUs);
    void requestKeyframe();
    void note(const std::string &s, uint64_t forUs); // a status line for the title
    int64_t offsetUs(); // host clock minus ours

    ViewerOptions o_;
    ComPtr<ID3D11Device> dev_;
    ComPtr<ID3D11DeviceContext> ctx_;
    Renderer *renderer_;
    Renderer offscreen_;
    ComPtr<ID3D11Texture2D> offTarget_, stampStage_;
    H264Decoder decoder_;
    std::thread thread_;
    std::atomic<bool> stop_{false}, finished_{false}, connected_{false}, redraw_{false};
    std::atomic<QUIC_STATUS> closeStatus_{0};
    Session *session_ = nullptr;
    std::atomic<uint64_t> subscribed_{0};
    std::vector<RemoteDisplay> displays_; // under smu_

    std::mutex qmu_;
    std::condition_variable qcv_;
    std::map<uint64_t, Pending> queue_; // by seq
    int64_t expected_ = -1;              // next seq to decode; -1 = waiting for a keyframe
    uint64_t lastKeyReqUs_ = 0, gapSinceUs_ = 0;
    struct Meta {
        uint64_t seq = 0, arrivalUs = 0, captureUs = 0, flags = 0, bytes = 0;
        bool valid = false;
    };
    Meta meta_[64]; // recent frames' headers by seq, decode thread only
    DecodedFrame last_;
    int lastW_ = 0, lastH_ = 0;

    std::mutex smu_;
    int64_t offset_ = 0;
    uint64_t offsetRtt_ = ~0ull;
    std::vector<uint64_t> rtts_;
    std::vector<int64_t> arrive_, decoded_, shown_, stamp_; // microseconds
    uint64_t held_ = 0, lagged_ = 0, frames_ = 0, repeats_ = 0, keys_ = 0, bytes_ = 0, decodeErrors_ = 0, gaps_ = 0, stampMisses_ = 0;
    uint64_t firstUs_ = 0, lastUs_ = 0;
    int64_t firstPictureUs_ = 0;
    std::string decoderName_, lastError_;
    int width_ = 0, height_ = 0;
    int displayW_ = 0, displayH_ = 0;   // the subscribed display, from WELCOME
    std::string cursorShape_ = "default";
    std::string status_;
    std::vector<std::string> notes_;
    uint64_t statusUntilUs_ = 0;
    std::atomic<uint64_t> perms_{0};
    std::atomic<bool> typing_{false}, showRemoteCursor_{false}, shareClipboard_{true};
    // Made at WELCOME (when the host allows them), gone at Stop.
    std::mutex xmu_;
    std::unique_ptr<ClipboardSync> clip_;
    std::unique_ptr<FileSender> filesOut_;
    std::unique_ptr<FileReceiver> filesIn_;
    // For the title: the last second.
    uint64_t winStartUs_ = 0, winFrames_ = 0, winBytes_ = 0;
    std::vector<int64_t> winShown_;
    std::string title_;
    qr_stamp_loc stampLoc_{0, 0, 0, 0};
    std::vector<uint8_t> stampBuf_;
    FILE *csv_ = nullptr; // decode thread only
    int64_t csvStartUs_ = -1;
};

} // namespace qr
