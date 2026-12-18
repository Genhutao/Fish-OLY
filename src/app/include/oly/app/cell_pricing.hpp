// OLY · app: bounded trusted fixed-pricing configuration for Cell service assembly.
#pragma once

#include "oly/cell_svc/cell_service.hpp"

#include <boost/json.hpp>

#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace oly::app {

inline constexpr std::size_t max_cell_pricing_bytes = 64 * 1024;
inline constexpr std::size_t max_cell_pricing_windows = 128;

inline Result<cell_svc::FixedPricingPolicy> parse_cell_pricing(std::string_view text) {
    namespace json = boost::json;
    const auto invalid = [] { return err("cell.invalid_pricing_config"); };
    if (text.empty() || text.size() > max_cell_pricing_bytes) return unexpected(invalid());
    boost::system::error_code error;
    json::parse_options options;
    options.max_depth = 8;
    const auto value = json::parse(text, error, {}, options);
    if (error || !value.is_object()) return unexpected(invalid());
    const auto& root = value.as_object();
    if (root.size() != 2 || !root.contains("schema") || !root.contains("schedule")) {
        return unexpected(invalid());
    }
    const auto integer = [](const json::value& input) -> std::optional<std::int64_t> {
        if (input.is_int64()) return input.as_int64();
        if (input.is_uint64() && input.as_uint64() <=
            static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
            return static_cast<std::int64_t>(input.as_uint64());
        }
        return std::nullopt;
    };
    if (integer(root.at("schema")) != 1 || !root.at("schedule").is_array()) {
        return unexpected(invalid());
    }
    const auto& schedule = root.at("schedule").as_array();
    if (schedule.empty() || schedule.size() > max_cell_pricing_windows) {
        return unexpected(invalid());
    }
    const auto rule = [&](const json::value& input) -> Result<cell_svc::FixedChargeRule> {
        if (!input.is_object()) return unexpected(invalid());
        const auto& object = input.as_object();
        if (object.size() != 3 || !object.contains("version") || !object.contains("unit") ||
            !object.contains("cost") || !object.at("version").is_string() ||
            !object.at("unit").is_string()) return unexpected(invalid());
        const auto cost = integer(object.at("cost"));
        if (!cost || *cost <= 0) return unexpected(invalid());
        cell_svc::FixedChargeRule result;
        result.version = object.at("version").as_string();
        result.unit = object.at("unit").as_string();
        result.cost = *cost;
        return result;
    };
    cell_svc::FixedPricingPolicy policy;
    policy.schedule.reserve(schedule.size());
    for (const auto& item : schedule) {
        if (!item.is_object()) return unexpected(invalid());
        const auto& window = item.as_object();
        const bool has_text_task = window.contains("text_task");
        if ((window.size() != 4 && window.size() != 5) ||
            has_text_task != (window.size() == 5) ||
            !window.contains("from_ms") || !window.contains("until_ms") ||
            !window.contains("append_message") || !window.contains("change_member")) {
            return unexpected(invalid());
        }
        const auto from = integer(window.at("from_ms"));
        const auto until = integer(window.at("until_ms"));
        if (!from || !until || *from < 0 || *until <= *from) return unexpected(invalid());
        auto message = rule(window.at("append_message"));
        auto member = rule(window.at("change_member"));
        if (!message || !member) return unexpected(invalid());
        cell_svc::FixedPricingWindow result;
        result.from = cell::UnixMillis{*from};
        result.until = cell::UnixMillis{*until};
        result.append_message = std::move(*message);
        result.change_member = std::move(*member);
        if (has_text_task) {
            auto text_task = rule(window.at("text_task"));
            if (!text_task) return unexpected(invalid());
            result.text_task = std::move(*text_task);
        }
        policy.schedule.push_back(std::move(result));
    }
    // CellService::open validates rule identities, schedule continuity and issuer coverage.
    return policy;
}

} // namespace oly::app
