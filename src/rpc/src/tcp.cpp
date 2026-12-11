#include "oly/rpc/tcp.hpp"

#include <boost/asio/read.hpp>
#include <boost/asio/write.hpp>
#include <boost/asio/buffer.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/completion_condition.hpp>
#include <boost/asio/ssl/stream.hpp>
#include <boost/asio/use_awaitable.hpp>

#include <openssl/ssl.h>

#include <algorithm>
#include <chrono>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace oly::rpc {

namespace {

constexpr std::uint8_t kVersion = 2;
constexpr std::size_t kHeaderBytes = 4;
constexpr std::uint32_t kMaxMethodBytes = 4096;
// v2: version(1) + request_id(4) + status(4) + method_len(4) + body_len(4)
constexpr std::size_t kMetaBytes = 17;
// v1 兼容头（无 request_id）
constexpr std::size_t kMetaBytesV1 = 13;

void put_u32(std::string& out, const std::uint32_t v) {
    out.push_back(static_cast<char>((v >> 24) & 0xFF));
    out.push_back(static_cast<char>((v >> 16) & 0xFF));
    out.push_back(static_cast<char>((v >> 8) & 0xFF));
    out.push_back(static_cast<char>(v & 0xFF));
}

std::uint32_t get_u32(const char* p) {
    return (static_cast<std::uint32_t>(static_cast<unsigned char>(p[0])) << 24) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(p[1])) << 16) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(p[2])) << 8) |
           static_cast<std::uint32_t>(static_cast<unsigned char>(p[3]));
}

Result<std::string> encode_frame(const std::uint32_t request_id, const std::string_view method,
                                 const std::uint32_t status, const std::string_view body,
                                 const std::size_t max_frame_bytes) {
    if (method.size() > kMaxMethodBytes) return unexpected(err("rpc:frame", "method too long"));
    const std::size_t payload = kMetaBytes + method.size() + body.size();
    if (payload > max_frame_bytes) return unexpected(err("rpc:frame", "frame too large"));
    std::string out;
    out.reserve(kHeaderBytes + payload);
    put_u32(out, static_cast<std::uint32_t>(payload));
    out.push_back(static_cast<char>(kVersion));
    put_u32(out, request_id);
    put_u32(out, status);
    put_u32(out, static_cast<std::uint32_t>(method.size()));
    put_u32(out, static_cast<std::uint32_t>(body.size()));
    out.append(method);
    out.append(body);
    return out;
}

struct Decoded {
    std::uint32_t request_id = 0;
    std::uint32_t status = 0;
    std::string method;
    std::string body;
};

Result<Decoded> decode_frame(const std::string_view payload) {
    if (payload.size() < kMetaBytesV1) return unexpected(err("rpc:bad-frame", "short meta"));
    const auto version = static_cast<std::uint8_t>(payload[0]);
    if (version != kVersion && version != 1) {
        return unexpected(err("rpc:bad-frame", "version mismatch"));
    }
    Decoded d;
    std::size_t off = 1;
    if (version == kVersion) {
        if (payload.size() < kMetaBytes) return unexpected(err("rpc:bad-frame", "short v2 meta"));
        d.request_id = get_u32(payload.data() + off);
        off += 4;
    }
    d.status = get_u32(payload.data() + off);
    off += 4;
    const auto method_len = get_u32(payload.data() + off);
    off += 4;
    const auto body_len = get_u32(payload.data() + off);
    off += 4;
    if (method_len > kMaxMethodBytes) return unexpected(err("rpc:bad-frame", "method too long"));
    if (off + static_cast<std::size_t>(method_len) + body_len != payload.size()) {
        return unexpected(err("rpc:bad-frame", "length mismatch"));
    }
    d.method.assign(payload.data() + off, method_len);
    off += method_len;
    d.body.assign(payload.data() + off, body_len);
    return d;
}

// ── 同步 IO 原语（模板化：plain socket / ssl::stream 共用）────────────
// 超时定时器与 IO 竞速；close 直接作用于底层 socket（两个流都能拿到）。

template <typename Stream>
bool timed_write(boost::asio::io_context& ioc, Stream& stream, boost::asio::basic_socket<boost::asio::ip::tcp>& sock,
                 const std::string& data, const uint32_t timeout_ms) {
    boost::system::error_code ec;
    bool done = false;
    bool timed_out = false;
    boost::asio::steady_timer timer(ioc);
    timer.expires_after(std::chrono::milliseconds(timeout_ms));
    timer.async_wait([&](const boost::system::error_code& tec) {
        if (tec || done) return;
        timed_out = true;
        boost::system::error_code cec;
        sock.close(cec);
    });
    boost::asio::async_write(stream, boost::asio::buffer(data),
                             [&](const boost::system::error_code& wec, const std::size_t n) {
                                 if (done) return;
                                 done = true;
                                 ec = wec;
                                 if (!ec && n != data.size()) ec = boost::asio::error::broken_pipe;
                                 boost::system::error_code tec;
                                 timer.cancel();
                             });
    ioc.run();
    ioc.restart();
    if (timed_out) ec = boost::asio::error::timed_out;
    return !ec;
}

template <typename Stream>
bool timed_read_exact(boost::asio::io_context& ioc, Stream& stream, boost::asio::basic_socket<boost::asio::ip::tcp>& sock,
                      char* dst, const std::size_t want, const uint32_t timeout_ms) {
    boost::system::error_code ec;
    bool done = false;
    bool timed_out = false;
    boost::asio::steady_timer timer(ioc);
    timer.expires_after(std::chrono::milliseconds(timeout_ms));
    timer.async_wait([&](const boost::system::error_code& tec) {
        if (tec || done) return;
        timed_out = true;
        boost::system::error_code cec;
        sock.close(cec);
    });
    boost::asio::async_read(
        stream, boost::asio::buffer(dst, want), boost::asio::transfer_exactly(want),
        [&](const boost::system::error_code& rec, const std::size_t) {
            if (done) return;
            done = true;
            ec = rec;
            boost::system::error_code tec;
            timer.cancel();
        });
    ioc.run();
    ioc.restart();
    if (timed_out) ec = boost::asio::error::timed_out;
    return !ec;
}

bool timed_connect(boost::asio::io_context& ioc, boost::asio::ip::tcp::socket& sock,
                   const boost::asio::ip::tcp::endpoint& ep, const uint32_t timeout_ms) {
    boost::system::error_code ec;
    bool done = false;
    bool timed_out = false;
    boost::asio::steady_timer timer(ioc);
    timer.expires_after(std::chrono::milliseconds(timeout_ms));
    timer.async_wait([&](const boost::system::error_code& tec) {
        if (tec || done) return;
        timed_out = true;
        boost::system::error_code cec;
        sock.close(cec);
    });
    sock.async_connect(ep, [&](const boost::system::error_code& cec) {
        if (done) return;
        done = true;
        ec = cec;
        boost::system::error_code tec;
        timer.cancel();
    });
    ioc.run();
    ioc.restart();
    if (timed_out) ec = boost::asio::error::timed_out;
    return !ec;
}

bool timed_handshake(boost::asio::io_context& ioc,
                     boost::asio::ssl::stream<boost::asio::ip::tcp::socket>& stream,
                     boost::asio::basic_socket<boost::asio::ip::tcp>& sock,
                     const std::string& server_name, const uint32_t timeout_ms) {
    boost::system::error_code ec;
    bool done = false;
    bool timed_out = false;
    boost::asio::steady_timer timer(ioc);
    timer.expires_after(std::chrono::milliseconds(timeout_ms));
    timer.async_wait([&](const boost::system::error_code& tec) {
        if (tec || done) return;
        timed_out = true;
        boost::system::error_code cec;
        sock.close(cec);
    });
    if (!server_name.empty()) {
        SSL_set_tlsext_host_name(stream.native_handle(), server_name.c_str());
    }
    stream.async_handshake(boost::asio::ssl::stream_base::client,
                           [&](const boost::system::error_code& hec) {
                               if (done) return;
                               done = true;
                               ec = hec;
                               boost::system::error_code tec;
                               timer.cancel();
                           });
    ioc.run();
    ioc.restart();
    if (timed_out) ec = boost::asio::error::timed_out;
    if (ec) std::fprintf(stderr, "DIAG handshake ec=%s\n", ec.message().c_str());
    return !ec;
}

void bump_stat(std::atomic<TcpStats>& s, std::uint64_t TcpStats::* const field,
               const std::uint64_t delta = 1) {
    auto cur = s.load(std::memory_order_relaxed);
    for (;;) {
        auto next = cur;
        next.*field += delta;
        if (s.compare_exchange_weak(cur, next, std::memory_order_relaxed,
                                    std::memory_order_relaxed)) return;
    }
}

struct SlotGuard {
    std::timed_mutex* mu = nullptr;
    SlotGuard() = default;
    explicit SlotGuard(std::timed_mutex& m, const std::chrono::milliseconds wait) : mu(&m) {
        held_ = mu->try_lock_for(wait);
    }
    SlotGuard(const SlotGuard&) = delete;
    SlotGuard& operator=(const SlotGuard&) = delete;
    SlotGuard(SlotGuard&& other) noexcept : mu(other.mu), held_(other.held_) {
        other.mu = nullptr;
        other.held_ = false;
    }
    SlotGuard& operator=(SlotGuard&& other) noexcept {
        if (this == &other) return *this;
        if (held_) mu->unlock();
        mu = other.mu;
        held_ = other.held_;
        other.mu = nullptr;
        other.held_ = false;
        return *this;
    }
    ~SlotGuard() {
        if (held_) mu->unlock();
    }
    explicit operator bool() const noexcept { return held_; }
    bool held_ = false;
};

}   // namespace

// ── TcpTransport 连接池 ────────────────────────────────────────────────

struct TcpTransport::Conn {
    boost::asio::io_context ioc;
    boost::asio::ip::tcp::socket sock{ioc};
    std::unique_ptr<boost::asio::ssl::stream<boost::asio::ip::tcp::socket>> tls;
    std::shared_ptr<boost::asio::ssl::context> tls_ctx;
    std::timed_mutex mu;
    bool connected = false;

    explicit Conn(const std::shared_ptr<boost::asio::ssl::context>& ctx) : tls_ctx(ctx) {}
    // 必须先 connect（用 sock），握手时再让 stream 接管 socket。
    void make_tls() {
        if (tls_ctx != nullptr && tls == nullptr) {
            tls = std::make_unique<boost::asio::ssl::stream<boost::asio::ip::tcp::socket>>(
                std::move(sock), *tls_ctx);
        }
    }
    boost::asio::basic_socket<boost::asio::ip::tcp>& lowest() noexcept {
        return tls != nullptr ? static_cast<boost::asio::basic_socket<boost::asio::ip::tcp>&>(
                                    tls->lowest_layer())
                              : static_cast<boost::asio::basic_socket<boost::asio::ip::tcp>&>(sock);
    }
    boost::asio::ip::tcp::socket& plain_socket() noexcept { return sock; }
};

struct TcpTransport::Pool {
    std::vector<std::unique_ptr<Conn>> slots;
    std::atomic<std::size_t> next{0};
    Pool(const std::size_t n, const std::shared_ptr<boost::asio::ssl::context>& ctx) {
        slots.reserve(n);
        for (std::size_t i = 0; i < n; ++i) slots.push_back(std::make_unique<Conn>(ctx));
    }
};

void TcpTransport::attach_node(std::string node, std::string host, const uint16_t port) {
    const std::string key = node;
    const Node n{std::move(host), port, nullptr};
    for (;;) {
        auto expected = view_.load(std::memory_order_acquire);
        auto next = std::make_shared<Table>(*expected);
        const auto old = next->find(key);
        if (old != next->end() && old->second.host == n.host && old->second.port == n.port) {
            auto kept = n;
            kept.pool = old->second.pool;
            next->insert_or_assign(key, std::move(kept));
        } else {
            auto fresh = n;
            fresh.pool = std::make_shared<Pool>(
                std::max<std::size_t>(1, opt_.max_connections_per_node), opt_.tls_ctx);
            next->insert_or_assign(key, std::move(fresh));
        }
        if (view_.compare_exchange_weak(expected, std::move(next), std::memory_order_release,
                                        std::memory_order_acquire)) return;
    }
}

bool TcpTransport::detach_node(const std::string_view node) {
    for (;;) {
        auto expected = view_.load(std::memory_order_acquire);
        if (expected->find(node) == expected->end()) return false;
        auto next = std::make_shared<Table>(*expected);
        next->erase(std::string{node});
        if (view_.compare_exchange_weak(expected, std::move(next), std::memory_order_release,
                                        std::memory_order_acquire)) return true;
    }
}

std::optional<TcpTransport::Node> TcpTransport::node_of(const std::string_view target) const {
    const auto cur = view_.load(std::memory_order_acquire);
    const auto it = cur->find(target);
    if (it == cur->end()) return std::nullopt;
    return it->second;
}

TcpStats TcpTransport::stats() const noexcept {
    return stats_.load(std::memory_order_relaxed);
}

Result<Response> TcpTransport::call(const std::string_view target, const Request& req) {
    auto many = call_many(target, std::vector<Request>{req});
    if (!many.has_value()) return unexpected(many.error());
    return std::move(many.value().front());
}

Result<std::vector<Response>> TcpTransport::call_many(const std::string_view target,
                                                      const std::vector<Request>& reqs) {
    const auto node = node_of(target);
    if (!node.has_value()) {
        return unexpected(err("rpc:no-route", "节点未注册: " + std::string(target)));
    }
    bump_stat(stats_, &TcpStats::calls);
    const auto fail = [this](const char* code, std::string msg) -> Result<std::vector<Response>> {
        bump_stat(stats_, &TcpStats::failures);
        return unexpected(err(code, std::move(msg)));
    };
    if (reqs.empty()) return std::vector<Response>{};

    std::vector<std::string> frames;
    frames.reserve(reqs.size());
    for (std::size_t i = 0; i < reqs.size(); ++i) {
        auto f = encode_frame(static_cast<std::uint32_t>(i + 1), reqs[i].method, 0,
                              reqs[i].payload, opt_.max_frame_bytes);
        if (!f.has_value()) return fail("rpc:frame", f.error().message);
        frames.push_back(std::move(f.value()));
    }

    boost::system::error_code ec;
    const auto address = boost::asio::ip::make_address(node->host, ec);
    if (ec) return fail("rpc:node-down", "bad node address: " + node->host);

    Pool& pool = *node->pool;
    Conn* conn = nullptr;
    SlotGuard guard;
    // 三段选择：①已连接槽（非阻塞）②空闲新槽（非阻塞）③全忙有界等待。
    for (std::size_t i = 0; i < pool.slots.size() && conn == nullptr; ++i) {
        SlotGuard g(pool.slots[i]->mu, std::chrono::milliseconds{0});
        if (g && pool.slots[i]->connected) {
            conn = pool.slots[i].get();
            guard = std::move(g);
        }
    }
    if (conn == nullptr) {
        for (std::size_t i = 0; i < pool.slots.size() && conn == nullptr; ++i) {
            SlotGuard g(pool.slots[i]->mu, std::chrono::milliseconds{0});
            if (g) {
                conn = pool.slots[i].get();
                guard = std::move(g);
            }
        }
    }
    if (conn == nullptr) {
        const auto start = pool.next.fetch_add(1, std::memory_order_relaxed) % pool.slots.size();
        for (std::size_t i = 0; i < pool.slots.size() && conn == nullptr; ++i) {
            const auto idx = (start + i) % pool.slots.size();
            SlotGuard g(pool.slots[idx]->mu, std::chrono::milliseconds(opt_.connection_wait_ms));
            if (g) {
                conn = pool.slots[idx].get();
                guard = std::move(g);
            }
        }
    }
    if (conn == nullptr) {
        bump_stat(stats_, &TcpStats::pool_busy);
        return fail("rpc:pool-busy", "connection pool exhausted: " + std::string(target));
    }

    const bool reused = conn->connected;
    auto drop = [&] {
        boost::system::error_code ignored;
        conn->lowest().close(ignored);
        conn->tls.reset();   // 下一代连接重建 stream（socket 所有权交还）
        conn->connected = false;
        if (reused) bump_stat(stats_, &TcpStats::stale_drops);
    };

    const boost::asio::ip::tcp::endpoint ep{address, node->port};
    if (!reused) {
        if (!timed_connect(conn->ioc, conn->plain_socket(), ep, opt_.connect_timeout_ms)) {
            drop();
            return fail("rpc:node-down", "connect failed");
        }
        if (conn->tls_ctx != nullptr) {
            conn->make_tls();
            if (!timed_handshake(conn->ioc, *conn->tls, conn->lowest(), node->host,
                                 opt_.handshake_timeout_ms)) {
                drop();
                return fail("rpc:node-down", "TLS handshake failed");
            }
            bump_stat(stats_, &TcpStats::tls_handshakes);
        }
        conn->connected = true;
        bump_stat(stats_, &TcpStats::connections_created);
    }

    auto write_all = [&]() -> bool {
        std::string all;
        for (const auto& f : frames) all += f;
        if (conn->tls != nullptr) {
            return timed_write(conn->ioc, *conn->tls, conn->lowest(), all, opt_.io_timeout_ms);
        }
        return timed_write(conn->ioc, conn->sock, conn->lowest(), all, opt_.io_timeout_ms);
    };
    auto read_exact = [&](char* dst, const std::size_t want) -> bool {
        if (conn->tls != nullptr) {
            return timed_read_exact(conn->ioc, *conn->tls, conn->lowest(), dst, want,
                                    opt_.io_timeout_ms);
        }
        return timed_read_exact(conn->ioc, conn->sock, conn->lowest(), dst, want,
                                opt_.io_timeout_ms);
    };

    if (!write_all()) {
        drop();
        return fail("rpc:node-down", "write failed or timed out");
    }

    std::vector<Response> out(reqs.size());
    std::vector<bool> got(reqs.size(), false);
    for (std::size_t k = 0; k < reqs.size(); ++k) {
        char hdr[kHeaderBytes];
        if (!read_exact(hdr, kHeaderBytes)) {
            drop();
            return fail("rpc:node-down", "read header failed or timed out");
        }
        const auto len = get_u32(hdr);
        if (len == 0 || len > opt_.max_frame_bytes) {
            drop();
            return fail("rpc:bad-frame", "frame length out of range: " + std::to_string(len));
        }
        std::string payload(len, '\0');
        if (!read_exact(payload.data(), payload.size())) {
            drop();
            return fail("rpc:node-down", "read body failed or timed out");
        }
        const auto decoded = decode_frame(payload);
        if (!decoded.has_value()) {
            drop();
            return fail("rpc:bad-frame", decoded.error().message);
        }
        if (decoded->request_id == 0 || decoded->request_id > reqs.size()) {
            drop();
            return fail("rpc:bad-frame", "response request_id out of range");
        }
        const auto idx = static_cast<std::size_t>(decoded->request_id - 1);
        if (got[idx]) {
            drop();
            return fail("rpc:bad-frame", "duplicate response request_id");
        }
        got[idx] = true;
        out[idx] = Response{decoded->status, std::move(decoded->body)};
    }
    if (reused) bump_stat(stats_, &TcpStats::reuses);
    if (reqs.size() > 1) bump_stat(stats_, &TcpStats::pipelined);
    return out;
}

// ── TcpServer ───────────────────────────────────────────────────────────

TcpServer::TcpServer(boost::asio::io_context& io, Handler handler, TcpOptions opt)
    : io_(io), handler_(std::move(handler)), acceptor_(io), opt_(std::move(opt)) {}

Result<uint16_t> TcpServer::listen(const std::string_view host, const uint16_t port) {
    boost::system::error_code ec;
    const auto address = boost::asio::ip::make_address(host, ec);
    if (ec) return unexpected(err("rpc:listen", "bad bind address"));
    const boost::asio::ip::tcp::endpoint ep{address, port};
    acceptor_.open(ep.protocol(), ec);
    if (ec) return unexpected(err("rpc:listen", ec.message()));
#ifndef _WIN32
    // Windows SO_REUSEADDR permits stealing an occupied endpoint; startup
    // contention must fail before ownership/recovery work begins.
    acceptor_.set_option(boost::asio::socket_base::reuse_address(true), ec);
    if (ec) return unexpected(err("rpc:listen", ec.message()));
#endif
    acceptor_.bind(ep, ec);
    if (ec) return unexpected(err("rpc:listen", ec.message()));
    acceptor_.listen(boost::asio::socket_base::max_listen_connections, ec);
    if (ec) return unexpected(err("rpc:listen", ec.message()));
    const auto bound = acceptor_.local_endpoint().port();
    boost::asio::co_spawn(io_, accept_loop(), boost::asio::detached);
    return bound;
}

void TcpServer::stop() noexcept {
    boost::system::error_code ec;
    acceptor_.close(ec);
}

boost::asio::awaitable<void> TcpServer::accept_loop() {
    for (;;) {
        boost::system::error_code ec;
        auto sock = co_await acceptor_.async_accept(
            boost::asio::redirect_error(boost::asio::use_awaitable, ec));
        if (ec) co_return;
        boost::asio::co_spawn(io_, serve(std::move(sock)), boost::asio::detached);
    }
}

// 服务端帧循环（模板：明文 socket / TLS stream 共用）。
template <typename Stream>
boost::asio::awaitable<void> serve_stream(Stream& stream, const Handler& handler,
                                          const TcpOptions& opt) {
    using namespace boost::asio;
    uint32_t served = 0;
    for (;;) {
        char hdr[kHeaderBytes];
        boost::system::error_code ec;
        co_await async_read(stream, buffer(hdr, kHeaderBytes), redirect_error(use_awaitable, ec));
        if (ec) break;
        const auto len = get_u32(hdr);
        if (len == 0 || len > opt.max_frame_bytes) break;
        std::string payload(len, '\0');
        co_await async_read(stream, buffer(payload.data(), payload.size()),
                            redirect_error(use_awaitable, ec));
        if (ec) break;
        const auto req = decode_frame(payload);
        if (!req.has_value()) break;

        Response resp{503, "handler failed"};
        try {
            const auto r = handler(Request{req->method, req->body});
            resp = r.has_value() ? *r : Response{500, r.error().code + ": " + r.error().message};
        } catch (const std::exception& e) {
            resp = Response{500, std::string("handler threw: ") + e.what()};
        } catch (...) {
            resp = Response{500, "handler threw"};
        }
        auto out = encode_frame(req->request_id, {}, resp.status, resp.payload, opt.max_frame_bytes);
        if (!out.has_value()) break;
        co_await async_write(stream, buffer(out.value()), redirect_error(use_awaitable, ec));
        if (ec) break;
        ++served;
        if (opt.max_requests_per_connection != 0 && served >= opt.max_requests_per_connection) break;
    }
}

boost::asio::awaitable<void> TcpServer::serve(boost::asio::ip::tcp::socket sock) {
    using namespace boost::asio;
    boost::system::error_code ignored;
    if (opt_.tls_ctx != nullptr) {
        ssl::stream<ip::tcp::socket> tls(std::move(sock), *opt_.tls_ctx);
        co_await tls.async_handshake(ssl::stream_base::server, redirect_error(use_awaitable, ignored));
        if (!ignored) co_await serve_stream(tls, handler_, opt_);
        boost::system::error_code shut;
        tls.shutdown(shut);
        tls.lowest_layer().close(ignored);
        co_return;
    }
    co_await serve_stream(sock, handler_, opt_);
    sock.close(ignored);
}

}   // namespace oly::rpc
