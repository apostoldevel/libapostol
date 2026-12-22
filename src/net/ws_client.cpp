#include "apostol/ws_client.hpp"
#include "apostol/base64.hpp"
#include "net/url_target.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <random>

namespace apostol
{

// ── WsMessage ────────────────────────────────────────────────────────────────

std::string WsMessage::to_json() const
{
    nlohmann::json j;
    if (!id.empty())        j["id"]      = id;
    if (!action.empty())    j["action"]  = action;
    if (!payload.is_null()) j["payload"] = payload;

    if (type == Type::Error) {
        j["type"] = "error";
        if (!error_code.empty())        j["error_code"]        = error_code;
        if (!error_description.empty()) j["error_description"] = error_description;
    } else if (type == Type::Response) {
        j["type"] = "response";
    }
    // Type::Request is the default — omit for backward compatibility

    return j.dump();
}

WsMessage WsMessage::from_json(std::string_view text)
{
    auto j = nlohmann::json::parse(text, nullptr, false);
    if (j.is_discarded()) return {};

    WsMessage msg;
    if (j.contains("id") && j["id"].is_string())
        msg.id = j["id"].get<std::string>();
    if (j.contains("action") && j["action"].is_string())
        msg.action = j["action"].get<std::string>();
    if (j.contains("payload"))
        msg.payload = j["payload"];

    if (j.contains("type") && j["type"].is_string()) {
        auto t = j["type"].get<std::string>();
        if (t == "response")  msg.type = Type::Response;
        else if (t == "error") {
            msg.type = Type::Error;
            if (j.contains("error_code") && j["error_code"].is_string())
                msg.error_code = j["error_code"].get<std::string>();
            if (j.contains("error_description") && j["error_description"].is_string())
                msg.error_description = j["error_description"].get<std::string>();
        }
    }

    return msg;
}

// ── URL parsing ──────────────────────────────────────────────────────────────

WsClient::ParsedUrl WsClient::parse_url(std::string_view url)
{
    // Read as HttpClient reads it (net/url_target.hpp). A URL that is not a
    // target to connect to — no scheme or a malformed one, an empty host,
    // userinfo, an IPv6 address without brackets, a port that is not 1..65535
    // in digits, a blank or a control byte — leaves the URL without a host.
    ParsedUrl        result;
    std::string_view rest;
    if (!detail::split_url_scheme(url, result.scheme, rest) || result.scheme.empty())
        return {};

    detail::UrlTarget target;
    if (!detail::parse_url_target(rest, target))
        return {.scheme = std::move(result.scheme), .host = {}, .port = 0, .path = {}};

    // "WSS" is wss: the scheme is in lower case.
    result.host   = std::move(target.host);
    result.port   = target.port ? target.port : default_port(result.scheme);
    result.path   = std::move(target.path);
    return result;
}

std::uint16_t WsClient::default_port(std::string_view scheme)
{
    return scheme == "wss" ? 443 : 80;
}

// ── Key / ID generation ──────────────────────────────────────────────────────

static thread_local std::mt19937 tl_rng{std::random_device{}()};

std::string WsClient::generate_key()
{
    std::uniform_int_distribution<uint8_t> dist(0, 255);
    std::string raw(16, '\0');
    for (auto& c : raw) c = static_cast<char>(dist(tl_rng));
    return base64_encode(raw);
}

std::string WsClient::generate_id()
{
    std::uniform_int_distribution<uint8_t> dist(0, 255);
    std::string raw(12, '\0');
    for (auto& c : raw) c = static_cast<char>(dist(tl_rng));
    return base64_encode(raw);
}

// ── Constructor / Destructor ─────────────────────────────────────────────────

WsClient::WsClient(EventLoop& loop)
    : loop_(loop)
    , tcp_(loop)
{
    bind_tcp();
}

WsClient::~WsClient()
{
    cleanup();
}

// ── connect ──────────────────────────────────────────────────────────────────

void WsClient::connect(std::string_view url,
                        const std::vector<std::string>& protocols,
                        const std::vector<std::pair<std::string, std::string>>& headers)
{
    ++calls_;
    if (state_ != WsClientState::Idle && state_ != WsClientState::Closed &&
        state_ != WsClientState::Error && state_ != WsClientState::Reconnecting)
    {
        enter_error("connect() called in invalid state");
        return;
    }

    // A URL that does not parse leaves the last good one in place.
    auto parsed = parse_url(url);
    if (!parsed.scheme.empty() && parsed.scheme != "ws" && parsed.scheme != "wss") {
        enter_error(fmt::format("unsupported URL scheme '{}'", parsed.scheme));
        return;
    }
    if (parsed.host.empty()) {
        enter_error("invalid URL");
        return;
    }
    url_ = std::move(parsed);

    protocols_ = protocols;
    extra_headers_ = headers;
    cancel_reconnect_timer();   // this connection takes the place of the scheduled one
    do_connect();
}

void WsClient::do_connect()
{
    // The previous connection may still be open: a server that sent its Close
    // and left the TCP connection to us.
    drop_tcp();

    state_ = WsClientState::Connecting;
    upgrading_ = false;
    pong_pending_ = false;
    pong_miss_count_ = 0;
    upgrade_buf_.clear();

#ifdef WITH_SSL
    if (tls_enabled_ || url_.scheme == "wss")
        tcp_.enable_tls(tls_verify_);
#endif

    // One deadline for the whole opening: TCP, TLS and the upgrade answer.
    start_deadline(handshake_timeout_, [this] {
        fail_connection("opening handshake timeout");
    });

    tcp_.connect(url_.host, url_.port);
}

void WsClient::bind_tcp()
{
    tcp_.on_connect([this] {
        send_upgrade_request();
    });

    tcp_.on_data([this](const char* data, size_t len) {
        on_tcp_data(data, len);
    });

    tcp_.on_close([this] {
        if (dropping_)
            return;

        cancel_deadline();

        if (state_ == WsClientState::Closing) {
            // Our Close went out; the connection ended before the server's.
            finish_close(1006, "connection closed");
            return;
        }
        if (state_ == WsClientState::Closed || state_ == WsClientState::Reconnecting)
            return;

        cancel_ping_timer();

        // Connecting and Upgrading too: the server may accept the connection
        // and end it before it answers the upgrade. State and timer first, the
        // handler last: it may call the client, or destroy it.
        if (auto_reconnect_) {
            state_ = WsClientState::Reconnecting;
            start_reconnect_timer();
        } else {
            state_ = WsClientState::Closed;
        }
        report_close(1006, "connection lost");
    });

    tcp_.on_error([this](std::string_view err) {
        // The end of this connection is known already (a reset after the
        // server's Close frame, when our echo reaches a socket the server has
        // released): nothing to report, and a scheduled reconnect stays.
        if (state_ == WsClientState::Reconnecting || state_ == WsClientState::Closed) {
            cancel_deadline();
            return;
        }

        if (state_ == WsClientState::Closing) {
            // Our Close went out; the connection failed before the server's
            // answer (a reset, TLS without close_notify): the close ends here.
            finish_close(1006, err);
            return;
        }

        fail_connection(err);
    });
}

// ── Upgrade handshake ────────────────────────────────────────────────────────

void WsClient::send_upgrade_request()
{
    state_ = WsClientState::Upgrading;
    upgrading_ = true;
    ws_key_ = generate_key();

    std::string request = fmt::format(
        "GET {} HTTP/1.1\r\n"
        "Host: {}\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Version: 13\r\n"
        "Sec-WebSocket-Key: {}\r\n",
        url_.path,
        detail::host_header(url_.host, url_.port, default_port(url_.scheme)),
        ws_key_);

    if (!protocols_.empty()) {
        std::string proto_list;
        for (std::size_t i = 0; i < protocols_.size(); ++i) {
            if (i > 0) proto_list += ", ";
            proto_list += protocols_[i];
        }
        request += fmt::format("Sec-WebSocket-Protocol: {}\r\n", proto_list);
    }

    for (const auto& [name, value] : extra_headers_)
        request += fmt::format("{}: {}\r\n", name, value);

    request += "\r\n";
    tcp_.send(request);
}

// ── Data routing ─────────────────────────────────────────────────────────────

void WsClient::on_tcp_data(const char* data, std::size_t len)
{
    if (upgrading_) {
        upgrade_buf_.append(data, len);

        // Guard against unbounded buffering from malicious server
        constexpr std::size_t kMaxUpgradeResponse = 8192;
        if (upgrade_buf_.size() > kMaxUpgradeResponse &&
            upgrade_buf_.find("\r\n\r\n") == std::string::npos)
        {
            fail_connection("upgrade response too large");
            return;
        }

        auto end = upgrade_buf_.find("\r\n\r\n");
        if (end == std::string::npos) return;  // incomplete headers

        // Parse status line
        auto line_end = upgrade_buf_.find("\r\n");
        auto status_line = std::string_view(upgrade_buf_).substr(0, line_end);

        auto sp1 = status_line.find(' ');
        if (sp1 == std::string_view::npos) {
            fail_connection("invalid upgrade response");
            return;
        }
        auto sp2 = status_line.find(' ', sp1 + 1);
        auto code_sv = status_line.substr(sp1 + 1,
            (sp2 != std::string_view::npos) ? sp2 - sp1 - 1 : std::string_view::npos);
        int code = 0;
        std::from_chars(code_sv.data(), code_sv.data() + code_sv.size(), code);

        if (code != 101) {
            fail_connection(fmt::format("upgrade failed: {}", status_line));
            return;
        }

        // Parse headers (case-insensitive)
        std::unordered_map<std::string, std::string> headers;
        auto hdr_block = std::string_view(upgrade_buf_).substr(line_end + 2,
                                                                end - line_end - 2);
        while (!hdr_block.empty()) {
            auto le = hdr_block.find("\r\n");
            auto line = (le != std::string_view::npos)
                ? hdr_block.substr(0, le) : hdr_block;
            if (line.empty()) break;

            auto colon = line.find(':');
            if (colon != std::string_view::npos) {
                std::string name(line.substr(0, colon));
                std::transform(name.begin(), name.end(), name.begin(),
                    [](unsigned char c) { return std::tolower(c); });
                auto val = line.substr(colon + 1);
                auto start = val.find_first_not_of(' ');
                headers[name] = (start != std::string_view::npos)
                    ? std::string(val.substr(start)) : "";
            }

            if (le == std::string_view::npos) break;
            hdr_block.remove_prefix(le + 2);
        }

        // Validate Sec-WebSocket-Accept
        auto it = headers.find("sec-websocket-accept");
        if (it == headers.end() || it->second != ws_accept_key(ws_key_)) {
            fail_connection("invalid Sec-WebSocket-Accept");
            return;
        }

        // WS frames that arrived with the 101
        const std::string rest = upgrade_buf_.substr(end + 4);
        upgrade_buf_.clear();

        const std::weak_ptr<int> alive = alive_;
        on_upgrade_complete();
        if (!alive.expired())   // on_connect may have destroyed the client
            feed_frames(rest.data(), rest.size());
        return;
    }

    feed_frames(data, len);
}

void WsClient::feed_frames(const char* data, std::size_t len)
{
    if (len == 0 || (state_ != WsClientState::Connected && state_ != WsClientState::Closing))
        return;

    // Held here: a handler of a frame may destroy the client while the parser
    // still has the rest of the bytes to go through.
    const auto parser = ws_parser_;
    parser->feed(data, len);
}

void WsClient::on_upgrade_complete()
{
    cancel_deadline();
    upgrading_ = false;
    state_ = WsClientState::Connected;
    reconnect_delay_ = std::chrono::seconds(1);  // reset backoff

    ws_parser_ = std::make_shared<WsParser>();
    ws_parser_->set_handler([this, alive = std::weak_ptr<int>(alive_)](uint8_t opcode, std::string payload) {
        if (!alive.expired())
            on_ws_message(opcode, std::move(payload));
    });

    start_ping_timer();
    if (on_connect_) {
        const auto on_connect = on_connect_;
        on_connect();
    }
}

// ── WebSocket message handling ───────────────────────────────────────────────

void WsClient::on_ws_message(uint8_t opcode, std::string payload)
{
    // Frames behind the server's Close, or behind one whose handler ended the
    // connection, belong to nobody.
    if (state_ != WsClientState::Connected && state_ != WsClientState::Closing)
        return;

    switch (opcode) {
    case WS_OP_TEXT:
        handle_text_message(std::move(payload));
        break;
    case WS_OP_BINARY:
        if (on_message_) on_message_(opcode, std::move(payload));
        break;
    case WS_OP_PING:
        // RFC 6455: MUST respond with pong echoing the data
        tcp_.send(ws_build_client_frame(WS_OP_PONG, payload));
        break;
    case WS_OP_PONG:
        pong_pending_ = false;
        break;
    case WS_OP_CLOSE:
        handle_close_frame(payload);
        break;
    default:
        if (on_message_) on_message_(opcode, std::move(payload));
        break;
    }
}

void WsClient::handle_text_message(std::string payload)
{
    auto msg = codec_ ? codec_->deserialize(payload)
                      : WsMessage::from_json(payload);

    // Check correlation (request/response)
    if (!msg.id.empty()) {
        auto it = pending_responses_.find(msg.id);
        if (it != pending_responses_.end()) {
            auto handler = std::move(it->second.handler);
            loop_.cancel_timer(it->second.timer);
            pending_responses_.erase(it);
            if (handler) handler(msg);
            return;
        }
    }

    // Check action dispatch
    if (!msg.action.empty()) {
        auto it = action_handlers_.find(msg.action);
        if (it != action_handlers_.end()) {
            WsMessage response;
            response.id = msg.id;
            it->second(*this, msg, response);
            if (response.type == WsMessage::Type::Error ||
                !response.action.empty() || !response.payload.is_null()) {
                auto text = codec_ ? codec_->serialize(response)
                                   : response.to_json();
                send_text(text);
            }
            return;
        }
    }

    // Fallback to generic message handler
    if (on_message_) on_message_(WS_OP_TEXT, std::move(payload));
}

void WsClient::handle_close_frame(std::string_view payload)
{
    uint16_t code = 1000;
    std::string_view reason;

    if (payload.size() >= 2) {
        code = static_cast<uint16_t>(
            (static_cast<uint8_t>(payload[0]) << 8) |
             static_cast<uint8_t>(payload[1]));
        reason = payload.substr(2);
    }

    const bool we_initiated = (state_ == WsClientState::Closing);
    cancel_ping_timer();

    // State and timers first, the handler last: it may call the client (a
    // close() there cancels the reconnect), or destroy it.
    // Auto-reconnect only if the server initiated the close.
    if (auto_reconnect_ && !we_initiated) {
        state_ = WsClientState::Reconnecting;
        start_reconnect_timer();
    } else {
        state_ = WsClientState::Closed;
    }

    // The server ends the TCP connection (RFC 6455 §7.1.1); one that does not
    // is cut after the close timeout.
    start_deadline(close_timeout_, [this] { drop_tcp(); });

    if (we_initiated) {
        drop_requests();
    } else {
        // Echo the close frame.
        std::string close_payload;
        close_payload.push_back(static_cast<char>(code >> 8));
        close_payload.push_back(static_cast<char>(code & 0xFF));
        tcp_.send(ws_build_client_frame(WS_OP_CLOSE, close_payload));
    }

    report_close(code, reason);
}

// ── Sending ──────────────────────────────────────────────────────────────────

void WsClient::send_text(std::string_view text)
{
    if (state_ != WsClientState::Connected) return;
    tcp_.send(ws_build_client_frame(WS_OP_TEXT, text));
}

void WsClient::send_binary(std::string_view data)
{
    if (state_ != WsClientState::Connected) return;
    tcp_.send(ws_build_client_frame(WS_OP_BINARY, data));
}

void WsClient::send_ping(std::string_view data)
{
    if (state_ != WsClientState::Connected) return;
    tcp_.send(ws_build_client_frame(WS_OP_PING, data));
}

void WsClient::send(const WsMessage& message, ResponseHandler on_response,
                     std::chrono::milliseconds timeout)
{
    if (state_ != WsClientState::Connected) return;

    WsMessage msg = message;
    if (msg.id.empty())
        msg.id = generate_id();

    if (on_response) {
        // A zero timeout waits for the answer without a deadline.
        EventLoop::TimerId timer = EventLoop::kInvalidTimer;
        if (timeout.count() > 0)
            timer = loop_.add_timer(timeout, [this, id = msg.id] {
                auto it = pending_responses_.find(id);
                if (it != pending_responses_.end()) {
                    pending_responses_.erase(it);
                    report_error(fmt::format("response timeout for {}", id));
                }
            }, false);

        pending_responses_[msg.id] = {std::move(on_response), timer};
    }

    auto text = codec_ ? codec_->serialize(msg) : msg.to_json();
    send_text(text);
}

// ── Close ────────────────────────────────────────────────────────────────────

void WsClient::close(uint16_t code, std::string_view reason)
{
    ++calls_;
    if (state_ == WsClientState::Reconnecting) {
        // Between connections: the scheduled reconnect is left to end, and the
        // TCP connection of a server that sent its Close — by the deadline that
        // runs for it since then, so that our echo still goes out.
        cancel_reconnect_timer();
        reconnect_delay_ = std::chrono::seconds(1);
        state_ = WsClientState::Closed;
        drop_requests();
        return;
    }
    if (state_ == WsClientState::Connecting || state_ == WsClientState::Upgrading) {
        // No WebSocket connection yet, so no Close frame to exchange.
        drop_tcp();
        reconnect_delay_ = std::chrono::seconds(1);
        finish_close(1006, "closed before the handshake completed");
        return;
    }
    if (state_ == WsClientState::Closed || state_ == WsClientState::Error) {
        drop_requests();   // the connection is gone; so is the wait for answers
        return;
    }
    if (state_ != WsClientState::Connected) return;

    state_ = WsClientState::Closing;
    cancel_ping_timer();

    // A server that never answers the Close would leave the client in
    // Closing for good: the deadline ends the wait with 1006.
    start_deadline(close_timeout_, [this] {
        drop_tcp();
        finish_close(1006, "close timeout");
    });

    // Last: a send that fails at once ends the close here, by on_close.
    std::string payload;
    payload.push_back(static_cast<char>(code >> 8));
    payload.push_back(static_cast<char>(code & 0xFF));
    payload.append(reason.data(), reason.size());
    tcp_.send(ws_build_client_frame(WS_OP_CLOSE, payload));
}

void WsClient::finish_close(uint16_t code, std::string_view reason)
{
    cancel_deadline();
    state_ = WsClientState::Closed;
    drop_requests();
    report_close(code, reason);
}

// The one deadline of the phase the connection is in: the opening handshake,
// the wait for the server's Close, the wait for the server to end TCP. A zero
// timeout sets none.
void WsClient::start_deadline(std::chrono::milliseconds ms, std::function<void()> on_expiry)
{
    cancel_deadline();
    if (ms.count() <= 0) return;
    deadline_timer_ = loop_.add_timer(ms, [this, on_expiry = std::move(on_expiry)] {
        deadline_timer_ = EventLoop::kInvalidTimer;
        on_expiry();
    }, false);
}

void WsClient::cancel_deadline()
{
    if (deadline_timer_ != EventLoop::kInvalidTimer) {
        loop_.cancel_timer(deadline_timer_);
        deadline_timer_ = EventLoop::kInvalidTimer;
    }
}

void WsClient::reconnect()
{
    ++calls_;
    if (state_ == WsClientState::Reconnecting)
        return;

    // Never connected to a valid URL: nothing to dial again.
    if (url_.host.empty()) {
        enter_error("reconnect() without a valid URL");
        return;
    }

    cancel_ping_timer();
    cancel_deadline();
    state_ = WsClientState::Reconnecting;
    reconnect_delay_ = std::chrono::seconds(1);
    tcp_.close();
    start_reconnect_timer();
}

// ── Action handlers ──────────────────────────────────────────────────────────

void WsClient::on_action(std::string_view action, ActionHandler handler)
{
    action_handlers_[std::string(action)] = std::move(handler);
}

// ── Settings ─────────────────────────────────────────────────────────────────

void WsClient::set_connect_timeout(std::chrono::milliseconds ms)
{
    tcp_.set_connect_timeout(ms);
}

void WsClient::set_codec(std::unique_ptr<WsCodec> codec)
{
    codec_ = std::move(codec);
}

#ifdef WITH_SSL
void WsClient::enable_tls(bool verify)
{
    tls_enabled_ = true;
    tls_verify_ = verify;
}
#endif

// ── Ping/pong timer ──────────────────────────────────────────────────────────

void WsClient::start_ping_timer()
{
    cancel_ping_timer();
    if (ping_interval_.count() <= 0) return;

    ping_timer_ = loop_.add_timer(
        std::chrono::duration_cast<std::chrono::milliseconds>(ping_interval_),
        [this] {
            if (state_ != WsClientState::Connected) return;

            if (pong_pending_) {
                ++pong_miss_count_;
                if (pong_miss_count_ >= 2) {
                    fail_connection("pong timeout");
                    return;
                }
            } else {
                pong_miss_count_ = 0;
            }

            pong_pending_ = true;
            send_ping();
        },
        true);
}

void WsClient::cancel_ping_timer()
{
    if (ping_timer_ != EventLoop::kInvalidTimer) {
        loop_.cancel_timer(ping_timer_);
        ping_timer_ = EventLoop::kInvalidTimer;
    }
}

// ── Reconnect ────────────────────────────────────────────────────────────────

void WsClient::start_reconnect_timer()
{
    cancel_reconnect_timer();

    reconnect_timer_ = loop_.add_timer(
        std::chrono::duration_cast<std::chrono::milliseconds>(reconnect_delay_),
        [this] {
            reconnect_timer_ = EventLoop::kInvalidTimer;
            do_reconnect();
        },
        false);

    // Exponential backoff
    reconnect_delay_ = std::min(reconnect_delay_ * 2, reconnect_max_delay_);
}

void WsClient::cancel_reconnect_timer()
{
    if (reconnect_timer_ != EventLoop::kInvalidTimer) {
        loop_.cancel_timer(reconnect_timer_);
        reconnect_timer_ = EventLoop::kInvalidTimer;
    }
}

void WsClient::do_reconnect()
{
    on_before_reconnect();

    drop_requests();   // cannot survive a reconnect

    do_connect();
}

void WsClient::drop_requests()
{
    for (auto& [id, pending] : pending_responses_)
        loop_.cancel_timer(pending.timer);
    pending_responses_.clear();
}

// ── Error / cleanup ──────────────────────────────────────────────────────────

// The TCP connection goes without a word to our own on_close handler: the
// caller of drop_tcp() decides what the end means.
void WsClient::drop_tcp()
{
    dropping_ = true;
    tcp_.close();
    dropping_ = false;
}

// The connection failed: a socket error, a refused, broken or unanswered
// upgrade, a peer gone silent. The TCP connection goes with it, or it would
// stay open and refuse the next connect(); with auto-reconnect on, the client
// dials again after the backoff. on_error says why; the end of a connection
// that was established is reported to on_close as well.
void WsClient::fail_connection(std::string_view msg)
{
    const bool was_connected = (state_ == WsClientState::Connected);
    cancel_ping_timer();
    cancel_deadline();
    drop_tcp();

    // State and timer first, the handlers last: they may call the client, or
    // destroy it.
    if (auto_reconnect_ && !url_.host.empty()) {
        state_ = WsClientState::Reconnecting;
        start_reconnect_timer();
    } else {
        cancel_reconnect_timer();
        state_ = WsClientState::Error;
    }

    const auto               calls = calls_;
    const std::weak_ptr<int> alive = alive_;
    report_error(msg);
    // An on_error that closed the client or dialled again has moved on.
    if (was_connected && !alive.expired() && calls_ == calls)
        report_close(1006, msg);
}

// From a copy, as in TcpClient: the handler may destroy the client.
void WsClient::report_error(std::string_view msg)
{
    if (on_error_) {
        const auto on_error = on_error_;
        on_error(msg);
    }
}

void WsClient::report_close(uint16_t code, std::string_view reason)
{
    if (on_close_) {
        const auto on_close = on_close_;
        on_close(code, reason);
    }
}

void WsClient::enter_error(std::string_view msg)
{
    cancel_ping_timer();
    cancel_reconnect_timer();
    state_ = WsClientState::Error;
    report_error(msg);
}

void WsClient::cleanup()
{
    cancel_ping_timer();
    cancel_reconnect_timer();
    cancel_deadline();
    WsClient::drop_requests();   // called by the destructor: this class's own
}

} // namespace apostol
