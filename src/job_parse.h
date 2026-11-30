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

// Days since 1970-01-01 for a proleptic Gregorian date (Howard Hinnant's algorithm).
inline int64_t DaysFromCivil(int64_t year, unsigned month, unsigned day) {
    year -= month <= 2 ? 1 : 0;
    const int64_t era = (year >= 0 ? year : year - 399) / 400;
    const unsigned yearOfEra = static_cast<unsigned>(year - era * 400);
    const unsigned dayOfYear = (153 * (month > 2 ? month - 3 : month + 9) + 2) / 5 + day - 1;
    const unsigned dayOfEra = yearOfEra * 365 + yearOfEra / 4 - yearOfEra / 100 + dayOfYear;
    return era * 146097 + static_cast<int64_t>(dayOfEra) - 719468;
}

// Roblox names each client log with the UTC start time of that client:
// "..._<yyyymmddThhmmssZ>_...". Returns the time as Unix seconds.
inline bool ParseLogStartUnix(const std::string& name, int64_t& unixSeconds) {
    auto isDigits = [](const char* text, size_t count) {
        for (size_t k = 0; k < count; ++k) {
            if (text[k] < '0' || text[k] > '9') return false;
        }
        return true;
    };
    auto number = [](const char* text, size_t count) {
        int64_t value = 0;
        for (size_t k = 0; k < count; ++k) value = value * 10 + (text[k] - '0');
        return value;
    };

    // Needs '_' + 16 characters + '_', so the loop stops 18 bytes before the end.
    for (size_t i = 0; i + 18 <= name.size(); ++i) {
        if (name[i] != '_' || name[i + 17] != '_') continue;
        const char* s = name.c_str() + i + 1;
        if (!isDigits(s, 8) || s[8] != 'T' || !isDigits(s + 9, 6) || s[15] != 'Z') continue;

        const int64_t year = number(s, 4);
        const unsigned month = static_cast<unsigned>(number(s + 4, 2));
        const unsigned day = static_cast<unsigned>(number(s + 6, 2));
        const int64_t hour = number(s + 9, 2);
        const int64_t minute = number(s + 11, 2);
        const int64_t second = number(s + 13, 2);
        if (month < 1 || month > 12 || day < 1 || day > 31 || hour > 23 || minute > 59 || second > 60) continue;

        unixSeconds = DaysFromCivil(year, month, day) * 86400 + hour * 3600 + minute * 60 + second;
        return true;
    }
    return false;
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
