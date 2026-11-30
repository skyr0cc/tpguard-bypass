// Windows-side check for LogTailer: runs against a temporary folder of fake Player logs.
// Cross-build and run (Wine on Linux, or any Windows machine):
//   x86_64-w64-mingw32-g++ -std=c++17 -municode -DUNICODE -D_UNICODE -Isrc tests/tailer_wine_test.cpp -o build/tailer_wine_test.exe
//   wine build/tailer_wine_test.exe
// Roblox is not running in the test, so client scanning returns no clients.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <cstdio>
#include <string>
#include <vector>

#include "job_feed.h"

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

void WriteText(const std::wstring& path, const std::string& text, bool append) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                              append ? OPEN_ALWAYS : CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        std::printf("cannot open %ls for writing\n", path.c_str());
        ++g_failures;
        return;
    }
    if (append) SetFilePointer(file, 0, nullptr, FILE_END);
    DWORD written = 0;
    WriteFile(file, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
    CloseHandle(file);
}

// Player log name whose embedded UTC start time is "now".
std::wstring NowNamedLog(const wchar_t* tag) {
    SYSTEMTIME utc{};
    GetSystemTime(&utc);
    wchar_t name[160];
    std::swprintf(name, 160, L"Player_%ls_%04d%02d%02dT%02d%02d%02dZ_x.log", tag,
                  utc.wYear, utc.wMonth, utc.wDay, utc.wHour, utc.wMinute, utc.wSecond);
    return name;
}

std::vector<job_feed::LogEvent> Pump(job_feed::LogTailer& tailer, DWORD milliseconds) {
    std::vector<job_feed::LogEvent> events;
    const ULONGLONG end = GetTickCount64() + milliseconds;
    while (GetTickCount64() < end) {
        job_feed::FeedStatus status;
        tailer.Poll(events, status);
        Sleep(100);
    }
    return events;
}

std::vector<std::string> Ids(const std::vector<job_feed::LogEvent>& events) {
    std::vector<std::string> ids;
    for (const job_feed::LogEvent& e : events) ids.push_back(e.jobId);
    return ids;
}

std::string Join(const char* job) {
    return std::string("! Joining game '") + job + "' place 7 at 10.0.0.9\r\n";
}

}  // namespace

int main() {
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    wchar_t dirName[128];
    std::swprintf(dirName, 128, L"rejoin_tailer_test_%llu", static_cast<unsigned long long>(GetTickCount64()));
    const std::wstring dir = std::wstring(temp) + dirName;
    CreateDirectoryW(dir.c_str(), nullptr);

    // Logs that already exist when the feed starts: every JOIN in them is old.
    const std::wstring oldA = dir + L"\\Player_oldA_20200101T000000Z_x.log";
    WriteText(oldA, Join("OLDJOB01") + "[leave] NetworkClient:Remove\r\n" + Join("CURJOB02"), false);
    for (int i = 1; i <= 30; ++i) {
        wchar_t name[128];
        std::swprintf(name, 128, L"%ls\\Player_n%02d_20200101T00%02d00Z_x.log", dir.c_str(), i, i);
        WriteText(name, std::string("! Joining game 'OLDN") + (i < 10 ? "0" : "") + std::to_string(i) +
                        "-zz' place 9 at x\r\n", false);
    }

    job_feed::LogTailer tailer(dir);
    job_feed::FeedStatus status;
    std::vector<job_feed::LogEvent> events;
    tailer.Poll(events, status);
    tailer.ScanClients();
    Check(tailer.Ready(), "tailer reports ready after first listing and client scan");
    Check(status.logsWatched == 31, "all 31 Player logs in the folder are tracked");
    Check(events.empty(), "no old JOIN from existing logs is emitted on the first poll");

    // Long idle run: several full sweeps. Old JOINs must never show up later.
    events = Pump(tailer, 2500);
    Check(events.empty(), "no old JOIN is emitted during repeated sweeps");

    // A new JOIN appended to a pre-existing log is new.
    WriteText(oldA, Join("NEWJOB03"), true);
    events = Pump(tailer, 1500);
    Check(Ids(events) == std::vector<std::string>{"NEWJOB03"},
          "a JOIN appended to an existing log is emitted exactly once");

    // An older existing log (outside the hot set until it is written) that gets a JOIN is emitted once.
    const std::wstring older = dir + L"\\Player_n05_20200101T000500Z_x.log";
    WriteText(older, Join("COLDJOB4"), true);
    events = Pump(tailer, 1500);
    Check(Ids(events) == std::vector<std::string>{"COLDJOB4"},
          "an older existing log that gets a JOIN is emitted once");

    // A log created after the feed started: every JOIN in it is new.
    const std::wstring fresh = dir + L"\\" + NowNamedLog(L"fresh");
    WriteText(fresh, Join("FRESHJ05"), false);
    events = Pump(tailer, 800);
    Check(Ids(events) == std::vector<std::string>{"FRESHJ05"},
          "a log created after start emits its JOIN from the first byte");

    // The file is rewritten shorter: it starts over, so its new content is new.
    WriteText(oldA, Join("REWRITE6"), false);
    events = Pump(tailer, 800);
    Check(Ids(events) == std::vector<std::string>{"REWRITE6"},
          "a rewritten (shorter) log is read again from its first byte");

    Check(tailer.Clients().empty(), "no Roblox client processes are reported when Roblox is not running");

    std::printf("%d checks, %d failed\n", g_checks, g_failures);
    return g_failures;
}
