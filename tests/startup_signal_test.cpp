// startup_signal_test — a signal that arrives while the process is starting,
// after its pid file is written and before its event loop takes signals. One
// case per run; this process drives, a forked child runs the application, and
// the verdict is read from its exit, its files and the processes it leaves.
//
// The application holds its own start at the point the case names until the
// signal has been sent, so the order does not depend on timing.
//
//   on_start      a master held in on_start(), before its first child. SIGTERM,
//                 SIGINT, SIGQUIT, each in a start of its own: exit 0, the pid
//                 file gone, no child left.
//   single        the same for a single process.
//   helper        the same for the helper running on its own.
//   before_loop   a master held between its last fork and its loop, the
//                 helper, a custom process and a worker running. SIGTERM: they
//                 are stopped as on any shutdown (on_stop runs), exit 0, the
//                 pid file gone, no child left.
//   reload        the same point, SIGHUP: the master stays up and reloads.
//   pid1          on_start and before_loop with the master as process 1 of a
//                 pid namespace, where a signal without a handler is dropped.
//                 Skipped where the namespace is refused.
//   child_mask    the helper, a custom process and a worker, at the start and
//                 after a respawn, run with none of the master's signals
//                 blocked but the ones their own loop takes; SIGUSR1 to the
//                 master, which forwards it, ends none of them.
//
// Usage: startup_signal_test <case> <dir>
// Exit: 0 pass, 1 fail, 77 skipped, 2 usage.

#include "apostol/application.hpp"
#include "apostol/event_loop.hpp"
#include "apostol/module.hpp"
#ifdef WITH_POSTGRESQL
#include "apostol/process_module.hpp"
#endif

#include <fmt/format.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sched.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using namespace apostol;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

namespace
{

int      g_failed = 0;
fs::path g_dir;

// Where the application holds its start.
enum class Hold { none, on_start, before_loop };
Hold g_hold = Hold::none;

void check(bool ok, const std::string& what)
{
    std::printf("startup_signal_test: %s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok)
        ++g_failed;
}

std::string read_file(const fs::path& p)
{
    std::ifstream f(p);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

std::size_t count_of(const std::string& text, const std::string& what)
{
    std::size_t n = 0;
    for (auto pos = text.find(what); pos != std::string::npos; pos = text.find(what, pos + 1))
        ++n;
    return n;
}

fs::path marks_file() { return g_dir / "marks"; }
fs::path held_file()  { return g_dir / "held"; }
fs::path sent_file()  { return g_dir / "sent"; }
fs::path conf_file()  { return g_dir / "test.json"; }
fs::path error_log()  { return g_dir / "logs/error.log"; }
fs::path pid_file()   { return g_dir / "logs/apostol-test.pid"; }

bool wait_for(const std::function<bool()>& cond, std::chrono::milliseconds limit)
{
    const auto end = Clock::now() + limit;
    while (Clock::now() < end) {
        if (cond())
            return true;
        std::this_thread::sleep_for(10ms);
    }
    return cond();
}

void mark(const std::string& what)
{
    std::ofstream f(marks_file(), std::ios::app);
    f << what << '\n';
}

std::size_t marks(const std::string& what) { return count_of(read_file(marks_file()), what + "\n"); }

// The application's side of the hold: say so, then wait for the driver.
void hold()
{
    std::ofstream(held_file()) << "held\n";
    wait_for([] { return fs::exists(sent_file()); }, 10s);
}

// Whether a child's mask holds a signal its own loop does not take: SIGHUP,
// SIGWINCH and SIGCHLD are the master's alone.
std::string mask_mark(const std::string& role)
{
    sigset_t now;
    ::sigprocmask(SIG_SETMASK, nullptr, &now);
    const bool blocked = sigismember(&now, SIGHUP) == 1 || sigismember(&now, SIGWINCH) == 1
                      || sigismember(&now, SIGCHLD) == 1;
    return role + (blocked ? " mask inherited" : " mask clear");
}

class Mark final : public Module
{
public:
    explicit Mark(std::string role) : role_(std::move(role)) {}
    std::string_view name() const override { return "Mark"; }
    bool enabled() const override { return true; }
    bool execute(const HttpRequest&, HttpResponse&) override { return false; }
    void on_start() override
    {
        mark(mask_mark(role_));
        mark(role_ + " started");
    }
    void on_stop() override { mark(role_ + " stopped"); }

private:
    std::string role_;
};

#ifdef WITH_POSTGRESQL
class CustomMark final : public ProcessModule
{
public:
    std::string_view name() const override { return "CustomMark"; }
    void on_start(EventLoop&, Application&) override
    {
        mark(mask_mark("custom"));
        mark("custom started");
    }
    void on_stop() override { mark("custom stopped"); }
};
#endif

class TestApp final : public Application
{
public:
    TestApp() : Application("startup_signal_test") {}

protected:
    void on_start() override
    {
        if (g_hold == Hold::on_start)
            hold();
    }

    void master_run() override
    {
        if (g_hold == Hold::before_loop) {
            wait_for([] { return marks("worker started") && marks("helper started")
                              && marks("custom started"); }, 10s);
            hold();
        }
        Application::master_run();
    }

    void on_worker_start(EventLoop&) override
    {
        module_manager().add_module(std::make_unique<Mark>("worker"));
    }

    void on_helper_start(EventLoop&) override
    {
        module_manager().add_module(std::make_unique<Mark>("helper"));
    }

    void create_custom_processes() override
    {
#ifdef WITH_POSTGRESQL
        add_custom_process(std::unique_ptr<ProcessModule>(std::make_unique<CustomMark>()));
#else
        add_custom_process("CustomMark", [](EventLoop&) {
            mark(mask_mark("custom"));
            mark("custom started");
        });
#endif
    }
};

[[noreturn]] void run_app()
{
    struct rlimit no_core{0, 0};
    ::setrlimit(RLIMIT_CORE, &no_core);

    std::vector<std::string> args{"startup_signal_test", "-p", g_dir.string() + "/",
                                  "-c", conf_file().string()};
    std::vector<char*> argv;
    for (auto& a : args)
        argv.push_back(a.data());
    argv.push_back(nullptr);

    int rc = 0;
    {
        TestApp app;
        rc = app.run(static_cast<int>(args.size()), argv.data());
    }
    std::fflush(stdout);
    ::_exit(rc);
}

// The application in a child of this process; process 1 of a new pid
// namespace when `pid1`. -1 with errno when it is refused.
pid_t start_app(bool pid1 = false)
{
    std::fflush(stdout);
    pid_t pid = 0;
    if (!pid1)
        pid = ::fork();
    else {
        const unsigned long ns = CLONE_NEWPID | (::geteuid() == 0 ? 0 : CLONE_NEWUSER);
        pid = static_cast<pid_t>(::syscall(SYS_clone, ns | SIGCHLD, nullptr, nullptr, nullptr, 0));
    }
    if (pid == 0)
        run_app();
    return pid;
}

// How `pid` ended within `limit`: "exit N", "signal N", or "still running"
// (it is killed then).
std::string wait_end(pid_t pid, std::chrono::milliseconds limit)
{
    int status = 0;
    if (!wait_for([&] { return ::waitpid(pid, &status, WNOHANG) == pid; }, limit)) {
        ::kill(pid, SIGKILL);
        ::waitpid(pid, &status, 0);
        return "still running";
    }
    return WIFEXITED(status) ? fmt::format("exit {}", WEXITSTATUS(status))
                             : fmt::format("signal {}", WTERMSIG(status));
}

// Processes the master left: this process is their subreaper, so they are its
// children now, running or not yet reaped. They are waited for, then killed.
int left_behind()
{
    int n = 0;
    std::vector<pid_t> left;
    std::ifstream f(fmt::format("/proc/self/task/{}/children", ::getpid()));
    for (pid_t p = 0; f >> p;) {
        left.push_back(p);
        ++n;
    }
    for (const pid_t p : left)
        std::printf("startup_signal_test:      left behind: pid %d, then %s\n",
                    static_cast<int>(p), wait_end(p, 5s).c_str());
    return n;
}

// What "process.master" and "process.helper" say.
bool g_master = true;
bool g_helper = true;

void config()
{
    int port = 0;
    if (int fd = ::socket(AF_INET, SOCK_STREAM, 0); fd >= 0) {
        sockaddr_in a{};
        a.sin_family      = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t len     = sizeof(a);
        if (::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0
            && ::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &len) == 0)
            port = ntohs(a.sin_port);
        ::close(fd);
    }
    std::ofstream(conf_file(), std::ios::trunc) << fmt::format(R"({{
  "workers": 1,
  "process": {{ "master": {}, "helper": {}, "user": "" }},
  "server": {{ "listen": "127.0.0.1", "port": {} }},
  "log": {{ "level": "notice", "file": "logs/error.log" }}
}}
)", g_master, g_helper, port);
}

// A start of its own: nothing of the one before is left in the files.
void fresh(Hold at)
{
    g_hold = at;
    for (const auto& p : {marks_file(), held_file(), sent_file(), error_log(), pid_file()})
        fs::remove(p);
    config();
}

// The application is held; `signum` is sent and the start goes on.
bool signal_held(pid_t app, int signum, const std::string& what)
{
    const bool held = wait_for([] { return fs::exists(held_file()); }, 15s);
    check(held, what + ": the start is held, the pid file written");
    check(fs::exists(pid_file()), what + ": the pid file is there");
    ::kill(app, signum);
    std::ofstream(sent_file()) << "sent\n";
    return held;
}

void stop_case(Hold at, int signum, const std::string& what, bool pid1 = false)
{
    fresh(at);
    const pid_t app = start_app(pid1);
    check(app > 0, what + ": the application is started");
    if (app <= 0)
        return;
    signal_held(app, signum, what);
    const auto end = wait_end(app, 10s);
    check(end == "exit 0", fmt::format("{}: it exits 0 ({})", what, end));
    check(!fs::exists(pid_file()), what + ": the pid file is gone");
    // The namespace takes its processes with it: nothing to look for there.
    if (!pid1) {
        const int left = left_behind();
        check(left == 0, fmt::format("{}: no child is left ({})", what, left));
    }
    if (at == Hold::before_loop) {
        check(marks("worker stopped") == 1, what + ": the worker's module is stopped");
        check(marks("helper stopped") == 1, what + ": the helper's module is stopped");
#ifdef WITH_POSTGRESQL
        check(marks("custom stopped") == 1, what + ": the custom process is stopped");
#endif
    }
}

void case_on_start()
{
    stop_case(Hold::on_start, SIGTERM, "SIGTERM");
    stop_case(Hold::on_start, SIGINT, "SIGINT");
    stop_case(Hold::on_start, SIGQUIT, "SIGQUIT");
}

void case_single()
{
    g_master = g_helper = false;
    case_on_start();
}

void case_helper()
{
    g_master = false;
    case_on_start();
}

void case_before_loop() { stop_case(Hold::before_loop, SIGTERM, "SIGTERM"); }

void case_reload()
{
    fresh(Hold::before_loop);
    const pid_t app = start_app();
    signal_held(app, SIGHUP, "SIGHUP");
    check(wait_for([] { return read_file(error_log()).find("SIGHUP received") != std::string::npos
                            && marks("worker started") == 2; }, 10s),
          "SIGHUP: the master reloads and starts a new worker");
    ::kill(app, SIGTERM);
    const auto end = wait_end(app, 10s);
    check(end == "exit 0", fmt::format("then SIGTERM: the master exits 0 ({})", end));
    check(left_behind() == 0, "no child is left");
}

int case_pid1()
{
    // Refused by the host's policy on namespaces: nothing to test here.
    std::fflush(stdout);
    const unsigned long ns = CLONE_NEWPID | (::geteuid() == 0 ? 0 : CLONE_NEWUSER);
    const auto probe = static_cast<pid_t>(::syscall(SYS_clone, ns | SIGCHLD, nullptr, nullptr, nullptr, 0));
    if (probe == 0)
        ::_exit(0);
    if (probe < 0) {
        std::printf("startup_signal_test: no pid namespace here (%s), skipped\n", std::strerror(errno));
        return 77;
    }
    ::waitpid(probe, nullptr, 0);

    stop_case(Hold::on_start, SIGTERM, "process 1, on_start", true);
    stop_case(Hold::before_loop, SIGTERM, "process 1, before the loop", true);
    return 0;
}

void case_child_mask()
{
    fresh(Hold::none);
    const pid_t app = start_app();
    const std::vector<std::string> roles{"worker", "helper", "custom"};
    const auto started = [&](std::size_t n) {
        return wait_for([&] {
            for (const auto& r : roles)
                if (marks(r + " started") < n)
                    return false;
            return true;
        }, 10s);
    };
    check(started(1), "the children start");

    // Each child killed: its successor is forked from inside the master's loop.
    std::ifstream f(fmt::format("/proc/{}/task/{}/children", app, app));
    for (pid_t p = 0; f >> p;)
        ::kill(p, SIGKILL);
    check(started(2), "the children are started again");
    for (const auto& r : roles)
        check(marks(r + " mask clear") == 2 && marks(r + " mask inherited") == 0,
              fmt::format("the {} runs without the master's mask, both times", r));

    // Each child says it reopens its logs, or is reported killed.
    ::kill(app, SIGUSR1);
    wait_for([] { const auto log = read_file(error_log());
                  return count_of(log, "reopening logs") >= 4
                      || log.find("killed by signal 10") != std::string::npos; }, 5s);
    const auto log = read_file(error_log());
    check(count_of(log, "reopening logs") == 4 && log.find("killed by signal 10") == std::string::npos,
          "SIGUSR1: the master and each child reopen their logs, none ends");

    ::kill(app, SIGTERM);
    const auto end = wait_end(app, 10s);
    check(end == "exit 0", fmt::format("SIGTERM: the master exits 0 ({})", end));
    check(left_behind() == 0, "no child is left");
}

} // namespace

int main(int argc, char* argv[])
{
    if (argc != 3) {
        std::fprintf(stderr, "usage: startup_signal_test <on_start|single|helper|before_loop|reload|pid1|child_mask> <dir>\n");
        return 2;
    }
    const std::string which = argv[1];
    g_dir = fs::absolute(argv[2]);
    std::error_code ec;
    fs::remove_all(g_dir, ec);
    fs::create_directories(g_dir / "logs");
    ::prctl(PR_SET_CHILD_SUBREAPER, 1);

    int rc = 0;
    if (which == "on_start")
        case_on_start();
    else if (which == "single")
        case_single();
    else if (which == "helper")
        case_helper();
    else if (which == "before_loop")
        case_before_loop();
    else if (which == "reload")
        case_reload();
    else if (which == "pid1")
        rc = case_pid1();
    else if (which == "child_mask")
        case_child_mask();
    else {
        std::fprintf(stderr, "unknown case: %s\n", which.c_str());
        return 2;
    }
    if (rc != 0)
        return rc;

    std::printf("startup_signal_test: %s\n", g_failed ? "FAILED" : "passed");
    return g_failed ? 1 : 0;
}
