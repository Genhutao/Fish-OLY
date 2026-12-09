// OLY · api · contract —— 分层 API 契约（P29）+ 统一入口顺序（P18）。
//
// P18（严格生成的 API 契约与先鉴权后解析）：
//   统一入口顺序固定为七段，任何 handler 不得重排——
//     trace_id → Bearer 鉴权 → 幂等键 → schema 校验 → 资源解析 → 权限 decide
//     → 命令入队。
//   关键保证：**拒绝时不解析资源、不唤醒角色**——trace/auth/idem/schema 任一
//   段拒绝都发生在资源解析之前；权限 decide 拒绝发生在命令入队之前（会话
//   不被激活、不开 turn、不产生 command_id）。
//
// P29（分层契约与实验命名空间）：
//   · /v1（stable）：已验证端点；破坏性变更升 /v2 并行一周期。
//   · /v1/experimental/...：当前仅 contract 端点；skills/plugins/Visit 实际仍挂
//     stable /v1（迁移前需契约变更与门禁）。客户端不能据 stage 头推断它们已实验化。
//     实验端点响应头 `X-OLY-Contract-Stage: experimental`，客户端须显式 opt-in
//     （`X-OLY-Experimental: opt-in`）。
//   · promotion 判据（两个月无破坏性变更 + 黄金样例 + ≥2 客户端实现）是
//     产品流程，不在代码内判定。
//   · spec↔handler 一致性门禁只强制 stable——实验端点破坏性变更不触发 stable 红。
#pragma once

#include <string_view>
#include <cstdint>

namespace oly::api::contract {

enum class Stage : uint8_t { Stable = 1, Experimental = 2 };

inline const char* header_value(const Stage s) noexcept {
    return s == Stage::Stable ? "stable" : "experimental";
}

constexpr std::string_view kStageHeader = "X-OLY-Contract-Stage";
constexpr std::string_view kOptInHeader = "X-OLY-Experimental";
constexpr std::string_view kOptInValue = "opt-in";
constexpr std::string_view kExperimentalPrefix = "/v1/experimental/";

inline Stage stage_of(const std::string_view path) noexcept {
    return path.starts_with(kExperimentalPrefix) ? Stage::Experimental : Stage::Stable;
}

inline bool opt_in(const std::string_view header_value_) noexcept {
    return header_value_ == kOptInValue;
}

// P18 统一入口顺序（声明性；server.cpp 的 messages 路由按此实现并有 e2e 断言）。
enum class EntryStage : uint8_t {
    TraceId = 1,
    Auth = 2,
    Idempotency = 3,
    Schema = 4,
    Resolve = 5,
    Decide = 6,
    Enqueue = 7,
};

}   // namespace oly::api::contract
