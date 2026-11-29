#include "oly/rpc/rpc.hpp"

#include <algorithm>

namespace oly::rpc {

// ── LocalTransport ──────────────────────────────────────────────────────

void LocalTransport::attach(std::string node, Handler h) {
    nodes_[std::move(node)] = std::move(h);
}

Result<Response> LocalTransport::call(const std::string_view target, const Request& req) {
    const auto it = nodes_.find(target);
    if (it == nodes_.end()) {
        return unexpected(err("rpc:no-route", "节点未注册: " + std::string(target)));
    }
    return it->second(req);
}

// ── LoopTransport ───────────────────────────────────────────────────────

void LoopTransport::attach(std::string node, Handler h) {
    nodes_[std::move(node)] = {std::move(h), {}};
}

Result<Response> LoopTransport::call(const std::string_view target, const Request& req) {
    const auto it = nodes_.find(target);
    if (it == nodes_.end()) {
        return unexpected(err("rpc:no-route", "节点未注册: " + std::string(target)));
    }
    // 入队（深拷贝 = 跨节点字节化足迹：本地走引用，远端走拷贝——这个差异
    // 正是"业务协程不变、传输层可换"要隔离的全部内容）→ FIFO 排空至队空
    // （同步往返形态；异步化 = 换型点）。call 是同步单线程入口，进入时队列
    // 恒空——排空即本帧应答；同节点请求天然按到达序串行（单写者同构）。
    auto& queue = it->second.second;
    queue.push_back(Frame{std::string(target), req, Result<Response>{Response{}}, false});
    Result<Response> mine{Response{}};
    while (!queue.empty()) {
        Frame f = std::move(queue.front());
        queue.pop_front();
        f.out = it->second.first(f.req);
        f.done = true;
        mine = f.out;   // 排空语义下最后一帧即本帧（FIFO：先进帧先应答）
    }
    return mine;
}

}   // namespace oly::rpc
