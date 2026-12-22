// ws_lost_test — how WsClient tells of a connection that is lost, and what is
// left of it, in this process, against servers of its own on 127.0.0.1.
//
//   reset     the server resets an established connection: on_error, then
//             on_close(1006) once; with auto-reconnect on the client dials
//             again, with it off it ends in Error; close() in on_error — no
//             on_close, no new connection;
//   silent    a server that accepts and never answers the upgrade:
//             on_error("opening handshake timeout") and a new attempt; with
//             auto-reconnect off, Error; the same for a server silent in TLS;
//   pong      a server that stops answering pings: on_error("pong timeout"),
//             on_close(1006) once, a new connection;
//   destroy   the handler of the server's Close (with another frame behind it
//             in the same read), of a reset, or of the connection itself
//             destroys the client: it is not touched after that;
//   handler   close() from the on_close that reports the server's Close: no
//             reconnect;
//   linger    the server sends Close and keeps the TCP connection: close()
//             while the reconnect is scheduled ends it within the close
//             timeout; without close(), the reconnect dials again at the first
//             attempt; so does connect() with auto-reconnect off;
//   requests  close() while a reconnect is scheduled: no "response timeout"
//             for a request of the ended connection (WsClient, WsMessageClient).
//
// Usage: ws_lost_test [case] — one case, or all without an argument (exit 77 —
// skipped — without a loopback listener)

#include "net_test_util.hpp"

#include "apostol/ws_client.hpp"
#include "apostol/ws_message_client.hpp"

#include <signal.h>

#include <string>
#include <vector>

using namespace apostol;
using namespace nettest;

#ifndef WITH_SSL

int main()
{
    std::printf("ws_lost_test: SKIP built without WITH_SSL\n");
    return 77;
}

#else

namespace
{

int g_failed = 0;

void check(bool ok, const std::string& what)
{
    if (!ok) {
        ++g_failed;
        std::printf("ws_lost_test: FAIL %s\n", what.c_str());
    }
}

const std::string kClose1001("\x88\x02\x03\xE9", 4);
const std::string kText("\x81\x02hi", 4);

std::string url_of(const Server& s, const char* scheme = "ws")
{
    return std::string(scheme) + "://127.0.0.1:" + std::to_string(s.port()) + "/";
}

void hold(Conn& c)
{
    std::string b;
    while (!c.stopping() && c.read(b, 100) != Rd::eof) {}
}

// Close with data unread: the peer gets a reset. The client sends "x" for it.
void reset(Conn& c)
{
    c.wait(POLLIN, 3000);
    c.close_now();
}

// What the application hears, in order.
struct Log
{
    std::vector<std::string> events;
    int                      connects{0};

    template <class C>
    void watch(C& client)
    {
        client.on_connect([this] { ++connects; });
        client.on_error([this](std::string_view e) { events.push_back("error " + std::string(e)); });
        client.on_close([this](uint16_t code, std::string_view) { events.push_back("close " + std::to_string(code)); });
    }
    int count(const std::string& prefix) const
    {
        int n = 0;
        for (const auto& e : events)
            n += e.rfind(prefix, 0) == 0;
        return n;
    }
    std::string str() const
    {
        std::string s = "connects " + std::to_string(connects) + ", events:";
        for (const auto& e : events)
            s += " [" + e + "]";
        return s;
    }
};

void test_reset()
{
    for (const bool again : {true, false}) {
        Server srv([](Conn& c, int index) {
            if (ws_handshake(c))
                index == 0 ? reset(c) : hold(c);
        });
        EventLoop loop;
        WsClient  client(loop);
        Log       log;
        log.watch(client);
        client.on_connect([&] {
            if (++log.connects == 1)
                client.send_text("x");
        });
        client.auto_reconnect(again);
        client.connect(url_of(srv));
        run_until(loop, [&] { return log.connects == 2; }, again ? 4000 : 1500);
        const std::string what = std::string("reset, auto-reconnect ") + (again ? "on" : "off");
        check(log.events.size() == 2 && log.count("error ") == 1 && log.events[1] == "close 1006",
              what + ": on_error, then on_close(1006), once each; " + log.str());
        check(log.connects == (again ? 2 : 1)
                  && client.state() == (again ? WsClientState::Connected : WsClientState::Error),
              what + ": " + (again ? "a new connection; " : "Error, no new connection; ") + log.str());
    }
}

// close() in on_error: the application has ended it, on_close stays silent.
void test_reset_closed()
{
    for (const bool again : {true, false}) {
        Server srv([](Conn& c, int) {
            if (ws_handshake(c))
                reset(c);
        });
        EventLoop loop;
        WsClient  client(loop);
        Log       log;
        log.watch(client);
        client.auto_reconnect(again);
        client.on_connect([&] { client.send_text("x"); });
        client.on_error([&](std::string_view) {
            log.events.push_back("error");
            client.close();
        });
        client.connect(url_of(srv));
        settle(loop, 1300);
        check(log.events == std::vector<std::string>{"error"} && srv.accepted() == 1,
              std::string("close() in on_error, auto-reconnect ") + (again ? "on" : "off")
                  + ": no on_close, no new connection; " + log.str());
    }
}

void test_silent()
{
    for (const char* scheme : {"ws", "wss"}) {
        Server srv([](Conn& c, int index) {
            if (index > 0 && ws_handshake(c)) {}
            hold(c);
        });
        const bool tls = std::string(scheme) == "wss";   // silent for good
        EventLoop  loop;
        WsClient   client(loop);
        Log        log;
        log.watch(client);
        client.auto_reconnect(true);
        client.set_handshake_timeout(300ms);
        client.connect(url_of(srv, scheme));
        run_until(loop, [&] { return tls ? log.count("error ") >= 2 : log.connects == 1; }, 4000);
        check(log.count("error opening handshake timeout") == (tls ? 2 : 1) && log.count("close") == 0,
              std::string(scheme) + ", silent server: on_error('opening handshake timeout') per attempt; " + log.str());
        check(srv.accepted() == 2 && (tls || log.connects == 1),
              std::string(scheme) + ", silent server: dialled again, connections " + std::to_string(srv.accepted())
                  + "; " + log.str());
        if (!tls) {
            settle(loop, 500);
            check(client.connected(), "ws, silent server: the deadline ends with the handshake; " + log.str());
        }
    }
    {
        Server    srv([](Conn& c, int) { hold(c); });
        EventLoop loop;
        WsClient  client(loop);
        Log       log;
        log.watch(client);
        client.set_handshake_timeout(300ms);
        client.connect(url_of(srv));
        settle(loop, 1500);
        check(log.events == std::vector<std::string>{"error opening handshake timeout"}
                  && client.state() == WsClientState::Error && srv.accepted() == 1,
              "silent server, auto-reconnect off: on_error once, Error; " + log.str());
    }
}

void test_pong()
{
    Server srv([](Conn& c, int) {
        if (ws_handshake(c))
            hold(c);   // reads the pings, answers none
    });
    EventLoop loop;
    WsClient  client(loop);
    Log       log;
    log.watch(client);
    client.auto_reconnect(true);
    client.set_ping_interval(1s);
    client.connect(url_of(srv));
    run_until(loop, [&] { return log.connects == 2; }, 7000);
    check(log.connects == 2, "no pong: a new connection; " + log.str());
    check(log.events == std::vector<std::string>{"error pong timeout", "close 1006"},
          "no pong: on_error('pong timeout'), then on_close(1006); " + log.str());
}

void test_destroy()
{
    {
        Server srv([](Conn& c, int) {
            if (!ws_handshake(c))
                return;
            c.write(kClose1001 + kText);
            hold(c);
        });
        EventLoop        loop;
        Sealed<WsClient> client("destroyed by on_close (the server's Close)", loop);
        client->auto_reconnect(true);
        client->on_close([&](uint16_t, std::string_view) { client.destroy(); });
        client->connect(url_of(srv));
        run_until(loop, [&] { return client.destroyed(); }, 3000);
        settle(loop, 1300);
        check(client.destroyed(), "the server's Close reached on_close");
        check(srv.accepted() == 1, "destroyed in on_close: no reconnect");
    }
    {
        Server srv([](Conn& c, int) {
            if (ws_handshake(c))
                reset(c);
        });
        EventLoop        loop;
        Sealed<WsClient> client("destroyed by on_error (a reset)", loop);
        int              closes = 0;
        client->auto_reconnect(true);
        client->on_connect([&] { client->send_text("x"); });
        client->on_error([&](std::string_view) { client.destroy(); });
        client->on_close([&](uint16_t, std::string_view) { ++closes; });
        client->connect(url_of(srv));
        run_until(loop, [&] { return client.destroyed(); }, 3000);
        settle(loop, 100);
        check(client.destroyed() && closes == 0, "destroyed in on_error: no on_close after it");
    }
    {
        Server srv([](Conn& c, int) {
            // The 101 and a frame in one write: read by the client together.
            const std::string accept = sha1_base64(read_ws_key(c) + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11");
            c.write("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                    "Sec-WebSocket-Accept: " + accept + "\r\n\r\n" + kText);
            hold(c);
        });
        EventLoop        loop;
        Sealed<WsClient> client("destroyed by on_connect", loop);
        client->on_connect([&] { client.destroy(); });
        client->connect(url_of(srv));
        run_until(loop, [&] { return client.destroyed(); }, 3000);
        settle(loop, 100);
        check(client.destroyed(), "on_connect fired");
    }
}

void test_handler()
{
    Server srv([](Conn& c, int) {
        if (!ws_handshake(c))
            return;
        c.write(kClose1001 + kText);
        hold(c);
    });
    EventLoop loop;
    WsClient  client(loop);
    Log       log;
    int       messages = 0;
    log.watch(client);
    client.auto_reconnect(true);
    client.on_message([&](uint8_t, std::string) { ++messages; });
    client.on_close([&](uint16_t code, std::string_view) {
        log.events.push_back("close " + std::to_string(code));
        client.close();
    });
    client.connect(url_of(srv));
    settle(loop, 1800);
    check(srv.accepted() == 1 && client.state() == WsClientState::Closed
              && log.events == std::vector<std::string>{"close 1001"},
          "close() in on_close: no reconnect, connections " + std::to_string(srv.accepted()) + "; " + log.str());
    check(messages == 0, "a frame behind the server's Close is not delivered");
}

void test_linger()
{
    std::atomic<bool> echoed{false}, ended{false};
    const auto        keeps_tcp = [&](Conn& c, int index) {
        if (!ws_handshake(c))
            return;
        if (index == 0)
            c.write(kClose1001);
        std::string b;
        Rd          r;
        while ((r = c.read(b, 100)) != Rd::eof && !c.stopping()) {}
        if (index == 0) {
            echoed = !b.empty() && static_cast<unsigned char>(b[0]) == 0x88;
            ended  = !c.stopping();
        }
    };
    for (const bool in_handler : {false, true}) {
        echoed = ended = false;
        Server    srv(keeps_tcp);
        EventLoop loop;
        WsClient  client(loop);
        Log       log;
        log.watch(client);
        client.auto_reconnect(true);
        client.set_close_timeout(300ms);
        client.on_close([&](uint16_t code, std::string_view) {
            log.events.push_back("close " + std::to_string(code));
            if (in_handler)
                client.close();
        });
        client.connect(url_of(srv));
        run_until(loop, [&] { return !log.events.empty(); }, 2000);
        if (!in_handler)
            client.close();
        run_until(loop, [&] { return ended.load(); }, 2000);
        const std::string what = std::string("close() ") + (in_handler ? "in on_close" : "before the reconnect");
        check(ended, what + ": the TCP connection the server keeps is ended");
        check(echoed, what + ": the echo of the server's Close was sent");
        check(log.events == std::vector<std::string>{"close 1001"} && srv.accepted() == 1,
              what + ": nothing more reported, no new connection; " + log.str());
    }
    for (const bool again : {true, false}) {
        Server    srv(keeps_tcp);
        EventLoop loop;
        WsClient  client(loop);
        Log       log;
        log.watch(client);
        client.auto_reconnect(again);
        client.connect(url_of(srv));
        run_until(loop, [&] { return log.count("close") == 1; }, 2000);
        if (!again)
            client.connect(url_of(srv));
        run_until(loop, [&] { return log.connects == 2; }, 1900);
        check(log.connects == 2 && log.events == std::vector<std::string>{"close 1001"},
              std::string(again ? "the reconnect" : "connect()")
                  + " after a Close whose TCP connection stays: connected at the first attempt; " + log.str());
    }
}

template <class Client>
void requests_of(const std::string& name)
{
    Server srv([](Conn& c, int) {
        if (!ws_handshake(c))
            return;
        c.wait(POLLIN, 3000);
        c.write(kClose1001);
        hold(c);
    });
    EventLoop loop;
    Client    client(loop);
    Log       log;
    int       answers = 0;
    log.watch(client);
    client.auto_reconnect(true);
    client.on_connect([&] {
        WsMessage m;
        m.id     = "r1";
        m.action = "ask";
        client.send(m, [&](const WsMessage&) { ++answers; }, 500ms);
    });
    client.connect(url_of(srv));
    run_until(loop, [&] { return log.count("close") == 1; }, 2000);
    client.close();
    settle(loop, 900);
    check(log.events == std::vector<std::string>{"close 1001"} && answers == 0,
          name + ": close() with a request unanswered: no 'response timeout'; " + log.str());
}

void test_requests()
{
    requests_of<WsClient>("WsClient");
    requests_of<WsMessageClient>("WsMessageClient");
}

} // namespace

int main(int argc, char** argv)
{
    ::signal(SIGPIPE, SIG_IGN);
    {
        Server probe([](Conn&, int) {});
        if (!probe.ok()) {
            std::printf("ws_lost_test: SKIP no listener on 127.0.0.1\n");
            return 77;
        }
    }

    const std::string only = argc > 1 ? argv[1] : "";
    bool              ran  = false;
    const auto        run  = [&](const char* name, void (*fn)()) {
        if (only.empty() || only == name) {
            ran = true;
            fn();
        }
    };
    run("reset", test_reset);
    run("reset", test_reset_closed);
    run("silent", test_silent);
    run("pong", test_pong);
    run("destroy", test_destroy);
    run("handler", test_handler);
    run("linger", test_linger);
    run("requests", test_requests);
    if (!ran) {
        std::printf("ws_lost_test: no case '%s'\n", only.c_str());
        return 2;
    }

    std::printf("ws_lost_test: %s\n", g_failed == 0 ? "PASS" : "FAIL");
    return g_failed == 0 ? 0 : 1;
}

#endif // WITH_SSL
