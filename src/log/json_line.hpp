#pragma once

// One log record as one line of JSON, built without allocating of its own:
// the crash handler writes through it too, into a fixed buffer. Out needs
// append(const char*, std::size_t).

#include "apostol/logger.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace apostol::json_line
{

// The four levels a log collector tells apart.
inline std::string_view level(LogLevel level) noexcept
{
    if (level <= LogLevel::error)
        return "ERROR";
    if (level == LogLevel::warn)
        return "WARN";
    if (level == LogLevel::debug)
        return "DEBUG";
    return "INFO"; // notice, info
}

// Length of the well-formed UTF-8 sequence s starts with (RFC 3629: no
// overlong forms, no surrogates, nothing above U+10FFFF); 0 — it is not one.
inline std::size_t utf8_length(std::string_view s) noexcept
{
    const auto at = [s](std::size_t i) { return static_cast<unsigned char>(s[i]); };
    const auto in = [&](std::size_t i, unsigned lo, unsigned hi) {
        return i < s.size() && at(i) >= lo && at(i) <= hi;
    };
    const unsigned c = at(0);
    if (c < 0x80)
        return 1;
    if (c >= 0xC2 && c <= 0xDF)
        return in(1, 0x80, 0xBF) ? 2 : 0;
    if (c >= 0xE0 && c <= 0xEF)
        return in(1, c == 0xE0 ? 0xA0 : 0x80, c == 0xED ? 0x9F : 0xBF) && in(2, 0x80, 0xBF) ? 3 : 0;
    if (c >= 0xF0 && c <= 0xF4)
        return in(1, c == 0xF0 ? 0x90 : 0x80, c == 0xF4 ? 0x8F : 0xBF) && in(2, 0x80, 0xBF) &&
               in(3, 0x80, 0xBF) ? 4 : 0;
    return 0;
}

template<typename Out>
void put(Out& out, std::string_view s)
{
    out.append(s.data(), s.size());
}

// s as the inside of a JSON string; a byte that is not UTF-8 becomes U+FFFD.
template<typename Out>
void escape(Out& out, std::string_view s)
{
    static constexpr char hex[] = "0123456789abcdef";
    while (!s.empty())
    {
        const auto c = static_cast<unsigned char>(s[0]);
        std::size_t n = 1;
        if (c == '"')
            put(out, "\\\"");
        else if (c == '\\')
            put(out, "\\\\");
        else if (c == '\n')
            put(out, "\\n");
        else if (c == '\r')
            put(out, "\\r");
        else if (c == '\t')
            put(out, "\\t");
        else if (c < 0x20)
        {
            const char u[] = {'\\', 'u', '0', '0', hex[c >> 4], hex[c & 15]};
            out.append(u, sizeof(u));
        }
        else if ((n = utf8_length(s)) != 0)
            out.append(s.data(), n);
        else
        {
            put(out, "\\ufffd");
            n = 1;
        }
        s.remove_prefix(n);
    }
}

// v in decimal, padded with zeros to width.
template<typename Out>
void number(Out& out, std::uint64_t v, std::size_t width = 1)
{
    char buf[20];
    std::size_t i = sizeof(buf);
    do
        buf[--i] = static_cast<char>('0' + v % 10);
    while ((v /= 10) != 0);
    while (sizeof(buf) - i < width)
        buf[--i] = '0';
    out.append(buf + i, sizeof(buf) - i);
}

// ISO 8601 in UTC, milliseconds. Not gmtime_r(): it takes glibc's tz lock,
// which the code that crashed may hold.
template<typename Out>
void time(Out& out, std::chrono::system_clock::time_point now)
{
    using namespace std::chrono;
    const auto day = floor<days>(now);
    const year_month_day date{day};
    const hh_mm_ss tod{floor<milliseconds>(now - day)};
    number(out, static_cast<std::uint64_t>(static_cast<int>(date.year())), 4);
    put(out, "-");
    number(out, static_cast<unsigned>(date.month()), 2);
    put(out, "-");
    number(out, static_cast<unsigned>(date.day()), 2);
    put(out, "T");
    number(out, static_cast<std::uint64_t>(tod.hours().count()), 2);
    put(out, ":");
    number(out, static_cast<std::uint64_t>(tod.minutes().count()), 2);
    put(out, ":");
    number(out, static_cast<std::uint64_t>(tod.seconds().count()), 2);
    put(out, ".");
    number(out, static_cast<std::uint64_t>(tod.subseconds().count()), 3);
    put(out, "Z");
}

// The record and its newline.
template<typename Out>
void record(Out& out, LogLevel lvl, int pid, std::string_view service, std::string_view message)
{
    put(out, "{\"time\":\"");
    time(out, std::chrono::system_clock::now());
    put(out, "\",\"level\":\"");
    put(out, level(lvl));
    put(out, "\",\"msg\":\"");
    escape(out, message);
    put(out, "\",\"pid\":");
    number(out, static_cast<std::uint64_t>(pid));
    put(out, ",\"service\":\"");
    escape(out, service);
    put(out, "\"}\n");
}

// The whole line to fd, not mixed with the lines of the other processes that
// share it: a pipe keeps a write whole up to PIPE_BUF (4096) only. A record
// lock is per process, released by its death and not inherited by fork(); it
// does not hold the threads of one process apart. Async-signal-safe. Where the lock is
// refused the line is written all the same.
void write_whole(int fd, const char* data, std::size_t size) noexcept;

// The service name of the records; a static buffer, for the crash handler.
std::string_view service() noexcept;

} // namespace apostol::json_line
