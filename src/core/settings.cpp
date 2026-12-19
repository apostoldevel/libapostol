#include "apostol/settings.hpp"
#ifdef WITH_POSTGRESQL
#include "apostol/pg.hpp"
#endif

#include <fmt/format.h>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <memory>
#include <string_view>
#include <utility>
#include <vector>
#include <unistd.h>

namespace apostol
{

// ─── Constructor ─────────────────────────────────────────────────────────────

AppSettings::AppSettings()
{
    conf_file    = resolve(std::string(APP_PREFIX) + APP_CONF_FILE);
    pid_file     = resolve(APP_PID_FILE);
    lock_file    = resolve(APP_LOCK_FILE);
    error_log    = resolve(APP_ERROR_LOG_FILE);
    access_log   = resolve(APP_ACCESS_LOG_FILE);
    stream_log   = resolve(APP_STREAM_LOG_FILE);
    // postgres_log has no default (see populate()).
    doc_root     = resolve(APP_DOC_ROOT);
    cache_prefix = resolve(APP_CACHE_PREFIX);
}

// ─── Path resolution ─────────────────────────────────────────────────────────

std::filesystem::path AppSettings::resolve(std::string_view relative) const
{
    if (relative.empty())
        return {};
    if (relative[0] == '/')
        return std::filesystem::path(relative);

    std::string base = prefix;
    if (!base.empty() && base.back() != '/')
        base += '/';
    return std::filesystem::path(base + std::string(relative));
}

// ─── populate() ──────────────────────────────────────────────────────────────

void AppSettings::populate(const Config& cfg)
{
    // A number its field cannot hold is an error validate() reports, and the
    // field keeps what it had: the casts below used to wrap it — "workers"
    // 4294967297 ran one worker, "log.max_size" -1 turned rotation off.
    range_errors.clear();
    const auto ranged = [&](std::string_view key, std::int64_t current,
                            std::int64_t lo, std::int64_t hi) -> std::int64_t {
        const std::int64_t v = cfg.get_int(key, current);
        if (v < lo || v > hi) {
            range_errors.push_back({std::string(key),
                fmt::format("{} must be in range {}..{}, got {}", key, lo, hi, v)});
            return current;
        }
        return v;
    };
    constexpr std::int64_t kIntMin = std::numeric_limits<int>::min();
    constexpr std::int64_t kIntMax = std::numeric_limits<int>::max();

    locale = cfg.get_string("locale", locale);

    auto new_prefix = cfg.get_string("prefix", prefix);
    if (new_prefix != prefix)
    {
        prefix = new_prefix;
        conf_file    = resolve(std::string(APP_PREFIX) + APP_CONF_FILE);
        pid_file     = resolve(APP_PID_FILE);
        lock_file    = resolve(APP_LOCK_FILE);
        error_log    = resolve(APP_ERROR_LOG_FILE);
        access_log   = resolve(APP_ACCESS_LOG_FILE);
        stream_log   = resolve(APP_STREAM_LOG_FILE);
        doc_root     = resolve(APP_DOC_ROOT);
        cache_prefix = resolve(APP_CACHE_PREFIX);
    }

    if (auto v = cfg.get_string_opt("daemon.pid"))
        pid_file = resolve(*v);
    if (auto v = cfg.get_string_opt("daemon.lock"))
        lock_file = resolve(*v);

    log_level = cfg.get_string("log.level", log_level);
    if (auto v = cfg.get_string_opt("log.file"))
        error_log = resolve(*v);
    if (auto v = cfg.get_string_opt("log.access"))
        access_log = resolve(*v);
    if (auto v = cfg.get_string_opt("log.stream"))
        stream_log = resolve(*v);
    // The PostgreSQL log keeps every statement at debug, so it has no default:
    // a process opens it at start only when the configuration names a file;
    // without the key, with null or "", the pool logs to stderr at log.level
    // (Application::setup_db).
    if (auto v = cfg.get_string_opt("log.postgres"))
        postgres_log = resolve(*v);
    log_max_size = static_cast<std::uint64_t>(
        ranged("log.max_size", static_cast<std::int64_t>(log_max_size), 0,
               std::numeric_limits<std::int64_t>::max()));
    log_keep_rotated = static_cast<int>(ranged("log.keep_rotated", log_keep_rotated, kIntMin, kIntMax));
    log_compress = cfg.get_bool("log.compress", log_compress);

    server_listen   = cfg.get_string("server.listen",   server_listen);
    server_port     = static_cast<std::uint16_t>(ranged("server.port", server_port, 0, 65535));
    server_backlog  = static_cast<int>(ranged("server.backlog", server_backlog, kIntMin, kIntMax));
    server_timeout  = static_cast<int>(ranged("server.timeout", server_timeout, kIntMin, kIntMax));

    if (auto v = cfg.get_string_opt("server.root"))
        doc_root = resolve(*v);
    if (auto v = cfg.get_string_opt("cache.prefix"))
        cache_prefix = resolve(*v);

    workers    = static_cast<int>(ranged("workers", workers, kIntMin, kIntMax));
    master     = cfg.get_bool("process.master",  master);
    helper     = cfg.get_bool("process.helper",  helper);
    daemon     = cfg.get_bool("daemon.enabled",  daemon);

    leader          = cfg.get_bool("process.leader", leader);
    leader_interval = static_cast<int>(ranged("process.leader_interval", leader_interval, kIntMin, kIntMax));
    stop_timeout    = static_cast<int>(ranged("process.stop_timeout", stop_timeout, kIntMin, kIntMax));
    // A string only. "node" is an object in applications that had the key
    // first (cs: {"code", "url"}), and it is theirs: reading it as a string
    // threw ConfigError and stopped them at start.
    if (const auto& j = cfg.json(); j.contains("node") && j["node"].is_string())
        node = cfg.get_string("node", node);

    user         = cfg.get_string("process.user",         user);
    group        = cfg.get_string("process.group",        group);
    limit_nofile = static_cast<std::uint32_t>(
        ranged("process.limit_nofile", limit_nofile, 0, std::numeric_limits<std::uint32_t>::max()));

    pg_connect         = cfg.get_bool("postgres.connect",          pg_connect);
    pg_notice          = cfg.get_bool("postgres.notice",           pg_notice);
    pg_connect_timeout = static_cast<int>(ranged("postgres.timeout", pg_connect_timeout, kIntMin, kIntMax));

    pg_conninfo_worker = build_pg_conninfo(cfg, "worker", pg_connect_timeout);
    pg_conninfo_helper = build_pg_conninfo(cfg, "helper", pg_connect_timeout);
    pg_conninfo_kernel = build_pg_conninfo(cfg, "kernel", pg_connect_timeout);

    // Fallback: helper ← worker
    if (pg_conninfo_helper.empty())
        pg_conninfo_helper = pg_conninfo_worker;

    // Fallback: kernel ← worker
    if (pg_conninfo_kernel.empty())
        pg_conninfo_kernel = pg_conninfo_worker;

    pg_pool_min = static_cast<int>(ranged("postgres.pool.min", pg_pool_min, kIntMin, kIntMax));
    // Left out — pool.min: growth above it is asked for, never a default.
    pg_pool_max = static_cast<int>(ranged("postgres.pool.max", pg_pool_min, kIntMin, kIntMax));
    pg_pool_idle_timeout = static_cast<int>(ranged("postgres.pool.idle_timeout", pg_pool_idle_timeout, kIntMin, kIntMax));
    pg_pool_lifetime = static_cast<int>(ranged("postgres.pool.lifetime", pg_pool_lifetime, kIntMin, kIntMax));
    pg_pool_queue_limit = static_cast<int>(ranged("postgres.pool.queue_limit", pg_pool_queue_limit, kIntMin, kIntMax));
    pg_pool_queue_timeout = static_cast<int>(ranged("postgres.pool.queue_timeout", pg_pool_queue_timeout, kIntMin, kIntMax));
    pg_stall_timeout = static_cast<int>(ranged("postgres.stall_timeout", pg_stall_timeout, kIntMin, kIntMax));
    pg_session_timeout = static_cast<int>(ranged("postgres.session_timeout", pg_session_timeout, kIntMin, kIntMax));

    // Session settings reset before every pool query (PgPool::set_reset).
    // Left out — the default; [] — none. A name that is not one refuses the
    // file: it is spliced into SQL.
    if (const auto& j = cfg.json(); j.contains("postgres") && j["postgres"].is_object()
                                    && j["postgres"].contains("reset")) {
        const auto& a = j["postgres"]["reset"];
        if (!a.is_array())
            throw ConfigError("postgres.reset: expected an array of strings");
        pg_reset.clear();
        for (const auto& v : a) {
            if (!v.is_string())
                throw ConfigError("postgres.reset: expected an array of strings");
            auto name = v.get<std::string>();
#ifdef WITH_POSTGRESQL
            if (!PgPool::valid_reset_name(name))
                throw ConfigError(fmt::format("postgres.reset: '{}' is not a custom configuration parameter name (prefix.name) or \"all\"", name));
#endif
            pg_reset.push_back(std::move(name));
        }
    }

    // Outbound address filter. An entry that does not parse refuses the
    // file: a filter quietly missing one rule is either wider or narrower than
    // the operator wrote.
    std::vector<std::string> fetch_allow;
    if (const auto& j = cfg.json(); j.contains("fetch") && j["fetch"].is_object()
                                    && j["fetch"].contains("allow")) {
        const auto& a = j["fetch"]["allow"];
        if (!a.is_array())
            throw ConfigError("fetch.allow: expected an array of strings");
        for (const auto& v : a) {
            if (!v.is_string())
                throw ConfigError("fetch.allow: expected an array of strings");
            fetch_allow.push_back(v.get<std::string>());
        }
    }
    // An allow list with the switch left out reads as "the filter is on" and is
    // not: say which one is meant.
    // Nor with a switch that only looks set ("${FETCH_DENY_INTERNAL}" unset).
    bool deny_internal = false;
    if (fetch_allow.empty())
        deny_internal = cfg.get_bool("fetch.deny_internal", false);
    else if (!cfg.has("fetch.deny_internal"))
        throw ConfigError("fetch.allow is set but fetch.deny_internal is not: set it to true or false");
    else
        deny_internal = cfg.get_bool("fetch.deny_internal");   // throws on empty, null, non-bool
    try {
        fetch_policy = FetchAddressPolicy::parse(deny_internal, fetch_allow);
    } catch (const std::invalid_argument& e) {
        throw ConfigError(e.what());
    }
}

// ─── build_pg_conninfo() ─────────────────────────────────────────────────────

std::string AppSettings::build_pg_conninfo(
    const Config& cfg,
    std::string_view role,
    int connect_timeout)
{
    auto key = [&](std::string_view param) {
        return fmt::format("postgres.{}.{}", role, param);
    };

    // Read a JSON value as string, tolerating number/bool types (e.g. "port": 5432)
    auto get_as_string = [&](const std::string& k) -> std::string {
        const auto& j = cfg.json();
        // Navigate dot-separated path manually
        const nlohmann::json* node = &j;
        std::string_view path = k;
        while (!path.empty())
        {
            auto dot = path.find('.');
            auto segment = path.substr(0, dot);
            if (!node->is_object() || !node->contains(std::string(segment)))
                return {};
            node = &(*node)[std::string(segment)];
            path = (dot == std::string_view::npos) ? std::string_view{} : path.substr(dot + 1);
        }
        if (node->is_string())
            return node->get<std::string>();
        if (node->is_number_integer())
            return std::to_string(node->get<std::int64_t>());
        if (node->is_number_float())
            return std::to_string(node->get<double>());
        if (node->is_boolean())
            return node->get<bool>() ? "true" : "false";
        return {};
    };

    // The TCP keys: libpq's own names and units, the role's value over
    // the common one. Without them a peer that stops answering — a black hole
    // after a failover, a dropped route — holds a connection with a query in
    // flight until the kernel gives up retransmitting (tcp_retries2, ~15 min).
    static constexpr std::string_view tcp_keys[] = {
        "keepalives_idle", "keepalives_interval", "keepalives_count", "tcp_user_timeout"};
    std::vector<std::pair<std::string_view, std::string>> tcp;
    for (auto name : tcp_keys) {
        auto k = key(name);
        auto v = get_as_string(k);
        if (v.empty()) {
            k = fmt::format("postgres.{}", name);
            v = get_as_string(k);
        }
        if (v.empty())
            continue;   // left out, or "${VAR}" with VAR unset
        if (v.size() > 9 || v.find_first_not_of("0123456789") != std::string::npos)
            throw ConfigError(fmt::format("{}: expected a whole number, got '{}'", k, v));
        tcp.emplace_back(name, std::move(v));
    }

    // 1. If explicit conninfo string is set, use as-is (backward compat) —
    //    the TCP keys it does not set itself added.
    auto conninfo = get_as_string(key("conninfo"));
    if (!conninfo.empty()) {
#ifdef WITH_POSTGRESQL
        if (tcp.empty())
            return conninfo;
        char* err = nullptr;
        std::unique_ptr<PQconninfoOption, decltype(&PQconninfoFree)> parsed(
            PQconninfoParse(conninfo.c_str(), &err), &PQconninfoFree);
        PQconninfoOption* opts = parsed.get();
        if (!opts) {
            // Left for libpq to refuse at connect, with its own words.
            if (err)
                PQfreemem(err);
            return conninfo;
        }
        auto sets = [opts](std::string_view name) {
            for (auto* o = opts; o->keyword; ++o)
                if (name == o->keyword)
                    return o->val != nullptr;
            return false;
        };
        // A URI takes its keys as query parameters; key=value form, after a space.
        const bool uri = conninfo.starts_with("postgresql://") || conninfo.starts_with("postgres://");
        bool query = uri && conninfo.find('?') != std::string::npos;
        for (const auto& [name, value] : tcp) {
            if (sets(name))
                continue;
            if (uri) {
                // "…/db?" and "…?a=1&" already end in a separator: libpq
                // refuses the empty parameter another one would make.
                if (!query)
                    conninfo += '?';
                else if (conninfo.back() != '?' && conninfo.back() != '&')
                    conninfo += '&';
                query = true;
            } else {
                conninfo += ' ';
            }
            conninfo += name;
            conninfo += '=';
            conninfo += value;
        }
#endif
        return conninfo;
    }

    // 2. Read individual params from JSON config
    auto host     = get_as_string(key("host"));
    auto port     = get_as_string(key("port"));
    auto dbname   = get_as_string(key("dbname"));
    auto user     = get_as_string(key("user"));
    auto password  = get_as_string(key("password"));
    auto sslmode  = get_as_string(key("sslmode"));

    // Normalize boolean sslmode: false → "disable", true → "require"
    if (sslmode == "false") sslmode = "disable";
    else if (sslmode == "true") sslmode = "require";

    // 3. Apply base env var overrides (apply to all roles)
    auto env_or = [](const char* var, std::string& val) {
        if (auto* e = std::getenv(var); e && *e)
            val = e;
    };

    env_or("PGHOST",     host);
    env_or("PGHOSTADDR", host);  // PGHOSTADDR overrides PGHOST
    env_or("PGPORT",     port);
    env_or("PGDATABASE", dbname);
    env_or("PGUSER",     user);
    env_or("PGPASSWORD", password);
    env_or("PGSSLMODE",  sslmode);

    // 4. Apply role-specific env var overrides
    if (role == "helper")
    {
        env_or("PGHOSTAPI",     host);
        env_or("PGPORTAPI",     port);
        env_or("PGUSERAPI",     user);
        env_or("PGPASSWORDAPI", password);
    }
    else if (role == "kernel")
    {
        env_or("PGUSERKERNEL",     user);
        env_or("PGPASSWORDKERNEL", password);
    }

    // 5. Build conninfo string from non-empty params
    std::string result;
    auto append = [&](std::string_view param_name, const std::string& val) {
        if (val.empty())
            return;
        if (!result.empty())
            result += ' ';
        result += param_name;
        result += '=';
        result += val;
    };

    append("host",     host);
    append("port",     port);
    append("dbname",   dbname);
    append("user",     user);
    append("password", password);
    append("sslmode",  sslmode);

    if (connect_timeout > 0 && !result.empty())
        append("connect_timeout", std::to_string(connect_timeout));

    // Nothing to connect to — nothing to tune: an empty string means the role
    // is not configured.
    if (!result.empty())
        for (const auto& [name, value] : tcp)
            append(name, value);

    return result;
}

// ─── validate() ──────────────────────────────────────────────────────────────

std::vector<ValidationError> AppSettings::validate() const
{
    std::vector<ValidationError> errors;

    auto err = [&errors](std::string_view key, std::string msg) {
        errors.push_back({std::string(key), std::move(msg)});
    };

    errors.insert(errors.end(), range_errors.begin(), range_errors.end());

    // Log level
    // The logger's own list (level_from_string), "warning" included: a value
    // the logger takes must not be one this refuses — now that a refusal here
    // stops the start, not only -t.
    static constexpr std::string_view valid_levels[] = {
        "debug", "info", "notice", "warn", "warning", "error", "crit", "alert", "emerg"};
    bool level_ok = false;
    for (auto& l : valid_levels)
        if (l == log_level) { level_ok = true; break; }
    if (!level_ok)
        err("log.level",
            fmt::format("invalid log level '{}'; must be one of: debug info notice warn warning error crit alert emerg",
                log_level));

    // Upper bound: the session's idle_session_timeout is 12 × interval and
    // PostgreSQL refuses one past INT_MAX milliseconds — no leader, ever.
    if (leader_interval < 1 || leader_interval > 3600)
        err("process.leader_interval",
            fmt::format("process.leader_interval must be 1..3600 seconds, got {}", leader_interval));

    if (stop_timeout < 1 || stop_timeout > 3600)
        err("process.stop_timeout",
            fmt::format("process.stop_timeout must be 1..3600 seconds, got {}", stop_timeout));

    if (pg_session_timeout != 0 && (pg_session_timeout < 20 || pg_session_timeout > 86400))
        err("postgres.session_timeout",
            fmt::format("postgres.session_timeout must be 0 (off) or 20..86400 seconds, got {}", pg_session_timeout));
    if (pg_stall_timeout < 0)
        err("postgres.stall_timeout",
            fmt::format("postgres.stall_timeout must be 0 (off) or a number of seconds, got {}", pg_stall_timeout));

    if (leader && pg_conninfo_helper.empty())
        err("process.leader",
            "process.leader needs a PostgreSQL connection to hold the lock on (postgres.helper)");

    // Server port
    if (server_port == 0)
        err("server.port", "server port must be in range 1-65535 (0 is invalid)");

    // Server backlog
    if (server_backlog <= 0)
        err("server.backlog",
            fmt::format("server.backlog must be > 0, got {}", server_backlog));

    // Server timeout (0 = infinite — allowed)
    if (server_timeout < 0)
        err("server.timeout",
            fmt::format("server.timeout must be >= 0 ms, got {}", server_timeout));

    // Postgres connect timeout (0 = infinite — allowed)
    if (pg_connect_timeout < 0)
        err("postgres.timeout",
            fmt::format("postgres.timeout must be >= 0 s, got {}", pg_connect_timeout));

    // Workers
    if (workers < 0)
        err("workers",
            fmt::format("workers must be >= 0, got {}", workers));
    if (workers > 256)
        err("workers",
            fmt::format("workers must be <= 256, got {} (use 0 for auto)", workers));

    // Pool sizes
    if (pg_pool_min <= 0)
        err("postgres.pool.min",
            fmt::format("postgres.pool.min must be > 0, got {}", pg_pool_min));
    if (pg_pool_max < pg_pool_min)
        err("postgres.pool.max",
            fmt::format("postgres.pool.max ({}) must be >= pool.min ({})",
                pg_pool_max, pg_pool_min));
    if (pg_pool_idle_timeout < 0)
        err("postgres.pool.idle_timeout",
            fmt::format("postgres.pool.idle_timeout must be 0 (never) or a number of seconds, got {}",
                pg_pool_idle_timeout));
    if (pg_pool_queue_limit < 0)
        err("postgres.pool.queue_limit",
            fmt::format("postgres.pool.queue_limit must be 0 (no limit) or a number of queries, got {}",
                pg_pool_queue_limit));
    if (pg_pool_queue_timeout < 0)
        err("postgres.pool.queue_timeout",
            fmt::format("postgres.pool.queue_timeout must be 0 (no limit) or a number of seconds, got {}",
                pg_pool_queue_timeout));
    if (pg_pool_lifetime < 0)
        err("postgres.pool.lifetime",
            fmt::format("postgres.pool.lifetime must be 0 (never) or a number of seconds, got {}",
                pg_pool_lifetime));

    // Prefix
    if (prefix.empty())
        err("prefix", "prefix path must not be empty");

    return errors;
}

// ─── effective_workers() ─────────────────────────────────────────────────────

int AppSettings::effective_workers() const
{
    if (workers > 0)
        return workers;
    long nproc = ::sysconf(_SC_NPROCESSORS_ONLN);
    return (nproc > 0) ? static_cast<int>(nproc) : 1;
}

} // namespace apostol
