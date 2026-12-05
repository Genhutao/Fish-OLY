#include "oly/rpc/tcp.hpp"

#include <boost/asio/read.hpp>
#include <boost/asio/write.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/buffer.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/completion_condition.hpp>
#include <boost/asio/use_awaitable.hpp>

#include <algorithm>
#include <chrono>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace oly::rpc {

namespace {

constexpr std::uint8_t kVersion = 1;
constexpr std::size_t kHeaderBytes = 4;       // u32be 帧长
constexpr std::uint32_t kMaxMethodBytes = 4096;
// 帧内固定头：version(1) + status(4) + method_len(4) + body_len(4)
constexpr std::size_t kMetaBytes = 13;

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

// 组帧（含长度前缀）。超限返回错误——不截断、不静默降级。
Result<std::string> encode_frame(const std::string_view method, const std::uint32_t status,
                                 const std::string_view body,
                                 const std::size_t max_frame_bytes) {
    if (method.size() > kMaxMethodBytes) return unexpected(err("rpc:frame", "method too long"));
    const std::size_t payload = kMetaBytes + method.size() + body.size();
    if (payload > max_frame_bytes) return unexpected(err("rpc:frame", "frame too large"));
    std::string out;
    out.reserve(kHeaderBytes + payload);
    put_u32(out, static_cast<std::uint32_t>(payload));
    out.push_back(static_cast<char>(kVersion));
    put_u32(out, status);
    put_u32(out, static_cast<std::uint32_t>(method.size()));
    put_u32(out, static_cast<std::uint32_t>(body.size()));
    out.append(method);
    out.append(body);
    return out;
}

struct Decoded {
    std::uint32_t status = 0;
    std::string method;
    std::string body;
};

Result<Decoded> decode_frame(const std::string_view payload) {
    if (payload.size() < kMetaBytes) return unexpected(err("rpc:bad-frame", "short meta"));
    if (static_cast<std::uint8_t>(payload[0]) != kVersion) {
        return unexpected(err("rpc:bad-frame", "version mismatch"));
    }
    const auto status = get_u32(payload.data() + 1);
    const auto method_len = get_u32(payload.data() + 5);
    const auto body_len = get_u32(payload.data() + 9);
    if (method_len > kMaxMethodBytes) return unexpected(err("rpc:bad-frame", "method too long"));
    if (kMetaBytes + static_cast<std::size_t>(method_len) + body_len != payload.size()) {
        return unexpected(err("rpc:bad-frame", "length mismatch"));
    }
    Decoded d;
    d.status = status;
    d.method.assign(payload.data() + kMetaBytes, method_len);
    d.body.assign(payload.data() + kMetaBytes + method_len, body_len);
    return d;
}

// 同步往返的三种原语：都带超时（定时器与 I/O 竞速，先到者定结果）。
// 为什么不用 SO_RCVTIMEO：跨平台语义不一致（Windows 返回 WSAETIMEDOUT、Linux
// 是阻塞中断），而 steady_timer + close 的行为两边一致，且能覆盖"建连卡住"。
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

bool timed_write(boost::asio::io_context& ioc, boost::asio::ip::tcp::socket& sock,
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
    boost::asio::async_write(sock, boost::asio::buffer(data),
                             [&](const boost::system::error_code& wec, const std::size_t n) {
                                 if (done) return;
                                 done = true;
                                 ec = wec;
                                 if (!ec && n != data.size()) {
                                     ec = boost::asio::error::broken_pipe;   // 半写：帧不可信
                                 }
                                 boost::system::error_code tec;
                                 timer.cancel();
                             });
    ioc.run();
    ioc.restart();
    if (timed_out) ec = boost::asio::error::timed_out;
    return !ec;
}

bool timed_read_exact(boost::asio::io_context& ioc, boost::asio::ip::tcp::socket& sock,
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
        sock, boost::asio::buffer(dst, want), boost::asio::transfer_exactly(want),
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

void bump_stat(std::atomic<TcpStats>& s, std::uint64_t TcpStats::* const field,
               const std::uint64_t delta = 1) {
    auto cur = s.load(std::memory_order_relaxed);
    for (;;) {
        auto next = cur;
        next.*field += delta;
        if (s.compare_exchange_weak(cur, next, std::memory_order_relaxed,
                                    std::memory_order_relaxed)) {
            return;
        }
    }
}

// 池槽守卫：try_lock_for 成功后由析构无条件解锁；不跨异步边界（sync call）。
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
    std::timed_mutex mu;   // 槽串行：同一 ioc 绝不被两线程并发 run
    bool connected = false;
};

struct TcpTransport::Pool {
    std::vector<std::unique_ptr<Conn>> slots;
    std::atomic<std::size_t> next{0};   // 轮转起点；拿不到就顺序试下一槽
    explicit Pool(const std::size_t n) {
        slots.reserve(n);
        for (std::size_t i = 0; i < n; ++i) slots.push_back(std::make_unique<Conn>());
    }
};

void TcpTransport::attach_node(std::string node, std::string host, const uint16_t port) {
    const std::string key = node;   // CAS 可能重试：键必须保留到成功为止
    const Node n{std::move(host), port, nullptr};
    for (;;) {
        auto expected = view_.load(std::memory_order_acquire);
        auto next = std::make_shared<Table>(*expected);
        const auto old = next->find(key);
        if (old != next->end() && old->second.host == n.host && old->second.port == n.port) {
            // endpoint 未变：保留连接池（运维重复登记不该把池打散）
            auto kept = n;
            kept.pool = old->second.pool;
            next->insert_or_assign(key, std::move(kept));
        } else {
            auto fresh = n;
            fresh.pool = std::make_shared<Pool>(
                std::max<std::size_t>(1, opt_.max_connections_per_node));
            next->insert_or_assign(key, std::move(fresh));
        }
        if (view_.compare_exchange_weak(expected, std::move(next), std::memory_order_release,
                                        std::memory_order_acquire)) {
            return;
        }
    }
}

bool TcpTransport::detach_node(const std::string_view node) {
    for (;;) {
        auto expected = view_.load(std::memory_order_acquire);
        if (expected->find(node) == expected->end()) return false;
        auto next = std::make_shared<Table>(*expected);
        next->erase(std::string{node});
        if (view_.compare_exchange_weak(expected, std::move(next), std::memory_order_release,
                                        std::memory_order_acquire)) {
            return true;
        }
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
    const auto node = node_of(target);
    if (!node.has_value()) {
        return unexpected(err("rpc:no-route", "节点未注册: " + std::string(target)));
    }
    bump_stat(stats_, &TcpStats::calls);
    const auto fail = [this](const char* code, std::string msg) -> Result<Response> {
        bump_stat(stats_, &TcpStats::failures);
        return unexpected(err(code, std::move(msg)));
    };

    auto frame = encode_frame(req.method, 0, req.payload, opt_.max_frame_bytes);
    if (!frame.has_value()) return fail("rpc:frame", frame.error().message);

    boost::system::error_code ec;
    const auto address = boost::asio::ip::make_address(node->host, ec);
    if (ec) return fail("rpc:node-down", "bad node address: " + node->host);

    Pool& pool = *node->pool;
    // 槽选择纪律（三段互不重叠；每段开始时 guard 必为空，绝不对自己已持有的
    // timed_mutex 再 try_lock——那是标准未定义行为）：
    // ① 非阻塞找**已连接**槽：顺序调用必然复用同一条 socket（轮转起点会把
    //    第二次调用分到新槽，"复用"就成了假象）；
    // ② 没有已连接槽 → 非阻塞拿一个空闲新槽；
    // ③ 全忙 → 才按有界时间等待，超时 = pool-busy（不排队增长）。
    Conn* conn = nullptr;
    SlotGuard guard;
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
            SlotGuard g(pool.slots[idx]->mu,
                        std::chrono::milliseconds(opt_.connection_wait_ms));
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
        conn->sock.close(ignored);
        conn->connected = false;
        if (reused) bump_stat(stats_, &TcpStats::stale_drops);
    };

    const boost::asio::ip::tcp::endpoint ep{address, node->port};
    if (!reused) {
        if (!timed_connect(conn->ioc, conn->sock, ep, opt_.connect_timeout_ms)) {
            drop();
            return fail("rpc:node-down", "connect failed: " + node->host + ":" +
                                             std::to_string(node->port));
        }
        conn->connected = true;
        bump_stat(stats_, &TcpStats::connections_created);
    }

    if (!timed_write(conn->ioc, conn->sock, frame.value(), opt_.io_timeout_ms)) {
        drop();
        return fail("rpc:node-down", "write failed or timed out");
    }
    char hdr[kHeaderBytes];
    if (!timed_read_exact(conn->ioc, conn->sock, hdr, kHeaderBytes, opt_.io_timeout_ms)) {
        drop();
        return fail("rpc:node-down", "read header failed or timed out");
    }
    const auto len = get_u32(hdr);
    if (len == 0 || len > opt_.max_frame_bytes) {
        drop();
        return fail("rpc:bad-frame", "frame length out of range: " + std::to_string(len));
    }
    std::string payload(len, '\0');
    if (!timed_read_exact(conn->ioc, conn->sock, payload.data(), payload.size(),
                          opt_.io_timeout_ms)) {
        drop();
        return fail("rpc:node-down", "read body failed or timed out");
    }
    const auto decoded = decode_frame(payload);
    if (!decoded.has_value()) {
        drop();
        return fail("rpc:bad-frame", decoded.error().message);
    }
    if (reused) bump_stat(stats_, &TcpStats::reuses);
    // 业务错误走 status：传输层成功、业务失败——与 Local/Loop 契约逐字一致。
    return Response{decoded->status, std::move(decoded->body)};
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
    acceptor_.set_option(boost::asio::socket_base::reuse_address(true), ec);
    if (ec) return unexpected(err("rpc:listen", ec.message()));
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
    acceptor_.close(ec);   // accept 协程收到 operation_aborted 后退出
}

boost::asio::awaitable<void> TcpServer::accept_loop() {
    for (;;) {
        boost::system::error_code ec;
        auto sock = co_await acceptor_.async_accept(
            boost::asio::redirect_error(boost::asio::use_awaitable, ec));
        if (ec) co_return;   // stop() 或监听损坏：不再接受新连接
        boost::asio::co_spawn(io_, serve(std::move(sock)), boost::asio::detached);
    }
}

boost::asio::awaitable<void> TcpServer::serve(boost::asio::ip::tcp::socket sock) {
    using namespace boost::asio;
    boost::system::error_code ignored;
    uint32_t served = 0;
    for (;;) {   // 单连接可承载多次往返（客户端连接池复用同一 socket）
        char hdr[kHeaderBytes];
        boost::system::error_code ec;
        co_await async_read(sock, buffer(hdr, kHeaderBytes),
                            redirect_error(use_awaitable, ec));
        if (ec) break;
        const auto len = get_u32(hdr);
        if (len == 0 || len > opt_.max_frame_bytes) break;   // 坏帧：断开，不分配无界内存
        std::string payload(len, '\0');
        co_await async_read(sock, buffer(payload.data(), payload.size()),
                            redirect_error(use_awaitable, ec));
        if (ec) break;
        const auto req = decode_frame(payload);
        if (!req.has_value()) break;

        Response resp{503, "handler failed"};
        try {
            const auto r = handler_(Request{req->method, req->body});
            resp = r.has_value() ? *r
                                 : Response{500, r.error().code + ": " + r.error().message};
        } catch (const std::exception& e) {
            resp = Response{500, std::string("handler threw: ") + e.what()};
        } catch (...) {
            resp = Response{500, "handler threw"};
        }
        auto out = encode_frame({}, resp.status, resp.payload, opt_.max_frame_bytes);
        if (!out.has_value()) break;
        co_await async_write(sock, buffer(out.value()),
                             redirect_error(use_awaitable, ec));
        if (ec) break;
        ++served;
        if (opt_.max_requests_per_connection != 0 &&
            served >= opt_.max_requests_per_connection) {
            break;   // 滚动重启/均衡重连：回执已写出去，客户端下次 call 自行另连
        }
    }
    sock.shutdown(boost::asio::ip::tcp::socket::shutdown_both, ignored);
    sock.close(ignored);
}

}   // namespace oly::rpc
