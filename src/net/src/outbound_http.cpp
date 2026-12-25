#include "oly/net/outbound_http.hpp"

#include "oly/rpc/tls.hpp"

#include <boost/asio/connect.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ssl/stream.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/core/tcp_stream.hpp>
#include <boost/beast/http.hpp>

#include <openssl/ssl.h>

#include <algorithm>
#include <cctype>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace oly::net {
namespace {

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
using tcp = asio::ip::tcp;

Error net_error(const char* code, const char* message) {
    return Error{code, message};
}

// One outbound request shape: GET (empty) or a bounded POST form payload. Redirects are
// resolved only by the GET driver; POST performs exactly one hop.
struct RequestSpec {
    bool post{false};
    std::string_view body;
    std::string_view content_type;
    std::string_view authorization;
};

bool is_digit(const char c) noexcept {
    return c >= '0' && c <= '9';
}

bool all_digits_dots(const std::string_view host) noexcept {
    if (host.empty()) return false;
    for (const char c : host) {
        if (!is_digit(c) && c != '.') return false;
    }
    return true;
}

std::string ascii_lower(std::string value) {
    for (char& c : value) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return value;
}

bool valid_dns_name(const std::string_view host) noexcept {
    if (host.empty() || host.size() > 253) return false;
    if (host.front() == '.' || host.back() == '.') return false;
    std::size_t label = 0;
    for (const char c : host) {
        if (c == '.') {
            if (label == 0 || label > 63) return false;
            label = 0;
            continue;
        }
        const bool ok = (c >= 'a' && c <= 'z') || is_digit(c) || c == '-';
        if (!ok) return false;
        ++label;
    }
    return label > 0 && label <= 63;
}

bool is_loopback_host(const std::string& host) noexcept {
    if (host == "localhost") return true;
    if (host == "::1") return true;
    return host.rfind("127.", 0) == 0;
}

// RFC 3986 remove_dot_segments for the path portion; query is preserved verbatim.
std::string normalize_path(const std::string& path_and_query) {
    const auto query_pos = path_and_query.find('?');
    const std::string path = path_and_query.substr(0, query_pos);
    const std::string query =
        query_pos == std::string::npos ? std::string{} : path_and_query.substr(query_pos);
    const bool absolute = !path.empty() && path.front() == '/';
    const bool trailing_slash = !path.empty() && path.back() == '/';
    std::vector<std::string> segments;
    std::size_t start = absolute ? 1 : 0;
    while (start <= path.size()) {
        const auto slash = path.find('/', start);
        const std::string segment = path.substr(
            start, slash == std::string::npos ? std::string::npos : slash - start);
        if (segment == "..") {
            if (!segments.empty()) segments.pop_back();
        } else if (!segment.empty() && segment != ".") {
            segments.push_back(segment);
        }
        if (slash == std::string::npos) break;
        start = slash + 1;
    }
    std::string out = absolute ? "/" : "";
    for (std::size_t i = 0; i < segments.size(); ++i) {
        if (i != 0) out.push_back('/');
        out += segments[i];
    }
    if (trailing_slash && (out.empty() || out.back() != '/')) out.push_back('/');
    if (out.empty()) out = "/";
    out += query;
    return out;
}

std::string origin_of(const OutboundUrl& url) {
    std::string out = url.scheme + "://";
    if (url.host.find(':') != std::string::npos) {
        out += "[" + url.host + "]";
    } else {
        out += url.host;
    }
    out += ":" + std::to_string(url.port);
    return out;
}

std::string resolve_location(const OutboundUrl& base, const std::string_view location) {
    if (location.empty()) return {};
    if (location.starts_with("http://") || location.starts_with("https://")) {
        return std::string(location);
    }
    if (location.starts_with("//")) return base.scheme + ":" + std::string(location);
    const auto origin = origin_of(base);
    if (location.front() == '/') return origin + std::string(location);
    if (location.front() == '?') {
        const auto q = base.target.find('?');
        const std::string path =
            q == std::string::npos ? base.target : base.target.substr(0, q);
        return origin + path + std::string(location);
    }
    std::string dir = base.target;
    if (const auto q = dir.find('?'); q != std::string::npos) dir.resize(q);
    const auto slash = dir.rfind('/');
    dir.resize(slash == std::string::npos ? 0 : slash + 1);
    return origin + normalize_path(dir + std::string(location));
}

bool is_redirect_status(const unsigned status) noexcept {
    return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

template <typename Stream>
auto& lowest_tcp(Stream& stream) {
    if constexpr (std::is_same_v<Stream, beast::tcp_stream>) {
        return stream;
    } else {
        return stream.next_layer();
    }
}

struct RawResponse {
    unsigned status{0};
    bool has_location{false};
    std::string location;
    std::string body;
};

template <typename Stream>
struct Hop {
    asio::io_context& ioc;
    Stream& stream;
    const OutboundUrl& url;
    const OutboundHttpGetOptions& options;
    const RequestSpec& spec;
    tcp::resolver resolver;
    asio::steady_timer timer;
    beast::flat_buffer buffer;
    http::response_parser<http::string_body> parser;
    http::request<http::string_body> request;

    bool tls;
    bool done{false};
    bool timed_out{false};
    const char* failure{nullptr};
    unsigned status{0};
    bool has_location{false};
    std::string location;
    std::string body;

    Hop(asio::io_context& io, Stream& stream_ref, const OutboundUrl& parsed_url,
        const OutboundHttpGetOptions& opts, const bool use_tls, const RequestSpec& request_spec)
        : ioc(io),
          stream(stream_ref),
          url(parsed_url),
          options(opts),
          spec(request_spec),
          resolver(io),
          timer(io),
          tls(use_tls) {
        parser.header_limit(static_cast<std::uint32_t>(options.max_header_bytes));
        parser.body_limit(static_cast<std::uint64_t>(options.max_response_bytes));
    }

    void close_socket() {
        boost::system::error_code ignored;
        lowest_tcp(stream).socket().close(ignored);
    }

    void finish(const char* fail) {
        if (done) return;
        done = true;
        failure = fail;
        boost::system::error_code ignored;
        timer.cancel();
        lowest_tcp(stream).socket().close(ignored);
    }

    void start() {
        timer.expires_after(options.timeout);
        timer.async_wait([this](const boost::system::error_code ec) {
            if (ec || done) return;
            timed_out = true;
            resolver.cancel();
            boost::system::error_code ignored;
            lowest_tcp(stream).socket().close(ignored);
            finish("net.http.timeout");
        });
        resolver.async_resolve(url.host, std::to_string(url.port),
                               [this](const boost::system::error_code ec,
                                      const tcp::resolver::results_type& results) {
                                   if (done) return;
                                   if (ec) {
                                       finish(timed_out ? "net.http.timeout"
                                                        : "net.http.dns_failed");
                                       return;
                                   }
                                   if (results.empty()) {
                                       finish("net.http.dns_failed");
                                       return;
                                   }
                                   asio::async_connect(
                                       lowest_tcp(stream).socket(), results,
                                       [this](const boost::system::error_code ec2,
                                              const tcp::endpoint&) {
                                           if (done) return;
                                           if (ec2) {
                                               finish(timed_out ? "net.http.timeout"
                                                                : "net.http.connect_failed");
                                               return;
                                           }
                                           if (tls) {
                                               on_connected_tls();
                                           } else {
                                               send();
                                           }
                                       });
                               });
    }

    void on_connected_tls() {
        if constexpr (std::is_same_v<Stream, beast::tcp_stream>) {
            send();
        } else {
            // SNI must be a DNS name; IP literals are verified by host_name_verification.
            boost::system::error_code ip_ec;
            (void)asio::ip::make_address(url.host, ip_ec);
            if (ip_ec) {
                (void)SSL_set_tlsext_host_name(stream.native_handle(), url.host.c_str());
            }
            stream.async_handshake(asio::ssl::stream_base::client,
                                   [this](const boost::system::error_code ec) {
                                       if (done) return;
                                       if (ec) {
                                           finish(timed_out ? "net.http.timeout"
                                                            : "net.http.tls_failed");
                                           return;
                                       }
                                       send();
                                   });
        }
    }

    void send() {
        request.method(spec.post ? http::verb::post : http::verb::get);
        request.target(url.target);
        request.version(11);
        request.set(http::field::host, url.host_header);
        request.set(http::field::user_agent, "oly-net/1");
        request.set(http::field::accept, "application/json");
        request.set(http::field::connection, "close");
        if (spec.post) {
            request.set(http::field::content_type, spec.content_type);
            if (!spec.authorization.empty()) {
                request.set(http::field::authorization, spec.authorization);
            }
            request.body() = std::string{spec.body};
            request.prepare_payload();
        }
        http::async_write(stream, request,
                          [this](const boost::system::error_code ec, const std::size_t) {
                              if (done) return;
                              if (ec) {
                                  finish(timed_out ? "net.http.timeout" : "net.http.write_failed");
                                  return;
                              }
                              recv();
                          });
    }

    void recv() {
        http::async_read(stream, buffer, parser,
                         [this](const boost::system::error_code ec, const std::size_t) {
                             if (done) return;
                             if (ec) {
                                 if (timed_out) {
                                     finish("net.http.timeout");
                                 } else if (ec == http::error::header_limit) {
                                     finish("net.http.header_too_large");
                                 } else if (ec == http::error::body_limit) {
                                     finish("net.http.response_too_large");
                                 } else if (ec == http::error::end_of_stream ||
                                            ec == asio::error::eof) {
                                     finish("net.http.malformed_response");
                                 } else {
                                     finish("net.http.read_failed");
                                 }
                                 return;
                             }
                             status = parser.get().result_int();
                             const auto location_it = parser.get().find(http::field::location);
                             if (location_it != parser.get().end()) {
                                 has_location = true;
                                 location = std::string(location_it->value());
                             }
                             body = parser.get().body();
                             finish(nullptr);
                         });
    }
};

template <typename Stream>
Result<RawResponse> run_hop(asio::io_context& ioc, Stream& stream, const OutboundUrl& url,
                            const OutboundHttpGetOptions& options, const bool tls,
                            const RequestSpec& spec) {
    Hop<Stream> hop(ioc, stream, url, options, tls, spec);
    hop.start();
    ioc.run();
    if (hop.failure != nullptr) {
        return unexpected(net_error(hop.failure, spec.post
                                                  ? "outbound HTTP POST failed"
                                                  : "outbound HTTP GET failed"));
    }
    RawResponse out;
    out.status = hop.status;
    out.has_location = hop.has_location;
    out.location = std::move(hop.location);
    out.body = std::move(hop.body);
    return out;
}

Result<RawResponse> perform_hop(const OutboundUrl& url, const OutboundHttpGetOptions& options,
                                const RequestSpec& spec) {
    asio::io_context ioc;
    if (url.scheme == "https") {
        rpc::TlsClientOptions tls_options;
        tls_options.ca_file = options.ca_file;
        tls_options.verify_peer = true;
        tls_options.server_name = url.host;
        auto ctx = rpc::make_client_tls(tls_options);
        if (!ctx.has_value()) {
            return unexpected(net_error("net.http.tls_failed",
                                        "outbound TLS trust configuration is invalid"));
        }
        asio::ssl::stream<beast::tcp_stream> stream(ioc, **ctx);
        auto result = run_hop(ioc, stream, url, options, /*tls=*/true, spec);
        if (!result.has_value()) return result;
        boost::system::error_code ignored;
        stream.next_layer().socket().close(ignored);
        return result;
    }
    beast::tcp_stream stream(ioc);
    auto result = run_hop(ioc, stream, url, options, /*tls=*/false, spec);
    if (!result.has_value()) return result;
    boost::system::error_code ignored;
    stream.socket().close(ignored);
    return result;
}

}  // namespace

Result<OutboundUrl> parse_outbound_url(const std::string_view raw) {
    const auto invalid = [] {
        return unexpected(net_error("net.http.url_invalid", "outbound URL is invalid"));
    };
    if (raw.empty() || raw.size() > kMaxOutboundUrlChars) return invalid();
    std::string url{raw};
    if (const auto fragment = url.find('#'); fragment != std::string::npos) {
        url.resize(fragment);
    }
    for (const char ch : url) {
        const auto c = static_cast<unsigned char>(ch);
        if (c <= 0x20 || c >= 0x7f) return invalid();
    }
    const auto scheme_sep = url.find("://");
    if (scheme_sep == std::string::npos || scheme_sep == 0) return invalid();
    const std::string scheme = ascii_lower(url.substr(0, scheme_sep));
    if (scheme != "http" && scheme != "https") return invalid();
    const std::size_t authority_start = scheme_sep + 3;
    const auto authority_end = url.find_first_of("/?", authority_start);
    const std::string authority =
        url.substr(authority_start, authority_end == std::string::npos
                                        ? std::string::npos
                                        : authority_end - authority_start);
    if (authority.empty() || authority.find('@') != std::string::npos) return invalid();
    std::string remainder =
        authority_end == std::string::npos ? std::string{} : url.substr(authority_end);

    std::string host;
    std::string port_text;
    bool ipv6 = false;
    if (authority.front() == '[') {
        const auto close = authority.find(']');
        if (close == std::string::npos) return invalid();
        const std::string inside = authority.substr(1, close - 1);
        boost::system::error_code ec;
        const auto addr = asio::ip::make_address_v6(inside, ec);
        if (ec) return invalid();
        host = addr.to_string();
        ipv6 = true;
        const std::string after = authority.substr(close + 1);
        if (!after.empty()) {
            if (after.front() != ':') return invalid();
            port_text = after.substr(1);
        }
    } else {
        const auto colon = authority.find(':');
        if (colon != std::string::npos) {
            if (authority.find(':', colon + 1) != std::string::npos) return invalid();
            host = ascii_lower(authority.substr(0, colon));
            port_text = authority.substr(colon + 1);
        } else {
            host = ascii_lower(authority);
        }
    }
    if (host.empty()) return invalid();
    if (!ipv6) {
        if (all_digits_dots(host)) {
            boost::system::error_code ec;
            const auto addr = asio::ip::make_address_v4(host, ec);
            if (ec) return invalid();
            host = addr.to_string();
        } else if (!valid_dns_name(host)) {
            return invalid();
        }
    }

    const std::uint16_t default_port = scheme == "https" ? 443 : 80;
    std::uint16_t port = default_port;
    if (!port_text.empty()) {
        if (port_text.size() > 5) return invalid();
        std::uint32_t value = 0;
        for (const char c : port_text) {
            if (!is_digit(c)) return invalid();
            value = value * 10 + static_cast<std::uint32_t>(c - '0');
        }
        if (value == 0 || value > 65535) return invalid();
        port = static_cast<std::uint16_t>(value);
    } else if (authority.find(':') != std::string::npos && !ipv6) {
        return invalid();
    } else if (ipv6 && authority.back() == ':') {
        return invalid();
    }

    if (remainder.empty()) {
        remainder = "/";
    } else if (remainder.front() == '?') {
        remainder.insert(remainder.begin(), '/');
    } else if (remainder.front() != '/') {
        return invalid();
    }
    if (remainder.size() > kMaxOutboundTargetChars) return invalid();
    if (remainder.find('\\') != std::string::npos) return invalid();

    OutboundUrl out;
    out.scheme = scheme;
    out.host = host;
    out.port = port;
    out.target = remainder;
    out.host_header = ipv6 ? "[" + host + "]" : host;
    if (port != default_port) out.host_header += ":" + std::to_string(port);
    if (scheme == "http" && !is_loopback_host(host)) {
        return unexpected(net_error("net.http.plaintext_forbidden",
                                    "outbound http is only allowed for loopback hosts"));
    }
    return out;
}

Result<OutboundHttpResponse> outbound_http_get(const std::string_view url,
                                               const OutboundHttpGetOptions& options) {
    if (options.timeout.count() <= 0 || options.max_response_bytes == 0 ||
        options.max_header_bytes == 0 || options.max_header_bytes > 16u << 20) {
        return unexpected(net_error("net.http.options_invalid",
                                    "outbound HTTP options are invalid"));
    }
    std::string current{url};
    bool redirected = false;
    for (std::size_t hop = 0; hop <= options.max_redirects; ++hop) {
        auto parsed = parse_outbound_url(current);
        if (!parsed.has_value()) {
            if (hop == 0) return unexpected(parsed.error());
            return unexpected(net_error("net.http.redirect_invalid",
                                        "redirect target URL is invalid"));
        }
        Result<RawResponse> raw = [&]() -> Result<RawResponse> {
            try {
                return perform_hop(*parsed, options, RequestSpec{});
            } catch (...) {
                return unexpected(net_error("net.http.internal_error",
                                            "outbound HTTP GET failed"));
            }
        }();
        if (!raw.has_value()) return unexpected(raw.error());
        if (is_redirect_status(raw->status) && raw->has_location) {
            if (hop >= options.max_redirects) {
                return unexpected(net_error("net.http.redirect_limit",
                                            "outbound redirect limit exceeded"));
            }
            const std::string next = resolve_location(*parsed, raw->location);
            auto next_parsed = parse_outbound_url(next);
            if (next.empty() || !next_parsed.has_value()) {
                return unexpected(net_error("net.http.redirect_invalid",
                                            "redirect target URL is invalid"));
            }
            if (parsed->scheme == "https" && next_parsed->scheme != "https") {
                return unexpected(net_error("net.http.redirect_invalid",
                                            "redirect downgrade to plaintext is rejected"));
            }
            current = next;
            redirected = true;
            continue;
        }
        OutboundHttpResponse response;
        response.status = raw->status;
        response.body = std::move(raw->body);
        response.final_url = std::move(current);
        response.redirected = redirected;
        return response;
    }
    return unexpected(net_error("net.http.redirect_limit", "outbound redirect limit exceeded"));
}

Result<OutboundHttpResponse> outbound_http_post(const std::string_view url,
                                                const std::string_view body,
                                                const OutboundHttpPostOptions& options) {
    constexpr std::size_t kMaxRequestBytes = 16u << 20;
    const auto options_invalid = [] {
        return unexpected(net_error("net.http.options_invalid",
                                    "outbound POST options are invalid"));
    };
    if (options.timeout.count() <= 0 || options.max_response_bytes == 0 ||
        options.max_header_bytes == 0 || options.max_header_bytes > (16u << 20) ||
        options.max_request_bytes == 0 || options.max_request_bytes > kMaxRequestBytes) {
        return options_invalid();
    }
    if (options.content_type.empty() || options.content_type.size() > 128) {
        return options_invalid();
    }
    for (const char ch : options.content_type) {
        const auto c = static_cast<unsigned char>(ch);
        if (c < 0x20 || c > 0x7e) return options_invalid();
    }
    if (options.authorization.size() > 4096) return options_invalid();
    for (const char ch : options.authorization) {
        const auto c = static_cast<unsigned char>(ch);
        if (c < 0x20 || c > 0x7e) return options_invalid();
    }
    if (body.size() > options.max_request_bytes) {
        return unexpected(net_error("net.http.request_too_large",
                                    "outbound POST body exceeds the request limit"));
    }
    auto parsed = parse_outbound_url(url);
    if (!parsed.has_value()) return unexpected(parsed.error());

    OutboundHttpGetOptions hop_options;
    hop_options.max_response_bytes = options.max_response_bytes;
    hop_options.max_header_bytes = options.max_header_bytes;
    hop_options.timeout = options.timeout;
    hop_options.ca_file = options.ca_file;

    RequestSpec spec;
    spec.post = true;
    spec.body = body;
    spec.content_type = options.content_type;
    spec.authorization = options.authorization;
    Result<RawResponse> raw = [&]() -> Result<RawResponse> {
        try {
            return perform_hop(*parsed, hop_options, spec);
        } catch (...) {
            return unexpected(net_error("net.http.internal_error",
                                        "outbound HTTP POST failed"));
        }
    }();
    if (!raw.has_value()) return unexpected(raw.error());
    // Redirects are never followed for POST: a 3xx is returned to the caller as-is.
    OutboundHttpResponse response;
    response.status = raw->status;
    response.body = std::move(raw->body);
    response.final_url = std::string{url};
    response.redirected = false;
    return response;
}

}  // namespace oly::net
