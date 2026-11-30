#pragma once

// Reads Roblox Player logs from disk, tracks every running Roblox client process, and
// sends roblox:// deep links for the JobIds it captures. No game memory is read.
//
// Capture rules:
//   - A log created after the feed started is read from its first byte: its JOINs are new.
//   - A log that already existed is followed from the end. Its current job is learned
//     from the tail of the file, but none of its old JOINs are listed.
//   - Each log keeps its read position for as long as the file exists, so a log that
//     leaves and re-enters the watch window never replays old JOINs.
//   - A client counts as in game only while its Roblox process is running and its own log
//     (matched by the start time in the file name) has a JOIN with no leave after it.
//
// Include <windows.h> and <shellapi.h> before this header; skyro_wtf.cpp does this.

#include <windows.h>
#include <shellapi.h>
#include <objbase.h>
#include <tlhelp32.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "job_parse.h"
#include "log_state.h"

namespace job_feed {

constexpr size_t kMaxCapturedJobs = 80;                    // list length cap; oldest entries drop first
constexpr uint64_t kBackfillBytes = 6ull * 1024 * 1024;    // tail read to learn the state of an existing log
constexpr size_t kBackfillFiles = 10;                      // existing logs read that way (newest first)
constexpr size_t kHotLogs = 24;                            // newest logs read on every poll
constexpr DWORD kReadChunk = 1024 * 1024;
constexpr DWORD kPollIntervalMs = 100;
constexpr ULONGLONG kListRefreshMs = 500;                  // folder listing
constexpr ULONGLONG kFullSweepMs = 1000;                   // every log is read this often
constexpr ULONGLONG kClientScanMs = 2000;                  // Roblox process scan
constexpr int64_t kClientLogMatchSeconds = 300;            // client process start vs. its log name time
constexpr int64_t kClientStartingSeconds = 60;             // a client this young may not have its log yet
constexpr int64_t kFileTimeToUnixSeconds = 11644473600ll; // 1601-01-01 to 1970-01-01 in seconds

enum class ClientState { Starting, NoLog, Menu, InGame };

struct CapturedJob {
    uint64_t seq = 0;
    std::string jobId;
    uint64_t placeId = 0;
    std::string logName;
    SYSTEMTIME seenAt{};
    bool sent = false;         // a deep link has been queued for this job
};

struct ClientInfo {
    DWORD pid = 0;
    ClientState state = ClientState::Starting;
    std::string logName;       // Player log matched to this process; empty when none
    std::string jobId;         // set when InGame
    uint64_t placeId = 0;      // set when InGame
    ULONGLONG joinedTick = 0;  // GetTickCount64 when the current JOIN was seen
    bool joinSeenLive = false; // false when the JOIN was already in the log at GUI start
    uint64_t logWriteTicks = 0;
};

struct ActiveJob {
    std::string logName;   // Player log whose client is in this job now
    std::string jobId;
};

struct FeedStatus {
    bool ready = false;            // first log listing and first client scan are done
    bool logFolderFound = false;
    size_t logsWatched = 0;        // Player logs tracked
    size_t clientsRunning = 0;     // Roblox client processes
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

inline uint64_t FileTimeTicks(const FILETIME& value) {
    return (static_cast<uint64_t>(value.dwHighDateTime) << 32) | value.dwLowDateTime;
}

// FILETIME ticks (100 ns since 1601, UTC) to Unix seconds.
inline int64_t TicksToUnix(uint64_t ticks) {
    return static_cast<int64_t>(ticks / 10000000ull) - kFileTimeToUnixSeconds;
}

inline int64_t NowUnix() {
    return static_cast<int64_t>(std::time(nullptr));
}

inline wchar_t LowerAscii(wchar_t c) {
    return (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c + (L'a' - L'A')) : c;
}

// Roblox player client: RobloxPlayerBeta.exe and similar. The Python reference matches any
// window whose exe starts with "roblox"; this is narrowed to the player, and launcher,
// installer and crash-handler helpers are excluded so they are not counted as clients.
inline bool IsClientExe(const wchar_t* exe) {
    std::wstring name;
    for (const wchar_t* p = exe; *p != L'\0'; ++p) name.push_back(LowerAscii(*p));
    const std::wstring prefix = L"robloxplayer";
    const std::wstring suffix = L".exe";
    if (name.size() <= prefix.size() + suffix.size()) return false;
    if (name.compare(0, prefix.size(), prefix) != 0) return false;
    if (name.compare(name.size() - suffix.size(), suffix.size(), suffix) != 0) return false;
    for (const wchar_t* helper : {L"launcher", L"installer", L"crash"}) {
        if (name.find(helper) != std::wstring::npos) return false;
    }
    return true;
}

inline bool ProcessStartUnix(DWORD pid, int64_t& unixSeconds) {
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (process == nullptr) return false;
    FILETIME created{};
    FILETIME exited{};
    FILETIME kernel{};
    FILETIME user{};
    const BOOL ok = GetProcessTimes(process, &created, &exited, &kernel, &user);
    CloseHandle(process);
    if (!ok) return false;
    unixSeconds = TicksToUnix(FileTimeTicks(created));
    return true;
}

// Follows every Player log in the folder and every running Roblox client. Each log keeps its
// own read position and its own in-game state.
class LogTailer {
public:
    explicit LogTailer(std::wstring folder) : folder_(std::move(folder)), startUnix_(NowUnix()) {}

    // Reads new text from the logs. Call every poll interval.
    void Poll(std::vector<LogEvent>& events, FeedStatus& status) {
        const ULONGLONG now = GetTickCount64();
        if (now >= nextList_) {
            ListLogs(now);
            nextList_ = now + kListRefreshMs;
        }
        const bool sweep = now >= nextSweep_;
        if (sweep) nextSweep_ = now + kFullSweepMs;

        for (auto& entry : logs_) {
            Tracked& tracked = entry.second;
            if (sweep || tracked.hot || tracked.log.inGame) ReadNewBytes(tracked, now, events);
        }

        status.logFolderFound = FolderExists(folder_);
        status.logsWatched = logs_.size();
        status.folder = folder_;
    }

    // Matches each running Roblox client to its Player log and reads that log's state.
    void ScanClients() {
        std::vector<std::pair<DWORD, int64_t>> processes;
        for (DWORD pid : RunningClientPids()) {
            int64_t started = 0;
            if (ProcessStartUnix(pid, started)) processes.emplace_back(pid, started);
        }
        std::sort(processes.begin(), processes.end(),
                  [](const std::pair<DWORD, int64_t>& a, const std::pair<DWORD, int64_t>& b) { return a.second < b.second; });

        std::vector<const Tracked*> named;
        std::vector<int64_t> times;
        for (const auto& entry : logs_) {
            if (!entry.second.hasNameTime) continue;
            named.push_back(&entry.second);
            times.push_back(entry.second.nameUnix);
        }
        std::vector<bool> usable(named.size(), true);
        const int64_t nowSeconds = NowUnix();

        std::vector<ClientInfo> clients;
        clients.reserve(processes.size());
        for (const auto& process : processes) {
            ClientInfo client;
            client.pid = process.first;
            const int best = log_state::ClosestIndex(process.second, times, usable, kClientLogMatchSeconds);
            if (best >= 0) {
                usable[static_cast<size_t>(best)] = false;
                const Tracked& tracked = *named[static_cast<size_t>(best)];
                client.logName = tracked.name;
                client.logWriteTicks = tracked.mtime;
                if (tracked.log.inGame) {
                    client.state = ClientState::InGame;
                    client.jobId = tracked.log.currentJob;
                    client.placeId = tracked.log.currentPlace;
                    client.joinedTick = tracked.log.joinedAtMs;
                    client.joinSeenLive = tracked.log.joinSeenLive;
                } else {
                    client.state = ClientState::Menu;
                }
            } else {
                client.state = nowSeconds - process.second < kClientStartingSeconds ? ClientState::Starting : ClientState::NoLog;
            }
            clients.push_back(std::move(client));
        }
        clients_ = std::move(clients);
        scanned_ = true;
    }

    // True after the first folder listing and the first client scan.
    bool Ready() const { return listed_ && scanned_; }

    std::vector<ClientInfo> Clients() const { return clients_; }

    // The log of the newest client that is in a game: its current job. Only a JOIN seen after
    // the feed started counts, so REJOIN never targets a job that was already open before.
    bool NewestActiveClient(std::string& jobId, uint64_t& placeId) const {
        const ClientInfo* best = nullptr;
        for (const ClientInfo& client : clients_) {
            if (client.state != ClientState::InGame || !client.joinSeenLive) continue;
            if (best == nullptr || client.logWriteTicks > best->logWriteTicks) best = &client;
        }
        if (best == nullptr) return false;
        jobId = best->jobId;
        placeId = best->placeId;
        return true;
    }

private:
    struct Listing {
        std::wstring name;
        uint64_t mtime = 0;
        uint64_t created = 0;
    };

    struct Tracked {
        std::wstring path;
        std::string name;
        uint64_t mtime = 0;
        bool hasNameTime = false;
        int64_t nameUnix = 0;
        bool hot = false;          // among the newest logs; read on every poll
        log_state::LogFile log;
    };

    static HANDLE OpenLog(const std::wstring& path) {
        return CreateFileW(path.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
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

    static std::vector<DWORD> RunningClientPids() {
        std::vector<DWORD> pids;
        HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snapshot == INVALID_HANDLE_VALUE) return pids;
        PROCESSENTRY32W entry{};
        entry.dwSize = sizeof(entry);
        if (Process32FirstW(snapshot, &entry)) {
            do {
                if (IsClientExe(entry.szExeFile)) pids.push_back(entry.th32ProcessID);
            } while (Process32NextW(snapshot, &entry));
        }
        CloseHandle(snapshot);
        return pids;
    }

    // Lists the Player logs, adds the new ones, forgets the deleted ones, and marks the hot set.
    void ListLogs(ULONGLONG now) {
        if (!FolderExists(folder_)) {
            listed_ = true;                   // checked: nothing to read yet; keep what is known
            return;
        }

        WIN32_FIND_DATAW data{};
        HANDLE find = FindFirstFileW((folder_ + L"\\*Player*.log").c_str(), &data);
        if (find == INVALID_HANDLE_VALUE) {
            const DWORD error = GetLastError();
            if (error == ERROR_FILE_NOT_FOUND || error == ERROR_NO_MORE_FILES) logs_.clear();
            listed_ = true;
            return;
        }
        std::vector<Listing> listing;
        do {
            if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            Listing item;
            item.name = data.cFileName;
            item.mtime = FileTimeTicks(data.ftLastWriteTime);
            item.created = FileTimeTicks(data.ftCreationTime);
            listing.push_back(std::move(item));
        } while (FindNextFileW(find, &data));
        FindClose(find);
        listed_ = true;

        std::set<std::wstring> present;
        std::vector<const Listing*> fresh;
        for (const Listing& item : listing) {
            present.insert(item.name);
            auto found = logs_.find(item.name);
            if (found == logs_.end()) {
                fresh.push_back(&item);
            } else {
                found->second.mtime = item.mtime;   // keeps the read position
            }
        }
        for (auto it = logs_.begin(); it != logs_.end();) {
            if (present.count(it->first) == 0) {
                it = logs_.erase(it);
            } else {
                ++it;
            }
        }

        // Newest first, so the existing logs that get a tail read are the newest ones.
        std::sort(fresh.begin(), fresh.end(), [](const Listing* a, const Listing* b) { return a->mtime > b->mtime; });
        size_t backfilled = 0;
        for (const Listing* item : fresh) {
            Tracked tracked;
            tracked.path = folder_ + L"\\" + item->name;
            tracked.name = WideToUtf8Small(item->name);
            tracked.mtime = item->mtime;
            tracked.hasNameTime = job_parse::ParseLogStartUnix(tracked.name, tracked.nameUnix);

            const bool createdAfterStart = log_state::CreatedAfterStart(
                tracked.hasNameTime, tracked.nameUnix, TicksToUnix(item->created), startUnix_);
            if (createdAfterStart) {
                tracked.log.offset = 0;                  // a client started after the feed: all of it is new
            } else {
                const bool readTail = backfilled < kBackfillFiles;
                if (!SeedExisting(tracked, readTail, now)) continue;   // cannot open now; retried next listing
                if (readTail) ++backfilled;
            }
            logs_.emplace(item->name, std::move(tracked));
        }

        std::vector<Tracked*> byMtime;
        byMtime.reserve(logs_.size());
        for (auto& entry : logs_) {
            entry.second.hot = false;
            byMtime.push_back(&entry.second);
        }
        std::sort(byMtime.begin(), byMtime.end(), [](const Tracked* a, const Tracked* b) { return a->mtime > b->mtime; });
        for (size_t i = 0; i < byMtime.size() && i < kHotLogs; ++i) byMtime[i]->hot = true;
    }

    // Starts following an existing log at its current end. With readTail, the tail is read
    // first so the in-game state of that client is known. Emits nothing.
    bool SeedExisting(Tracked& tracked, bool readTail, ULONGLONG now) {
        HANDLE file = OpenLog(tracked.path);
        if (file == INVALID_HANDLE_VALUE) return false;
        LARGE_INTEGER size{};
        const bool ok = GetFileSizeEx(file, &size) != FALSE;
        if (ok) {
            const uint64_t total = static_cast<uint64_t>(size.QuadPart);
            bool learned = false;
            if (readTail) {
                const uint64_t from = total > kBackfillBytes ? total - kBackfillBytes : 0;
                const DWORD length = static_cast<DWORD>(total - from);
                const std::string tail = ReadRangeHandle(file, from, length);
                if (tail.size() == length) {
                    tracked.log.Backfill(tail, from, total, now);
                    learned = true;
                }
            }
            if (!learned) tracked.log.offset = total;   // old and not learned: follow only what comes next
        }
        CloseHandle(file);
        return ok;
    }

    // Reads whatever was appended since the last read. Emits JOINs found in new text.
    void ReadNewBytes(Tracked& tracked, ULONGLONG now, std::vector<LogEvent>& events) {
        HANDLE file = OpenLog(tracked.path);
        if (file == INVALID_HANDLE_VALUE) return;

        LARGE_INTEGER size{};
        if (GetFileSizeEx(file, &size)) {
            const uint64_t current = static_cast<uint64_t>(size.QuadPart);
            if (current < tracked.log.offset) tracked.log.Reset();   // rewritten: everything in it is new
            if (current > tracked.log.offset) {
                const DWORD wanted = static_cast<DWORD>(std::min<uint64_t>(current - tracked.log.offset, kReadChunk));
                const std::string text = ReadRangeHandle(file, tracked.log.offset, wanted);
                if (!text.empty()) {
                    tracked.log.offset += text.size();
                    std::vector<job_parse::JoinEvent> joins;
                    tracked.log.Consume(text, true, now, &joins);
                    for (const job_parse::JoinEvent& join : joins) {
                        events.push_back(LogEvent{tracked.name, join.jobId, join.placeId});
                    }
                }
            }
        }
        CloseHandle(file);
    }

    std::wstring folder_;
    int64_t startUnix_ = 0;
    std::map<std::wstring, Tracked> logs_;
    std::vector<ClientInfo> clients_;
    bool listed_ = false;
    bool scanned_ = false;
    ULONGLONG nextList_ = 0;
    ULONGLONG nextSweep_ = 0;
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

    std::vector<ClientInfo> Clients() {
        std::lock_guard<std::mutex> lock(mutex_);
        return clients_;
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

    // REJOIN button: the job the newest in-game client is in; otherwise the newest captured job.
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

    // A JOIN for a job already in the list moves that row to the top and keeps its sent flag.
    void AddOrRefreshJobLocked(const LogEvent& event) {
        SYSTEMTIME now{};
        GetLocalTime(&now);
        auto existing = std::find_if(jobs_.begin(), jobs_.end(),
                                     [&event](const CapturedJob& job) { return job.jobId == event.jobId; });
        CapturedJob job;
        if (existing != jobs_.end()) {
            job = std::move(*existing);
            jobs_.erase(existing);
        } else {
            job.jobId = event.jobId;
        }
        job.seq = nextSeq_++;
        job.placeId = event.placeId;
        job.logName = event.logName;
        job.seenAt = now;
        jobs_.push_back(std::move(job));
        while (jobs_.size() > kMaxCapturedJobs) jobs_.pop_front();
    }

    void WatchLoop() {
        LogTailer tailer(RobloxLogFolder());
        ULONGLONG nextClients = 0;
        while (true) {
            std::vector<LogEvent> events;
            FeedStatus status;
            tailer.Poll(events, status);

            const ULONGLONG now = GetTickCount64();
            if (now >= nextClients) {
                tailer.ScanClients();
                nextClients = now + kClientScanMs;
            }
            std::vector<ClientInfo> clients = tailer.Clients();
            std::string rejoinJob;
            uint64_t rejoinPlace = 0;
            const bool hasRejoin = tailer.NewestActiveClient(rejoinJob, rejoinPlace);

            std::unique_lock<std::mutex> lock(mutex_);
            for (const LogEvent& event : events) AddOrRefreshJobLocked(event);

            status.lastMessage = status_.lastMessage;
            status.ready = tailer.Ready();
            status.clientsRunning = clients.size();   // one entry per running Roblox client process
            status_ = status;

            clients_ = clients;
            active_.clear();
            for (const ClientInfo& client : clients) {
                if (client.state == ClientState::InGame) active_.push_back(ActiveJob{client.logName, client.jobId});
            }
            rejoinTarget_ = hasRejoin ? rejoinJob : std::string();
            rejoinPlace_ = hasRejoin ? rejoinPlace : 0;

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
    std::vector<ClientInfo> clients_;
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
