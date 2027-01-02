#pragma once

#ifdef WITH_CURL

#include "apostol/event_loop.hpp"

#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <curl/curl.h>

namespace apostol
{

// ─── CurlResponse ───────────────────────────────────────────────────────────

struct CurlResponse
{
    int         status_code{0};
    std::string body;
    std::vector<std::pair<std::string, std::string>> headers;
};

// ─── CurlClient ─────────────────────────────────────────────────────────────
//
// Async libcurl multi wrapper integrated with EventLoop.
// Replaces v1 CCURLClient (delphi/CURL.hpp).
//
// Usage:
//   CurlClient curl(loop);
//   curl.get("https://example.com", {},
//       [](CurlResponse resp) { /* success */ },
//       [](int code, std::string_view err) { /* fail */ });
//
class CurlClient
{
public:
    using DoneHandler  = std::function<void(CurlResponse)>;
    using FailHandler  = std::function<void(int curl_code, std::string_view error)>;
    using WriteHandler = std::function<void(std::string_view chunk)>;
    using ChunkHandler = std::function<void(int status_code, std::string_view chunk)>;

    explicit CurlClient(EventLoop& loop);
    ~CurlClient();

    CurlClient(const CurlClient&) = delete;
    CurlClient& operator=(const CurlClient&) = delete;

    /// Perform an async HTTP request.
    ///
    /// @p on_write and @p on_chunk are given the body as it arrives, after
    /// content decoding, cut wherever the network cut it; @p on_chunk also gets
    /// the status of the response the piece belongs to. The whole body is still
    /// collected and given to @p on_done. Both are called from inside libcurl:
    /// they may only take the bytes — no request on this client, which must
    /// not be destroyed there either; one that throws ends the transfer
    /// (@p on_fail).
    void perform(std::string_view url,
                 std::string_view method,
                 std::string_view content,
                 const std::vector<std::pair<std::string, std::string>>& headers,
                 DoneHandler on_done,
                 FailHandler on_fail,
                 WriteHandler on_write = {},
                 ChunkHandler on_chunk = {});

    /// Convenience: async GET.
    void get(std::string_view url,
             const std::vector<std::pair<std::string, std::string>>& headers,
             DoneHandler on_done,
             FailHandler on_fail);

    /// Convenience: async POST.
    void post(std::string_view url,
              std::string_view content,
              const std::vector<std::pair<std::string, std::string>>& headers,
              DoneHandler on_done,
              FailHandler on_fail);

    void set_timeout(long ms) noexcept { timeout_ms_ = ms; }

    /// The largest response body a transfer keeps, counted after content
    /// decoding (an announced Content-Length is checked as sent); a larger
    /// one fails the transfer with
    /// "response larger than <n> bytes". Zero lifts the limit.
    static constexpr std::size_t kDefaultMaxResponseSize = 64 * 1024 * 1024;
    void set_max_response_size(std::size_t bytes) noexcept { max_response_size_ = bytes; }
    void set_proxy(std::string_view proxy) { proxy_ = std::string(proxy); }
    /// A PEM file of certificates to verify servers against, in place of
    /// libcurl's default bundle; empty — the default. Applies to requests
    /// started after the call.
    void set_ca_file(std::string_view path) { ca_file_ = std::string(path); }

private:
    struct Transfer;

    // curl_multi callbacks (static)
    static int socket_callback(CURL* easy, curl_socket_t s, int what,
                               void* clientp, void* socketp);
    static int timer_callback(CURLM* multi, long timeout_ms, void* clientp);
    void on_socket(curl_socket_t s, int what);
    bool report_lost(curl_socket_t s) noexcept;

    // curl_easy callbacks (static)
    static size_t write_callback(char* ptr, size_t size, size_t nmemb, void* userdata);
    static size_t header_callback(char* buffer, size_t size, size_t nitems, void* userdata);
    // Outbound address filter at connect time — set only when the
    // process policy (fetch.deny_internal) is on.
    static curl_socket_t open_socket_callback(void* clientp, curlsocktype purpose,
                                              struct curl_sockaddr* address);

    void check_multi_info();

    EventLoop&  loop_;
    CURLM*      multi_{nullptr};
    EventLoop::TimerId timer_id_{EventLoop::kInvalidTimer};
    long        timeout_ms_{0};
    std::size_t max_response_size_{kDefaultMaxResponseSize};
    std::string proxy_;
    std::string ca_file_;

    // Requests handed to multi_ and not reported yet
    std::vector<std::unique_ptr<Transfer>> transfers_;

    // Track registered socket fds so we can clean up properly
    std::vector<curl_socket_t> registered_fds_;

    // Sockets the loop stopped watching under curl, reported back to
    // curl as errored from a one-shot timer — curl_multi_socket_action may
    // not be called from inside socket_callback.
    std::vector<curl_socket_t> lost_fds_;
    EventLoop::TimerId lost_timer_{EventLoop::kInvalidTimer};
};

} // namespace apostol

#endif // WITH_CURL
