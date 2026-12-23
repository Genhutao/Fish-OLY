#include "oly/obs/metrics.hpp"

#include <algorithm>
#include <mutex>
#include <vector>

namespace oly::obs {
namespace {

bool ascii_alpha(const char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}
bool ascii_digit(const char c) noexcept { return c >= '0' && c <= '9'; }

// Prometheus 指标名：[a-zA-Z_:][a-zA-Z0-9_:]*，有界长度。
bool valid_metric_name(const std::string_view name) noexcept {
    if (name.empty() || name.size() > MetricRegistry::kMaxNameChars) return false;
    const char first = name.front();
    if (!(ascii_alpha(first) || first == '_' || first == ':')) return false;
    for (const char c : name) {
        if (!(ascii_alpha(c) || ascii_digit(c) || c == '_' || c == ':')) return false;
    }
    return true;
}

// 帮助文本为单行可见 ASCII；反斜杠在渲染时转义（Prometheus HELP 约定）。
bool valid_help(const std::string_view help) noexcept {
    if (help.empty() || help.size() > MetricRegistry::kMaxHelpChars) return false;
    for (const char c : help) {
        const auto u = static_cast<unsigned char>(c);
        if (u < 0x20 || u > 0x7e) return false;
    }
    return true;
}

// 标签名：[a-zA-Z_][a-zA-Z0-9_]*，有界长度（不含冒号，避免与指标名空间混淆）。
bool valid_label_name(const std::string_view name) noexcept {
    if (name.empty() || name.size() > 32) return false;
    if (!(ascii_alpha(name.front()) || name.front() == '_')) return false;
    for (const char c : name) {
        if (!(ascii_alpha(c) || ascii_digit(c) || c == '_')) return false;
    }
    return true;
}

// 标签值只允许 1..64 字节可见 ASCII（空格起），把基数与转义面都锁死。
bool valid_label_value(const std::string_view value) noexcept {
    if (value.empty() || value.size() > MetricRegistry::kMaxLabelChars) return false;
    for (const char c : value) {
        const auto u = static_cast<unsigned char>(c);
        if (u < 0x20 || u > 0x7e) return false;
    }
    return true;
}

std::string escape_help(const std::string_view text) {
    std::string out;
    out.reserve(text.size() + 8);
    for (const char c : text) {
        if (c == '\\') {
            out += "\\\\";
        } else {
            out += c;
        }
    }
    return out;
}

void append_escaped_label_value(std::string& out, const std::string_view value) {
    for (const char c : value) {
        switch (c) {
            case '\\': out += "\\\\"; break;
            case '"': out += "\\\""; break;
            default: out += c; break;
        }
    }
}

const char* kind_name(const std::uint8_t kind) noexcept {
    // counter/observed_counter/labeled_counter -> counter；其余 -> gauge。
    return kind == 0 || kind == 2 || kind == 4 ? "counter" : "gauge";
}

}  // namespace

enum class FamilyKind : std::uint8_t {
    counter = 0,
    gauge = 1,
    observed_counter = 2,
    observed_gauge = 3,
    labeled_counter = 4,
};

struct MetricRegistry::Impl {
    struct Series {
        std::vector<std::string> values;
        std::string rendered_labels;   // 预渲染 `{k="v",...}`
        Counter counter;
    };

    struct Family {
        std::string name;
        std::string help;
        FamilyKind kind{FamilyKind::counter};
        Counter counter;
        Gauge gauge;
        std::function<std::uint64_t()> observe;
        std::vector<std::string> label_names;
        std::size_t max_series{0};
        std::vector<std::unique_ptr<Series>> series;
        std::size_t dropped{0};
    };

    explicit Impl(const std::size_t families) : max_families(families) {}

    const std::size_t max_families;
    mutable std::mutex mu;
    std::vector<std::unique_ptr<Family>> families;

    Result<Family*> add_family(std::string_view name, std::string_view help,
                               const FamilyKind kind, std::size_t* index_out = nullptr) {
        if (!valid_metric_name(name)) {
            return unexpected(err("obs.metric_name_invalid", "invalid metric name"));
        }
        if (!valid_help(help)) {
            return unexpected(err("obs.metric_help_invalid", "invalid metric help"));
        }
        std::lock_guard<std::mutex> lock(mu);
        for (const auto& family : families) {
            if (family->name == name) {
                return unexpected(err("obs.metric_duplicate", "metric already registered"));
            }
        }
        if (families.size() >= max_families) {
            return unexpected(err("obs.metric_capacity", "metric family capacity exhausted"));
        }
        auto family = std::make_unique<Family>();
        family->name = std::string{name};
        family->help = std::string{help};
        family->kind = kind;
        auto* raw = family.get();
        if (index_out != nullptr) *index_out = families.size();
        families.push_back(std::move(family));
        return raw;
    }

    Counter* bind_labeled(const std::size_t family_index,
                          const std::span<const std::string_view> values) {
        std::lock_guard<std::mutex> lock(mu);
        if (family_index >= families.size()) return nullptr;
        auto& family = *families[family_index];
        if (family.kind != FamilyKind::labeled_counter ||
            values.size() != family.label_names.size()) {
            family.dropped += 1;
            return nullptr;
        }
        bool valid = true;
        for (const auto value : values) valid = valid && valid_label_value(value);
        if (!valid) {
            family.dropped += 1;
            return nullptr;
        }
        for (auto& series : family.series) {
            bool same = true;
            for (std::size_t i = 0; i < values.size(); ++i) {
                same = same && series->values[i] == values[i];
            }
            if (same) return &series->counter;
        }
        if (family.series.size() >= family.max_series) {
            family.dropped += 1;
            return nullptr;
        }
        auto series = std::make_unique<Series>();
        series->values.reserve(values.size());
        std::string rendered{"{"};
        for (std::size_t i = 0; i < values.size(); ++i) {
            if (i != 0) rendered += ',';
            rendered += family.label_names[i];
            rendered += "=\"";
            append_escaped_label_value(rendered, values[i]);
            rendered += '"';
            series->values.emplace_back(values[i]);
        }
        rendered += '}';
        series->rendered_labels = std::move(rendered);
        auto* raw = &series->counter;
        family.series.push_back(std::move(series));
        return raw;
    }

    std::size_t series_count(const std::size_t family_index) const {
        std::lock_guard<std::mutex> lock(mu);
        return family_index < families.size() ? families[family_index]->series.size() : 0;
    }

    std::size_t dropped_count(const std::size_t family_index) const {
        std::lock_guard<std::mutex> lock(mu);
        return family_index < families.size() ? families[family_index]->dropped : 0;
    }

    std::string render() const {
        std::lock_guard<std::mutex> lock(mu);
        std::vector<const Family*> ordered;
        ordered.reserve(families.size());
        for (const auto& family : families) ordered.push_back(family.get());
        std::sort(ordered.begin(), ordered.end(),
                  [](const Family* a, const Family* b) { return a->name < b->name; });
        std::string out;
        out.reserve(1024);
        for (const auto* family : ordered) {
            out += "# HELP ";
            out += family->name;
            out += ' ';
            out += escape_help(family->help);
            out += "\n# TYPE ";
            out += family->name;
            out += ' ';
            out += kind_name(static_cast<std::uint8_t>(family->kind));
            out += '\n';
            if (family->kind == FamilyKind::labeled_counter) {
                std::vector<const Series*> series;
                series.reserve(family->series.size());
                for (const auto& item : family->series) series.push_back(item.get());
                std::sort(series.begin(), series.end(),
                          [](const Series* a, const Series* b) {
                              return a->rendered_labels < b->rendered_labels;
                          });
                for (const auto* item : series) {
                    out += family->name;
                    out += item->rendered_labels;
                    out += ' ';
                    out += std::to_string(item->counter.value());
                    out += '\n';
                }
                continue;
            }
            std::uint64_t value = 0;
            switch (family->kind) {
                case FamilyKind::counter: value = family->counter.value(); break;
                case FamilyKind::gauge: value = family->gauge.value(); break;
                case FamilyKind::observed_counter:
                case FamilyKind::observed_gauge:
                    try {
                        value = family->observe ? family->observe() : 0;
                    } catch (...) {
                        value = 0;
                    }
                    break;
                case FamilyKind::labeled_counter: break;
            }
            out += family->name;
            out += ' ';
            out += std::to_string(value);
            out += '\n';
        }
        return out;
    }
};

MetricRegistry::MetricRegistry(const std::size_t max_families)
    : impl_(std::make_unique<Impl>(max_families)) {}

MetricRegistry::~MetricRegistry() = default;
MetricRegistry::MetricRegistry(MetricRegistry&&) noexcept = default;
MetricRegistry& MetricRegistry::operator=(MetricRegistry&&) noexcept = default;

Result<Counter*> MetricRegistry::add_counter(const std::string_view name,
                                             const std::string_view help) {
    auto family = impl_->add_family(name, help, FamilyKind::counter);
    if (!family) return unexpected(family.error());
    return &(*family)->counter;
}

Result<Gauge*> MetricRegistry::add_gauge(const std::string_view name,
                                         const std::string_view help) {
    auto family = impl_->add_family(name, help, FamilyKind::gauge);
    if (!family) return unexpected(family.error());
    return &(*family)->gauge;
}

Result<void> MetricRegistry::add_observed_counter(const std::string_view name,
                                                  const std::string_view help,
                                                  std::function<std::uint64_t()> observe) {
    if (!observe) {
        return unexpected(err("obs.metric_observer_missing", "observer callback required"));
    }
    auto family = impl_->add_family(name, help, FamilyKind::observed_counter);
    if (!family) return unexpected(family.error());
    (*family)->observe = std::move(observe);
    return {};
}

Result<void> MetricRegistry::add_observed_gauge(const std::string_view name,
                                                const std::string_view help,
                                                std::function<std::uint64_t()> observe) {
    if (!observe) {
        return unexpected(err("obs.metric_observer_missing", "observer callback required"));
    }
    auto family = impl_->add_family(name, help, FamilyKind::observed_gauge);
    if (!family) return unexpected(family.error());
    (*family)->observe = std::move(observe);
    return {};
}

Result<LabeledCounter> MetricRegistry::add_labeled_counter(
    const std::string_view name, const std::string_view help,
    const std::span<const std::string_view> label_names, const std::size_t max_series) {
    if (label_names.empty() || label_names.size() > 8) {
        return unexpected(err("obs.metric_labels_invalid", "invalid label count"));
    }
    if (max_series == 0 || max_series > 64) {
        return unexpected(err("obs.metric_series_limit", "invalid series limit"));
    }
    for (std::size_t i = 0; i < label_names.size(); ++i) {
        if (!valid_label_name(label_names[i])) {
            return unexpected(err("obs.metric_labels_invalid", "invalid label name"));
        }
        for (std::size_t j = 0; j < i; ++j) {
            if (label_names[i] == label_names[j]) {
                return unexpected(err("obs.metric_labels_invalid", "duplicate label name"));
            }
        }
    }
    std::size_t index = 0;
    auto family = impl_->add_family(name, help, FamilyKind::labeled_counter, &index);
    if (!family) return unexpected(family.error());
    (*family)->max_series = max_series;
    for (const auto label : label_names) {
        (*family)->label_names.emplace_back(label);
    }
    return LabeledCounter{this, index};
}

std::string MetricRegistry::render_prometheus() const { return impl_->render(); }

std::size_t MetricRegistry::family_count() const noexcept {
    std::lock_guard<std::mutex> lock(impl_->mu);
    return impl_->families.size();
}

std::size_t MetricRegistry::capacity() const noexcept { return impl_->max_families; }

Counter* LabeledCounter::bind(const std::span<const std::string_view> label_values) {
    if (registry_ == nullptr) return nullptr;
    return registry_->impl_->bind_labeled(family_, label_values);
}

std::size_t LabeledCounter::series() const noexcept {
    if (registry_ == nullptr) return 0;
    return registry_->impl_->series_count(family_);
}

std::size_t LabeledCounter::dropped() const noexcept {
    if (registry_ == nullptr) return 0;
    return registry_->impl_->dropped_count(family_);
}

}  // namespace oly::obs
