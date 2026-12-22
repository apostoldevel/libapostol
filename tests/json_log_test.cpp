// json_log_test — stderr in the JSON format (LOG_FORMAT=json).
//
//   record      quotes, line breaks, control characters and bytes that are not
//               UTF-8: one parseable line a record, valid text unchanged; the
//               eight levels as four; pid, service, time in UTC.
//   text        the default: the line and its layout as without the format, a
//               message past the loggers as it stands; a file is text in both.
//   shared      several processes, two threads each, write lines longer than PIPE_BUF into one
//               pipe: no line is mixed with another.
//   crash       the crash report is records on stderr, text in the log file;
//               an uncaught exception is a record too.
//   start       Application under LOG_FORMAT: a refused option, a missing
//               configuration; a value that is no format leaves text.
//
// Usage: json_log_test <case> <dir>
// Exit: 0 pass, 1 fail, 2 usage.

#include "apostol/application.hpp"
#include "apostol/crash_handler.hpp"
#include "apostol/logger.hpp"

#include <nlohmann/json.hpp>

#include <fcntl.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <regex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using namespace apostol;

namespace
{

int g_failed = 0;
fs::path g_dir;

void check(bool ok, const std::string& what)
{
    std::printf("json_log_test: %s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok)
        ++g_failed;
}

std::string read_file(const fs::path& p)
{
    std::ifstream f(p, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

struct Run
{
    std::string err;
    int status{0};
    pid_t pid{0};
};

// body() in a child whose stderr is a file.
Run in_child(const std::function<int()>& body)
{
    const auto file = g_dir / "stderr";
    std::fflush(stdout);
    Run run;
    run.pid = ::fork();
    if (run.pid == 0) {
        const int fd = ::open(file.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        ::dup2(fd, STDERR_FILENO);
        struct rlimit no_core{0, 0};
        ::setrlimit(RLIMIT_CORE, &no_core);
        ::_exit(body());
    }
    ::waitpid(run.pid, &run.status, 0);
    run.err = read_file(file);
    return run;
}

// Every line as an object; a line that is none fails the check and is shown.
std::vector<nlohmann::json> records(const std::string& text, const std::string& what)
{
    std::vector<nlohmann::json> out;
    std::istringstream in(text);
    std::string line;
    std::size_t bad = 0;
    while (std::getline(in, line)) {
        auto j = nlohmann::json::parse(line, nullptr, false);
        if (j.is_object() && j.size() == 5 && j["time"].is_string() && j["level"].is_string() &&
            j["msg"].is_string() && j["pid"].is_number_integer() && j["service"].is_string())
            out.push_back(std::move(j));
        else if (++bad == 1)
            std::printf("json_log_test: not a record: %.300s\n", line.c_str());
    }
    check(bad == 0 && !out.empty() && text.back() == '\n', what + ": every line is a record");
    return out;
}

void case_record()
{
    const std::string tricky = "say \"hi\" \\ back\nsecond\r\n\ttab \x01 \x1b[31m " + std::string(1, '\0') + "end";
    const std::string valid = "Привет, \xe2\x82\xac \xf0\x9f\x98\x80 \x7f";
    const std::map<std::string, std::string> broken = {
        {"cp1251 \xcf\xf0", "cp1251 \ufffd\ufffd"},
        {"cut \xd0", "cut \ufffd"},
        {"cut \xf0\x9f\x98|", "cut \ufffd\ufffd\ufffd|"},
        {"overlong \xc0\xaf", "overlong \ufffd\ufffd"},
        {"surrogate \xed\xa0\x80", "surrogate \ufffd\ufffd\ufffd"},
        {"above \xf4\x90\x80\x80", "above \ufffd\ufffd\ufffd\ufffd"},
    };

    const auto run = in_child([&] {
        set_stderr_format(LogFormat::json, "a \"service\"");
        Logger lg;
        lg.set_level(LogLevel::debug);
        lg.add_target(std::make_unique<StderrTarget>());
        for (int l = 0; l <= 7; ++l)
            lg.log(static_cast<LogLevel>(l), std::string_view("level"));
        lg.log(LogLevel::info, std::string_view(tricky));
        lg.log(LogLevel::info, std::string_view(valid));
        for (const auto& [in, _] : broken)
            lg.log(LogLevel::info, std::string_view(in));
        lg.log(LogLevel::info, std::string_view(""));
        write_stderr(LogLevel::error, "past the loggers\n");
        return 0;
    });

    const auto r = records(run.err, "record");
    if (r.size() != 8 + 2 + broken.size() + 2) {
        check(false, fmt::format("one line a record: {} lines", r.size()));
        return;
    }
    const char* levels[] = {"ERROR", "ERROR", "ERROR", "ERROR", "WARN", "INFO", "INFO", "DEBUG"};
    bool ok = true;
    for (std::size_t i = 0; i < 8; ++i)
        ok = ok && r[i]["level"] == levels[i];
    check(ok, "eight levels as four");
    check(r[8]["msg"] == tricky, "quotes, line breaks and control characters come back as they were");
    check(r[9]["msg"] == valid, "valid UTF-8 comes back as it was");
    std::size_t i = 10;
    for (const auto& [in, out] : broken) {
        check(r[i]["msg"] == out, "not UTF-8: " + out);
        ++i;
    }
    check(r[i]["msg"] == "", "an empty message");
    check(r[i + 1]["msg"] == "past the loggers" && r[i + 1]["level"] == "ERROR", "write_stderr() is a record");
    check(r[0]["pid"] == run.pid && r[0]["service"] == "a \"service\"", "pid and service");

    const std::string time = r[0]["time"];
    std::tm tm{};
    const char* rest = ::strptime(time.c_str(), "%Y-%m-%dT%H:%M:%S", &tm);
    const bool shape = std::regex_match(time, std::regex(R"(\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d\.\d{3}Z)"));
    check(shape && rest && std::abs(::timegm(&tm) - ::time(nullptr)) <= 5, "time is now, in UTC: " + time);
}

void case_text()
{
    const auto file = g_dir / "a.log";
    for (const bool json : {false, true}) {
        fs::remove(file);
        const auto run = in_child([&] {
            if (json)
                set_stderr_format(LogFormat::json, "svc");
            Logger lg;
            lg.add_target(std::make_unique<StderrTarget>());
            lg.set_file_target(file.string());
            lg.warn("one \"{}\"\ntwo", 1);
            write_stderr(LogLevel::error, "as it \"stands\"\n");
            return 0;
        });
        const std::string line =
            R"(\[\d{4}/\d\d/\d\d \d\d:\d\d:\d\d\] \[)" + std::to_string(run.pid) + R"(\] \[\d+\] warn: one "1"\ntwo\n)";
        if (json)
            check(records(run.err, "stderr beside a file").size() == 2, "two records on stderr");
        else
            check(std::regex_match(run.err, std::regex(line + R"(as it "stands"\n)")), "stderr is text by default");
        check(std::regex_match(read_file(file), std::regex(line)),
              json ? "the file is text beside JSON" : "the file is text");
    }
}

void case_shared()
{
    constexpr int writers = 6, threads = 2, lines = 75;
    const std::string body(20000, 'x');
    int fds[2];
    if (::pipe(fds) != 0)
        return check(false, "pipe");
    std::fflush(stdout);
    for (int w = 0; w < writers; ++w)
        if (::fork() == 0) {
            ::dup2(fds[1], STDERR_FILENO);
            ::close(fds[0]);
            ::close(fds[1]);
            set_stderr_format(LogFormat::json, "svc");
            // A logger a thread: a logger's own mutex does not cover the other.
            std::vector<std::jthread> pool;
            for (int t = 0; t < threads; ++t)
                pool.emplace_back([&] {
                    Logger lg;
                    lg.add_target(std::make_unique<StderrTarget>());
                    for (int i = 0; i < lines; ++i) {
                        lg.info("{}", body);
                        lg.info("short");
                    }
                });
            pool.clear();
            ::_exit(0);
        }
    ::close(fds[1]);
    std::string all;
    char buf[4096];
    ssize_t n;
    while ((n = ::read(fds[0], buf, sizeof(buf))) > 0)
        all.append(buf, static_cast<std::size_t>(n));
    ::close(fds[0]);
    while (::wait(nullptr) > 0) {}

    std::size_t whole = 0, brief = 0;
    for (const auto& r : records(all, "shared pipe")) {
        whole += r["msg"] == body;
        brief += r["msg"] == "short";
    }
    check(whole == writers * threads * lines && brief == writers * threads * lines,
          fmt::format("all lines are there and whole: {} long, {} short", whole, brief));
}

void case_crash()
{
    const auto log = g_dir / "crash.log";
    auto run = in_child([&] {
        set_stderr_format(LogFormat::json, "svc");
        install_crash_handler(log.string());
        ::raise(SIGSEGV);
        return 0;
    });
    check(WIFSIGNALED(run.status) && WTERMSIG(run.status) == SIGSEGV, "the process ends by its signal");
    const auto crash = records(run.err, "crash report");
    bool begin = false, end = false, frame = false, error = true;
    for (const auto& r : crash) {
        const std::string msg = r["msg"];
        begin = begin || msg == "-----BEGIN CRASH REPORT-----";
        end   = end || msg == "-----END CRASH REPORT-----";
        frame = frame || msg.find("json_log_test(") != std::string::npos;
        error = error && r["level"] == "ERROR" && r["pid"] == run.pid;
    }
    check(begin && end && frame && error, "the whole report, raw frames included, at ERROR");
    const auto text = read_file(log);
    check(text.starts_with("\n-----BEGIN CRASH REPORT-----\n") &&
          text.find("\n\nBacktrace (") != std::string::npos &&
          text.ends_with("-----END CRASH REPORT-----\n"), "the log file has it as text");

    run = in_child([&] {
        set_stderr_format(LogFormat::text, "svc");
        install_crash_handler(log.string());
        ::raise(SIGSEGV);
        return 0;
    });
    check(run.err.starts_with("\n-----BEGIN CRASH REPORT-----\nSignal 11, pid ") &&
          run.err.ends_with("-----END CRASH REPORT-----\n"), "text on stderr by default");

    run = in_child([&]() -> int {
        set_stderr_format(LogFormat::json, "svc");
        install_crash_handler("");
        const std::function<void()> fail = [] { throw std::runtime_error("a \"quoted\"\nreason"); };
        [&fail]() noexcept { fail(); }();
        return 0;
    });
    check(WIFSIGNALED(run.status) && WTERMSIG(run.status) == SIGABRT, "an uncaught exception aborts");
    records(run.err, "uncaught exception");
    check(run.err.find(R"(std::runtime_error': a \"quoted\")") != std::string::npos, "its type and text are there");
}

void case_start()
{
    const auto start = [](const char* format, std::vector<std::string> args) {
        return in_child([&] {
            ::setenv("LOG_FORMAT", format, 1);
            std::vector<char*> argv;
            for (auto& a : args)
                argv.push_back(a.data());
            argv.push_back(nullptr);
            Application app("svc");
            return app.run(static_cast<int>(args.size()), argv.data());
        });
    };
    const std::string missing = (g_dir / "no \"such\" file.json").string();

    auto run = start("json", {"svc", "--nonsense"});
    auto r = records(run.err, "a refused option");
    check(r.size() == 1 && r[0]["service"] == "svc" && r[0]["level"] == "ERROR" &&
          r[0]["msg"] == "svc: unknown option '--nonsense' (-h for help)", "one record names it");

    run = start("json", {"svc", "-p", g_dir.string() + "/", "-c", missing});
    records(run.err, "a missing configuration");
    check(WIFEXITED(run.status) && WEXITSTATUS(run.status) == 1, "exit code 1");

    run = start("json", {"svc", "-p", g_dir.string() + "/", "-s", "stop"});
    records(run.err, "a signal to nobody");

    for (const char* text : {"", "text"}) {
        run = start(text, {"svc", "--nonsense"});
        check(run.err == "svc: unknown option '--nonsense' (-h for help)\n",
              fmt::format("LOG_FORMAT='{}' is text", text));
    }
    run = start("xml", {"svc", "--nonsense"});
    check(run.err.find("LOG_FORMAT is 'xml'") != std::string::npos && run.err[0] == '[',
          "another value: a warning and text");
}

} // namespace

int main(int argc, char* argv[])
{
    const std::map<std::string, void (*)()> cases = {
        {"record", case_record}, {"text", case_text}, {"shared", case_shared},
        {"crash", case_crash},   {"start", case_start},
    };
    const auto it = argc == 3 ? cases.find(argv[1]) : cases.end();
    if (it == cases.end()) {
        std::fprintf(stderr, "usage: json_log_test <case> <dir>\n");
        return 2;
    }
    g_dir = fs::absolute(argv[2]);
    fs::remove_all(g_dir);
    fs::create_directories(g_dir);
    it->second();
    std::printf("json_log_test: %s — %s\n", argv[1], g_failed ? "FAIL" : "PASS");
    return g_failed ? 1 : 0;
}
