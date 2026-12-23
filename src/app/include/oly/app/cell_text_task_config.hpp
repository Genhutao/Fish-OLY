// OLY · app: strict trusted configuration for pure-text model task acceptance.
// The API server fixes the text-task supplier identity (provider/model/config_version);
// clients never select them. This header parses the OLY_TEXT_TASK_* environment group
// with stable error codes and no echoed values.
#pragma once

#include "oly/cell_svc/text_task.hpp"
#include "oly/core/result.hpp"

#include <charconv>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace oly::app::cell_text_task {

inline constexpr std::uint32_t default_max_output_bytes =
    static_cast<std::uint32_t>(cell_svc::max_text_task_output_bytes);
inline constexpr std::uint32_t max_partition_id = 65535;

struct Config {
    bool enabled{false};
    std::string provider;
    std::string model;
    std::string config_version;
    std::uint32_t max_output_bytes{default_max_output_bytes};
    std::optional<cell::PartitionId> partition;
};

namespace detail {

inline bool valid_name(const std::string_view value) noexcept {
    if (value.empty() || value.size() > cell_svc::max_text_task_name_bytes) return false;
    for (const char c : value) {
        const auto u = static_cast<unsigned char>(c);
        const bool ok = (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') ||
                        (u >= '0' && u <= '9') || u == '_' || u == '.' || u == '-';
        if (!ok) return false;
    }
    return true;
}

template <typename T>
inline std::optional<T> parse_unsigned(const std::string_view text,
                                       const T lo, const T hi) noexcept {
    if (text.empty()) return std::nullopt;
    T value{};
    const auto [end, ec] =
        std::from_chars(text.data(), text.data() + text.size(), value, 10);
    if (ec != std::errc{} || end != text.data() + text.size() || value < lo || value > hi) {
        return std::nullopt;
    }
    return value;
}

}  // namespace detail

// Lookup returns the raw environment value for a key, or nullopt when unset.
// None of the five keys set -> disabled (legacy behavior). Any key set requires the
// complete provider/model/config_version group and valid optional bounds. Retention
// only constrains configured text tasks and must fit the 30-day envelope horizon.
template <typename Lookup>
[[nodiscard]] Result<Config> parse_config(Lookup&& get,
                                          const std::int64_t receipt_retention_ms) {
    const auto provider = get("OLY_TEXT_TASK_PROVIDER");
    const auto model = get("OLY_TEXT_TASK_MODEL");
    const auto config_version = get("OLY_TEXT_TASK_CONFIG_VERSION");
    const auto max_output = get("OLY_TEXT_TASK_MAX_OUTPUT_BYTES");
    const auto partition = get("OLY_TEXT_TASK_PARTITION");

    const bool any = provider.has_value() || model.has_value() ||
                     config_version.has_value() || max_output.has_value() ||
                     partition.has_value();
    if (!any) return Config{};
    if (!provider || !model || !config_version || provider->empty() ||
        model->empty() || config_version->empty()) {
        return unexpected(err("cell_text_task.incomplete",
                              "provider, model and config_version must be set together"));
    }
    if (!detail::valid_name(*provider)) {
        return unexpected(err("cell_text_task.name_invalid",
                              "provider must be 1..128 visible name characters"));
    }
    if (!detail::valid_name(*model)) {
        return unexpected(err("cell_text_task.name_invalid",
                              "model must be 1..128 visible name characters"));
    }
    if (!detail::valid_name(*config_version)) {
        return unexpected(err("cell_text_task.name_invalid",
                              "config_version must be 1..128 visible name characters"));
    }
    Config out;
    out.enabled = true;
    out.provider = std::string{*provider};
    out.model = std::string{*model};
    out.config_version = std::string{*config_version};
    if (max_output) {
        const auto parsed = detail::parse_unsigned<std::uint32_t>(
            *max_output, 1, default_max_output_bytes);
        if (!parsed) {
            return unexpected(err("cell_text_task.max_output_bytes",
                                  "max_output_bytes must be 1..65536"));
        }
        out.max_output_bytes = *parsed;
    }
    if (partition) {
        const auto parsed = detail::parse_unsigned<std::uint32_t>(
            *partition, 0, max_partition_id);
        if (!parsed) {
            return unexpected(err("cell_text_task.partition",
                                  "partition must be 0..65535"));
        }
        out.partition = cell::PartitionId{*parsed};
    }
    if (receipt_retention_ms <= 0 ||
        receipt_retention_ms > cell_svc::max_text_task_receipt_retention_ms) {
        return unexpected(err("cell_text_task.retention",
                              "receipt retention must be positive and at most 30 days "
                              "when text tasks are enabled"));
    }
    return out;
}

}  // namespace oly::app::cell_text_task
