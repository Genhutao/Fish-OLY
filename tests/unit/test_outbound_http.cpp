#include <oly/net/outbound_http.hpp>

#include "support/http_test_server.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <filesystem>
#include <mutex>
#include <string>

using namespace oly;

namespace {

std::filesystem::path fixture_dir() {
    return std::filesystem::path{__FILE__}.parent_path().parent_path() / "fixtures";
}

test::HttpTestServerOptions tls_options() {
    test::HttpTestServerOptions options;
    options.tls = true;
    options.cert_file = fixture_dir() / "tls_cert.pem";
    options.key_file = fixture_dir() / "tls_key.pem";
    return options;
}

}  // namespace

TEST_CASE("outbound URL parsing enforces loopback plaintext and strict shape",
          "[net][http]") {
    auto parsed = net::parse_outbound_url("https://Example.COM:8443/path/../x?q=1#frag");
    REQUIRE(parsed.has_value());
    CHECK(parsed->scheme == "https");
    CHECK(parsed->host == "example.com");
    CHECK(parsed->port == 8443);
    CHECK(parsed->target == "/path/../x?q=1");
    CHECK(parsed->host_header == "example.com:8443");

    parsed = net::parse_outbound_url("https://example.com");
    REQUIRE(parsed.has_value());
    CHECK(parsed->port == 443);
    CHECK(parsed->target == "/");
    CHECK(parsed->host_header == "example.com");

    parsed = net::parse_outbound_url("https://example.com?x=1");
    REQUIRE(parsed.has_value());
    CHECK(parsed->target == "/?x=1");

    parsed = net::parse_outbound_url("http://127.0.0.1:8080/x");
    REQUIRE(parsed.has_value());
    CHECK(parsed->port == 8080);
    parsed = net::parse_outbound_url("http://LOCALHOST/x");
    REQUIRE(parsed.has_value());
    CHECK(parsed->host == "localhost");
    parsed = net::parse_outbound_url("http://[::1]:9000/x");
    REQUIRE(parsed.has_value());
    CHECK(parsed->host == "::1");
    CHECK(parsed->host_header == "[::1]:9000");
    parsed = net::parse_outbound_url("http://[0:0:0:0:0:0:0:1]/");
    REQUIRE(parsed.has_value());
    CHECK(parsed->host == "::1");

    const auto expect_error = [](const std::string& url, const char* code) {
        auto result = net::parse_outbound_url(url);
        INFO(url);
        REQUIRE_FALSE(result.has_value());
        CHECK(result.error().code == code);
    };
    expect_error("http://example.com/", "net.http.plaintext_forbidden");
    expect_error("http://10.0.0.1/", "net.http.plaintext_forbidden");
    expect_error("ftp://example.com/", "net.http.url_invalid");
    expect_error("https:///path", "net.http.url_invalid");
    expect_error("https://user:pass@example.com/", "net.http.url_invalid");
    expect_error("http://127.0.0.1@evil.example/", "net.http.url_invalid");
    expect_error("https://example.com:0/", "net.http.url_invalid");
    expect_error("https://example.com:65536/", "net.http.url_invalid");
    expect_error("https://example.com:abc/", "net.http.url_invalid");
    expect_error("https://example.com:/", "net.http.url_invalid");
    expect_error("https://example.com:443:/", "net.http.url_invalid");
    expect_error("https://exa mple.com/", "net.http.url_invalid");
    expect_error("https://example.com/a b", "net.http.url_invalid");
    expect_error("https://example.com/a\\b", "net.http.url_invalid");
    expect_error("https://example.com/" + std::string(1100, 'a'), "net.http.url_invalid");
    expect_error("https://example.com/" + std::string(2500, 'a'), "net.http.url_invalid");
    expect_error(std::string(2100, 'a'), "net.http.url_invalid");
    expect_error("https://999.1.1.1/", "net.http.url_invalid");
    expect_error("https://exa_mple.com/", "net.http.url_invalid");
}

TEST_CASE("outbound HTTP GET returns status and body and enforces size limits",
          "[net][http]") {
    test::HttpTestServer server(
        [](const std::string_view method, const std::string_view target) {
            test::HttpTestReply reply;
            if (method == "GET" && target == "/v1/test?q=1") {
                reply.status = 200;
                reply.body = "hello";
            } else if (target == "/missing") {
                reply.status = 404;
                reply.body = "nope";
            } else if (target == "/big-body") {
                reply.status = 200;
                reply.body = std::string(64, 'x');
            } else if (target == "/big-header") {
                reply.status = 200;
                reply.headers.emplace_back("X-Big", std::string(1024, 'h'));
                reply.body = "ok";
            } else {
                reply.status = 400;
                reply.body = "bad target";
            }
            return reply;
        });
    REQUIRE(server.error().empty());
    REQUIRE(server.start());
    const std::string base = server.base_url();

    auto ok = net::outbound_http_get(base + "/v1/test?q=1");
    REQUIRE(ok.has_value());
    CHECK(ok->status == 200);
    CHECK(ok->body == "hello");
    CHECK_FALSE(ok->redirected);
    CHECK(ok->final_url == base + "/v1/test?q=1");
    CHECK(server.requests() == 1);

    auto missing = net::outbound_http_get(base + "/missing");
    REQUIRE(missing.has_value());
    CHECK(missing->status == 404);
    CHECK(missing->body == "nope");

    net::OutboundHttpGetOptions small_body;
    small_body.max_response_bytes = 16;
    auto too_big = net::outbound_http_get(base + "/big-body", small_body);
    REQUIRE_FALSE(too_big.has_value());
    CHECK(too_big.error().code == "net.http.response_too_large");

    net::OutboundHttpGetOptions small_headers;
    small_headers.max_header_bytes = 256;
    auto header_big = net::outbound_http_get(base + "/big-header", small_headers);
    REQUIRE_FALSE(header_big.has_value());
    CHECK(header_big.error().code == "net.http.header_too_large");

    net::OutboundHttpGetOptions bad_options;
    bad_options.timeout = std::chrono::milliseconds{0};
    auto invalid = net::outbound_http_get(base + "/v1/test?q=1", bad_options);
    REQUIRE_FALSE(invalid.has_value());
    CHECK(invalid.error().code == "net.http.options_invalid");

    auto plain = net::outbound_http_get("http://example.com/");
    REQUIRE_FALSE(plain.has_value());
    CHECK(plain.error().code == "net.http.plaintext_forbidden");
}

TEST_CASE("outbound HTTP GET follows bounded redirects and rejects downgrade or plaintext targets",
          "[net][http]") {
    test::HttpTestServer server([](const std::string_view, const std::string_view target) {
        test::HttpTestReply reply;
        if (target == "/a") {
            reply.status = 302;
            reply.headers.emplace_back("Location", "/dir/b");
        } else if (target == "/dir/b") {
            reply.status = 301;
            reply.headers.emplace_back("Location", "c?x=1");
        } else if (target == "/dir/c?x=1") {
            reply.status = 200;
            reply.body = "final";
        } else if (target == "/loop") {
            reply.status = 307;
            reply.headers.emplace_back("Location", "/loop");
        } else if (target == "/to-plain") {
            reply.status = 302;
            reply.headers.emplace_back("Location", "http://example.com/elsewhere");
        } else if (target == "/no-location") {
            reply.status = 303;
            reply.body = "no target";
        } else {
            reply.status = 404;
        }
        return reply;
    });
    REQUIRE(server.error().empty());
    REQUIRE(server.start());
    const std::string base = server.base_url();

    auto followed = net::outbound_http_get(base + "/a");
    REQUIRE(followed.has_value());
    CHECK(followed->status == 200);
    CHECK(followed->body == "final");
    CHECK(followed->redirected);
    CHECK(followed->final_url == base + "/dir/c?x=1");
    CHECK(server.requests() == 3);

    net::OutboundHttpGetOptions one_hop;
    one_hop.max_redirects = 1;
    auto loop = net::outbound_http_get(base + "/loop", one_hop);
    REQUIRE_FALSE(loop.has_value());
    CHECK(loop.error().code == "net.http.redirect_limit");

    auto plain = net::outbound_http_get(base + "/to-plain");
    REQUIRE_FALSE(plain.has_value());
    CHECK(plain.error().code == "net.http.redirect_invalid");

    auto no_location = net::outbound_http_get(base + "/no-location");
    REQUIRE(no_location.has_value());
    CHECK(no_location->status == 303);
    CHECK(no_location->body == "no target");
    CHECK_FALSE(no_location->redirected);
}

TEST_CASE("outbound HTTPS verifies trust and rejects TLS to plaintext redirect",
          "[net][http]") {
    test::HttpTestServer server(
        [](const std::string_view, const std::string_view target) {
            test::HttpTestReply reply;
            if (target == "/secure") {
                reply.status = 200;
                reply.body = "secret-less";
            } else if (target == "/downgrade") {
                reply.status = 302;
                reply.headers.emplace_back("Location", "http://127.0.0.1:1/plain");
            } else {
                reply.status = 404;
            }
            return reply;
        },
        tls_options());
    REQUIRE(server.error().empty());
    REQUIRE(server.start());

    net::OutboundHttpGetOptions trusted;
    trusted.ca_file = fixture_dir() / "tls_cert.pem";
    auto ok = net::outbound_http_get(server.base_url() + "/secure", trusted);
    REQUIRE(ok.has_value());
    CHECK(ok->status == 200);
    CHECK(ok->body == "secret-less");

    net::OutboundHttpGetOptions untrusted;
    auto rejected = net::outbound_http_get(server.base_url() + "/secure", untrusted);
    REQUIRE_FALSE(rejected.has_value());
    CHECK(rejected.error().code == "net.http.tls_failed");

    auto downgrade = net::outbound_http_get(server.base_url() + "/downgrade", trusted);
    REQUIRE_FALSE(downgrade.has_value());
    CHECK(downgrade.error().code == "net.http.redirect_invalid");
}

TEST_CASE("outbound HTTP POST sends bounded form payloads and never follows redirects",
          "[net][http]") {
    std::mutex mu;
    std::string last_method;
    std::string last_target;
    std::string last_body;
    std::string last_content_type;
    std::string last_authorization;
    std::string last_accept;
    std::uint64_t hits = 0;
    test::HttpTestServer server(test::HttpTestServer::FullHandler(
        [&](const test::HttpTestRequest& request) {
            test::HttpTestReply reply;
            std::lock_guard lock(mu);
            ++hits;
            last_method = request.method;
            last_target = request.target;
            last_body = request.body;
            last_content_type = request.header("content-type");
            last_authorization = request.header("authorization");
            last_accept = request.header("accept");
            if (request.target == "/token") {
                reply.status = 200;
                reply.body = R"({"ok":true})";
            } else if (request.target == "/redirect") {
                reply.status = 302;
                reply.headers.emplace_back("Location", "/token");
                reply.body = "moved";
            } else if (request.target == "/huge") {
                reply.status = 200;
                reply.body = std::string(64, 'x');
            } else {
                reply.status = 400;
                reply.body = "bad";
            }
            return reply;
        }));
    REQUIRE(server.error().empty());
    REQUIRE(server.start());
    const std::string base = server.base_url();

    net::OutboundHttpPostOptions options;
    options.authorization = "Basic dXNlcjpwYXNz";
    auto ok = net::outbound_http_post(base + "/token", "grant_type=authorization_code&code=a%2Bb",
                                      options);
    REQUIRE(ok.has_value());
    CHECK(ok->status == 200);
    CHECK(ok->body == R"({"ok":true})");
    CHECK_FALSE(ok->redirected);
    CHECK(ok->final_url == base + "/token");
    {
        std::lock_guard lock(mu);
        CHECK(last_method == "POST");
        CHECK(last_target == "/token");
        CHECK(last_body == "grant_type=authorization_code&code=a%2Bb");
        CHECK(last_content_type == "application/x-www-form-urlencoded");
        CHECK(last_authorization == "Basic dXNlcjpwYXNz");
        CHECK(last_accept == "application/json");
        CHECK(hits == 1);
    }

    // 302 is returned to the caller as-is: POST never follows redirects.
    auto redirect = net::outbound_http_post(base + "/redirect", "a=1");
    REQUIRE(redirect.has_value());
    CHECK(redirect->status == 302);
    CHECK(redirect->body == "moved");
    CHECK_FALSE(redirect->redirected);
    CHECK(server.requests() == 2);

    // Custom content type and no Authorization header.
    net::OutboundHttpPostOptions text_options;
    text_options.content_type = "text/plain";
    auto plain = net::outbound_http_post(base + "/token", "hello", text_options);
    REQUIRE(plain.has_value());
    {
        std::lock_guard lock(mu);
        CHECK(last_content_type == "text/plain");
        CHECK(last_authorization.empty());
    }

    // Request size limit is enforced before any network IO.
    net::OutboundHttpPostOptions small_request;
    small_request.max_request_bytes = 8;
    const auto before = server.requests();
    auto too_large = net::outbound_http_post(base + "/token", "0123456789", small_request);
    REQUIRE_FALSE(too_large.has_value());
    CHECK(too_large.error().code == "net.http.request_too_large");
    CHECK(server.requests() == before);

    // Header/option validation rejects injection and invalid limits.
    net::OutboundHttpPostOptions bad_auth;
    bad_auth.authorization = "Basic x\r\nInjected: 1";
    auto injected = net::outbound_http_post(base + "/token", "a=1", bad_auth);
    REQUIRE_FALSE(injected.has_value());
    CHECK(injected.error().code == "net.http.options_invalid");
    net::OutboundHttpPostOptions bad_content_type;
    bad_content_type.content_type.clear();
    auto no_ct = net::outbound_http_post(base + "/token", "a=1", bad_content_type);
    REQUIRE_FALSE(no_ct.has_value());
    CHECK(no_ct.error().code == "net.http.options_invalid");
    net::OutboundHttpPostOptions bad_timeout;
    bad_timeout.timeout = std::chrono::milliseconds{0};
    auto timeout = net::outbound_http_post(base + "/token", "a=1", bad_timeout);
    REQUIRE_FALSE(timeout.has_value());
    CHECK(timeout.error().code == "net.http.options_invalid");

    // Response size limit applies to POST too.
    net::OutboundHttpPostOptions small_response;
    small_response.max_response_bytes = 8;
    auto huge = net::outbound_http_post(base + "/huge", "a=1", small_response);
    REQUIRE_FALSE(huge.has_value());
    CHECK(huge.error().code == "net.http.response_too_large");

    // Non-loopback plaintext targets are rejected exactly like GET.
    auto plaintext = net::outbound_http_post("http://example.com/token", "a=1");
    REQUIRE_FALSE(plaintext.has_value());
    CHECK(plaintext.error().code == "net.http.plaintext_forbidden");
}

TEST_CASE("outbound HTTP GET enforces a total timeout", "[net][http]") {
    test::HttpTestServer server([](const std::string_view, const std::string_view) {
        test::HttpTestReply reply;
        reply.status = 200;
        reply.body = "late";
        reply.delay = std::chrono::milliseconds{600};
        return reply;
    });
    REQUIRE(server.error().empty());
    REQUIRE(server.start());
    net::OutboundHttpGetOptions options;
    options.timeout = std::chrono::milliseconds{120};
    const auto started = std::chrono::steady_clock::now();
    auto result = net::outbound_http_get(server.base_url() + "/slow", options);
    const auto elapsed = std::chrono::steady_clock::now() - started;
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().code == "net.http.timeout");
    CHECK(elapsed < std::chrono::milliseconds{1500});
}
