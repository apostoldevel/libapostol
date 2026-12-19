// module_teardown_test — a module is destroyed while the event loop of its
// process still exists, in every role that runs modules: single, worker and
// helper. One case per run; this process drives, a forked child runs the
// application, and the verdict is read from the marks the modules leave.
//
// The module registers an eventfd with the loop it was given. Its destructor
// first looks whether that descriptor is still registered with an epoll
// instance of the process (/proc/self/fdinfo) and writes the answer, then
// takes the descriptor off the loop as any client of the loop does.
//
//   single  a single process, SIGTERM: its module is destroyed with the loop
//           alive, and the process exits 0.
//   master  a master with one worker and the helper, SIGTERM: the module of
//           the worker and the module of the helper are each destroyed with
//           their loop alive, and the master exits 0.
//   start_fails  a single process whose second module throws in on_start: the
//           first module is destroyed with the loop alive, the exit code is 1.
//   stop_throws  a worker whose second module throws in on_stop, SIGTERM: the
//           exception leaves the worker, and its first module is still
//           destroyed with the loop alive.
//   custom  a master with one worker and a custom process (a ProcessModule),
//           SIGTERM: the process module is destroyed with its loop alive, and
//           the master exits 0.
//   custom_start_fails  a process module that registers its descriptor and
//           then throws in on_start: it is destroyed with the loop alive.
//   custom_stop_throws  a process module that throws in on_stop, SIGTERM: the
//           exception leaves the custom process, and the module is still
//           destroyed with the loop alive.
//
// The custom cases need WITH_POSTGRESQL (custom processes do), not a server:
// no connection is configured.
//
// Usage: module_teardown_test <case> <dir>
// Exit: 0 pass, 1 fail, 2 usage.

#include "apostol/application.hpp"
#include "apostol/event_loop.hpp"
#include "apostol/module.hpp"
#ifdef WITH_POSTGRESQL
#include "apostol/process_module.hpp"
#endif

#include <fmt/format.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <stdexcept>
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

void check(bool ok, const std::string& what)
{
    std::printf("module_teardown_test: %s %s\n", ok ? "ok  " : "FAIL", what.c_str());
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

void write_file(const fs::path& p, const std::string& s)
{
    std::ofstream f(p, std::ios::trunc);
    f << s;
}

fs::path marks_file() { return g_dir / "marks"; }
fs::path error_log()  { return g_dir / "logs/error.log"; }
fs::path conf_file()  { return g_dir / "test.json"; }

bool wait_for(const std::function<bool()>& cond, std::chrono::milliseconds limit)
{
    const auto end = Clock::now() + limit;
    while (Clock::now() < end) {
        if (cond())
            return true;
        std::this_thread::sleep_for(50ms);
    }
    return cond();
}

// True when `fd` is registered with an epoll instance this process holds.
bool registered_with_epoll(int fd)
{
    std::error_code ec;
    for (const auto& e : fs::directory_iterator("/proc/self/fd", ec)) {
        std::error_code lec;
        const auto target = fs::read_symlink(e.path(), lec);
        if (lec || target.string() != "anon_inode:[eventpoll]")
            continue;
        std::ifstream info(fs::path("/proc/self/fdinfo") / e.path().filename());
        std::string line;
        while (std::getline(info, line)) {
            // "tfd:        7 events:       19 data: ..."
            if (line.rfind("tfd:", 0) != 0)
                continue;
            if (std::atoi(line.c_str() + 4) == fd)
                return true;
        }
    }
    return false;
}

// A module holding a descriptor in the loop of its process, as a client of
// the loop (an HTTP client, a timer) does.
class LoopProbe final : public Module
{
public:
    LoopProbe(EventLoop& loop, std::string role)
        : loop_(loop), role_(std::move(role))
    {
        fd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (fd_ >= 0)
            loop_.add_io(fd_, EPOLLIN, [](uint32_t) {});
        // The process has its signal handlers by now: the driver may stop it.
        std::ofstream f(marks_file(), std::ios::app);
        f << role_ << " started\n";
    }

    ~LoopProbe() override
    {
        if (fd_ < 0)
            return;
        {
            std::ofstream f(marks_file(), std::ios::app);
            f << role_ << ' ' << (registered_with_epoll(fd_) ? "alive" : "gone") << '\n';
        }
        loop_.remove_io(fd_);
        ::close(fd_);
    }

    std::string_view name() const override { return "LoopProbe"; }
    bool enabled() const override { return true; }
    bool execute(const HttpRequest&, HttpResponse&) override { return false; }

private:
    EventLoop&  loop_;
    std::string role_;
    int         fd_{-1};
};

// What the second module of a case does wrong — or, in a custom case, the
// process module.
enum class Fault { none, start, stop };
Fault g_fault = Fault::none;

bool custom_case();

class Faulty final : public Module
{
public:
    std::string_view name() const override { return "Faulty"; }
    bool enabled() const override { return true; }
    bool execute(const HttpRequest&, HttpResponse&) override { return false; }
    void on_start() override
    {
        if (g_fault == Fault::start)
            throw std::runtime_error("on_start refused by the test");
    }
    void on_stop() override
    {
        if (g_fault == Fault::stop)
            throw std::runtime_error("on_stop refused by the test");
    }
};

// A custom case: the application registers a ProcessProbe.
bool g_custom = false;

#ifdef WITH_POSTGRESQL
// A process module holding a descriptor in the loop of its custom process,
// from on_start on; what it does wrong is g_fault.

class ProcessProbe final : public ProcessModule
{
public:
    ~ProcessProbe() override
    {
        if (fd_ < 0 || loop_ == nullptr)
            return;
        {
            std::ofstream f(marks_file(), std::ios::app);
            f << "custom " << (registered_with_epoll(fd_) ? "alive" : "gone") << '\n';
        }
        loop_->remove_io(fd_);
        ::close(fd_);
    }

    std::string_view name() const override { return "ProcessProbe"; }

    void on_start(EventLoop& loop, Application&) override
    {
        loop_ = &loop;
        fd_   = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (fd_ >= 0)
            loop.add_io(fd_, EPOLLIN, [](uint32_t) {});
        {
            std::ofstream f(marks_file(), std::ios::app);
            f << "custom started\n";
        }
        if (g_fault == Fault::start)
            throw std::runtime_error("process on_start refused by the test");
    }

    void on_stop() override
    {
        if (g_fault == Fault::stop)
            throw std::runtime_error("process on_stop refused by the test");
    }

private:
    EventLoop* loop_{nullptr};
    int        fd_{-1};
};
#endif

class TestApp final : public Application
{
public:
    TestApp() : Application("module_teardown_test") {}

protected:
    void on_worker_start(EventLoop& loop) override
    {
        module_manager().add_module(
            std::make_unique<LoopProbe>(loop, role() == ProcessRole::single ? "single" : "worker"));
        if (g_fault != Fault::none && !custom_case())
            module_manager().add_module(std::make_unique<Faulty>());
        start_http_server(loop);
    }

    void on_helper_start(EventLoop& loop) override
    {
        module_manager().add_module(std::make_unique<LoopProbe>(loop, "helper"));
    }

#ifdef WITH_POSTGRESQL
    void create_custom_processes() override
    {
        if (g_custom)
            add_custom_process(std::make_unique<ProcessProbe>());
    }
#endif
};

pid_t start_app()
{
    std::fflush(stdout);
    const pid_t pid = ::fork();
    if (pid != 0)
        return pid;

    struct rlimit no_core{0, 0};
    ::setrlimit(RLIMIT_CORE, &no_core);

    std::vector<std::string> args{"module_teardown_test", "-p", g_dir.string() + "/",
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

// Exit code of `pid` within `limit`; -1 still running (killed), -2 a signal.
int wait_exit(pid_t pid, std::chrono::milliseconds limit)
{
    int status = 0;
    const bool done = wait_for([&] { return ::waitpid(pid, &status, WNOHANG) == pid; }, limit);
    if (!done) {
        ::kill(pid, SIGKILL);
        ::waitpid(pid, &status, 0);
        return -1;
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : -2;
}

int free_port()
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
    return port;
}

void config(const std::string& process)
{
    write_file(conf_file(), fmt::format(R"({{
  "workers": 1,
  "process": {{ {} }},
  "server": {{ "listen": "127.0.0.1", "port": {} }},
  "log": {{ "level": "notice", "file": "logs/error.log" }}
}}
)", process, free_port()));
}

bool marked(const std::string& what)
{
    return read_file(marks_file()).find(what + "\n") != std::string::npos;
}

void expect_marks(const std::vector<std::string>& roles)
{
    const auto marks = read_file(marks_file());
    for (const auto& r : roles)
        check(marks.find(r + " alive\n") != std::string::npos,
              fmt::format("the {} module is destroyed while its loop is alive", r));
    check(marks.find(" gone") == std::string::npos,
          "no module is destroyed after its loop (marks: " + marks.substr(0, 200) + ")");
}

void case_single()
{
    config(R"("master": false, "helper": false, "user": "")");
    const pid_t app = start_app();
    check(wait_for([] { return marked("single started"); }, 10s), "the single process starts");
    ::kill(app, SIGTERM);
    check(wait_exit(app, 20s) == 0, "SIGTERM: the single process exits 0");
    expect_marks({"single"});
}

void case_master()
{
    config(R"("master": true, "helper": true, "user": "")");
    const pid_t master = start_app();
    check(wait_for([] { return marked("worker started") && marked("helper started"); }, 10s),
          "the worker and the helper start");
    ::kill(master, SIGTERM);
    check(wait_exit(master, 20s) == 0, "SIGTERM: the master exits 0");
    expect_marks({"worker", "helper"});
}

void case_start_fails()
{
    g_fault = Fault::start;
    config(R"("master": false, "helper": false, "user": "")");
    const pid_t app = start_app();
    check(wait_exit(app, 20s) == 1, "a module refusing to start: the single process exits 1");
    expect_marks({"single"});
}

void case_stop_throws()
{
    g_fault = Fault::stop;
    config(R"("master": true, "helper": false, "user": "")");
    const pid_t master = start_app();
    check(wait_for([] { return marked("worker started"); }, 10s), "the worker starts");
    ::kill(master, SIGTERM);
    wait_exit(master, 20s);
    check(read_file(error_log()).find("on_stop refused by the test") != std::string::npos,
          "the exception of on_stop leaves the worker");
    expect_marks({"worker"});
}

#ifdef WITH_POSTGRESQL
void case_custom()
{
    g_custom = true;
    config(R"("master": true, "helper": false, "user": "")");
    const pid_t master = start_app();
    check(wait_for([] { return marked("worker started") && marked("custom started"); }, 10s),
          "the worker and the custom process start");
    ::kill(master, SIGTERM);
    check(wait_exit(master, 20s) == 0, "SIGTERM: the master exits 0");
    expect_marks({"worker", "custom"});
}

void case_custom_start_fails()
{
    g_custom = true;
    g_fault  = Fault::start;
    config(R"("master": true, "helper": false, "user": "")");
    const pid_t master = start_app();
    check(wait_for([] { return marked("custom started"); }, 10s), "the custom process starts");
    // The process leaves at once, and the master starts it again after a
    // while; each copy writes its module's mark on the way out.
    check(wait_for([] { return read_file(marks_file()).find("custom alive") != std::string::npos
                               || read_file(marks_file()).find("custom gone") != std::string::npos; }, 5s),
          "the module of the failed process is destroyed");
    ::kill(master, SIGTERM);
    check(wait_exit(master, 20s) == 0, "SIGTERM: the master exits 0");
    check(read_file(error_log()).find("process on_start refused by the test") != std::string::npos,
          "the exception of on_start is logged");
    expect_marks({"custom"});
}

void case_custom_stop_throws()
{
    g_custom = true;
    g_fault  = Fault::stop;
    config(R"("master": true, "helper": false, "user": "")");
    const pid_t master = start_app();
    check(wait_for([] { return marked("custom started"); }, 10s), "the custom process starts");
    ::kill(master, SIGTERM);
    check(wait_exit(master, 20s) >= 0, "SIGTERM: the master exits");
    check(read_file(error_log()).find("process on_stop refused by the test") != std::string::npos,
          "the exception of on_stop leaves the custom process");
    expect_marks({"custom"});
}
#endif

bool custom_case() { return g_custom; }

} // namespace

int main(int argc, char* argv[])
{
    if (argc != 3) {
        std::fprintf(stderr, "usage: module_teardown_test <single|master|start_fails|stop_throws|custom|custom_start_fails|custom_stop_throws> <dir>\n");
        return 2;
    }
    const std::string which = argv[1];
    g_dir = argv[2];
    std::error_code ec;
    fs::remove_all(g_dir, ec);
    fs::create_directories(g_dir / "logs");

    if (which == "single")
        case_single();
    else if (which == "master")
        case_master();
    else if (which == "start_fails")
        case_start_fails();
    else if (which == "stop_throws")
        case_stop_throws();
#ifdef WITH_POSTGRESQL
    else if (which == "custom")
        case_custom();
    else if (which == "custom_start_fails")
        case_custom_start_fails();
    else if (which == "custom_stop_throws")
        case_custom_stop_throws();
#endif
    else {
        std::fprintf(stderr, "unknown case: %s\n", which.c_str());
        return 2;
    }

    std::printf("module_teardown_test: %s\n", g_failed ? "FAILED" : "passed");
    return g_failed ? 1 : 0;
}
