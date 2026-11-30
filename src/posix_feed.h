#pragma once

// macOS and Linux version of the log tailer and Roblox client scan. Same rules as
// job_feed.h (Windows):
//   - A log whose name time is after the feed started is read from its first byte.
//   - Any other log is followed from its end. Its current job is learned from the tail,
//     but nothing already in the file is ever emitted.
//   - Each log keeps its read position while the file exists.
//   - A client is IN GAME only while its Roblox process runs and its own log has a JOIN
//     with no leave after it. The process is matched to its log by start time.

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <time.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#if defined(__APPLE__)
#include <cstdio>
#endif

#include "job_parse.h"
#include "log_state.h"

namespace posix_feed {

constexpr uint64_t kBackfillBytes = 6ull * 1024 * 1024;   // tail read to learn the state of an existing log
constexpr size_t kBackfillFiles = 10;                     // existing logs read that way (newest first)
constexpr size_t kHotLogs = 24;                           // newest logs read on every poll
constexpr size_t kReadChunk = 1024 * 1024;
constexpr uint64_t kListRefreshMs = 500;
constexpr uint64_t kFullSweepMs = 1000;
constexpr uint64_t kClientScanMs = 2000;
constexpr int64_t kClientLogMatchSeconds = 300;           // client process start vs. its log name time
constexpr int64_t kClientStartingSeconds = 60;            // a client this young may not have its log yet

enum class ClientState { Starting, NoLog, Menu, InGame };

struct LogEvent {
    std::string logName;
    std::string jobId;
    uint64_t placeId = 0;
};

struct ClientInfo {
    long pid = 0;
    ClientState state = ClientState::Starting;
    std::string logName;        // Player log matched to this process; empty when none
    std::string jobId;          // set when InGame
    uint64_t placeId = 0;       // set when InGame
    uint64_t joinedMs = 0;      // monotonic ms when the current JOIN was seen
    bool joinSeenLive = false;  // false when the JOIN was already in the log at start
    int64_t logWriteNs = 0;     // last write time of the matched log
};

inline uint64_t MonotonicMs() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000ull + static_cast<uint64_t>(ts.tv_nsec) / 1000000ull;
}

inline int64_t NowUnix() {
    return static_cast<int64_t>(time(nullptr));
}

inline std::string Lower(std::string value) {
    for (char& c : value) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
    }
    return value;
}

// Roblox player process: "RobloxPlayer..." (names are truncated to 15 chars on Linux, which
// still keeps the prefix). Launcher, installer and crash-handler helpers are excluded.
inline bool IsPlayerName(const std::string& basename) {
    const std::string name = Lower(basename);
    if (name.compare(0, 12, "robloxplayer") != 0) return false;
    for (const char* helper : {"launcher", "installer", "crash"}) {
        if (name.find(helper) != std::string::npos) return false;
    }
    return true;
}

struct RobloxProcess {
    long pid = 0;
    int64_t startUnix = 0;
};

#if defined(__APPLE__)

// `ps -axo pid=,lstart=,comm=`: lstart is local time, 24 characters, "%a %b %e %H:%M:%S %Y".
inline std::vector<RobloxProcess> ScanPlayers() {
    std::vector<RobloxProcess> out;
    FILE* pipe = popen("ps -axo pid=,lstart=,comm= 2>/dev/null", "r");
    if (pipe == nullptr) return out;
    char line[2048];
    while (std::fgets(line, sizeof(line), pipe) != nullptr) {
        std::string text(line);
        size_t p = 0;
        while (p < text.size() && text[p] == ' ') ++p;
        char* end = nullptr;
        const long pid = std::strtol(text.c_str() + p, &end, 10);
        if (end == text.c_str() + p) continue;
        p = static_cast<size_t>(end - text.c_str());
        while (p < text.size() && text[p] == ' ') ++p;
        if (text.size() < p + 24) continue;
        const std::string lstart = text.substr(p, 24);
        std::string command = text.substr(p + 24);
        while (!command.empty() && (command.back() == '\n' || command.back() == ' ')) command.pop_back();
        const size_t slash = command.find_last_of('/');
        const std::string base = slash == std::string::npos ? command : command.substr(slash + 1);
        if (!IsPlayerName(base)) continue;

        struct tm parts {};
        if (strptime(lstart.c_str(), "%a %b %e %H:%M:%S %Y", &parts) == nullptr) continue;
        parts.tm_isdst = -1;
        RobloxProcess process;
        process.pid = pid;
        process.startUnix = static_cast<int64_t>(mktime(&parts));
        out.push_back(process);
    }
    pclose(pipe);
    return out;
}

#else

// /proc/<pid>/comm and /proc/<pid>/stat (starttime is field 22, in clock ticks since boot).
inline std::vector<RobloxProcess> ScanPlayers() {
    std::vector<RobloxProcess> out;
    int64_t boot = 0;
    if (FILE* stat = std::fopen("/proc/stat", "r")) {
        char line[256];
        while (std::fgets(line, sizeof(line), stat) != nullptr) {
            long long value = 0;
            if (std::sscanf(line, "btime %lld", &value) == 1) {
                boot = static_cast<int64_t>(value);
                break;
            }
        }
        std::fclose(stat);
    }
    const long ticks = sysconf(_SC_CLK_TCK) > 0 ? sysconf(_SC_CLK_TCK) : 100;

    DIR* proc = opendir("/proc");
    if (proc == nullptr) return out;
    while (struct dirent* entry = readdir(proc)) {
        const char* digits = entry->d_name;
        bool numeric = digits[0] != '\0';
        for (const char* c = digits; *c != '\0'; ++c) {
            if (*c < '0' || *c > '9') numeric = false;
        }
        if (!numeric) continue;

        const std::string base = std::string("/proc/") + digits;
        char comm[64] = {};
        FILE* commFile = std::fopen((base + "/comm").c_str(), "r");
        if (commFile == nullptr) continue;
        const bool gotComm = std::fgets(comm, sizeof(comm), commFile) != nullptr;
        std::fclose(commFile);
        if (!gotComm) continue;
        std::string name(comm);
        while (!name.empty() && (name.back() == '\n' || name.back() == '\r')) name.pop_back();
        if (!IsPlayerName(name)) continue;

        FILE* statFile = std::fopen((base + "/stat").c_str(), "r");
        if (statFile == nullptr) continue;
        char stat[1024] = {};
        const size_t got = std::fread(stat, 1, sizeof(stat) - 1, statFile);
        std::fclose(statFile);
        stat[got] = '\0';
        // comm may contain spaces and parentheses: fields start after the last ')'.
        const char* after = std::strrchr(stat, ')');
        if (after == nullptr) continue;
        // Fields after ')' start at field 3 (state). starttime (field 22) is the 20th one.
        long long startTicks = 0;
        const char* p = after + 1;
        bool found = false;
        for (int field = 3; field <= 22; ++field) {
            while (*p == ' ') ++p;
            if (field == 22) {
                found = std::sscanf(p, "%lld", &startTicks) == 1;
                break;
            }
            while (*p != '\0' && *p != ' ') ++p;
        }
        if (!found) continue;

        RobloxProcess process;
        process.pid = std::strtol(digits, nullptr, 10);
        process.startUnix = boot + static_cast<int64_t>(startTicks / ticks);
        out.push_back(process);
    }
    closedir(proc);
    return out;
}

#endif

// Follows every Player log in the folder and every running Roblox client.
class LogTailer {
public:
    explicit LogTailer(std::string folder) : folder_(std::move(folder)), startUnix_(NowUnix()) {}

    // Reads new text from the logs. Call every poll interval.
    void Poll(std::vector<LogEvent>& events) {
        const uint64_t now = MonotonicMs();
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
    }

    // Matches each running Roblox client to its Player log and reads that log's state.
    void ScanClients() {
        std::vector<RobloxProcess> processes = ScanPlayers();
        std::sort(processes.begin(), processes.end(),
                  [](const RobloxProcess& a, const RobloxProcess& b) { return a.startUnix < b.startUnix; });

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
        for (const RobloxProcess& process : processes) {
            ClientInfo client;
            client.pid = process.pid;
            const int best = log_state::ClosestIndex(process.startUnix, times, usable, kClientLogMatchSeconds);
            if (best >= 0) {
                usable[static_cast<size_t>(best)] = false;
                const Tracked& tracked = *named[static_cast<size_t>(best)];
                client.logName = tracked.name;
                client.logWriteNs = tracked.mtimeNs;
                if (tracked.log.inGame) {
                    client.state = ClientState::InGame;
                    client.jobId = tracked.log.currentJob;
                    client.placeId = tracked.log.currentPlace;
                    client.joinedMs = tracked.log.joinedAtMs;
                    client.joinSeenLive = tracked.log.joinSeenLive;
                } else {
                    client.state = ClientState::Menu;
                }
            } else {
                client.state = nowSeconds - process.startUnix < kClientStartingSeconds ? ClientState::Starting
                                                                                       : ClientState::NoLog;
            }
            clients.push_back(std::move(client));
        }
        clients_ = std::move(clients);
        scanned_ = true;
    }

    bool Ready() const { return listed_ && scanned_; }
    size_t LogsWatched() const { return logs_.size(); }
    bool FolderFound() const { return folderFound_; }
    const std::string& Folder() const { return folder_; }
    std::vector<ClientInfo> Clients() const { return clients_; }

    // The job of the newest client that is in a game, counting only JOINs seen after start.
    bool NewestActiveClient(std::string& jobId, uint64_t& placeId) const {
        const ClientInfo* best = nullptr;
        for (const ClientInfo& client : clients_) {
            if (client.state != ClientState::InGame || !client.joinSeenLive) continue;
            if (best == nullptr || client.logWriteNs > best->logWriteNs) best = &client;
        }
        if (best == nullptr) return false;
        jobId = best->jobId;
        placeId = best->placeId;
        return true;
    }

private:
    struct Listing {
        std::string name;
        int64_t mtimeNs = 0;
        int64_t size = 0;
    };

    struct Tracked {
        std::string path;
        std::string name;
        int64_t mtimeNs = 0;
        bool hasNameTime = false;
        int64_t nameUnix = 0;
        bool hot = false;
        log_state::LogFile log;
    };

    static bool IsPlayerLogName(const std::string& name) {
        return name.find("Player") != std::string::npos && name.size() > 4 &&
               name.compare(name.size() - 4, 4, ".log") == 0;
    }

    void ListLogs(uint64_t now) {
        DIR* dir = opendir(folder_.c_str());
        folderFound_ = dir != nullptr;
        listed_ = true;
        if (dir == nullptr) return;   // no logs folder yet: keep what is known

        std::vector<Listing> listing;
        while (struct dirent* entry = readdir(dir)) {
            const std::string name = entry->d_name;
            if (!IsPlayerLogName(name)) continue;
            struct stat info {};
            const std::string path = folder_ + "/" + name;
            if (stat(path.c_str(), &info) != 0 || !S_ISREG(info.st_mode)) continue;
            Listing item;
            item.name = name;
            item.mtimeNs = static_cast<int64_t>(info.st_mtime) * 1000000000ll;
            item.size = static_cast<int64_t>(info.st_size);
            listing.push_back(std::move(item));
        }
        closedir(dir);

        std::set<std::string> present;
        std::vector<const Listing*> fresh;
        for (const Listing& item : listing) {
            present.insert(item.name);
            auto found = logs_.find(item.name);
            if (found == logs_.end()) {
                fresh.push_back(&item);
            } else {
                found->second.mtimeNs = item.mtimeNs;   // keeps the read position
            }
        }
        for (auto it = logs_.begin(); it != logs_.end();) {
            if (present.count(it->first) == 0) {
                it = logs_.erase(it);
            } else {
                ++it;
            }
        }

        std::sort(fresh.begin(), fresh.end(), [](const Listing* a, const Listing* b) { return a->mtimeNs > b->mtimeNs; });
        size_t backfilled = 0;
        for (const Listing* item : fresh) {
            Tracked tracked;
            tracked.path = folder_ + "/" + item->name;
            tracked.name = item->name;
            tracked.mtimeNs = item->mtimeNs;
            tracked.hasNameTime = job_parse::ParseLogStartUnix(tracked.name, tracked.nameUnix);

            // Without a name time the file is treated as existing: nothing in it is replayed.
            const bool createdAfterStart = tracked.hasNameTime &&
                log_state::CreatedAfterStart(true, tracked.nameUnix, 0, startUnix_);
            if (createdAfterStart) {
                tracked.log.offset = 0;   // a client started after the feed: all of it is new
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
        std::sort(byMtime.begin(), byMtime.end(), [](const Tracked* a, const Tracked* b) { return a->mtimeNs > b->mtimeNs; });
        for (size_t i = 0; i < byMtime.size() && i < kHotLogs; ++i) byMtime[i]->hot = true;
    }

    // Starts following an existing log at its end. With readTail, the tail is read first so the
    // in-game state of that client is known. Emits nothing.
    bool SeedExisting(Tracked& tracked, bool readTail, uint64_t now) {
        const int fd = open(tracked.path.c_str(), O_RDONLY);
        if (fd < 0) return false;
        struct stat info {};
        if (fstat(fd, &info) != 0) {
            close(fd);
            return false;
        }
        const uint64_t total = static_cast<uint64_t>(info.st_size);
        bool learned = false;
        if (readTail) {
            const uint64_t from = total > kBackfillBytes ? total - kBackfillBytes : 0;
            const size_t length = static_cast<size_t>(total - from);
            const std::string tail = ReadRange(fd, from, length);
            if (tail.size() == length) {
                tracked.log.Backfill(tail, from, total, now);
                learned = true;
            }
        }
        if (!learned) tracked.log.offset = total;
        close(fd);
        return true;
    }

    void ReadNewBytes(Tracked& tracked, uint64_t now, std::vector<LogEvent>& events) {
        const int fd = open(tracked.path.c_str(), O_RDONLY);
        if (fd < 0) return;
        struct stat info {};
        if (fstat(fd, &info) == 0) {
            const uint64_t current = static_cast<uint64_t>(info.st_size);
            if (current < tracked.log.offset) tracked.log.Reset();   // rewritten: everything in it is new
            if (current > tracked.log.offset) {
                const size_t wanted = static_cast<size_t>(std::min<uint64_t>(current - tracked.log.offset, kReadChunk));
                const std::string text = ReadRange(fd, tracked.log.offset, wanted);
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
        close(fd);
    }

    static std::string ReadRange(int fd, uint64_t from, size_t length) {
        std::string buffer(length, '\0');
        size_t got = 0;
        while (got < length) {
            const ssize_t n = pread(fd, &buffer[got], length - got, static_cast<off_t>(from + got));
            if (n <= 0) break;
            got += static_cast<size_t>(n);
        }
        buffer.resize(got);
        return buffer;
    }

    std::string folder_;
    int64_t startUnix_ = 0;
    std::map<std::string, Tracked> logs_;
    std::vector<ClientInfo> clients_;
    bool listed_ = false;
    bool scanned_ = false;
    bool folderFound_ = false;
    uint64_t nextList_ = 0;
    uint64_t nextSweep_ = 0;
};

}  // namespace posix_feed
