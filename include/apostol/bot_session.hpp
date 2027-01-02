#pragma once

#ifdef WITH_POSTGRESQL

#include "apostol/pg.hpp"

#include <chrono>
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace apostol
{

#ifdef WITH_DB_PLATFORM

namespace detail
{

// ─── SignInReport ────────────────────────────────────────────────────────────
//
// When BotSession writes a failed sign-in to the process log. Pure: no log, no
// clock — the caller passes the time and writes the line this asks for.
//
// A failed sign-in is retried every few seconds for as long as it keeps failing,
// on processes nobody restarts. So each reason is written once per failure
// streak, then one reminder at most per k_interval, whatever the reason; a
// streak that alternates between reasons writes each of them once, not on
// every attempt. The streak ends when a session is obtained.
class SignInReport
{
public:
    enum class Line
    {
        none,      // write nothing
        reason,    // a reason not yet written in this streak
        reminder,  // the streak goes on: the count and the last reason
    };

    Line failed(const std::string& why, std::chrono::steady_clock::time_point now);

    /// A session was obtained. True when it ends a failure streak (write that).
    bool obtained() noexcept;

    /// Forget the streak without a line — new credentials, a new subject.
    void reset() noexcept;

    /// Failed attempts in the current streak.
    std::size_t failures() const noexcept { return failures_; }

    static constexpr auto        k_interval = std::chrono::hours(1);
    static constexpr std::size_t k_reasons  = 8;

private:
    std::vector<std::string>              written_;
    std::chrono::steady_clock::time_point last_line_{};
    std::size_t                           failures_{0};
};

} // namespace detail

#endif // WITH_DB_PLATFORM

// ─── BotSession ──────────────────────────────────────────────────────────────
//
// Holds a service session obtained from db-platform and keeps it fresh.
//
// The class is split along the line between what the framework owns and what it
// borrows. The lifecycle — whether a session is still good, when to renew, how long
// to back off — is transport-agnostic and always built. The three methods that
// speak to db-platform (refresh_if_needed, sign_out, execute_action) exist only
// under WITH_DB_PLATFORM, because the statements they issue are that project's
// contract, not libapostol's:
//
//   1. api.login(client_id, secret, agent, host) → token_session
//   2. api.get_session(username, agent, host)     → bot_session
//   3. api.signout(token_session)                 → discard login session
//
// Build with WITH_DB_PLATFORM=OFF and this integration is absent, along with every
// other reference to that schema in the library.
//
// Usage:
//   BotSession bot(pool, "MyModule/1.0", "localhost");
//   bot.set_credentials("client-id", "client-secret");
//   // In heartbeat:
//   bot.refresh_if_needed();
//   auto session = bot.session();
//
class BotSession
{
public:
    BotSession(PgPool& pool, std::string agent, std::string host);

    // Not copyable: the pool's handlers of a request in flight check the life
    // token of the object that sent it, and a copy would share it.
    BotSession(const BotSession&)            = delete;
    BotSession& operator=(const BotSession&) = delete;

    /// First session, or empty. Convenience for callers that act on one object and
    /// do not enumerate — the scope is decided by the object, not by the caller.
    ///
    /// Anything that *enumerates* work must iterate sessions() instead: there is one
    /// session per scope, and a caller looking only at the first sees only that
    /// scope's share of the world.
    const std::string& session() const noexcept;

    /// One session per scope, in scope order. Empty when not authenticated.
    const std::vector<std::string>& sessions() const noexcept { return sessions_; }

    /// True if session is non-empty and not expired.
    bool valid() const noexcept;

    /// Set OAuth2 credentials. Must be called before refresh_if_needed().
    void set_credentials(std::string client_id, std::string client_secret,
                         std::string username = "apibot");

#ifdef WITH_DB_PLATFORM

    /// Call from heartbeat(). Refreshes session if expired, refused (see
    /// refused()) or not yet obtained.
    /// Mirrors v1: login → get_session → signout(login_session).
    ///
    /// An attempt that fails — no credentials set, the batch refused or lost on
    /// its way, a sign-in that found no session in any scope — is written to the
    /// process log (EventLoop::diagnostics()) at error level under the agent, as
    /// detail::SignInReport decides; a session obtained
    /// after failures, at notice level. Without that line a background component
    /// that cannot sign in runs, takes no work and says nothing.
    void refresh_if_needed();

    /// Why the last failed attempt obtained no session; empty until one fails and
    /// again once a session is obtained. After refused() it may be set while
    /// valid() is true: the sessions held stay until new ones are obtained. An attempt that signed in but found no
    /// session in any scope is a failed one: it sets this, is written to the log
    /// and is retried no sooner than k_retry_interval later.
    ///
    /// The object may be destroyed with a request in flight: the pool's handlers
    /// hold a weak reference to it and do nothing once it is gone.
    const std::string& last_error() const noexcept { return last_error_; }

    /// Sign out the session obtained by the *login* step. The bot's own sessions are
    /// deliberately left alone: they belong to the donor user, which holds no logout
    /// right, and api.get_sessions hands the same rows back on the next start rather
    /// than making new ones. Attempting to close them only writes "Access denied"
    /// into db.log, once per process per restart, and closes nothing.
    ///
    /// Kept as a no-op so callers need not change; there is nothing left to do here.
    void sign_out();

    /// The refusal of a session by api.authorize, as execute_action reports it: the
    /// batch stops with this SQLSTATE before the action, and the error text holds
    /// k_refused_text followed by the database's message.
    static constexpr std::string_view k_refused_state = "TS401";
    static constexpr std::string_view k_refused_text  = "the bot session is refused by api.authorize";

    /// Execute api.authorize(session) + api.execute_object_action(id, action) under
    /// an explicit session. Use this whenever the object was found by enumerating:
    /// act in the scope you found it in, not in whichever one happens to be first.
    /// `retry` as in PgPool::execute: by default an action lost with the connection
    /// after it went out is reported, not sent again.
    ///
    /// A session api.authorize does not accept stops the batch before the action
    /// (k_refused_state): the action is not executed, and the refusal reaches
    /// on_error, or on_result as a failed first result when on_error is empty. The
    /// refusal is reported to refused().
    void execute_action(std::string_view session,
                        const std::string& id, std::string_view action,
                        PgQuery::ResultHandler    on_result,
                        PgQuery::ExceptionHandler on_error,
                        PgRetry                   retry = PgRetry::never);

    /// The same under the first session. Only correct when the caller has one scope
    /// or the object is known to live in it — otherwise api.authorize succeeds in
    /// the wrong scope and the action fails on an object it cannot see.
    void execute_action(const std::string& id, std::string_view action,
                        PgQuery::ResultHandler    on_result,
                        PgQuery::ExceptionHandler on_error,
                        PgRetry                   retry = PgRetry::never);

    /// Report that api.authorize refused @p session to the caller's own statement;
    /// @p why is the database's message. Call it with the session the statement was
    /// sent with, not with session() at the time of the answer.
    ///
    /// A session held here is asked for again at the next refresh_if_needed(), at
    /// the earliest k_retry_interval after the last sign-in: a session refused
    /// again and again costs one sign-in per interval. Until the new ones arrive
    /// sessions() keeps the old: the other scopes go on working. The refusal of a
    /// session no longer held — a late answer — asks for nothing. The first refusal
    /// of each session is written to the diagnostics log once.
    void refused(std::string_view session, std::string_view why);

#endif // WITH_DB_PLATFORM

private:
    PgPool&     pool_;
    std::string agent_;
    std::string host_;
    std::string client_id_;
    std::string client_secret_;
    std::string username_{"apibot"};
    std::vector<std::string> sessions_;

    std::chrono::steady_clock::time_point expiry_{};
    std::chrono::steady_clock::time_point retry_at_{};
    bool refreshing_{false};

    // Life token: the pool's handlers hold a weak_ptr to it, not a bare this.
    std::shared_ptr<int> alive_{std::make_shared<int>(0)};

#ifdef WITH_DB_PLATFORM
    std::string          last_error_;
    detail::SignInReport report_;

    // A session held was refused: sign in again though the time has not run out.
    bool renew_{false};

    // Sessions whose refusal by api.authorize has been written to the log.
    std::vector<std::string> refused_;

    void failed(std::string why);
    void obtained();
    void on_accepted(const std::string& session);
#endif

    static constexpr auto k_refresh_interval = std::chrono::hours(24);
    static constexpr auto k_retry_interval   = std::chrono::seconds(10);
};

} // namespace apostol

#endif // WITH_POSTGRESQL
