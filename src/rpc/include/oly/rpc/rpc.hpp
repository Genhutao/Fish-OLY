// OLY · rpc —— 跨节点通道复用 seam（docs/01-architecture.md）
// channel 往返"）。
// 跨节点请求 = **现有 channel 往返换 RPC 传输层，业务协程不变**。
// 本模块是这句话的代码化：
//   业务协程只依赖 Channel::call(node, method, payload)——一个纯值往返；
//   Transport 是唯一可换点：LocalTransport（同进程直调，单盒零开销形态）与
//   LoopTransport（远端参照：载荷深拷贝过"线"+ 目标节点 FIFO 串行队列，
//   与段 writer 单写者契约同构）共享同一业务 handler 与调用面。
//   真 TCP 传输已实现（tcp.hpp：长度前缀帧 + 超时 + 坏帧断开），生产接线 = 复制数据面；
//   TLS、连接复用/多路复用与 outbox→总线仍是换型点。
// 确定性：call 全程同步、无时钟读取——同输入同输出，黄金可回放。
//   异步化（协程化）是规模化换型点，注释即契约。
#pragma once

#include "oly/core/result.hpp"

#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace oly::rpc {

struct Request {
    std::string method;     // 端点标识（"session.append" 形态；路由按节点+方法）
    std::string payload;    // 请求体（文本化载荷；字节化由传输层负责）
};

struct Response {
    uint32_t status = 200;      // 200 ok / 404 no-route / 503 node-down …
    std::string payload;        // 应答体（错误时 = 诊断文本）
};

// 传输层接口（唯一可换点）。实现方义务：同一 call 语义下本地与远端行为一致
// （05 §7 "业务协程不变"的字面义务）。
class Transport {
public:
    virtual ~Transport() = default;
    // 同步往返。target = 节点标识。节点未注册 → rpc:no-route。
    virtual Result<Response> call(std::string_view target, const Request& req) = 0;
};

// 请求处理器（节点侧业务面）。业务错误走 Response.status 表达——跨节点错误
// 契约与本地一致；Transport 返回 error = 传输层故障（路由缺失等）。
using Handler = std::function<Result<Response>(const Request&)>;

// 本地传输（单盒默认）：节点注册表直调，零序列化零调度。
class LocalTransport final : public Transport {
public:
    void attach(std::string node, Handler h);
    Result<Response> call(std::string_view target, const Request& req) override;

private:
    std::map<std::string, Handler, std::less<>> nodes_;
};

// 远端参照传输（M2 验证面）：call 入队（深拷贝 = 上线足迹）→ 排空 FIFO 至
// 本帧完成（同步往返形态）。同节点请求按到达序串行——跨节点单写者纪律的
// 同构形态；pending() 观测队列深度（背压与基准的观测面）。
class LoopTransport final : public Transport {
public:
    void attach(std::string node, Handler h);
    Result<Response> call(std::string_view target, const Request& req) override;

private:
    struct Frame {
        std::string target;
        Request req;
        Result<Response> out;
        bool done = false;
    };
    std::map<std::string, std::pair<Handler, std::deque<Frame>>, std::less<>> nodes_;
};

// 业务调用面（唯一依赖点）：业务协程持有 Channel，传输层替换零感知。
class Channel {
public:
    explicit Channel(Transport& t) : t_(t) {}
    Result<Response> call(std::string_view node, std::string_view method,
                          std::string_view payload) const {
        return t_.call(node, Request{std::string(method), std::string(payload)});
    }

private:
    Transport& t_;
};

}   // namespace oly::rpc
