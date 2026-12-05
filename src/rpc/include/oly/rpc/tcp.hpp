// OLY · rpc —— 真 TCP 传输（M2 多节点的换型实现，TLS + 多路复用收口）。
// 与 Local/Loop 共用**同一** Handler 与 Channel 调用面：业务协程仍然只做
//   ch.call(node, method, payload)
// 换的是 Transport 实现，不是调用形态（01 §9「通道往返换传输层」的字面义务）。
//
// 线格式 v2（长度前缀 + 定长头）：
//   frame  = u32be payload_len | payload
//   payload= u8 version(=2) | u32be request_id | u32be status |
//            u32be method_len | u32be body_len | method bytes | body bytes
// 上限：单帧 ≤ 8 MiB、method ≤ 4096 B（坏帧即刻断开，不分配无界内存）。
//
// 多路复用：帧带 request_id，单连接支持**多在途**。call() 仍是同步语义；
// call_many() 在一条连接流水线发出 N 个请求、按 id 匹配应答——吞吐不再受
// "一连接一次往返"的 RTT 串行限制。request_id = 0 保留给旧 v1 兼容。
//
// 传输语义与 Local/Loop 一致：
//   · 节点未注册 → `rpc:no-route`；业务失败 → Response.status；
//   · 连接失败/读超时/坏帧 → `rpc:node-down` / `rpc:bad-frame`（Transport error）；
//   · 连接池满 → `rpc:pool-busy`（装配期定容，不随请求增长）。
// 连接出错即关 socket 并标断开——**不自动重试业务**（幂等性属业务层）。
// TLS：ctx 非空 → OpenSSL ssl::stream（成熟实现），握手有独立超时；
// 空 = 明文（仅 loopback/sidecar 终结形态）。不引入新线程。
#pragma once

#include "oly/core/result.hpp"
#include "oly/rpc/rpc.hpp"
#include "oly/rpc/tls.hpp"

#include <boost/asio/awaitable.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ssl/context.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace oly::rpc {

struct TcpOptions {
    uint32_t connect_timeout_ms = 1000;
    uint32_t io_timeout_ms = 10000;
    uint32_t handshake_timeout_ms = 3000;
    uint32_t connection_wait_ms = 100;
    std::size_t max_frame_bytes = 8u << 20;
    std::size_t max_connections_per_node = 4;   // 装配期定容
    uint32_t max_requests_per_connection = 0;   // 0 = 不限（滚动重连用）
    // TLS 上下文（shared_ptr 共享、装配期建一次）：客户端 make_client_tls，
    // 服务端 make_server_tls。空 = 明文。
    std::shared_ptr<boost::asio::ssl::context> tls_ctx;
};

// 传输观测（原子聚合，读侧无锁）。
struct TcpStats {
    std::uint64_t calls = 0;
    std::uint64_t failures = 0;
    std::uint64_t connections_created = 0;
    std::uint64_t reuses = 0;
    std::uint64_t pool_busy = 0;
    std::uint64_t stale_drops = 0;
    std::uint64_t pipelined = 0;
    std::uint64_t tls_handshakes = 0;
};

class TcpTransport final : public Transport {
public:
    explicit TcpTransport(TcpOptions opt = {}) : opt_(std::move(opt)) {}

    void attach_node(std::string node, std::string host, uint16_t port);
    bool detach_node(std::string_view node);

    Result<Response> call(std::string_view target, const Request& req) override;
    // 多路复用：一条连接流水线发 N 个请求，按 request_id 匹配应答。
    // 返回顺序与输入一致；业务错误走 Response.status，不混入 Transport error。
    Result<std::vector<Response>> call_many(std::string_view target,
                                            const std::vector<Request>& reqs);

    TcpStats stats() const noexcept;
    std::uint64_t calls() const noexcept { return stats().calls; }
    std::uint64_t failures() const noexcept { return stats().failures; }

private:
    struct Conn;
    struct Pool;
    struct Node {
        std::string host;
        uint16_t port = 0;
        std::shared_ptr<Pool> pool;
    };
    using Table = std::map<std::string, Node, std::less<>>;
    std::optional<Node> node_of(std::string_view target) const;

    TcpOptions opt_;
    std::atomic<std::shared_ptr<const Table>> view_{std::make_shared<const Table>()};
    std::atomic<TcpStats> stats_{};
};

// 服务端：绑定调用方 io_context（不自起线程）。对象必须活过 io_context.run()。
class TcpServer {
public:
    TcpServer(boost::asio::io_context& io, Handler handler, TcpOptions opt = {});
    ~TcpServer() = default;
    TcpServer(const TcpServer&) = delete;
    TcpServer& operator=(const TcpServer&) = delete;

    Result<uint16_t> listen(std::string_view host, uint16_t port);
    void stop() noexcept;

private:
    boost::asio::awaitable<void> accept_loop();
    boost::asio::awaitable<void> serve(boost::asio::ip::tcp::socket sock);

    boost::asio::io_context& io_;
    Handler handler_;
    boost::asio::ip::tcp::acceptor acceptor_;
    TcpOptions opt_{};
};

}   // namespace oly::rpc
