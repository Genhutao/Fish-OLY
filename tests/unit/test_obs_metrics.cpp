#include <oly/obs/metrics.hpp>

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>

using oly::obs::MetricRegistry;

namespace {
std::string_view line_containing(const std::string& text, const std::string_view needle) {
    for (std::size_t pos = text.find(needle); pos != std::string::npos;
         pos = text.find(needle, pos + 1)) {
        if (pos == 0 || text[pos - 1] == '\n') {
            const auto end = text.find('\n', pos);
            return std::string_view{text}.substr(pos, end == std::string::npos ? end : end - pos);
        }
    }
    return {};
}
}  // namespace

TEST_CASE("metric registry exports deterministic prometheus text", "[obs][metrics]") {
    MetricRegistry registry(4);
    auto requests = registry.add_counter("oly_z_requests_total", "offered requests");
    REQUIRE(requests.has_value());
    auto inflight = registry.add_gauge("oly_a_inflight", "in-flight work");
    REQUIRE(inflight.has_value());
    (*requests)->increment();
    (*requests)->increment(4);
    (*inflight)->set(7);
    (*inflight)->increment();
    (*inflight)->decrement(2);
    CHECK((*requests)->value() == 5);
    CHECK((*inflight)->value() == 6);
    CHECK(registry.family_count() == 2);
    CHECK(registry.capacity() == 4);

    const auto text = registry.render_prometheus();
    // Sorted by metric name regardless of registration order.
    CHECK(text.find("oly_a_inflight") < text.find("oly_z_requests_total"));
    CHECK(text == "# HELP oly_a_inflight in-flight work\n"
                   "# TYPE oly_a_inflight gauge\n"
                   "oly_a_inflight 6\n"
                   "# HELP oly_z_requests_total offered requests\n"
                   "# TYPE oly_z_requests_total counter\n"
                   "oly_z_requests_total 5\n");
}

TEST_CASE("metric registry validates names, help and capacity", "[obs][metrics]") {
    MetricRegistry registry(1);
    auto ok = registry.add_counter("oly_ok_total", "fine");
    REQUIRE(ok.has_value());
    auto dup = registry.add_counter("oly_ok_total", "again");
    REQUIRE_FALSE(dup.has_value());
    CHECK(dup.error().code == "obs.metric_duplicate");
    auto full = registry.add_counter("oly_second_total", "capacity");
    REQUIRE_FALSE(full.has_value());
    CHECK(full.error().code == "obs.metric_capacity");

    MetricRegistry loose(4);
    const std::string long_name = "a" + std::string(128, 'b');
    const std::string long_help(300, 'h');
    for (const std::string_view bad : {std::string_view{}, std::string_view{"1bad"},
                                       std::string_view{"bad-name"}, std::string_view{"bad name"},
                                       std::string_view{long_name}}) {
        INFO(bad);
        auto r = loose.add_counter(bad, "help");
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().code == "obs.metric_name_invalid");
    }
    for (const std::string_view bad_help : {std::string_view{}, std::string_view{"line\nbreak"},
                                            std::string_view("tab\there"),
                                            std::string_view{long_help}}) {
        auto r = loose.add_counter("oly_help_check_total", bad_help);
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().code == "obs.metric_help_invalid");
    }
}

TEST_CASE("labeled counters pre-bind fixed series and enforce bounds", "[obs][metrics]") {
    MetricRegistry registry(4);
    const std::array<std::string_view, 1> labels{"class"};
    auto family = registry.add_labeled_counter("oly_http_responses_total", "responses",
                                               labels, 3);
    REQUIRE(family.has_value());
    const std::array<std::string_view, 1> ok{"2xx"};
    const std::array<std::string_view, 1> redirect{"3xx"};
    const std::array<std::string_view, 1> client{"4xx"};
    const std::array<std::string_view, 1> server{"5xx"};
    auto* ok_counter = family->bind(ok);
    REQUIRE(ok_counter != nullptr);
    CHECK(family->bind(ok) == ok_counter);
    auto* redirect_counter = family->bind(redirect);
    REQUIRE(redirect_counter != nullptr);
    auto* client_counter = family->bind(client);
    REQUIRE(client_counter != nullptr);
    ok_counter->increment(2);
    client_counter->increment();
    CHECK(family->series() == 3);
    // Fourth distinct series exceeds max_series: rejected, counted, no crash.
    CHECK(family->bind(server) == nullptr);
    CHECK(family->dropped() == 1);
    CHECK(family->series() == 3);
    // Wrong arity and invalid characters are rejected too.
    const std::array<std::string_view, 2> two{"a", "b"};
    CHECK(family->bind(two) == nullptr);
    const std::array<std::string_view, 1> non_ascii{"\x7f"};
    CHECK(family->bind(non_ascii) == nullptr);
    CHECK(family->dropped() == 3);

    const auto text = registry.render_prometheus();
    CHECK(text.find("# TYPE oly_http_responses_total counter\n") != std::string::npos);
    CHECK(text.find("oly_http_responses_total{class=\"2xx\"} 2\n") != std::string::npos);
    CHECK(text.find("oly_http_responses_total{class=\"4xx\"} 1\n") != std::string::npos);
    CHECK(text.find("5xx") == std::string::npos);

    auto empty = registry.add_labeled_counter("oly_bad_labels_total", "bad", {});
    REQUIRE_FALSE(empty.has_value());
    CHECK(empty.error().code == "obs.metric_labels_invalid");
    const std::array<std::string_view, 2> duplicate_labels{"same", "same"};
    auto dup = registry.add_labeled_counter("oly_bad_dup_total", "bad", duplicate_labels);
    REQUIRE_FALSE(dup.has_value());
    CHECK(dup.error().code == "obs.metric_labels_invalid");
    const std::array<std::string_view, 1> bad_label{"bad-label"};
    auto bad = registry.add_labeled_counter("oly_bad_name_total", "bad", bad_label);
    REQUIRE_FALSE(bad.has_value());
    CHECK(bad.error().code == "obs.metric_labels_invalid");
    auto zero = registry.add_labeled_counter("oly_zero_series_total", "bad", labels, 0);
    REQUIRE_FALSE(zero.has_value());
    CHECK(zero.error().code == "obs.metric_series_limit");
    auto huge = registry.add_labeled_counter("oly_huge_series_total", "bad", labels, 65);
    REQUIRE_FALSE(huge.has_value());
    CHECK(huge.error().code == "obs.metric_series_limit");
}

TEST_CASE("observed gauges and counters tolerate failing observers", "[obs][metrics]") {
    MetricRegistry registry(8);
    std::uint64_t value = 11;
    REQUIRE(registry.add_observed_gauge(
                      "oly_observed", "sampled at scrape", [&] { return value; })
                .has_value());
    auto counter = registry.add_counter("oly_manual_total", "manual");
    REQUIRE(counter.has_value());
    (*counter)->increment(3);
    std::size_t calls = 0;
    REQUIRE(registry.add_observed_counter(
                      "oly_throwing_total", "observer throws", [&]() -> std::uint64_t {
                          ++calls;
                          throw std::runtime_error("boom");
                      })
                .has_value());
    REQUIRE(registry.add_observed_counter(
                      "oly_counted_total", "observer counter", [&] { return value * 2; })
                .has_value());

    auto text = registry.render_prometheus();
    CHECK(line_containing(text, "oly_observed ") == "oly_observed 11");
    CHECK(line_containing(text, "# TYPE oly_observed ") == "# TYPE oly_observed gauge");
    CHECK(line_containing(text, "oly_throwing_total ") == "oly_throwing_total 0");
    CHECK(calls == 1);
    value = 21;
    text = registry.render_prometheus();
    CHECK(line_containing(text, "oly_observed ") == "oly_observed 21");
    CHECK(line_containing(text, "oly_counted_total ") == "oly_counted_total 42");
    CHECK(line_containing(text, "# TYPE oly_counted_total ") ==
          "# TYPE oly_counted_total counter");

    auto missing = registry.add_observed_gauge("oly_missing", "no observer", {});
    REQUIRE_FALSE(missing.has_value());
    CHECK(missing.error().code == "obs.metric_observer_missing");

    // Help backslashes are escaped; label values escape quotes and backslashes.
    MetricRegistry escapes(4);
    REQUIRE(escapes.add_counter("oly_escape_total", "a\\b").has_value());
    const std::array<std::string_view, 1> label{"route"};
    auto labeled = escapes.add_labeled_counter("oly_label_escape_total", "escape",
                                               label, 4);
    REQUIRE(labeled.has_value());
    const std::array<std::string_view, 1> tricky{"a\"b\\c"};
    REQUIRE(labeled->bind(tricky) != nullptr);
    const auto rendered = escapes.render_prometheus();
    CHECK(rendered.find("# HELP oly_escape_total a\\\\b\n") != std::string::npos);
    CHECK(rendered.find("oly_label_escape_total{route=\"a\\\"b\\\\c\"} 0\n") !=
          std::string::npos);
}
