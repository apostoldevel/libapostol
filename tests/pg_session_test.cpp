// pg_session_test — PgPool::set_session_timeout() against a scripted server
// that keeps idle_session_timeout as PostgreSQL does: a session that has
// asked for it and then sends nothing for that long is ended by the server.
//
// Each client is a process of its own: a pool of two connections and a
// LISTEN, with the limit at 4 s unless said otherwise. Run side by side:
//
//   live   — left running: no session of it is ended, and it is probed;
//   frozen — stopped by SIGSTOP once its sessions are up (a host gone without
//            closing its sockets): the server ends all three of them;
//   off    — the limit 0, stopped the same way: nothing is asked and nothing
//            is ended (the behaviour without the setting);
//   refuse — every probe is refused: the session is asked again after a wait
//            that doubles, not every quarter of the limit;
//   late   — the first probe of a session is accepted, every later one
//            refused: the session keeps its timeout, so it is still asked
//            every quarter of the limit and never ended.
//
// Usage: pg_session_test

#include "apostol/event_loop.hpp"
#include "apostol/pg.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using namespace apostol;
using namespace std::chrono_literals;

namespace
{

int g_failed = 0;

void check(bool ok, const std::string& what)
{
    if (!ok) {
        ++g_failed;
        std::printf("pg_session_test: FAIL %s\n", what.c_str());
    } else {
        std::printf("pg_session_test: ok   %s\n", what.c_str());
    }
}

long long now_ms()
{
    timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<long long>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

// ── The server ──────────────────────────────────────────────────────────────

bool read_n(int fd, void* buf, std::size_t n)
{
    auto* p = static_cast<char*>(buf);
    while (n > 0) {
        const ssize_t r = ::read(fd, p, n);
        if (r <= 0)
            return false;
        p += r;
        n -= static_cast<std::size_t>(r);
    }
    return true;
}

void write_all(int fd, const std::string& s)
{
    std::size_t off = 0;
    while (off < s.size()) {
        const ssize_t w = ::write(fd, s.data() + off, s.size() - off);
        if (w <= 0)
            return;
        off += static_cast<std::size_t>(w);
    }
}

std::string message(char type, const std::string& body)
{
    std::string m(1, type);
    const uint32_t len = htonl(static_cast<uint32_t>(body.size() + 4));
    m.append(reinterpret_cast<const char*>(&len), 4);
    return m + body;
}

std::string error_body(const char* severity, const char* code, const char* text)
{
    std::string b;
    b += 'S'; b += severity; b += '\0';
    b += 'V'; b += severity; b += '\0';
    b += 'C'; b += code;     b += '\0';
    b += 'M'; b += text;     b += '\0';
    b += '\0';
    return b;
}

// One connection. Reports "<ms> <app> <pid> <event>" lines: open, probe ok
// <seconds>, probe refused, ended (by the timeout), closed (by the client).
// The application_name of the startup packet names the client and its rules.
[[noreturn]] void session(int fd, int report)
{
    uint32_t len = 0;
    if (!read_n(fd, &len, 4))
        _exit(3);
    std::string startup(ntohl(len) - 4, '\0');
    if (!read_n(fd, startup.data(), startup.size()))
        _exit(3);
    std::string app = "?";
    for (std::size_t pos = 4; pos < startup.size() && startup[pos] != '\0';) {
        const std::string key(startup.c_str() + pos);
        pos += key.size() + 1;
        const std::string value(startup.c_str() + pos);
        pos += value.size() + 1;
        if (key == "application_name")
            app = value;
    }
    const std::string tag = " " + app + " " + std::to_string(::getpid()) + " ";
    auto say = [&](const std::string& event) {
        write_all(report, std::to_string(now_ms()) + tag + event + "\n");
    };

    say("open");
    write_all(fd, message('R', std::string("\0\0\0\0", 4)) + message('Z', "I"));

    int timeout_ms = 0;    // idle_session_timeout of this session; 0 — none
    int probes     = 0;
    for (;;) {
        pollfd p{fd, POLLIN, 0};
        const int r = ::poll(&p, 1, timeout_ms > 0 ? timeout_ms : -1);
        if (r == 0) {
            // As the server does: FATAL, then the connection is closed.
            say("ended");
            write_all(fd, message('E', error_body("FATAL", "25P03",
                "terminating connection due to idle-session timeout")));
            _exit(0);
        }
        char type = 0;
        if (!read_n(fd, &type, 1) || !read_n(fd, &len, 4)) {
            say("closed");
            _exit(0);
        }
        std::string body(ntohl(len) - 4, '\0');
        if (!read_n(fd, body.data(), body.size()) || type == 'X') {
            say("closed");
            _exit(0);
        }
        if (type != 'Q')
            continue;
        const std::string sql = body.substr(0, body.find('\0'));

        if (sql.find("idle_session_timeout") != std::string::npos) {
            ++probes;
            const bool refuse = app == "refuse" || (app == "late" && probes > 1);
            if (refuse) {
                // A failed statement leaves the setting as it was.
                say("probe refused");
                write_all(fd, message('E', error_body("ERROR", "42501", "refused")) + message('Z', "I"));
                continue;
            }
            const auto q = sql.find("'idle_session_timeout', '");
            const int s = q == std::string::npos ? 0 : std::atoi(sql.c_str() + q + 25);
            timeout_ms = s * 1000;
            say("probe ok " + std::to_string(s));
            write_all(fd, message('C', std::string("SELECT 1") + '\0') + message('Z', "I"));
            continue;
        }

        // One completion per statement of the batch (a reset ahead of a query).
        std::string out;
        std::size_t start = 0;
        while (start < sql.size()) {
            std::size_t end = sql.find(';', start);
            if (end == std::string::npos)
                end = sql.size();
            const std::string stmt = sql.substr(start, end - start);
            if (stmt.find_first_not_of(" \t\n") != std::string::npos)
                out += message('C', std::string(stmt.find("LISTEN") != std::string::npos ? "LISTEN" : "SELECT 0") + '\0');
            start = end + 1;
        }
        write_all(fd, out + message('Z', "I"));
    }
}

struct Server
{
    pid_t pid = -1;
    int   port = 0;
    int   report = -1;

    bool start()
    {
        const int lfd = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in a{};
        a.sin_family      = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t alen    = sizeof a;
        int p[2];
        if (lfd < 0 || ::bind(lfd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 || ::listen(lfd, 32) != 0
            || ::getsockname(lfd, reinterpret_cast<sockaddr*>(&a), &alen) != 0 || ::pipe(p) != 0)
            return false;
        port = ntohs(a.sin_port);
        pid  = ::fork();
        if (pid == 0) {
            ::prctl(PR_SET_PDEATHSIG, SIGKILL);   // never outlive the test
            ::close(p[0]);
            ::signal(SIGCHLD, SIG_IGN);   // sessions are not waited for
            for (;;) {
                const int fd = ::accept(lfd, nullptr, nullptr);
                if (fd < 0)
                    _exit(2);
                if (::fork() == 0) {
                    ::prctl(PR_SET_PDEATHSIG, SIGKILL);
                    ::close(lfd);
                    session(fd, p[1]);
                }
                ::close(fd);
            }
        }
        ::close(lfd);
        ::close(p[1]);
        report = p[0];
        return pid > 0;
    }

    std::string got;   // the report so far

    // Read what the sessions have reported, waiting up to @p wait for the first of it.
    void drain(std::chrono::milliseconds wait)
    {
        pollfd p{report, POLLIN, 0};
        char buf[4096];
        while (::poll(&p, 1, static_cast<int>(wait.count())) > 0) {
            const ssize_t r = ::read(report, buf, sizeof buf);
            if (r <= 0)
                break;
            got.append(buf, static_cast<std::size_t>(r));
            wait = 0ms;
        }
    }

    // Called once every client is gone: the sessions hold the pipe until
    // their connections close.
    std::string stop()
    {
        ::kill(pid, SIGTERM);
        ::waitpid(pid, nullptr, 0);
        char buf[4096];
        ssize_t r;
        while ((r = ::read(report, buf, sizeof buf)) > 0)
            got.append(buf, static_cast<std::size_t>(r));
        ::close(report);
        return got;
    }

    std::string conninfo(const std::string& app) const
    {
        return "host=127.0.0.1 port=" + std::to_string(port) + " application_name=" + app
             + " user=t dbname=t sslmode=disable gssencmode=disable connect_timeout=10";
    }
};

// ── The clients ─────────────────────────────────────────────────────────────

// A pool of two connections and a LISTEN, run until killed.
pid_t client(const Server& srv, const std::string& app, std::chrono::seconds limit)
{
    const pid_t pid = ::fork();
    if (pid != 0)
        return pid;
    ::prctl(PR_SET_PDEATHSIG, SIGKILL);   // stopped or not, gone with the test
    {
        EventLoop loop;
        PgPool pool{loop, srv.conninfo(app), 2, 2};
        pool.set_session_timeout(limit);
        pool.start();
        pool.listen("ch", [](std::string_view, std::string_view) {});
        for (;;)
            loop.run_for(100ms);
    }
}

struct Event
{
    long long   ms = 0;
    std::string app;
    long        pid = 0;
    std::string what;
};

std::vector<Event> parse(const std::string& got)
{
    std::vector<Event> out;
    std::istringstream in(got);
    std::string line;
    while (std::getline(in, line)) {
        std::istringstream l(line);
        Event e;
        l >> e.ms >> e.app >> e.pid;
        std::getline(l >> std::ws, e.what);
        out.push_back(std::move(e));
    }
    return out;
}

int count(const std::vector<Event>& ev, std::string_view app, std::string_view prefix)
{
    int n = 0;
    for (const auto& e : ev)
        if (e.app == app && std::string_view(e.what).starts_with(prefix))
            ++n;
    return n;
}

// The times of one event per session of a client, by session.
std::map<long, std::vector<long long>> times(const std::vector<Event>& ev, std::string_view app,
                                             std::string_view prefix)
{
    std::map<long, std::vector<long long>> out;
    for (const auto& e : ev)
        if (e.app == app && std::string_view(e.what).starts_with(prefix))
            out[e.pid].push_back(e.ms);
    return out;
}

} // namespace

int main()
{
    ::signal(SIGPIPE, SIG_IGN);

    Server srv;
    if (!srv.start()) {
        check(false, "a server");
        return 1;
    }

    const long long t0 = now_ms();
    const pid_t live   = client(srv, "live", 4s);
    const pid_t frozen = client(srv, "frozen", 4s);
    const pid_t off    = client(srv, "off", 0s);
    const pid_t refuse = client(srv, "refuse", 4s);
    const pid_t late   = client(srv, "late", 4s);

    // The sessions are up and asked (frozen's three have accepted the limit);
    // then two hosts go silent.
    for (const auto until = t0 + 15000; now_ms() < until;) {
        srv.drain(100ms);
        if (times(parse(srv.got), "frozen", "probe ok 4").size() == 3 && count(parse(srv.got), "off", "open") == 3)
            break;
    }
    std::this_thread::sleep_for(500ms);
    ::kill(frozen, SIGSTOP);
    ::kill(off, SIGSTOP);
    const long long stopped = now_ms();

    std::this_thread::sleep_for(16s);
    for (pid_t p : {live, frozen, off, refuse, late}) {
        ::kill(p, SIGKILL);
        ::waitpid(p, nullptr, 0);
    }
    const auto ev = parse(srv.stop());

    // live
    check(count(ev, "live", "open") == 3, "live: three sessions (" + std::to_string(count(ev, "live", "open")) + ")");
    check(count(ev, "live", "ended") == 0,
          "live: none ended by the server (" + std::to_string(count(ev, "live", "ended")) + ")");
    check(count(ev, "live", "probe ok") >= 3 * 8,
          "live: every session kept asked (" + std::to_string(count(ev, "live", "probe ok")) + " probes)");

    // frozen
    check(count(ev, "frozen", "open") == 3, "frozen: three sessions");
    check(times(ev, "frozen", "probe ok 4").size() == 3,
          "frozen: each asked for the limit before it stopped ("
          + std::to_string(times(ev, "frozen", "probe ok 4").size()) + " of 3)");
    check(count(ev, "frozen", "ended") == 3,
          "frozen: all three ended by the server (" + std::to_string(count(ev, "frozen", "ended")) + ")");
    for (const auto& [pid, at] : times(ev, "frozen", "ended"))
        check(at.front() - stopped <= 4000 + 1500,
              "frozen: session " + std::to_string(pid) + " ended " + std::to_string(at.front() - stopped)
              + " ms after the stop, within the limit");

    // off
    check(count(ev, "off", "open") == 3, "off: three sessions");
    check(count(ev, "off", "probe") == 0, "off: nothing asked");
    check(count(ev, "off", "ended") == 0, "off: none ended");

    // refuse: asked at the connect, then after 2, 4, 8 s of silence (a tick
    // of 0.5 s or two on top). Every quarter of the limit would be 14 or more.
    const auto refused = times(ev, "refuse", "probe refused");
    check(refused.size() == 3, "refuse: all three sessions asked (" + std::to_string(refused.size()) + ")");
    for (const auto& [pid, at] : refused) {
        std::string gaps;
        bool growing = at.size() >= 3 && at.size() <= 5;
        for (std::size_t i = 1; i < at.size(); ++i) {
            const long long gap = at[i] - at[i - 1];
            gaps += std::to_string(gap) + " ";
            if (i >= 2 && gap < (at[i - 1] - at[i - 2]) + 1000)
                growing = false;
        }
        check(growing, "refuse: session " + std::to_string(pid) + " asked " + std::to_string(at.size())
              + " times, each wait longer (gaps ms: " + gaps + ")");
    }
    check(count(ev, "refuse", "ended") == 0, "refuse: none ended");

    // late: the timeout stands after the first answer; asked on schedule.
    check(count(ev, "late", "ended") == 0,
          "late: none ended by the server (" + std::to_string(count(ev, "late", "ended")) + ")");
    for (const auto& [pid, at] : times(ev, "late", "probe")) {
        long long worst = 0;
        for (std::size_t i = 1; i < at.size(); ++i)
            worst = std::max(worst, at[i] - at[i - 1]);
        check(at.size() >= 8 && worst < 4000,
              "late: session " + std::to_string(pid) + " asked " + std::to_string(at.size())
              + " times, longest gap " + std::to_string(worst) + " ms");
    }

    std::printf("pg_session_test: ran %lld ms\n", now_ms() - t0);
    if (g_failed) {
        std::printf("pg_session_test: %d check(s) FAILED\n", g_failed);
        return 1;
    }
    std::printf("pg_session_test: all checks passed\n");
    return 0;
}
