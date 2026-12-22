#pragma once

#include <cstdint>
#include <fmt/format.h>
#include <functional>
#include <memory>
#include <mutex>
#include <source_location>
#include <string>
#include <string_view>
#include <vector>

namespace apostol
{

enum class LogLevel : int
{
    emerg = 0,  // system is unusable
    alert = 1,  // action must be taken immediately
    crit = 2,   // critical conditions
    error = 3,  // error conditions
    warn = 4,   // warning conditions
    notice = 5, // normal but significant condition
    info = 6,   // informational messages
    debug = 7   // debug-level messages
};

std::string_view level_name(LogLevel level) noexcept;
LogLevel level_from_string(std::string_view name);

// ─── Format of stderr ────────────────────────────────────────────────────────

// How this process writes its log to stderr: lines of text, or one JSON object
// a line — "time" (ISO 8601, UTC), "level" (DEBUG, INFO, WARN, ERROR), "msg",
// "pid", "service". One setting for everything of the process that writes
// there: every StderrTarget, the crash report, the messages before the
// configuration is read. Log files stay text. Application sets it from the
// environment variable LOG_FORMAT, with its own name as the service.
enum class LogFormat
{
    text,
    json
};

void set_stderr_format(LogFormat format, std::string_view service) noexcept;
LogFormat stderr_format() noexcept;

// A message to stderr past the loggers: as it stands in the text format, one
// record without its trailing newlines in JSON.
void write_stderr(LogLevel level, std::string_view text);

// ─── Log targets ─────────────────────────────────────────────────────────────

struct LogTarget
{
    virtual ~LogTarget() = default;
    virtual void write(LogLevel level, std::string_view message) = 0;
    // What Logger calls: line is the formatted line, message what was logged.
    virtual void write_record(LogLevel level, std::string_view line, std::string_view /*message*/)
    {
        write(level, line);
    }
    virtual void flush() {}
    virtual void reopen() {} // reopen file handles (called on SIGUSR1 / log rotation)
};

struct StderrTarget : LogTarget
{
    StderrTarget();
    void write(LogLevel level, std::string_view message) override;
    void write_record(LogLevel level, std::string_view line, std::string_view message) override;
private:
    bool is_tty_{false};
};

// A log file shared by every process of the application: the master opens
// error.log before fork() and the workers inherit the target, each process
// opens its PostgreSQL log (log.postgres, when named) after it. Rotation is therefore decided from the file,
// not from what this process has written: under a shared flock() on
// <path>.lock every write first follows the path to the file it names now
// (reopening when another process has rotated it, or logrotate has moved it —
// also with max_size 0) and checks the real size; the rotation itself —
// renaming the file away and creating a new one — runs under the exclusive
// lock, so no process writes into a file that is being rotated, and one
// rotation yields one backup. Compression runs outside the lock, from a
// staging name. Where the lock cannot be taken, size rotation is off.
struct FileTarget : LogTarget
{
    static constexpr std::uint64_t k_default_max_size = APP_DEFAULT_LOG_MAX_SIZE;
    static constexpr int k_default_max_backups = 5;

    explicit FileTarget(std::string path,
                        std::size_t max_size_bytes = k_default_max_size,
                        int max_backups = k_default_max_backups,
                        bool compress = true);
    ~FileTarget() override;

    void write(LogLevel level, std::string_view message) override;
    void flush() override;
    void reopen() override;

    void set_max_size(std::size_t bytes) noexcept { max_size_ = bytes; }
    void set_max_backups(int n) noexcept { max_backups_ = n; }
    void set_compress(bool c) noexcept { compress_ = c; }

private:
    std::string rotate();
    void finish_rotation(const std::string& staged);
    void shift_backups(const char* ext);
    void open_file();
    bool try_open_file();
    void follow_path();
    int lock_fd();
    static bool compress_file(const std::string& src, const std::string& dst);

    std::string path_;
    std::size_t max_size_;
    int max_backups_;
    bool compress_;
    int fd_{-1};
    std::size_t current_size_{0};
    std::uint64_t dev_{0};  // identity of the file fd_ is open on
    std::uint64_t ino_{0};
    int lock_fd_{-1};       // <path>.lock, flock()ed; per process
    int lock_pid_{0};
    int lock_errno_{0};
    bool lock_warned_{false};
};

struct SyslogTarget : LogTarget
{
    explicit SyslogTarget(std::string ident);
    ~SyslogTarget() override;

    void write(LogLevel level, std::string_view message) override;

private:
    std::string ident_;
};

// ─── Logger ──────────────────────────────────────────────────────────────────

class Logger
{
public:
    Logger() = default;
    ~Logger() = default;

    Logger(const Logger&) = delete;
    Logger& operator=(const Logger&) = delete;

    void add_target(std::unique_ptr<LogTarget> target);

    // Replace (or add) the FileTarget — removes all existing FileTargets first.
    // Safe to call on SIGHUP reload: path unchanged → no-op; path changed → reopen.
    void set_file_target(std::string path,
                         std::size_t max_size = FileTarget::k_default_max_size,
                         int max_backups = FileTarget::k_default_max_backups,
                         bool compress = true);

    void set_level(LogLevel level) noexcept { level_ = level; }
    LogLevel level() const noexcept { return level_; }

    void log(LogLevel level, std::string_view message);

    template<typename... Args>
    void log(LogLevel level, fmt::format_string<Args...> fmt, Args&&... args)
    {
        if (level > level_)
            return;
        log(level, fmt::format(fmt, std::forward<Args>(args)...));
    }

    // Convenience methods
    template<typename... Args>
    void emerg(fmt::format_string<Args...> fmt, Args&&... args)
    {
        log(LogLevel::emerg, fmt, std::forward<Args>(args)...);
    }

    template<typename... Args>
    void alert(fmt::format_string<Args...> fmt, Args&&... args)
    {
        log(LogLevel::alert, fmt, std::forward<Args>(args)...);
    }

    template<typename... Args>
    void crit(fmt::format_string<Args...> fmt, Args&&... args)
    {
        log(LogLevel::crit, fmt, std::forward<Args>(args)...);
    }

    template<typename... Args>
    void error(fmt::format_string<Args...> fmt, Args&&... args)
    {
        log(LogLevel::error, fmt, std::forward<Args>(args)...);
    }

    template<typename... Args>
    void warn(fmt::format_string<Args...> fmt, Args&&... args)
    {
        log(LogLevel::warn, fmt, std::forward<Args>(args)...);
    }

    template<typename... Args>
    void notice(fmt::format_string<Args...> fmt, Args&&... args)
    {
        log(LogLevel::notice, fmt, std::forward<Args>(args)...);
    }

    template<typename... Args>
    void info(fmt::format_string<Args...> fmt, Args&&... args)
    {
        log(LogLevel::info, fmt, std::forward<Args>(args)...);
    }

    template<typename... Args>
    void debug(fmt::format_string<Args...> fmt, Args&&... args)
    {
        log(LogLevel::debug, fmt, std::forward<Args>(args)...);
    }

    void flush();
    void reopen(); // reopen all FileTarget handles (log rotation support)

private:
    std::string format_message(LogLevel level, std::string_view message);

    std::vector<std::unique_ptr<LogTarget>> targets_;
    LogLevel level_{LogLevel::info};
    mutable std::mutex mutex_;
};

// ─── Global logger ───────────────────────────────────────────────────────────

Logger& global_logger() noexcept;

// Convenience free functions that forward to global_logger()
template<typename... Args>
void log_emerg(fmt::format_string<Args...> fmt, Args&&... args)
{
    global_logger().emerg(fmt, std::forward<Args>(args)...);
}

template<typename... Args>
void log_error(fmt::format_string<Args...> fmt, Args&&... args)
{
    global_logger().error(fmt, std::forward<Args>(args)...);
}

template<typename... Args>
void log_warn(fmt::format_string<Args...> fmt, Args&&... args)
{
    global_logger().warn(fmt, std::forward<Args>(args)...);
}

template<typename... Args>
void log_notice(fmt::format_string<Args...> fmt, Args&&... args)
{
    global_logger().notice(fmt, std::forward<Args>(args)...);
}

template<typename... Args>
void log_info(fmt::format_string<Args...> fmt, Args&&... args)
{
    global_logger().info(fmt, std::forward<Args>(args)...);
}

template<typename... Args>
void log_debug(fmt::format_string<Args...> fmt, Args&&... args)
{
    global_logger().debug(fmt, std::forward<Args>(args)...);
}

} // namespace apostol
