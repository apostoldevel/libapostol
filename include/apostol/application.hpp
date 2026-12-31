#pragma once

#include <map>

#include "apostol/accept_balance.hpp"
#include "apostol/config.hpp"
#include "apostol/event_loop.hpp"
#include "apostol/ipc.hpp"
#include "apostol/logger.hpp"
#include "apostol/metrics.hpp"
#include "apostol/module.hpp"
#include "apostol/oauth_providers.hpp"
#include "apostol/site_config.hpp"
#ifdef WITH_POSTGRESQL
#include "apostol/custom_process.hpp"
#include "apostol/pg.hpp"
#include "apostol/pg_leader.hpp"
#include "apostol/process_module.hpp"
#endif
#include "apostol/process.hpp"
#include "apostol/settings.hpp"
#include "apostol/websocket.hpp"

#include <filesystem>
#include <functional>
#include <chrono>
#include <memory>
#include <nlohmann/json_fwd.hpp>
#include <string>
#include <string_view>
#include <vector>

// Application::terminating() is there: for a module that is also built against
// an earlier libapostol.
#define APOSTOL_APP_TERMINATING 1

namespace apostol
{

class TcpListener;  // forward declaration for master_listener_

// ─── Application ─────────────────────────────────────────────────────────────
//
// Base class for Apostol applications. Manages the master/worker process model.
//
// Lifecycle (master process):
//   1. parse_args()            — read CLI flags
//   2. init_logging()          — set up logger
//   3. load_config()           — read JSON config
//   4. check_running() / daemonize() / write_pid()
//   5. on_start()              — virtual hook, override in subclass
//   6. spawn_workers()         — fork N workers
//   7. master_run()            — enter signal-driven event loop
//   8. remove_pid()            — cleanup on exit
//
// Worker process (after fork):
//   1. Reset signal mask
//   2. on_worker_start(loop)   — virtual hook, add HTTP server etc.
//   3. loop.run()
//
// Signals handled by master:
//   SIGTERM / SIGINT  → fast shutdown (SIGTERM to all children; SIGKILL to the
//                       ones left after "process.stop_timeout" seconds)
//   SIGQUIT           → graceful shutdown (SIGQUIT to children, wait for exit)
//   SIGHUP            → reload config + rolling restart of workers
//   SIGWINCH          → gracefully stop workers (keep master running)
//   SIGCHLD           → reap exited children, respawn if not shutting down
//
class Application
{
public:
    explicit Application(std::string_view name = "apostol");
    virtual ~Application();

    Application(const Application&) = delete;
    Application& operator=(const Application&) = delete;

    // Main entry point — call from main().
    int run(int argc, char* argv[]);

    std::string_view app_name() const noexcept { return name_; }

    /// True once this process has been told to end for good — SIGTERM or SIGINT,
    /// which the master sends to every child when it stops itself. False while
    /// it runs and in a stop by SIGQUIT: the master replaces a worker with it on
    /// SIGHUP, and a successor is serving already. For Module::on_stop(): what
    /// says "this node is gone" is said only when this is true.
    ///
    /// A SIGQUIT to the master ends every child by SIGQUIT too, and a child
    /// cannot tell it from a replacement: false there as well.
    bool terminating() const noexcept { return terminating_; }

    /// This copy of the application: "node" from the configuration, else
    /// $NODE_NAME, else the host name. See apostol/node.hpp.
    std::string node_id() const;
    /// node_id() + ":<pid>" — this process.
    std::string node_process_id() const;
    ProcessRole role() const noexcept { return role_; }

    Logger&        logger()         noexcept { return *logger_; }
    const Config&  config()   const noexcept { return *config_; }
    ModuleManager& module_manager() noexcept { return module_manager_; }

    /// Messages between the processes of this node. Without enable_ipc() —
    /// and in a process with no master — it works alone: a request to this
    /// process is answered, every other target is unreachable.
    Ipc& ipc() noexcept { return ipc_; }

    // ── Metrics of the node (see metrics.hpp) ─────────────────────────────────

    /// Rows a module adds to this process's answer — its own counters, say.
    /// Called on this process's loop, at every collection. Returns an id for
    /// remove_metrics(); a module removes its source in on_stop().
    using MetricsSource = std::function<void(MetricsText&)>;
    std::size_t add_metrics(MetricsSource source);
    void        remove_metrics(std::size_t id);

    /// enable_metrics() was called.
    bool metrics_enabled() const noexcept { return metrics_enabled_; }
    const std::string& metrics_prefix() const noexcept { return metrics_prefix_; }

    /// The rows of every live process of the node, merged, and
    /// "<prefix>_process_up" for each: 1 — answered; 0 — no answer within
    /// @p timeout and still live in the directory when the collection ends
    /// (its rows are left out). No row at all for a process that left or began
    /// to stop meanwhile (a reload, a shutdown), nor for any process that did
    /// not answer when this process's own stop cut the collection short — then
    /// ipc().stopping() is true in @p done. @p done is called once, on this
    /// loop. Without enable_metrics() — an empty text.
    void collect_metrics(std::function<void(std::string)> done, std::chrono::milliseconds timeout);

    /// The rows of this process alone (what it answers a collection with).
    std::string process_metrics() const;

    /// Set up a non-blocking HTTP server on @p port (0 = OS picks).
    /// Registers accept + read handlers in @p loop, and a 1-second heartbeat
    /// timer for module_manager().heartbeat(). Must be called from
    /// on_worker_start() or directly from test code.
    void start_http_server(EventLoop& loop, uint16_t port = 0);

    /// Returns the port the HTTP server is listening on (valid after
    /// start_http_server() has been called; 0 if not started).
    uint16_t http_port() const noexcept { return http_port_; }

    // ── Application identity (call before run()) ──────────────────────────────
    void set_info(std::string_view name,
                  std::string_view version     = {},
                  std::string_view description = {});

    /// Access validated settings (available after load_config())
    const AppSettings& settings() const noexcept { return settings_; }

#ifdef WITH_POSTGRESQL
    // ── PostgreSQL pool ───────────────────────────────────────────────────────

    /// Create and start a PgPool with @p conninfo, @p min_conns .. @p max_conns.
    /// Returns a reference to the pool (owned by this Application).
    /// Must be called from on_worker_start() before start_http_server().
    /// @p lazy — the pool opens no connection until its first query
    /// (PgPool::set_lazy()).
    PgPool& setup_db(EventLoop& loop, std::string conninfo,
                     std::size_t min_conns = 1, std::size_t max_conns = 1,
                     bool lazy = false);

    /// Access the PgPool created by setup_db(). Throws if setup_db() was not
    /// called first.
    PgPool& db_pool();

    /// Access a named PgPool by role ("worker", "helper", "kernel").
    /// On first call for a given role, lazily creates a pool using the
    /// corresponding conninfo from settings (pg_conninfo_worker/helper/kernel).
    /// Analogous to v1 GetQuery(conn, "helper") / PQClientStart("helper").
    PgPool& db_pool(std::string_view role);

    /// True if setup_db() was called and the pool is alive.
    bool has_db_pool() const noexcept { return db_pool_ != nullptr; }

    /// Explicitly destroy the PgPool while @p loop is still alive.
    /// Call this at the end of on_worker_start() (or test helper) BEFORE
    /// the EventLoop is destroyed; PgPool::~PgPool() calls loop_.remove_io()
    /// which requires the loop to be alive.
    void stop_db() noexcept {
        db_pool_.reset();
        named_pools_.clear();
    }

    /// Pump @p loop briefly so that outstanding queries actually finish.
    /// on_stop() is called after run() has returned, so without this a query it
    /// issues — closing a service session, say — is queued and then discarded.
    void drain_db(EventLoop& loop);

    /// Mute every pool's listeners (PgPool::mute_listeners).
    void quiesce_db() noexcept;

    /// Detach every pool (PgPool::detach): nothing asked for so far is delivered.
    void detach_db() noexcept;
#else
    void stop_db() noexcept {} // no-op when built without PostgreSQL
    void drain_db(EventLoop&) {}
    void quiesce_db() noexcept {}
    void detach_db() noexcept {}
#endif // WITH_POSTGRESQL

    /// How long a shutdown waits for what on_stop() queued — and, at the least,
    /// for the work in flight when the loop stopped (stop_budget()).
    static constexpr auto k_shutdown_drain = std::chrono::milliseconds(1500);

    /// What "process.stop_timeout" keeps back for the end of a stop: the drain
    /// after on_stop(), on_stop() itself, stop_db(), the exit. At the default
    /// 5 s the work in flight gets k_shutdown_drain, as before the key existed.
    static constexpr auto k_shutdown_reserve = std::chrono::milliseconds(3500);

    /// How long a child finishes the work in flight before its modules are
    /// stopped: "process.stop_timeout" less k_shutdown_reserve, never under
    /// k_shutdown_drain. Under 5 s that floor outlasts the master's SIGKILL.
    std::chrono::milliseconds stop_budget() const noexcept;

    /// The shutdown order of every process kind, after the loop has stopped, the
    /// IPC channels have been retired (Ipc: own requests ended, new ones
    /// answered "stopping", the channels still open), the heartbeats have been
    /// latched off and the modules told (on_stopping):
    ///   0. quiesce — notifications are no longer dispatched (they are new work);
    ///   1. finish — the loop runs until nothing is in flight — no query of a
    ///      pool outstanding, no answer owed on an HTTP connection, none owed
    ///      to another process of the node whose request is still waiting
    ///      (Ipc), @p busy false — or until stop_budget() runs out; the modules
    ///      are intact and execute() still serves the connections already open; every
    ///      k_shutdown_drain (a quarter of the budget or of the master's
    ///      SIGKILL time, "process.stop_timeout", if less) a query with
    ///      nowhere to run and no reconnect due before the next time is failed
    ///      (PgPool::fail_stranded) — the first such round only reconnects
    ///      past the backoff (or waits, once, for the reconnect due), a later
    ///      one fails what that did not save;
    ///   2. @p quiesce — execute() refuses from here on;
    ///   3. detach — whatever is still outstanding will not be delivered;
    ///   4. @p on_stop — modules release what their callbacks used;
    ///   5. drain — what on_stop() queued, and only that.
    /// The IPC channels close after it (Ipc detach), before the pools: an
    /// answer on_stop() gave still leaves. A process stopped without this —
    /// a failed start, a custom process without PostgreSQL — closes them at
    /// once, and what it owed is lost.
    /// Earlier it was on_stop() first and one drain after it, and the drain
    /// handed results of earlier queries to modules already torn down: a
    /// job result arriving after SIGTERM reached a module's released BotSession
    /// through a null pointer (SIGSEGV, fault 0xb0).
    void stop_work(EventLoop& loop,
                   const std::function<bool()>& busy,
                   const std::function<std::string()>& busy_names,
                   const std::function<void()>& quiesce,
                   const std::function<void()>& on_stop);

    /// SIGTERM/SIGQUIT handler of a child: stops @p loop the first time, ignores
    /// (and logs) every later one — the stop then runs the loop again.
    EventLoop::SignalCallback stop_signal(EventLoop& loop);

    /// stop_work() for the modules of module_manager_ (worker, single, helper):
    /// on_stopping() first, then the stages above.
    void stop_modules(EventLoop& loop);

    /// Stage 1 of stop_work(), on its own: run @p loop until nothing is in
    /// flight or stop_budget() runs out. False when the time ran out.
    bool finish_work(EventLoop& loop,
                     const std::function<bool()>& busy,
                     const std::function<std::string()>& busy_names);

    /// Stop taking HTTP work, for a process that stops: the listening socket
    /// leaves the loop (and a worker closes its copy of the master's — the
    /// socket stays open for the processes that keep it), idle keep-alive
    /// connections are closed, and each open one closes after its next answer.
    /// A WebSocket upgrade is refused from here on (503).
    void stop_http_server(EventLoop& loop);

    /// HTTP connections with an answer owed or still going out.
    std::size_t http_busy() const;

    /// Close this process's copy of the master's listening socket (in the
    /// master: the socket itself). Nothing listens on it here afterwards.
    void close_listener() noexcept;

    // ── WebSocket handler ─────────────────────────────────────────────────────

    /// Callback type invoked when a WebSocket upgrade is accepted.
    /// The handler owns the WsConnection and must register it with @p loop.
    using WsHandler =
        std::function<void(EventLoop&, WsConnection, const HttpRequest&)>;

    /// Register a handler called for each incoming WebSocket upgrade request.
    /// If no handler is registered, upgrade requests receive 404.
    void set_ws_handler(WsHandler h);

    /// Consulted before the handshake for every upgrade request, once a
    /// ws_handler is registered. Return true to proceed to ws_upgrade(); return
    /// false to refuse — fill @p resp (status, body) and it goes out as an
    /// ordinary HTTP response: no 101, the connection follows the usual
    /// keep-alive rules. A refusal left at a 2xx status is sent as 403.
    /// Without this a module could refuse only AFTER the 101, with a close
    /// frame: ws_upgrade() writes the handshake before ws_handler runs.
    /// One filter per Application — it sees every upgrade path.
    using WsUpgradeFilter =
        std::function<bool(const HttpRequest&, HttpResponse&)>;

    void set_ws_upgrade_filter(WsUpgradeFilter f);

    /// Read "module.<name>.enable" from config (default: true).
    /// Mirrors v1 CApostolModule::Enabled() / [module/<Name>] enable=true pattern.
    /// Public so create_workers() / create_helpers() / create_processes() in
    /// Workers.hpp / Helpers.hpp / Processes.hpp can check module enabled state.
    bool module_enabled(std::string_view name, bool default_val = true) const;

    /// Return pointer to "module.<name>" JSON section, or nullptr if absent.
    /// Never throws. Convenience for create_workers()/create_helpers().
    const nlohmann::json* module_config(std::string_view name) const noexcept;

    /// Resolve @p path against settings().prefix. Absolute paths returned as-is.
    /// Empty @p path uses @p default_name. Convenience for file path config.
    std::filesystem::path resolve_path(std::string_view path,
                                       std::string_view default_name = "files") const;

    /// EventLoop of the current worker/single process (valid after on_worker_start).
    /// Provides EventLoop access to modules without changing create_workers() signature.
    EventLoop& worker_loop() { return *worker_loop_; }

    /// Set the worker event loop (for tests / custom setup).
    void set_worker_loop(EventLoop& loop) { worker_loop_ = &loop; }

    /// Access the centralized OAuth2 provider cache (loaded at startup).
    const OAuthProviders& providers() const noexcept { return providers_; }

    /// Load OAuth2 providers from a directory (for tests / custom setup).
    void load_providers(const std::filesystem::path& dir) { providers_.load(dir); }

    /// Access site configurations (loaded from conf/sites/*.json).
    const SiteConfigs& sites() const noexcept { return sites_; }

    /// A logger of the caller's own, kept by name: lines go to stderr and to
    /// `file`, taken as given — a configured value is resolved with
    /// resolve_path() first. Its directory is made; it is rotated as the
    /// error log is. The first call by a name creates it; later calls by that
    /// name return it, whatever `file` they pass. Its level follows log.level,
    /// on a reload too; SIGUSR1 reopens it in every role, and the file follows
    /// its path on every write besides. Empty `file`: stderr only.
    Logger& file_logger(std::string_view name, const std::filesystem::path& file);

    /// Deprecated: the logger of the name "stream" at log.stream (default:
    /// the compiled stream log). Kept for its callers; a module names its own
    /// log with file_logger().
    Logger& stream_logger();

protected:
    // ── Virtual hooks ─────────────────────────────────────────────────────────

    // Check the candidate for startup, -t and reload, after CLI overrides.
    // Append errors or throw ConfigError. Do not apply changes or retain
    // references: the candidate can still be refused.
    virtual void validate_config(const Config&, const AppSettings&,
                                 std::vector<ValidationError>&) const {}

    // Called in master/single once, before workers are spawned (or loop starts).
    // The signals of the process are blocked here: one that arrives is handled
    // when the loop runs, so a long wait in this hook delays a stop. A program
    // started from here inherits the mask.
    virtual void on_start() {}

    // Called in master after config is reloaded (SIGHUP) — only when the new
    // configuration was accepted; a refused reload keeps the old one silently.
    virtual void on_reload() {}

    // Called in each worker (and single) process. Register HTTP handlers here.
    virtual void on_worker_start(EventLoop& /*loop*/) {}

    // Called in the helper process.
    virtual void on_helper_start(EventLoop& /*loop*/) {}

    // Override to register custom background processes via add_custom_process().
    virtual void create_custom_processes() {}

    // Give the processes of this node channels to each other (see ipc.hpp).
    // Call from the constructor or from on_start(): the master makes the
    // channels before it forks, and does nothing without this call.
    void enable_ipc() noexcept { ipc_.enable(); }

    // Every process answers a collection of metrics (type "metrics" over
    // ipc()) with its own rows; names start with @p prefix. Implies
    // enable_ipc(). Same place to call it as enable_ipc().
    void enable_metrics(std::string prefix = "apostol");

private:
    // ── Startup ───────────────────────────────────────────────────────────────
    void parse_args(int argc, char* argv[]);
    void init_logging();

    /// Everything a configuration is made of, read and checked into locals: the
    /// file, the settings populated from it, and the oauth2/ and sites/
    /// directories under its prefix. Nothing of the running process is touched
    /// until apply_config(), so a refusal at any step leaves it as it was.
    struct StagedConfig
    {
        std::unique_ptr<Config> config;
        AppSettings             settings;
        OAuthProviders          providers;
        SiteConfigs             sites;
    };

    /// Read, populate, validate and load the directories. Throws ConfigError
    /// for anything the process must not run on. A missing file is an error on
    /// a @p reload and when the file was named with -c; otherwise — the
    /// default path of an application run without one — defaults apply.
    StagedConfig read_config(bool reload) const;
    void apply_config(StagedConfig&& staged);
    void load_config(bool reload = false);
    void write_pid_file() const;
    void remove_pid_file() const;
    void daemon_ready() noexcept;   // -d: tell the launcher the start went on
    bool check_running() const;
    void daemonize();
    void send_signal_to_running(std::string_view sig_name) const;

    void print_version() const;
    void print_version_info() const;
    void create_directories();

// NOTE: start_process / run-loops / spawn_* are in the protected section below

    void fast_shutdown();
    void graceful_shutdown();
    /// Reload the configuration and restart the processes on it. False when the
    /// file was refused — the old configuration stays and nothing is restarted.
    bool rolling_restart();

    // ── OS-level helpers ──────────────────────────────────────────────────────
    void init_setproctitle(int argc, char* argv[]);
    void set_process_title(std::string_view title);
    static void set_limit_nofile(std::uint32_t limit);
    static void set_user(std::string_view user, std::string_view group);

    // ── Config shortcuts (read after load_config()) ───────────────────────────
    bool          cfg_master()       const { return settings_.master; }
    bool          cfg_helper()       const { return settings_.helper; }
    std::uint32_t cfg_limit_nofile() const { return settings_.limit_nofile; }
    std::string   cfg_user()         const { return settings_.user; }
    std::string   cfg_group()        const { return settings_.group; }
    std::string   cfg_prefix()       const { return settings_.prefix; }

    // ── Custom process descriptor ─────────────────────────────────────────────
#ifdef WITH_POSTGRESQL
    struct CustomProcessEntry
    {
        std::string name;
        std::unique_ptr<CustomProcess> process;
    };
#else
    struct CustomProcessEntry
    {
        std::string name;
        std::function<void(EventLoop&)> fn;
    };
#endif

public:
    /// Register a custom background process to be forked by the master.
    /// Must be called from create_custom_processes() override.
    /// Requires WITH_POSTGRESQL — CustomProcess uses PgPool + BotSession.
#ifdef WITH_POSTGRESQL
    void add_custom_process(std::unique_ptr<CustomProcess> proc);

    /// Convenience overload: wraps a ProcessModule in a generic ModuleProcess.
    /// Use this for processes that only need PG + heartbeat (no custom infra).
    void add_custom_process(std::unique_ptr<ProcessModule> mod);
#else
    void add_custom_process(std::string name, std::function<void(EventLoop&)> fn);
#endif

private:
#ifndef WITH_POSTGRESQL
    // The child's side of a custom process given as a function: its loop,
    // stop signals, channels.
    void custom_fn_run(const std::function<void(EventLoop&)>& fn, std::string_view name);
#endif

protected:
    // ── Mutable state (accessible to test subclasses) ─────────────────────────
    ProcessRole role_{ProcessRole::single}; // default: single (no fork)
    AppSettings settings_;                  // populated by load_config(); writable for test subclasses

    // ── Process dispatch + run loops (protected virtual for testability) ───────
    void start_process();

    virtual void master_run();
    virtual void single_run();
    virtual void worker_run();
    virtual void helper_run();
#ifdef WITH_POSTGRESQL
    void custom_process_run(CustomProcess& proc);

    /// "One active copy per role". With @p enabled false — nullptr, and the
    /// caller starts at once. Otherwise a started PgLeaderLock on key
    /// "<app>/<role>": @p start runs when the lock is taken; losing it stops
    /// the loop (unless @p stopping) and sets the exit code, so the master
    /// respawns the process as a standby. Throws when there is no connection
    /// to hold the lock on.
    std::unique_ptr<PgLeaderLock> run_as_leader(EventLoop& loop, std::string_view role,
                                                bool enabled, const bool& stopping,
                                                std::function<void()> start);
#endif

    pid_t fork_child(ProcessRole role, std::string name,
                     std::function<void()> custom_fn = {});
    /// The master starts a child again — a respawn, a reload. A fork that
    /// fails is logged and tried again kForkRetry later, on the master's loop;
    /// it never leaves the master. False when the fork failed.
    bool respawn_child(ProcessRole role, std::string name);
    /// At the start, before the master's loop, a refused fork fails the start;
    /// from the loop (a reload) a child goes through respawn_child().
    virtual void spawn_workers();
    virtual void spawn_helper();
    void reap_children();
    /// A child to start at `due`: a respawn held back by the backoff, a fork
    /// tried again. Started by the master's tick, once a second — no timer is
    /// made for it when the descriptors may have run out.
    void spawn_later(ProcessRole role, std::string name,
                     std::chrono::steady_clock::time_point due, bool quiet);
    void spawn_due();

private:
    // ── State ─────────────────────────────────────────────────────────────────
    std::string name_;

    // Parsed options
    std::filesystem::path config_file_; // set from settings_.conf_file, then optionally overridden by -c
    bool config_explicit_{false};       // -c was given: a missing file is an error, not "defaults"
    bool daemon_{false};
    bool test_config_{false};
    bool show_version_{false};
    bool show_configure_{false};
    std::string send_signal_; // non-empty if -s flag was given
    std::string locale_;
    std::string conf_param_;  // global config directives (-g)
    std::string args_error_;  // parse_args(): an unknown option, a missing value
    int         daemon_ready_fd_{-1};  // -d: the launcher waits on it (daemonize)
    std::string cmdline_;     // original command line (for process title)
    int         cli_workers_{-1}; // -1 = not set via CLI; ≥0 = explicit -w value
    int         os_argc_{0};
    char**      os_argv_{nullptr};
    char*       os_argv_last_{nullptr};  // end of contiguous argv+environ memory
    char*       os_environ_{nullptr};    // heap copy of environ
    int         exit_code_{0};

    std::unique_ptr<Logger>  logger_;
    std::unique_ptr<Config>  config_;
    // What a configuration file is applied onto — the build's defaults and -p,
    // as they stood before the first file was read. Every reading starts from
    // it, so a reload gives what a start with the same file would: a key taken
    // out of the file falls back to its default instead of keeping the value it
    // had (populate() only assigns keys that are present).
    AppSettings              base_settings_;
    // Before module_manager_ on purpose: members die in reverse order, and
    // modules keep references to these two (load_allowed_origins, and the
    // providers_/sites_ references modules take in their constructors) — they
    // must outlive every module.
    OAuthProviders           providers_;
    SiteConfigs              sites_;
    ModuleManager            module_manager_;
    uint16_t                 http_port_{0};
    int                      http_listen_fd_{-1};   // the listener registered in the loop
    bool                     http_stopping_{false}; // stop_http_server() has run
    bool                     stop_signalled_{false}; // stop_signal() has stopped the loop
    bool                     terminating_{false};    // SIGTERM or SIGINT has come: terminating()
    // Connections of this process, for a stop: the loop's I/O callback owns
    // each one. Expired entries are swept as connections are accepted.
    std::vector<std::weak_ptr<HttpConnection>> http_conns_;
    std::size_t              http_conns_sweep_at_{64};

#ifdef WITH_POSTGRESQL
    // The logger before the pools on purpose: members die in reverse order,
    // and ~PgPool logs "Disconnected" into pg_logger_. Declared the other way
    // round, a pool that outlived stop_db() logged into a destroyed Logger and
    // hung on its dead mutex. stop_db() is still the rule — ~PgPool
    // also needs the EventLoop alive — this only removes the second trap.
    std::unique_ptr<Logger>   pg_logger_;
    std::unique_ptr<PgPool>   db_pool_;
    std::map<std::string, std::unique_ptr<PgPool>> named_pools_;
#endif
    WsHandler                ws_handler_;
    WsUpgradeFilter          ws_upgrade_filter_;
    EventLoop*               worker_loop_{nullptr};
    std::map<std::string, std::unique_ptr<Logger>, std::less<>> file_loggers_;

    std::unique_ptr<TcpListener> master_listener_;  // listening socket (master only)
    // Workers sharing master_listener_: who holds how many connections (made
    // by the master before fork; see accept_balance.hpp).
    AcceptBalance accept_balance_;
    // After module_manager_ on purpose: it dies first, and the handlers it
    // holds may point into modules.
    Ipc ipc_;
    // Every role's loop: ipc_.attach(), and the "metrics" handler when enabled.
    void attach_ipc(EventLoop& loop, ProcessRole role, std::string_view name);
    // ipc_.retire(), first in a stop: no handler runs after it — what they
    // read may go next; answers owed to others still leave.
    void retire_ipc();
    // ipc_.detach(), last in a stop, after the modules: the channels close.
    void detach_ipc();
    bool        metrics_enabled_{false};
    std::string metrics_prefix_;
    std::map<std::size_t, MetricsSource> metrics_sources_;
    std::size_t metrics_next_id_{1};
#ifdef WITH_POSTGRESQL
    // The lock of this process's role while it runs under "leader"; null otherwise.
    const PgLeaderLock* leader_lock_{nullptr};
#endif
    // A worker leaving new connections to the others: since when, and when it
    // last looked (a gap ends the wait). Zero — not waiting.
    std::chrono::steady_clock::time_point accept_defer_since_{};
    std::chrono::steady_clock::time_point accept_defer_last_{};
    int listen_fd_{-1};                              // fd inherited by workers via fork

    std::vector<ChildInfo>            children_;
    std::vector<CustomProcessEntry>   custom_processes_;
    bool shutting_down_{false};
    bool graceful_{false}; // true → wait for workers before exiting


    // Respawn state, per child name. It has to be per child, not per application:
    // once it gates log suppression (below), a global storm would hide a second
    // child's crashes behind the first child's summary — the very failure the
    // throttling exists to prevent on an unattended server. Keying by name also stops one child's
    // crash frequency from setting another's backoff.
    //
    //   rapid_count  — consecutive rapid respawns; drives the exponential backoff
    //                  (1→2→4…→30s), resets after 60s of staying up.
    //   storm        — latched once the backoff first reaches its 30s ceiling, held
    //                  through the oscillation (a delayed respawn's child dies long
    //                  after the last respawn, so the next respawn is not "rapid" and
    //                  its delay drops to 0; keying suppression on the delay alone
    //                  would let those quiet halves narrate themselves). Cleared on
    //                  recovery. While set, per-attempt lines give way to one summary
    //                  every kStormLogInterval.
    struct RespawnState
    {
        std::chrono::steady_clock::time_point last_time{};
        int  rapid_count{0};
        bool storm{false};
        std::chrono::steady_clock::time_point last_storm_log{};
        int  storm_attempts{0};
    };
    std::map<std::string, RespawnState> respawn_state_;
    static constexpr auto kStormLogInterval = std::chrono::minutes(5);
    // The pause before a failed fork is tried again (respawn_child).
    static constexpr auto kForkRetry = std::chrono::seconds(5);

    struct LaterSpawn
    {
        ProcessRole                           role;
        std::string                           name;
        std::chrono::steady_clock::time_point due;
        bool                                  quiet{false};   // a storm: no "respawning" line
    };
    std::vector<LaterSpawn> later_spawns_;

    // The master's own EventLoop while master_run() is running, else nullptr. With
    // it reap_children() holds a throttled respawn for the master's tick instead of
    // ::sleep()ing inside the SIGCHLD handler, which would stall the master for the
    // whole backoff.
    EventLoop*               master_loop_{nullptr};
};

} // namespace apostol
