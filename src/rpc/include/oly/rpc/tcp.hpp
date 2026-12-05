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
//   · 连接失败/读超时/坏帧 → `rpc:node-down` / `rpc:bad-frame`（Transport error）。
// 尚未做（明确的换型点）：连接复用与多路复用（每 call 一次连接，同步往返形态）、
// TLS（公网前排 sidecar 终结）、异步化（协程化后 call 变 awaitable）。
#pragma once

#include "oly/core/result.hpp"
#include "oly/rpc/rpc.hpp"

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace oly::rpc {

struct TcpOptions {
    uint32_t connect_timeout_ms = 1000;   // 建连上界（不可达节点不该拖住调用方）
    uint32_t io_timeout_ms = 10000;       // 单次读写上界（往返预算）
    std::size_t max_frame_bytes = 8u << 20;
};

// 客户端传输：节点表 COW 发布，读侧无锁（节点数量小、装配期定型）。
class TcpTransport final : public Transport {
public:
    explicit TcpTransport(TcpOptions opt = {}) : opt_(opt) {}

    // 登记节点（装配期/运维期，低频）。同名覆盖。
    void attach_node(std::string node, std::string host, uint16_t port);
    bool detach_node(std::string_view node);

    Result<Response> call(std::string_view target, const Request& req) override;

    // 观测：调用数与传输失败数（不含业务 4xx/5xx——那是成功的往返）。
    std::uint64_t calls() const noexcept { return calls_.load(std::memory_order_relaxed); }
    std::uint64_t failures() const noexcept {
        return failures_.load(std::memory_order_relaxed);
    }

private:
    struct Node {
        std::string host;
        uint16_t port = 0;
    };
    using Table = std::map<std::string, Node, std::less<>>;
    std::optional<Node> node_of(std::string_view target) const;

    TcpOptions opt_;
    std::atomic<std::shared_ptr<const Table>> view_{
        std::make_shared<const Table>()};
    std::atomic<std::uint64_t> calls_{0};
    std::atomic<std::uint64_t> failures_{0};
};

// 服务端：绑定调用方提供的 io_context（不自起线程，符合线程预算纪律）。
// 生命周期：本对象必须活过 io_context.run()（accept 协程捕获 this）。
class TcpServer {
public:
    TcpServer(boost::asio::io_context& io, Handler handler);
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
