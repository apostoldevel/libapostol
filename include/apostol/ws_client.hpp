#pragma once

#include "apostol/event_loop.hpp"
#include "apostol/tcp_client.hpp"
#include "apostol/websocket.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <nlohmann/json.hpp>

namespace apostol
{

// ── WsMessage ────────────────────────────────────────────────────────────────

struct WsMessage
{
    /// Message type — maps to request/response/error in any protocol.
    enum class Type { Request, Response, Error };

    Type           type = Type::Request;
    std::string    id;       // correlation ID
    std::string    action;   // action/method name (Request only)
    nlohmann::json payload;  // JSON payload

    // Error fields (Type::Error only)
    std::string    error_code;
    std::string    error_description;

    /// Default serialization: {"id":"...","action":"...","payload":{...}}
    std::string to_json() const;
    static WsMessage from_json(std::string_view text);
};

// ── WsCodec ─────────────────────────────────────────────────────────────────
//
// Strategy interface for custom wire formats.
// Override to support protocols with non-standard framing
// (OCPP arrays, JSON-RPC, MsgPack, etc.).
//
// Usage:
//   ws.set_codec(std::make_unique<OcppCodec>());
//
struct WsCodec
{
    virtual ~WsCodec() = default;
    virtual std::string serialize(const WsMessage& msg) const = 0;
    virtual WsMessage  deserialize(std::string_view text) const = 0;
};

// ── WsClientState ────────────────────────────────────────────────────────────

enum class WsClientState {
    Idle,
    Connecting,
    Upgrading,
    Connected,
    Closing,
    Reconnecting,
    Closed,
    Error
};

// ── WsClient ─────────────────────────────────────────────────────────────────
//
// Async WebSocket client built on TcpClient.
//
// Usage:
//   WsClient ws(loop);
//   ws.on_connect([] { fmt::print("connected!\n"); });
//   ws.on_message([](uint8_t op, std::string data) { /* ... */ });
//   ws.auto_reconnect(true);
//   ws.connect("ws://127.0.0.1:8080/ws");
//
// How a connection ends:
//   - an established connection that is lost is reported to on_close once: with
//     the server's code when it sent a Close frame, else with 1006. A failure
//     (a reset, no answer to pings) goes to on_error first, then to on_close —
//     unless that on_error handler closed the client or dialled again;
//   - before the connection is established, a failure (refused, a bad answer to
//     the upgrade, the handshake timeout) goes to on_error only, and an end of
//     stream to on_close(1006) only;
//   - with auto_reconnect on, the next attempt is already scheduled when the
//     handlers run: close() in a handler cancels it;
//   - connect() or reconnect() in the handler of the server's Close ends the
//     TCP connection at once, before our echo of that Close is sent;
//   - reconnect() is the caller's own act: neither handler is called for the
//     connection it ends.
//
// A handler of on_connect, on_message, on_close or on_error may destroy the
// client. on_message runs in place: after that it must not use what it
// captured; the others are called from a copy. A handler of on_action must not
// destroy the client.
//
class WsClient
{
public:
    explicit WsClient(EventLoop& loop);
    virtual ~WsClient();

    WsClient(const WsClient&)            = delete;
    WsClient& operator=(const WsClient&) = delete;
    WsClient(WsClient&&)                 = delete;
    WsClient& operator=(WsClient&&)      = delete;

    // ── Connection ───────────────────────────────────────────────────────────

    void connect(std::string_view url,
                 const std::vector<std::string>& protocols = {},
                 const std::vector<std::pair<std::string, std::string>>& headers = {});
    /// Send a Close frame and wait for the server's. on_close fires once:
    /// with the server's code when its Close comes, or with 1006 when the
    /// connection ends without it or nothing comes within the close timeout.
    /// Before the opening handshake completes the connection is dropped and
    /// on_close(1006) fires at once. While a reconnect is scheduled, it is
    /// cancelled and on_close does not fire. No reconnect follows a close(),
    /// and no "response timeout" follows its end: unanswered requests are
    /// dropped without a call.
    void close(uint16_t code = 1000, std::string_view reason = {});
    /// How long to wait for the server's Close, and after it for the server to
    /// end the TCP connection (5 s; 0 — no limit).
    void set_close_timeout(std::chrono::milliseconds ms) { close_timeout_ = ms; }
    void reconnect();
    bool connected() const noexcept { return state_ == WsClientState::Connected; }
    WsClientState state() const noexcept { return state_; }

    // ── Sending ──────────────────────────────────────────────────────────────

    void send_text(std::string_view text);
    void send_binary(std::string_view data);
    void send_ping(std::string_view data = {});

    using ResponseHandler = std::function<void(const WsMessage& response)>;
    /// on_response is called with the answer of the same id; none within
    /// `timeout` — an error "response timeout for <id>". A zero timeout waits
    /// with no deadline. A lost connection does not end the wait: the timeout
    /// is still reported after on_close, unless the client has dialled again or
    /// close() was called — the request is then dropped without a call.
    void send(const WsMessage& message, ResponseHandler on_response = {},
              std::chrono::milliseconds timeout = std::chrono::seconds(30));

    // ── Callbacks ────────────────────────────────────────────────────────────

    using MessageHandler = std::function<void(uint8_t opcode, std::string payload)>;
    using CloseHandler   = std::function<void(uint16_t code, std::string_view reason)>;
    using ErrorHandler   = std::function<void(std::string_view error)>;

    void on_connect(std::function<void()> cb)  { on_connect_ = std::move(cb); }
    void on_message(MessageHandler cb)         { on_message_ = std::move(cb); }
    void on_close(CloseHandler cb)             { on_close_   = std::move(cb); }
    void on_error(ErrorHandler cb)             { on_error_   = std::move(cb); }

    using ActionHandler = std::function<void(WsClient& client,
                                             const WsMessage& request,
                                             WsMessage& response)>;
    void on_action(std::string_view action, ActionHandler handler);

    // ── Settings ─────────────────────────────────────────────────────────────

    void auto_reconnect(bool enable) { auto_reconnect_ = enable; }
    void set_reconnect_max_delay(std::chrono::seconds max) { reconnect_max_delay_ = max; }
    void set_ping_interval(std::chrono::seconds interval)  { ping_interval_ = interval; }
    /// The TCP connection alone (0, the default — bounded by the handshake
    /// timeout only).
    void set_connect_timeout(std::chrono::milliseconds ms);
    /// The whole opening — TCP, TLS and the server's answer to the upgrade
    /// (30 s; 0 — no limit). Past it: on_error("opening handshake timeout"),
    /// and a new attempt with auto_reconnect on.
    void set_handshake_timeout(std::chrono::milliseconds ms) { handshake_timeout_ = ms; }
    void set_codec(std::unique_ptr<WsCodec> codec);

#ifdef WITH_SSL
    void enable_tls(bool verify = true);
#endif

protected:
    EventLoop&    loop_;
    static std::string generate_id();
    virtual void on_before_reconnect() {}
    /// Forget the requests still waiting for an answer, without a call: their
    /// connection is over. An override also calls the one it replaces.
    virtual void drop_requests();
    /// Hand a message to the on_error handler, if one is set. The handler may
    /// destroy the client: nothing of it may be used after this.
    void report_error(std::string_view msg);

private:
    struct ParsedUrl {
        std::string scheme;
        std::string host;
        uint16_t    port{0};
        std::string path;
    };

    static ParsedUrl parse_url(std::string_view url);
    static std::uint16_t default_port(std::string_view scheme);
    static std::string generate_key();

    void do_connect();
    void bind_tcp();
    void send_upgrade_request();
    void on_upgrade_complete();
    void on_tcp_data(const char* data, std::size_t len);
    void feed_frames(const char* data, std::size_t len);
    void on_ws_message(uint8_t opcode, std::string payload);
    void handle_text_message(std::string payload);
    void handle_close_frame(std::string_view payload);
    void start_ping_timer();
    void cancel_ping_timer();
    void start_reconnect_timer();
    void cancel_reconnect_timer();
    void do_reconnect();
    void enter_error(std::string_view msg);
    void fail_connection(std::string_view msg);
    void report_close(uint16_t code, std::string_view reason);
    void start_deadline(std::chrono::milliseconds ms, std::function<void()> on_expiry);
    void cancel_deadline();
    void drop_tcp();
    void finish_close(uint16_t code, std::string_view reason);
    void cleanup();

    TcpClient     tcp_;
    std::shared_ptr<WsParser> ws_parser_;   // one per connection
    unsigned      calls_{0};   // connect(), close(), reconnect(): has a handler acted?
    WsClientState state_{WsClientState::Idle};

    // Upgrade handshake buffer (manual HTTP parse, avoids llhttp upgrade issue)
    std::string upgrade_buf_;
    bool        upgrading_{false};
    std::string ws_key_;

    // Connection parameters (saved for reconnect)
    ParsedUrl   url_;
    std::vector<std::string> protocols_;
    std::vector<std::pair<std::string, std::string>> extra_headers_;

    // Callbacks
    std::function<void()>          on_connect_;
    MessageHandler                 on_message_;
    CloseHandler                   on_close_;
    ErrorHandler                   on_error_;
    std::unordered_map<std::string, ActionHandler> action_handlers_;

    // Ping/pong
    std::chrono::seconds   ping_interval_{30};
    EventLoop::TimerId     ping_timer_{EventLoop::kInvalidTimer};

    // Opening and closing handshakes: never both, so one timer
    std::chrono::milliseconds handshake_timeout_{30000};
    std::chrono::milliseconds close_timeout_{5000};
    EventLoop::TimerId     deadline_timer_{EventLoop::kInvalidTimer};
    bool                   dropping_{false};   // drop_tcp(): its on_close is ours
    bool                   pong_pending_{false};
    int                    pong_miss_count_{0};

    // Auto-reconnect
    bool                   auto_reconnect_{false};
    std::chrono::seconds   reconnect_delay_{1};
    std::chrono::seconds   reconnect_max_delay_{60};
    EventLoop::TimerId     reconnect_timer_{EventLoop::kInvalidTimer};

    // Custom codec (OCPP, JSON-RPC, etc.)
    std::unique_ptr<WsCodec> codec_;

    // Request/response correlation
    struct PendingResponse {
        ResponseHandler    handler;
        EventLoop::TimerId timer;
    };
    std::unordered_map<std::string, PendingResponse> pending_responses_;

    // Life token: a handler that destroyed the client expires it.
    std::shared_ptr<int> alive_{std::make_shared<int>(0)};

#ifdef WITH_SSL
    bool tls_enabled_{false};
    bool tls_verify_{true};
#endif
};

} // namespace apostol
