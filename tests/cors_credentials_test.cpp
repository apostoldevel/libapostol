// cors_credentials_test — allow_credentials of an OAuth2 client: how it is
// read, and what it does to the CORS headers of a request from one of the
// client's javascript_origins. In this process; no node, no database.
//
// Usage: cors_credentials_test <dir>
// <dir> exists; the test works in a new directory of its own inside it and
// removes that one only.
// Exit: 0 pass, 1 fail, 2 usage or no directory to work in.

#include "apostol/apostol_module.hpp"
#include "apostol/http.hpp"
#include "apostol/oauth_providers.hpp"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>

using namespace apostol;
namespace fs = std::filesystem;

namespace
{

int g_failed = 0;

void check(bool ok, const std::string& what)
{
    if (!ok) {
        ++g_failed;
        std::printf("cors_credentials_test: FAIL %s\n", what.c_str());
    }
}

class TestModule final : public ApostolModule
{
public:
    std::string_view name() const override { return "TestModule"; }
    bool enabled() const override { return true; }

    using ApostolModule::add_allowed_origin;
    using ApostolModule::is_origin_allowed;
    using ApostolModule::is_origin_credentialed;
    using ApostolModule::load_allowed_origins;

protected:
    void init_methods() override
    {
        add_method("GET", [](const HttpRequest&, HttpResponse& resp) {
            resp.set_status(HttpStatus::ok);
        });
    }
};

enum class Expect { refused, plain, credentialed };

std::string carried(const HttpResponse& resp, std::string_view name)
{
    for (const auto& [n, v] : resp.carried_headers())
        if (n == name)
            return v;
    return {};
}

void expect_origin(TestModule& module, const std::string& origin, Expect expected)
{
    check(module.is_origin_allowed(origin) == (expected != Expect::refused),
          "is_origin_allowed(" + origin + ")");
    check(module.is_origin_credentialed(origin) == (expected == Expect::credentialed),
          "is_origin_credentialed(" + origin + ")");

    // The preflight and the answer itself carry the same decision.
    for (const char* method : {"OPTIONS", "GET"}) {
        HttpRequest req;
        req.method = method;
        req.path   = "/";
        req.headers.emplace_back("Origin", origin);
        HttpResponse resp;
        module.execute(req, resp);

        const std::string what = std::string(method) + " from " + origin + ": ";
        const bool allowed = expected != Expect::refused;
        check(carried(resp, "Access-Control-Allow-Origin") == (allowed ? origin : ""),
              what + "Access-Control-Allow-Origin");
        check(carried(resp, "Access-Control-Allow-Headers").empty() != allowed,
              what + "Access-Control-Allow-Headers");
        check(carried(resp, "Vary") == (allowed ? "Origin" : ""), what + "Vary");
        check(carried(resp, "Access-Control-Allow-Credentials")
                  == (expected == Expect::credentialed ? "true" : ""),
              what + "Access-Control-Allow-Credentials");
    }
}

void write(const fs::path& file, std::string_view text)
{
    std::ofstream(file, std::ios::trunc) << text;
}

void load(OAuthProviders& providers, const fs::path& dir)
{
    providers.clear();
    providers.load(dir);
    check(providers.skipped().empty(), "a provider file was skipped");
}

} // namespace

int main(int argc, char** argv)
{
    if (argc != 2) {
        std::printf("usage: cors_credentials_test <dir>\n");
        return 2;
    }
    // mkdtemp makes a directory that was not there, or none.
    std::string made = (fs::path(argv[1]) / "cors_credentials_test.XXXXXX").string();
    if (::mkdtemp(made.data()) == nullptr) {
        std::printf("cors_credentials_test: no directory in %s: %s\n", argv[1], std::strerror(errno));
        return 2;
    }
    const fs::path dir  = made;
    const fs::path file = dir / "default.json";

    write(file, R"({
        "absent":  {"javascript_origins": ["https://absent.example.com", "https://shared.example.com"]},
        "yes":     {"javascript_origins": ["https://yes.example.com"], "allow_credentials": true},
        "no":      {"javascript_origins": ["app://localhost", "https://shared.example.com"],
                    "allow_credentials": false},
        "string":  {"javascript_origins": ["https://string.example.com"], "allow_credentials": "true"},
        "number":  {"javascript_origins": ["https://number.example.com"], "allow_credentials": 1},
        "null":    {"javascript_origins": ["https://null.example.com"], "allow_credentials": null}
    })");

    OAuthProviders providers;
    load(providers, dir);

    TestModule module;
    module.load_allowed_origins(providers);
    module.add_allowed_origin("https://own.example.com");

    expect_origin(module, "https://absent.example.com", Expect::credentialed);
    expect_origin(module, "https://yes.example.com",    Expect::credentialed);
    expect_origin(module, "https://own.example.com",    Expect::credentialed);
    expect_origin(module, "app://localhost",            Expect::plain);
    // Listed by a client with credentials and by one without: keeps them.
    expect_origin(module, "https://shared.example.com", Expect::credentialed);
    // Present and not a JSON true: no credentials.
    expect_origin(module, "https://string.example.com", Expect::plain);
    expect_origin(module, "https://number.example.com", Expect::plain);
    expect_origin(module, "https://null.example.com",   Expect::plain);
    expect_origin(module, "https://other.example.com",  Expect::refused);
    expect_origin(module, "https://localhost",          Expect::refused);

    // "*" of a client without credentials allows any origin, credentials to none
    // but those another client lists; the providers are read live.
    write(file, R"({
        "any": {"javascript_origins": ["*"], "allow_credentials": false},
        "web": {"javascript_origins": ["https://web.example.com"]}
    })");
    load(providers, dir);
    expect_origin(module, "https://other.example.com", Expect::plain);
    expect_origin(module, "https://web.example.com",   Expect::credentialed);

    // One by one, not recursively: what the test did not write stays.
    std::error_code ec;
    fs::remove(file, ec);
    check(!ec, "remove " + file.string());
    fs::remove(dir, ec);
    check(!ec, "remove " + dir.string());

    if (g_failed == 0)
        std::printf("cors_credentials_test: PASS\n");
    return g_failed == 0 ? 0 : 1;
}
