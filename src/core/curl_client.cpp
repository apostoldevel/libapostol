#ifdef WITH_CURL

#include "apostol/curl_client.hpp"
#include "apostol/fetch_policy.hpp"

#include <algorithm>
#include <cctype>

#include <fmt/format.h>
#include <cstring>
#include <memory>
#include <stdexcept>

#include <sys/socket.h>

namespace apostol
{

namespace
{

// `text` is `upper` (given in upper case) in any letter case.
bool is_nocase(std::string_view text, std::string_view upper)
{
    return text.size() == upper.size()
        && std::equal(text.begin(), text.end(), upper.begin(), [](char a, char b) {
               return std::toupper(static_cast<unsigned char>(a)) == b;
           });
}

// GET (also an empty method) and HEAD, in any letter case.
bool is_get_or_head(std::string_view method)
{
    return method.empty() || is_nocase(method, "GET") || is_nocase(method, "HEAD");
}

} // namespace

// ─── Transfer (per-request state) ───────────────────────────────────────────

struct CurlClient::Transfer
{
    CURL*        easy{nullptr};
    curl_slist*  headers_list{nullptr};
    std::string  body;          // accumulated response body
    std::vector<std::pair<std::string, std::string>> response_headers;
    std::string  post_data;     // must outlive the easy handle

    DoneHandler  on_done;
    FailHandler  on_fail;
    WriteHandler on_write;
    ChunkHandler on_chunk;

    // Outbound address filter: a snapshot of the process policy, so a
    // reload mid-transfer does not change the rules under it; null when off.
    std::shared_ptr<const FetchAddressPolicy> policy;
    std::string  refused;       // why the filter refused a connection, if it did
    std::size_t  max_body{0};   // set_max_response_size() at the start; 0 — none
    bool         too_large{false};

    // False when libcurl cannot allocate the entry; the list stays as it was.
    bool add_header(const char* line)
    {
        curl_slist* list = curl_slist_append(headers_list, line);
        if (!list)
            return false;
        headers_list = list;
        return true;
    }

    ~Transfer()
    {
        if (headers_list)
            curl_slist_free_all(headers_list);
        if (easy)
            curl_easy_cleanup(easy);
    }
};

// ─── Construction / destruction ─────────────────────────────────────────────

CurlClient::CurlClient(EventLoop& loop) : loop_(loop)
{
    multi_ = curl_multi_init();
    if (!multi_)
        throw std::runtime_error("curl_multi_init() failed");

    curl_multi_setopt(multi_, CURLMOPT_SOCKETFUNCTION, &CurlClient::socket_callback);
    curl_multi_setopt(multi_, CURLMOPT_SOCKETDATA, this);
    curl_multi_setopt(multi_, CURLMOPT_TIMERFUNCTION, &CurlClient::timer_callback);
    curl_multi_setopt(multi_, CURLMOPT_TIMERDATA, this);
    // One transfer at a time on a connection, HTTP/2 included. A transfer that
    // joined the connection of another would mark it as reused, and libcurl
    // could then send the first one's request again (see perform()).
    curl_multi_setopt(multi_, CURLMOPT_PIPELINING, static_cast<long>(CURLPIPE_NOTHING));
}

CurlClient::~CurlClient()
{
    // Detach libcurl from the loop first. curl_multi_cleanup() shuts down the
    // connections left in the pool — a TLS one sends close_notify and asks to
    // wait on its socket — and reports that socket and a timer through these
    // callbacks. Whatever they registered would outlive the client, and when
    // the loop's epoll descriptor is already closed add_io() throws, through
    // libcurl's frames: the process ends in std::terminate. Without the
    // callbacks libcurl closes those connections on its own. The loop object
    // itself must still be alive: the timers and sockets below are taken off it.
    if (multi_) {
        curl_multi_setopt(multi_, CURLMOPT_SOCKETFUNCTION, static_cast<curl_socket_callback>(nullptr));
        curl_multi_setopt(multi_, CURLMOPT_SOCKETDATA, static_cast<void*>(nullptr));
        curl_multi_setopt(multi_, CURLMOPT_TIMERFUNCTION, static_cast<curl_multi_timer_callback>(nullptr));
        curl_multi_setopt(multi_, CURLMOPT_TIMERDATA, static_cast<void*>(nullptr));
    }

    if (timer_id_ != EventLoop::kInvalidTimer)
        loop_.cancel_timer(timer_id_);
    if (lost_timer_ != EventLoop::kInvalidTimer)
        loop_.cancel_timer(lost_timer_);

    // Remove any leftover registered fds from the event loop
    for (auto fd : registered_fds_)
        loop_.remove_io(fd);

    // Requests that have not completed end here, without a callback. One whose
    // host name is still being resolved is not waited for: libcurl leaves its
    // resolver thread to finish alone.
    for (auto& xfer : transfers_) {
#if LIBCURL_VERSION_NUM >= 0x075700   // 7.87.0
        curl_easy_setopt(xfer->easy, CURLOPT_QUICK_EXIT, 1L);
#endif
        curl_multi_remove_handle(multi_, xfer->easy);
    }
    transfers_.clear();

    if (multi_)
        curl_multi_cleanup(multi_);
}

// ─── perform ────────────────────────────────────────────────────────────────

void CurlClient::perform(std::string_view url,
                          std::string_view method,
                          std::string_view content,
                          const std::vector<std::pair<std::string, std::string>>& headers,
                          DoneHandler on_done,
                          FailHandler on_fail,
                          WriteHandler on_write,
                          ChunkHandler on_chunk)
{
    auto xfer = std::make_unique<Transfer>();
    xfer->on_done  = std::move(on_done);
    xfer->on_fail  = std::move(on_fail);
    xfer->on_write = std::move(on_write);
    xfer->on_chunk = std::move(on_chunk);

    xfer->easy = curl_easy_init();
    if (!xfer->easy) {
        if (xfer->on_fail)
            xfer->on_fail(CURLE_FAILED_INIT, "curl_easy_init() failed");
        return;
    }

    // Protocols: HTTP(S) only, for the URL and for every redirect target.
    // libcurl's default also allows gopher/dict/ftp/file/..., which a URL taken
    // from the database (http.fetch) must not reach. Fail closed if refused.
#if LIBCURL_VERSION_NUM >= 0x075500   // 7.85.0: *_PROTOCOLS_STR, bitmask deprecated
    auto proto_rc = curl_easy_setopt(xfer->easy, CURLOPT_PROTOCOLS_STR, "http,https");
    if (proto_rc == CURLE_OK)
        proto_rc = curl_easy_setopt(xfer->easy, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
#else
    auto proto_rc = curl_easy_setopt(xfer->easy, CURLOPT_PROTOCOLS,
                                     static_cast<long>(CURLPROTO_HTTP | CURLPROTO_HTTPS));
    if (proto_rc == CURLE_OK)
        proto_rc = curl_easy_setopt(xfer->easy, CURLOPT_REDIR_PROTOCOLS,
                                    static_cast<long>(CURLPROTO_HTTP | CURLPROTO_HTTPS));
#endif
    if (proto_rc != CURLE_OK) {
        if (xfer->on_fail)
            xfer->on_fail(static_cast<int>(proto_rc), curl_easy_strerror(proto_rc));
        return;
    }

    // Outbound address filter: checked for every connection libcurl opens —
    // the first URL, each redirect target, each address a name resolves to.
    if (auto policy = FetchAddressPolicy::process_default(); policy && policy->enabled()) {
        xfer->policy = std::move(policy);
        curl_easy_setopt(xfer->easy, CURLOPT_OPENSOCKETFUNCTION, &CurlClient::open_socket_callback);
        curl_easy_setopt(xfer->easy, CURLOPT_OPENSOCKETDATA, xfer.get());
    }

    // URL
    std::string url_str(url);
    curl_easy_setopt(xfer->easy, CURLOPT_URL, url_str.c_str());

    // Callbacks
    curl_easy_setopt(xfer->easy, CURLOPT_WRITEFUNCTION, &CurlClient::write_callback);
    curl_easy_setopt(xfer->easy, CURLOPT_WRITEDATA, xfer.get());
    curl_easy_setopt(xfer->easy, CURLOPT_HEADERFUNCTION, &CurlClient::header_callback);
    curl_easy_setopt(xfer->easy, CURLOPT_HEADERDATA, xfer.get());

    // SSL + decompression
    curl_easy_setopt(xfer->easy, CURLOPT_SSL_VERIFYPEER, 1L);
    if (!ca_file_.empty())
        curl_easy_setopt(xfer->easy, CURLOPT_CAINFO, ca_file_.c_str());
    curl_easy_setopt(xfer->easy, CURLOPT_ACCEPT_ENCODING, "gzip, deflate, br");
    curl_easy_setopt(xfer->easy, CURLOPT_HTTP_CONTENT_DECODING, 1L);

    // Timeout
    if (timeout_ms_ > 0)
        curl_easy_setopt(xfer->easy, CURLOPT_TIMEOUT_MS, timeout_ms_);

    // Response size: an announced length over the limit is refused before the
    // body (MAXFILESIZE); what arrives is counted in write_callback.
    xfer->max_body = max_response_size_;
    if (max_response_size_ > 0)
        curl_easy_setopt(xfer->easy, CURLOPT_MAXFILESIZE_LARGE,
                         static_cast<curl_off_t>(max_response_size_));

    // Proxy
    if (!proxy_.empty()) {
        curl_easy_setopt(xfer->easy, CURLOPT_PROXY, proxy_.c_str());
        curl_easy_setopt(xfer->easy, CURLOPT_PROXYTYPE, CURLPROXY_SOCKS5_HOSTNAME);
    }

    // One send per request. libcurl sends a request again by itself when a
    // reused connection closes before the first byte of the answer; the far end
    // may have acted on it by then. Only GET and HEAD may be repeated: every
    // other request goes over a new connection, where libcurl repeats only what
    // an HTTP/2 server refused unprocessed (REFUSED_STREAM, HTTP_1_1_REQUIRED).
    const bool send_once = !is_get_or_head(method);
    if (send_once)
        curl_easy_setopt(xfer->easy, CURLOPT_FRESH_CONNECT, 1L);

    // Custom headers. A request sent once carries no Expect, neither the
    // caller's nor the one libcurl adds to a large body: after a 417 libcurl
    // starts the request again, and that time takes a kept connection.
    // A request is sent with all of its headers or not at all.
    bool complete = true;
    for (const auto& [k, v] : headers) {
        if (send_once && is_nocase(k, "EXPECT"))
            continue;
        complete = complete && xfer->add_header((k + ": " + v).c_str());
    }
    if (send_once)
        complete = complete && xfer->add_header("Expect:");
    if (!complete) {
        if (xfer->on_fail)
            xfer->on_fail(CURLE_OUT_OF_MEMORY, curl_easy_strerror(CURLE_OUT_OF_MEMORY));
        return;
    }
    if (xfer->headers_list)
        curl_easy_setopt(xfer->easy, CURLOPT_HTTPHEADER, xfer->headers_list);

    // HTTP method + body
    if (method == "GET" || method.empty()) {
        curl_easy_setopt(xfer->easy, CURLOPT_HTTPGET, 1L);
    } else if (method == "POST") {
        xfer->post_data = std::string(content);
        curl_easy_setopt(xfer->easy, CURLOPT_POST, 1L);
        curl_easy_setopt(xfer->easy, CURLOPT_POSTFIELDSIZE,
                         static_cast<long>(xfer->post_data.size()));
        curl_easy_setopt(xfer->easy, CURLOPT_POSTFIELDS, xfer->post_data.c_str());
    } else if (method == "PUT") {
        xfer->post_data = std::string(content);
        curl_easy_setopt(xfer->easy, CURLOPT_CUSTOMREQUEST, "PUT");
        curl_easy_setopt(xfer->easy, CURLOPT_POSTFIELDSIZE,
                         static_cast<long>(xfer->post_data.size()));
        curl_easy_setopt(xfer->easy, CURLOPT_POSTFIELDS, xfer->post_data.c_str());
    } else if (method == "PATCH") {
        xfer->post_data = std::string(content);
        curl_easy_setopt(xfer->easy, CURLOPT_CUSTOMREQUEST, "PATCH");
        curl_easy_setopt(xfer->easy, CURLOPT_POSTFIELDSIZE,
                         static_cast<long>(xfer->post_data.size()));
        curl_easy_setopt(xfer->easy, CURLOPT_POSTFIELDS, xfer->post_data.c_str());
    } else if (method == "DELETE") {
        xfer->post_data = std::string(content);
        curl_easy_setopt(xfer->easy, CURLOPT_CUSTOMREQUEST, "DELETE");
        if (!xfer->post_data.empty()) {
            curl_easy_setopt(xfer->easy, CURLOPT_POSTFIELDSIZE,
                             static_cast<long>(xfer->post_data.size()));
            curl_easy_setopt(xfer->easy, CURLOPT_POSTFIELDS, xfer->post_data.c_str());
        }
    } else {
        xfer->post_data = std::string(content);
        curl_easy_setopt(xfer->easy, CURLOPT_CUSTOMREQUEST,
                         std::string(method).c_str());
        if (!xfer->post_data.empty()) {
            curl_easy_setopt(xfer->easy, CURLOPT_POSTFIELDSIZE,
                             static_cast<long>(xfer->post_data.size()));
            curl_easy_setopt(xfer->easy, CURLOPT_POSTFIELDS, xfer->post_data.c_str());
        }
    }

    // Redirects are followed only for GET and HEAD that send no body
    // (downloads: pre-signed URLs, CDN 301/302). Every other request gets the
    // 3xx back with its Location header: libcurl would turn a POST into a
    // body-less GET on 301/302/303 and drop the body of PUT/PATCH/DELETE, and
    // the far end would see a request its sender never made.
    const bool follow = is_get_or_head(method) && xfer->post_data.empty();
    curl_easy_setopt(xfer->easy, CURLOPT_FOLLOWLOCATION, follow ? 1L : 0L);
    if (follow)
        curl_easy_setopt(xfer->easy, CURLOPT_MAXREDIRS, 5L);

    // Kept in transfers_ until check_multi_info() reports it or the client goes.
    transfers_.push_back(std::move(xfer));
    auto code = curl_multi_add_handle(multi_, transfers_.back()->easy);
    if (code != CURLM_OK) {
        xfer = std::move(transfers_.back());
        transfers_.pop_back();
        if (xfer->on_fail)
            xfer->on_fail(static_cast<int>(code),
                          curl_multi_strerror(code));
    }
}

// ─── Convenience methods ────────────────────────────────────────────────────

void CurlClient::get(std::string_view url,
                      const std::vector<std::pair<std::string, std::string>>& headers,
                      DoneHandler on_done,
                      FailHandler on_fail)
{
    perform(url, "GET", {}, headers, std::move(on_done), std::move(on_fail));
}

void CurlClient::post(std::string_view url,
                       std::string_view content,
                       const std::vector<std::pair<std::string, std::string>>& headers,
                       DoneHandler on_done,
                       FailHandler on_fail)
{
    perform(url, "POST", content, headers, std::move(on_done), std::move(on_fail));
}

// ─── curl_multi socket callback ─────────────────────────────────────────────

// Called from libcurl's frames: nothing may escape — an exception through
// them ends the process in std::terminate. A socket the loop refuses is
// reported to curl as failed (that transfer fails, the others go on). Never
// -1: libcurl marks the multi handle dead for it, and every later request of
// this client would fail until the process restarts. When even the report
// cannot be arranged, the socket is left unwatched — its transfer waits for
// its timeout, the client stays usable.
int CurlClient::socket_callback(CURL* /*easy*/, curl_socket_t s, int what,
                                 void* clientp, void* /*socketp*/)
{
    try {
        static_cast<CurlClient*>(clientp)->on_socket(s, what);
    } catch (...) {
    }
    return 0;
}

void CurlClient::on_socket(curl_socket_t s, int what)
{
    if (what == CURL_POLL_REMOVE) {
        loop_.remove_io(static_cast<int>(s));
        auto& fds = registered_fds_;
        fds.erase(std::remove(fds.begin(), fds.end(), s), fds.end());
        // curl let go of a socket reported lost below: its number is free, and
        // the next socket curl opens will likely get it — that one must be
        // registered, and must not get the error meant for this one.
        auto& lost = lost_fds_;
        lost.erase(std::remove(lost.begin(), lost.end(), s), lost.end());
        return;
    }

    uint32_t events = 0;
    if (what & CURL_POLL_IN)  events |= EPOLLIN;
    if (what & CURL_POLL_OUT) events |= EPOLLOUT;

    // Check if fd is already registered
    auto& fds = registered_fds_;
    bool already = std::find(fds.begin(), fds.end(), s) != fds.end();

    if (already) {
        bool watched = false;
        try {
            watched = loop_.modify_io(static_cast<int>(s), events);
        } catch (...) {
            loop_.remove_io(static_cast<int>(s));   // epoll refused: not watched either
        }
        if (!watched) {
            // Closed under curl: the loop has dropped the handler, and
            // curl, which waits on this socket, would wait for good unless the
            // transfer has a timeout. Forget the registration and tell curl
            // the socket failed — from a timer, not from inside this callback.
            fds.erase(std::remove(fds.begin(), fds.end(), s), fds.end());
            report_lost(s);
        }
    } else if (std::find(lost_fds_.begin(), lost_fds_.end(), s) != lost_fds_.end()) {
        // Already reported as failed (above), the timer has not run yet: not
        // registered again — add_io on a closed number would throw.
    } else {
        try {
            loop_.add_io(static_cast<int>(s), events,
                [this, s](uint32_t ev) {
                    int action = 0;
                    if (ev & EPOLLIN)  action |= CURL_CSELECT_IN;
                    if (ev & EPOLLOUT) action |= CURL_CSELECT_OUT;

                    int still_running = 0;
                    curl_multi_socket_action(multi_, s, action, &still_running);
                    check_multi_info();

                    // Do NOT cancel the multi timer here from `still_running`. That count
                    // was read by curl_multi_socket_action ABOVE, before check_multi_info()
                    // ran the completion callbacks — and a completion callback may start a
                    // new request. An OAuth 2.0 login does exactly that: the token-exchange reply
                    // issues the userinfo fetch from inside its own on_done, on this same
                    // client. That new easy handle makes curl schedule a fresh kick-off
                    // timer via timer_callback, but `still_running` still reads 0 from
                    // before the handle existed. Cancelling on it killed the new transfer's
                    // only kick, and it hung until the gateway timed out — a 504 with no log
                    // line, because the userinfo callback (its first log_) was never reached.
                    // curl owns this timer: it calls timer_callback(-1) when no timer is
                    // wanted and a positive timeout when one is, so there is nothing to
                    // cancel by hand here. And removing the cancel is safe, not a leak: at
                    // worst a now-stale one-shot timer fires once, its socket_action finds
                    // no work and check_multi_info no messages — repeat=false, so no loop
                    // and nothing left armed. Do NOT restore the cancel "just in case": on
                    // the stale count it is exactly the hang this commit removes.
                    (void)still_running;

                    // Under APOSTOL_EPOLL_ET the fd was armed with EPOLLONESHOT
                    // and the kernel disabled further delivery. Rearm so libcurl
                    // receives subsequent IO events (it manages the mask itself
                    // via socket_callback → modify_io when direction changes).
                    // rearm_io is a silent no-op if socket_callback has already
                    // removed this fd above (CURL_POLL_REMOVE). Under LT this
                    // is a no-op.
                    loop_.rearm_io(static_cast<int>(s));
                });
        } catch (...) {
            // The loop cannot watch this socket (a closed number, no memory):
            // curl hears it failed, as for a socket lost later.
            report_lost(s);
            return;
        }
        fds.push_back(s);   // only once the loop holds it
    }
}

// Tell curl, from a one-shot timer, that socket `s` failed — curl_multi_socket_action
// may not be called from inside socket_callback. False when the timer cannot
// be armed.
bool CurlClient::report_lost(curl_socket_t s) noexcept
{
    try {
        if (std::find(lost_fds_.begin(), lost_fds_.end(), s) == lost_fds_.end())
            lost_fds_.push_back(s);
        if (lost_timer_ == EventLoop::kInvalidTimer)
            lost_timer_ = loop_.add_timer(std::chrono::milliseconds(1),
                [this]() {
                    lost_timer_ = EventLoop::kInvalidTimer;
                    auto lost = std::move(lost_fds_);
                    lost_fds_.clear();
                    int still_running = 0;
                    for (auto fd : lost)
                        curl_multi_socket_action(multi_, fd, CURL_CSELECT_ERR, &still_running);
                    check_multi_info();
                },
                /*repeat=*/false);
        return true;
    } catch (...) {
        return false;
    }
}

// ─── curl_multi timer callback ──────────────────────────────────────────────

int CurlClient::timer_callback(CURLM* /*multi*/, long timeout_ms, void* clientp)
{
    auto* self = static_cast<CurlClient*>(clientp);

    // Cancel previous timer
    if (self->timer_id_ != EventLoop::kInvalidTimer) {
        self->loop_.cancel_timer(self->timer_id_);
        self->timer_id_ = EventLoop::kInvalidTimer;
    }

    if (timeout_ms < 0)
        return 0; // -1 means remove timer

    // 0 means call socket_action immediately
    auto interval = std::chrono::milliseconds(timeout_ms == 0 ? 1 : timeout_ms);

    // Called from libcurl's frames: a timer the loop cannot arm is never an
    // exception through them, and never -1 either — libcurl would mark the
    // multi handle dead, and every later request of this client would fail.
    // Without the timer curl is driven by socket events, and asks again for a
    // timer on the next one or the next request.
    try {
        self->timer_id_ = self->loop_.add_timer(interval,
            [self]() {
                // Order is load-bearing: clear timer_id_ HERE, before the calls below —
                // never after them. check_multi_info() runs completion callbacks, and a
                // callback may start a new request (a nested userinfo fetch),
                // which schedules a fresh timer via timer_callback and stores its new
                // timer_id_. Clearing to kInvalidTimer after these calls would clobber that
                // id: the new timer would stay armed while we believe we hold none, and
                // timer_callback would never cancel it — the same trap the socket handler
                // above was fixed for. Clear our own (now-firing) one-shot id first, then
                // let curl drive whatever comes next.
                self->timer_id_ = EventLoop::kInvalidTimer;
                int still_running = 0;
                curl_multi_socket_action(self->multi_, CURL_SOCKET_TIMEOUT, 0, &still_running);
                self->check_multi_info();
            },
            /*repeat=*/false);
    } catch (...) {
    }

    return 0;
}

// ─── curl_easy write/header callbacks ───────────────────────────────────────

size_t CurlClient::write_callback(char* ptr, size_t size, size_t nmemb, void* userdata)
{
    auto* xfer = static_cast<Transfer*>(userdata);
    size_t total = size * nmemb;

    // Over the limit: a short count makes libcurl end the transfer
    // (CURLE_WRITE_ERROR), reported as too large in check_multi_info.
    if (xfer->max_body > 0 && total > xfer->max_body - std::min(xfer->body.size(), xfer->max_body)) {
        xfer->too_large = true;
        return 0;
    }

    // Called from libcurl's frames: a throw from the caller's handler or from
    // the append ends this transfer (a short count — CURLE_WRITE_ERROR), not
    // the process.
    try {
        if (xfer->on_write)
            xfer->on_write(std::string_view(ptr, total));

        if (xfer->on_chunk && total > 0) {
            long status = 0;
            curl_easy_getinfo(xfer->easy, CURLINFO_RESPONSE_CODE, &status);
            xfer->on_chunk(static_cast<int>(status), std::string_view(ptr, total));
        }

        xfer->body.append(ptr, total);
    } catch (...) {
        return 0;
    }
    return total;
}

size_t CurlClient::header_callback(char* buffer, size_t size, size_t nitems, void* userdata)
{
    auto* xfer = static_cast<Transfer*>(userdata);
    size_t total = size * nitems;

    // Skip empty lines and status line
    if (total > 2) {
        std::string_view line(buffer, total);
        // Trim trailing \r\n
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n'))
            line.remove_suffix(1);

        auto sep = line.find(": ");
        if (sep != std::string_view::npos) {
            try {
                xfer->response_headers.emplace_back(
                    std::string(line.substr(0, sep)),
                    std::string(line.substr(sep + 2)));
            } catch (...) {
                return 0;   // as write_callback: the transfer fails, the process goes on
            }
        }
    }

    return total;
}

// ─── open_socket_callback ───────────────────────────────────────────────────

curl_socket_t CurlClient::open_socket_callback(void* clientp, curlsocktype /*purpose*/,
                                               struct curl_sockaddr* address)
{
    auto* xfer = static_cast<Transfer*>(clientp);

    if (xfer->policy) {
        // Called from libcurl's C frames: nothing may escape. A failure here
        // (allocation) refuses the connection — the filter fails closed.
        try {
            // The host of the URL being connected: after a redirect libcurl has
            // already moved the effective URL to the target. Parsed by libcurl's
            // own URL parser, so the host is the one it dials. Unparsable — no
            // host, and only an address entry of fetch.allow can let it through.
            std::string host;
            char* url = nullptr;
            if (curl_easy_getinfo(xfer->easy, CURLINFO_EFFECTIVE_URL, &url) == CURLE_OK && url) {
                if (CURLU* u = curl_url()) {
                    char* h = nullptr;
                    if (curl_url_set(u, CURLUPART_URL, url, 0) == CURLUE_OK
                        && curl_url_get(u, CURLUPART_HOST, &h, 0) == CURLUE_OK && h) {
                        host = h;
                        curl_free(h);
                    }
                    curl_url_cleanup(u);
                }
            }

            auto why = xfer->policy->check(&address->addr, host);
            if (!why.empty()) {
                xfer->refused = std::move(why);
                return CURL_SOCKET_BAD;     // libcurl tries the next address, then fails
            }
        } catch (...) {
            return CURL_SOCKET_BAD;
        }
        xfer->refused.clear();          // an address got through: an older refusal is not the story
    }

    return ::socket(address->family, address->socktype | SOCK_CLOEXEC, address->protocol);
}

// ─── check_multi_info ───────────────────────────────────────────────────────

void CurlClient::check_multi_info()
{
    CURLMsg* msg;
    int msgs_left;

    while ((msg = curl_multi_info_read(multi_, &msgs_left))) {
        if (msg->msg != CURLMSG_DONE)
            continue;

        CURL* easy = msg->easy_handle;
        CURLcode code = msg->data.result;

        auto it = std::find_if(transfers_.begin(), transfers_.end(),
                               [easy](const auto& t) { return t->easy == easy; });
        if (it == transfers_.end())
            continue;

        // Out of transfers_ and of multi before invoking callbacks: they may
        // start a request.
        std::unique_ptr<Transfer> xfer = std::move(*it);
        transfers_.erase(it);
        curl_multi_remove_handle(multi_, easy);

        if (code == CURLE_OK) {
            long http_code = 0;
            curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &http_code);

            CurlResponse resp;
            resp.status_code = static_cast<int>(http_code);
            resp.body    = std::move(xfer->body);
            resp.headers = std::move(xfer->response_headers);

            if (xfer->on_done)
                xfer->on_done(std::move(resp));
        } else {
            // A refusal by the address filter says so; libcurl itself would
            // only report "Couldn't connect to server".
            if (xfer->on_fail) {
                if (code == CURLE_COULDNT_CONNECT && !xfer->refused.empty())
                    xfer->on_fail(static_cast<int>(code), xfer->refused);
                else if (xfer->too_large || code == CURLE_FILESIZE_EXCEEDED)
                    xfer->on_fail(static_cast<int>(code),
                                  fmt::format("response larger than {} bytes", xfer->max_body));
                else
                    xfer->on_fail(static_cast<int>(code), curl_easy_strerror(code));
            }
        }
    }
}

} // namespace apostol

#endif // WITH_CURL
