// OLY · app: strict environment configuration for the production task worker entry.
// Required keys must be present and valid; optional keys are strict when present.
// Error diagnostics are stable codes only and never include values or credentials.
#pragma once

#include <array>
#include <charconv>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>

#include <oly/core/id.hpp>

namespace oly::app::task_worker {

inline constexpr std::size_t max_text_task_name_bytes = 128;
inline constexpr std::int64_t day_ms = 24ll * 60 * 60 * 1000;
inline constexpr std::int64_t default_receipt_retention_ms = 7 * day_ms;
inline constexpr std::int64_t max_receipt_retention_ms = 365 * day_ms;

class ConfigError final : public std::runtime_error {
public:
    explicit ConfigError(const std::string_view code)
        : std::runtime_error("Invalid task worker configuration."), code_(code) {}
    [[nodiscard]] std::string_view code() const noexcept { return code_; }

private:
    std::string_view code_;
};

struct Config {
    std::string cell_dsn;
    std::uint32_t cell_partition{};
    std::int64_t cell_owner_epoch{};
    std::string text_task_provider;
    std::string text_task_model;
    std::string text_task_config_version;
    std::string llm_host;
    std::uint16_t llm_port{8080};
    std::string llm_target{"/v1/chat/completions"};
    std::string llm_model{"gpt-4o-mini"};
    std::optional<std::string> llm_key;
    std::size_t llm_io_threads{1};
    std::uint32_t max_in_flight{4};
    std::uint32_t pump_interval_ms{10};
    bool require_install_candidates{true};
    bool require_successor_recovery{true};
    bool expire_due_commands{true};
    std::int64_t receipt_retention_ms{default_receipt_retention_ms};
    std::uint32_t expiry_interval_ms{1000};
    std::uint32_t max_expiries_per_pump{8};
    // Optional durable stop-report publication. All three keys form one group:
    // spool directory + store namespace are required together; handoff_id is optional
    // (generated once when absent). Without the group the worker keeps its in-memory
    // stop report behavior and fails on non-empty handoff.
    std::optional<std::filesystem::path> spool_directory;
    std::optional<oly::ContentId> store_namespace;
    std::optional<oly::CommandId> handoff_id;
    // Optional operations HTTP listener (/health/live, /health/ready, /metrics).
    // All keys form one group: the port enables the listener; host defaults to loopback;
    // non-loopback plaintext bindings require explicit opt-in.
    std::optional<std::uint16_t> ops_port;
    std::string ops_host{"127.0.0.1"};
    bool ops_plaintext_allowed{false};

    [[nodiscard]] bool spool_enabled() const noexcept {
        return spool_directory.has_value();
    }
    [[nodiscard]] bool ops_enabled() const noexcept { return ops_port.has_value(); }
};

struct CommandLine {
    bool help{};
};

inline CommandLine parse_arguments(const std::span<const std::string_view> args) {
    if (args.empty()) return {};
    if (args.size() == 1 && args[0] == "--help") return CommandLine{true};
    throw ConfigError("task_worker.arguments");
}

namespace detail {

template <std::unsigned_integral T>
[[nodiscard]] inline T parse_unsigned_value(const std::string_view code,
                                            const std::string_view text, const T lo,
                                            const T hi) {
    T value{};
    if (text.empty()) throw ConfigError(code);
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value, 10);
    if (ec != std::errc{} || end != text.data() + text.size() || value < lo || value > hi)
        throw ConfigError(code);
    return value;
}

inline std::string required_text(const std::string_view code,
                                 const std::optional<std::string_view> value) {
    if (!value || value->empty()) throw ConfigError(code);
    return std::string{*value};
}

inline std::string required_name(const std::string_view code,
                                 const std::optional<std::string_view> value) {
    if (!value) throw ConfigError(code);
    const auto text = *value;
    if (text.empty() || text.size() > max_text_task_name_bytes) throw ConfigError(code);
    for (const char raw : text) {
        const auto c = static_cast<unsigned char>(raw);
        if (c < 0x21 || c > 0x7e) throw ConfigError(code);
    }
    return std::string{text};
}

inline std::string optional_text(const std::string_view code,
                                 const std::optional<std::string_view> value,
                                 const std::string_view fallback) {
    if (!value) return std::string{fallback};
    if (value->empty()) throw ConfigError(code);
    return std::string{*value};
}

template <std::unsigned_integral T>
[[nodiscard]] inline T required_unsigned(const std::string_view code,
                                         const std::optional<std::string_view> value,
                                         const T lo, const T hi) {
    if (!value) throw ConfigError(code);
    return parse_unsigned_value<T>(code, *value, lo, hi);
}

template <std::unsigned_integral T>
[[nodiscard]] inline T optional_unsigned(const std::string_view code,
                                         const std::optional<std::string_view> value,
                                         const T fallback, const T lo, const T hi) {
    if (!value) return fallback;
    return parse_unsigned_value<T>(code, *value, lo, hi);
}

[[nodiscard]] inline bool strict_bool(const std::string_view code,
                                      const std::optional<std::string_view> value,
                                      const bool fallback) {
    if (!value) return fallback;
    if (*value == "1") return true;
    if (*value == "0") return false;
    throw ConfigError(code);
}

[[nodiscard]] inline oly::ContentId store_namespace_id(
    const std::string_view code, const std::string_view text) {
    if (text.size() != 64) throw ConfigError(code);
    std::array<std::byte, 32> bytes{};
    bool nonzero = false;
    const auto nibble = [&](const char raw) -> unsigned {
        if (raw >= '0' && raw <= '9') return static_cast<unsigned>(raw - '0');
        if (raw >= 'a' && raw <= 'f') return static_cast<unsigned>(raw - 'a') + 10;
        if (raw >= 'A' && raw <= 'F') return static_cast<unsigned>(raw - 'A') + 10;
        throw ConfigError(code);
    };
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        const auto value = static_cast<std::byte>((nibble(text[2 * i]) << 4) |
                                                  nibble(text[2 * i + 1]));
        if (value != std::byte{}) nonzero = true;
        bytes[i] = value;
    }
    if (!nonzero) throw ConfigError(code);
    return oly::ContentId::from_bytes(bytes);
}

[[nodiscard]] inline oly::CommandId handoff_command_id(
    const std::string_view code, const std::string_view text) {
    if (text.size() != 26) throw ConfigError(code);
    const auto parsed = oly::CommandId::from_string(text);
    if (!parsed || parsed->is_nil()) throw ConfigError(code);
    return *parsed;
}

// Operations listener host: numeric IPv4/IPv6 literal only (no DNS, no scope id).
[[nodiscard]] inline bool valid_ipv4_literal(const std::string_view text) noexcept {
    std::size_t part = 0;
    std::size_t digits = 0;
    std::uint32_t value = 0;
    for (const char raw : text) {
        if (raw == '.') {
            if (digits == 0) return false;
            ++part;
            digits = 0;
            value = 0;
            continue;
        }
        if (raw < '0' || raw > '9') return false;
        value = value * 10 + static_cast<std::uint32_t>(raw - '0');
        ++digits;
        if (digits > 3 || value > 255) return false;
    }
    return part == 3 && digits != 0;
}

[[nodiscard]] inline bool valid_ipv6_literal(const std::string_view text) noexcept {
    if (text.size() < 2 || text.size() > 45) return false;
    std::size_t colons = 0;
    for (const char raw : text) {
        const auto c = static_cast<unsigned char>(raw);
        const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                         (c >= 'A' && c <= 'F');
        if (raw == ':') {
            ++colons;
        } else if (!hex) {
            return false;
        }
    }
    return colons >= 2;
}

[[nodiscard]] inline std::string ops_host_value(const std::string_view code,
                                                const std::string_view text) {
    if (!valid_ipv4_literal(text) && !valid_ipv6_literal(text)) throw ConfigError(code);
    return std::string{text};
}

[[nodiscard]] inline bool ops_host_is_loopback(const std::string_view host) noexcept {
    return host == "127.0.0.1" || host == "::1";
}

} // namespace detail

// Getter must be callable as optional<string_view> get(string_view) and return a view
// valid for the duration of parsing. Only `code` is ever reported on failure.
template <typename Getter>
[[nodiscard]] inline Config parse_config(const Getter& get) {
    Config out;
    out.cell_dsn = detail::required_text("task_worker.cell_dsn", get("OLY_CELL_DSN"));
    out.cell_partition = static_cast<std::uint32_t>(detail::required_unsigned<std::uint32_t>(
        "task_worker.cell_partition", get("OLY_CELL_PARTITION"), 0, 65535));
    out.cell_owner_epoch = static_cast<std::int64_t>(detail::required_unsigned<std::uint64_t>(
        "task_worker.cell_owner_epoch", get("OLY_CELL_OWNER_EPOCH"), 1,
        static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())));
    out.text_task_provider =
        detail::required_name("task_worker.text_task_provider", get("OLY_TEXT_TASK_PROVIDER"));
    out.text_task_model =
        detail::required_name("task_worker.text_task_model", get("OLY_TEXT_TASK_MODEL"));
    out.text_task_config_version = detail::required_name(
        "task_worker.text_task_config_version", get("OLY_TEXT_TASK_CONFIG_VERSION"));
    out.llm_host = detail::required_text("task_worker.llm_host", get("OLY_LLM_HOST"));

    out.llm_port = static_cast<std::uint16_t>(detail::optional_unsigned<std::uint32_t>(
        "task_worker.llm_port", get("OLY_LLM_PORT"), 8080, 1, 65535));
    out.llm_target = detail::optional_text(
        "task_worker.llm_target", get("OLY_LLM_TARGET"), "/v1/chat/completions");
    out.llm_model =
        detail::optional_text("task_worker.llm_model", get("OLY_LLM_MODEL"), "gpt-4o-mini");
    if (const auto key = get("OLY_LLM_KEY")) {
        if (key->empty()) throw ConfigError("task_worker.llm_key");
        out.llm_key = std::string{*key};
    }
    out.llm_io_threads = static_cast<std::size_t>(detail::optional_unsigned<std::uint32_t>(
        "task_worker.llm_io_threads", get("OLY_LLM_IO_THREADS"), 1, 1, 8));

    out.max_in_flight = detail::optional_unsigned<std::uint32_t>(
        "task_worker.max_in_flight", get("OLY_TASK_MAX_IN_FLIGHT"), 4, 1, 32);
    out.pump_interval_ms = detail::optional_unsigned<std::uint32_t>(
        "task_worker.pump_interval_ms", get("OLY_TASK_PUMP_INTERVAL_MS"), 10, 1, 60000);
    out.require_install_candidates = detail::strict_bool(
        "task_worker.require_install_candidates", get("OLY_TASK_REQUIRE_INSTALL_CANDIDATES"),
        true);
    out.require_successor_recovery = detail::strict_bool(
        "task_worker.require_successor_recovery", get("OLY_TASK_REQUIRE_SUCCESSOR_RECOVERY"),
        true);
    out.expire_due_commands = detail::strict_bool(
        "task_worker.expire_due_commands", get("OLY_TASK_EXPIRE_DUE_COMMANDS"), true);
    out.receipt_retention_ms = static_cast<std::int64_t>(
        detail::optional_unsigned<std::uint64_t>(
            "task_worker.receipt_retention_ms", get("OLY_CELL_RECEIPT_RETENTION_MS"),
            static_cast<std::uint64_t>(default_receipt_retention_ms), 1,
            static_cast<std::uint64_t>(max_receipt_retention_ms)));
    out.expiry_interval_ms = detail::optional_unsigned<std::uint32_t>(
        "task_worker.expiry_interval_ms", get("OLY_TASK_EXPIRY_INTERVAL_MS"), 1000, 1, 3600000);
    out.max_expiries_per_pump = detail::optional_unsigned<std::uint32_t>(
        "task_worker.max_expiries_per_pump", get("OLY_TASK_MAX_EXPIRIES_PER_PUMP"), 8, 1, 64);
    const auto spool_dir = get("OLY_TASK_SPOOL_DIR");
    const auto store_namespace = get("OLY_TASK_STORE_NAMESPACE");
    const auto handoff_id = get("OLY_TASK_HANDOFF_ID");
    if (spool_dir || store_namespace || handoff_id) {
        if (!spool_dir || !store_namespace) throw ConfigError("task_worker.spool_incomplete");
        if (spool_dir->empty() || spool_dir->find('\0') != std::string_view::npos)
            throw ConfigError("task_worker.spool_directory");
        out.spool_directory = std::filesystem::path(
            std::u8string(spool_dir->begin(), spool_dir->end()));
        out.store_namespace = detail::store_namespace_id(
            "task_worker.store_namespace", *store_namespace);
        if (handoff_id) {
            out.handoff_id = detail::handoff_command_id("task_worker.handoff_id", *handoff_id);
        }
    }
    const auto ops_port = get("OLY_TASK_OPS_PORT");
    const auto ops_host = get("OLY_TASK_OPS_HOST");
    const auto ops_plaintext = get("OLY_TASK_OPS_PLAINTEXT_ALLOWED");
    if (ops_port || ops_host || ops_plaintext) {
        if (!ops_port) throw ConfigError("task_worker.ops_incomplete");
        out.ops_port = static_cast<std::uint16_t>(detail::parse_unsigned_value<std::uint32_t>(
            "task_worker.ops_port", *ops_port, 1, 65535));
        if (ops_host) {
            out.ops_host = detail::ops_host_value("task_worker.ops_host", *ops_host);
        }
        out.ops_plaintext_allowed = detail::strict_bool(
            "task_worker.ops_plaintext_allowed", ops_plaintext, false);
        if (!detail::ops_host_is_loopback(out.ops_host) && !out.ops_plaintext_allowed) {
            throw ConfigError("task_worker.ops_plaintext_denied");
        }
    }
    return out;
}

} // namespace oly::app::task_worker
