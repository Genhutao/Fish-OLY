// OLY · gateway —— OpenAI 兼容 HTTP 供应商（异步 begin/take 形态）。
//
// 为什么必须异步：网关 pump 在网关 loop 上执行，同步 `complete()` 会把整个分片的
// 会话停在一个 HTTP 往返上（docs/04-engineering.md 硬规则：reactor 零阻塞）。本适配器
// `begin()` 只登记 + 启动 IO 即返回，结果由自有 IO 线程写入结果槽，`take()` 非阻塞取。
//
// 传输：**仅明文 HTTP**。本部署形态把 TLS 终结交给本机 sidecar（nginx/envoy 反代到
// http://127.0.0.1:PORT）；vcpkg 侧没有 OpenSSL，不在此处塞 TLS 栈。
// 因此 api_key 只应发往回环/可信内网，不要直接指向公网明文端点。
#pragma once

#include "oly/gateway/gateway.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>

namespace oly::gateway {

class HttpLLMProvider final : public LLMProvider {
public:
    struct Config {
        std::string host = "127.0.0.1";
        std::string port = "8080";
        std::string target = "/v1/chat/completions";
        std::string api_key;                       // 空 = 不发 Authorization
        std::string model = "gpt-4o-mini";
        std::chrono::milliseconds timeout{8000};   // 单次往返（连接+写+读）上界
        std::size_t io_threads = 1;                // 常驻 IO 线程（线程预算 llm_io）
        std::size_t max_body = 1u << 20;           // 响应体上界（防上游失控撑爆内存）
    };

    static Result<std::unique_ptr<HttpLLMProvider>> create(Config cfg);

    ~HttpLLMProvider() override;
    HttpLLMProvider(const HttpLLMProvider&) = delete;
    HttpLLMProvider& operator=(const HttpLLMProvider&) = delete;

    std::string name() const override { return "http"; }

    // 同步面不支持：网关对 `begin()` 返回 true 的适配器不走这条路。
    // 这里返回**明确错误**而不是自旋等待——等待等于把 reactor 停住，正是要避免的事。
    Completion complete(const CompletionRequest& req) override;

    // 不声明能力（fail-closed）：本次接线只做纯对话。工具/JSON/视觉档位待按部署声明，
    // 宁可在受理口被拒，也不要让"能力声明比实际强"漏到提示词层。
    ProviderCaps caps() const override { return ProviderCaps{}; }

    bool begin(const CompletionRequest& req, uint64_t ref) override;
    bool notifies_ready() const noexcept override { return true; }
    bool begin_notified(const CompletionRequest& req, uint64_t ref, Ready ready) override;
    std::optional<Completion> take(uint64_t ref) override;
    // Atomic close for durable task publication gates: if a result is already published it
    // is returned; otherwise the request is aborted and later replies cannot be published.
    // Unlike take-then-abort, no completion can fall into the gap between the two calls.
    std::optional<Completion> take_or_abort(uint64_t ref) noexcept;
    void abort(uint64_t ref) override;

    struct Impl;   // io/线程/结果槽（定义在实现文件，头保持轻量）

private:
    explicit HttpLLMProvider(Config cfg);
    Config cfg_;
    std::unique_ptr<Impl> impl_;
};

}   // namespace oly::gateway
