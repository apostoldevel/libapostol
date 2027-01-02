#pragma once

#ifdef WITH_CURL
#include "apostol/curl_client.hpp"
#endif
#include "apostol/http_client.hpp"

#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

// FetchClient::request() takes a last argument, ChunkHandler. Modules are
// pinned against different libapostol revisions across projects; a module
// that wants the hook tests this macro instead of failing to build on an
// older library.
#define APOSTOL_FETCH_CHUNKS 1

namespace apostol
{

// ─── FetchResponse ─────────────────────────────────────────────────────────
// Unified response: subset of both CurlResponse and HttpClientResponse.

struct FetchResponse
{
    int         status_code{0};
    std::string body;
    std::vector<std::pair<std::string, std::string>> headers;
};

// ─── FetchClient ───────────────────────────────────────────────────────────
//
// Runtime-selectable wrapper: CurlClient or HttpClient.
// Default (auto_select): CurlClient when WITH_CURL, HttpClient otherwise.
// Modules use FetchClient — no #ifdef WITH_CURL in module code.
//
// Usage:
//   FetchClient fetch(loop);                               // auto
//   FetchClient fetch(loop, FetchClient::Backend::http);   // force HttpClient
//   FetchClient fetch(loop, FetchClient::Backend::curl);   // force CurlClient
//
class FetchClient
{
public:
    using Headers      = std::vector<std::pair<std::string, std::string>>;
    using DoneHandler  = std::function<void(FetchResponse)>;
    using ErrorHandler = std::function<void(std::string_view)>;
    using ChunkHandler = std::function<void(int status_code, std::string_view chunk)>;

    enum class Backend { auto_select, curl, http };

    explicit FetchClient(EventLoop& loop, Backend backend = Backend::auto_select);
    ~FetchClient();

    FetchClient(const FetchClient&) = delete;
    FetchClient& operator=(const FetchClient&) = delete;

    /// Which backend is actually active.
    Backend active_backend() const;

    /// @p on_chunk, if given, gets the response body piece by piece as it
    /// arrives, with the status; on_done still gets the whole of it. Only the
    /// curl backend calls it (active_backend()); HttpClient never does. It is
    /// called from inside libcurl and may only take the bytes: see
    /// CurlClient::perform().
    void request(std::string_view method, std::string_view url,
                 std::string_view body, const Headers& headers,
                 DoneHandler on_done, ErrorHandler on_error,
                 ChunkHandler on_chunk = {});

    void get(std::string_view url, const Headers& headers,
             DoneHandler on_done, ErrorHandler on_error);

    void post(std::string_view url, std::string_view body,
              const Headers& headers,
              DoneHandler on_done, ErrorHandler on_error);

    void set_timeout(long ms);

    /// Limit on one response, passed to the backend in use (CurlClient or
    /// HttpClient set_max_response_size); 64 MiB unless set, zero — none.
    void set_max_response_size(std::size_t bytes);

#ifdef WITH_CURL
    void set_proxy(std::string_view proxy);
#endif

private:
#ifdef WITH_CURL
    std::unique_ptr<CurlClient> curl_;
#endif
    std::unique_ptr<HttpClient> http_;
};

} // namespace apostol
