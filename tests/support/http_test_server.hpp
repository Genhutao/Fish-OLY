// Test support: loopback HTTP/1.1 stub (plain or TLS) that serves one request per
// connection synchronously on a single accept thread. Test-only; never production code.
#pragma once

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/socket_base.hpp>
#include <boost/asio/ssl/context.hpp>
#include <boost/asio/ssl/stream.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/core/tcp_stream.hpp>
#include <boost/beast/http.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace oly::test {

struct HttpTestReply {
    unsigned status{200};
    std::string content_type{"application/json"};
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
    std::chrono::milliseconds delay{0};  // test-only: delay before writing response
};

// Full request snapshot for handlers that must inspect headers/body (e.g. OIDC token
// endpoint form validation and Basic client authentication). Header names are lowercase.
struct HttpTestRequest {
    std::string method;
    std::string target;
    std::string body;
    std::vector<std::pair<std::string, std::string>> headers;

    [[nodiscard]] std::string header(std::string_view name) const {
        std::string key{name};
        for (char& ch : key) {
            if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
        }
        for (const auto& [header_name, value] : headers) {
            if (header_name == key) return value;
        }
        return {};
    }
};

struct HttpTestServerOptions {
    bool tls{false};
    std::filesystem::path cert_file;
    std::filesystem::path key_file;
};

class HttpTestServer final {
public:
    using Handler =
        std::function<HttpTestReply(std::string_view method, std::string_view target)>;
    using FullHandler = std::function<HttpTestReply(const HttpTestRequest& request)>;

    HttpTestServer(Handler handler, HttpTestServerOptions options = {})
        : handler_(std::move(handler)), options_(std::move(options)), acceptor_(io_) {
        initialize();
    }

    HttpTestServer(FullHandler handler, HttpTestServerOptions options = {})
        : full_handler_(std::move(handler)), options_(std::move(options)), acceptor_(io_) {
        initialize();
    }

    ~HttpTestServer() { stop(); }

    HttpTestServer(const HttpTestServer&) = delete;
    HttpTestServer& operator=(const HttpTestServer&) = delete;

    bool start() {
        if (!error_.empty() || started_) return error_.empty();
        started_ = true;
        thread_ = std::thread([this] { serve(); });
        return true;
    }

    [[nodiscard]] const std::string& error() const { return error_; }
    [[nodiscard]] std::uint16_t port() const noexcept { return port_; }
    [[nodiscard]] std::uint64_t requests() const noexcept {
        return requests_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::string base_url() const {
        return std::string{options_.tls ? "https://localhost:" : "http://127.0.0.1:"} +
               std::to_string(port_);
    }

    void set_handler(Handler handler) {
        std::lock_guard lock(handler_mu_);
        handler_ = std::move(handler);
    }

    void set_full_handler(FullHandler handler) {
        std::lock_guard lock(handler_mu_);
        full_handler_ = std::move(handler);
    }

    void stop() {
        if (!started_) {
            boost::system::error_code ignored;
            acceptor_.close(ignored);
            return;
        }
        stop_.store(true, std::memory_order_release);
        // Wake the blocking accept with a loopback connection.
        boost::system::error_code ec;
        boost::asio::ip::tcp::socket wake(acceptor_.get_executor());
        wake.connect(boost::asio::ip::tcp::endpoint(boost::asio::ip::make_address("127.0.0.1"),
                                                    port_),
                     ec);
        if (thread_.joinable()) thread_.join();
        boost::system::error_code ignored;
        acceptor_.close(ignored);
        started_ = false;
    }

private:
    void initialize() {
        namespace asio = boost::asio;
        using tcp = asio::ip::tcp;
        boost::system::error_code ec;
        const tcp::endpoint endpoint(asio::ip::make_address("127.0.0.1"), 0);
        acceptor_.open(endpoint.protocol(), ec);
        if (!ec) acceptor_.set_option(asio::socket_base::reuse_address(true), ec);
        if (!ec) acceptor_.bind(endpoint, ec);
        if (!ec) acceptor_.listen(asio::socket_base::max_listen_connections, ec);
        if (ec) {
            error_ = "bind failed: " + ec.message();
            return;
        }
        port_ = acceptor_.local_endpoint().port();
        if (options_.tls) {
            ssl_ctx_ = std::make_unique<asio::ssl::context>(asio::ssl::context::tls_server);
            ssl_ctx_->set_options(asio::ssl::context::default_workarounds |
                                      asio::ssl::context::no_sslv2 |
                                      asio::ssl::context::no_sslv3 |
                                      asio::ssl::context::no_tlsv1 |
                                      asio::ssl::context::no_tlsv1_1,
                                  ec);
            if (!ec) ssl_ctx_->use_certificate_chain_file(options_.cert_file.string(), ec);
            if (!ec) {
                ssl_ctx_->use_private_key_file(options_.key_file.string(),
                                               asio::ssl::context::file_format::pem, ec);
            }
            if (ec) {
                error_ = "tls config failed: " + ec.message();
                return;
            }
        }
    }

    template <typename Stream>
    void handle_connection(Stream& stream) {
        namespace beast = boost::beast;
        namespace http = beast::http;
        beast::flat_buffer buffer;
        http::request<http::string_body> request;
        boost::system::error_code ec;
        http::read(stream, buffer, request, ec);
        if (ec) return;
        requests_.fetch_add(1, std::memory_order_relaxed);
        HttpTestRequest info;
        info.method = std::string{request.method_string()};
        info.target = std::string{request.target()};
        info.body = request.body();
        for (const auto& field : request) {
            std::string name{field.name_string()};
            for (char& ch : name) {
                if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
            }
            info.headers.emplace_back(std::move(name), std::string{field.value()});
        }
        Handler handler;
        FullHandler full_handler;
        {
            std::lock_guard lock(handler_mu_);
            handler = handler_;
            full_handler = full_handler_;
        }
        HttpTestReply reply;
        if (full_handler) {
            reply = full_handler(info);
        } else if (handler) {
            reply = handler(info.method, info.target);
        } else {
            reply.status = 500;
            reply.body = "no handler";
        }
        if (reply.delay.count() > 0) {
            std::this_thread::sleep_for(reply.delay);
        }
        http::response<http::string_body> response{
            static_cast<http::status>(reply.status), request.version()};
        response.set(http::field::server, "oly-test");
        response.set(http::field::content_type, reply.content_type);
        for (const auto& [name, value] : reply.headers) response.set(name, value);
        response.keep_alive(false);
        response.body() = std::move(reply.body);
        response.prepare_payload();
        http::write(stream, response, ec);
        if constexpr (std::is_same_v<Stream, boost::beast::tcp_stream>) {
            stream.socket().shutdown(boost::asio::ip::tcp::socket::shutdown_both, ec);
        } else {
            stream.next_layer().shutdown(boost::asio::ip::tcp::socket::shutdown_both, ec);
        }
    }

    void serve() {
        namespace asio = boost::asio;
        namespace beast = boost::beast;
        using tcp = asio::ip::tcp;
        while (!stop_.load(std::memory_order_acquire)) {
            boost::system::error_code ec;
            tcp::socket socket(acceptor_.get_executor());
            acceptor_.accept(socket, ec);
            if (ec) {
                if (stop_.load(std::memory_order_acquire)) break;
                continue;
            }
            if (stop_.load(std::memory_order_acquire)) break;
            if (options_.tls) {
                asio::ssl::stream<tcp::socket> stream(std::move(socket), *ssl_ctx_);
                stream.handshake(asio::ssl::stream_base::server, ec);
                if (ec) continue;
                handle_connection(stream);
                stream.shutdown(ec);
            } else {
                beast::tcp_stream stream(std::move(socket));
                handle_connection(stream);
            }
        }
    }

    Handler handler_;
    FullHandler full_handler_;
    HttpTestServerOptions options_;
    std::mutex handler_mu_;
    boost::asio::io_context io_;
    boost::asio::ip::tcp::acceptor acceptor_;
    std::unique_ptr<boost::asio::ssl::context> ssl_ctx_;
    std::thread thread_;
    std::atomic<bool> stop_{false};
    std::atomic<std::uint64_t> requests_{0};
    std::uint16_t port_{0};
    bool started_{false};
    std::string error_;
};

}  // namespace oly::test
