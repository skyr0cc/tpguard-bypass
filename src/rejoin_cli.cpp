// skyro.wtf rejoin for macOS and Linux: a terminal version of the Windows GUI.
// Same capture rules: only JOINs written after start are listed or joined.
//
// Build (macOS or Linux, from the repository root):
//   g++ -std=c++17 -O2 -Wall -Wextra -Wpedantic -Isrc src/rejoin_cli.cpp -o skyro_rejoin
//   (macOS: clang++ works the same way)
//
// Run:
//   ./skyro_rejoin --logs "<Roblox logs folder>"
//   macOS default logs folder: ~/Library/Logs/Roblox. Linux: set ROBLOX_LOGS or pass --logs.
//
// Keys: 1-9 join that row, r rejoin the current job, a auto-join on/off,
//       p power on/off, c clear the list, q quit.

#include <signal.h>
#include <spawn.h>
#include <sys/select.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <string>
#include <vector>

#include "job_parse.h"
#include "posix_feed.h"

extern char** environ;

namespace {

volatile sig_atomic_t g_quit = 0;
termios g_savedTermios{};
bool g_rawMode = false;

constexpr uint64_t kTickMs = 100;
constexpr uint64_t kRenderMs = 200;
constexpr size_t kMaxCapturedJobs = 80;
constexpr size_t kMaxRows = 12;
constexpr size_t kMaxClientRows = 6;

#if defined(__APPLE__)
const char* const kOpener = "open";
const char* const kPlatform = "macOS";
#else
const char* const kOpener = "xdg-open";
const char* const kPlatform = "Linux";
#endif

void RestoreTerminal() {
    if (g_rawMode) {
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &g_savedTermios);
        g_rawMode = false;
    }
    std::fputs("\x1b[?25h\x1b[0m\n", stdout);
    std::fflush(stdout);
}

void OnInterrupt(int) {
    g_quit = 1;
}

bool EnableRawMode() {
    if (!isatty(STDIN_FILENO) || tcgetattr(STDIN_FILENO, &g_savedTermios) != 0) return false;
    termios raw = g_savedTermios;
    raw.c_lflag &= static_cast<tcflag_t>(~(ICANON | ECHO));
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) != 0) return false;
    g_rawMode = true;
    std::atexit(RestoreTerminal);
    return true;
}

struct Options {
    std::string logDir;
    double delaySeconds = 0.15;
    int retryCount = 10;
    bool autoJoin = true;
    bool power = true;
};

void PrintUsage() {
    std::printf(
        "usage: skyro_rejoin [--logs DIR] [--delay SECONDS] [--retry N] [--no-auto] [--power-off]\n"
        "  --logs DIR   Roblox logs folder (macOS default: ~/Library/Logs/Roblox; Linux: ROBLOX_LOGS)\n"
        "  --delay S    seconds between deep links (default 0.15, 0.01..60)\n"
        "  --retry N    attempts per deep link (default 10, 1..1000)\n"
        "  --no-auto    start with auto-join off\n"
        "  --power-off  start with power off\n");
}

bool ParseOptions(int argc, char** argv, Options& options) {
#if defined(__APPLE__)
    if (const char* home = std::getenv("HOME")) options.logDir = std::string(home) + "/Library/Logs/Roblox";
#else
    if (const char* logs = std::getenv("ROBLOX_LOGS")) options.logDir = logs;
#endif
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--logs" && i + 1 < argc) {
            options.logDir = argv[++i];
        } else if (arg == "--delay" && i + 1 < argc) {
            options.delaySeconds = std::clamp(std::atof(argv[++i]), 0.01, 60.0);
        } else if (arg == "--retry" && i + 1 < argc) {
            options.retryCount = std::clamp(std::atoi(argv[++i]), 1, 1000);
        } else if (arg == "--no-auto") {
            options.autoJoin = false;
        } else if (arg == "--power-off") {
            options.power = false;
        } else {
            return false;
        }
    }
    return !options.logDir.empty();
}

std::string ShortJob(const std::string& jobId) {
    if (jobId.size() <= 18) return jobId;
    return jobId.substr(0, 8) + "..." + jobId.substr(jobId.size() - 8);
}

std::string FormatElapsed(uint64_t milliseconds) {
    const uint64_t seconds = milliseconds / 1000;
    char buffer[32];
    if (seconds >= 3600) {
        std::snprintf(buffer, sizeof(buffer), "%llu:%02llu:%02llu", static_cast<unsigned long long>(seconds / 3600),
                      static_cast<unsigned long long>((seconds / 60) % 60), static_cast<unsigned long long>(seconds % 60));
    } else {
        std::snprintf(buffer, sizeof(buffer), "%02llu:%02llu", static_cast<unsigned long long>(seconds / 60),
                      static_cast<unsigned long long>(seconds % 60));
    }
    return buffer;
}

const char* StateLabel(posix_feed::ClientState state) {
    switch (state) {
        case posix_feed::ClientState::InGame: return "IN GAME";
        case posix_feed::ClientState::Menu: return "MENU";
        case posix_feed::ClientState::Starting: return "STARTING";
        case posix_feed::ClientState::NoLog: return "NO LOG";
    }
    return "";
}

struct CapturedJob {
    uint64_t seq = 0;
    std::string jobId;
    uint64_t placeId = 0;
    std::string logName;
    std::string seenAt;    // HH:MM:SS, local time
    bool sent = false;     // a deep link has been queued for this job
};

struct QueuedLink {
    uint64_t placeId = 0;
    std::string jobId;
    int attemptsLeft = 1;
    uint64_t notBeforeMs = 0;
};

struct OpenerProcess {
    pid_t pid = 0;
    std::string jobId;
};

class Session {
public:
    explicit Session(const Options& options)
        : options_(options), tailer_(options.logDir), power_(options.power), autoJoin_(options.autoJoin) {}

    // One pass of the main loop: read logs, scan clients, auto-join, send queued links.
    void Step(uint64_t now) {
        std::vector<posix_feed::LogEvent> events;
        tailer_.Poll(events);
        if (now >= nextClientScan_) {
            tailer_.ScanClients();
            nextClientScan_ = now + posix_feed::kClientScanMs;
        }
        for (const posix_feed::LogEvent& event : events) AddOrRefresh(event);

        clients_ = tailer_.Clients();
        active_.clear();
        for (const posix_feed::ClientInfo& client : clients_) {
            if (client.state == posix_feed::ClientState::InGame) active_.push_back(ActiveJob{client.logName, client.jobId});
        }
        std::string rejoinJob;
        uint64_t rejoinPlace = 0;
        if (tailer_.NewestActiveClient(rejoinJob, rejoinPlace)) {
            rejoinTarget_ = rejoinJob;
            rejoinPlace_ = rejoinPlace;
        } else {
            rejoinTarget_.clear();
            rejoinPlace_ = 0;
        }

        Tick(power_ && autoJoin_);
        SendDue(now);
        ReapOpeners();
    }

    void HandleKey(char key) {
        switch (key) {
            case 'q': case 'Q':
                g_quit = 1;
                break;
            case 'p': case 'P':
                power_ = !power_;
                message_ = power_ ? "Power ON." : "Power OFF: auto-join and REJOIN are paused.";
                break;
            case 'a': case 'A':
                autoJoin_ = !autoJoin_;
                message_ = autoJoin_ ? "Auto-join ON: each new JobId is joined once." : "Auto-join OFF.";
                break;
            case 'r': case 'R':
                if (!power_) {
                    message_ = "Power is OFF. Turn it on (p) to use REJOIN.";
                } else if (!Rejoin()) {
                    message_ = "No JobId yet - join a server in a Roblox client first.";
                }
                break;
            case 'c': case 'C':
                jobs_.clear();
                message_ = "Job list cleared.";
                break;
            default:
                if (key >= '1' && key <= '9') {
                    const size_t row = static_cast<size_t>(key - '1');
                    if (row < jobs_.size()) {
                        JoinRow(row);
                    } else {
                        message_ = "No row " + std::string(1, key) + ".";
                    }
                }
                break;
        }
    }

    void Render() {
        std::string out = "\x1b[H";
        auto line = [&out](const std::string& text) { out += text; out += "\x1b[K\n"; };

        const size_t inGame = active_.size();
        line(std::string("skyro.wtf rejoin (") + kPlatform + ")   power " + (power_ ? "ON" : "OFF") +
             "   auto-join " + (autoJoin_ ? "ON" : "OFF"));
        line("logs: " + options_.logDir + (tailer_.FolderFound() ? "" : "  (folder not found)") +
             "   log files: " + std::to_string(tailer_.LogsWatched()));
        line("");
        line(Headline(inGame));
        line("");
        line("Clients:");
        if (clients_.empty()) line("  none");
        const uint64_t nowMs = posix_feed::MonotonicMs();
        for (size_t i = 0; i < clients_.size() && i < kMaxClientRows; ++i) {
            const posix_feed::ClientInfo& client = clients_[i];
            std::string text = "  #" + std::to_string(i + 1) + "  pid " + std::to_string(client.pid) + "  " +
                               StateLabel(client.state);
            if (client.state == posix_feed::ClientState::InGame) {
                const uint64_t elapsed = nowMs >= client.joinedMs ? nowMs - client.joinedMs : 0;
                text += "  job " + ShortJob(client.jobId) + "  place " + std::to_string(client.placeId) + "  " +
                        FormatElapsed(elapsed) + (client.joinSeenLive ? "" : "  (before start)");
            }
            line(text);
        }
        if (clients_.size() > kMaxClientRows) line("  +" + std::to_string(clients_.size() - kMaxClientRows) + " more");
        line("");
        line("Captured (new only): " + std::to_string(jobs_.size()) + "   deep links queued: " +
             std::to_string(sendsQueued_));
        for (size_t row = 0; row < jobs_.size() && row < kMaxRows; ++row) {
            const CapturedJob& job = jobs_[jobs_.size() - 1 - row];
            std::string text = "  [" + std::to_string(row + 1) + "] " + job.seenAt + "  place " +
                               std::to_string(job.placeId) + "  " + ShortJob(job.jobId);
            if (IsActive(job.jobId)) text += "  in game";
            else if (job.sent) text += "  sent";
            line(text);
        }
        line("");
        line("keys: 1-9 join row   r rejoin   a auto-join   p power   c clear   q quit");
        line(message_);
        out += "\x1b[J";
        std::fwrite(out.data(), 1, out.size(), stdout);
        std::fflush(stdout);
    }

private:
    struct ActiveJob {
        std::string logName;
        std::string jobId;
    };

    std::string Headline(size_t inGame) const {
        if (!tailer_.FolderFound()) return "Roblox logs folder not found.";
        if (!tailer_.Ready()) return "Reading Roblox logs...";
        if (clients_.empty()) return "No Roblox client running. Start one and join a server.";
        if (inGame > 0) return "Connected: " + std::to_string(inGame) + " client(s) in a game";
        return "Roblox running, no client in a game (menu)";
    }

    bool IsActive(const std::string& jobId) const {
        for (const ActiveJob& entry : active_) {
            if (entry.jobId == jobId) return true;
        }
        return false;
    }

    bool InOtherClient(const CapturedJob& job) const {
        for (const ActiveJob& entry : active_) {
            if (entry.jobId == job.jobId && entry.logName != job.logName) return true;
        }
        return false;
    }

    // A JOIN for a job already in the list moves that row to the top and keeps its sent flag.
    void AddOrRefresh(const posix_feed::LogEvent& event) {
        std::time_t now = std::time(nullptr);
        std::tm local{};
        localtime_r(&now, &local);
        char seen[16];
        std::snprintf(seen, sizeof(seen), "%02d:%02d:%02d", local.tm_hour, local.tm_min, local.tm_sec);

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
        job.seenAt = seen;
        jobs_.push_back(std::move(job));
        while (jobs_.size() > kMaxCapturedJobs) jobs_.pop_front();
    }

    void Enqueue(uint64_t placeId, const std::string& jobId) {
        if (placeId == 0 || jobId.empty()) return;
        QueuedLink link;
        link.placeId = placeId;
        link.jobId = jobId;
        link.attemptsLeft = options_.retryCount;
        sends_.push_back(link);
    }

    // Auto-join: every job captured after auto was armed, once each, unless another client is already in it.
    void Tick(bool autoOn) {
        if (autoOn && !autoWasOn_) autoFromSeq_ = nextSeq_ - 1;
        autoWasOn_ = autoOn;
        if (!autoOn) return;
        for (CapturedJob& job : jobs_) {
            if (job.sent || job.seq <= autoFromSeq_) continue;
            if (InOtherClient(job)) continue;
            job.sent = true;
            Enqueue(job.placeId, job.jobId);
            ++sendsQueued_;
        }
    }

    void JoinRow(size_t row) {
        CapturedJob& job = jobs_[jobs_.size() - 1 - row];
        job.sent = true;
        Enqueue(job.placeId, job.jobId);
        message_ = "Queued join for " + ShortJob(job.jobId) + ".";
    }

    bool Rejoin() {
        if (!rejoinTarget_.empty()) {
            Enqueue(rejoinPlace_, rejoinTarget_);
            return true;
        }
        if (jobs_.empty()) return false;
        const CapturedJob& newest = jobs_.back();
        Enqueue(newest.placeId, newest.jobId);
        return true;
    }

    // Hands the next queued deep link to the system opener, then waits the configured delay.
    void SendDue(uint64_t now) {
        if (sends_.empty() || now < sends_.front().notBeforeMs) return;
        QueuedLink& link = sends_.front();
        const std::string url = "roblox://experiences/start?placeId=" + std::to_string(link.placeId) +
                                "&gameInstanceId=" + link.jobId;
        char* argv[] = {const_cast<char*>(kOpener), const_cast<char*>(url.c_str()), nullptr};
        pid_t pid = 0;
        const int rc = posix_spawnp(&pid, kOpener, nullptr, nullptr, argv, environ);
        const uint64_t gapMs = static_cast<uint64_t>(options_.delaySeconds * 1000.0);
        if (rc == 0) {
            openers_.push_back(OpenerProcess{pid, link.jobId});
            message_ = "Deep link sent for " + ShortJob(link.jobId) + ".";
            sends_.pop_front();
            return;
        }
        if (--link.attemptsLeft <= 0) {
            message_ = "Deep link refused for " + ShortJob(link.jobId) + " after " +
                       std::to_string(options_.retryCount) + " attempt(s): " + std::strerror(rc);
            sends_.pop_front();
            return;
        }
        message_ = "Deep link attempt failed (" + std::string(std::strerror(rc)) + "), retrying.";
        link.notBeforeMs = now + gapMs;
    }

    void ReapOpeners() {
        for (auto it = openers_.begin(); it != openers_.end();) {
            int status = 0;
            const pid_t done = waitpid(it->pid, &status, WNOHANG);
            if (done == 0) {
                ++it;
                continue;
            }
            if (done > 0 && WIFEXITED(status) && WEXITSTATUS(status) != 0) {
                message_ = "Opener exited with code " + std::to_string(WEXITSTATUS(status)) + " for " +
                           ShortJob(it->jobId) + ".";
            }
            it = openers_.erase(it);
        }
    }

    Options options_;
    posix_feed::LogTailer tailer_;
    bool power_;
    bool autoJoin_;
    bool autoWasOn_ = false;
    uint64_t autoFromSeq_ = 0;
    uint64_t nextSeq_ = 1;
    uint64_t nextClientScan_ = 0;
    uint64_t sendsQueued_ = 0;
    std::deque<CapturedJob> jobs_;
    std::deque<QueuedLink> sends_;
    std::vector<OpenerProcess> openers_;
    std::vector<posix_feed::ClientInfo> clients_;
    std::vector<ActiveJob> active_;
    std::string rejoinTarget_;
    uint64_t rejoinPlace_ = 0;
    std::string message_ = "Watching for new JobIds.";
};

}  // namespace

int main(int argc, char** argv) {
    Options options;
    if (!ParseOptions(argc, argv, options)) {
        PrintUsage();
        return 2;
    }

    struct sigaction action {};
    action.sa_handler = OnInterrupt;
    sigemptyset(&action.sa_mask);
    sigaction(SIGINT, &action, nullptr);
    sigaction(SIGTERM, &action, nullptr);

    const bool interactive = EnableRawMode();
    if (interactive) std::fputs("\x1b[2J\x1b[?25l", stdout);

    Session session(options);
    uint64_t nextRender = 0;
    while (!g_quit) {
        const uint64_t now = posix_feed::MonotonicMs();
        session.Step(now);

        if (now >= nextRender) {
            session.Render();
            nextRender = now + kRenderMs;
        }

        // The wait between steps also reads keys.
        fd_set keys;
        FD_ZERO(&keys);
        FD_SET(STDIN_FILENO, &keys);
        timeval wait{};
        wait.tv_sec = static_cast<time_t>(kTickMs / 1000);
        wait.tv_usec = static_cast<suseconds_t>((kTickMs % 1000) * 1000);
        if (interactive && select(STDIN_FILENO + 1, &keys, nullptr, nullptr, &wait) > 0) {
            char key = 0;
            if (read(STDIN_FILENO, &key, 1) == 1) session.HandleKey(key);
        } else {
            timespec pause{};
            pause.tv_sec = static_cast<time_t>(kTickMs / 1000);
            pause.tv_nsec = static_cast<long>((kTickMs % 1000) * 1000000);
            nanosleep(&pause, nullptr);
        }
    }

    if (interactive) RestoreTerminal();
    return 0;
}
