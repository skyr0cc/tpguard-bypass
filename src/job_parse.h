#pragma once

// Pure text parsing for Roblox Player log lines. No Windows headers, so it can be
// unit-checked on any host.

#include <cstdint>
#include <string>

namespace job_parse {

struct JoinEvent {
    std::string jobId;
    uint64_t placeId = 0;
};

// A job id is what Roblox prints between quotes: letters, digits, '-' or '_', 1..64 chars.
inline bool IsJobId(const std::string& value) {
    if (value.empty() || value.size() > 64) return false;
    for (char c : value) {
        const bool digit = c >= '0' && c <= '9';
        const bool lower = c >= 'a' && c <= 'z';
        const bool upper = c >= 'A' && c <= 'Z';
        if (!(digit || lower || upper || c == '-' || c == '_')) return false;
    }
    return true;
}

// Parses: ! Joining game '<jobId>' place <placeId> at <ip>
// Single or double quotes are accepted, matching the Python reference script.
inline bool ParseJoinLine(const std::string& line, JoinEvent& out) {
    static const std::string kPrefix = "! Joining game ";
    const size_t start = line.find(kPrefix);
    if (start == std::string::npos) return false;
    size_t p = start + kPrefix.size();
    if (p >= line.size()) return false;

    const char quote = line[p];
    if (quote != '\'' && quote != '"') return false;
    ++p;

    const size_t close = line.find(quote, p);
    if (close == std::string::npos) return false;
    const std::string jobId = line.substr(p, close - p);
    if (!IsJobId(jobId)) return false;
    p = close + 1;

    static const std::string kPlace = " place ";
    if (line.compare(p, kPlace.size(), kPlace) != 0) return false;
    p += kPlace.size();

    const size_t digitsStart = p;
    uint64_t placeId = 0;
    while (p < line.size() && line[p] >= '0' && line[p] <= '9') {
        const uint64_t digit = static_cast<uint64_t>(line[p] - '0');
        if (placeId > (UINT64_MAX - digit) / 10) return false;   // overflow guard
        placeId = placeId * 10 + digit;
        ++p;
    }
    if (p == digitsStart || placeId == 0) return false;

    static const std::string kAt = " at ";
    if (line.compare(p, kAt.size(), kAt) != 0) return false;

    out.jobId = jobId;
    out.placeId = placeId;
    return true;
}

// Lines that mean the client left its game and is back on the menu.
// Same patterns as LEAVE_RE in roblox_rejoin_1080p.py.
inline bool IsLeaveLine(const std::string& line) {
    static const char* const kMarkers[] = {
        "leaveUGCGameInternal",
        "Disconnection Notification",
        "NetworkClient:Remove",
        "game_leave",
    };
    for (const char* marker : kMarkers) {
        if (line.find(marker) != std::string::npos) return true;
    }
    return false;
}

}  // namespace job_parse
