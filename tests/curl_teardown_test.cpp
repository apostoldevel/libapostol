// curl_teardown_test — destroying a CurlClient while libcurl still holds
// something: the process must not end, and no callback of the client may
// reach the loop from inside curl_multi_cleanup.
//
// Each case runs in a child process of its own (an exception through
// libcurl's frames ends the process with SIGABRT) and drives a CurlClient on
// an EventLoop, then destroys the client in one of these states:
//   idle         no request was ever made;
//   pooled       a request finished, its keep-alive connection sits in the pool;
//   pooled_tls   the same over TLS: curl_multi_cleanup sends close_notify and
//                reports the socket through the socket callback to wait on it;
//   in_flight    the server read the request and never answers;
//   resolving    the client is destroyed while a name is being resolved;
//   connecting   a connection is in progress to a port that never accepts.
// Each with the loop running on, with the loop destroyed right after the
// client, and with the loop's epoll descriptor already closed (see run_case).
// And a request started on a loop that cannot arm a timer does not throw
// through curl_multi_add_handle().
// A request that has not completed releases its callbacks with the client.
// A case passes when the child exits 0.
//
// Usage: curl_teardown_test (exit 77 — skipped — without a loopback listener)

#include "net_test_util.hpp"

#ifdef WITH_CURL
#include "apostol/curl_client.hpp"
#endif

#include <dirent.h>
#include <fcntl.h>
#include <sys/wait.h>

#include <cstdio>
#include <cstring>
#include <functional>
#include <string>

using namespace apostol;
using namespace nettest;

namespace
{

int g_failed = 0;

#ifdef WITH_CURL

// Answers every request on a connection with a small keep-alive response.
void keep_alive(Conn& c, int)
{
    std::string in;
    while (!c.stopping()) {
        const auto r = c.read(in, 200);
        if (r == Rd::eof)
            return;
        auto end = in.find("\r\n\r\n");
        while (end != std::string::npos) {
            in.erase(0, end + 4);
            if (!c.write("HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: keep-alive\r\n\r\nok"))
                return;
            end = in.find("\r\n\r\n");
        }
    }
}

// Reads the request and says nothing until the server stops.
void silent(Conn& c, int)
{
    std::string in;
    while (!c.stopping() && c.read(in, 200) != Rd::eof) {
    }
}

// Held by the callbacks of request(): a request that ends with its client
// lets go of what they hold.
const auto g_held = std::make_shared<int>(0);

void request(CurlClient& client, const std::string& url, bool& done)
{
    client.get(url, {}, [&done, held = g_held](CurlResponse) { done = true; },
               [&done, held = g_held](int, std::string_view) { done = true; });
}

// A request that must succeed: the connection it leaves in the pool is the
// point of the case. A failure ends the child with exit 2.
void pool_one(EventLoop& loop, CurlClient& client, const std::string& url, const std::string& ca = {})
{
    if (!ca.empty())
        client.set_ca_file(ca);
    bool done = false, ok = false;
    std::string why;
    client.get(url, {}, [&](CurlResponse r) { done = true; ok = r.status_code == 200; },
               [&](int, std::string_view e) { done = true; why = e; });
    run_until(loop, [&] { return done; }, 10000);
    if (!ok) {
        std::printf("curl_teardown_test: request to %s did not succeed: %s\n", url.c_str(),
                    done ? why.c_str() : "no answer");
        std::fflush(stdout);
        ::_exit(2);
    }
}

// Turns every epoll instance of this process into a descriptor that is not
// one — the state a destroyed EventLoop leaves behind: epoll_ctl() on it
// fails. /dev/null takes the number instead of closing it, so no socket
// opened afterwards gets it and the loop's own close() later hits nothing
// else. Only ever called in a child.
void close_epoll()
{
    DIR* dir = ::opendir("/proc/self/fd");
    if (!dir)
        return;
    std::vector<int> fds;
    while (dirent* e = ::readdir(dir)) {
        char link[300], target[256];
        std::snprintf(link, sizeof link, "/proc/self/fd/%s", e->d_name);
        const ssize_t n = ::readlink(link, target, sizeof target - 1);
        if (n > 0) {
            target[n] = '\0';
            if (std::strstr(target, "eventpoll"))
                fds.push_back(std::atoi(e->d_name));
        }
    }
    ::closedir(dir);
    const int null_fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
    for (int fd : fds)
        ::dup2(null_fd, fd);
    if (null_fd >= 0)
        ::close(null_fd);
}

// Runs `body` in a child; true when it exited 0.
bool in_child(const char* name, const std::function<void()>& body)
{
    std::fflush(stdout);
    const pid_t pid = ::fork();
    if (pid < 0) {
        std::printf("curl_teardown_test: FAIL %s: fork: %s\n", name, std::strerror(errno));
        return false;
    }
    if (pid == 0) {
        ::alarm(20);
        body();
        std::fflush(stdout);
        ::_exit(0);
    }
    int status = 0;
    ::waitpid(pid, &status, 0);
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
        return true;
    if (WIFSIGNALED(status))
        std::printf("curl_teardown_test: FAIL %s: child ended by signal %d\n", name, WTERMSIG(status));
    else
        std::printf("curl_teardown_test: FAIL %s: child exit %d\n", name, WEXITSTATUS(status));
    return false;
}

enum class End { loop_runs, loop_after, epoll_closed };

// One case: `start` makes the client busy, then the client is destroyed
//   loop_runs     with the loop alive, which then runs on for a while;
//   loop_after    with the loop alive, destroyed right after the client;
//   epoll_closed  after the loop's epoll descriptor was closed — the order of
//                 a process whose modules outlive its loop.
void run_case(const char* name, const std::function<void(EventLoop&, CurlClient&)>& start)
{
    for (const End end : {End::loop_runs, End::loop_after, End::epoll_closed}) {
        const std::string full = std::string(name)
            + (end == End::loop_runs ? "" : end == End::loop_after ? " (loop after)" : " (epoll closed)");
        const bool ok = in_child(full.c_str(), [&] {
            auto loop   = std::make_unique<EventLoop>();
            auto client = std::make_unique<CurlClient>(*loop);
            start(*loop, *client);
            if (end == End::epoll_closed)
                close_epoll();
            client.reset();
            if (g_held.use_count() != 1) {
                std::printf("curl_teardown_test: %s: the callbacks were not released\n", full.c_str());
                std::fflush(stdout);
                ::_exit(4);
            }
            if (end == End::loop_runs)
                settle(*loop, 50);   // a timer the client left behind would fire here
            loop.reset();
        });
        if (!ok)
            ++g_failed;
        else
            std::printf("curl_teardown_test: ok %s\n", full.c_str());
    }
}

#endif // WITH_CURL

} // namespace

int main()
{
#ifndef WITH_CURL
    std::printf("curl_teardown_test: built without WITH_CURL — skipped\n");
    return 77;
#else
    ::signal(SIGPIPE, SIG_IGN);

    Server pool_server(keep_alive);
    Server mute_server(silent);
    if (!pool_server.ok() || !mute_server.ok()) {
        std::printf("curl_teardown_test: no loopback listener — skipped\n");
        return 77;
    }
    const std::string pool_url = "http://127.0.0.1:" + std::to_string(pool_server.port()) + "/";
    const std::string mute_url = "http://127.0.0.1:" + std::to_string(mute_server.port()) + "/";

    run_case("idle", [](EventLoop& loop, CurlClient&) { settle(loop, 20); });

    run_case("pooled", [&](EventLoop& loop, CurlClient& client) { pool_one(loop, client, pool_url); });

#ifdef WITH_SSL
    // A pooled TLS connection: curl_multi_cleanup sends close_notify and
    // waits on the socket for the peer's — through the socket callback.
    // libcurl reads no trust store from the environment: the certificate goes
    // to the client by set_ca_file().
    const Identity id("IP:127.0.0.1");
    char ca[] = "./apostol_curl_ca_XXXXXX";
    const int ca_fd = ::mkstemp(ca);
    if (ca_fd < 0 || ::write(ca_fd, id.pem().data(), id.pem().size()) != static_cast<ssize_t>(id.pem().size())) {
        std::printf("curl_teardown_test: FAIL cannot write the CA file\n");
        ::unlink(ca);
        return 1;
    }
    ::close(ca_fd);
    Server tls_server([&id](Conn& c, int i) {
        if (c.start_tls(id.ctx()))
            keep_alive(c, i);
    });
    const std::string tls_url = "https://127.0.0.1:" + std::to_string(tls_server.port()) + "/";
    const std::string ca_file = ca;
    run_case("pooled_tls", [&](EventLoop& loop, CurlClient& client) { pool_one(loop, client, tls_url, ca_file); });
    ::unlink(ca);
#endif

    run_case("in_flight", [&](EventLoop& loop, CurlClient& client) {
        bool done = false;
        request(client, mute_url, done);
        settle(loop, 200);
    });

    run_case("resolving", [](EventLoop& loop, CurlClient& client) {
        bool done = false;
        request(client, "http://teardown-probe.invalid/", done);
        settle(loop, 1);
    });

    run_case("connecting", [](EventLoop& loop, CurlClient& client) {
        bool done = false;
        // TEST-NET-1: nothing answers, the connect stays in progress.
        request(client, "http://192.0.2.1:81/", done);
        settle(loop, 50);
    });

    // A request started when the loop can no longer arm a timer (its epoll
    // descriptor is closed): libcurl asks for the kick-off timer from inside
    // curl_multi_add_handle(). No exception through it: the process goes on,
    // the request does not complete.
    {
        const bool ok = in_child("start on a closed loop", [&] {
            auto loop   = std::make_unique<EventLoop>();
            auto client = std::make_unique<CurlClient>(*loop);
            close_epoll();
            bool done = false;
            client->get(pool_url, {}, [&](CurlResponse) { done = true; }, [](int, std::string_view) {});
            client.reset();
            loop.reset();
            if (done) {
                std::printf("curl_teardown_test: start on a closed loop: completed without a loop\n");
                std::fflush(stdout);
                ::_exit(3);
            }
        });
        if (!ok)
            ++g_failed;
        else
            std::printf("curl_teardown_test: ok start on a closed loop\n");
    }

    if (g_failed) {
        std::printf("curl_teardown_test: %d failure(s)\n", g_failed);
        return 1;
    }
    std::printf("curl_teardown_test: all passed\n");
    return 0;
#endif
}
