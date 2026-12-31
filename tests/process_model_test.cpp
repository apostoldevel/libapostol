// process_model_test — the process model around the master: what a failed
// fork, a pid file, a daemon's umask, a failed privilege switch and a crash
// report do. One case per run; this process drives, a forked child runs the
// application, and the verdict is read from its exit, its files and its log.
//
//   fork_retry    a master and one worker. The master's process limit is set
//                 below what it holds and its worker killed: the master stays
//                 up, logs the refused fork and starts the worker once the
//                 limit is back. The same for a reload (SIGHUP). Then SIGTERM:
//                 exit 0, the pid file gone.
//   own_pid       the pid file names the starting process itself (a container
//                 started again): the start goes on. Naming another live
//                 process it is still refused.
//   pid_mode      -d with umask 0: the pid file is 0644, not writable by others.
//   privilege     "process.user" that cannot be switched to (getuid() reads 0
//                 here): the process ends with code 1 and says why, it does
//                 not serve on.
//   crash_fd      the crash report while the log cannot be opened by its path
//                 any more: it reaches the file through the descriptor opened
//                 when the path was set.
//   crash_reload  "log.file" changed and SIGHUP: a crash after it reports into
//                 the new file.
//   worker_sigint SIGINT to a worker: it stops as on SIGTERM and exits 0.
//   child_fds     a worker forked by a respawn holds no descriptor of the
//                 master's loop: one epoll instance and one signalfd, its own.
//   environ       the environment reads as before after ~Application.
//   args          "-s" without its value, an unknown option, "-w" last: the
//                 start is refused with code 1.
//   daemon_refused -d and a pid file naming another live process: the
//                 launcher exits 1, not 0.
//   fork_retry_nofd a refused respawn while the master has no descriptor
//                 left: it is tried again once the limits are back.
//   reload_spawn  SIGHUP starts the new workers through spawn_workers(), the
//                 application's own when it has one.
//   stop_kind     Application::terminating() in a module's on_stop(): false in a
//                 worker replaced on SIGHUP, true in one stopped by SIGTERM to
//                 the master and in a single process stopped by SIGINT.
//   privilege_stop a privilege switch that fails once the modules have
//                 started: their on_stop() runs before the exit with code 1.
//
// Usage: process_model_test <case> <dir>
// Exit: 0 pass, 1 fail, 77 skipped (run as root: limits and permissions do
// not hold for root), 2 usage.

#include "apostol/application.hpp"
#include "apostol/crash_handler.hpp"
#include "apostol/module.hpp"

#include <fmt/format.h>

#include <arpa/inet.h>
#include <grp.h>
#include <netinet/in.h>
#include <pwd.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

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

// The privilege switch runs only for root. The library's getuid() comes from
// here: 0 while g_fake_root, the real one otherwise.
static bool g_fake_root = false;
extern "C" uid_t getuid() noexcept
{
    return g_fake_root ? 0 : static_cast<uid_t>(::syscall(SYS_getuid));
}

namespace
{

int  g_failed = 0;
fs::path g_dir;

void check(bool ok, const std::string& what)
{
    std::printf("process_model_test: %s %s\n", ok ? "ok  " : "FAIL", what.c_str());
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

std::size_t count_of(const std::string& text, const std::string& what)
{
    std::size_t n = 0;
    for (auto pos = text.find(what); pos != std::string::npos; pos = text.find(what, pos + 1))
        ++n;
    return n;
}

fs::path error_log() { return g_dir / "logs/error.log"; }
fs::path pid_file()  { return g_dir / "logs/apostol-test.pid"; }
fs::path conf_file() { return g_dir / "test.json"; }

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

bool log_has(const std::string& what, std::size_t times = 1)
{
    return count_of(read_file(error_log()), what) >= times;
}

fs::path spawns_file()  { return g_dir / "spawns"; }
fs::path stopped_file() { return g_dir / "stopped"; }
fs::path kinds_file()   { return g_dir / "kinds"; }

// A worker module that leaves a mark when it is stopped.
class StopMark final : public Module
{
public:
    explicit StopMark(const Application& app) : app_(app) {}
    std::string_view name() const override { return "StopMark"; }
    bool enabled() const override { return true; }
    bool execute(const HttpRequest&, HttpResponse&) override { return false; }
    void on_stop() override
    {
        std::ofstream f(stopped_file(), std::ios::app);
        f << ::getpid() << '\n';
        std::ofstream k(kinds_file(), std::ios::app);
        k << ::getpid() << (app_.terminating() ? " terminating\n" : " replaced\n");
    }

private:
    const Application& app_;
};

class TestApp final : public Application
{
public:
    TestApp() : Application("process_model_test") {}

protected:
    void on_worker_start(EventLoop&) override
    {
        module_manager().add_module(std::make_unique<StopMark>(*this));
    }

    void spawn_workers() override
    {
        {
            std::ofstream f(spawns_file(), std::ios::app);
            f << "spawn_workers\n";
        }
        Application::spawn_workers();
    }
};

// The application in a child of this process, with -p and -c of the case and
// `extra` arguments; `before` runs in the child first.
template<class App = TestApp>
pid_t start_app(std::vector<std::string> extra = {}, std::function<void()> before = {})
{
    std::fflush(stdout);
    const pid_t pid = ::fork();
    if (pid != 0)
        return pid;

    // No core files from the crash cases.
    struct rlimit no_core{0, 0};
    ::setrlimit(RLIMIT_CORE, &no_core);
    if (before)
        before();

    std::vector<std::string> args{"process_model_test", "-p", g_dir.string() + "/",
                                  "-c", conf_file().string()};
    args.insert(args.end(), extra.begin(), extra.end());
    std::vector<char*> argv;
    for (auto& a : args)
        argv.push_back(a.data());
    argv.push_back(nullptr);

    int rc = 0;
    {
        App app;
        rc = app.run(static_cast<int>(args.size()), argv.data());
    }
    std::fflush(stdout);
    std::fflush(stderr);
    ::_exit(rc);
}

// Exit status of `pid` within `limit`; -1 when still running (it is killed).
int wait_exit(pid_t pid, std::chrono::milliseconds limit, int* signal_out = nullptr)
{
    int status = 0;
    const bool done = wait_for([&] { return ::waitpid(pid, &status, WNOHANG) == pid; }, limit);
    if (!done) {
        ::kill(pid, SIGKILL);
        ::waitpid(pid, &status, 0);
        return -1;
    }
    if (signal_out)
        *signal_out = WIFSIGNALED(status) ? WTERMSIG(status) : 0;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -2;
}

bool alive(pid_t pid)
{
    int status = 0;
    return ::waitpid(pid, &status, WNOHANG) == 0;
}

// A port nobody holds right now: the master binds a listener, validate()
// takes no 0. Nothing here serves on it.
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

void config(const std::string& process, const std::string& log_file = "logs/error.log")
{
    static const int port = free_port();
    write_file(conf_file(), fmt::format(R"({{
  "workers": 1,
  "process": {{ {} }},
  "server": {{ "listen": "127.0.0.1", "port": {} }},
  "log": {{ "level": "notice", "file": "{}" }}
}}
)", process, port, log_file));
}

class ConfigApp final : public Application
{
public:
    ConfigApp() : Application("process_model_test") {}

    void validate_config(const Config& candidate, const AppSettings& settings,
                         std::vector<ValidationError>& errors) const override
    {
        if (candidate.get_int("capacity") < settings.workers)
            errors.push_back({"capacity", "too small for the worker count"});
    }

    void on_start() override { write_file(g_dir / "started", "yes"); }
    void on_reload() override { write_file(g_dir / "reloaded", "yes"); }
    void on_worker_start(EventLoop&) override
    {
        std::ofstream(spawns_file(), std::ios::app) << ::getpid() << '\n';
    }

    ~ConfigApp() override
    {
        if (fs::exists(g_dir / "started"))
            write_file(g_dir / "active", config().json().at("capacity").dump());
    }
};

void config_capacity(bool master, const nlohmann::json& value)
{
    config(fmt::format(R"("master": {}, "helper": false, "user": "")", master));
    auto json = nlohmann::json::parse(read_file(conf_file()));
    json["capacity"] = value;
    write_file(conf_file(), json.dump());
}

void case_validate_start()
{
    const auto refused = [](std::vector<std::string> args, const char* what) {
        const auto pid = start_app<ConfigApp>(args, [] {
            if (!std::freopen((g_dir / "stderr").c_str(), "w", stderr))
                ::_exit(2);
        });
        const int rc = pid > 0 ? wait_exit(pid, 3s) : -1;
        const auto diagnostic = read_file(g_dir / "stderr");
        std::printf("%s", diagnostic.c_str());
        check(rc == 1 && diagnostic.find("capacity") != std::string::npos, what);
        check(!fs::exists(g_dir / "started") && !fs::exists(spawns_file()), "no role started");
    };
    config_capacity(false, 0);
    refused({"-t"}, "-t refuses capacity");
    config_capacity(false, "bad");
    refused({"-t", "-w", "300"}, "a typed getter error joins the settings errors");
    check(read_file(g_dir / "stderr").find("[workers]") != std::string::npos,
          "the worker count error is also reported");
    refused({}, "start refuses capacity");
}

void case_validate_config(bool master)
{
    config_capacity(master, 2);
    const auto pid = start_app<ConfigApp>();
    if (pid <= 0) {
        check(false, "fork for reload");
        return;
    }
    check(wait_for([] { return !read_file(spawns_file()).empty(); }, 10s), "worker ready");
    const auto initial = read_file(spawns_file());
    config_capacity(master, master ? nlohmann::json("bad") : nlohmann::json(0));
    ::kill(pid, SIGHUP);
    check(wait_for([] { return log_has("config reload failed") || fs::exists(g_dir / "reloaded"); }, 5s)
          && log_has("capacity") && !fs::exists(g_dir / "reloaded"), "reload refuses capacity");
    pid_t worker = 0;
    std::istringstream(initial) >> worker;
    check(worker > 0 && ::kill(worker, 0) == 0 && read_file(spawns_file()) == initial
          && ::kill(pid, 0) == 0, "same processes after reload");
    ::kill(pid, SIGTERM);
    check(wait_exit(pid, 15s) == 0 && read_file(g_dir / "active") == "2",
          "original capacity still active at shutdown");
}

// ─── fork_retry ──────────────────────────────────────────────────────────────

bool set_nproc(pid_t pid, rlim_t soft)
{
    struct rlimit old{};
    if (::prlimit(pid, RLIMIT_NPROC, nullptr, &old) != 0)
        return false;
    struct rlimit rl{soft, old.rlim_max};
    return ::prlimit(pid, RLIMIT_NPROC, &rl, nullptr) == 0;
}

void case_fork_retry()
{
    config(R"("master": true, "helper": false, "user": "")");
    const pid_t master = start_app();
    const std::string spawned = "spawned worker 'worker#1'";
    check(wait_for([&] { return log_has(spawned); }, 10s), "the worker is spawned");

    struct rlimit nproc{};
    ::prlimit(master, RLIMIT_NPROC, nullptr, &nproc);

    // The worker's pid from the line "spawned worker 'worker#1' pid=N".
    const auto worker_pid = [&](std::size_t nth) -> pid_t {
        const auto text = read_file(error_log());
        std::size_t pos = std::string::npos;
        for (std::size_t i = 0, from = 0; i < nth; ++i, from = pos + 1)
            if ((pos = text.find(spawned, from)) == std::string::npos)
                return 0;
        const auto at = text.find("pid=", pos);
        return at == std::string::npos ? 0 : static_cast<pid_t>(std::atoi(text.c_str() + at + 4));
    };

    // 1. A respawn the kernel refuses.
    const pid_t worker = worker_pid(1);
    check(worker > 1 && worker != master, fmt::format("the worker's pid is read from the log ({})", worker));
    if (worker <= 1 || worker == master) {
        ::kill(master, SIGKILL);
        ::waitpid(master, nullptr, 0);
        return;
    }
    check(set_nproc(master, 1), "the master's process limit lowered");
    ::kill(worker, SIGKILL);
    check(wait_for([&] { return log_has("cannot start worker 'worker#1'"); }, 5s),
          "the refused fork is logged");
    std::this_thread::sleep_for(500ms);
    check(alive(master), "the master stays up after a refused respawn");
    set_nproc(master, nproc.rlim_cur);
    check(wait_for([&] { return log_has(spawned, 2); }, 15s),
          "the worker is started again once the limit is back");

    // 2. A reload the kernel refuses.
    check(set_nproc(master, 1), "the master's process limit lowered again");
    ::kill(master, SIGHUP);
    check(wait_for([&] { return log_has("cannot start worker 'worker#1'", 2); }, 5s),
          "the refused fork of the reload is logged");
    std::this_thread::sleep_for(500ms);
    check(alive(master), "the master stays up after a refused reload");
    set_nproc(master, nproc.rlim_cur);
    check(wait_for([&] { return log_has(spawned, 3); }, 15s),
          "the new worker is started once the limit is back");

    ::kill(master, SIGTERM);
    check(wait_exit(master, 15s) == 0, "SIGTERM: the master exits 0");
    check(!fs::exists(pid_file()), "the pid file is removed");
}

// ─── fork_retry_nofd, reload_spawn, privilege_stop ───────────────────────────

pid_t nth_worker(std::size_t nth);

void case_fork_retry_nofd()
{
    config(R"("master": true, "helper": false, "user": "")");
    const pid_t master = start_app();
    const std::string spawned = "spawned worker 'worker#1'";
    check(wait_for([&] { return log_has(spawned); }, 10s), "the worker is spawned");
    const pid_t worker = nth_worker(1);
    if (worker <= 1 || worker == master) {
        check(false, fmt::format("the worker's pid is read from the log ({})", worker));
        ::kill(master, SIGKILL);
        ::waitpid(master, nullptr, 0);
        return;
    }
    struct rlimit nproc{}, nofile{};
    ::prlimit(master, RLIMIT_NPROC, nullptr, &nproc);
    ::prlimit(master, RLIMIT_NOFILE, nullptr, &nofile);
    // No descriptor above what the master holds now: no timer can be made.
    int top = 0;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(fmt::format("/proc/{}/fd", master), ec))
        top = std::max(top, std::atoi(e.path().filename().c_str()));
    struct rlimit low{static_cast<rlim_t>(top + 1), nofile.rlim_max};
    check(set_nproc(master, 1) && ::prlimit(master, RLIMIT_NOFILE, &low, nullptr) == 0,
          fmt::format("the master's limits lowered (processes 1, descriptors {})", top + 1));
    ::kill(worker, SIGKILL);
    check(wait_for([&] { return log_has("cannot start worker 'worker#1'"); }, 5s),
          "the refused fork is logged");
    std::this_thread::sleep_for(1500ms);
    set_nproc(master, nproc.rlim_cur);
    ::prlimit(master, RLIMIT_NOFILE, &nofile, nullptr);
    check(alive(master), "the master stays up");
    check(wait_for([&] { return log_has(spawned, 2); }, 15s),
          "the worker is started again once the limits are back");
    ::kill(master, SIGTERM);
    check(wait_exit(master, 15s) == 0, "SIGTERM: the master exits 0");
}

void case_reload_spawn()
{
    config(R"("master": true, "helper": false, "user": "")");
    const pid_t master = start_app();
    check(wait_for([&] { return log_has("spawned worker 'worker#1'"); }, 10s), "the worker is spawned");
    ::kill(master, SIGHUP);
    check(wait_for([&] { return log_has("spawned worker 'worker#1'", 2); }, 10s),
          "SIGHUP: a new worker is spawned");
    const auto calls = count_of(read_file(spawns_file()), "spawn_workers");
    check(calls == 2, fmt::format("both through the application's spawn_workers() ({} calls)", calls));
    ::kill(master, SIGTERM);
    check(wait_exit(master, 15s) == 0, "SIGTERM: the master exits 0");
}

void case_stop_kind()
{
    const auto stopped_as = [](pid_t pid, const char* kind) {
        return wait_for([&] { return count_of(read_file(kinds_file()), fmt::format("{} {}\n", pid, kind)) == 1; }, 10s);
    };

    config(R"("master": true, "helper": false, "user": "")");
    const pid_t master = start_app();
    check(wait_for([&] { return nth_worker(1) > 1; }, 10s), "the worker is spawned");
    const pid_t first = nth_worker(1);
    ::kill(master, SIGHUP);
    check(stopped_as(first, "replaced"), "SIGHUP: the worker it replaces is not terminating");
    check(wait_for([&] { return nth_worker(2) > 1; }, 10s), "the new worker is spawned");
    const pid_t second = nth_worker(2);
    ::kill(master, SIGTERM);
    check(wait_exit(master, 15s) == 0, "SIGTERM: the master exits 0");
    check(stopped_as(second, "terminating"), "SIGTERM: the worker is terminating");

    config(R"("master": false, "helper": false, "user": "")");
    const pid_t single = start_app();
    check(wait_for([&] { return log_has(fmt::format("single process started (pid={})", single)); }, 10s),
          "the single process starts");
    ::kill(single, SIGINT);
    check(wait_exit(single, 15s) == 0, "SIGINT: the single process exits 0");
    check(stopped_as(single, "terminating"), "SIGINT: the single process is terminating");
}

void case_privilege_stop()
{
    for (const char* process : {R"("master": false, "helper": false)", R"("master": true, "helper": false)"}) {
        fs::remove(error_log());
        fs::remove(stopped_file());
        config(fmt::format(R"({}, "user": "no-such-user-apostol-test", "group": "")", process));
        const pid_t pid = start_app({}, [] { g_fake_root = true; });
        const bool master = std::string(process).find("\"master\": true") != std::string::npos;
        if (master) {
            // The worker fails its start and is respawned with a backoff: one is enough.
            check(wait_for([&] { return fs::exists(stopped_file()); }, 10s),
                  "worker: the started module is stopped before the exit");
            ::kill(pid, SIGTERM);
            wait_exit(pid, 15s);
        } else {
            check(wait_exit(pid, 10s) == 1, "single: the process ends with code 1");
            check(fs::exists(stopped_file()), "single: the started module is stopped before the exit");
        }
        check(log_has("cannot drop privileges: user 'no-such-user-apostol-test' not found"),
              "and the reason is logged");
    }
}

// ─── own_pid ─────────────────────────────────────────────────────────────────

void case_own_pid()
{
    config(R"("master": false, "helper": false, "user": "")");

    // The pid file names the process that starts.
    const pid_t own = start_app({}, [] { write_file(pid_file(), fmt::format("{}\n", ::getpid())); });
    check(wait_for([&] { return log_has("single process started"); }, 10s),
          "a pid file naming the process itself does not stop its start");
    ::kill(own, SIGTERM);
    check(wait_exit(own, 10s) == 0, "it runs and exits 0 on SIGTERM");

    // The pid file names another live process (this one): refused, as ever.
    fs::remove(error_log());
    write_file(pid_file(), fmt::format("{}\n", ::getpid()));
    const pid_t other = start_app();
    check(wait_exit(other, 10s) == 1, "a pid file naming another live process: the start is refused");
    check(log_has("is already running"), "and says so");
    fs::remove(pid_file());
}

// ─── pid_mode ────────────────────────────────────────────────────────────────

void case_pid_mode()
{
    config(R"("master": false, "helper": false, "user": "")");
    const pid_t launcher = start_app({"-d"}, [] { ::umask(0); });
    check(wait_exit(launcher, 10s) == 0, "-d: the launcher exits 0");
    check(wait_for([&] { return log_has("single process started"); }, 10s), "the daemon runs");

    struct stat st{};
    const bool have = ::stat(pid_file().c_str(), &st) == 0;
    check(have, "the daemon writes its pid file");
    const unsigned mode = have ? (st.st_mode & 07777) : 0;
    check(mode == 0644, fmt::format("the pid file is 0644 under umask 0 (it is {:o})", mode));

    const pid_t daemon = static_cast<pid_t>(std::atoi(read_file(pid_file()).c_str()));
    if (daemon > 1)
        ::kill(daemon, SIGTERM);
    check(wait_for([&] { return !fs::exists(pid_file()); }, 10s), "the daemon stops on SIGTERM");
}

// ─── privilege ───────────────────────────────────────────────────────────────

void case_privilege()
{
    // A user that does not exist.
    config(R"("master": false, "helper": false, "user": "no-such-user-apostol-test", "group": "")");
    pid_t pid = start_app({}, [] { g_fake_root = true; });
    check(wait_exit(pid, 10s) == 1, "an unknown process.user: the process ends with code 1");
    check(log_has("cannot drop privileges: user 'no-such-user-apostol-test' not found"),
          "and logs why");

    // A user that exists, and a switch the kernel refuses (not root in fact).
    const struct passwd* pw = ::getpwnam("nobody");
    if (!pw) {
        std::printf("process_model_test: no user 'nobody' — the refused switch not run\n");
        return;
    }
    fs::remove(error_log());
    config(R"("master": false, "helper": false, "user": "nobody", "group": "")");
    pid = start_app({}, [] { g_fake_root = true; });
    check(wait_exit(pid, 10s) == 1, "a refused setgid(): the process ends with code 1");
    check(log_has("cannot drop privileges: setgid("), "and logs why");
}

// ─── crash_fd ────────────────────────────────────────────────────────────────

void case_crash_fd()
{
    const fs::path log = g_dir / "logs/crash.log";
    write_file(log, "");
    std::fflush(stdout);
    const pid_t pid = ::fork();
    if (pid == 0) {
        struct rlimit no_core{0, 0};
        ::setrlimit(RLIMIT_CORE, &no_core);
        install_crash_handler(log.string());
        // From here the path is refused to this process, as to a child that
        // runs as another user than the one that made the log.
        ::chmod(log.c_str(), 0444);
        ::raise(SIGSEGV);
        ::_exit(0);
    }
    int sig = 0;
    wait_exit(pid, 30s, &sig);
    ::chmod(log.c_str(), 0644);
    check(sig == SIGSEGV, "the child ends by its signal");
    check(read_file(log).find("-----END CRASH REPORT-----") != std::string::npos,
          "the report reaches the log it may not open any more");
}

// ─── crash_reload ────────────────────────────────────────────────────────────

void case_crash_reload()
{
    config(R"("master": false, "helper": false, "user": "")", "logs/a.log");
    const pid_t pid = start_app();
    const fs::path a = g_dir / "logs/a.log", b = g_dir / "logs/b.log";
    check(wait_for([&] { return read_file(a).find("single process started") != std::string::npos; }, 10s),
          "the process runs, logging into a.log");

    config(R"("master": false, "helper": false, "user": "")", "logs/b.log");
    ::kill(pid, SIGHUP);
    check(wait_for([&] { return fs::exists(b); }, 10s), "SIGHUP: the log moves to b.log");
    std::this_thread::sleep_for(200ms);

    ::kill(pid, SIGSEGV);
    int sig = 0;
    wait_exit(pid, 30s, &sig);
    check(sig == SIGSEGV, "the process ends by its signal");
    check(read_file(b).find("-----END CRASH REPORT-----") != std::string::npos,
          "the crash report is in the new log");
    check(read_file(a).find("CRASH REPORT") == std::string::npos, "and not in the old one");
}

// ─── worker_sigint, child_fds ────────────────────────────────────────────────

pid_t nth_worker(std::size_t nth)
{
    const std::string spawned = "spawned worker 'worker#1'";
    const auto text = read_file(error_log());
    std::size_t pos = std::string::npos;
    for (std::size_t i = 0, from = 0; i < nth; ++i, from = pos + 1)
        if ((pos = text.find(spawned, from)) == std::string::npos)
            return 0;
    const auto at = text.find("pid=", pos);
    return at == std::string::npos ? 0 : static_cast<pid_t>(std::atoi(text.c_str() + at + 4));
}

// How many descriptors of `pid` link to `what` ("anon_inode:[eventpoll]").
int fds_of(pid_t pid, const std::string& what)
{
    int n = 0;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(fmt::format("/proc/{}/fd", pid), ec)) {
        std::error_code lec;
        if (fs::read_symlink(e.path(), lec).string() == what)
            ++n;
    }
    return n;
}

void case_worker_sigint()
{
    config(R"("master": true, "helper": false, "user": "")");
    const pid_t master = start_app();
    check(wait_for([&] { return nth_worker(1) > 1; }, 10s), "the worker is spawned");
    const pid_t worker = nth_worker(1);
    if (worker > 1 && worker != master)
        ::kill(worker, SIGINT);
    check(wait_for([&] { return log_has(fmt::format("(pid={}) exited with code 0", worker)); }, 10s),
          "SIGINT to a worker: it stops as on SIGTERM and exits 0");
    check(!log_has(fmt::format("(pid={}) killed by signal", worker)), "it is not killed by the signal");
    ::kill(master, SIGTERM);
    check(wait_exit(master, 15s) == 0, "the master exits 0");
}

void case_child_fds()
{
    config(R"("master": true, "helper": false, "user": "")");
    const pid_t master = start_app();
    check(wait_for([&] { return nth_worker(1) > 1; }, 10s), "the worker is spawned");
    const pid_t first = nth_worker(1);
    if (first > 1 && first != master)
        ::kill(first, SIGKILL);
    check(wait_for([&] { return nth_worker(2) > 1; }, 10s), "the master forks its successor from its loop");
    const pid_t second = nth_worker(2);
    std::this_thread::sleep_for(500ms);
    const int epolls = second > 1 ? fds_of(second, "anon_inode:[eventpoll]") : -1;
    const int sigfds = second > 1 ? fds_of(second, "anon_inode:[signalfd]") : -1;
    check(epolls == 1, fmt::format("the successor holds one epoll instance, its own ({})", epolls));
    check(sigfds == 1, fmt::format("and one signalfd ({})", sigfds));
    ::kill(master, SIGTERM);
    check(wait_exit(master, 15s) == 0, "the master exits 0");
}

// ─── environ ─────────────────────────────────────────────────────────────────

void case_environ()
{
    config(R"("master": false, "helper": false, "user": "")");
    ::setenv("APOSTOL_TEST_ENV", "the value", 1);
    std::fflush(stdout);
    const pid_t pid = ::fork();
    if (pid == 0) {
        std::string a0 = "process_model_test", a1 = "-v";
        char* argv[] = {a0.data(), a1.data(), nullptr};
        {
            TestApp app;
            app.run(2, argv);
        }
        // The freed block, if it was freed, is taken again and overwritten.
        std::vector<std::unique_ptr<char[]>> blocks;
        for (int i = 0; i < 64; ++i) {
            for (std::size_t size : {std::size_t(1) << 10, std::size_t(1) << 12, std::size_t(1) << 14}) {
                blocks.emplace_back(new char[size]);
                std::memset(blocks.back().get(), 'Z', size);
            }
        }
        const char* v = ::getenv("APOSTOL_TEST_ENV");
        ::_exit(v && std::string(v) == "the value" ? 0 : 1);
    }
    check(wait_exit(pid, 10s) == 0, "the environment reads as before after ~Application");
}

// ─── args ────────────────────────────────────────────────────────────────────

void case_args()
{
    config(R"("master": false, "helper": false, "user": "")");
    for (const std::vector<std::string>& extra : {std::vector<std::string>{"-s"},
                                                  std::vector<std::string>{"--bogus-option"},
                                                  std::vector<std::string>{"-w"}}) {
        fs::remove(error_log());
        const pid_t pid = start_app(extra);
        const int rc = wait_exit(pid, 5s);
        check(rc == 1, fmt::format("'{}': refused with code 1 (rc {})", extra.front(), rc));
        check(!log_has("single process started"), fmt::format("'{}': nothing starts", extra.front()));
    }
}

// ─── daemon_refused ──────────────────────────────────────────────────────────

void case_daemon_refused()
{
    config(R"("master": false, "helper": false, "user": "")");
    write_file(pid_file(), fmt::format("{}\n", ::getpid()));   // another live process
    const pid_t launcher = start_app({"-d"});
    check(wait_exit(launcher, 10s) == 1, "-d: a refused start is the launcher's exit code 1");
    fs::remove(pid_file());
}

} // namespace

int main(int argc, char* argv[])
{
    if (argc != 3) {
        std::fprintf(stderr, "usage: process_model_test <case> <dir>\n");
        return 2;
    }
    const std::string name = argv[1];
    g_dir = fs::absolute(argv[2]);

    if (::geteuid() == 0) {
        std::printf("process_model_test: run as root — limits and permissions do not hold, skipped\n");
        return 77;
    }

    std::error_code ec;
    fs::remove_all(g_dir, ec);
    fs::create_directories(g_dir / "logs");

    if      (name == "fork_retry")   case_fork_retry();
    else if (name == "own_pid")      case_own_pid();
    else if (name == "pid_mode")     case_pid_mode();
    else if (name == "privilege")    case_privilege();
    else if (name == "crash_fd")     case_crash_fd();
    else if (name == "crash_reload") case_crash_reload();
    else if (name == "worker_sigint")  case_worker_sigint();
    else if (name == "child_fds")      case_child_fds();
    else if (name == "environ")        case_environ();
    else if (name == "validate_start") case_validate_start();
    else if (name == "validate_master") case_validate_config(true);
    else if (name == "validate_single") case_validate_config(false);
    else if (name == "args")           case_args();
    else if (name == "daemon_refused") case_daemon_refused();
    else if (name == "fork_retry_nofd") case_fork_retry_nofd();
    else if (name == "reload_spawn")   case_reload_spawn();
    else if (name == "stop_kind")      case_stop_kind();
    else if (name == "privilege_stop") case_privilege_stop();
    else {
        std::fprintf(stderr, "process_model_test: unknown case '%s'\n", name.c_str());
        return 2;
    }

    std::printf("process_model_test: %s — %s (log %s)\n", name.c_str(),
                g_failed ? "FAIL" : "PASS", error_log().c_str());
    return g_failed ? 1 : 0;
}
