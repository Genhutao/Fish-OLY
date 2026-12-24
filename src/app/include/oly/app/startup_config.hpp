// OLY · app —— 启动配置：缺值用默认值，提供了非法值则拒绝启动。
#pragma once

#include <charconv>
#include <cmath>
#include <concepts>
#include <cstdint>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>

namespace oly::app::startup {

[[noreturn]] inline void reject(const std::string_view name, const std::string_view expected) {
    throw std::invalid_argument(std::string{name} + " " + std::string{expected});
}

// from_chars 不接受空白、正号或部分匹配；额外拒绝无符号数的负号和空串。
template <std::unsigned_integral T>
[[nodiscard]] T parse_unsigned(const std::string_view name, const std::string_view text,
                               const T lo, const T hi) {
    T value{};
    if (text.empty()) reject(name, "must not be empty");
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value, 10);
    if (ec != std::errc{} || end != text.data() + text.size() || value < lo || value > hi) {
        reject(name, "must be an unsigned decimal integer in [" + std::to_string(lo) +
                         ", " + std::to_string(hi) + "]");
    }
    return value;
}

template <std::unsigned_integral T>
[[nodiscard]] T unsigned_or_default(const std::string_view name, const char* const text,
                                    const T fallback, const T lo, const T hi) {
    return text == nullptr ? fallback : parse_unsigned<T>(name, text, lo, hi);
}

[[nodiscard]] inline bool bool_or_default(const std::string_view name, const char* const text,
                                         const bool fallback = false) {
    if (text == nullptr) return fallback;
    const std::string_view value{text};
    if (value == "0") return false;
    if (value == "1") return true;
    reject(name, "must be 0 or 1");
}

[[nodiscard]] inline double nonnegative_or_default(const std::string_view name,
                                                  const char* const text,
                                                  const double fallback) {
    if (text == nullptr) return fallback;
    const std::string_view input{text};
    if (input.empty()) reject(name, "must not be empty");
    double value{};
    const auto [end, ec] = std::from_chars(input.data(), input.data() + input.size(), value,
                                         std::chars_format::general);
    if (ec != std::errc{} || end != input.data() + input.size() ||
        input.front() == '-' || !std::isfinite(value) || value < 0.0) {
        reject(name, "must be a finite non-negative number");
    }
    return value;
}

[[nodiscard]] inline std::uint16_t parse_port(const std::string_view name,
                                             const std::string_view text,
                                             const bool allow_zero = false) {
    return parse_unsigned<std::uint16_t>(name, text, allow_zero ? 0 : 1, 65535);
}

struct Options {
    // Production is the default and installs no sample identities, world or token.
    // Demo is an explicit opt-in for local development and golden fixtures.
    bool demo = false;
    bool help = false;
    std::uint16_t port = 8080;
    std::string root_dir = "data";
};

// Arguments exclude argv[0]. Preserves [port [root]]. Production is the default;
// --demo or OLY_DEMO=1 selects the demo bootstrap, and --production or OLY_DEMO=0
// states production explicitly. Contradictory selectors fail instead of guessing.
[[nodiscard]] inline Options parse_options(const std::span<const std::string_view> args,
                                           const char* const demo_env = nullptr,
                                           const std::string_view program = "oly-server") {
    Options out;
    out.demo = bool_or_default("OLY_DEMO", demo_env);
    bool demo_flag = false;
    bool production_flag = false;
    unsigned positional = 0;
    for (const auto arg : args) {
        if (arg == "--demo") {
            if (demo_flag) reject("--demo", "must not be repeated");
            demo_flag = true;
        } else if (arg == "--production") {
            if (production_flag) reject("--production", "must not be repeated");
            production_flag = true;
        } else if (arg == "--help" || arg == "-h") {
            out.help = true;
        } else if (arg.starts_with("--")) {
            reject("argument", "is unknown; usage: " + std::string{program} +
                                   " [--demo|--production] [port [root]]");
        } else if (positional == 0) {
            out.port = parse_port("port", arg, true);
            ++positional;
        } else if (positional == 1) {
            if (arg.empty()) reject("root", "must not be empty");
            out.root_dir = arg;
            ++positional;
        } else {
            reject("arguments", "exceed usage: " + std::string{program} +
                                    " [--demo|--production] [port [root]]");
        }
    }
    if (demo_flag && production_flag) {
        reject("--demo", "conflicts with --production");
    }
    if (demo_flag && demo_env != nullptr && !out.demo) {
        reject("--demo", "conflicts with OLY_DEMO=0");
    }
    if (production_flag && out.demo) {
        reject("--production", "conflicts with OLY_DEMO=1");
    }
    out.demo = out.demo || demo_flag;
    return out;
}

}   // namespace oly::app::startup
