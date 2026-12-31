#include "apostol/application.hpp"
#include "apostol/crash_handler.hpp"
#ifdef WITH_POSTGRESQL
#include "apostol/custom_process.hpp"
#include "apostol/process_module.hpp"
#endif
#include "apostol/http.hpp"
#include "apostol/node.hpp"
#include "apostol/settings.hpp"
#include "apostol/tcp.hpp"
#ifdef WITH_POSTGRESQL
#include "apostol/pg.hpp"
#endif
#include "apostol/websocket.hpp"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fmt/format.h>
#include <fstream>
#include <initializer_list>
#include <memory>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <system_error>

#include <fcntl.h>
#include <locale.h>
#include <pwd.h>
#include <grp.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

namespace apostol
{

// ─── safe_log_level ──────────────────────────────────────────────────────────
//
// level_from_string throws on an unknown or empty value, and AppSettings::validate()
// reports a bad log.level without correcting it. A typo there must not take down a
// worker that the master will then respawn forever.

// worker#3 → 3; every other process 0. The number survives a respawn and a
// reload (the new worker#3 is named as the old one), a slot does not.
static int process_number(ProcessRole role, std::string_view name) noexcept
{
    if (role != ProcessRole::worker)
        return 0;
    const auto pos = name.rfind('#');
    if (pos == std::string_view::npos)
        return 0;
    int n = 0;
    const auto* first = name.data() + pos + 1;
    const auto* last  = name.data() + name.size();
    const auto [ptr, ec] = std::from_chars(first, last, n);
    return ec == std::errc{} && ptr == last ? n : 0;
}

static LogLevel safe_log_level(const std::string& name)
{
    try {
        return level_from_string(name);
    } catch (const std::exception&) {
        return LogLevel::notice;
    }
}


// ─── Construction ────────────────────────────────────────────────────────────

Application::Application(std::string_view name) : name_(name), logger_(std::make_unique<Logger>())
{
    // Sync name_ into settings so set_info() and app_name() are consistent
    settings_.name = name_;
    // Default config_file_ from settings (CMake defaults already resolved in AppSettings ctor)
    config_file_ = settings_.conf_file;

    // Default: log to stderr at info level until config is loaded
    logger_->add_target(std::make_unique<StderrTarget>());
    logger_->set_level(LogLevel::info);

    // The format of stderr comes from the environment, not from the
    // configuration: the lines written before that file is read — the ones
    // that refuse it among them — are in the format too.
    {
        const char* env = std::getenv("LOG_FORMAT");
        const std::string_view format = env ? env : "";
        set_stderr_format(format == "json" ? LogFormat::json : LogFormat::text, name_);
        if (!format.empty() && format != "json" && format != "text")
            logger_->warn("LOG_FORMAT is '{}', neither json nor text: the log is text", format);
    }

    // Every loop of the process — master, worker, helper, custom — reports
    // what it tolerated (EventLoop::modify_io) to the error log. The logger
    // lives as long as the Application; fork keeps the pointer valid.
    EventLoop::set_diagnostics(logger_.get());
}

Application::~Application()
{
    EventLoop::unset_diagnostics(logger_.get());
    // os_environ_ is not freed: environ points into it, and the environment
    // is the process's, not this object's — getenv() after the destructor
    // read freed memory. It is allocated once per process (init_setproctitle).
}

// ─── set_info ────────────────────────────────────────────────────────────────

void Application::set_info(std::string_view name,
                            std::string_view version,
                            std::string_view description)
{
    if (!name.empty())        { settings_.name    = name;    name_ = settings_.name; }
    if (!version.empty())     settings_.version     = version;
    if (!description.empty()) settings_.description = description;
    set_stderr_format(stderr_format(), name_);
}

bool Application::module_enabled(std::string_view name, bool default_val) const
{
    return config_->get_bool(fmt::format("module.{}.enable", name), default_val);
}

const nlohmann::json* Application::module_config(std::string_view name) const noexcept
{
    try {
        if (!config_)
            return nullptr;
        auto& cfg = config_->json();
        if (!cfg.contains("module"))
            return nullptr;
        auto& modules = cfg["module"];
        auto it = modules.find(name);
        if (it == modules.end())
            return nullptr;
        return &(*it);
    } catch (...) {
        return nullptr;
    }
}

std::string Application::node_id() const
{
    return apostol::node_id(settings_.node);
}

std::string Application::node_process_id() const
{
    return apostol::node_process_id(settings_.node);
}

std::filesystem::path Application::resolve_path(std::string_view path,
                                                 std::string_view default_name) const
{
    if (path.empty())
        return std::filesystem::path(settings_.prefix) / std::string(default_name);
    if (!path.empty() && path[0] == '/')
        return std::filesystem::path(path);
    return std::filesystem::path(settings_.prefix) / std::string(path);
}

// ─── Entry point ─────────────────────────────────────────────────────────────

int Application::run(int argc, char* argv[])
{
    // A write into a connection its peer has closed raises SIGPIPE, and its
    // default action ends the process without a line in the log — a worker
    // with every connection it served. send() here passes MSG_NOSIGNAL, but
    // sendfile(2) (HttpConnection::drain_file) and OpenSSL's socket BIO
    // (SSL_write, SSL_shutdown) cannot. Ignored, the write fails with
    // EPIPE and its caller tears the connection down as for any other error.
    // Set before the first fork: master, every child and a daemonized copy
    // inherit it.
    ::signal(SIGPIPE, SIG_IGN);

    init_setproctitle(argc, argv);

    // Build cmdline string for use in process titles
    cmdline_.clear();
    for (int i = 0; i < argc; ++i)
    {
        if (i > 0) cmdline_ += ' ';
        cmdline_ += argv[i];
    }

    // Default config file comes from AppSettings CMake defaults
    // (will be overridden by -c flag in parse_args if provided)
    if (config_file_.empty())
        config_file_ = settings_.conf_file;

    parse_args(argc, argv);
    if (!args_error_.empty())
    {
        write_stderr(LogLevel::error, fmt::format("{}: {} (-h for help)\n", name_, args_error_));
        return 1;
    }

    // Resolve config file against prefix if a relative path was given via -c
    // (handles both orderings: -p before -c and -c before -p)
    if (config_file_.is_relative() && !settings_.prefix.empty())
        config_file_ = settings_.prefix / config_file_;

    if (show_version_)
    {
        print_version();
        return 0;
    }
    if (show_configure_)
    {
        print_version_info();
        return 0;
    }

    // -s: send signal to running instance and exit
    if (!send_signal_.empty())
    {
        role_ = ProcessRole::signaller;
        send_signal_to_running(send_signal_);
        return 0;
    }

    init_logging();

    // The base every configuration file is applied onto — the build's
    // defaults, set_info() and -p, before any file (see base_settings_).
    base_settings_ = settings_;

    // A configuration this process cannot use is the operator's error, and the
    // answer to it is a message and a non-zero exit — not a core dump. Without
    // this catch the ConfigError load_config() throws reached no handler at all:
    // std::terminate, SIGABRT, rc 134 and a memory image written to disk — on
    // every start of a misconfigured service, and on every -t, whose whole
    // purpose is to report that verdict BY exit code. So -t could report success
    // and nothing else: a parse error, an empty file and a config that parses but
    // fails validate() all aborted alike.
    //
    // Reporting the failure belongs here rather than in load_config(), because
    // only the caller knows what was being attempted: a start that will not
    // happen, or a reload that changes nothing (single_run's SIGHUP below).
    // load_config() therefore logs the per-key validation errors, which name
    // things this line cannot, and leaves the verdict to whoever asked for it.
    //
    // ConfigError only. Anything else escaping load_config() is this library's
    // fault rather than the operator's, and for that a crash is still the honest
    // answer — unlike the catch (std::exception) further down around
    // start_process(), which stands after the configuration is known good and
    // where any failure left IS the run failing.
    try
    {
        load_config();
    }
    catch (const ConfigError& e)
    {
        if (test_config_)
            logger_->error("configuration '{}' test failed: {}",
                config_file_.string(), e.what());
        else
            logger_->error("configuration '{}' cannot be used: {}",
                config_file_.string(), e.what());
        return 1;
    }

    // Install crash handler now that we know the error log path.
    // Re-registers in every child process too (see worker_run/helper_run/single_run).
    install_crash_handler(settings_.error_log.string());

    // CLI -w and -l, and the locale itself, are applied with the configuration
    // (read_config / apply_config), so that a reload does the same.

    if (test_config_)
    {
        logger_->notice("configuration '{}' test is successful", config_file_.string());
        return 0;
    }

    create_directories();

    // CLI -d takes priority; fall back to daemon.enabled from config
    if (!daemon_)
        daemon_ = settings_.daemon;

    if (daemon_)
        daemonize();

    try
    {
        start_process();
    }
    catch (const std::exception& e)
    {
        if (logger_)
            logger_->error("fatal: {}", e.what());
        else
            write_stderr(LogLevel::error, fmt::format("fatal: {}\n", e.what()));
        return 1;
    }
    return exit_code_;
}

// ─── Version / configure info ─────────────────────────────────────────────────

void Application::print_version() const
{
    std::fprintf(stdout, "%s version: %s\n", name_.c_str(),
#ifdef APP_VERSION
        APP_VERSION
#else
        "unknown"
#endif
    );
}

void Application::print_version_info() const
{
    print_version();
    std::fprintf(stdout, "configure options:\n");
#ifdef APP_CONFIGURE_STRING
    std::fprintf(stdout, "  %s\n", APP_CONFIGURE_STRING);
#else
    std::fprintf(stdout, "  (no configure info)\n"
        "  WITH_POSTGRESQL="
#ifdef WITH_POSTGRESQL
        "ON"
#else
        "OFF"
#endif
        "\n");
#endif
}

// ─── Process dispatch ─────────────────────────────────────────────────────────

namespace
{
// Blocks the signals the role's loop will take (add_signal in its run
// function: the lists go together). One that arrives while the process is
// still starting waits for the loop's signalfd and is handled there. Without
// it the default action of a stop signal ended the process at once, its pid
// file left behind — or, for process 1 of a pid namespace, it was dropped.
void hold_signals(std::initializer_list<int> signums)
{
    sigset_t mask;
    sigemptyset(&mask);
    for (const int signum : signums)
        sigaddset(&mask, signum);
    ::sigprocmask(SIG_BLOCK, &mask, nullptr);
}
} // namespace

void Application::start_process()
{
    // Helper flag in config → switch role to helper
    if (cfg_helper())
        role_ = ProcessRole::helper;

    if (role_ != ProcessRole::signaller)
    {
        create_custom_processes(); // virtual hook — override to register custom processes

        // master mode only if explicitly configured
        if (cfg_master())
            role_ = ProcessRole::master;
    }

    if (check_running())
    {
        logger_->error("{} is already running (pid file: {})", name_, settings_.pid_file.string());
        exit_code_ = 1;
        return;
    }

    // Removed on the way out — a return, and an exception as well: a start that
    // fails after the file is written (on_start(), the listener, the first
    // fork) used to leave it naming a process that is gone. A child never
    // unwinds this frame: it leaves fork_child() by std::exit().
    struct PidFile
    {
        const Application& app;
        ~PidFile() { app.remove_pid_file(); }
    };

    if (role_ == ProcessRole::master)
    {
        // Before the pid file, which tells others whom to signal, and before the
        // first fork; a child drops the mask in fork_child().
        hold_signals({SIGCHLD, SIGTERM, SIGINT, SIGQUIT, SIGHUP, SIGWINCH, SIGUSR1});
        write_pid_file();
        PidFile pid_file{*this};
        daemon_ready();   // -d: the launcher exits 0 now
        on_start();

        // After on_start(), where the application may have enabled it; before
        // the first fork.
        ipc_.master_create(*logger_);

        // Create listening socket BEFORE fork (nginx model).
        // Workers inherit fd and only call accept().
        if (settings_.server_port != 0) {
            master_listener_ = std::make_unique<TcpListener>(
                settings_.server_port, settings_.server_backlog, settings_.server_listen);
            listen_fd_ = master_listener_->fd();
            http_port_ = master_listener_->local_port();
            // Made once, kept over reloads: the workers' count may change.
            if (!accept_balance_.create())
                logger_->warn("master: no shared memory for the accept balance — "
                              "a burst of connections may land on one worker");
            logger_->notice("master: bound listening socket on {}:{}",
                            settings_.server_listen.empty() ? "*" : settings_.server_listen,
                            http_port_);
        }

        if (cfg_helper()) spawn_helper();
        // Spawn custom processes first, then workers
        for (auto& cp : custom_processes_)
        {
#ifdef WITH_POSTGRESQL
            fork_child(ProcessRole::custom, cp.name, [this, &cp] {
                custom_process_run(*cp.process);
            });
#else
            auto fn = cp.fn; // copy for lambda capture
            fork_child(ProcessRole::custom, cp.name, [this, fn, name = cp.name] {
                custom_fn_run(fn, name);
            });
#endif
        }
        spawn_workers();
        master_run();

        master_listener_.reset();
        listen_fd_ = -1;
    }
    else if (role_ == ProcessRole::helper)
    {
        hold_signals({SIGTERM, SIGINT, SIGQUIT, SIGUSR1});
        write_pid_file();
        PidFile pid_file{*this};
        daemon_ready();   // -d: the launcher exits 0 now
        on_start();
        helper_run();
    }
    else
    {
        // Default: single process — no fork
        role_ = ProcessRole::single;
        hold_signals({SIGTERM, SIGINT, SIGQUIT, SIGHUP, SIGUSR1});
        write_pid_file();
        PidFile pid_file{*this};
        daemon_ready();   // -d: the launcher exits 0 now
        on_start();
        single_run();
    }
}

// ─── CLI parsing ─────────────────────────────────────────────────────────────

void Application::parse_args(int argc, char* argv[])
{
    // An option this parser does not know, or one without its value, is an
    // error (args_error_): it used to be skipped, and "-s" with no signal, or
    // a mistyped option, started the service instead.
    static constexpr std::string_view kWithValue[] = {
        "-c", "--config", "-p", "--prefix", "-s", "--signal", "-w", "--workers",
        "-l", "--locale", "-g", "--global"};
    for (int i = 1; i < argc; ++i)
    {
        std::string_view arg = argv[i];

        if (i + 1 >= argc
            && std::find(std::begin(kWithValue), std::end(kWithValue), arg) != std::end(kWithValue))
        {
            args_error_ = fmt::format("option '{}' needs a value", arg);
            return;
        }

        if (arg == "-d" || arg == "--daemon")
        {
            daemon_ = true;
        }
        else if (arg == "-t" || arg == "--test")
        {
            test_config_ = true;
        }
        else if ((arg == "-c" || arg == "--config") && i + 1 < argc)
        {
            config_file_ = argv[++i];
            config_explicit_ = true;
        }
        else if ((arg == "-p" || arg == "--prefix") && i + 1 < argc)
        {
            settings_.prefix = argv[++i];
            if (!settings_.prefix.empty() && settings_.prefix.back() != '/')
                settings_.prefix += '/';
            // Re-resolve all default paths with new prefix
            settings_.conf_file    = settings_.resolve(std::string(APP_PREFIX) + APP_CONF_FILE);
            settings_.pid_file     = settings_.resolve(APP_PID_FILE);
            settings_.lock_file    = settings_.resolve(APP_LOCK_FILE);
            settings_.error_log    = settings_.resolve(APP_ERROR_LOG_FILE);
            settings_.access_log   = settings_.resolve(APP_ACCESS_LOG_FILE);
            settings_.stream_log   = settings_.resolve(APP_STREAM_LOG_FILE);
            settings_.doc_root     = settings_.resolve(APP_DOC_ROOT);
            settings_.cache_prefix = settings_.resolve(APP_CACHE_PREFIX);
            // Sync config_file_ if not yet overridden by -c
            if (config_file_.empty() || config_file_ == settings_.conf_file)
                config_file_ = settings_.conf_file;
        }
        else if ((arg == "-s" || arg == "--signal") && i + 1 < argc)
        {
            send_signal_ = argv[++i];
        }
        else if ((arg == "-w" || arg == "--workers") && i + 1 < argc)
        {
            cli_workers_ = std::atoi(argv[++i]);
            if (cli_workers_ < 0)
                cli_workers_ = 0; // 0 = auto (effective_workers() → nproc)
        }
        else if (arg == "-v" || arg == "--version")
        {
            show_version_ = true;
        }
        else if (arg == "-V")
        {
            show_configure_ = true;
        }
        else if ((arg == "-l" || arg == "--locale") && i + 1 < argc)
        {
            locale_ = argv[++i];
        }
        else if ((arg == "-g" || arg == "--global") && i + 1 < argc)
        {
            conf_param_ = argv[++i];
        }
        else if (arg == "-h" || arg == "--help")
        {
            std::fprintf(stdout,
                "Usage: %s [options]\n"
                "  -c, --config <file>    configuration file (default: conf/apostol.json)\n"
                "  -p, --prefix <path>    set installation prefix path\n"
                "  -s, --signal <signal>  send signal: stop, quit, reload, reopen\n"
                "  -w, --workers <n>      number of worker processes\n"
                "  -d, --daemon           run as daemon\n"
                "  -t, --test             test configuration and exit\n"
                "  -v, --version          print version\n"
                "  -V                     print version and configure options\n"
                "  -l, --locale <locale>  set locale\n"
                "  -g, --global <directives>  set global config directives\n"
                "  -h, --help             show this help\n",
                name_.c_str());
            std::exit(0);
        }
        else
        {
            args_error_ = fmt::format("unknown option '{}'", arg);
            return;
        }
    }
}

// ─── Initialization ──────────────────────────────────────────────────────────

void Application::init_logging()
{
    // Config not yet loaded — keep stderr target; update level once config is read.
    // Actual file logging is set up after load_config().
}

Application::StagedConfig Application::read_config(bool reload) const
{
    // Nothing of this process changes until the whole configuration is in hand.
    // Reading into locals is what lets a caller say "keeping old config" and be
    // telling the truth: parsing is not the last step that can fail, and it is
    // not even the likely one. AppSettings::populate() throws ConfigError out of
    // the typed getters on a value of the wrong type ("workers": "abc", a
    // ${VAR} substitution that did not resolve to a number) and assigns field by
    // field, so populating the live settings_ in place left it half-new on the
    // way out — and its first lines recompute every path under prefix. A reload
    // that was refused would already have moved the pid file and the logs.
    //
    // One reading for all three callers — a start, the master's SIGHUP and the
    // single process's SIGHUP — so that one file gets one verdict. They used to
    // differ: the master's reload skipped validate() and never reread oauth2/
    // or sites/ (new workers forked with the old providers), and a missing file
    // was a refusal to the master and "defaults" to the single process.
    StagedConfig staged;

    std::error_code ec;
    const bool present = std::filesystem::exists(config_file_, ec);
    if (ec)
        throw ConfigError(fmt::format("cannot reach config file '{}': {}",
            config_file_.string(), ec.message()));

    if (present && std::filesystem::is_directory(config_file_, ec))
        throw ConfigError(fmt::format("config file '{}' is a directory",
            config_file_.string()));

    if (!present)
    {
        // A reload means "apply the file": with no file there is nothing to
        // apply, and falling back to built-in defaults would swap a working
        // configuration for one nobody wrote. Nor when the file was named with
        // -c — a typo there is the operator's error, and -t must be able to
        // say so. Only an application run without -c, whose default path is
        // absent, starts on defaults.
        if (reload || config_explicit_)
            throw ConfigError(fmt::format("config file '{}' not found",
                config_file_.string()));

        logger_->notice("config file '{}' not found, using defaults",
            config_file_.string());
        staged.config = std::make_unique<Config>(Config::from_string("{}"));
    }
    else
    {
        staged.config = std::make_unique<Config>(Config::from_file(config_file_));
    }

    // Populate a copy — see above — of the base: the build's defaults and -p,
    // not what is in force now. From what is in force, a key removed from the
    // file kept its old value on a reload while a start would give it the
    // default: one file, two results.
    staged.settings = base_settings_;
    staged.settings.populate(*staged.config);

    // Strict validation — collect ALL errors, log each (they name keys the
    // caller's one line cannot), then refuse. The same verdict for -t and for a
    // start: -t exists to predict the start, and a start used to go on after
    // "applying defaults for invalid values" — which it never did; a zero
    // port or 300 workers went into service as written.
    // The command line over the file — CLI -w over "workers" (mirrors v1
    // DefaultCommands: skip config if CLI set), -l over "locale" — before the
    // check, so that what is checked is what the process will run with:
    // applied after it, -w 1000 went past the limit of 256 that the same
    // number in the file would not. And on every reading, not only at start:
    // a reload of a file carrying the key took the flag away — a container
    // started with -w $WORKER_PROCESSES came back from SIGHUP with the file's
    // number of workers.
    if (cli_workers_ >= 0)
        staged.settings.workers = cli_workers_;
    if (!locale_.empty())
        staged.settings.locale = locale_;

    auto errors = staged.settings.validate();

    // module.<Name>.leader is read by the child that runs the process, with
    // the same get_bool as here. A value it cannot read ("tru"; an unresolved
    // ${VAR} is "" and gives the default, process.leader) failed the child's
    // start, and the master respawned it forever while -t and the start said
    // nothing; so did "true" with no postgres.helper after a SIGHUP. Read here,
    // where the verdict refuses the file — for a start, a reload and -t alike.
    // Every module.*, not only the custom processes: those are not registered
    // yet when a start reads the file, and a key that cannot be read is the
    // operator's error wherever it stands.
    if (const auto& j = staged.config->json(); j.contains("module") && j["module"].is_object())
        for (const auto& [name, m] : j["module"].items())
            if (m.is_object() && m.contains("leader"))
            {
                const auto key = fmt::format("module.{}.leader", name);
                try {
                    if (staged.config->get_bool(key, false) &&
                        staged.settings.pg_conninfo_helper.empty())
                        errors.push_back({key, key + " needs a PostgreSQL connection to hold "
                                                     "the lock on (postgres.helper)"});
                } catch (const ConfigError& e) {
                    errors.push_back({key, e.what()});
                }
            }

    try {
        validate_config(*staged.config, staged.settings, errors);
    } catch (const ConfigError& e) {
        errors.push_back({"application", e.what()});
    }

    if (!errors.empty())
    {
        for (auto& e : errors)
            logger_->error("configuration error [{}]: {}", e.key, e.message);

        throw ConfigError(fmt::format("configuration has {} error(s)", errors.size()));
    }

    // The directories next to the prefix. An unreadable one threw
    // filesystem_error out of directory_iterator — past every ConfigError
    // handler, so a start ended in std::terminate and a core, and a reload in
    // a dead master.
    try
    {
        staged.providers.load(staged.settings.resolve("oauth2"));
        staged.sites.load(staged.settings.resolve("sites"));
    }
    catch (const std::filesystem::filesystem_error& e)
    {
        throw ConfigError(e.what());
    }

    // A file the loaders passed over refuses the configuration. The loaders
    // themselves only skip and record it — that is their contract, and their
    // unit tests hold it — but a process must not run without it: a provider
    // that disappears over a typo turns every token of its audience into
    // "unknown audience", a site into the wrong one, and a server running
    // quietly without a provider is worse than one that did not start.
    // -t says so, a start does not happen, a reload
    // keeps what it had.
    const auto skipped = staged.providers.skipped().size() + staged.sites.skipped().size();
    if (skipped > 0)
    {
        for (const auto& why : staged.providers.skipped())
            logger_->error("configuration error [oauth2]: {}", why);
        for (const auto& why : staged.sites.skipped())
            logger_->error("configuration error [sites]: {}", why);

        throw ConfigError(fmt::format("{} file(s) in oauth2/ or sites/ could not be read",
            skipped));
    }

    return staged;
}

void Application::load_config(bool reload)
{
    apply_config(read_config(reload));
}

void Application::apply_config(StagedConfig&& staged)
{
    // Accepted: all of it at once, and only now is anything of this process
    // touched. providers_ and sites_ are assigned, not rebuilt: modules hold
    // references to these members, not copies.
    config_    = std::move(staged.config);
    settings_  = std::move(staged.settings);
    providers_ = std::move(staged.providers);
    sites_     = std::move(staged.sites);

    // Every CurlClient of this process — and of the children forked from it —
    // takes its outbound address filter from here.
    FetchAddressPolicy::set_process_default(settings_.fetch_policy);

    // The locale into effect — here, so that a start and both reloads do it
    // alike (the single process's SIGHUP never did). Mirrors v1
    // DefaultLocale.SetLocale.
    if (!settings_.locale.empty())
        if (::setlocale(LC_ALL, settings_.locale.c_str()) == nullptr)
            logger_->warn("setlocale('{}') failed — using system default locale",
                settings_.locale);

    // Apply log level from settings
    try
    {
        logger_->set_level(level_from_string(settings_.log_level));

        // The service loggers are created once, so a reload has to reach them too;
        // otherwise raising log.level and sending SIGHUP silently does nothing for
        // PostgreSQL and the file_logger() diagnostics. A dedicated postgres.log
        // stays at debug by design — see setup_db().
        for (auto& [_, file_log] : file_loggers_)
            file_log->set_level(safe_log_level(settings_.log_level));
    }
    catch (const std::invalid_argument&)
    {
        logger_->warn("unknown log level '{}', keeping current level", settings_.log_level);
    }

    // Open (or replace) log file if configured.
    // set_file_target removes any existing FileTargets before adding the new one,
    // so repeated load_config() calls on SIGHUP don't accumulate targets.
    if (!settings_.error_log.empty())
    {
        try
        {
            std::filesystem::create_directories(settings_.error_log.parent_path());
            logger_->set_file_target(settings_.error_log.string(), settings_.log_max_size,
                                     settings_.log_keep_rotated, settings_.log_compress);
        }
        catch (const std::exception& e)
        {
            logger_->warn("cannot open log file '{}': {}", settings_.error_log.string(), e.what());
        }
    }

    // The crash report follows the log: a reload that moves "log.file" moves
    // it too — in this process and in the children forked from it from now on.
    set_crash_log_path(settings_.error_log.string());
}

// ─── PID file ────────────────────────────────────────────────────────────────

void Application::write_pid_file() const
{
    std::filesystem::create_directories(settings_.pid_file.parent_path());
    // 0644 whatever the umask, and a file left by an earlier run is set back to
    // it: whoever may write this file chooses the process "-s" signals.
    const int fd = ::open(settings_.pid_file.c_str(),
                          O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0)
        throw std::system_error(errno, std::system_category(),
            fmt::format("cannot write PID file '{}'", settings_.pid_file.string()));
    const std::string line = fmt::format("{}\n", ::getpid());
    // A file of another owner that this process may write keeps its mode:
    // only the owner can change it. Said, not a refused start.
    if (::fchmod(fd, 0644) != 0 && logger_)
        logger_->warn("PID file '{}': its mode is left as it is ({})",
                      settings_.pid_file.string(), std::strerror(errno));
    const bool ok = ::write(fd, line.data(), line.size()) == static_cast<ssize_t>(line.size());
    const int err = errno;
    ::close(fd);
    if (!ok)
        throw std::system_error(err, std::system_category(),
            fmt::format("cannot write PID file '{}'", settings_.pid_file.string()));
}

void Application::daemon_ready() noexcept
{
    if (daemon_ready_fd_ < 0)
        return;
    const char byte = 1;
    [[maybe_unused]] auto n = ::write(daemon_ready_fd_, &byte, 1);
    ::close(daemon_ready_fd_);
    daemon_ready_fd_ = -1;
}

void Application::remove_pid_file() const
{
    std::error_code ec;
    std::filesystem::remove(settings_.pid_file, ec);
}

bool Application::check_running() const
{
    if (!std::filesystem::exists(settings_.pid_file))
        return false;

    std::ifstream f(settings_.pid_file);
    pid_t pid = 0;
    f >> pid;
    if (pid <= 0)
        return false;

    // This very process is not another copy of it. A run that ended without
    // removing the file (SIGKILL, the OOM killer, a container stopped hard)
    // leaves its number there, and a container started again gives the new
    // process the same number — pid 1 most often: kill(pid, 0) succeeds on
    // ourselves, and every start would be refused.
    if (pid == ::getpid())
    {
        logger_->notice("removing stale PID file '{}' (pid={} is this process)",
            settings_.pid_file.string(), pid);
        std::error_code ec;
        std::filesystem::remove(settings_.pid_file, ec);
        return false;
    }

    // Check if the process is alive via kill(pid, 0):
    //   0     → process exists and we can signal it → running
    //   ESRCH → no such process → stale PID file
    //   EPERM → process exists but we lack permission → still running
    if (::kill(pid, 0) == 0 || errno == EPERM)
        return true;

    // errno == ESRCH: process is gone — stale PID file, remove and allow start
    logger_->notice("removing stale PID file '{}' (pid={} no longer exists)",
        settings_.pid_file.string(), pid);
    std::error_code ec;
    std::filesystem::remove(settings_.pid_file, ec);
    return false;
}

// ─── Daemonization ───────────────────────────────────────────────────────────

void Application::daemonize()
{
    // The launcher exits with the daemon's verdict, not at once: it waits for
    // one byte the daemon writes once its pid file is written (daemon_ready),
    // and reads the end of the pipe instead when the daemon gives up first —
    // already running, a failed start. It used to exit 0 before any check.
    int ready[2] = {-1, -1};
    if (::pipe2(ready, O_CLOEXEC) != 0)
        throw std::system_error(errno, std::system_category(), "pipe (daemonize)");

    // First fork — detach from terminal
    pid_t pid = ::fork();
    if (pid < 0)
        throw std::system_error(errno, std::system_category(), "fork (daemonize)");
    if (pid > 0)
    {
        ::close(ready[1]);
        char byte = 0;
        ssize_t n;
        do
            n = ::read(ready[0], &byte, 1);
        while (n < 0 && errno == EINTR);
        std::_Exit(n == 1 ? 0 : 1);
    }
    ::close(ready[0]);
    daemon_ready_fd_ = ready[1];

    ::setsid();
    // The umask the daemon was started with, never looser than 022: with 0 the
    // files it makes — the pid file, the logs — were writable by everyone.
    const mode_t inherited = ::umask(022);
    ::umask(inherited | 022);

    // Second fork — ensure we can't acquire a controlling terminal
    pid = ::fork();
    if (pid < 0)
        throw std::system_error(errno, std::system_category(), "fork2 (daemonize)");
    if (pid > 0)
        std::exit(0);

    // Redirect stdin/stdout/stderr to /dev/null
    int devnull = ::open("/dev/null", O_RDWR);
    if (devnull >= 0)
    {
        ::dup2(devnull, STDIN_FILENO);
        ::dup2(devnull, STDOUT_FILENO);
        ::dup2(devnull, STDERR_FILENO);
        if (devnull > STDERR_FILENO)
            ::close(devnull);
    }
}

// ─── Signal to running instance ──────────────────────────────────────────────

void Application::send_signal_to_running(std::string_view sig_name) const
{
    if (!std::filesystem::exists(settings_.pid_file))
    {
        write_stderr(LogLevel::error, fmt::format("apostol: PID file '{}' not found — is it running?\n",
            settings_.pid_file.string()));
        return;
    }

    std::ifstream f(settings_.pid_file);
    pid_t pid = 0;
    f >> pid;
    if (pid <= 0)
    {
        write_stderr(LogLevel::error, fmt::format("apostol: invalid PID in '{}'\n", settings_.pid_file.string()));
        return;
    }

    int signum = 0;
    if (sig_name == "stop")
        signum = SIGTERM;
    else if (sig_name == "quit")
        signum = SIGQUIT;
    else if (sig_name == "reload")
        signum = SIGHUP;
    else if (sig_name == "reopen")
        signum = SIGUSR1;
    else
    {
        write_stderr(LogLevel::error,
            fmt::format("apostol: unknown signal '{}' (use: stop, quit, reload, reopen)\n", sig_name));
        return;
    }

    if (::kill(pid, signum) < 0)
        write_stderr(LogLevel::error,
            fmt::format("apostol: kill({}, {}): {}\n", pid, signum, std::strerror(errno)));
    else
        std::fprintf(stdout, "apostol: signal '%s' sent to pid %d\n",
            std::string(sig_name).c_str(), pid);
}

// ─── Master loop ─────────────────────────────────────────────────────────────

void Application::master_run()
{
    set_process_title(fmt::format("{}: master process {}", name_, cmdline_));
    logger_->notice("{} master process started (pid={})", name_, ::getpid());

    EventLoop loop;

    // Visible to reap_children() so a throttled respawn waits for this loop's tick
    // rather than run under a blocking ::sleep(). Cleared before the loop is
    // destroyed at the end of this function.
    master_loop_ = &loop;
    // Control messages the children forked before this loop could not take at
    // once go from here; and the watch over processes that do not start.
    ipc_.master_attach(loop);
    // The tick: the children held back (backoff) or refused a fork start here.
    loop.add_timer(std::chrono::seconds(1), [this] {
        try
        {
            spawn_due();
        }
        catch (const std::exception& e)
        {
            try {
                logger_->error("master: a respawn failed: {}", e.what());
            } catch (...) {}
        }
    });

    // Timer ID for the SIGKILL escalation one-shot timer (armed on SIGTERM).
    EventLoop::TimerId kill_timer_id = EventLoop::kInvalidTimer;

    // SIGCHLD — child exited: reap, then stop loop once all children are gone.
    // Also cancels the kill escalation timer if it is still armed.
    // A handler of the master that throws would leave its loop, and the master
    // with it: every child goes by PDEATHSIG, the pid file stays. A reload whose
    // on_reload() throws, a log that cannot be reopened, a child that cannot be
    // forked — each is logged, and the master goes on. The stop signals are not
    // wrapped: a stop that fails half way still ends the master.
    auto guarded = [this](std::string_view what, EventLoop::SignalCallback fn) {
        return [this, what, fn = std::move(fn)](const signalfd_siginfo& si) {
            try
            {
                fn(si);
            }
            catch (const std::exception& e)
            {
                try {
                    logger_->error("master: {} failed: {}", what, e.what());
                } catch (...) {}
            }
        };
    };

    loop.add_signal(SIGCHLD, guarded("SIGCHLD", [this, &loop, &kill_timer_id](const signalfd_siginfo&) {
        reap_children();
        if ((shutting_down_ || graceful_) && children_.empty())
        {
            if (kill_timer_id != EventLoop::kInvalidTimer)
            {
                loop.cancel_timer(kill_timer_id);
                kill_timer_id = EventLoop::kInvalidTimer;
            }
            loop.stop();
        }
    }));

    // SIGTERM / SIGINT — fast shutdown:
    //   1. Send SIGTERM to all children and mark shutting_down_.
    //   2. Arm a one-shot SIGKILL escalation timer (mirrors v1 delay → SIGKILL path).
    //   3. SIGCHLD handler will cancel the timer and stop the loop if children
    //      exit before the deadline; otherwise the timer sends SIGKILL.
    auto fast_stop = [this, &loop, &kill_timer_id](const signalfd_siginfo&) {
        // A second SIGTERM while the children finish their work: the kill
        // timer already runs, and the children ignore a second stop signal.
        if (kill_timer_id != EventLoop::kInvalidTimer)
        {
            logger_->notice("shutdown already in progress — signal ignored");
            return;
        }
        fast_shutdown();
        if (children_.empty())
        {
            loop.stop();
            return;
        }
        // Arm the kill escalation timer: "process.stop_timeout", 5 s by default.
        // The children spend it finishing the work in flight (stop_work).
        kill_timer_id = loop.add_timer(
            std::chrono::seconds(settings_.stop_timeout),
            [this, &loop, &kill_timer_id]() {
                kill_timer_id = EventLoop::kInvalidTimer;
                if (children_.empty())
                    return;
                logger_->warn("shutdown timeout ({} s) — sending SIGKILL to {} child(ren)",
                              settings_.stop_timeout, children_.size());
                for (auto& child : children_)
                    ::kill(child.pid, SIGKILL);
                // Proactively reap: zombies won't generate new SIGCHLD.
                reap_children();
                if (children_.empty())
                {
                    loop.stop();
                    return;
                }
                // If still not empty, SIGCHLD handler will catch the rest.
            },
            /*repeat=*/false);
    };
    loop.add_signal(SIGTERM, fast_stop);
    loop.add_signal(SIGINT, fast_stop);

    // SIGQUIT — graceful shutdown: tell workers to finish, wait for them
    loop.add_signal(SIGQUIT, [this, &loop](const signalfd_siginfo&) {
        graceful_shutdown();
        if (children_.empty())
            loop.stop(); // all already gone
    });

    // SIGHUP — reload config + rolling restart. on_reload() only when the new
    // configuration was taken: after a refusal the master keeps the old one and
    // restarts nothing, so telling the application to reconfigure would have it
    // act on a file that never took effect. Same rule as the single-process
    // branch below.
    loop.add_signal(SIGHUP, guarded("SIGHUP", [this](const signalfd_siginfo&) {
        logger_->notice("SIGHUP received — reloading config");
        if (rolling_restart())
            on_reload();
    }));

    // SIGWINCH — gracefully stop workers only (keep custom + helper alive).
    // Mirrors v1: SignalToProcess(ptWorker, SIG_SHUTDOWN).
    loop.add_signal(SIGWINCH, guarded("SIGWINCH", [this](const signalfd_siginfo&) {
        logger_->notice("SIGWINCH received — gracefully stopping workers");
        for (auto& child : children_)
        {
            if (child.role == ProcessRole::worker)
            {
                child.shutting_down = true;
                ipc_.master_retire(child.pid);
                ::kill(child.pid, SIGQUIT);
            }
        }
    }));

    // SIGUSR1 — reopen logs, forward to all children
    loop.add_signal(SIGUSR1, guarded("SIGUSR1", [this](const signalfd_siginfo&) {
        logger_->notice("SIGUSR1 received — reopening logs, forwarding to children");
        // The children are told even when this log cannot be reopened.
        for (auto& child : children_)
            ::kill(child.pid, SIGUSR1);
        logger_->reopen();
        for (auto& [_, file_log] : file_loggers_) file_log->reopen();
    }));

    // Reap the children that died before the loop: a stop signal held during
    // the start is not to count on a child already gone.
    reap_children();

    loop.run();

    ipc_.master_detach();
    master_loop_ = nullptr;

    logger_->notice("{} master process exiting", name_);
}

// ─── Single process loop ─────────────────────────────────────────────────────

#ifdef WITH_POSTGRESQL

// ─── drain_db ────────────────────────────────────────────────────────────────
//
// on_stop() runs after loop.run() has returned, so anything a module queues there —
// a service session to close, a last write — sits in a queue nobody pumps again.
// Give those queries a bounded chance to finish before the pool is destroyed. The
// work already in flight is finished before on_stop() by finish_work(), on its own
// budget (stop_work, below).
//
// Bounded on purpose: a database that has stopped answering must not hold the
// process from exiting. The drain ends as soon as nothing is outstanding, so a
// healthy shutdown costs one round trip rather than the timeout.

void Application::drain_db(EventLoop& loop)
{
    // Every pool, not just the default one: a module may have been handed a named
    // pool (a worker module may run on "helper"), and its session closes through that.
    auto outstanding = [this] {
        std::size_t n = db_pool_ ? db_pool_->outstanding() : 0;
        for (const auto& [name, pool] : named_pools_)
            if (pool)
                n += pool->outstanding();
        return n;
    };

    if (outstanding() == 0)
        return;

    bool drained = false;

    try {
        drained = loop.run_for(k_shutdown_drain,
                               [&outstanding] { return outstanding() == 0; });
    } catch (const std::exception& e) {
        // Best effort by definition. An exception here must not skip stop_db().
        if (logger_)
            logger_->warn("{} shutdown drain failed: {}", name_, e.what());
        return;
    }

    if (!drained && logger_)
        logger_->warn("{} shutdown: {} database queries did not complete in {} ms",
                      name_, outstanding(),
                      static_cast<long long>(k_shutdown_drain.count()));
}

void Application::quiesce_db() noexcept
{
    if (db_pool_)
        db_pool_->mute_listeners();
    for (auto& [name, pool] : named_pools_)
        if (pool)
            pool->mute_listeners();
}

void Application::detach_db() noexcept
{
    if (db_pool_)
        db_pool_->detach();
    for (auto& [name, pool] : named_pools_)
        if (pool)
            pool->detach();
}

#endif // WITH_POSTGRESQL

// ─── stop_work ───────────────────────────────────────────────────────────────
//
// Finishing the work before on_stop() is what keeps a late result away from a
// module that has already released what the result's callback needs; the detach is
// what keeps away a result later than that. Either alone leaves a window: without
// the finish an HTTP request in flight at SIGTERM would lose its answer to the
// detach, and without the detach a query outlasting the finish would still reach
// the module after on_stop(). Notifications are muted before the finish,
// not at the detach: each one starts new work (a module may answer a NOTIFY with a
// query per session), and a wait that keeps being fed never reaches zero. For the
// same reason the listening socket leaves the loop and keep-alive ends first
// (stop_http_server): the finish waits for the connections already open, and only
// for them.

std::chrono::milliseconds Application::stop_budget() const noexcept
{
    const auto total = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::seconds(settings_.stop_timeout));
    return std::max(total - k_shutdown_reserve,
                    std::chrono::milliseconds(k_shutdown_drain));
}

bool Application::finish_work(EventLoop& loop,
                              const std::function<bool()>& busy,
                              const std::function<std::string()>& busy_names)
{
    auto queries = [this]() -> std::size_t {
#ifdef WITH_POSTGRESQL
        std::size_t n = db_pool_ ? db_pool_->outstanding() : 0;
        for (const auto& [name, pool] : named_pools_)
            if (pool)
                n += pool->outstanding();
        return n;
#else
        return 0;
#endif
    };
    auto fail_stranded = [this](std::chrono::milliseconds patience) -> std::size_t {
#ifdef WITH_POSTGRESQL
        constexpr std::string_view reason = "no connection to the database, and the process is stopping";
        std::size_t n = db_pool_ ? db_pool_->fail_stranded(reason, patience) : 0;
        for (const auto& [name, pool] : named_pools_)
            if (pool)
                n += pool->fail_stranded(reason, patience);
        return n;
#else
        (void) patience;
        return 0;
#endif
    };
    auto done = [&] {
        return queries() == 0 && http_busy() == 0 && ipc_.owed() == 0 && !(busy && busy());
    };

    // Best effort by definition, and every step of it — a module's busy()
    // included — inside the try: an exception here must not skip the rest of
    // the stop (stop_work), which is what keeps late results away from
    // modules that have released what their callbacks use.
    try {
        if (done())
            return true;

        const auto budget  = stop_budget();
        const auto started = std::chrono::steady_clock::now();
        const auto elapsed = [&] {
            return std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - started);
        };

        // Every `round`, a query with nowhere to run — the database is gone,
        // no connection is up or connecting, no reconnect due within the next
        // round — is failed (PgPool::fail_stranded): it would otherwise hold
        // the stop for the whole budget, and an HTTP request behind it would
        // get no answer. The first round that finds it so only starts an
        // attempt past the pool's backoff — the server may be back since the
        // last one failed — and a later one fails it once that attempt has
        // failed too. A round is the time such a query had before
        // "process.stop_timeout" existed; at most a quarter of the budget, so
        // that three rounds fit and an answer written by the handler still has
        // time to leave — a quarter of the master's SIGKILL time, if that is
        // shorter than the budget's floor ("process.stop_timeout": 1). Three:
        // a reconnect due within the first round is waited for, not replaced,
        // so a fresh outage costs a round more than an old one. A timer, so
        // that the handlers run inside run_for() — a stop() from one of them
        // ends the finish — and so that something wakes the loop: with the
        // database gone nothing else may, for a minute.
        const auto kill_after = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::seconds(settings_.stop_timeout));
        const auto round = std::min(std::chrono::milliseconds(k_shutdown_drain),
                                    std::min(budget, kill_after) / 4);
        std::size_t failed = 0;
        // Cancelled on every way out, a throw from run_for() included: the
        // callback refers to this frame, and drain_db() runs the loop again.
        struct StrandTimer {
            EventLoop& loop;
            EventLoop::TimerId id{EventLoop::kInvalidTimer};
            ~StrandTimer() {
                if (id != EventLoop::kInvalidTimer)
                    try { loop.cancel_timer(id); } catch (...) {}
            }
        } strand_timer{loop};
        try {
            strand_timer.id = loop.add_timer(round,
                [&failed, &fail_stranded, round] { failed += fail_stranded(round); });
        } catch (const std::exception& e) {
            // Refused by the loop: the finish runs as it did before.
            if (logger_)
                logger_->warn("{} shutdown: queries with no connection will not be failed: {}",
                              name_, e.what());
        }

        const auto deadline = std::chrono::steady_clock::now() + budget;
        const bool finished = loop.run_for(budget, done);
        // run_for() leaves within a millisecond of its time; earlier than
        // that, the loop was stopped (stop_signal ignores a second SIGTERM,
        // something else did not).
        const bool cut_short = !finished
            && std::chrono::steady_clock::now() + std::chrono::milliseconds(1) < deadline;
        const auto took = elapsed();

        if (!logger_)
            return finished;

        if (failed > 0)
            logger_->warn("{} shutdown: {} database {} failed — no connection to the database",
                          name_, failed, failed == 1 ? "query" : "queries");

        if (finished) {
            logger_->notice("{} shutdown: work in flight finished in {} ms",
                            name_, static_cast<long long>(took.count()));
        } else {
            // The SIGKILL is the master's; what is left here is cut off by
            // detach_db() and on_stop(). Name it, so that a stop timeout too
            // short for the work reads as that in the log. Cut short before the
            // time — something stopped the loop — it says so instead.
            std::string modules = busy && busy() && busy_names ? busy_names() : std::string{};
            logger_->warn("{} shutdown: work in flight {} {} ms "
                          "(queries: {}, HTTP answers: {}, IPC answers: {}, busy modules: {}) — "
                          "process.stop_timeout is {} s",
                          name_, cut_short ? "cut short after" : "did not finish in",
                          static_cast<long long>(cut_short ? took.count() : budget.count()),
                          queries(), http_busy(), ipc_.owed(), modules.empty() ? "none" : modules,
                          settings_.stop_timeout);
        }
        return finished;
    } catch (const std::exception& e) {
        if (logger_)
            logger_->warn("{} shutdown: finishing the work in flight failed: {}", name_, e.what());
        return false;
    }
}

void Application::stop_work(EventLoop& loop,
                            const std::function<bool()>& busy,
                            const std::function<std::string()>& busy_names,
                            const std::function<void()>& quiesce,
                            const std::function<void()>& on_stop)
{
    quiesce_db();
    finish_work(loop, busy, busy_names);
    quiesce();
    detach_db();
    on_stop();
    drain_db(loop);
}

namespace
{

// Runs its function when the scope is left, by a return or by an exception.
template <class F>
class AtExit
{
public:
    explicit AtExit(F f) : f_(std::move(f)) {}
    ~AtExit() { f_(); }
    AtExit(const AtExit&)            = delete;
    AtExit& operator=(const AtExit&) = delete;

private:
    F f_;
};

} // namespace

EventLoop::SignalCallback Application::stop_signal(EventLoop& loop)
{
    // The first SIGTERM or SIGQUIT stops the loop, and the process runs it again
    // to finish the work in flight (stop_work). A second one must not cut that
    // short: a service manager that signals the whole process group and the
    // master forwarding its own SIGTERM make two of them for every child. The
    // bound is the master's SIGKILL.
    return [this, &loop](const signalfd_siginfo& si) {
        // Before the check: a master that stops while a worker it replaced is
        // still finishing sends that worker a SIGTERM after the SIGQUIT.
        if (si.ssi_signo != SIGQUIT)
            terminating_ = true;
        if (stop_signalled_)
        {
            logger_->notice("{}: signal {} ignored — already stopping", name_, si.ssi_signo);
            return;
        }
        stop_signalled_ = true;
        loop.stop();
    };
}

void Application::stop_modules(EventLoop& loop)
{
    module_manager_.stopping([this](const Module& m, const std::exception& e) {
        logger_->error("{} module '{}' on_stopping failed: {}", name_, m.name(), e.what());
    });
    stop_work(loop,
              [this] { return module_manager_.busy(); },
              [this] { return module_manager_.busy_names(); },
              [this] { module_manager_.quiesce(); },
              [this] { module_manager_.on_stop(); });
}

void Application::single_run()
{
    // Re-arm the alternate signal stack: POSIX does not inherit sigaltstack across fork().
    setup_crash_altstack();

    logger_->notice("{} single process started (pid={})", name_, ::getpid());
    set_limit_nofile(cfg_limit_nofile());

    EventLoop loop;
    // However the function is left, an exception included, the modules and the
    // pools go before the loop: both are idempotent, the normal exit below has
    // already done it.
    AtExit release_loop_users([this] { module_manager_.clear(); stop_db(); });
    worker_loop_ = &loop;
    attach_ipc(loop, ProcessRole::single, "single");

    loop.add_signal(SIGTERM, stop_signal(loop));
    // SIGINT stops at once, the second time as well: a developer's Ctrl-C.
    loop.add_signal(SIGINT,  [this, &loop](const signalfd_siginfo&) {
        terminating_ = true;
        loop.stop();
    });
    loop.add_signal(SIGQUIT, stop_signal(loop));
    loop.add_signal(SIGHUP, [this](const signalfd_siginfo&) {
        // During the stop (the loop runs again to finish the work in flight)
        // a reload would have the modules reconfigure and start anew.
        if (http_stopping_ || module_manager_.stopped())
        {
            logger_->notice("SIGHUP ignored — the process is stopping");
            return;
        }
        logger_->notice("SIGHUP — reconfiguring");
        // A reload that cannot be read leaves the process running on what it
        // already has. The ConfigError went uncaught out of a signal callback on
        // the loop, so reloading a broken file killed a WORKING single-process
        // instance: std::terminate, SIGABRT, and the service gone over an edit
        // that never took effect. "Keeping old config" is exact, not a figure of
        // speech: load_config() builds the new configuration in locals and swaps
        // both it and the settings in one step at the end, so a refusal leaves
        // nothing half-applied. on_reload() is skipped with it, because nothing
        // was reconfigured.
        try
        {
            load_config(/*reload=*/true);
        }
        catch (const ConfigError& e)
        {
            logger_->error("config reload failed: {} — keeping old config", e.what());
            return;
        }
        on_reload();
    });
    loop.add_signal(SIGUSR1, [this](const signalfd_siginfo&) {
        logger_->notice("SIGUSR1 — reopening logs");
        logger_->reopen();
#ifdef WITH_POSTGRESQL
        if (pg_logger_) pg_logger_->reopen();
#endif
        for (auto& [_, file_log] : file_loggers_) file_log->reopen();
    });

    try
    {
        on_worker_start(loop);
        module_manager_.on_start();
    }
    catch (const std::exception& e)
    {
        logger_->error("{} startup failed: {}", name_, e.what());
        // Same order as the normal exit below: the modules, then the pool, go
        // while the loop is alive and before ~Application. Left to ~Application it logged
        // "Disconnected" into pg_logger_, already destroyed by then, and the
        // process sat on the dead logger's mutex with every signal blocked
        // for signalfd — only kill -9 ended it.
        detach_ipc();
        module_manager_.clear();   // before the pools — see the normal exit below
        stop_db();
        exit_code_ = 1;
        return;
    }
    // Drop privileges after initialization (sockets bound, DB connected). A
    // switch that fails is a start that fails; the modules have started, so
    // they stop as on any exit.
    try
    {
        set_user(cfg_user(), cfg_group());
    }
    catch (const std::exception& e)
    {
        logger_->error("{} startup failed: {}", name_, e.what());
        retire_ipc();
        stop_http_server(loop);
        stop_modules(loop);
        detach_ipc();
        module_manager_.clear();   // before the pools — see the normal exit below
        stop_db();
        exit_code_ = 1;
        return;
    }
    ipc_.ready();

    // Set process title AFTER modules are registered
    auto names = module_manager_.module_names();
    set_process_title(names.empty()
        ? fmt::format("{}: single process {}", name_, cmdline_)
        : fmt::format("{}: single process ({})", name_, names));

    loop.run();

    // First: a request still waiting here ends now, and a new one from another
    // process is answered "stopping" while the work in flight is finished.
    // The channels stay open until the modules have stopped: an answer owed
    // to another process — given while the work is finished, or by on_stop()
    // as "failed" — still leaves, as an HTTP answer does.
    retire_ipc();

    stop_http_server(loop);
    stop_modules(loop);
    detach_ipc();
    // The modules go while the loop and the pools are alive: a module's
    // destructor, and those of the clients it owns, may cancel a timer, take a
    // descriptor off the loop or call into a pool. Left to ~Application, they
    // ran after this function's loop was gone and after stop_db().
    module_manager_.clear();
    stop_db();
    logger_->notice("{} single process exiting (pid={})", name_, ::getpid());
}

// ─── Worker / helper loops ───────────────────────────────────────────────────

void Application::worker_run()
{
    // Re-arm the alternate signal stack: POSIX does not inherit sigaltstack across fork().
    setup_crash_altstack();

    logger_->notice("{} worker process started (pid={})", name_, ::getpid());
    set_limit_nofile(cfg_limit_nofile());

    EventLoop loop;
    // However the function is left, an exception included, the modules and the
    // pools go before the loop: both are idempotent, the normal exit below has
    // already done it.
    AtExit release_loop_users([this] { module_manager_.clear(); stop_db(); });
    worker_loop_ = &loop;
    // Before the modules start: they register their handlers in on_start.
    attach_ipc(loop, ProcessRole::worker, "worker");

    loop.add_signal(SIGTERM, stop_signal(loop));
    loop.add_signal(SIGQUIT, stop_signal(loop));
    // SIGINT as SIGTERM in every child: Ctrl-C reaches the whole foreground
    // group, and its default action ended a child at once, its work dropped.
    loop.add_signal(SIGINT,  stop_signal(loop));
    loop.add_signal(SIGUSR1, [this](const signalfd_siginfo&) {
        logger_->notice("SIGUSR1 — worker reopening logs");
        logger_->reopen();
#ifdef WITH_POSTGRESQL
        if (pg_logger_) pg_logger_->reopen();
#endif
        for (auto& [_, file_log] : file_loggers_) file_log->reopen();
    });

    try
    {
        on_worker_start(loop);
        module_manager_.on_start();
    }
    catch (const std::exception& e)
    {
        logger_->error("{} worker startup failed: {}", name_, e.what());
        detach_ipc();
        module_manager_.clear();   // before the pools and the loop — see single_run
        stop_db();   // while the loop is alive, before ~Application — see single_run
        exit_code_ = 1;
        return;
    }
    // Drop privileges after initialization (sockets bound, DB connected) — see
    // single_run: a switch that fails stops the started modules as any exit.
    try
    {
        set_user(cfg_user(), cfg_group());
    }
    catch (const std::exception& e)
    {
        logger_->error("{} worker startup failed: {}", name_, e.what());
        retire_ipc();
        stop_http_server(loop);
        stop_modules(loop);
        detach_ipc();
        module_manager_.clear();   // before the pools and the loop — see single_run
        stop_db();
        exit_code_ = 1;
        return;
    }
    ipc_.ready();

    // Set process title AFTER modules are registered
    auto names = module_manager_.module_names();
    set_process_title(names.empty()
        ? fmt::format("{}: worker process", name_)
        : fmt::format("{}: worker process ({})", name_, names));

    loop.run();

    retire_ipc();   // first — see single_run

    stop_http_server(loop);
    stop_modules(loop);
    detach_ipc();
    module_manager_.clear();   // before the pools and the loop — see single_run
    stop_db();
    logger_->notice("{} worker process exiting (pid={})", name_, ::getpid());
}

void Application::helper_run()
{
    // Re-arm the alternate signal stack: POSIX does not inherit sigaltstack across fork().
    setup_crash_altstack();

    logger_->notice("{} helper process started (pid={})", name_, ::getpid());
    set_limit_nofile(cfg_limit_nofile());

    EventLoop loop;
#ifdef WITH_POSTGRESQL
    // Declared before the guard below: on an exception the guard runs first
    // and the lock goes after it, as on the normal exit.
    bool stopping = false;
    std::unique_ptr<PgLeaderLock> lock;
#endif
    // However the function is left, an exception included, the modules and the
    // pools go before the loop: both are idempotent, the normal exit below has
    // already done it.
    AtExit release_loop_users([this] { module_manager_.clear(); stop_db(); });
    attach_ipc(loop, ProcessRole::helper, "helper");

    loop.add_signal(SIGTERM, stop_signal(loop));
    loop.add_signal(SIGQUIT, stop_signal(loop));
    loop.add_signal(SIGINT,  stop_signal(loop));
    loop.add_signal(SIGUSR1, [this](const signalfd_siginfo&) {
        logger_->notice("SIGUSR1 — helper reopening logs");
        logger_->reopen();
#ifdef WITH_POSTGRESQL
        if (pg_logger_) pg_logger_->reopen();
#endif
        for (auto& [_, file_log] : file_loggers_) file_log->reopen();
    });

    bool started = false;
#ifdef WITH_POSTGRESQL
    PgLeaderLock* gate = nullptr;   // set under "process.leader"
#endif

    // Everything the helper does once it may: build its modules, start them,
    // arm the heartbeats. Run at once, or — under "process.leader" — when the
    // role's lock is taken.
    auto start = [&]() -> bool
    {
        try
        {
            on_helper_start(loop);
            module_manager_.on_start();
        }
        catch (const std::exception& e)
        {
            logger_->error("{} helper startup failed: {}", name_, e.what());
            exit_code_ = 1;
            return false;
        }

        started = true;

        // Drop privileges after initialization (DB connected). A switch that
        // fails is a start that fails; the modules have started (`started`),
        // so they stop as on any exit.
        try
        {
            set_user(cfg_user(), cfg_group());
        }
        catch (const std::exception& e)
        {
            logger_->error("{} helper startup failed: {}", name_, e.what());
            exit_code_ = 1;
            return false;
        }

        // Set process title AFTER modules are registered
        auto names = module_manager_.module_names();
        set_process_title(names.empty()
            ? fmt::format("{}: helper process", name_)
            : fmt::format("{}: helper process ({})", name_, names));

        // Module heartbeat — every 1 second (mirrors worker's heartbeat in start_http_server)
        loop.add_timer(std::chrono::seconds(1),
            [&]
            {
#ifdef WITH_POSTGRESQL
                // A leader past a stall: not before the lock is confirmed.
                if (gate && !gate->fresh())
                    return;
#endif
                module_manager_.heartbeat(std::chrono::system_clock::now());
            });

#ifdef WITH_POSTGRESQL
        // PgPool heartbeat — every 60 seconds (connection health check + reconnect)
        if (db_pool_) {
            loop.add_timer(std::chrono::seconds(60),
                [this]
                {
                    db_pool_->heartbeat();
                    for (auto& [_, pool] : named_pools_)
                        pool->heartbeat();
                });
        }
#endif
        return true;
    };

#ifdef WITH_POSTGRESQL
    try
    {
        lock = run_as_leader(loop, "helper", settings_.leader, stopping,
                             [&start, &loop] { if (!start()) loop.stop(); });
        gate = lock.get();
        leader_lock_ = lock.get();
    }
    catch (const std::exception& e)
    {
        logger_->error("{} helper startup failed: {}", name_, e.what());
        detach_ipc();
        exit_code_ = 1;
        return;
    }
    const bool up = lock || start();
#else
    const bool up = start();
#endif
    if (!up && !started)
    {
        detach_ipc();
        module_manager_.clear();   // before the pools and the loop — see single_run
        stop_db();   // while the loop is alive, before ~Application — see single_run
        return;
    }
    // Started — or, under "process.leader", a standby waiting for the lock: it
    // answers too (a gather sees it, with its modules not running). A start
    // that failed once its modules had started goes to the stop below.
    if (up)
    {
        ipc_.ready();
        loop.run();
    }

    retire_ipc();   // first — see single_run

#ifdef WITH_POSTGRESQL
    stopping = true;
#endif
    close_listener();
    if (started)
        stop_modules(loop);
    detach_ipc();
    module_manager_.clear();   // before the pools and the loop — see single_run
    stop_db();
#ifdef WITH_POSTGRESQL
    // Last: the lock goes with its connection, and a standby elsewhere starts
    // only once this process has finished its work.
    lock.reset();
#endif
    if (started || exit_code_ == 0)
        logger_->notice("{} helper process exiting (pid={})", name_, ::getpid());
}

// ─── Custom process loop ──────────────────────────────────────────────────

#ifdef WITH_POSTGRESQL

void Application::custom_process_run(CustomProcess& proc)
{
    // 1. The master's signal mask is dropped already (fork_child)

    // 2. Crash handler (POSIX does not inherit sigaltstack across fork)
    setup_crash_altstack();

    // 3. Limits + log
    logger_->notice("{} process '{}' started (pid={})", name_, proc.name(), ::getpid());
    set_limit_nofile(cfg_limit_nofile());

    // 4. EventLoop + signal handlers
    EventLoop loop;
    EventLoop::TimerId heartbeat_timer      = EventLoop::kInvalidTimer;
    EventLoop::TimerId pool_heartbeat_timer = EventLoop::kInvalidTimer;
    // Declared before the guard below: on an exception the guard runs first
    // and the lock goes after it, as on the normal exit.
    std::unique_ptr<PgLeaderLock> lock;

    // The process object (a ProcessModule inside its ModuleProcess), and the
    // modules it may have registered, are destroyed while the loop and the
    // pools are alive: their destructors, and those of the clients they own,
    // may cancel a timer, take a descriptor off the loop or call into a pool.
    // Left alone, the object lived in custom_processes_ until ~Application —
    // never, in a child that leaves by std::exit(). The heartbeat timers,
    // which call into the object, are cancelled first.
    //
    // The exits below call it; the guard calls it however the function is
    // left, an exception included. A second call does nothing: the timer ids
    // are reset, the entry is found by the address of `proc` and holds null
    // after the first call. `proc` is compared there, never dereferenced — and
    // must not be used anywhere after the first call (proc_name stands in).
    const std::string proc_name(proc.name());
    auto release_loop_users = [this, &proc, &loop, &heartbeat_timer, &pool_heartbeat_timer] {
        for (auto* t : {&heartbeat_timer, &pool_heartbeat_timer})
            if (*t != EventLoop::kInvalidTimer) {
                loop.cancel_timer(*t);
                *t = EventLoop::kInvalidTimer;
            }
        module_manager_.clear();
        auto it = std::find_if(custom_processes_.begin(), custom_processes_.end(),
            [&proc](const CustomProcessEntry& cp) { return cp.process.get() == &proc; });
        if (it != custom_processes_.end())
            it->process.reset();
        stop_db();
    };
    AtExit release_on_exit(release_loop_users);
    attach_ipc(loop, ProcessRole::custom, proc_name);

    loop.add_signal(SIGTERM, stop_signal(loop));
    loop.add_signal(SIGQUIT, stop_signal(loop));
    loop.add_signal(SIGINT,  stop_signal(loop));
    loop.add_signal(SIGUSR1, [this](const signalfd_siginfo&) {
        logger_->notice("SIGUSR1 — process reopening logs");
        logger_->reopen();
        if (pg_logger_) pg_logger_->reopen();
        for (auto& [_, file_log] : file_loggers_) file_log->reopen();
    });

    bool started = false;
    PgLeaderLock* gate = nullptr;   // set under "leader"

    // Steps 5–7: what the process does once it may. Run at once, or — under
    // "leader" — when the role's lock is taken; a standby holds no pool.
    auto start = [&]() -> bool
    {
        // 5. PgPool (if helper conninfo is configured). Lazy: a process that
        // never runs a query — one that only listens, or does no database
        // work at all — holds no pool connection.
        const auto& conninfo = settings().pg_conninfo_helper;
        if (!conninfo.empty()) {
            setup_db(loop, conninfo,
                static_cast<std::size_t>(settings().pg_pool_min),
                static_cast<std::size_t>(settings().pg_pool_max),
                /*lazy=*/true);
        }

        // 6. Process on_start
        try {
            proc.on_start(loop, *this);
        } catch (const std::exception& e) {
            logger_->error("{} process '{}' startup failed: {}",
                           name_, proc.name(), e.what());
            exit_code_ = 1;
            return false;
        }

        started = true;

        // 7. Drop privileges after initialization (sockets bound; the pool is
        // lazy — it connects at the first query, after this). A switch that
        // fails is a start that fails; on_start() has run (`started`), so the
        // process stops as on any exit.
        try {
            set_user(cfg_user(), cfg_group());
        } catch (const std::exception& e) {
            logger_->error("{} process '{}' startup failed: {}",
                           name_, proc.name(), e.what());
            exit_code_ = 1;
            return false;
        }

        // Set process title AFTER on_start (modules may be registered)
        auto names = module_manager_.module_names();
        set_process_title(names.empty()
            ? fmt::format("{}: {} process", name_, proc.title())
            : fmt::format("{}: {} process ({})", name_, proc.title(), names));

        // 7. Heartbeat timer (1s). The id is kept because a shutdown runs the loop
        // again, before on_stop() and after it: a beat while the work in flight is
        // finished would start a new pass the finish then waits for, and a process
        // whose session was released in on_stop() would, beating during the last
        // drain, log back in and leave behind the very session the drain exists to
        // close. Modules are latched by ModuleManager; a custom process has no
        // manager, so its timer is cancelled by hand, before on_stopping().
        heartbeat_timer = loop.add_timer(std::chrono::seconds(1),
            [&proc, &gate] {
                // A leader past a stall: not before the lock is confirmed.
                if (gate && !gate->fresh())
                    return;
                proc.heartbeat(std::chrono::system_clock::now());
            });

        // 7b. PgPool heartbeat — every 60 seconds, mirroring worker_run() and
        // helper_run(). A custom process is its own OS process with its own pool
        // and its own LISTEN connection, and this timer was simply absent here:
        // nothing in the process ever checked connection health. A process
        // listening on a channel therefore had no way at all to
        // notice a lost subscription — the recovery path in PgPool existed but
        // had nothing to drive it. Cancelled next to the one above, and for the
        // same reason: the shutdown drains re-run the loop.
        if (db_pool_)
            pool_heartbeat_timer = loop.add_timer(std::chrono::seconds(60),
                [this] {
                    db_pool_->heartbeat();
                    for (auto& [_, pool] : named_pools_)
                        pool->heartbeat();
                });

        return true;
    };

    bool stopping = false;
    try {
        lock = run_as_leader(loop, proc_name,
            config_->get_bool(fmt::format("module.{}.leader", proc.name()), settings_.leader),
            stopping, [&start, &loop] { if (!start()) loop.stop(); });
        gate = lock.get();
        leader_lock_ = lock.get();
    } catch (const std::exception& e) {
        logger_->error("{} process '{}' startup failed: {}", name_, proc_name, e.what());
        detach_ipc();
        release_loop_users();
        exit_code_ = 1;
        return;
    }

    const bool up = lock || start();
    if (!up && !started) {
        detach_ipc();
        release_loop_users();   // proc is gone from here on
        return;
    }
    // A start that failed once on_start() had run goes to the stop below.
    if (up) {
        ipc_.ready();   // started, or a standby — see helper_run

        // 8. Event loop
        loop.run();
    }
    stopping = true;
    retire_ipc();   // first — see single_run

    // 9. Cleanup: the heartbeats go first, so that finishing the work in flight
    // does not start a new pass; then on_stopping(), stop_work(), then stop_db()
    // while EventLoop is still alive.
    close_listener();
    if (started) {
        loop.cancel_timer(heartbeat_timer);
        heartbeat_timer = EventLoop::kInvalidTimer;
        if (pool_heartbeat_timer != EventLoop::kInvalidTimer) {
            loop.cancel_timer(pool_heartbeat_timer);
            pool_heartbeat_timer = EventLoop::kInvalidTimer;
        }
        try {
            proc.on_stopping();
        } catch (const std::exception& e) {
            logger_->error("{} process '{}' on_stopping failed: {}", name_, proc.name(), e.what());
        }
        stop_work(loop,
                  [&proc] { return proc.busy(); },
                  [&proc] { return std::string(proc.name()); },
                  [] {},
                  [&proc] { proc.on_stop(); });
    }
    detach_ipc();
    release_loop_users();   // proc is gone from here on
    // Last: the lock goes with its connection, and a standby elsewhere starts
    // only once this process has finished its work.
    lock.reset();

    if (started || exit_code_ == 0)
        logger_->notice("{} process '{}' exiting (pid={})",
                        name_, proc_name, ::getpid());
}

#else

void Application::custom_fn_run(const std::function<void(EventLoop&)>& fn, std::string_view name)
{
    EventLoop loop;
    attach_ipc(loop, ProcessRole::custom, name);
    loop.add_signal(SIGTERM, [&loop](const signalfd_siginfo&) { loop.stop(); });
    loop.add_signal(SIGQUIT, [&loop](const signalfd_siginfo&) { loop.stop(); });
    loop.add_signal(SIGINT,  [&loop](const signalfd_siginfo&) { loop.stop(); });
    // The master forwards it to every child; its default action ends one.
    loop.add_signal(SIGUSR1, [this](const signalfd_siginfo&) {
        logger_->notice("SIGUSR1 — custom process reopening logs");
        logger_->reopen();
        for (auto& [_, file_log] : file_loggers_) file_log->reopen();
    });
    try
    {
        fn(loop);
    }
    catch (...)
    {
        detach_ipc();
        throw;
    }
    ipc_.ready();
    loop.run();
    detach_ipc();
}

#endif // WITH_POSTGRESQL

#ifdef WITH_POSTGRESQL

// ─── Leadership of a background role ─────────────────────────────────────────

std::unique_ptr<PgLeaderLock> Application::run_as_leader(
    EventLoop& loop, std::string_view role, bool enabled, const bool& stopping,
    std::function<void()> start)
{
    if (!enabled)
        return nullptr;

    // The lock rides on the helper's connection settings: in a typical
    // deployment that one reaches PostgreSQL directly (LISTEN needs a session
    // too), while the worker's may go through transaction pooling.
    const auto& conninfo = settings_.pg_conninfo_helper;
    if (conninfo.empty())
        throw std::runtime_error(fmt::format(
            "'{}' is configured as a leader role, but there is no PostgreSQL "
            "connection to hold its lock on (postgres.helper)", role));

    auto lock = std::make_unique<PgLeaderLock>(loop, conninfo,
        fmt::format("{}/{}", name_, role),
        fmt::format("{} {} {}", name_, role, node_process_id()),
        std::chrono::seconds(settings_.leader_interval), logger_.get());

    set_process_title(fmt::format("{}: {} process (standby)", name_, role));

    if (!settings_.master)
        logger_->warn("{} {}: leader mode without a master process — after a loss nobody "
                      "restarts this process but the service supervisor", name_, role);

    // No retry in place: modules are not asked to survive on_stop() followed
    // by on_start(). The process ends, the master starts a new one, and that
    // one waits as a standby like any other.
    lock->start(std::move(start),
        [this, &loop, &stopping, r = std::string(role)](std::string_view why)
        {
            // During a shutdown already under way the loss is expected (the
            // drain re-runs the loop) and must not turn a clean exit into 1.
            if (stopping) {
                logger_->notice("{} {}: leadership lost while stopping ({})", name_, r, why);
                return;
            }
            logger_->error("{} {}: leadership lost ({}) — stopping; the process exits "
                           "and a fresh one waits as a standby", name_, r, why);
            exit_code_ = 1;
            loop.stop();
        });

    return lock;
}

#endif // WITH_POSTGRESQL

// ─── Process spawning ────────────────────────────────────────────────────────

namespace
{
// fork() refused: the state of the host, not of the child (respawn_child).
struct ForkRefused : std::system_error
{
    using std::system_error::system_error;
};
} // namespace

pid_t Application::fork_child(ProcessRole role, std::string child_name,
                               std::function<void()> custom_fn)
{
    // A slot and the channels, before fork: the child inherits them, the
    // master hands its inbox to the others. False — it runs without channels.
    ipc_.master_prepare(role, child_name, process_number(role, child_name));
#ifdef APOSTOL_EPOLL_ET
    // A worker's slot in the accept balance, set aside before fork on the
    // terms start_http_server() joins it: connections queued on the socket
    // while the workers start are left to the ones not running yet, not taken
    // whole by the first that runs. A respawn and a reload start the same way.
    if (role == ProcessRole::worker && listen_fd_ >= 0 && settings_.effective_workers() > 1)
        accept_balance_.reserve();
#endif

    pid_t pid = ::fork();
    if (pid < 0)
    {
        const int err = errno;
        accept_balance_.reserved_for(pid);
        ipc_.master_fork_failed();
        throw ForkRefused(err, std::system_category(), "fork");
    }

    if (pid == 0)
    {
        // ── Child process ──────────────────────────────────────────────────
        // First: what of the master's channels is not this child's is closed.
        ipc_.master_forked_child();
        // A child forked by a respawn or a reload, from inside the master's
        // loop, holds copies of that loop's descriptors for its whole life.
        if (master_loop_)
        {
            master_loop_->release_after_fork();
            master_loop_ = nullptr;
        }
        ::prctl(PR_SET_PDEATHSIG, SIGTERM);

        // The master blocks its signals, for its signalfd; the child starts with
        // none blocked, and its own loop blocks those it takes.
        sigset_t empty;
        sigemptyset(&empty);
        ::sigprocmask(SIG_SETMASK, &empty, nullptr);

        role_ = role;

        // Nothing may unwind past this point. Above it are the master's frames,
        // copied by fork() — and a respawn forks from inside the master's loop,
        // so they include master_run() and its EventLoop. An exception out of the
        // child's own loop used to reach the catch in run() through them: the
        // copy of ~EventLoop took the signalfd off the epoll instance the child
        // shares with the master, and the master stopped hearing signals —
        // SIGCHLD and SIGTERM pending, children left as zombies, only kill -9.
        // std::exception only, as run() catches: anything else still
        // terminates without unwinding. The log line is guarded too — a throw
        // from it (a failed write, a rotation) would leave by the same road.
        try
        {
            if (role == ProcessRole::worker)
                worker_run();
            else if (role == ProcessRole::helper)
                helper_run();
            else if (role == ProcessRole::custom && custom_fn)
                custom_fn();
        }
        catch (const std::exception& e)
        {
            exit_code_ = 1;
            try {
                logger_->error("{} '{}' fatal: {}", role_name(role), child_name, e.what());
            } catch (...) {}
        }

        // exit_code_, not a literal 0: a child whose startup threw sets exit_code_
        // to 1 and returns here, and exiting 0 anyway reported a failed start to the
        // master — and to anyone watching exit codes, the first thing a human or a
        // monitor checks — as a clean exit. The master then logs "exited with code 0"
        // for what was a failure.
        std::exit(exit_code_);
    }

    // ── Parent (master) ────────────────────────────────────────────────────
    accept_balance_.reserved_for(pid);
    ipc_.master_forked_parent(pid);
    logger_->notice("spawned {} '{}' pid={}", role_name(role), child_name, pid);
    children_.push_back({pid, role, std::move(child_name), false});
    return pid;
}

void Application::spawn_workers()
{
    int count = settings_.effective_workers();
    for (int i = 0; i < count; ++i)
    {
        auto name = fmt::format("worker#{}", i + 1);
        if (master_loop_)
            respawn_child(ProcessRole::worker, std::move(name));
        else
            fork_child(ProcessRole::worker, std::move(name));
    }
}

void Application::spawn_helper()
{
    if (master_loop_)
        respawn_child(ProcessRole::helper, "helper");
    else
        fork_child(ProcessRole::helper, "helper");
}

void Application::spawn_later(ProcessRole role, std::string name,
                              std::chrono::steady_clock::time_point due, bool quiet)
{
    later_spawns_.push_back({role, std::move(name), due, quiet});
}

void Application::spawn_due()
{
    if (later_spawns_.empty())
        return;
    if (shutting_down_)
        return later_spawns_.clear();
    const auto now = std::chrono::steady_clock::now();
    std::vector<LaterSpawn> due;
    for (auto it = later_spawns_.begin(); it != later_spawns_.end();)
    {
        if (it->due <= now)
        {
            due.push_back(std::move(*it));
            it = later_spawns_.erase(it);
        }
        else
            ++it;
    }
    for (auto& d : due)
    {
        // A reload since then has started a process of this name.
        bool running = false;
        for (const auto& child : children_)
            if (child.name == d.name && !child.shutting_down)
                running = true;
        if (running || shutting_down_)
            continue;
        if (!d.quiet)
            logger_->notice("respawning {} '{}'", role_name(d.role), d.name);
        respawn_child(d.role, std::move(d.name));
    }
}

bool Application::respawn_child(ProcessRole role, std::string name)
{
    std::function<void()> run;
    if (role == ProcessRole::custom)
    {
        // The entry by name; the child calls custom_process_run() on it.
        auto it = std::find_if(custom_processes_.begin(), custom_processes_.end(),
            [&name](const CustomProcessEntry& cp) { return cp.name == name; });
        if (it == custom_processes_.end())
        {
            logger_->error("cannot respawn custom '{}': entry not found", name);
            return false;
        }
#ifdef WITH_POSTGRESQL
        run = [this, &cp = *it] { custom_process_run(*cp.process); };
#else
        run = [this, fn = it->fn, n = it->name] { custom_fn_run(fn, n); };
#endif
    }

    // fork() refused (EAGAIN at the process limit, ENOMEM) is the state of the
    // host, not of this child. Out of here it would leave the master's loop and
    // the master with it — and every child after it, by PDEATHSIG. The master
    // stays, and tries again later; the child is missing until then.
    // Only the refusal: a failure after the fork leaves a child behind, and a
    // second fork for it would be a second process of the name.
    try
    {
        fork_child(role, name, std::move(run));
        return true;
    }
    catch (const ForkRefused& e)
    {
        logger_->error("cannot start {} '{}': {} — trying again in {} s",
                       role_name(role), name, e.what(), kForkRetry.count());
    }

    if (master_loop_)
        spawn_later(role, std::move(name), std::chrono::steady_clock::now() + kForkRetry, false);
    return false;
}

// ─── Reaping children ────────────────────────────────────────────────────────

void Application::reap_children()
{
    int status = 0;
    pid_t pid;

    while ((pid = ::waitpid(-1, &status, WNOHANG)) > 0)
    {
        accept_balance_.release(pid);
        ipc_.master_reaped(pid);

        auto it = std::find_if(children_.begin(), children_.end(),
            [pid](const ChildInfo& c) { return c.pid == pid; });

        if (it == children_.end())
        {
            logger_->warn("reaped unknown child pid={}", pid);
            continue;
        }

        bool respawn = !it->shutting_down && !shutting_down_;
        ProcessRole respawn_role = it->role;
        std::string respawn_name = it->name;

        const auto now = std::chrono::steady_clock::now();

        // A crash-looping child, once its backoff has latched at the ceiling, would
        // otherwise repeat its per-event lines below — this exit notice, the backoff
        // warning, the respawn notice — every few seconds for as long as it lasts:
        // thousands of lines a day on an unattended server nobody restarts for months.
        // We never stop retrying (a process that gives up for good is worse there),
        // but past the ceiling we stop narrating each attempt and print one summary
        // line every few minutes instead. The ramp up to the ceiling still logs each
        // step. The storm is latched and read per child name, so one child's flood
        // never hides another's. Recovery is decided HERE, before the exit notice: the
        // death that ends a storm (a child up over a minute, then dead) clears the
        // latch first, so its own exit line — the one carrying new information — still
        // prints. Only while respawning: during shutdown these exits are expected and
        // stay quiet on their own.
        // The decision and the narration are split on purpose. The latch must be
        // cleared HERE, before `storm` is read below, or the exit line of the death
        // that ends a storm is swallowed (the latch would still read set). But the
        // recovery NOTICE is deferred to a local and printed after the exit line, so
        // the log reads forward: first the death, then the line saying it ended the
        // storm — not "recovered" ahead of the exit that triggered it.
        bool storm_ended = false;
        int  ended_attempts = 0;
        RespawnState* rsp = nullptr;
        if (respawn)
        {
            rsp = &respawn_state_[respawn_name];
            if (now - rsp->last_time > std::chrono::seconds(60))
            {
                // Stable for over a minute, then died. Clear the latch and remember
                // whether we were in a storm — the notice comes after the exit line.
                storm_ended    = rsp->storm;
                ended_attempts = rsp->storm_attempts;
                rsp->rapid_count    = 0;
                rsp->storm          = false;
                rsp->storm_attempts = 0;
                rsp->last_storm_log = {};
            }
        }
        const bool storm = rsp && rsp->storm;

        const std::string exit_desc = WIFEXITED(status)
            ? fmt::format("code {}", WEXITSTATUS(status))
            : WIFSIGNALED(status) ? fmt::format("signal {}", WTERMSIG(status))
                                  : std::string("unknown status");

        if (!storm)
        {
            if (WIFEXITED(status))
                logger_->notice("{} '{}' (pid={}) exited with {}",
                    role_name(it->role), it->name, pid, exit_desc);
            else if (WIFSIGNALED(status))
                logger_->warn("{} '{}' (pid={}) killed by {}",
                    role_name(it->role), it->name, pid, exit_desc);
        }

        // After the exit line: the quiet summaries stop here and silence should not be
        // the only sign the storm ended. "since its previous exit", not "was up":
        // last_time is stamped at reaping, so the interval is death-to-death and
        // includes the backoff itself.
        if (storm_ended)
            logger_->notice("{} '{}' recovered: over a minute since its previous exit "
                            "— storm ended after {} respawn attempts",
                            role_name(respawn_role), respawn_name, ended_attempts);

        children_.erase(it);

        if (respawn)
        {
            // ── Respawn rate limiting ────────────────────────────────────────
            // Prevent tight crash loops: if a child exits too quickly, delay the
            // respawn with exponential backoff (1s → 2s → 4s, max 30s). Recovery
            // (60s stable) is handled above, before the exit notice. All state is
            // this child's own.
            RespawnState& rs = *rsp;
            int delay = 0;
            if (now - rs.last_time < std::chrono::seconds(2))
            {
                ++rs.rapid_count;
                if (rs.rapid_count > 3)
                    // Cap the shift exponent: with no timer loop (master_loop_ null)
                    // respawns are immediate, rapid_count can run away, and 1<<n is UB
                    // past the width of int. 1<<5 = 32 already exceeds the 30s ceiling.
                    delay = std::min(1 << std::min(rs.rapid_count - 3, 5), 30);
            }
            rs.last_time = now;

            // Latch the storm the first time the backoff reaches its ceiling, and hold
            // the ceiling while latched. Without the hold the delay oscillates 30→0 —
            // after a delayed respawn the child no longer dies "fast", rapid_count stops
            // growing and delay falls back to 0 — so the master would fork twice per
            // ceiling window while the summary still claims "backoff at its 30s ceiling".
            // Latched, the ceiling is real and the fork rate in a storm halves. Recovery
            // above clears the latch.
            if (delay >= 30)
                rs.storm = true;
            else if (rs.storm)
                delay = 30;
            const bool storm_now = rs.storm;

            // The fork itself. It used to run right here, and the backoff above was a
            // ::sleep() right before it — but reap_children() runs inside the master's
            // SIGCHLD handler, so that sleep stalled the master's entire event loop:
            // for up to 30s it reaped no other dead children and answered no signals,
            // SIGTERM included, so a shutdown could hang half a minute. Now the fork is
            // packaged and, when throttled, held for the master's tick (once a second,
            // spawn_due); the master keeps turning through the delay. The rate limit
            // itself is unchanged, give or take the tick — a crash loop is still spaced
            // out, just not by freezing the master to do it.
            auto do_respawn = [this, respawn_role, respawn_name, quiet = storm_now]() mutable {
                // Re-check at fire time, not only when this was scheduled: a delayed
                // respawn could otherwise fork a new child into a master that began
                // shutting down during the backoff. Shutdown wins that race by two
                // orders of magnitude and the SIGKILL escalation would reap the stray
                // anyway, but the guard removes the reasoning entirely.
                if (shutting_down_)
                    return;

                if (!quiet)
                    logger_->notice("respawning {} '{}'", role_name(respawn_role), respawn_name);

                respawn_child(respawn_role, std::move(respawn_name));
            };

            // Backoff logging. Up the ramp (delay 2→4→8→16s) each step is announced —
            // there are only a few, and they show the escalation. Once the storm is
            // latched (delay reached the 30s ceiling, and held there above) the
            // per-attempt warning is replaced by one summary line at most every few
            // minutes, carrying the running attempt tally and the last exit status so
            // the operator sees the process is failing and how — without a line every
            // few seconds. The retry never stops, only the narration does.
            if (storm_now)
            {
                ++rs.storm_attempts;
                if (rs.last_storm_log.time_since_epoch().count() == 0 ||
                    now - rs.last_storm_log >= kStormLogInterval)
                {
                    logger_->warn("{} '{}' keeps failing to stay up — {} respawn attempts "
                                  "so far, last exit {}, backoff at its 30s ceiling; still "
                                  "retrying, this line at most every {} min",
                                  role_name(respawn_role), respawn_name, rs.storm_attempts,
                                  exit_desc,
                                  std::chrono::duration_cast<std::chrono::minutes>(
                                      kStormLogInterval).count());
                    rs.last_storm_log = now;
                    // storm_attempts is the running tally since the storm latched; it is
                    // reset only on recovery, so the count only grows across summaries.
                }
            }
            else if (delay > 0)
            {
                logger_->warn("rapid respawn detected ({} in a row) — delaying {} '{}' by {}s",
                              rs.rapid_count, role_name(respawn_role), respawn_name, delay);
            }

            if (delay > 0 && master_loop_)
            {
                // The master's tick starts it: no timer is made here, where the
                // descriptors may be what has run out.
                spawn_later(respawn_role, respawn_name, now + std::chrono::seconds(delay), storm_now);
            }
            else
            {
                do_respawn();
            }
        }
    }
}

// ─── Shutdown ────────────────────────────────────────────────────────────────

void Application::fast_shutdown()
{
    logger_->notice("fast shutdown requested");
    shutting_down_ = true;

    // Nothing respawns from here on, so the listening socket has no further use
    // here; closed, it goes once the stopping children have closed their copies
    // (stop_http_server), and a new connection is refused at once instead of
    // waiting in a backlog nobody accepts from.
    close_listener();

    // Proactively reap any zombie children first (they won't generate new SIGCHLD).
    reap_children();

    for (auto& child : children_)
    {
        child.shutting_down = true;
        ipc_.master_retire(child.pid);
        ::kill(child.pid, SIGTERM);
    }
    // Do NOT clear children_ here: SIGCHLD handler reaps them one-by-one
    // and stops the master loop once all are gone (mirrors v1 ReapChildren path).
}

void Application::graceful_shutdown()
{
    logger_->notice("graceful shutdown requested");
    shutting_down_ = true;
    graceful_ = true;

    close_listener();   // as in fast_shutdown()

    // Proactively reap any zombie children first (they won't generate new SIGCHLD).
    reap_children();

    for (auto& child : children_)
    {
        child.shutting_down = true;
        ipc_.master_retire(child.pid);
        ::kill(child.pid, SIGQUIT);
    }
    // The master loop will call loop.stop() once children_ is empty (via SIGCHLD handler)
}

// ─── Rolling restart (SIGHUP) ────────────────────────────────────────────────

bool Application::rolling_restart()
{
    // Stopping: nothing is to be started any more, and the listening socket is
    // closed already — a worker forked now would bind a socket of its own and
    // serve past the stop, and under SIGQUIT the master would wait for it.
    if (shutting_down_)
    {
        logger_->notice("reload ignored — the server is stopping");
        return false;
    }

    // The same reading as a start (read_config): the file, validate(), oauth2/
    // and sites/ into locals, swapped in one step only when all of it is good.
    // The new processes fork from this master, so what it holds is what they
    // get — the providers included, which this path used to leave as they were
    // at start.
    try
    {
        load_config(/*reload=*/true);
    }
    catch (const ConfigError& e)
    {
        logger_->error("config reload failed: {} — keeping old config", e.what());
        return false;
    }

    // Mark old workers and helpers for retirement
    // (custom processes are also restarted — mirrors v1 StartCustomProcesses(JUST_RESPAWN))
    for (auto& child : children_)
    {
        child.shutting_down = true;
        // Out of a gather from now on: the new generation answers for it.
        ipc_.master_retire(child.pid);
    }

    // The new generation: custom processes, the helper (if configured), the
    // workers. A fork refused here is tried again later (respawn_child); the
    // rest of the generation starts, and the old one is told to stop as ever.
    for (auto& cp : custom_processes_)
        respawn_child(ProcessRole::custom, cp.name);

    if (cfg_helper())
        spawn_helper();

    spawn_workers();

    // Allow new processes a moment to start before old ones stop
    // (mirrors v1 usleep(100 * 1000) in CProcessMaster::Run sig_reconfigure branch)
    ::usleep(100 * 1000);

    // Then tell old processes to exit gracefully
    for (auto& child : children_)
    {
        if (child.shutting_down)
            ::kill(child.pid, SIGQUIT);
    }

    return true;
}

// ─── OS-level helpers ─────────────────────────────────────────────────────────

void Application::init_setproctitle(int argc, char* argv[])
{
    os_argc_ = argc;
    os_argv_ = argv;

    // Calculate contiguous argv+environ memory extent
    os_argv_last_ = os_argv_[0];
    for (int i = 0; i < os_argc_; ++i) {
        if (os_argv_last_ == os_argv_[i])
            os_argv_last_ = os_argv_[i] + std::strlen(os_argv_[i]) + 1;
    }

    // Copy environ to heap, extend os_argv_last_ through contiguous environ entries.
    // Once per process: a second Application finds it moved already.
    static bool environ_moved = false;
    if (environ_moved)
        return;
    environ_moved = true;
    std::size_t env_size = 0;
    for (int i = 0; environ[i]; ++i)
        env_size += std::strlen(environ[i]) + 1;

    if (env_size > 0) {
        os_environ_ = new char[env_size];
        char* dst = os_environ_;

        for (int i = 0; environ[i]; ++i) {
            std::size_t len = std::strlen(environ[i]) + 1;
            if (os_argv_last_ == environ[i]) {
                os_argv_last_ = environ[i] + len;
            }
            std::memcpy(dst, environ[i], len);
            environ[i] = dst;
            dst += len;
        }
        os_argv_last_--;  // point to last usable byte
    }
}

void Application::set_process_title(std::string_view title)
{
    // 1. prctl — sets thread name (/proc/pid/comm, max 15 chars)
    std::string short_name(title.substr(0, 15));
    ::prctl(PR_SET_NAME, short_name.c_str(), 0, 0, 0);

    // 2. argv[0] rewrite — sets full title (/proc/pid/cmdline, htop/ps)
    if (!os_argv_ || !os_argv_last_)
        return;

    os_argv_[1] = nullptr;

    auto max_len = static_cast<std::size_t>(os_argv_last_ - os_argv_[0]);
    auto copy_len = std::min(title.size(), max_len);

    std::memcpy(os_argv_[0], title.data(), copy_len);

    // Pad remaining space with NUL
    if (copy_len < max_len)
        std::memset(os_argv_[0] + copy_len, '\0', max_len - copy_len);
}

void Application::set_limit_nofile(std::uint32_t limit)
{
    if (limit == 0)
        return;
    struct rlimit rl{limit, limit};
    if (::setrlimit(RLIMIT_NOFILE, &rl) == -1)
    {
        // logger may not be available in all contexts; use stderr fallback
        write_stderr(LogLevel::error,
                     fmt::format("setrlimit(RLIMIT_NOFILE, {}): {}\n", limit, std::strerror(errno)));
    }
}

namespace
{
[[noreturn]] void privilege_error(const std::string& what, int err)
{
    throw std::system_error(err, std::system_category(), "cannot drop privileges: " + what);
}
} // namespace

void Application::set_user(std::string_view user, std::string_view group)
{
    if (user.empty())
        return;

    // Only root can switch user/group — skip silently when running unprivileged
    if (::getuid() != 0)
        return;

    // A switch that fails is a start that fails: the process would serve on
    // as root — or as root with another group, when setgid() had passed. The
    // caller runs it inside its startup, so the error ends the process with
    // code 1 and one line in the log, as any other failed start.
    const std::string user_s(user);
    const std::string group_s(group);

    // Look up group first (if specified)
    if (!group_s.empty())
    {
        errno = 0;
        struct group* grp = ::getgrnam(group_s.c_str());
        if (!grp)
            privilege_error(fmt::format("group '{}' not found", group_s), errno ? errno : ENOENT);
        if (::setgid(grp->gr_gid) == -1)
            privilege_error(fmt::format("setgid({})", grp->gr_gid), errno);
    }

    errno = 0;
    struct passwd* pw = ::getpwnam(user_s.c_str());
    if (!pw)
        privilege_error(fmt::format("user '{}' not found", user_s), errno ? errno : ENOENT);

    if (group_s.empty() && ::setgid(pw->pw_gid) == -1)
        privilege_error(fmt::format("setgid({})", pw->pw_gid), errno);

    // Initialize supplementary groups (required before setuid for proper group access).
    // By this point setgid() has already been called with the correct gid.
    if (::initgroups(pw->pw_name, ::getgid()) == -1)
        privilege_error(fmt::format("initgroups('{}', {})", pw->pw_name, ::getgid()), errno);

    if (::setuid(pw->pw_uid) == -1)
        privilege_error(fmt::format("setuid({})", pw->pw_uid), errno);
}

// ─── Directories ──────────────────────────────────────────────────────────────

void Application::create_directories()
{
    if (settings_.prefix.empty())
        return;

    namespace fs = std::filesystem;
    std::error_code ec;

    // Always create directories needed for PID and log files
    if (!settings_.pid_file.empty())
        fs::create_directories(settings_.pid_file.parent_path(), ec);
    if (!settings_.error_log.empty())
        fs::create_directories(settings_.error_log.parent_path(), ec);

    // Standard prefix subdirectories — from config "directories" array or defaults
    std::vector<std::string> dirs{"logs", "conf", "cache"};
    if (config_ && config_->has("directories"))
    {
        auto& arr = config_->json()["directories"];
        if (arr.is_array())
        {
            dirs.clear();
            for (auto& d : arr)
                if (d.is_string())
                    dirs.push_back(d.get<std::string>());
        }
    }

    const fs::path p(settings_.prefix);
    for (const auto& dir : dirs)
        fs::create_directories(p / dir, ec);
}

// ─── Custom processes ─────────────────────────────────────────────────────────

#ifdef WITH_POSTGRESQL
void Application::add_custom_process(std::unique_ptr<CustomProcess> proc)
{
    auto name = std::string(proc->name());
    custom_processes_.push_back({std::move(name), std::move(proc)});
}

void Application::add_custom_process(std::unique_ptr<ProcessModule> mod)
{
    add_custom_process(std::make_unique<ModuleProcess>(std::move(mod)));
}
#else
void Application::add_custom_process(std::string name, std::function<void(EventLoop&)> fn)
{
    custom_processes_.push_back({std::move(name), std::move(fn)});
}
#endif

#ifdef WITH_POSTGRESQL

// ─── PostgreSQL pool ─────────────────────────────────────────────────────────

PgPool& Application::setup_db(EventLoop& loop, std::string conninfo,
                               std::size_t min_conns, std::size_t max_conns,
                               bool lazy)
{
    // Create dedicated postgres logger: a file when log.postgres names one,
    // otherwise stderr at log.level
    {
        pg_logger_ = std::make_unique<Logger>();

        bool have_file = false;

        if (!settings_.postgres_log.empty()) {
            try {
                std::filesystem::create_directories(settings_.postgres_log.parent_path());
                pg_logger_->set_file_target(settings_.postgres_log.string(), settings_.log_max_size,
                                             settings_.log_keep_rotated, settings_.log_compress);
                have_file = true;
            } catch (const std::exception& e) {
                logger_->warn("cannot open postgres log '{}': {}",
                    settings_.postgres_log.string(), e.what());
            }
        }

        // Where the PostgreSQL traffic goes decides how loud it may be.
        //
        // A dedicated postgres.log is asked for on purpose and protected by file
        // permissions, so it keeps the full statement journal that makes "what
        // exactly went to the database" answerable. Without one the only outlet is
        // stderr — which on a container deployment means `docker logs`, readable by
        // anyone with the daemon socket — so it follows log.level like everything
        // else instead of always printing every statement at debug.
        if (have_file) {
            pg_logger_->set_level(LogLevel::debug);
        } else {
            pg_logger_->add_target(std::make_unique<StderrTarget>());
            pg_logger_->set_level(safe_log_level(settings_.log_level));
        }
    }

    db_pool_ = std::make_unique<PgPool>(loop, std::move(conninfo),
        min_conns, max_conns, pg_logger_.get());
    db_pool_->set_reset(settings_.pg_reset);
    db_pool_->set_stall_timeout(std::chrono::seconds(settings_.pg_stall_timeout));
    db_pool_->set_session_timeout(std::chrono::seconds(settings_.pg_session_timeout));
    db_pool_->set_idle_timeout(std::chrono::seconds(settings_.pg_pool_idle_timeout));
    db_pool_->set_lifetime(std::chrono::seconds(settings_.pg_pool_lifetime));
    db_pool_->set_queue_limit(static_cast<std::size_t>(settings_.pg_pool_queue_limit));
    db_pool_->set_queue_timeout(std::chrono::seconds(settings_.pg_pool_queue_timeout));
    db_pool_->set_lazy(lazy);
    db_pool_->start();
    return *db_pool_;
}

PgPool& Application::db_pool()
{
    if (!db_pool_)
        throw std::logic_error("setup_db() must be called before db_pool()");
    return *db_pool_;
}

PgPool& Application::db_pool(std::string_view role)
{
    // "worker" or empty → default pool
    if (role.empty() || role == "worker")
        return db_pool();

    std::string key(role);

    // Return cached pool if already created
    auto it = named_pools_.find(key);
    if (it != named_pools_.end())
        return *it->second;

    // Determine conninfo for the requested role
    std::string conninfo;
    if (role == "helper")
        conninfo = settings_.pg_conninfo_helper;
    else if (role == "kernel")
        conninfo = settings_.pg_conninfo_kernel;
    else
        throw std::logic_error(fmt::format("unknown db_pool role: '{}'", role));

    if (conninfo.empty())
        throw std::logic_error(fmt::format("postgres.{} not configured", role));

    if (!worker_loop_)
        throw std::logic_error("db_pool(role) called before event loop is ready");

    // Create pool with the same logger and pool size settings
    auto pool = std::make_unique<PgPool>(*worker_loop_, std::move(conninfo),
        static_cast<std::size_t>(settings_.pg_pool_min),
        static_cast<std::size_t>(settings_.pg_pool_max),
        pg_logger_.get());
    pool->set_reset(settings_.pg_reset);
    pool->set_stall_timeout(std::chrono::seconds(settings_.pg_stall_timeout));
    pool->set_session_timeout(std::chrono::seconds(settings_.pg_session_timeout));
    pool->set_idle_timeout(std::chrono::seconds(settings_.pg_pool_idle_timeout));
    pool->set_lifetime(std::chrono::seconds(settings_.pg_pool_lifetime));
    pool->set_queue_limit(static_cast<std::size_t>(settings_.pg_pool_queue_limit));
    pool->set_queue_timeout(std::chrono::seconds(settings_.pg_pool_queue_timeout));
    pool->start();

    auto& ref = *pool;
    named_pools_.emplace(std::move(key), std::move(pool));
    return ref;
}

#endif // WITH_POSTGRESQL

// ─── File loggers ────────────────────────────────────────────────────────────

Logger& Application::file_logger(std::string_view name, const std::filesystem::path& file)
{
    if (auto it = file_loggers_.find(name); it != file_loggers_.end())
        return *it->second;

    auto log = std::make_unique<Logger>();
    log->set_level(safe_log_level(settings_.log_level));
    log->add_target(std::make_unique<StderrTarget>());

    if (!file.empty()) {
        try {
            if (file.has_parent_path())
                std::filesystem::create_directories(file.parent_path());
            log->set_file_target(file.string(), settings_.log_max_size,
                settings_.log_keep_rotated, settings_.log_compress);
        } catch (const std::exception& e) {
            logger_->warn("cannot open log '{}' of '{}': {}", file.string(), name, e.what());
        }
    }
    return *file_loggers_.emplace(std::string(name), std::move(log)).first->second;
}

Logger& Application::stream_logger()
{
    return file_logger("stream", settings_.stream_log);
}

// ─── Stop: HTTP side ─────────────────────────────────────────────────────────

void Application::close_listener() noexcept
{
    // In the master: its own socket. In a child: the copy fork() left it, which
    // only the master needs (TcpListener owns it); the processes still holding
    // the socket keep it open.
    master_listener_.reset();
    listen_fd_ = -1;
}

void Application::stop_http_server(EventLoop& loop)
{
    if (http_stopping_)
        return;
    http_stopping_ = true;

    // The listener first: no connection is accepted by a process that stops. A
    // worker's is borrowed from the master's socket and leaves the loop only;
    // the single process owns its own, closed with the callback.
    if (http_listen_fd_ >= 0) {
        loop.remove_io(http_listen_fd_);
        http_listen_fd_ = -1;
    }
    TcpConnection::observe_live(nullptr, nullptr);
    accept_balance_.leave();
    close_listener();

    std::size_t closed = 0, open = 0;
    for (auto& w : http_conns_) {
        auto conn = w.lock();   // held across the call: closing drops the loop's reference
        if (!conn || conn->closed())
            continue;
        if (conn->stop_keep_alive())
            ++closed;
        else
            ++open;
    }
    std::erase_if(http_conns_, [](const auto& w) {
        auto c = w.lock();
        return !c || c->closed();
    });

    if (logger_ && (closed || open))
        logger_->notice("{} stopping: {} idle connection(s) closed, {} to close after their answer",
                        name_, closed, open);
}

std::size_t Application::http_busy() const
{
    std::size_t n = 0;
    for (const auto& w : http_conns_)
        if (auto c = w.lock(); c && c->busy())
            ++n;
    return n;
}

// ─── WebSocket handler ────────────────────────────────────────────────────────

void Application::set_ws_handler(WsHandler h)
{
    ws_handler_ = std::move(h);
}

void Application::set_ws_upgrade_filter(WsUpgradeFilter f)
{
    ws_upgrade_filter_ = std::move(f);
}

// ─── HTTP server ─────────────────────────────────────────────────────────────

void Application::start_http_server(EventLoop& loop, uint16_t port)
{
    worker_loop_ = &loop;

    std::shared_ptr<TcpListener> listener;
    if (listen_fd_ >= 0) {
        // Worker: borrow fd inherited from master (no bind, no close on exit)
        listener = std::make_shared<TcpListener>(TcpListener::borrow_fd(listen_fd_));
    } else {
        // Single-process mode: create own listener
        listener = std::make_shared<TcpListener>(port, settings_.server_backlog,
                                                 settings_.server_listen);
    }
    http_port_ = listener->local_port();

    logger_->notice("HTTP server listening on {}:{}", settings_.server_listen.empty() ? "*" : settings_.server_listen, http_port_);

    // Accept loop — under APOSTOL_EPOLL_ET the listener fires one event per
    // readable transition, so we must drain the accept queue each time.
    // accept_drain loops until EAGAIN; rearm_io re-enables further events.
    // Under LT (flag OFF) the loop is equivalent — single accept per event
    // still works because LT re-fires until the queue empties, but the
    // drain shape is harmless and keeps one code path.
    //
    // Several workers share one listening socket: every one is woken by the
    // same arrivals, and the one that runs first drains the whole burst —
    // every client reconnecting at once lands on one worker. Under ET a
    // worker that holds more connections than another leaves the queue to it
    // (accept_balance.hpp): its listener stays unarmed for a while. Under LT,
    // with one process or without the shared table, it drains as before.
#ifdef APOSTOL_EPOLL_ET
    if (listen_fd_ >= 0 && settings_.effective_workers() > 1) {
        if (accept_balance_.join(::getpid())) {
            // Every open and close is seen by the others at once: a count
            // read late lets two workers each leave a connection to the
            // other. The timers say only that this worker is alive — the
            // first once its loop runs. Until then the others count it only
            // inside the start grace of the slot the master set aside
            // (fork_child), and a slot taken here not at all.
            TcpConnection::observe_live(
                [](void* ctx, int live, long long lived_ms) noexcept {
                    auto* balance = static_cast<AcceptBalance*>(ctx);
                    balance->closed(lived_ms);
                    balance->publish(live);
                },
                &accept_balance_);
            const auto alive = [this] {
                if (http_listen_fd_ >= 0)
                    accept_balance_.publish(TcpConnection::live());
            };
            loop.add_timer(std::chrono::milliseconds(1), alive, false);
            loop.add_timer(std::chrono::seconds(1), alive);
        } else if (accept_balance_.created()) {
            logger_->warn("worker: no free slot in the accept balance — this worker takes "
                          "whole bursts of connections");
        }
    }
#endif
    int listen_fd = listener->fd();
    http_listen_fd_ = listen_fd;
    loop.add_io(listen_fd, EPOLLIN,
        [this, &loop, listener, listen_fd](uint32_t)
        {
            // Under APOSTOL_EPOLL_ET the listener is disarmed by ONESHOT
            // after this event. Always rearm, even on exceptions from the
            // accept handlers — otherwise a single bad alloc or handler
            // throw would permanently stop accepting new connections.
            bool rearm = true;
            try {
                const TcpListener::AcceptHandler on_conn =
                    [this, &loop](TcpConnection raw_conn)
                    {
                        auto http_conn = std::make_shared<HttpConnection>(std::move(raw_conn), &loop, &logger());
                        int  conn_fd   = http_conn->fd();

                        if (http_conns_.size() >= http_conns_sweep_at_) {
                            std::erase_if(http_conns_, [](const auto& w) { return w.expired(); });
                            http_conns_sweep_at_ = std::max<std::size_t>(64, 2 * http_conns_.size());
                        }
                        http_conns_.push_back(http_conn);

                        loop.add_io(conn_fd, EPOLLIN | EPOLLRDHUP,
                            [this, &loop, http_conn, conn_fd](uint32_t events)
                            {
                                // Always re-arm or detach this fd before returning,
                                // even if a handler throws. Leaking it armed-but-
                                // disabled under ET = dark connection forever.
                                try {
                                    bool upgraded = false;

                                    bool keep = http_conn->on_event(events,
                                        [this, &loop, &http_conn, conn_fd, &upgraded]
                                        (const HttpRequest& req, HttpResponse& resp)
                                        {
                                            req.connection_ctx = http_conn;

                                            if (ws_handler_ && is_ws_upgrade(req))
                                            {
                                                // A session that would start as the process stops:
                                                // refused, so that its client connects to another.
                                                if (http_stopping_)
                                                {
                                                    resp.set_status(503, "Service Unavailable")
                                                        .set_header("Retry-After", "1")
                                                        .set_body("Server is stopping");
                                                    return;
                                                }

                                                // Refusal BEFORE the handshake: resp goes out below
                                                // as ordinary HTTP. A filter that refused and left
                                                // the status at 2xx forgot to set it — an upgrade
                                                // request answered 200 without Upgrade is a client
                                                // stuck waiting, so make it a plain refusal.
                                                if (ws_upgrade_filter_ && !ws_upgrade_filter_(req, resp))
                                                {
                                                    if (resp.status_code() < 300)
                                                        resp.set_status(403, "Forbidden")
                                                            .set_body("WebSocket upgrade refused");
                                                    return;
                                                }

                                                auto ws_opt = ws_upgrade(*http_conn, req);
                                                if (ws_opt)
                                                {
                                                    upgraded = true;
                                                    ws_handler_(loop, std::move(*ws_opt), req);
                                                }
                                                else
                                                {
                                                    resp.set_status(400, "Bad Request")
                                                        .set_body("WebSocket upgrade failed");
                                                }
                                                return;
                                            }

                                            if (!module_manager_.execute(req, resp))
                                            {
                                                // The process is stopping: not "no such resource" —
                                                // the client may retry elsewhere.
                                                if (module_manager_.stopped())
                                                    resp.set_status(503, "Service Unavailable")
                                                        .set_header("Retry-After", "1")
                                                        .set_close(true)
                                                        .set_body("Server is stopping");
                                                else
                                                    resp.set_status(404, "Not Found")
                                                        .set_body("404 Not Found");
                                            }
                                        });

                                    if (upgraded)
                                        return;   // ws_handler re-registered its own I/O
                                    if (!keep)
                                        loop.remove_io(conn_fd);
                                    else
                                        loop.rearm_io(conn_fd);
                                } catch (const std::exception& e) {
                                    if (logger_)
                                        logger_->error("HTTP handler threw: {} — dropping connection fd={}",
                                                       e.what(), conn_fd);
                                    loop.remove_io(conn_fd);
                                } catch (...) {
                                    if (logger_)
                                        logger_->error("HTTP handler threw unknown exception — dropping connection fd={}",
                                                       conn_fd);
                                    loop.remove_io(conn_fd);
                                }
                            });
                    };

#ifdef APOSTOL_EPOLL_ET
                if (accept_balance_.joined()) {
                    // One at a time while no live worker holds fewer (each
                    // accept is published by observe_live). Past that, the
                    // listener stays unarmed and is looked at again shortly;
                    // a queue the others leave for kDeferMs gives one
                    // connection here, and the wait starts again.
                    using clock = std::chrono::steady_clock;
                    const auto now = clock::now();
                    for (;;) {
                        if (accept_balance_.may_accept(TcpConnection::live())) {
                            accept_defer_since_ = {};   // the wait, if any, is over
                        } else {
                            if (accept_defer_since_ == clock::time_point{}
                                || now - accept_defer_last_ > AcceptBalance::kEpisodeGapMs)
                                accept_defer_since_ = now;
                            accept_defer_last_ = now;
                            if (now - accept_defer_since_ < AcceptBalance::kDeferMs) {
                                bool timer = false;
                                try {
                                    loop.add_timer(AcceptBalance::kRecheckMs, [this, &loop, listen_fd] {
                                        if (http_listen_fd_ == listen_fd)
                                            loop.rearm_io(listen_fd);
                                    }, false);
                                    timer = true;
                                } catch (const std::exception&) {
                                    // No timer (descriptors exhausted): take
                                    // the connection rather than spin here.
                                }
                                if (timer) {
                                    // Only once the timer is set: without it
                                    // the listener would never be armed again.
                                    rearm = false;
                                    break;
                                }
                            }
                            accept_defer_since_ = now;
                        }
                        if (listener->accept_drain(on_conn, 1) == 0)
                            break;
                    }
                } else
#endif
                listener->accept_drain(on_conn);
            } catch (const std::exception& e) {
                if (logger_)
                    logger_->error("Accept loop threw: {} — listener will rearm", e.what());
            } catch (...) {
                if (logger_)
                    logger_->error("Accept loop threw unknown exception — listener will rearm");
            }
            if (rearm)
                loop.rearm_io(listen_fd);
        });

    // Module heartbeat — every 1 second
    loop.add_timer(std::chrono::seconds(1),
        [this]
        {
            module_manager_.heartbeat(std::chrono::system_clock::now());
        });

#ifdef WITH_POSTGRESQL
    // PgPool heartbeat — every 60 seconds (connection health check + reconnect)
    if (db_pool_) {
        loop.add_timer(std::chrono::seconds(60),
            [this]
            {
                db_pool_->heartbeat();
                for (auto& [_, pool] : named_pools_)
                    pool->heartbeat();
            });
    }
#endif
}

// ─── Metrics of the node ─────────────────────────────────────────────────────

namespace
{

// The `role` label: a custom process is named by itself.
std::string metrics_role(const IpcPeer& p)
{
    switch (p.role) {
        case ProcessRole::worker: return "worker";
        case ProcessRole::helper: return "helper";
        case ProcessRole::single: return "single";
        case ProcessRole::custom: return p.name;
        default:                  return "other";
    }
}

} // namespace

void Application::enable_metrics(std::string prefix)
{
    metrics_enabled_ = true;
    metrics_prefix_  = std::move(prefix);
    ipc_.enable();
}

std::size_t Application::add_metrics(MetricsSource source)
{
    const auto id = metrics_next_id_++;
    metrics_sources_.emplace(id, std::move(source));
    return id;
}

void Application::remove_metrics(std::size_t id)
{
    metrics_sources_.erase(id);
}

void Application::attach_ipc(EventLoop& loop, ProcessRole role, std::string_view name)
{
    ipc_.attach(loop, *logger_, role, name);
    if (!metrics_enabled_)
        return;
    ipc_.on("metrics", [this](const IpcPeer&, std::string_view, IpcReply reply) {
        reply.send(process_metrics());
    });
}

void Application::retire_ipc()
{
    ipc_.retire();
}

void Application::detach_ipc()
{
    ipc_.detach();
#ifdef WITH_POSTGRESQL
    // Only the metrics' view of the lock, read by the "metrics" handler, which
    // is gone; the lock itself is released after the pools, by its owner.
    leader_lock_ = nullptr;
#endif
}

#ifdef WITH_POSTGRESQL
void PgPool::pool_rows(MetricsText& m, const std::string& name) const
{
    const MetricLabels pl{{"pool", name}};
    m.gauge("worker_db_pool_connections", "Connections of the process's database pool.",
            static_cast<double>(connection_count()), pl);
    m.gauge("worker_db_pool_queued", "Queries waiting for a free connection of the pool.",
            static_cast<double>(queue_size()), pl);
    m.gauge("worker_db_pool_outstanding", "Queries queued or sent whose result is awaited.",
            static_cast<double>(outstanding()), pl);

    m.counter("worker_db_pool_queue_refused_total", "Queries refused because the queue was full.",
              static_cast<double>(refused_total_), pl);
    m.counter("worker_db_pool_queue_expired_total", "Queries that expired in the queue.",
              static_cast<double>(expired_total_), pl);
    m.counter("worker_db_pool_queue_wait_seconds_sum", "Total time queued until dispatch or expiry.",
              wait_seconds_, pl);
    m.counter("worker_db_pool_queue_wait_seconds_count", "Queue waits ending in dispatch or expiry.",
              static_cast<double>(wait_count_), pl);

    const auto channels = listens();
    if (channels.empty())
        return;   // no LISTEN connection is wanted
    m.gauge("db_listener_up", "1 — the pool's LISTEN connection is up.",
            listener_up() ? 1 : 0, pl);

    // A channel made for one subscriber carries a name that changes with
    // every new subscription: the row is named by its label (set by the
    // subscriber, PgPool::set_listen_label) and listen="personal", so it
    // outlives a resubscription. Two of one label in a process: live only
    // if both are.
    std::map<std::pair<std::string, std::string>, bool> rows;   // (name, listen) → live
    for (const auto& ch : channels) {
        auto       label    = listen_label(ch);
        const bool personal = !label.empty();
        auto [row, fresh] = rows.try_emplace({personal ? std::move(label) : ch, personal ? "personal" : "shared"}, true);
        row->second = row->second && listening(ch);
    }
    for (const auto& [key, live] : rows)
        m.gauge("db_listen", "1 — the server confirmed LISTEN on the channel.", live ? 1 : 0,
                {{"pool", name}, {"channel", key.first}, {"listen", key.second}});
}
#endif

std::string Application::process_metrics() const
{
    if (!metrics_enabled_)
        return {};

    const IpcPeer me = ipc_.self();
    MetricsText m(metrics_prefix_, {{"role", metrics_role(me)}, {"worker", std::to_string(me.number)}});

#ifdef WITH_POSTGRESQL
    if (db_pool_)
        db_pool_->pool_rows(m, "default");
    for (const auto& [name, pool] : named_pools_)
        pool->pool_rows(m, name);

    if (leader_lock_)
        m.gauge("leader", "1 — the process holds the leader lock of its role.",
                leader_lock_->held() ? 1 : 0);
#endif

    // Rows of the library's layers (see add_process_metrics()).
    for (const auto& source : process_metrics_sources()) {
        try {
            source(m);
        } catch (const std::exception& e) {
            logger_->error("process metrics source threw: {}", e.what());
        }
    }

    const auto& st = ipc_.stats();
    for (const auto& [key, n] : st.received)
        m.counter("ipc_messages_total", "Messages handled by this process, by type and result.",
                  static_cast<double>(n), {{"type", key.first}, {"result", key.second}});
    for (const auto& [key, n] : st.requests)
        m.counter("ipc_requests_total", "Requests sent from this process, by type and how they ended.",
                  static_cast<double>(n), {{"type", key.first}, {"result", key.second}});
    for (const auto& [key, n] : st.gather_missing)
        m.counter("ipc_gather_missing_total", "Targets of a gather from this process that did not answer.",
                  static_cast<double>(n), {{"type", key.first}, {"reason", key.second}});
    m.counter("ipc_dropped_total", "Datagrams that could not be read or put together.",
              static_cast<double>(st.dropped));
    m.counter("ipc_blocked_total", "Writes that found a channel full and waited for room.",
              static_cast<double>(st.blocked));
    m.counter("ipc_held_total", "Messages kept until the channel to their process opened.",
              static_cast<double>(st.held));

    for (const auto& [id, source] : metrics_sources_) {
        try {
            source(m);
        } catch (const std::exception& e) {
            logger_->error("metrics source {} threw: {}", id, e.what());
        }
    }
    return m.str();
}

void Application::collect_metrics(std::function<void(std::string)> done, std::chrono::milliseconds timeout)
{
    if (!metrics_enabled_) {
        done({});
        return;
    }
    ipc_.gather(ipc_all, "metrics", {}, [this, done = std::move(done)](IpcGathered g) {
        MetricsText up(metrics_prefix_);
        const char* help = "1 — the process answered the collection; 0 — live in the directory, no answer.";
        std::vector<std::string_view> texts;
        texts.reserve(g.replies.size() + 1);
        for (const auto& [peer, body] : g.replies)
            up.gauge("process_up", help, 1,
                     {{"role", metrics_role(peer)}, {"worker", std::to_string(peer.number)}});
        // Silent is 0 only for a process the directory still holds live, the
        // same one (slot and generation): one that left or began to stop
        // meanwhile is no process that hangs. Nor is anyone, when this
        // process's own stop ended the wait — the caller reads ipc().stopping().
        if (!g.missing.empty() && !ipc_.stopping()) {
            const auto live = ipc_.peers(ipc_all);
            for (const auto& [peer, error] : g.missing) {
                const bool held = std::any_of(live.begin(), live.end(), [&p = peer](const IpcPeer& l) {
                    return l.slot == p.slot && l.generation == p.generation;
                });
                if (held)
                    up.gauge("process_up", help, 0,
                             {{"role", metrics_role(peer)}, {"worker", std::to_string(peer.number)}});
            }
        }
        const std::string up_text = up.str();
        texts.push_back(up_text);
        for (const auto& [peer, body] : g.replies)
            texts.push_back(body);
        done(merge_metrics(texts));
    }, timeout);
}

} // namespace apostol
