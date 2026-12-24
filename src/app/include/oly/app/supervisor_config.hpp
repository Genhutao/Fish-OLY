// OLY · app —— `oly-supervisor` 的严格环境配置（与启动参数解析）。
// 可选键在出现时必须合法；诊断只包含键名/约束，不回显环境值。
#pragma once

#include <oly/app/startup_config.hpp>
#include <oly/app/supervisor_policy.hpp>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace oly::app::supervisor {

struct Config {
    PolicyConfig policy;
    // 子进程可执行文件所在目录；缺省为 supervisor 自身可执行文件目录。
    std::optional<std::filesystem::path> child_dir;
};

[[nodiscard]] inline std::uint64_t optional_ms(const std::optional<std::string_view> value,
                                               const std::string_view name,
                                               const std::uint64_t fallback,
                                               const std::uint64_t lo, const std::uint64_t hi) {
    if (!value) return fallback;
    return startup::parse_unsigned<std::uint64_t>(name, *value, lo, hi);
}

// Getter 形态：optional<string_view> get(string_view)。子进程目录按 UTF-8 字节
// 构造路径，拒绝空值与内嵌 NUL。
template <typename Getter>
[[nodiscard]] inline Config parse_config(const Getter& get) {
    Config out;
    out.policy.backoff_base_ms =
        optional_ms(get("OLY_SUPERVISOR_BACKOFF_BASE_MS"), "OLY_SUPERVISOR_BACKOFF_BASE_MS",
                    250, 10, 60000);
    out.policy.backoff_max_ms =
        optional_ms(get("OLY_SUPERVISOR_BACKOFF_MAX_MS"), "OLY_SUPERVISOR_BACKOFF_MAX_MS",
                    30000, 10, 600000);
    if (out.policy.backoff_max_ms < out.policy.backoff_base_ms) {
        startup::reject("OLY_SUPERVISOR_BACKOFF_MAX_MS",
                        "must be >= OLY_SUPERVISOR_BACKOFF_BASE_MS");
    }
    out.policy.stable_after_ms =
        optional_ms(get("OLY_SUPERVISOR_STABLE_MS"), "OLY_SUPERVISOR_STABLE_MS",
                    10000, 100, 3600000);
    out.policy.shutdown_grace_ms =
        optional_ms(get("OLY_SUPERVISOR_GRACE_MS"), "OLY_SUPERVISOR_GRACE_MS",
                    30000, 100, 600000);
    out.policy.max_consecutive_failures = static_cast<std::uint32_t>(
        optional_ms(get("OLY_SUPERVISOR_MAX_FAILURES"), "OLY_SUPERVISOR_MAX_FAILURES",
                    8, 1, 64));
    if (const auto dir = get("OLY_SUPERVISOR_CHILD_DIR"); dir.has_value()) {
        if (dir->empty()) startup::reject("OLY_SUPERVISOR_CHILD_DIR", "must not be empty");
        if (dir->find('\0') != std::string_view::npos) {
            startup::reject("OLY_SUPERVISOR_CHILD_DIR", "must not contain NUL");
        }
        out.child_dir = std::filesystem::path(
            std::u8string(reinterpret_cast<const char8_t*>(dir->data()), dir->size()));
    }
    return out;
}

} // namespace oly::app::supervisor
