// POSIX (macOS and Linux) check for posix_feed::LogTailer, same scenario as tailer_wine_test.cpp.
// Build and run from the repository root:
//   g++ -std=c++17 -Wall -Wextra -Wpedantic -Isrc tests/tailer_posix_test.cpp -o build/tailer_posix_test
//   ./build/tailer_posix_test <empty scratch folder>
// The folder must exist and be empty of Player logs. Exit code = failed checks.

#include <sys/stat.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <ctime>
#include <string>
#include <vector>

#include "posix_feed.h"

namespace {

int g_failures = 0;
int g_checks = 0;

void Check(bool condition, const char* what) {
    ++g_checks;
    if (!condition) {
        ++g_failures;
        std::printf("FAIL: %s\n", what);
    }
}

void WriteText(const std::string& path, const std::string& text, bool append) {
    FILE* file = std::fopen(path.c_str(), append ? "ab" : "wb");
    if (file == nullptr) {
        std::printf("cannot open %s\n", path.c_str());
        ++g_failures;
        return;
    }
    std::fwrite(text.data(), 1, text.size(), file);
    std::fclose(file);
}

std::string Join(const std::string& job) {
    return "! Joining game '" + job + "' place 7 at 10.0.0.9\r\n";
}

std::vector<posix_feed::LogEvent> Pump(posix_feed::LogTailer& tailer, uint64_t milliseconds) {
    std::vector<posix_feed::LogEvent> events;
    const uint64_t end = posix_feed::MonotonicMs() + milliseconds;
    while (posix_feed::MonotonicMs() < end) {
        tailer.Poll(events);
        usleep(100000);
    }
    return events;
}

std::vector<std::string> Ids(const std::vector<posix_feed::LogEvent>& events) {
    std::vector<std::string> ids;
    for (const posix_feed::LogEvent& e : events) ids.push_back(e.jobId);
    return ids;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        std::printf("usage: tailer_posix_test <empty scratch folder>\n");
        return 2;
    }
    const std::string dir = argv[1];

    const std::string oldA = dir + "/Player_oldA_20200101T000000Z_x.log";
    WriteText(oldA, Join("OLDJOB01") + "[leave] NetworkClient:Remove\r\n" + Join("CURJOB02"), false);
    for (int i = 1; i <= 30; ++i) {
        char name[256];
        std::snprintf(name, sizeof(name), "%s/Player_n%02d_20200101T00%02d00Z_x.log", dir.c_str(), i, i);
        char job[32];
        std::snprintf(job, sizeof(job), "OLDN%02d-zz", i);
        WriteText(name, Join(job), false);
    }

    posix_feed::LogTailer tailer(dir);
    std::vector<posix_feed::LogEvent> events;
    tailer.Poll(events);
    tailer.ScanClients();
    Check(tailer.Ready(), "tailer reports ready after the first listing and client scan");
    Check(tailer.LogsWatched() == 31, "all 31 Player logs in the folder are tracked");
    Check(events.empty(), "no old JOIN from existing logs is emitted on the first poll");

    events = Pump(tailer, 2500);
    Check(events.empty(), "no old JOIN is emitted during repeated sweeps");

    WriteText(oldA, Join("NEWJOB03"), true);
    events = Pump(tailer, 1500);
    Check(Ids(events) == std::vector<std::string>{"NEWJOB03"},
          "a JOIN appended to an existing log is emitted exactly once");

    const std::string older = dir + "/Player_n05_20200101T000500Z_x.log";
    WriteText(older, Join("COLDJOB4"), true);
    events = Pump(tailer, 1500);
    Check(Ids(events) == std::vector<std::string>{"COLDJOB4"},
          "an older existing log that gets a JOIN is emitted once");

    // A log whose name time is now: created after the feed started, so all of it is new.
    const std::time_t now = std::time(nullptr);
    char stamp[32];
    std::strftime(stamp, sizeof(stamp), "%Y%m%dT%H%M%SZ", std::gmtime(&now));
    const std::string fresh = dir + "/Player_fresh_" + stamp + "_x.log";
    WriteText(fresh, Join("FRESHJ05"), false);
    events = Pump(tailer, 800);
    Check(Ids(events) == std::vector<std::string>{"FRESHJ05"},
          "a log created after start emits its JOIN from the first byte");

    WriteText(oldA, Join("REWRITE6"), false);
    events = Pump(tailer, 800);
    Check(Ids(events) == std::vector<std::string>{"REWRITE6"},
          "a rewritten (shorter) log is read again from its first byte");

    std::printf("%d checks, %d failed\n", g_checks, g_failures);
    return g_failures;
}
