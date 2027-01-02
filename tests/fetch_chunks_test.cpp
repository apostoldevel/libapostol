// fetch_chunks_test — ChunkHandler of FetchClient::request(), in this process,
// against a server of its own on 127.0.0.1.
//
// Curl backend:
//   1. three parts sent with pauses: each reaches the handler before the next
//      one is sent, with status 200; joined, they are the body of on_done;
//   2. a 400 with a body: the handler gets it with status 400;
//   3. a handler that throws: the request fails, on_done is not called, and the
//      client serves the next request;
//   4. no handler: the body as before.
// Http backend: the handler is not called, on_done gets the whole body.
//
// Usage: fetch_chunks_test (exit 77 — skipped — without a loopback listener)

#include "net_test_util.hpp"

#include "apostol/fetch_client.hpp"

#include <signal.h>

#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace apostol;
using namespace nettest;

namespace
{

int g_failed = 0;

void check(bool ok, const std::string& what)
{
    if (!ok) {
        ++g_failed;
        std::printf("fetch_chunks_test: FAIL %s\n", what.c_str());
    }
}

using Clock = std::chrono::steady_clock;

struct Result
{
    bool        done{false};
    bool        failed{false};
    int         status{0};
    std::string body;
    std::vector<std::pair<int, std::string>> chunks;
    std::vector<Clock::time_point>           at;
    Clock::time_point                        done_at;

    std::string joined() const
    {
        std::string s;
        for (const auto& c : chunks)
            s += c.second;
        return s;
    }
};

enum class Hook { take, raise, none };

Result run(FetchClient& client, EventLoop& loop, const std::string& url, Hook hook)
{
    Result r;
    FetchClient::ChunkHandler on_chunk;
    if (hook == Hook::take)
        on_chunk = [&r](int status, std::string_view chunk) {
            r.chunks.emplace_back(status, chunk);
            r.at.push_back(Clock::now());
        };
    else if (hook == Hook::raise)
        on_chunk = [](int, std::string_view) { throw std::runtime_error("no"); };

    client.request("GET", url, "", {},
        [&r](FetchResponse resp) {
            r.done    = true;
            r.status  = resp.status_code;
            r.body    = std::move(resp.body);
            r.done_at = Clock::now();
        },
        [&r](std::string_view) { r.failed = true; },
        std::move(on_chunk));
    run_until(loop, [&r] { return r.done || r.failed; }, 8000);
    return r;
}

} // namespace

int main()
{
    ::signal(SIGPIPE, SIG_IGN);

    Server server([](Conn& c, int) {
        std::string req;
        if (!read_until(c, req, "\r\n\r\n"))
            return;
        if (req.rfind("GET /bad", 0) == 0) {
            c.write("HTTP/1.1 400 Bad Request\r\nContent-Length: 3\r\nConnection: close\r\n\r\nbad");
            c.close_now();
            return;
        }
        c.write("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n");
        for (const char* part : {"3\r\none\r\n", "3\r\ntwo\r\n", "5\r\nthree\r\n"}) {
            c.write(part);
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
        }
        c.write("0\r\n\r\n");
        c.close_now();
    });
    if (!server.ok())
        return 77;
    const std::string base = "http://127.0.0.1:" + std::to_string(server.port());

    EventLoop loop;

#ifdef WITH_CURL
    {
        FetchClient client(loop, FetchClient::Backend::curl);

        const auto r = run(client, loop, base + "/stream", Hook::take);
        check(r.done && r.status == 200 && r.body == "onetwothree", "stream: the whole body in on_done, got '" + r.body + "'");
        check(r.chunks.size() == 3 && r.joined() == r.body, "stream: three pieces that join to the body, got "
                                                                + std::to_string(r.chunks.size()));
        for (const auto& c : r.chunks)
            check(c.first == 200, "stream: a piece with status " + std::to_string(c.first));
        check(!r.at.empty() && r.done_at - r.at.front() > std::chrono::milliseconds(500),
              "stream: the first piece long before the end");

        const auto bad = run(client, loop, base + "/bad", Hook::take);
        check(bad.done && bad.status == 400 && bad.body == "bad", "400: delivered");
        check(bad.joined() == "bad" && bad.chunks.front().first == 400, "400: the piece carries the status");

        const auto thrown = run(client, loop, base + "/stream", Hook::raise);
        check(thrown.failed && !thrown.done, "a handler that throws fails the request");

        const auto plain = run(client, loop, base + "/stream", Hook::none);
        check(plain.done && plain.body == "onetwothree", "no handler, after a failed one: the body as before");
    }
#endif
    {
        FetchClient client(loop, FetchClient::Backend::http);
        const auto r = run(client, loop, base + "/stream", Hook::take);
        check(r.done && r.body == "onetwothree", "HttpClient: the whole body");
        check(r.chunks.empty(), "HttpClient: the handler is not called");
    }

    if (g_failed == 0)
        std::printf("fetch_chunks_test: PASS\n");
    return g_failed == 0 ? 0 : 1;
}
