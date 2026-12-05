// OLY · rpc —— 真 TCP 传输（M2 多节点的换型实现）。
// 与 Local/Loop 共用**同一** Handler 与 Channel 调用面：业务协程仍然只做
//   ch.call(node, method, payload)
// 换的是 Transport 实现，不是调用形态（01 §9「通道往返换传输层」的字面义务）。
//
// 线格式（长度前缀 + 定长头，便于坏帧即刻拒绝而不是读到不存在的边界）：
//   frame  = u32be payload_len | payload
//   payload= u8 version(=1) | u32be status | u32be method_len | u32be body_len |
//            method bytes | body bytes
// 上限：单帧 ≤ 8 MiB、method ≤ 4096 B（超限 = 坏帧，直接断开，不分配无界内存）。
//
// 传输语义与 Local/Loop 一致：
//   · 节点未注册 → `rpc:no-route`（传输层错误，不是业务错误）；
//   · 业务失败 → Response.status（跨节点错误契约不变）；
//   · 连接失败/读超时/坏帧 → `rpc:node-down` / `rpc:bad-frame`（Transport error）；
//   · 连接池满 → `rpc:pool-busy`（装配期定容，不随请求增长）。
// 连接复用：每节点固定 N 个连接槽（TcpOptions::max_connections_per_node），
// 槽按序检查、同时只服务一次 call（io_context 不跨线程并发 run）。连接出错即
// 关闭并从池中标记断开——**不自动重试业务**：请求是否幂等只有业务层知道，
// 传输层偷偷重放会把"没收到回执"变成"执行了两次"。调用方按 Transport error
// 自行重试（replica 的段复制本就是幂等三态）。
// 尚未做（明确的换型点）：TLS（公网前排 sidecar 终结）、多路复用（一连接多
// 在途请求，需要请求 id）、异步化（协程化后 call 变 awaitable）。
#pragma once

#include "oly/core/result.hpp"
#include "oly/rpc/rpc.hpp"

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>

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
    uint32_t connect_timeout_ms = 1000;   // 建连上界（不可达节点不该拖住调用方）
    uint32_t io_timeout_ms = 10000;       // 单次读写上界（往返预算）
    uint32_t connection_wait_ms = 100;    // 连接池拿槽上界（0 = 拿不到立即失败）
    std::size_t max_frame_bytes = 8u << 20;
    // 每节点连接槽数，**装配期定容**：与线程预算同理，不随并发/请求增长。
    std::size_t max_connections_per_node = 4;
    // 服务端：单连接最多服务多少次请求后关闭（0 = 不限）。用于滚动重启/均衡
    // 重连；客户端把读到的 EOF 当陈旧连接，下一次 call 自动另起连接。
    uint32_t max_requests_per_connection = 0;
};

// 传输观测：calls/failures 只数"真正走到线上的调用"（no-route 不计）。
// connections_created 是物理建连次数；reused 是命中已有连接并成功往返的次数。
// 两者之差可证"连接复用真的发生"——否则 202/成功数不能说明池在工作。
struct TcpStats {
    std::uint64_t calls = 0;
    std::uint64_t failures = 0;
    std::uint64_t connections_created = 0;
    std::uint64_t reuses = 0;
    std::uint64_t pool_busy = 0;
    std::uint64_t stale_drops = 0;
};

// 客户端传输：节点表 COW 发布，读侧无锁（节点数量小、装配期定型）。
class TcpTransport final : public Transport {
public:
    explicit TcpTransport(TcpOptions opt = {}) : opt_(opt) {}

    // 登记节点（装配期/运维期，低频）。同名覆盖同 endpoint 保留连接池；
    // endpoint 改变则整池作废（在途 call 持 shared_ptr，仍安全用完本代）。
    void attach_node(std::string node, std::string host, uint16_t port);
    bool detach_node(std::string_view node);

    Result<Response> call(std::string_view target, const Request& req) override;

    TcpStats stats() const noexcept;
    // 兼容旧读面：调用数与传输失败数（不含业务 4xx/5xx——那是成功的往返）。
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
    std::atomic<std::shared_ptr<const Table>> view_{
        std::make_shared<const Table>()};
    std::atomic<TcpStats> stats_{};   // 读侧无锁（原子聚合，字段各自独立）
};

// 服务端：绑定调用方提供的 io_context（不自起线程，符合线程预算纪律）。
// 生命周期：本对象必须活过 io_context.run()（accept 协程捕获 this）。
class TcpServer {
public:
    TcpServer(boost::asio::io_context& io, Handler handler, TcpOptions opt = {});
    ~TcpServer() = default;
    TcpServer(const TcpServer&) = delete;
    TcpServer& operator=(const TcpServer&) = delete;

    // 同步完成 open/bind/listen，然后把 accept 协程挂到 io 上。
    // port = 0 → 临时端口（测试/同机多实例）。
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
