// OLY · obs —— 有界运营指标登记表与 Prometheus 文本导出。
//   设计约束（07 §8.3）：指标只暴露低基数计数/读数，不把原语/实体 ID 或凭据放进
//   指标名或标签；家族容量与每个标签家族的序列数在装配期定容，运行期不随请求增长。
//   热路径只做无锁原子加；家族注册/标签绑定与抓取渲染在短锁内串行。
//   回调型读数（observed counter/gauge）在抓取时同步求值，装配方必须保证非阻塞；
//   回调抛异常折算为 0，绝不让一次抓取打垮服务进程。
#pragma once

#include "oly/core/result.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace oly::obs {

// 无标签计数器：单调递增、无锁原子。名称约定以 `_total` 结尾（由调用方遵守）。
class Counter {
public:
    void increment(const std::uint64_t by = 1) noexcept {
        value_.fetch_add(by, std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t value() const noexcept {
        return value_.load(std::memory_order_relaxed);
    }

private:
    std::atomic<std::uint64_t> value_{0};
};

// 无标签读数：可增可减（在途数、水位、修订号等），无锁原子。
class Gauge {
public:
    void set(const std::uint64_t value) noexcept {
        value_.store(value, std::memory_order_relaxed);
    }
    void increment(const std::uint64_t by = 1) noexcept {
        value_.fetch_add(by, std::memory_order_relaxed);
    }
    void decrement(const std::uint64_t by = 1) noexcept {
        value_.fetch_sub(by, std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t value() const noexcept {
        return value_.load(std::memory_order_relaxed);
    }

private:
    std::atomic<std::uint64_t> value_{0};
};

// 默认延迟桶（微秒）：5ms..10s，覆盖普通 API 与后台泵。渲染为秒。
inline constexpr std::array<std::uint64_t, 11> kDefaultLatencyBucketsMicros{
    5'000,   10'000,   25'000,   50'000,    100'000, 250'000,
    500'000, 1'000'000, 2'500'000, 5'000'000, 10'000'000};

class MetricRegistry;

// 固定边界直方图（Prometheus histogram）：观察值以微秒记录，桶上界在装配期固定，
// 渲染时换算为秒（`le="0.005"` 等）并输出 `_bucket`/`_sum`/`_count`。
// 热路径无锁：一次二分定位命中桶后仅对命中桶、总数与总和做原子加；抓取时按
// 桶升序累计。句柄可复制、可为空；空句柄观察为 no-op。
class Histogram {
public:
    struct State; // 不透明实现类型，定义在实现文件。
    Histogram() noexcept = default;

    void observe_micros(std::uint64_t micros) noexcept;
    [[nodiscard]] std::uint64_t count() const noexcept;
    [[nodiscard]] std::uint64_t sum_micros() const noexcept;

private:
    friend class MetricRegistry;
    explicit Histogram(std::shared_ptr<State> state) noexcept : state_(std::move(state)) {}
    std::shared_ptr<State> state_;
};

// 固定标签集合的计数器家族。绑定只在装配期进行（每次 bind 返回稳定句柄，热路径
// 零查找、零锁）；序列数达到上限或标签非法时 bind 返回 nullptr，不抛异常。
// 同一组标签值重复绑定返回同一句柄。
class LabeledCounter {
public:
    LabeledCounter() noexcept = default;

    [[nodiscard]] Counter* bind(std::span<const std::string_view> label_values);
    [[nodiscard]] std::size_t series() const noexcept;   // 已绑定序列数
    [[nodiscard]] std::size_t dropped() const noexcept;  // 超限/非法绑定被拒次数

private:
    friend class MetricRegistry;
    LabeledCounter(MetricRegistry* registry, const std::size_t family) noexcept
        : registry_(registry), family_(family) {}

    MetricRegistry* registry_{nullptr};
    std::size_t family_{0};
};

class MetricRegistry {
public:
    static constexpr std::size_t kDefaultMaxFamilies = 256;
    static constexpr std::size_t kDefaultMaxSeries = 32;
    static constexpr std::size_t kMaxNameChars = 128;
    static constexpr std::size_t kMaxHelpChars = 256;
    static constexpr std::size_t kMaxLabelChars = 64;
    static constexpr std::size_t kMaxHistogramBuckets = 16;
    static constexpr std::uint64_t kMaxHistogramBoundMicros = 86'400'000'000; // 24h

    explicit MetricRegistry(std::size_t max_families = kDefaultMaxFamilies);
    ~MetricRegistry();
    MetricRegistry(const MetricRegistry&) = delete;
    MetricRegistry& operator=(const MetricRegistry&) = delete;
    MetricRegistry(MetricRegistry&&) noexcept;
    MetricRegistry& operator=(MetricRegistry&&) noexcept;

    // 注册期（装配线程）接口。失败码：obs.metric_name_invalid / obs.metric_name_reserved /
    // obs.metric_help_invalid / obs.metric_duplicate / obs.metric_capacity /
    // obs.metric_labels_invalid / obs.metric_series_limit / obs.metric_buckets_invalid /
    // obs.metric_observer_missing。
    Result<Counter*> add_counter(std::string_view name, std::string_view help);
    Result<Gauge*> add_gauge(std::string_view name, std::string_view help);
    // 抓取时读取外部累积量/读数；类型仍分别是 counter/gauge。
    Result<void> add_observed_counter(std::string_view name, std::string_view help,
                                      std::function<std::uint64_t()> observe);
    Result<void> add_observed_gauge(std::string_view name, std::string_view help,
                                    std::function<std::uint64_t()> observe);
    // 标签名固定且唯一；标签值只允许 1..64 字节可见 ASCII，序列数上限 1..64。
    Result<LabeledCounter> add_labeled_counter(std::string_view name, std::string_view help,
                                               std::span<const std::string_view> label_names,
                                               std::size_t max_series = kDefaultMaxSeries);
    // 固定桶直方图：桩上界为微秒、严格递增、每桶 (0, 24h]、1..16 个；名称不得以
    // Prometheus 保留后缀 `_bucket`/`_sum`/`_count` 结尾。
    Result<Histogram> add_histogram(std::string_view name, std::string_view help,
                                    std::span<const std::uint64_t> upper_bounds_micros);

    // Prometheus 文本格式（version 0.0.4）。按指标名排序输出，结果确定。
    [[nodiscard]] std::string render_prometheus() const;

    [[nodiscard]] std::size_t family_count() const noexcept;
    [[nodiscard]] std::size_t capacity() const noexcept;

private:
    friend class LabeledCounter;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}   // namespace oly::obs
