#pragma once

#include "apostol/module.hpp"
#include "apostol/http.hpp"
#include "apostol/http_utils.hpp"
#include "apostol/oauth_providers.hpp"
#ifdef WITH_POSTGRESQL
#include "apostol/pg.hpp"
#include "apostol/pg_utils.hpp"
#endif

#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace apostol
{

// ─── ApostolModule ───────────────────────────────────────────────────────────
//
// Base class for modules that dispatch HTTP requests by method.
//
// Mirrors v1 CApostolModule behaviour:
//   - init_methods() registers method handlers via add_method()
//   - check_location() filters requests by path (default: handle all)
//   - execute() calls check_location(), then dispatches by method
//   - OPTIONS / 405 are handled automatically
//   - CORS headers are injected before every matched handler
//   - Static helpers mirror v1 GetHost/GetOrigin/GetRealIP/ReplyError/Redirect
//
// Usage:
//   class MyModule final : public ApostolModule {
//   public:
//       MyModule() { add_allowed_origin("https://example.com"); }
//   protected:
//       void init_methods() override {
//           add_method("GET",  [this](auto& req, auto& resp) { do_get(req,  resp); });
//           add_method("POST", [this](auto& req, auto& resp) { do_post(req, resp); });
//       }
//   };
//
class ApostolModule : public Module
{
public:
    /// Dispatches HTTP requests by method. Calls check_location() first;
    /// returns false if the path doesn't match (next module gets a chance).
    /// Override check_location() to filter by path; override init_methods()
    /// to register method handlers.
    bool execute(const HttpRequest& req, HttpResponse& resp) override;

    /// Return true if this module should handle @p req.
    /// Default: true (handle all requests, like a catch-all static file server).
    /// Override to filter by path (e.g. starts_with("/oauth2/")).
    virtual bool check_location(const HttpRequest& req) const;

protected:
    using MethodFn = std::function<void(const HttpRequest&, HttpResponse&)>;

    // ── Method registration ───────────────────────────────────────────────────

    /// Override to register handlers via add_method().
    virtual void init_methods() = 0;

    /// Register @p name as an allowed method with the given handler.
    /// Call only from init_methods().
    void add_method(std::string name, MethodFn fn);

    // ── CORS ─────────────────────────────────────────────────────────────────
    //
    // Mirrors v1 CApostolModule CORS / IsOriginAllowed / GetAllowedHeaders /
    // LoadAllowedOrigins.
    //
    // Call add_allowed_origin() from the constructor (or init_methods()) to
    // enable CORS for specific origins.  Pass "*" to allow any origin.
    //
    // Alternatively call load_allowed_origins() with the application's
    // providers (app.providers()) to allow every javascript_origin of the
    // project's OAuth2 clients — read live, so a reload reaches it. Mirrors v1
    // CApostolModule::LoadAllowedOrigins() which reads Server().Providers().

    /// Add an origin to the allow-list (e.g. "https://example.com" or "*").
    void add_allowed_origin(std::string origin);

    /// Append a header to Access-Control-Allow-Headers.
    /// Default set: "Content-Type", "X-Requested-With" (mirrors v1 constructor).
    void add_allowed_header(std::string header);

    /// True when @p origin is in the allow-list, or "*" is present.
    bool is_origin_allowed(std::string_view origin) const;

    /// True when a page of @p origin may act with the browser's credentials
    /// (cookies): the origin is in the module's own allow-list, or in the
    /// javascript_origins of a client whose allow_credentials is not false. One
    /// such client is enough — the same origin listed by a client without
    /// credentials takes nothing away. Implies is_origin_allowed(). A module
    /// that checks the origin of a request authorised by a cookie asks this.
    bool is_origin_credentialed(std::string_view origin) const;

    /// Take allowed origins from the application's OAuthProviders: every
    /// javascript_origin of every client is allowed. The providers are read at
    /// each check, not copied — a reload (SIGHUP) replaces them in place, and a
    /// copy taken at construction kept the old list for as long as the module
    /// lived: in a single-process run, for good. Mirrors v1
    /// CApostolModule::LoadAllowedOrigins() / Server().Providers().
    ///
    /// The module keeps the address: @p providers must outlive it — the
    /// application's own (app.providers()) does. A temporary is refused at
    /// compile time.
    void load_allowed_origins(const OAuthProviders& providers);
    void load_allowed_origins(const OAuthProviders&&) = delete;

    /// If the request carries an allowed Origin, add the CORS headers;
    /// Access-Control-Allow-Credentials only for a credentialed one
    /// (is_origin_credentialed).
    /// Called automatically by execute() before every dispatched handler and
    /// before do_options().
    void cors(const HttpRequest& req, HttpResponse& resp);

    // ── Default virtual handlers ──────────────────────────────────────────────

    /// Default OPTIONS response — 204 No Content with Allow header.
    /// Override for custom preflight body.
    virtual void do_options(const HttpRequest& req, HttpResponse& resp);

    /// Default 405 response — Allow header (RFC 7231 §7.4.1).
    virtual void method_not_allowed(const HttpRequest& req, HttpResponse& resp);

    // ── HTTP utilities ────────────────────────────────────────────────────────
    //
    // Mirrors v1 CApostolModule GetHost / GetOrigin / GetRealIP / GetProtocol /
    // Redirect / ReplyError.

    /// Return the X-Real-IP header value (or empty string if absent).
    static std::string get_real_ip  (const HttpRequest& req);

    /// Return the Origin header value (or empty string if absent).
    static std::string get_origin   (const HttpRequest& req);

    /// Return X-Forwarded-Proto header value, or "http" if absent.
    static std::string get_protocol (const HttpRequest& req);

    /// Return the Host header value, or "localhost" if absent.
    static std::string get_host     (const HttpRequest& req);

    /// Set a redirect response (default 302 Found).
    static void redirect(HttpResponse& resp,
                         std::string_view location,
                         HttpStatus code = HttpStatus::found);

    /// Set a JSON error body: {"error":{"code":<n>,"message":"<msg>"}}.
    static void reply_error(HttpResponse& resp,
                            HttpStatus      status,
                            std::string_view message);

    /// Overload taking a numeric status code (for codes not in HttpStatus).
    static void reply_error(HttpResponse& resp,
                            int             code,
                            std::string_view message);

    // ── Additional HTTP utilities (delegates to free functions) ──────────────

    /// Return User-Agent header value, or @p default_agent if absent.
    static std::string get_user_agent(const HttpRequest& req,
                                      std::string_view default_agent = "");

    /// Parse request body by Content-Type: JSON → parse, form → decode, else → params.
    static nlohmann::json content_to_json(const HttpRequest& req);

    /// Parse "Bearer <token>" or "Basic <base64(user:pass)>" from Authorization header.
    static Authorization parse_authorization(std::string_view header_value);

    /// URL-encode a string (RFC 3986 unreserved characters pass through).
    static std::string url_encode(std::string_view s);

    /// URL-decode: %XX → char, + → space.
    static std::string url_decode(std::string_view s);

    /// Escape special JSON characters: " \ \n \r \t.
    static std::string json_escape(std::string_view s);

    /// Check if @p path matches any pattern in @p patterns (trailing '*' glob).
    static bool match_path(std::string_view path,
                           const std::vector<std::string>& patterns);

    // ── File serving ──────────────────────────────────────────────────────────

    /// Open @p path as the body of @p resp (200 OK + MIME type): the
    /// connection sends it from the file (HttpResponse::set_file()), not from
    /// memory. If head_only is true the body is suppressed (Content-Length
    /// still set). Returns false if it is not a regular file that can be opened.
    bool serve_file(const std::filesystem::path& path,
                    HttpResponse& resp, bool head_only);

    /// Serve static content with try-files fallback (like nginx try_files).
    ///
    /// The request path is resolved by path_under_root(): a path that does not
    /// stay under @p root (empty, not starting with '/', starting with "//",
    /// a NUL, or ".." segments leading out of the root) is answered
    /// 400 Bad Request and nothing is read.
    ///
    /// Resolution order for request path:
    ///   1. Exact file match (root / path)
    ///   2. Directory with index: if path is a directory, try path/index.html
    ///      - If path has no trailing slash, send 301 redirect to path + "/"
    ///   3. Each entry in @p fallbacks (e.g. "/index.html" for SPA); an entry
    ///      that does not stay under @p root is skipped
    ///   4. 404 Not Found
    ///
    /// @param root      Document root directory
    /// @param req       HTTP request (uses its path)
    /// @param resp      HTTP response to fill
    /// @param head_only If true, suppress the body of every answer (HEAD request);
    ///                  Content-Length still describes it
    /// @param fallbacks List of paths under @p root, each starting with '/',
    ///                  to try as fallback (e.g. {"/index.html"})
    /// @return true: a response was always set (file, redirect, 400 or 404)
    bool try_files(const std::filesystem::path& root,
                   const HttpRequest& req,
                   HttpResponse& resp,
                   bool head_only,
                   const std::vector<std::string>& fallbacks = {"/index.html"});

    /// Map file extension (with leading dot, e.g. ".html") to MIME type.
    static std::string_view mime_type(const std::string& ext);

#ifdef WITH_POSTGRESQL
    // ── PostgreSQL utility delegates ────────────────────────────────────────
    //
    // pg_result_to_json, reply_pg, pg_sql_to_json, reply_sql are free
    // functions in pg_utils.hpp — use them directly; the db-platform contract
    // is db_platform::… in db_platform_response.hpp (pg_utils.hpp includes it).

    /// SQL-escape a string literal without PGconn* (manual E'...' escaping).
    static std::string pq_quote_literal(std::string_view val);

    // Deprecated, the five below: forwarders to db_platform::… of the same
    // names (db_platform_response.hpp), kept for the modules that call them.

    /// Convert HTTP headers to a JSON object string: {"Name":"value",...}.
    static std::string headers_to_json(
        const std::vector<std::pair<std::string, std::string>>& headers);

    /// Convert URL query params to a JSON object string: {"key":"value",...}.
    static std::string params_to_json(
        const std::vector<std::pair<std::string, std::string>>& params);

    /// Parse {"error":{"code":N,"message":"M"}} from PG result JSON.
    /// Returns the error code (0 = no error).
    static int check_pg_error(std::string_view json, std::string& error_message);

    /// As above, and also reports the error identifier ("ERR-401-008" and the like)
    /// where the payload carries one. See db_platform::check_pg_error.
    static int check_pg_error(std::string_view json, std::string& error_message,
                              std::string& error_id);

    /// Map a PG/application error code to an HTTP status.
    static HttpStatus error_code_to_status(int error_code);
#endif // WITH_POSTGRESQL

private:
    struct MethodEntry
    {
        std::string name;
        MethodFn    fn;
    };

    std::vector<MethodEntry>    methods_;
    mutable std::string         allowed_cache_;
    bool                        initialized_ = false;

    std::vector<std::string>    allowed_origins_;          // add_allowed_origin()
    const OAuthProviders*       origin_providers_ = nullptr; // load_allowed_origins()
    // Default headers match v1 CApostolModule constructor initialisation
    std::vector<std::string>    allowed_headers_{"Content-Type", "X-Requested-With"};
    mutable std::string         allowed_headers_cache_;

    /// Comma-separated list of registered methods + "OPTIONS". Cached.
    std::string_view get_allowed() const;

    /// Comma-separated Access-Control-Allow-Headers string. Cached.
    const std::string& get_allowed_headers_str() const;
};

} // namespace apostol
