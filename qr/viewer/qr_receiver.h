// The QuicRemote viewer's session: frames in, decoded and drawn, delay measured.
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Frames arrive on their own QUIC streams, so a later one can finish first; each display's
// decode thread puts them back in order (qr_frame_queue.h, which also says where to restart). Several displays can stream at once (the host's
// QR_FEATURE_DISPLAYS), each with its own decoder and thread. Delay is measured against the
// frame's capture time on the host: directly when both run on one PC (sameClock), otherwise
// through the clock offset estimated from PING/PONG (the least-delayed exchange wins, so the
// error is about half the asymmetry of the path). readStamp also reads the timestamp barcode
// out of each decoded picture, which checks the header's capture time against the picture.
//
// Windowed, decoded pictures go to a PictureSink (the viewer's windows), which draws them and
// reports when each reached the screen (RecordShown). Headless, each display's picture is drawn
// into an offscreen texture on its decode thread.
#pragma once
#include "qr_audio_player.h"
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
    // The displays to show first: their ids, or empty for the host's primary. allDisplays: every
    // display (when the host can stream several), whatever displays says.
    std::vector<uint64_t> displays;
    bool allDisplays = false;
    bool softwareDecode = false;
    int decoderCopy = -1; // H264Decoder::Open's copyOut: 1 on, 0 off, -1 for Qualcomm GPUs
    bool h264Ffmpeg = false; // H.264 through FFmpeg's decoder instead of Media Foundation's (--decoder ffmpeg)
    bool hevc = true;        // offer HEVC when FFmpeg is here and the GPU decodes it (--no-hevc)
    bool sameClock = false;
    bool readStamp = false;
    std::string csvPath;   // one line per picture: when it arrived, decoded and was drawn
    std::string psnrDir;   // tests: compare pictures with the host's --dump-y copies here (qr_ycmp.h)
    std::vector<uint8_t> grant;    // sent in HELLO; for now the host's control secret
    bool showRemoteCursor = false; // ask the host to draw its pointer into the picture
    HWND notify = nullptr;         // gets kMsgCursor / kMsgPermissions when those change
    bool shareClipboard = true;    // copy and paste both ways, when the host allows it
    bool sound = false;            // ask for the PC's sound at WELCOME (a reconnect keeps the choice)
    bool soundToSpeaker = true;    // false: decode and count, play nothing (headless tests)
    bool privacy = false;          // ask for privacy mode at WELCOME (a reconnect keeps the choice)
    bool luma = false;             // headless: print each display's picture brightness about once a second (tests)
    bool corruptionCheck = true;   // drop pictures the decoder concealed damage in, and resync at a keyframe
    uint64_t caps = 0;             // HELLO caps (QR_CAP_PATH: a direct path of a session this viewer is in)
    bool parked = false;           // start as the standby: WELCOME starts nothing until Resume
};

// What a connection that takes over a session carries on with: the displays shown and the
// choices made so far (Receiver::Resume).
struct CarryOn {
    std::vector<uint64_t> displays;
    bool sound = false, privacy = false, showRemoteCursor = false, shareClipboard = true;
};

// One of the PC's displays, as WELCOME described it (the PC's pixels, virtual-desktop position).
struct RemoteDisplay {
    uint64_t id = 0;
    int x = 0, y = 0, width = 0, height = 0;
    bool primary = false;
};

// Posted to ViewerOptions::notify.
constexpr UINT kMsgCursor = WM_APP + 2;      // the PC's pointer shape changed
constexpr UINT kMsgPermissions = WM_APP + 3; // WELCOME arrived: what this viewer may do, the displays
constexpr UINT kMsgDisplays = WM_APP + 4;    // the PC's displays changed (plugged in, removed, resized)
constexpr UINT kMsgSound = WM_APP + 5;       // the PC's sound went on or off (AUDIO_STATE)
constexpr UINT kMsgPrivacy = WM_APP + 6;     // privacy mode went on or off (PRIVACY_STATE)

// A decoded picture of one display, with what its delay is measured from.
struct Picture {
    uint64_t displayId = 0;
    DecodedFrame frame; // holds the decoder's surface while held: keep only the latest
    int width = 0, height = 0;
    uint64_t seq = 0, captureUs = 0, arrivalUs = 0, decodedUs = 0, flags = 0, bytes = 0;
    bool known = false; // the header was found (captureUs etc. are valid)
};

class PictureSink {
public:
    virtual ~PictureSink() = default;
    // A display's newest picture, from its decode thread. Return quickly.
    virtual void OnPicture(const Picture &p) = 0;
    // The display is no longer streamed: drop its picture.
    virtual void Forget(uint64_t displayId) = 0;
};

class Receiver : public SessionHandler {
public:
    // dev: multithread protected, VIDEO_SUPPORT. sink: the windows, or null for headless.
    Receiver(const ViewerOptions &o, ID3D11Device *dev, PictureSink *sink);
    ~Receiver() override;
    bool Start(std::string &err); // checks a decoder opens
    void Stop();                  // stops every display's thread; the sink has forgotten them all after

    void OnConnected(Session &s) override;
    void OnControl(Session &s, const qr_msg &m) override;
    void OnFrame(Session &s, const qr_frame_header &h, const uint8_t *payload, size_t len) override;
    void OnBulk(Session &s, const qr_bulk &h, const uint8_t *payload, size_t len) override;
    void OnDatagram(Session &s, const uint8_t *data, size_t len) override;
    void OnClosed(Session &s, QUIC_STATUS transportStatus, uint64_t appError) override;

    // Every ~250 ms from the owner's thread. Headless, it also follows a change of the PC's
    // displays (a window's viewer does that in its layout, on kMsgDisplays).
    void SendPing();
    bool Finished() const { return finished_; }
    bool Connected() const { return connected_; }
    bool Welcomed() const { return perms_ != 0; } // the PC let this connection in

    // A session on two connections (a direct path beside the relayed one): the one that doesn't
    // carry it is parked. Park stops its pictures (the windows keep the last one until the
    // other connection's come), its sound and its clipboard; files under way go on. Resume
    // subscribes here and carries on as `c` says. Both from the owner's thread.
    void Park();
    void Resume(const CarryOn &c);
    bool Parked() const { return parked_; }
    CarryOn State(); // what Resume needs to carry on from here
    uint64_t LastPongUs() const { return lastPongUs_; } // NowUs of the last PONG, 0 before one
    // PATHS from the PC (answers to the viewer's), oldest first; taken by the owner's thread.
    std::vector<qr_paths> TakePaths();
    QUIC_STATUS CloseStatus() const { return closeStatus_; }
    // QR_ERR_GRANT or QR_ERR_DENIED once the PC refused the session (its ERROR, or the close
    // that follows it), else 0; RefusedWhy is the PC's reason when its ERROR arrived.
    uint64_t Refused() const { return refused_; }
    std::string RefusedWhy();
    std::string Title();  // one-line status for the window title
    std::string Report(); // the run's totals and percentiles
    // From the sink, after the picture reached the screen (not for pictures replaced before).
    void RecordShown(const Picture &p, uint64_t shownUs);
    void RecordReplaced(); // a picture the sink never drew: a newer one came first
    // A picture failed to draw (err from the renderer): recorded, and copy-out turned off.
    void DrawFailed(const std::string &err);
    // The connection's transport counters; false when not connected.
    bool Link(LinkStats &out);

    // Input, from the window's thread. The host ignores what it didn't grant; the viewer
    // doesn't send it in the first place.
    uint64_t Permissions() const { return perms_; }
    void Send(const qr_msg &m);
    // The first display shown that has a picture: its id and size (WELCOME's, the PC's pixels).
    bool Geometry(uint64_t &displayId, int &displayW, int &displayH);
    void SetShowRemoteCursor(bool show);
    std::vector<RemoteDisplay> Displays(); // the PC's displays, in WELCOME's order
    bool MultiDisplay() const { return (features_ & QR_FEATURE_DISPLAYS) != 0; }
    std::vector<uint64_t> Shown();          // the displays streaming now, the first one first
    uint64_t CurrentDisplay();              // the first of them, 0 before WELCOME
    // Stream these displays (the first is the main one). Only the first, if the host can't
    // stream several. False: nothing changed (already showing them, or no such display).
    bool Show(std::vector<uint64_t> ids);
    bool SwitchDisplay(uint64_t id) { return Show({id}); }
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

    // The PC's sound: off unless asked for. CanHearSound: the host offers it and allows it here.
    bool CanHearSound() const { return (perms_ & QR_PERM_AUDIO) && (features_ & QR_FEATURE_AUDIO); }
    bool SoundOn() const { return soundOn_; }
    void SetSound(bool on);

    // Privacy mode: off unless asked for. CanUsePrivacy: the host offers it and allows it here.
    // PrivacyOn: the host said it is on (PRIVACY_STATE).
    bool CanUsePrivacy() const { return (perms_ & QR_PERM_PRIVACY) && (features_ & QR_FEATURE_PRIVACY); }
    bool PrivacyOn() const { return privacyOn_; }
    void SetPrivacy(bool on);

private:
    struct Pending; // a frame waiting for its turn to be decoded
    struct Stream;  // one display: its thread, queue and decode state
    std::shared_ptr<Stream> streamFor(uint64_t displayId);
    bool showLocked(std::vector<uint64_t> ids, std::vector<qr_msg> &msgs, std::vector<std::shared_ptr<Stream>> &dropped);
    void stopStreams(std::vector<std::shared_ptr<Stream>> &dropped, bool forget = true);
    void makeClipboard(Session &s); // under xmu_
    void streamThread(std::shared_ptr<Stream> st);
    void decodeLoop(Stream &st);
    void handle(Stream &st, std::unique_ptr<VideoDecoder> &decoder, Pending &f);
    std::unique_ptr<VideoDecoder> openDecoder(int codec, std::string &err);
    void readStamp(Stream &st, ID3D11Texture2D *tex, UINT slice, int w, int h, uint64_t offsetHostUs, bool count);
    void readLuma(Stream &st, ID3D11Texture2D *tex, UINT slice, int w, int h);
    void checkPsnr(Stream &st, ID3D11Texture2D *tex, UINT slice, int w, int h, const Picture &p);
    void csvLine(const Picture &p, int64_t captureOurClockUs, uint64_t shownUs);
    void requestKeyframe(Stream &st);
    void note(const std::string &s, uint64_t forUs); // a status line for the title
    int64_t offsetUs();                              // host clock minus ours

    ViewerOptions o_;
    ComPtr<ID3D11Device> dev_;
    ComPtr<ID3D11DeviceContext> ctx_;
    PictureSink *sink_;
    std::atomic<bool> stop_{false}, finished_{false}, connected_{false};
    std::atomic<QUIC_STATUS> closeStatus_{0};
    std::atomic<uint64_t> refused_{0};
    Session *session_ = nullptr;
    std::atomic<uint64_t> features_{0};
    std::atomic<bool> displaysChanged_{false}; // DISPLAYS came; headless: reconcile in SendPing
    std::atomic<bool> parked_{false};
    std::atomic<uint64_t> lastPongUs_{0};
    std::vector<qr_paths> pathsIn_; // under smu_

    // The displays streaming, in the order Show gave (under stmu_). A stream's thread is joined
    // outside the lock: OnFrame holds a reference while it queues.
    std::mutex stmu_;
    std::vector<std::shared_ptr<Stream>> streams_;
    std::atomic<int> streamCount_{0};
    std::vector<RemoteDisplay> displays_; // under smu_

    std::mutex smu_;
    int64_t offset_ = 0;
    uint64_t offsetRtt_ = ~0ull;
    std::vector<uint64_t> rtts_;
    std::vector<int64_t> arrive_, decoded_, shown_, stamp_; // microseconds
    uint64_t held_ = 0, lagged_ = 0, frames_ = 0, repeats_ = 0, keys_ = 0, bytes_ = 0, decodeErrors_ = 0, stampMisses_ = 0;
    uint64_t concealed_ = 0;                                                // pictures the decoder flagged
    uint64_t jumps_ = 0, sheds_ = 0, skipped_ = 0, stale_ = 0, restarts_ = 0; // every display's FrameQueue
    uint64_t replaced_ = 0, keyRequests_ = 0;
    // --psnr: each compared picture's PSNR (dB), new pictures and still resends apart.
    std::vector<double> psnrNew_, psnrRepeat_;
    uint64_t psnrSizeMismatch_ = 0, psnrKept_ = 0;
    std::map<uint64_t, uint64_t> framesBy_; // per display
    uint64_t firstUs_ = 0, lastUs_ = 0;
    int64_t firstPictureUs_ = 0;
    std::string decoderName_, lastError_, refusedWhy_;
    // Set by Start, before any session: what SUBSCRIBE offers, and why HEVC isn't in it.
    uint64_t codecs_ = 1u << QR_CODEC_H264;
    bool h264Ffmpeg_ = false;
    std::string hevcWhy_;
    std::atomic<bool> drawFailed_{false};
    uint64_t drawErrors_ = 0;
    int width_ = 0, height_ = 0; // the last picture's size (any display), for the title
    int reducedPct_ = 100;       // that picture's width in percent of its display's (qr_ladder.h), for the title
    uint64_t reduced_ = 0;       // new pictures smaller than their display
    int smallestPct_ = 100;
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
    std::unique_ptr<AudioPlayer> player_; // while the sound is on
    std::atomic<bool> soundOn_{false};
    std::atomic<bool> privacyOn_{false};
    AudioPlayStats soundTotals_; // the last player's, for Report
    bool soundUsed_ = false;
    // For the title: the last second.
    uint64_t winStartUs_ = 0, winFrames_ = 0, winBytes_ = 0;
    std::vector<int64_t> winShown_;
    std::string title_;
    std::mutex csvmu_;
    FILE *csv_ = nullptr;
    int64_t csvStartUs_ = -1;
};

} // namespace qr
