// OLY · log::trace —— 带界追踪骨架（P19，docs/04-engineering.md E5 裁决形态）。
//   栈式 Span：阶段（step）与属性（attr）容量固定，超界置 truncated 并计数——
//   不扩张、不退化为无界；finish() 输出单行 DEBUG key=value（tick/sid 等维度
//   由调用方以 attr 携带）。不引第三方 tracing 框架；M3 视需要换型。
//   首用场景：replay recover 各阶段耗时（E1.3）；后续按批接入长链路。
#pragma once

#include <oly/log/log.hpp>

#include <array>
#include <chrono>
#include <cstdint>
#include <string>
#include <utility>

namespace oly::log::trace {

class Span {
public:
    Span() = default;
    explicit Span(const std::string_view name) noexcept
        : name_(name), start_(clock::now()), mark_(start_) {}

    // 属性：k 为字面量；同名重写。容量 kMaxAttrs，超界 truncated +1。
    void attr(const std::string_view k, const uint64_t v) noexcept {
        for (auto& [ek, ev] : attrs_) {
            if (ek == k) { ev = v; return; }
        }
        if (n_attrs_ < attrs_.size()) {
            attrs_[n_attrs_++] = {k, v};
        } else {
            truncated_ += 1;
        }
    }

    // 阶段划分：记自上次 step（或 begin）以来的微秒。容量 kMaxSteps，超界 truncated +1。
    void step(const std::string_view name) noexcept {
        const auto now = clock::now();
        const auto us = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(now - mark_).count());
        mark_ = now;
        if (n_steps_ < steps_.size()) {
            steps_[n_steps_++] = {name, us};
        } else {
            truncated_ += 1;
        }
    }

    // 收束：返回总耗时（µs）并以 DEBUG 落单行（模块归属由实参给出）。
    uint64_t finish(const oly::log::Module mod) noexcept {
        const auto now = clock::now();
        const auto total = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(now - start_).count());
        if (name_.empty()) return 0;   // 默认构造（未启用）= 零开销空 span
        // 单行组装（低频生命周期路径，代价可忽略；字段全 key=value）
        std::string line;
        line.reserve(96 + 32 * (n_steps_ + n_attrs_));
        line += "span=";
        line += name_;
        line += " us=" + std::to_string(total);
        for (std::size_t i = 0; i < n_steps_; ++i) {
            line += " step=" + std::string(steps_[i].first) + ":" +
                    std::to_string(steps_[i].second);
        }
        for (std::size_t i = 0; i < n_attrs_; ++i) {
            line += " " + std::string(attrs_[i].first) + "=" +
                    std::to_string(attrs_[i].second);
        }
        line += std::string(" truncated=") + (truncated_ > 0 ? "1" : "0") +
                " dropped=" + std::to_string(truncated_);
        if (auto* l = oly::log::mlog(mod)) l->debug("{}", line);   // 模块为运行时值，不过宏
        return total;
    }

    bool truncated() const noexcept { return truncated_ > 0; }

private:
    using clock = std::chrono::steady_clock;
    static constexpr std::size_t kMaxSteps = 16;
    static constexpr std::size_t kMaxAttrs = 8;

    std::string_view name_;
    clock::time_point start_{};
    clock::time_point mark_{};
    std::array<std::pair<std::string_view, uint64_t>, kMaxSteps> steps_{};
    std::array<std::pair<std::string_view, uint64_t>, kMaxAttrs> attrs_{};
    std::size_t n_steps_ = 0;
    std::size_t n_attrs_ = 0;
    uint64_t truncated_ = 0;
};

}   // namespace oly::log::trace
