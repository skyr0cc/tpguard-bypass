#pragma once

// Reads Roblox Player logs from disk, collects JobIds from "! Joining game" lines,
// and sends roblox:// deep links for them. Same capture method as
// roblox_rejoin_1080p.py (LogTail + JOIN_RE + in_game_status), without any game memory access.
//
// Include <windows.h> and <shellapi.h> before this header; skyro_wtf.cpp does this.

#include <windows.h>
#include <shellapi.h>
#include <objbase.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "job_parse.h"

namespace job_feed {

constexpr size_t kMaxWatchedLogs = 10;          // newest Player logs followed at once
constexpr size_t kMaxCapturedJobs = 80;         // list length cap; oldest entries drop first
constexpr uint64_t kBackfillBytes = 6ull * 1024 * 1024;   // tail read to learn the current job of old logs
constexpr size_t kMaxPartialLine = 64 * 1024;
constexpr DWORD kReadChunk = 1024 * 1024;
constexpr DWORD kPollIntervalMs = 150;
constexpr ULONGLONG kLogRefreshMs = 500;

struct CapturedJob {
    uint64_t seq = 0;
    std::string jobId;
    uint64_t placeId = 0;
    std::string logName;
    SYSTEMTIME seenAt{};
    bool sent = false;         // a deep link has been queued for this job
};

struct ActiveJob {
    std::string logName;   // Player log whose client is in this job now
    std::string jobId;
};

struct FeedStatus {
    bool logFolderFound = false;
    size_t logsWatched = 0;
    std::wstring folder;
    std::string lastMessage;
};

struct LogEvent {
    std::string logName;
    std::string jobId;
    uint64_t placeId = 0;
};

inline std::string WideToUtf8Small(const std::wstring& value) {
    if (value.empty()) return "";
    int needed = WideCharToMultiByte(CP_UTF8, 0, value.c_str(), static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return "";
    std::string result(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, value.c_str(), static_cast<int>(value.size()), &result[0], needed, nullptr, nullptr);
    return result;
}

inline std::wstring RobloxLogFolder() {
    wchar_t local[MAX_PATH] = {};
    DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) return L"";
    return std::wstring(local) + L"\\Roblox\\logs";
}

inline bool FolderExists(const std::wstring& folder) {
    if (folder.empty()) return false;
    DWORD attributes = GetFileAttributesW(folder.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

inline std::string DeepLinkUrl(uint64_t placeId, const std::string& jobId) {
    char buffer[256];
    std::snprintf(buffer, sizeof(buffer),
                  "roblox://experiences/start?placeId=%llu&gameInstanceId=%s",
                  static_cast<unsigned long long>(placeId), jobId.c_str());
    return buffer;
}

// Follows the newest Player logs. Each file keeps its own read offset, partial line and
// the job it is currently in (JOIN seen with no leave after it).
class LogTailer {
public:
    explicit LogTailer(std::wstring folder) : folder_(std::move(folder)) {}

    void Poll(std::vector<LogEvent>& events, FeedStatus& status) {
        const ULONGLONG now = GetTickCount64();
        if (now >= nextRefresh_) {
            Refresh();
            nextRefresh_ = now + kLogRefreshMs;
        }
        status.logFolderFound = FolderExists(folder_);
        status.logsWatched = watched_.size();
        status.folder = folder_;

        for (Watched& w : watched_) ReadNewBytes(w, &events);
    }

    // Every followed log that is currently in a game, with the job it is in.
    std::vector<ActiveJob> ActiveJobs() const {
        std::vector<ActiveJob> out;
        for (const Watched& w : watched_) {
            if (w.inGame) out.push_back(ActiveJob{w.name, w.currentJob});
        }
        return out;
    }

    // Job of the most recently written log that is in a game.
    bool NewestActiveJob(std::string& jobId, uint64_t& placeId) const {
        const Watched* best = nullptr;
        for (const Watched& w : watched_) {
            if (w.inGame && (best == nullptr || w.mtime > best->mtime)) best = &w;
        }
        if (best == nullptr) return false;
        jobId = best->currentJob;
        placeId = best->currentPlace;
        return true;
    }

private:
    struct Watched {
        std::wstring path;
        std::string name;
        ULONGLONG mtime = 0;
        uint64_t offset = 0;
        std::string partial;
        bool inGame = false;
        std::string currentJob;
        uint64_t currentPlace = 0;
    };

    void Refresh() {
        if (!FolderExists(folder_)) {
            watched_.clear();
            return;
        }
        WIN32_FIND_DATAW data{};
        HANDLE find = FindFirstFileW((folder_ + L"\\*Player*.log").c_str(), &data);
        if (find == INVALID_HANDLE_VALUE) {
            watched_.clear();
            return;
        }

        struct Found {
            std::wstring name;
            ULONGLONG mtime;
            uint64_t size;
        };
        std::vector<Found> found;
        do {
            if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            ULONGLONG mtime = (static_cast<ULONGLONG>(data.ftLastWriteTime.dwHighDateTime) << 32) |
                              data.ftLastWriteTime.dwLowDateTime;
            uint64_t size = (static_cast<uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
            found.push_back(Found{data.cFileName, mtime, size});
        } while (FindNextFileW(find, &data));
        FindClose(find);

        std::sort(found.begin(), found.end(), [](const Found& a, const Found& b) { return a.mtime > b.mtime; });
        if (found.size() > kMaxWatchedLogs) found.resize(kMaxWatchedLogs);

        std::vector<Watched> next;
        next.reserve(found.size());
        for (const Found& f : found) {
            Watched* existing = nullptr;
            for (Watched& w : watched_) {
                if (w.path == folder_ + L"\\" + f.name) {
                    existing = &w;
                    break;
                }
            }
            if (existing != nullptr) {
                existing->mtime = f.mtime;
                next.push_back(*existing);
                continue;
            }
            Watched fresh;
            fresh.path = folder_ + L"\\" + f.name;
            fresh.name = WideToUtf8Small(f.name);
            fresh.mtime = f.mtime;
            if (initialScan_) {
                // Logs that already existed: do not replay old JOINs, only learn the current job.
                Backfill(fresh, f.size);
            } else {
                fresh.offset = 0;   // a log created after start is read from its first line
            }
            next.push_back(std::move(fresh));
        }
        watched_ = std::move(next);
        initialScan_ = false;
    }

    void Backfill(Watched& w, uint64_t size) {
        const uint64_t from = size > kBackfillBytes ? size - kBackfillBytes : 0;
        std::string text = ReadRange(w.path, from, size - from);
        std::vector<LogEvent> ignored;
        // Each complete line goes through the same state machine; events are discarded.
        ConsumeText(w, text, ignored, false);
        w.partial.clear();
        w.offset = size;
    }

    void ReadNewBytes(Watched& w, std::vector<LogEvent>* events) {
        HANDLE file = CreateFileW(w.path.c_str(), GENERIC_READ,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) return;

        LARGE_INTEGER size{};
        if (GetFileSizeEx(file, &size)) {
            const uint64_t current = static_cast<uint64_t>(size.QuadPart);
            if (current < w.offset) {         // truncated or replaced
                w.offset = 0;
                w.partial.clear();
            }
            if (current > w.offset) {
                const uint64_t wanted = std::min<uint64_t>(current - w.offset, kReadChunk);
                std::string buffer = ReadRangeHandle(file, w.offset, static_cast<DWORD>(wanted));
                w.offset += buffer.size();
                if (!buffer.empty()) ConsumeText(w, buffer, *events, true);
            }
        }
        CloseHandle(file);
    }

    static std::string ReadRange(const std::wstring& path, uint64_t from, uint64_t length) {
        if (length == 0) return "";
        HANDLE file = CreateFileW(path.c_str(), GENERIC_READ,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) return "";
        std::string out = ReadRangeHandle(file, from, static_cast<DWORD>(std::min<uint64_t>(length, kBackfillBytes)));
        CloseHandle(file);
        return out;
    }

    static std::string ReadRangeHandle(HANDLE file, uint64_t from, DWORD length) {
        LARGE_INTEGER position{};
        position.QuadPart = static_cast<LONGLONG>(from);
        if (!SetFilePointerEx(file, position, nullptr, FILE_BEGIN)) return "";
        std::string buffer(length, '\0');
        DWORD got = 0;
        if (!ReadFile(file, &buffer[0], length, &got, nullptr)) return "";
        buffer.resize(got);
        return buffer;
    }

    void ConsumeText(Watched& w, const std::string& text, std::vector<LogEvent>& events, bool emit) {
        w.partial += text;
        size_t begin = 0;
        for (;;) {
            size_t newline = w.partial.find('\n', begin);
            if (newline == std::string::npos) break;
            std::string line = w.partial.substr(begin, newline - begin);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            begin = newline + 1;
            HandleLine(w, line, events, emit);
        }
        w.partial.erase(0, begin);
        if (w.partial.size() > kMaxPartialLine) w.partial.clear();
    }

    void HandleLine(Watched& w, const std::string& line, std::vector<LogEvent>& events, bool emit) {
        job_parse::JoinEvent join;
        if (job_parse::ParseJoinLine(line, join)) {
            w.inGame = true;
            w.currentJob = join.jobId;
            w.currentPlace = join.placeId;
            if (emit) {
                LogEvent event;
                event.logName = w.name;
                event.jobId = join.jobId;
                event.placeId = join.placeId;
                events.push_back(std::move(event));
            }
            return;
        }
        if (w.inGame && job_parse::IsLeaveLine(line)) w.inGame = false;
    }

    std::wstring folder_;
    std::vector<Watched> watched_;
    bool initialScan_ = true;
    ULONGLONG nextRefresh_ = 0;
};

class JobFeed {
public:
    JobFeed() = default;
    JobFeed(const JobFeed&) = delete;
    JobFeed& operator=(const JobFeed&) = delete;

    void Start() {
        if (running_) return;
        running_ = true;
        stop_ = false;
        watcher_ = std::thread([this] { WatchLoop(); });
        sender_ = std::thread([this] { SendLoop(); });
    }

    void Stop() {
        if (!running_) return;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
        }
        wake_.notify_all();
        if (watcher_.joinable()) watcher_.join();
        if (sender_.joinable()) sender_.join();
        running_ = false;
    }

    ~JobFeed() { Stop(); }

    std::vector<CapturedJob> Jobs() {
        std::lock_guard<std::mutex> lock(mutex_);
        return std::vector<CapturedJob>(jobs_.rbegin(), jobs_.rend());   // newest first
    }

    FeedStatus Status() {
        std::lock_guard<std::mutex> lock(mutex_);
        return status_;
    }

    std::vector<ActiveJob> ActiveJobs() {
        std::lock_guard<std::mutex> lock(mutex_);
        return active_;
    }

    void ClearList() {
        std::lock_guard<std::mutex> lock(mutex_);
        jobs_.clear();
    }

    // Auto-join: deep-link every job captured after auto was armed, once each, skipping
    // jobs a client is already in. Call every frame with the current power/auto state.
    void Tick(bool autoOn, float delaySeconds, int retryCount) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (autoOn && !autoWasOn_) autoFromSeq_ = nextSeq_ - 1;   // only jobs from now on
        autoWasOn_ = autoOn;
        if (!autoOn) return;
        for (CapturedJob& job : jobs_) {
            if (job.sent || job.seq <= autoFromSeq_) continue;
            // Skip only when another client is already in this job. The client whose log
            // printed the JOIN is not a reason to skip: it is the signal to follow.
            if (InOtherClient(job)) continue;
            job.sent = true;
            EnqueueLocked(job.placeId, job.jobId, delaySeconds, retryCount);
        }
    }

    // Manual JOIN button for one row.
    bool JoinJob(uint64_t seq, float delaySeconds, int retryCount) {
        std::lock_guard<std::mutex> lock(mutex_);
        for (CapturedJob& job : jobs_) {
            if (job.seq != seq) continue;
            job.sent = true;
            EnqueueLocked(job.placeId, job.jobId, delaySeconds, retryCount);
            return true;
        }
        return false;
    }

    // REJOIN button: the job the newest active client is in; otherwise the newest captured job.
    bool RejoinCurrent(float delaySeconds, int retryCount) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!rejoinTarget_.empty()) {
            EnqueueLocked(rejoinPlace_, rejoinTarget_, delaySeconds, retryCount);
            return true;
        }
        if (jobs_.empty()) return false;
        const CapturedJob& newest = jobs_.back();
        EnqueueLocked(newest.placeId, newest.jobId, delaySeconds, retryCount);
        return true;
    }

private:
    bool InOtherClient(const CapturedJob& job) const {
        for (const ActiveJob& a : active_) {
            if (a.jobId == job.jobId && a.logName != job.logName) return true;
        }
        return false;
    }

    struct SendRequest {
        uint64_t placeId;
        std::string jobId;
        float delaySeconds;
        int retryCount;
    };

    void EnqueueLocked(uint64_t placeId, const std::string& jobId, float delaySeconds, int retryCount) {
        if (placeId == 0 || jobId.empty()) return;
        sends_.push_back(SendRequest{placeId, jobId, delaySeconds, retryCount});
        wake_.notify_all();
    }

    void WatchLoop() {
        LogTailer tailer(RobloxLogFolder());
        while (true) {
            std::vector<LogEvent> events;
            FeedStatus status;
            tailer.Poll(events, status);

            std::unique_lock<std::mutex> lock(mutex_);
            for (const LogEvent& event : events) {
                SYSTEMTIME now{};
                GetLocalTime(&now);
                CapturedJob* existing = nullptr;
                for (CapturedJob& job : jobs_) {
                    if (job.jobId == event.jobId) {
                        existing = &job;
                        break;
                    }
                }
                if (existing != nullptr) {
                    existing->seq = nextSeq_++;
                    existing->seenAt = now;
                    existing->logName = event.logName;
                    existing->placeId = event.placeId;
                } else {
                    CapturedJob job;
                    job.seq = nextSeq_++;
                    job.jobId = event.jobId;
                    job.placeId = event.placeId;
                    job.logName = event.logName;
                    job.seenAt = now;
                    jobs_.push_back(std::move(job));
                    while (jobs_.size() > kMaxCapturedJobs) jobs_.pop_front();
                }
            }
            status.lastMessage = status_.lastMessage;
            status_ = status;
            active_ = tailer.ActiveJobs();
            if (!tailer.NewestActiveJob(rejoinTarget_, rejoinPlace_)) {
                rejoinTarget_.clear();
                rejoinPlace_ = 0;
            }
            if (wake_.wait_for(lock, std::chrono::milliseconds(kPollIntervalMs), [this] { return stop_; })) return;
        }
    }

    void SendLoop() {
        const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        const bool comReady = SUCCEEDED(com);
        while (true) {
            SendRequest request;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                wake_.wait(lock, [this] { return stop_ || !sends_.empty(); });
                if (stop_) break;
                request = std::move(sends_.front());
                sends_.pop_front();
            }
            Deliver(request);
        }
        if (comReady) CoUninitialize();
    }

    void Deliver(const SendRequest& request) {
        const std::string url = DeepLinkUrl(request.placeId, request.jobId);
        std::wstring wideUrl(url.begin(), url.end());
        const int attempts = std::max(1, request.retryCount);
        const std::string shortJob = request.jobId.size() > 8 ? request.jobId.substr(0, 8) : request.jobId;
        INT_PTR code = 0;
        for (int attempt = 1; attempt <= attempts; ++attempt) {
            code = reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", wideUrl.c_str(), nullptr, nullptr, SW_SHOWNORMAL));
            if (code > 32) {
                SetMessage("Deep link sent for " + shortJob + "... (attempt " + std::to_string(attempt) + ")");
                return;
            }
            SetMessage("Deep link attempt " + std::to_string(attempt) + " failed (code " +
                       std::to_string(static_cast<long long>(code)) + ")");
            std::unique_lock<std::mutex> lock(mutex_);
            const auto wait = std::chrono::milliseconds(static_cast<long long>(std::max(0.01f, request.delaySeconds) * 1000.0f));
            if (wake_.wait_for(lock, wait, [this] { return stop_; })) return;
        }
        SetMessage("Deep link refused for " + shortJob + "... after " + std::to_string(attempts) +
                   (attempts == 1 ? " attempt (code " : " attempts (code ") + std::to_string(static_cast<long long>(code)) + ")");
    }

    void SetMessage(const std::string& message) {
        std::lock_guard<std::mutex> lock(mutex_);
        status_.lastMessage = message;
    }

    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<CapturedJob> jobs_;
    std::deque<SendRequest> sends_;
    std::vector<ActiveJob> active_;
    std::string rejoinTarget_;
    uint64_t rejoinPlace_ = 0;
    FeedStatus status_;
    uint64_t nextSeq_ = 1;
    uint64_t autoFromSeq_ = 0;
    bool autoWasOn_ = false;
    bool stop_ = false;
    bool running_ = false;
    std::thread watcher_;
    std::thread sender_;
};

}  // namespace job_feed
