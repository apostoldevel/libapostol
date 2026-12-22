// src/core/crash_handler.cpp
//
// Fatal-signal crash reporter.
//
// Installs SA_SIGINFO + SA_ONSTACK handlers for SIGSEGV/SIGFPE/SIGILL/SIGBUS/SIGABRT.
// On crash:
//   1. Opens the error log file (if configured) with O_WRONLY | O_APPEND.
//   2. Writes a structured report to both stderr and the log file.
//   3. For each backtrace frame, calls addr2line for file:line resolution
//      (requires debug symbols in the binary; falls back to backtrace_symbols
//       + abi::__cxa_demangle if addr2line is unavailable or returns "??").
//   4. Re-raises the signal with SIG_DFL so the kernel generates a core dump.
//
// Death is guaranteed. The report calls what may take a lock the
// crashed code holds: a stack overflow lands inside malloc, and once the
// process has had a thread (curl's resolver) malloc locks its arena — the
// handler then waited on it forever, the worker never died, and the master,
// which only restarts what it reaps, never knew. So the handler arms alarm()
// first, and on expiry re-raises its own signal (the master logs 11, not 14;
// the core is not lost); the raw frames go out before anything that
// allocates or takes glibc's tz or locale locks; and what the first
// backtrace() would load (libgcc_s, by dlopen and malloc) is loaded when the
// handler is installed.
//
// Signal safety note:
//   The crash handler deliberately uses functions that are NOT in the
//   async-signal-safe set (popen, fprintf, abi::__cxa_demangle, ...).
//   This is intentional: we are about to terminate the process anyway, and
//   the only realistic alternative (purely async-safe I/O) cannot produce
//   demangled symbols or file:line information.  The approach is identical to
//   what glibc, nginx, PostgreSQL, and most production daemons do.

#include "apostol/crash_handler.hpp"
#include "apostol/logger.hpp"
#include "../log/json_line.hpp"

#include <cxxabi.h>
#include <execinfo.h>
#include <ucontext.h>

#include <csignal>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <exception>
#include <string_view>
#include <typeinfo>

#include <dlfcn.h>
#include <fcntl.h>
#include <cstdint>
#include <sys/prctl.h>
#include <unistd.h>

namespace apostol
{

// ─── Constants ───────────────────────────────────────────────────────────────

static constexpr int    kMaxFrames    = 64;
static constexpr size_t kAltStackSize = 65536; // 64 KiB — POSIX minimum is SIGSTKSZ
// How long the report may take before its own signal is raised again with
// the default action. 64 addr2line calls take about 1.5 s here; a report that
// hangs on a lock never finishes.
static constexpr unsigned kReportSeconds = 10;

// ─── Per-process alternate signal stack ──────────────────────────────────────
// Declared static so each translation unit that calls setup_crash_altstack()
// allocates its own buffer.  In practice only one TU links this file.

alignas(16) static char g_altstack[kAltStackSize];

// ─── Global crash log path ───────────────────────────────────────────────────
// Written only from the main thread (Application::run / config reload).
// Read only from the crash handler (single-threaded at that point).

static char g_log_path[4096] = {};

// The same file, opened when the path is set — in the master, before any child
// drops its privileges. The report opens the path first, so a log rotated
// since is followed; when that open is refused (a child that runs as another
// user and may not open a log root made), the report goes here. -1 — none.
static int g_log_fd = -1;

// ─── Low-level I/O helpers ───────────────────────────────────────────────────

// Async-signal-safe write of a C string to fd.
static void raw_write(int fd, const char* s) noexcept
{
    if (fd < 0 || !s) return;
    size_t len = ::strlen(s);
    while (len > 0)
    {
        ssize_t n = ::write(fd, s, len);
        if (n <= 0) return;
        s   += n;
        len -= (size_t)n;
    }
}

// A record's line, in a buffer that does not come from the heap. What does not
// fit is dropped: err_write() cuts its text so that everything does.
struct LineBuffer
{
    char        data[8192];
    std::size_t size{0};

    void append(const char* s, std::size_t n) noexcept
    {
        if (n > sizeof(data) - size)
            n = sizeof(data) - size;
        ::memcpy(data + size, s, n);
        size += n;
    }
};

// The report's text to stderr, in the format stderr has: as it stands, or one
// JSON record a line, a longer line in several. Allocates nothing.
static void err_write(std::string_view text) noexcept
{
    static constexpr std::size_t kMaxText = 1024; // six bytes each at most

    if (stderr_format() == LogFormat::text)
    {
        while (!text.empty())
        {
            const ssize_t n = ::write(STDERR_FILENO, text.data(), text.size());
            if (n <= 0) return;
            text.remove_prefix(static_cast<std::size_t>(n));
        }
        return;
    }

    while (!text.empty())
    {
        auto line = text.substr(0, text.find('\n'));
        text.remove_prefix(line.size() < text.size() ? line.size() + 1 : line.size());
        while (!line.empty())
        {
            static LineBuffer buf;
            buf.size = 0;
            const auto part = line.substr(0, kMaxText);
            json_line::record(buf, LogLevel::crit, static_cast<int>(::getpid()),
                              json_line::service(), part);
            json_line::write_whole(STDERR_FILENO, buf.data, buf.size);
            line.remove_prefix(part.size());
        }
    }
}

// backtrace_symbols_fd() writes text to a descriptor: in JSON, to a pipe that
// is read back, a frame at a time.
static void err_symbols(void* const* frames, int n_frames) noexcept
{
    if (stderr_format() == LogFormat::text)
    {
        ::backtrace_symbols_fd(frames, n_frames, STDERR_FILENO);
        return;
    }

    for (int i = 0; i < n_frames; ++i)
    {
        int fds[2];
        if (::pipe2(fds, O_CLOEXEC | O_NONBLOCK) != 0)
            return;
        ::backtrace_symbols_fd(frames + i, 1, fds[1]);
        ::close(fds[1]);
        static char text[8192];
        const ssize_t n = ::read(fds[0], text, sizeof(text));
        ::close(fds[0]);
        if (n > 0)
            err_write({text, static_cast<std::size_t>(n)});
    }
}

// printf-style write to stderr and a file descriptor (log_fd == -1 → skip).
// NOT async-signal-safe, but used only in the crash handler (we exit after).
[[gnu::format(printf, 2, 3)]]
static void emit(int log_fd, const char* fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    err_write(buf);
    if (log_fd >= 0) raw_write(log_fd, buf);
}

// ─── Symbol resolution ───────────────────────────────────────────────────────

// Demangle a C++ mangled symbol.  Returns the input on failure.
// Caller must free() the returned pointer only if it != input.
static const char* demangle(const char* sym, char* buf, size_t buf_sz)
{
    int status = 0;
    size_t n   = buf_sz;
    char* out  = abi::__cxa_demangle(sym, buf, &n, &status);
    return (status == 0 && out) ? out : sym;
}

// Extract the mangled symbol name from a backtrace_symbols() string.
// Format: "path(mangled_name+0xOFFSET) [0xADDR]"
// Returns true and fills 'sym' on success.
static bool extract_symbol(const char* bt_line, char* sym, size_t sym_sz)
{
    const char* lp = ::strchr(bt_line, '(');
    if (!lp) return false;
    const char* rp = ::strchr(lp, '+');
    if (!rp || rp == lp + 1) return false;
    size_t len = (size_t)(rp - lp - 1);
    if (len >= sym_sz) len = sym_sz - 1;
    ::memcpy(sym, lp + 1, len);
    sym[len] = '\0';
    return sym[0] != '\0';
}

// Call addr2line to resolve 'addr' to "function at file:line".
//
// For PIE binaries (ASLR), backtrace() returns absolute virtual addresses.
// addr2line needs the offset relative to the load base of the binary/library.
// We use dladdr() to obtain the load base (dli_fbase) and the object path
// (dli_fname), then compute: offset = addr - dli_fbase.
//
// Output format (addr2line -f -C -p): "function_name at file:line\n"
// Returns true if a useful result was obtained; fills func_out / loc_out.
static bool addr2line_resolve(void* addr,
                               char* func_out, size_t func_sz,
                               char* loc_out,  size_t loc_sz)
{
    func_out[0] = loc_out[0] = '\0';

    // Resolve load base + object file via dladdr
    Dl_info dl = {};
    if (!::dladdr(addr, &dl) || !dl.dli_fbase || !dl.dli_fname)
        return false;

    // Relative offset within the binary (works for both PIE and non-PIE)
    uintptr_t offset = (uintptr_t)addr - (uintptr_t)dl.dli_fbase;

    char cmd[1024];
    // -f: show function name  -C: demangle  -p: pretty-print  -e: binary
    ::snprintf(cmd, sizeof(cmd),
               "addr2line -e '%s' -f -C -p 0x%zx 2>/dev/null",
               dl.dli_fname, (size_t)offset);

    FILE* pipe = ::popen(cmd, "r");
    if (!pipe) return false;

    char buf[512] = {};
    bool ok = ::fgets(buf, sizeof(buf), pipe) != nullptr;
    ::pclose(pipe);

    if (!ok || buf[0] == '\0' || ::strncmp(buf, "??", 2) == 0)
        return false;

    // Strip trailing newline
    char* nl = ::strchr(buf, '\n');
    if (nl) *nl = '\0';

    // Split on " at " → function name + file:line
    char* at = ::strstr(buf, " at ");
    if (at)
    {
        size_t fn_len = (size_t)(at - buf);
        if (fn_len >= func_sz) fn_len = func_sz - 1;
        ::memcpy(func_out, buf, fn_len);
        func_out[fn_len] = '\0';

        const char* loc = at + 4;
        if (::strncmp(loc, "??", 2) == 0)
            loc_out[0] = '\0'; // no file:line — omit
        else
        {
            ::snprintf(loc_out, loc_sz, "%s", loc);
        }
    }
    else
    {
        ::snprintf(func_out, func_sz, "%s", buf);
    }

    return func_out[0] != '\0';
}

// ─── Crash handler ───────────────────────────────────────────────────────────

// The signal's description without gettext: strsignal() translates, and under
// any locale but C its first call allocates.
static const char* signal_name(int signo) noexcept
{
#if defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 32))
    const char* d = ::sigdescr_np(signo);
    return d ? d : "?";
#else
    return ::strsignal(signo);
#endif
}

// The signal being reported, for the report's time limit to die of.
static volatile sig_atomic_t g_crash_signo = 0;

// The report ran out of time — hung on a lock the crash holds. Die of the
// crash's own signal, as the report would have: default action, unblocked
// (it is blocked while its handler runs), raised. Async-signal-safe only.
static void crash_report_timeout(int)
{
    const int signo = g_crash_signo ? g_crash_signo : SIGKILL;
    struct sigaction sa = {};
    ::sigemptyset(&sa.sa_mask);
    sa.sa_handler = SIG_DFL;
    ::sigaction(signo, &sa, nullptr);
    sigset_t set;
    ::sigemptyset(&set);
    ::sigaddset(&set, signo);
    ::sigprocmask(SIG_UNBLOCK, &set, nullptr);
    ::raise(signo);
    ::_exit(128 + signo);   // not reached: the default action ends the process
}

static void crash_handler(int signo, siginfo_t* si, void* ctx)
{
    // ── Die whatever the report does ─────────────────────────────────────────
    // A time limit on the report, unblocked in this thread (a thread may have
    // it blocked by inheritance). All calls are async-signal-safe.
    g_crash_signo = signo;
    {
        struct sigaction sa = {};
        ::sigemptyset(&sa.sa_mask);
        sa.sa_handler = crash_report_timeout;
        sa.sa_flags   = SA_ONSTACK;
        ::sigaction(SIGALRM, &sa, nullptr);
        sigset_t set;
        ::sigemptyset(&set);
        ::sigaddset(&set, SIGALRM);
        ::sigprocmask(SIG_UNBLOCK, &set, nullptr);
        ::alarm(kReportSeconds);
    }

    // ── Resolve binary path ───────────────────────────────────────────────────
    char binary[512] = {};
    {
        ssize_t n = ::readlink("/proc/self/exe", binary, sizeof(binary) - 1);
        if (n > 0)  binary[n] = '\0';
        else        ::strncpy(binary, "?", sizeof(binary) - 1);
    }

    // ── Resolve process title (set via prctl PR_SET_NAME) ─────────────────────
    char proc_name[64] = {};
    ::prctl(PR_GET_NAME, proc_name, 0, 0, 0);

    // ── Instruction pointer (faulting instruction address) ────────────────────
    void* ip = nullptr;
#if   defined(__x86_64__)
    ip = reinterpret_cast<void*>(
             static_cast<ucontext_t*>(ctx)->uc_mcontext.gregs[REG_RIP]);
#elif defined(__i386__)
    ip = reinterpret_cast<void*>(
             static_cast<ucontext_t*>(ctx)->uc_mcontext.gregs[REG_EIP]);
#elif defined(__aarch64__)
    ip = reinterpret_cast<void*>(
             static_cast<ucontext_t*>(ctx)->uc_mcontext.pc);
#elif defined(__arm__)
    ip = reinterpret_cast<void*>(
             static_cast<ucontext_t*>(ctx)->uc_mcontext.arm_pc);
#endif
    (void)ctx; // suppress unused warning on unknown arches

    // ── Collect backtrace ─────────────────────────────────────────────────────
    void* frames[kMaxFrames];
    int n_frames = ::backtrace(frames, kMaxFrames);

    // ── Open log file (if configured) ─────────────────────────────────────────
    int log_fd = -1;
    bool own_fd = false;
    if (g_log_path[0] != '\0')
    {
        log_fd = ::open(g_log_path, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0644);
        own_fd = log_fd >= 0;
        if (!own_fd)
            log_fd = g_log_fd;
    }

    // ── Raw frames first ──────────────────────────────────────────────────────
    // Before the timestamp (localtime_r takes glibc's tz lock) and the signal's
    // name (strsignal goes through gettext and allocates under any locale but
    // C): nothing here allocates. backtrace_symbols_fd may still wait on the
    // loader's lock; the time limit above bounds that.
    err_write("\n-----BEGIN CRASH REPORT-----\n");
    if (log_fd >= 0) raw_write(log_fd, "\n-----BEGIN CRASH REPORT-----\n");
    emit(log_fd, "Signal %d, pid %d, %s — raw backtrace (%d frames):\n",
         signo, (int)::getpid(), proc_name, n_frames);
    err_symbols(frames, n_frames);
    if (log_fd >= 0)
        ::backtrace_symbols_fd(frames, n_frames, log_fd);

    // ── Timestamp ─────────────────────────────────────────────────────────────
    char ts[32] = {};
    {
        time_t t = ::time(nullptr);
        struct tm tm_buf;
        ::localtime_r(&t, &tm_buf);
        ::strftime(ts, sizeof(ts), "%Y/%m/%d %H:%M:%S", &tm_buf);
    }

    // ── Header ────────────────────────────────────────────────────────────────
    emit(log_fd, "\n%s | crit | %s (pid=%d)\n", ts, proc_name, (int)::getpid());
    emit(log_fd, "Signal             : %d (%s)\n", signo, signal_name(signo));
    emit(log_fd, "Fault address      : %p\n",      si->si_addr);
    if (ip)
        emit(log_fd, "Instruction pointer: %p\n",  ip);
    emit(log_fd, "Binary             : %s\n\n",    binary);

    // ── Backtrace ─────────────────────────────────────────────────────────────
    emit(log_fd, "Backtrace (%d frames):\n", n_frames);

    char** bt_syms = ::backtrace_symbols(frames, n_frames);

    for (int i = 0; i < n_frames; ++i)
    {
        char func_name[512] = {};
        char location[512]  = {};

        bool resolved = addr2line_resolve(frames[i],
                                          func_name, sizeof(func_name),
                                          location,  sizeof(location));
        if (resolved)
        {
            emit(log_fd, "  #%02d  %s\n", i, func_name);
            if (location[0])
                emit(log_fd, "       %s\n", location);
        }
        else
        {
            // Fallback: raw backtrace_symbols string, demangled if possible
            const char* raw = bt_syms ? bt_syms[i] : nullptr;
            if (raw)
            {
                char mangled[256] = {};
                char dm_buf[512]  = {};
                if (extract_symbol(raw, mangled, sizeof(mangled)))
                {
                    const char* dm = demangle(mangled, dm_buf, sizeof(dm_buf));
                    emit(log_fd, "  #%02d  %s\n", i, dm);
                }
                else
                {
                    emit(log_fd, "  #%02d  %s\n", i, raw);
                }
            }
            else
            {
                emit(log_fd, "  #%02d  %p\n", i, frames[i]);
            }
        }
    }

    ::free(bt_syms);

    // ── Footer ────────────────────────────────────────────────────────────────
    err_write("-----END CRASH REPORT-----\n");
    if (log_fd >= 0)
    {
        raw_write(log_fd, "-----END CRASH REPORT-----\n");
        if (own_fd)
            ::close(log_fd);
    }

    // ── Re-raise with default handler → core dump ─────────────────────────────
    struct sigaction sa = {};
    ::sigemptyset(&sa.sa_mask);
    sa.sa_handler = SIG_DFL;
    ::sigaction(signo, &sa, nullptr);
    ::raise(signo);
}

// ─── Uncaught exceptions ─────────────────────────────────────────────────────

// The runtime reports an exception nobody caught as text of its own; in JSON
// this is that report. The abort() goes on to the crash report.
[[noreturn]] static void json_terminate() noexcept
{
    if (std::exception_ptr eptr = std::current_exception())
    {
        char type[512];
        const std::type_info* t = abi::__cxa_current_exception_type();
        const char* name = t ? demangle(t->name(), nullptr, 0) : "?";
        ::snprintf(type, sizeof(type), "%s", name);
        try
        {
            std::rethrow_exception(eptr);
        }
        catch (const std::exception& e)
        {
            emit(-1, "terminate called after throwing an instance of '%s': %s\n", type, e.what());
        }
        catch (...)
        {
            emit(-1, "terminate called after throwing an instance of '%s'\n", type);
        }
    }
    else
        err_write("terminate called without an active exception\n");
    ::abort();
}

// ─── Public API ──────────────────────────────────────────────────────────────

void setup_crash_altstack() noexcept
{
    stack_t ss = {};
    ss.ss_sp    = g_altstack;
    ss.ss_size  = sizeof(g_altstack);
    ss.ss_flags = 0;
    ::sigaltstack(&ss, nullptr);
}

void set_crash_log_path(std::string_view log_file) noexcept
{
    if (log_file.empty())
    {
        g_log_path[0] = '\0';
        if (g_log_fd >= 0)
            ::close(g_log_fd);
        g_log_fd = -1;
        return;
    }
    size_t n = log_file.size();
    if (n >= sizeof(g_log_path))
        n = sizeof(g_log_path) - 1;
    ::memcpy(g_log_path, log_file.data(), n);
    g_log_path[n] = '\0';

    // The new file's descriptor, or — when it cannot be opened now — the one
    // held so far: a report in the old file is better than none.
    const int fd = ::open(g_log_path, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0644);
    if (fd >= 0)
    {
        if (g_log_fd >= 0)
            ::close(g_log_fd);
        g_log_fd = fd;
    }
}

void install_crash_handler(std::string_view log_file) noexcept
{
    set_crash_log_path(log_file);
    setup_crash_altstack();

    if (stderr_format() == LogFormat::json)
        std::set_terminate(json_terminate);

    // Load now what the handler's first backtrace() and localtime_r() would
    // load then — by dlopen and malloc, under a lock the crash may hold.
    // Installed in the master before fork, so every child inherits it loaded.
    {
        void* frame[1];
        ::backtrace(frame, 1);
        time_t t = ::time(nullptr);
        struct tm tm_buf;
        ::localtime_r(&t, &tm_buf);
    }

    struct sigaction sa = {};
    ::sigemptyset(&sa.sa_mask);
    sa.sa_sigaction = crash_handler;
    sa.sa_flags     = SA_SIGINFO | SA_ONSTACK;

    static constexpr int kCrashSignals[] =
        { SIGSEGV, SIGFPE, SIGILL, SIGBUS, SIGABRT };

    for (int sig : kCrashSignals)
        ::sigaction(sig, &sa, nullptr);
}

} // namespace apostol
