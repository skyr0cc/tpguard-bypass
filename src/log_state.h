#pragma once

// Pure per-file logic for Roblox Player logs. No Windows headers, so
// tests/feed_logic_test.cpp checks it on any host.
//
// Rule that keeps old JOINs out of the list: a LogFile keeps its read position for as
// long as the file exists. Text before that position is never emitted as a new JOIN.
// Only two things start a file at byte 0: the client was created after the feed started,
// or the file was rewritten (it got shorter).

#include <cstdint>
#include <string>
#include <vector>

#include "job_parse.h"

namespace log_state {

constexpr size_t kMaxPartialLine = 64 * 1024;
constexpr int64_t kCreatedSlackSeconds = 2;   // a client started this close to the feed start still counts as new

// True when a client log was created after the feed started, so every JOIN in it is new.
// Uses the start time in the file name when present, otherwise the file creation time.
inline bool CreatedAfterStart(bool hasNameTime, int64_t nameUnix, int64_t createdUnix, int64_t startUnix) {
    const int64_t when = hasNameTime ? nameUnix : createdUnix;
    return when >= startUnix - kCreatedSlackSeconds;
}

// Index of the value closest to `target` among usable entries, within maxDelta. -1 if none.
inline int ClosestIndex(int64_t target, const std::vector<int64_t>& values,
                        const std::vector<bool>& usable, int64_t maxDelta) {
    int best = -1;
    int64_t bestDelta = 0;
    for (size_t i = 0; i < values.size(); ++i) {
        if (!usable[i]) continue;
        const int64_t delta = values[i] > target ? values[i] - target : target - values[i];
        if (delta > maxDelta) continue;
        if (best < 0 || delta < bestDelta) {
            best = static_cast<int>(i);
            bestDelta = delta;
        }
    }
    return best;
}

// Reading state of one Player log file.
class LogFile {
public:
    uint64_t offset = 0;             // next byte to read from the file
    bool inGame = false;             // last JOIN in this file has no leave marker after it
    std::string currentJob;
    uint64_t currentPlace = 0;
    uint64_t joinedAtMs = 0;         // caller clock (ms) when the current JOIN was seen
    bool joinSeenLive = false;       // true when that JOIN arrived after the feed started

    // Learns the state from the end of an existing file. Emits nothing, and nothing that was
    // already in the file is ever emitted later: the read position is the file size, and
    // an unterminated last line counts as old too.
    // `tail` holds the file bytes from `tailStart` up to `fileSize`.
    void Backfill(const std::string& tail, uint64_t tailStart, uint64_t fileSize, uint64_t nowMs) {
        std::string text = tail;
        if (tailStart > 0) {
            // The first line of a partial tail may begin mid-line; drop it.
            const size_t newline = text.find('\n');
            text = newline == std::string::npos ? std::string() : text.substr(newline + 1);
        }
        partial_.clear();
        Consume(text, false, nowMs, nullptr);
        partial_.clear();
        offset = fileSize;
        joinSeenLive = false;
    }

    // Feeds newly read text. JOINs go to `joins` only when `emit` is true.
    void Consume(const std::string& text, bool emit, uint64_t nowMs, std::vector<job_parse::JoinEvent>* joins) {
        partial_ += text;
        size_t begin = 0;
        for (;;) {
            const size_t newline = partial_.find('\n', begin);
            if (newline == std::string::npos) break;
            std::string line = partial_.substr(begin, newline - begin);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            begin = newline + 1;
            HandleLine(line, emit, nowMs, joins);
        }
        partial_.erase(0, begin);
        if (partial_.size() > kMaxPartialLine) partial_.clear();
    }

    // The file was rewritten: start over from byte 0. Everything read after this is new.
    void Reset() { *this = LogFile(); }

private:
    void HandleLine(const std::string& line, bool emit, uint64_t nowMs, std::vector<job_parse::JoinEvent>* joins) {
        job_parse::JoinEvent join;
        if (job_parse::ParseJoinLine(line, join)) {
            inGame = true;
            currentJob = join.jobId;
            currentPlace = join.placeId;
            joinedAtMs = nowMs;
            joinSeenLive = emit;
            if (emit && joins != nullptr) joins->push_back(join);
            return;
        }
        if (inGame && job_parse::IsLeaveLine(line)) {
            inGame = false;
            currentJob.clear();
            currentPlace = 0;
        }
    }

    std::string partial_;            // bytes after the last newline, waiting for the rest of the line
};

}  // namespace log_state
