// curl_single_send_test — how many times one CurlClient request reaches the
// server, in this process, against a server of its own on 127.0.0.1.
//
// The client first makes 1 or 2 idle kept-alive connections (parallel GETs the
// server answers together; a second round opens no new connection, so they are
// kept). The server then reads a request for /drop and closes its connection
// without an answer:
//   1. POST, PUT, PATCH, DELETE (with and without a body) and "post" arrive
//      once, over a new connection, and on_fail is called once;
//   2. the same requests, answered, succeed after a GET to the same address;
//   3. GET (also an empty method) goes over a kept connection;
//   4. a body large enough for libcurl to ask "Expect: 100-continue", and a
//      caller's own Expect header: the header is not sent, so no 417 answer
//      can make libcurl start again on a kept connection;
//   5. HTTP/2 (with WITH_SSL and a libcurl that speaks it): a GET started while
//      a POST waits for its answer does not join the POST's connection, and the
//      POST arrives once when that connection is closed;
//   6. every header given to a request is on the wire. When libcurl cannot
//      allocate one of them (curl_slist_append is wrapped at link time, see
//      CMakeLists.txt), nothing is sent and on_fail is called once;
//   7. no header list is left allocated, by a request destroyed with its client
//      either.
//
// Usage: curl_single_send_test (exit 77 — skipped — without a loopback listener)

#include "net_test_util.hpp"

#ifdef WITH_CURL
#include "apostol/curl_client.hpp"
#endif

#include <signal.h>

#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <vector>

#ifndef WITH_CURL

int main()
{
    std::printf("curl_single_send_test: SKIP built without libcurl\n");
    return 77;
}

#else

using namespace apostol;
using namespace nettest;

namespace
{

int g_failed = 0;

void check(bool ok, const std::string& what)
{
    if (!ok) {
        ++g_failed;
        std::printf("curl_single_send_test: FAIL %s\n", what.c_str());
    }
}

// The header line curl_slist_append refuses, and the entries not freed yet.
std::string g_refuse;
int         g_entries = 0;

const std::string kBody = R"({"amount":1})";

std::string lower(std::string s)
{
    for (auto& ch : s)
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return s;
}

// /together  answered once `together` requests for it are waiting
// /drop      read whole, then the connection is closed without an answer
// any other  200 with "<method> <body length>"
class Peer
{
public:
    explicit Peer(int together)
        : together_(together), server_([this](Conn& c, int) { serve(c); })
    {}

    bool        ok() const { return server_.ok(); }
    int         accepted() const { return server_.accepted(); }
    std::string url(const std::string& path) const
    {
        return "http://127.0.0.1:" + std::to_string(server_.port()) + path;
    }
    int         expects() const { return expects_.load(); }
    // The head of the last request read, and how many were read.
    std::string head() const
    {
        std::lock_guard<std::mutex> g(mu_);
        return head_;
    }
    int         requests() const { return requests_.load(); }
    // "<method> <body length>" of every request for /drop
    std::vector<std::string> dropped() const
    {
        std::lock_guard<std::mutex> g(mu_);
        return dropped_;
    }

private:
    void serve(Conn& c)
    {
        std::string in;
        for (;;) {
            if (!read_until(c, in, "\r\n\r\n", 10000))
                return;
            const auto        head_end = in.find("\r\n\r\n") + 4;
            const auto        sp1      = in.find(' ');
            const auto        sp2      = in.find(' ', sp1 + 1);
            const std::string method   = in.substr(0, sp1);
            const std::string path     = in.substr(sp1 + 1, sp2 - sp1 - 1);

            {
                std::lock_guard<std::mutex> g(mu_);
                head_ = in.substr(0, head_end);
            }
            ++requests_;

            std::size_t       length = 0;
            const std::string name   = "\r\nContent-Length:";
            const auto        p      = in.find(name);
            if (p != std::string::npos && p < head_end)
                length = std::strtoul(in.c_str() + p + name.size(), nullptr, 10);
            // A server that takes no expectation: libcurl sends the request again.
            if (lower(in.substr(0, head_end)).find("\r\nexpect:") != std::string::npos) {
                ++expects_;
                in.clear();
                c.write("HTTP/1.1 417 Expectation Failed\r\nContent-Length: 0\r\n\r\n");
                continue;
            }
            while (in.size() - head_end < length && c.read(in, 3000) == Rd::data) {
            }
            const std::string seen = method + " " + std::to_string(in.size() - head_end);
            in.clear();

            if (path == "/drop") {
                {
                    std::lock_guard<std::mutex> g(mu_);
                    dropped_.push_back(seen);
                }
                c.close_now();
                return;
            }
            if (path == "/together") {
                const int round = arrived_.fetch_add(1) / together_ + 1;
                while (arrived_.load() < round * together_ && !c.stopping())
                    std::this_thread::sleep_for(2ms);
            }
            c.write("HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(seen.size()) + "\r\n\r\n"
                    + (method == "HEAD" ? std::string() : seen));
        }
    }

    const int                together_;
    std::atomic<int>         arrived_{0};
    std::atomic<int>         expects_{0};
    std::atomic<int>         requests_{0};
    std::string              head_;
    mutable std::mutex       mu_;
    std::vector<std::string> dropped_;
    Server                   server_;
};

struct Result
{
    int         done{0};
    int         failed{0};
    int         status{0};
    std::string body;
};

void send(CurlClient& c, const std::string& url, const std::string& method, const std::string& body, Result& r,
          std::vector<std::pair<std::string, std::string>> headers = {{"Content-Type", "application/json"}})
{
    c.perform(url, method, body, headers,
              [&r](CurlResponse resp) {
                  ++r.done;
                  r.status = resp.status_code;
                  r.body   = resp.body;
              },
              [&r](int, std::string_view) { ++r.failed; });
}

// Leave `kept` idle connections in the client's pool; false when it cannot be
// shown that they are there.
bool keep(EventLoop& loop, CurlClient& c, const Peer& peer, int kept)
{
    for (int round = 0; round < 2; ++round) {
        Result r;
        for (int i = 0; i < kept; ++i)
            c.get(peer.url("/together"), {}, [&r](CurlResponse) { ++r.done; },
                  [&r](int, std::string_view) { ++r.failed; });
        if (!run_until(loop, [&] { return r.done + r.failed == kept; }, 5000) || r.failed)
            return false;
    }
    return peer.accepted() == kept;
}

struct Case
{
    const char* method;
    bool        with_body;
};

std::string name_of(const Case& k, int kept)
{
    return std::string(k.method) + (k.with_body ? " with a body" : " without a body") + ", "
         + std::to_string(kept) + " kept";
}

void dropped_once(const Case& k, int kept)
{
    const std::string label = name_of(k, kept) + ", closed without an answer";
    Peer       peer(kept);
    EventLoop  loop;
    CurlClient c(loop);
    if (!keep(loop, c, peer, kept)) {
        check(false, label + ": the connections were not kept");
        return;
    }

    const std::string body = k.with_body ? kBody : std::string();
    Result r;
    send(c, peer.url("/drop"), k.method, body, r);
    run_until(loop, [&] { return r.done + r.failed > 0; }, 6000);
    settle(loop, 50);

    const auto seen = peer.dropped();
    const auto want = std::string(k.method) + " " + std::to_string(body.size());
    check(seen.size() == 1 && seen.front() == want,
          label + ": sent " + std::to_string(seen.size()) + " times, wanted '" + want + "' once");
    check(r.failed == 1 && r.done == 0,
          label + ": on_fail called " + std::to_string(r.failed) + " times, on_done " + std::to_string(r.done));
    check(peer.accepted() == kept + 1,
          label + ": " + std::to_string(peer.accepted() - kept) + " new connections, wanted 1");
}

// `added` — how many connections the request opens beside the kept one.
void answered(const Case& k, const std::string& want, int added)
{
    const std::string label = name_of(k, 1) + ", answered";
    Peer       peer(1);
    EventLoop  loop;
    CurlClient c(loop);
    if (!keep(loop, c, peer, 1)) {
        check(false, label + ": the connection was not kept");
        return;
    }

    Result r;
    send(c, peer.url("/echo"), k.method, k.with_body ? kBody : std::string(), r);
    run_until(loop, [&] { return r.done + r.failed > 0; }, 6000);
    check(r.done == 1 && r.failed == 0 && r.status == 200 && r.body == want,
          label + ": status " + std::to_string(r.status) + ", body '" + r.body + "', wanted '" + want + "'");
    check(peer.accepted() == 1 + added,
          label + ": " + std::to_string(peer.accepted() - 1) + " new connections, wanted " + std::to_string(added));
}

void no_expectation(const char* method, const std::string& body,
                    const std::vector<std::pair<std::string, std::string>>& headers)
{
    const std::string label = std::string(method) + ", " + std::to_string(body.size()) + " bytes, "
                            + std::to_string(headers.size()) + " headers, 417 to an Expect";
    Peer       peer(2);
    EventLoop  loop;
    CurlClient c(loop);
    if (!keep(loop, c, peer, 2)) {
        check(false, label + ": the connections were not kept");
        return;
    }

    Result r;
    send(c, peer.url("/drop"), method, body, r, headers);
    run_until(loop, [&] { return r.done + r.failed > 0; }, 6000);
    settle(loop, 50);
    check(peer.expects() == 0 && peer.dropped().size() == 1 && r.failed == 1 && r.done == 0,
          label + ": Expect sent " + std::to_string(peer.expects()) + " times, the body "
              + std::to_string(peer.dropped().size()) + " times, on_fail " + std::to_string(r.failed));
}

const std::vector<std::pair<std::string, std::string>> kHeaders = {
    {"Content-Type", "application/json"}, {"Idempotency-Key", "marker"}, {"X-Other", "1"}};

// Every header arrives, each once.
void all_headers(const char* method)
{
    g_entries = 0;
    Peer peer(1);
    Result r;
    {
        EventLoop  loop;
        CurlClient c(loop);
        send(c, peer.url("/echo"), method, kBody, r, kHeaders);
        run_until(loop, [&] { return r.done + r.failed > 0; }, 6000);
    }
    const std::string label = std::string(method) + " with headers";
    check(r.done == 1 && r.failed == 0 && r.status == 200, label + ": status " + std::to_string(r.status));
    const std::string head = peer.head();
    for (const auto& [k, v] : kHeaders) {
        const std::string line = "\r\n" + k + ": " + v + "\r\n";
        const auto        at   = head.find(line);
        check(at != std::string::npos && head.find(line, at + 1) == std::string::npos,
              label + ": '" + k + "' is not there once");
    }
    check(g_entries == 0, label + ": " + std::to_string(g_entries) + " header entries left");
}

// libcurl has no memory for the header `line`.
void header_refused(const char* method, const std::string& line)
{
    const std::string label = std::string(method) + ", '" + line + "' not allocated";
    g_entries = 0;
    Peer   peer(1);
    Result r;
    {
        EventLoop  loop;
        CurlClient c(loop);
        g_refuse = line;
        send(c, peer.url("/echo"), method, kBody, r, kHeaders);
        g_refuse.clear();
        run_until(loop, [&] { return r.done + r.failed > 0; }, 3000);
        settle(loop, 100);
        check(peer.requests() == 0, label + ": sent " + std::to_string(peer.requests()) + " times");
        check(r.failed == 1 && r.done == 0,
              label + ": on_fail called " + std::to_string(r.failed) + " times, on_done " + std::to_string(r.done));

        // The client stays usable.
        Result next;
        send(c, peer.url("/echo"), method, kBody, next, kHeaders);
        run_until(loop, [&] { return next.done + next.failed > 0; }, 6000);
        check(next.done == 1 && next.status == 200, label + ": the next request did not succeed");
    }
    check(g_entries == 0, label + ": " + std::to_string(g_entries) + " header entries left");
}

// The client goes right after the request was started.
void destroyed_with_client()
{
    g_entries = 0;
    Peer   peer(1);
    Result r;
    {
        EventLoop  loop;
        CurlClient c(loop);
        send(c, peer.url("/echo"), "POST", kBody, r, kHeaders);
    }
    check(r.done + r.failed == 0, "POST, client destroyed: a callback was called");
    check(g_entries == 0, "POST, client destroyed: " + std::to_string(g_entries) + " header entries left");
}

#ifdef WITH_SSL
// An HTTP/2 server as far as the case needs one: it reads frames and counts
// the HEADERS — one per request — without decoding them, and answers nothing.
// The first connection is closed 200 ms after the second request, wherever
// that one came.
class H2Peer
{
public:
    H2Peer() : id_("DNS:localhost"), server_([this](Conn& c, int index) { serve(c, index); })
    {
        SSL_CTX_set_alpn_select_cb(id_.ctx(), [](SSL*, const unsigned char** out, unsigned char* outlen,
                                                 const unsigned char* in, unsigned int inlen, void*) {
            static const unsigned char h2[] = "\x02h2";
            unsigned char* chosen = nullptr;
            if (SSL_select_next_proto(&chosen, outlen, h2, 3, in, inlen) != OPENSSL_NPN_NEGOTIATED)
                return SSL_TLSEXT_ERR_ALERT_FATAL;
            *out = chosen;
            return SSL_TLSEXT_ERR_OK;
        }, nullptr);
    }

    const std::string& pem() const { return id_.pem(); }
    std::string url() const { return "https://localhost:" + std::to_string(server_.port()) + "/"; }
    int         requests() const { return requests_.load(); }
    int         on_first() const { return on_first_.load(); }

private:
    void serve(Conn& c, int index)
    {
        if (!c.start_tls(id_.ctx()))
            return;
        c.write(std::string("\0\0\0\4\0\0\0\0\0", 9));   // an empty SETTINGS
        std::string in;
        std::size_t at    = 24;                          // past the client's preface
        int         waited = 0;
        while (!c.stopping()) {
            const auto rd = c.read(in, 20);
            if (rd == Rd::eof)
                return;
            while (in.size() >= at + 9) {
                auto byte = [&](std::size_t i) { return static_cast<std::size_t>(static_cast<unsigned char>(in[at + i])); };
                if (byte(3) == 1) {                      // HEADERS
                    if (index == 0)
                        ++on_first_;
                    ++requests_;
                }
                at += 9 + (byte(0) << 16 | byte(1) << 8 | byte(2));
            }
            if (index == 0 && requests_.load() >= 2 && rd == Rd::timeout && ++waited == 10) {
                c.close_now();
                return;
            }
        }
    }

    Identity         id_;
    std::atomic<int> requests_{0};
    std::atomic<int> on_first_{0};
    Server           server_;
};

void not_joined()
{
    if (!(curl_version_info(CURLVERSION_NOW)->features & CURL_VERSION_HTTP2)) {
        std::printf("curl_single_send_test: HTTP/2 case left out, libcurl has no HTTP/2\n");
        return;
    }
    const std::string label = "HTTP/2 POST with a GET beside it, closed without an answer";
    H2Peer     peer;
    Trust      trust(peer.pem());
    EventLoop  loop;
    CurlClient c(loop);
    c.set_ca_file(std::getenv("SSL_CERT_FILE"));

    Result post, get;
    send(c, peer.url(), "POST", kBody, post);
    if (!run_until(loop, [&] { return peer.requests() == 1; }, 5000)) {
        check(false, label + ": the POST did not arrive");
        return;
    }
    send(c, peer.url(), "GET", {}, get);
    run_until(loop, [&] { return post.done + post.failed > 0; }, 4000);
    settle(loop, 300);

    check(peer.on_first() == 1, label + ": the GET joined the connection of the POST");
    check(peer.requests() == 2, label + ": " + std::to_string(peer.requests()) + " requests arrived, wanted 2");
    check(post.failed == 1 && post.done == 0,
          label + ": on_fail called " + std::to_string(post.failed) + " times, on_done " + std::to_string(post.done));
}
#endif // WITH_SSL

} // namespace

// The linker sends the library's calls here (-Wl,--wrap).
extern "C" {
curl_slist* __real_curl_slist_append(curl_slist* list, const char* line);
void        __real_curl_slist_free_all(curl_slist* list);

curl_slist* __wrap_curl_slist_append(curl_slist* list, const char* line)
{
    if (!g_refuse.empty() && g_refuse == line)
        return nullptr;
    curl_slist* grown = __real_curl_slist_append(list, line);
    if (grown)
        ++g_entries;
    return grown;
}

void __wrap_curl_slist_free_all(curl_slist* list)
{
    for (const curl_slist* e = list; e; e = e->next)
        --g_entries;
    __real_curl_slist_free_all(list);
}
}

int main()
{
    ::signal(SIGPIPE, SIG_IGN);
    if (!Peer(1).ok()) {
        std::printf("curl_single_send_test: SKIP no listener on 127.0.0.1\n");
        return 77;
    }

    const Case kOnce[] = {
        {"POST", true}, {"POST", false}, {"PUT", true}, {"PATCH", true},
        {"DELETE", true}, {"DELETE", false}, {"post", true},
    };
    for (const auto& k : kOnce) {
        for (int kept : {1, 2})
            dropped_once(k, kept);
        answered(k, std::string(k.method) + (k.with_body ? " " + std::to_string(kBody.size()) : " 0"), 1);
    }

    answered({"GET", false}, "GET 0", 0);
    answered({"", false}, "GET 0", 0);

    const std::string large(2 * 1024 * 1024, 'x');
    no_expectation("POST", large, {});
    no_expectation("PUT", large, {{"Content-Type", "text/plain"}});
    no_expectation("POST", kBody, {{"expect", "100-continue"}, {"X-Other", "1"}});

    for (const char* method : {"POST", "GET"}) {
        all_headers(method);
        header_refused(method, "Content-Type: application/json");
        header_refused(method, "Idempotency-Key: marker");
        header_refused(method, "X-Other: 1");
    }
    header_refused("POST", "Expect:");
    destroyed_with_client();

#ifdef WITH_SSL
    not_joined();
#endif

    std::printf("curl_single_send_test: %s\n", g_failed == 0 ? "PASS" : "FAIL");
    return g_failed == 0 ? 0 : 1;
}

#endif // WITH_CURL
