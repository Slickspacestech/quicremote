// File transfer for QuicRemote, both ways, the same code on the host and in the viewer.
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// A file goes as FILE_OFFER on the control stream, then 1 MB BULK pieces, each on its own
// stream below video in priority. The sender keeps at most kWindow bytes unacknowledged, so a
// big copy never queues up behind the picture or starves it. The receiver writes pieces at
// their offsets into "<name>.qrpart" and renames it when every byte is there, then answers
// with FILE_RESULT. Folders go as their files, with '/'-separated relative names.
//
// Transfer ids: the viewer's are odd and the host's even, so FILE_CANCEL (either way) names
// exactly one transfer.
//
// actAs: a host running as SYSTEM (the service) passes the signed-in user's token, and every
// file is read and written impersonating that user. The technician then reaches exactly what
// that user could, never SYSTEM's whole disk, and a junction the user plants in Downloads can't
// turn a save into a write anywhere as SYSTEM. Null = this process's own identity.
#pragma once
#include "qr_bulk_pacer.h"
#include "qr_quic.h"

#include <windows.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace qr {

using FileNotify = std::function<void(const std::string &)>;

// Is this transfer id one this side's FileSender made?
inline bool OwnTransferId(uint64_t id, bool viewerSide) { return (id & 1) == (viewerSide ? 1u : 0u); }

class FileSender {
public:
    static constexpr size_t kPiece = 1u << 20;
    static constexpr size_t kWindow = 16u << 20; // unacknowledged bytes when not paced
    // Pace file data by the round trip (BulkPacer). Off = the old fixed 16 MB window (A/B tests).
    static inline std::atomic<bool> Pacing{true};
    static constexpr size_t kMaxFiles = 10000; // in one request

    // The session must outlive this (its destructor joins the thread).
    FileSender(Session &s, bool viewerSide, FileNotify notify, bool log, HANDLE actAs = nullptr);
    ~FileSender();
    FileSender(const FileSender &) = delete;
    FileSender &operator=(const FileSender &) = delete;

    // Files and folders (sent with everything in them). Any thread.
    void Add(std::vector<std::wstring> paths);
    // The host: send the files copied in Explorer on this PC (CF_HDROP). Any thread.
    void AddClipboardFiles();
    // The receiver's answer, and its cancel. Any thread.
    void OnResult(const qr_file_result &r);
    void OnCancel(uint64_t id);
    void CancelAll();
    std::string Status(); // empty when idle

    // Tests: a pause between files, so a file's answer lands before the next one starts.
    std::atomic<int> testGapMs{0};

private:
    struct Item {
        uint64_t id = 0;
        std::wstring path;
        std::string name; // UTF-8, '/'-separated
        uint64_t size = 0;
    };
    void run();
    void expand(const std::vector<std::wstring> &roots, std::vector<Item> &out, std::string &skipped);
    bool sendOne(Item &it);
    void say(const std::string &s);
    std::string finishBatchIfDone(); // under mu_; the summary once the batch is over

    Session &s_;
    bool viewer_, log_;
    FileNotify notify_;
    HANDLE actAs_ = nullptr; // our own duplicate, or null
    std::thread thread_;
    std::mutex mu_;
    std::condition_variable cv_;
    bool stop_ = false;
    std::deque<std::vector<std::wstring>> requests_; // empty vector = the clipboard's files
    std::set<uint64_t> cancelled_;
    std::atomic<bool> cancelAll_{false};
    uint64_t nextId_;
    BulkPacer pacer_; // the sender thread's; kept from file to file
    // The batch being sent, for Status and the summary.
    std::string current_;
    uint64_t curDone_ = 0, curSize_ = 0;
    size_t batchFiles_ = 0, batchSent_ = 0, batchSaved_ = 0, batchFailed_ = 0;
    uint64_t batchBytes_ = 0;
    std::set<uint64_t> awaiting_; // offered, no result yet
    std::string savedWhere_, lastProblem_;
    bool expanding_ = false;
};

class FileReceiver {
public:
    static constexpr size_t kMaxQueued = 256u << 20; // pieces waiting for the disk
    static constexpr size_t kMaxEarly = 64u << 20;   // pieces that beat their offer

    FileReceiver(Session &s, FileNotify notify, bool log, HANDLE actAs = nullptr);
    ~FileReceiver(); // stops, and deletes unfinished parts
    FileReceiver(const FileReceiver &) = delete;
    FileReceiver &operator=(const FileReceiver &) = delete;

    // Accept offers into this folder until untilUs (NowUs clock; ~0 = always). Each accepted
    // offer keeps it open another minute. An empty folder refuses everything.
    void Open(const std::wstring &folder, uint64_t untilUs);
    // From the session's callbacks (msquic threads): queued for the writer thread.
    void OnOffer(const qr_file_offer &o);
    void OnPiece(uint64_t id, uint64_t offset, const uint8_t *p, size_t n);
    void OnCancel(uint64_t id);
    std::string Status(); // empty when idle

    // Exposed for the tests: the relative path's parts made safe, or false to refuse it.
    static bool SafeRelative(const std::string &utf8, std::vector<std::wstring> &parts);

private:
    struct Work {
        enum Kind { Offer, Piece, Cancel, Fail } kind;
        uint64_t id = 0, offset = 0, size = 0;
        std::string name;
        std::vector<uint8_t> data;
    };
    struct Incoming {
        HANDLE file = INVALID_HANDLE_VALUE;
        std::wstring part, final_, folder, leaf;
        std::string name;
        uint64_t size = 0, received = 0;
    };
    void run();
    void offer(Work &w);
    void piece(Work &w);
    void finish(uint64_t id, Incoming &in);
    void drop(uint64_t id, uint64_t status, const std::string &why, bool tellSender, const std::string &name = {});
    void result(uint64_t id, uint64_t status, const std::string &msg);
    void say(const std::string &s);

    Session &s_;
    FileNotify notify_;
    bool log_;
    HANDLE actAs_ = nullptr; // our own duplicate, or null
    bool noIdentity_ = false; // writer thread: impersonation failed, so every offer is refused
    std::thread thread_;
    std::mutex mu_;
    std::condition_variable cv_;
    bool stop_ = false;
    std::deque<Work> queue_;
    size_t queued_ = 0; // bytes in queue_
    std::wstring folder_;
    uint64_t openUntilUs_ = 0;
    // Writer thread only.
    std::map<uint64_t, Incoming> active_;
    std::map<uint64_t, std::vector<Work>> early_;
    size_t earlyBytes_ = 0;
    std::set<uint64_t> dead_; // failed or cancelled: later pieces are dropped
    std::set<std::wstring> reserved_;
    // Status (under mu_).
    std::string current_;
    uint64_t curDone_ = 0, curSize_ = 0;
    size_t saved_ = 0;
};

} // namespace qr
