// Host-side checks for the pure capture logic (no Windows headers needed).
// Build and run from the repository root:
//   g++ -std=c++17 -Wall -Wextra -Wpedantic -Isrc tests/feed_logic_test.cpp -o build/feed_logic_test
//   ./build/feed_logic_test
// Exit code 0 = all checks passed; otherwise the number of failed checks.

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "job_parse.h"
#include "log_state.h"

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

std::vector<std::string> JobIds(const std::vector<job_parse::JoinEvent>& events) {
    std::vector<std::string> ids;
    for (const job_parse::JoinEvent& e : events) ids.push_back(e.jobId);
    return ids;
}

const std::string kOld1 = "! Joining game 'OLD00001-aaaa' place 111 at 10.0.0.1\n";
const std::string kOld2 = "! Joining game 'OLD00002-bbbb' place 222 at 10.0.0.2\n";
const std::string kLeave = "[FLog::Network] NetworkClient:Remove\n";
const std::string kCur = "! Joining game 'CUR00003-cccc' place 333 at 10.0.0.3\n";
const std::string kNew = "! Joining game 'NEW00004-dddd' place 444 at 10.0.0.4\n";

void TestJoinParsing() {
    job_parse::JoinEvent e;
    Check(job_parse::ParseJoinLine("! Joining game 'abc-DEF_12' place 42 at 1.2.3.4", e) &&
              e.jobId == "abc-DEF_12" && e.placeId == 42,
          "parses single-quoted JOIN");
    Check(job_parse::ParseJoinLine("! Joining game \"abc\" place 7 at x", e) && e.jobId == "abc",
          "parses double-quoted JOIN");
    Check(!job_parse::ParseJoinLine("! Joining game 'bad id' place 7 at x", e), "rejects job id with space");
    Check(!job_parse::ParseJoinLine("! Joining game 'abc' place 0 at x", e), "rejects place 0");
    Check(!job_parse::ParseJoinLine("! Joining game 'abc' place 99999999999999999999999 at x", e),
          "rejects place id overflow");
    Check(!job_parse::ParseJoinLine("! Joining game 'abc' place 7", e), "rejects JOIN without ' at '");
}

void TestStartTimeParsing() {
    int64_t unix = 0;
    // 2026-11-28 21:05:00 UTC; reference value from `date -u -d "2026-11-28 21:05:00" +%s`.
    Check(job_parse::ParseLogStartUnix("Player_0123_20261128T210500Z_x.log", unix) && unix == 1795899900,
          "parses UTC start time from a Player log name");
    Check(job_parse::ParseLogStartUnix("20261128T210500Z", unix) == false,
          "needs underscores around the timestamp");
    Check(!job_parse::ParseLogStartUnix("Player_20261328T210500Z_x.log", unix), "rejects month 13");
    Check(!job_parse::ParseLogStartUnix("Player_nothing_here.log", unix), "rejects names without timestamp");
    Check(job_parse::ParseLogStartUnix("Player_20260301T000000Z_x", unix) && unix == 1772323200,
          "parses a March date (leap-year arithmetic)");
}

void TestNewFileEmitsEverything() {
    log_state::LogFile log;
    std::vector<job_parse::JoinEvent> joins;
    log.Consume(kOld1 + kLeave + kOld2, true, 1000, &joins);
    Check((JobIds(joins) == std::vector<std::string>{"OLD00001-aaaa", "OLD00002-bbbb"}),
          "a log created after start emits every JOIN it contains");
    Check(log.inGame && log.currentJob == "OLD00002-bbbb" && log.joinSeenLive,
          "state follows the last JOIN in a new log");
    log.Consume(kLeave, true, 1100, &joins);
    Check(!log.inGame && log.currentJob.empty(), "leave marker ends the in-game state");
}

void TestPartialLinesAcrossWrites() {
    log_state::LogFile log;
    std::vector<job_parse::JoinEvent> joins;
    log.Consume("! Joining game 'SPLIT0005' pla", true, 5, &joins);
    Check(joins.empty(), "no event for an unterminated line");
    log.Consume("ce 555 at 9.9.9.9\r\n", true, 6, &joins);
    Check((JobIds(joins) == std::vector<std::string>{"SPLIT0005"}), "joins a line split over two writes (CRLF)");
    Check(joins.size() == 1 && joins[0].placeId == 555, "split line keeps its place id");
}

void TestExistingFileBackfillEmitsNothing() {
    // Existing log: two old JOINs, one leave, then the client's current job and a partial line.
    const std::string partial = "[FLog] half a li";
    const std::string text = kOld1 + kOld2 + kLeave + kCur + partial;
    const uint64_t size = text.size();

    log_state::LogFile log;
    log.Backfill(text, 0, size, 777);
    Check(log.inGame && log.currentJob == "CUR00003-cccc" && log.currentPlace == 333,
          "backfill learns the current job of an existing log");
    Check(!log.joinSeenLive, "backfilled JOIN is marked as seen before the feed started");
    Check(log.offset == size, "read position is the file size: nothing already in the file is read later");

    // The rest of the old partial line plus a new JOIN arrive after the feed started.
    const std::string after = std::string(" ne\n") + kNew;
    std::vector<job_parse::JoinEvent> joins;
    log.Consume(after, true, 800, &joins);
    Check((JobIds(joins) == std::vector<std::string>{"NEW00004-dddd"}),
          "after backfill only the JOIN appended later is emitted (no old JOINs)");
    Check(log.inGame && log.currentJob == "NEW00004-dddd" && log.joinSeenLive,
          "state moves to the new JOIN");
}

void TestUnterminatedOldJoinNeverEmitted() {
    // A client crashed right after writing a JOIN, before its newline. That JOIN is old.
    const std::string text = kOld1 + "! Joining game 'CRASH0007' place 8 at x";
    log_state::LogFile log;
    log.Backfill(text, 0, text.size(), 1);
    std::vector<job_parse::JoinEvent> joins;
    log.Consume("\n", true, 2, &joins);
    Check(joins.empty(), "an unterminated JOIN already in the file is never emitted when its newline arrives");
}

void TestTailStartingMidFile() {
    // Tail read starts in the middle of a line; that fragment must be discarded.
    const std::string fragment = "ning game 'FRAG0006' place 66 at x\n";
    const std::string tail = fragment + kOld1;
    const uint64_t tailStart = 500;
    const uint64_t size = tailStart + tail.size();

    log_state::LogFile log;
    log.Backfill(tail, tailStart, size, 1);
    Check(log.inGame && log.currentJob == "OLD00001-aaaa",
          "a partial first line is dropped; the complete JOIN after it is learned");
    Check(log.currentJob != "FRAG0006", "the fragment at the start of the tail is never used as a JOIN");
    Check(log.offset == size, "a tail ending on a newline sets the read position at the end");
}

void TestRewrittenFileStartsOver() {
    log_state::LogFile log;
    std::vector<job_parse::JoinEvent> joins;
    log.Consume(kCur, false, 1, nullptr);
    Check(log.inGame, "backfill-style consume leaves the client in game");
    log.Reset();
    Check(log.offset == 0 && !log.inGame, "Reset returns to byte 0 and menu state");
    log.Consume(kNew, true, 2, &joins);
    Check((JobIds(joins) == std::vector<std::string>{"NEW00004-dddd"}), "after Reset new text is read in full");
}

void TestCreatedAfterStart() {
    const int64_t start = 1795899900;   // feed start
    Check(log_state::CreatedAfterStart(true, start + 30, 0, start), "name time after start is new");
    Check(!log_state::CreatedAfterStart(true, start - 3600, start + 60, start),
          "name time an hour before start is old, even with a later creation time");
    Check(log_state::CreatedAfterStart(true, start - 1, 0, start), "a 1 s before start is still within the slack");
    Check(!log_state::CreatedAfterStart(false, 0, start - 600, start), "no name time: old creation time is old");
    Check(log_state::CreatedAfterStart(false, 0, start + 5, start), "no name time: new creation time is new");
}

void TestClosestIndex() {
    const std::vector<int64_t> times = {100, 1000, 5000};
    const std::vector<bool> all = {true, true, true};
    Check(log_state::ClosestIndex(1010, times, all, 300) == 1, "picks the nearest log within the window");
    Check(log_state::ClosestIndex(4000, times, all, 300) == -1, "returns -1 when nothing is within the window");
    const std::vector<bool> claimed = {true, false, true};
    Check(log_state::ClosestIndex(1010, times, claimed, 300) == -1, "skips logs already claimed by another client");
}

}  // namespace

int main() {
    TestJoinParsing();
    TestStartTimeParsing();
    TestNewFileEmitsEverything();
    TestPartialLinesAcrossWrites();
    TestExistingFileBackfillEmitsNothing();
    TestUnterminatedOldJoinNeverEmitted();
    TestTailStartingMidFile();
    TestRewrittenFileStartsOver();
    TestCreatedAfterStart();
    TestClosestIndex();
    std::printf("%d checks, %d failed\n", g_checks, g_failures);
    return g_failures;
}
