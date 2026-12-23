#include <oly/app/task_worker_ops.hpp>
#include <oly/obs/metrics.hpp>

#include <catch2/catch_test_macros.hpp>

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>

#include <cstdint>
#include <memory>
#include <string>

namespace {

namespace net = boost::asio;
namespace http = boost::beast::http;
using tcp = net::ip::tcp;
using oly::app::OpsHttpRequest;
using oly::app::OpsHttpResponse;
using oly::app::TaskStorageSnapshot;
using oly::app::TaskStorageState;

TaskStorageSnapshot ready_snapshot() {
    TaskStorageSnapshot s;
    s.state = TaskStorageState::running;
    s.journal_available = true;
    return s;
}

struct Reply {
    unsigned status{};
    std::string content_type;
    std::string body;
};

Reply http_get(const std::uint16_t port, const http::verb verb, const std::string& target) {
    net::io_context io;
    boost::beast::tcp_stream stream(io);
    stream.expires_after(std::chrono::seconds(5));
    stream.connect(tcp::endpoint(net::ip::address_v4::loopback(), port));
    http::request<http::string_body> req(verb, target, 11);
    req.set(http::field::host, "127.0.0.1");
    http::write(stream, req);
    boost::beast::flat_buffer buffer;
    http::response<http::string_body> res;
    http::read(stream, buffer, res);
    Reply out;
    out.status = res.result_int();
    out.content_type = std::string{res[http::field::content_type]};
    out.body = std::move(res.body());
    return out;
}

}  // namespace

TEST_CASE("task worker readiness separates lane, journal and shutdown",
          "[unit][app][task_worker][ops]") {
    {
        TaskStorageSnapshot s;
        const auto r = oly::app::task_worker_readiness(s, false);
        REQUIRE_FALSE(r.ready);
        CHECK_FALSE(r.lane_ok);
        CHECK(r.lane_reason == "task_worker.starting");
        CHECK_FALSE(r.journal_ok);
        CHECK(r.journal_reason == "task_worker.journal_unavailable");
    }
    {
        const auto r = oly::app::task_worker_readiness(ready_snapshot(), false);
        REQUIRE(r.ready);
        CHECK(r.lane_ok);
        CHECK(r.journal_ok);
        CHECK(r.lane_reason.empty());
        CHECK(r.journal_reason.empty());
    }
    {
        auto s = ready_snapshot();
        const auto stopping = oly::app::task_worker_readiness(s, true);
        CHECK_FALSE(stopping.ready);
        CHECK(stopping.lane_reason == "task_worker.stopping");
        s.quiesced = true;
        CHECK(oly::app::task_worker_readiness(s, false).lane_reason == "task_worker.stopping");
        s.quiesced = false;
        s.state = TaskStorageState::quiescing;
        CHECK(oly::app::task_worker_readiness(s, false).lane_reason == "task_worker.stopping");
        s.state = TaskStorageState::stopped;
        CHECK(oly::app::task_worker_readiness(s, false).lane_reason == "task_worker.stopping");
        s.state = TaskStorageState::running;
        s.lane_exited = true;
        const auto exited = oly::app::task_worker_readiness(s, false);
        CHECK_FALSE(exited.ready);
        CHECK(exited.lane_reason == "task_worker.lane_exited");
        s.lane_exited = false;
        s.state = TaskStorageState::failed;
        CHECK(oly::app::task_worker_readiness(s, false).lane_reason ==
              "task_worker.lane_exited");
        s.state = TaskStorageState::running;
        s.journal_available = false;
        const auto no_journal = oly::app::task_worker_readiness(s, false);
        CHECK_FALSE(no_journal.ready);
        CHECK(no_journal.lane_ok);
        CHECK(no_journal.journal_reason == "task_worker.journal_unavailable");
    }
}

TEST_CASE("task worker ops routes expose health and bounded metrics",
          "[unit][app][task_worker][ops]") {
    oly::obs::MetricRegistry registry(64);
    TaskStorageSnapshot snapshot = ready_snapshot();
    snapshot.completed = 3;
    bool stopping = false;
    REQUIRE(oly::app::register_task_worker_metrics(
                registry, [&] { return snapshot; }, [&] { return stopping; })
                .has_value());
    REQUIRE(registry.family_count() >= 20);
    auto registered_inflight = registry.add_counter("oly_test_extra_total", "extra");
    REQUIRE(registered_inflight.has_value());

    auto live = oly::app::route_task_worker_ops({"GET", "/health/live"}, snapshot, stopping,
                                                registry);
    CHECK(live.status == 200);
    CHECK(live.body.find("\"check\":\"live\"") != std::string::npos);
    CHECK(live.body.find("\"ok\":true") != std::string::npos);

    auto ready = oly::app::route_task_worker_ops({"GET", "/health/ready?x=1"}, snapshot,
                                                 stopping, registry);
    CHECK(ready.status == 200);
    CHECK(ready.body.find("\"ok\":true") != std::string::npos);
    CHECK(ready.body.find("\"name\":\"worker_lane\",\"ok\":true") != std::string::npos);
    CHECK(ready.body.find("\"name\":\"journal\",\"ok\":true") != std::string::npos);

    snapshot.journal_available = false;
    ready = oly::app::route_task_worker_ops({"GET", "/health/ready"}, snapshot, stopping,
                                            registry);
    CHECK(ready.status == 503);
    CHECK(ready.body.find("\"name\":\"journal\",\"ok\":false,\"reason\":"
                          "\"task_worker.journal_unavailable\"") != std::string::npos);

    snapshot = ready_snapshot();
    stopping = true;
    ready = oly::app::route_task_worker_ops({"GET", "/health/ready"}, snapshot, stopping,
                                            registry);
    CHECK(ready.status == 503);
    CHECK(ready.body.find("\"reason\":\"task_worker.stopping\"") != std::string::npos);
    stopping = false;

    const auto metrics = oly::app::route_task_worker_ops({"GET", "/metrics"}, snapshot,
                                                         stopping, registry);
    CHECK(metrics.status == 200);
    CHECK(metrics.content_type.find("text/plain") == 0);
    CHECK(metrics.content_type.find("0.0.4") != std::string::npos);
    CHECK(metrics.body.find("# HELP oly_task_worker_ready ") != std::string::npos);
    CHECK(metrics.body.find("oly_task_worker_ready 1\n") != std::string::npos);
    CHECK(metrics.body.find("oly_task_worker_completed_total 0\n") != std::string::npos);
    snapshot.completed = 5;
    const auto updated = oly::app::route_task_worker_ops({"GET", "/metrics"}, snapshot,
                                                         stopping, registry);
    CHECK(updated.body.find("oly_task_worker_completed_total 5\n") != std::string::npos);

    auto missing = oly::app::route_task_worker_ops({"GET", "/metrics/extra"}, snapshot,
                                                   stopping, registry);
    CHECK(missing.status == 404);
    CHECK(missing.body.find("not_found") != std::string::npos);
    auto method = oly::app::route_task_worker_ops({"POST", "/health/live"}, snapshot, stopping,
                                                  registry);
    CHECK(method.status == 405);
    CHECK(method.body.find("method_not_allowed") != std::string::npos);

    oly::obs::MetricRegistry empty(4);
    auto no_observer = oly::app::register_task_worker_metrics(empty, {}, {});
    REQUIRE_FALSE(no_observer.has_value());
    CHECK(no_observer.error().code == "obs.metric_observer_missing");
}

TEST_CASE("task worker ops server serves bounded HTTP and closes cleanly",
          "[unit][app][task_worker][ops]") {
    oly::obs::MetricRegistry registry(32);
    TaskStorageSnapshot snapshot = ready_snapshot();
    REQUIRE(oly::app::register_task_worker_metrics(
                registry, [&] { return snapshot; }, [] { return false; })
                .has_value());

    oly::app::TaskWorkerOpsOptions options;
    options.host = "127.0.0.1";
    options.port = 0;
    oly::app::TaskWorkerOpsServer server(
        [&](const OpsHttpRequest& request) {
            return oly::app::route_task_worker_ops(request, snapshot, false, registry);
        },
        options);
    REQUIRE_FALSE(server.running());
    const auto started = server.start();
    REQUIRE(started.has_value());
    REQUIRE(*started != 0);
    CHECK(server.running());
    CHECK(server.port() == *started);

    const auto live = http_get(*started, http::verb::get, "/health/live");
    CHECK(live.status == 200);
    CHECK(live.body.find("\"check\":\"live\"") != std::string::npos);
    const auto ready = http_get(*started, http::verb::get, "/health/ready");
    CHECK(ready.status == 200);
    const auto metrics = http_get(*started, http::verb::get, "/metrics");
    CHECK(metrics.status == 200);
    CHECK(metrics.content_type.find("text/plain") == 0);
    CHECK(metrics.body.find("oly_task_worker_live 1\n") != std::string::npos);
    const auto not_found = http_get(*started, http::verb::get, "/nope");
    CHECK(not_found.status == 404);
    const auto method = http_get(*started, http::verb::post, "/health/live");
    CHECK(method.status == 405);

    server.stop();
    CHECK_FALSE(server.running());
    server.stop();

    // Restart is a fresh start after a clean stop (new listener).
    const auto restarted = server.start();
    REQUIRE(restarted.has_value());
    CHECK(http_get(*restarted, http::verb::get, "/health/live").status == 200);
    // A running server cannot be started twice.
    const auto duplicate = server.start();
    REQUIRE_FALSE(duplicate.has_value());
    CHECK(duplicate.error().code == "task_worker.ops_already_started");
    server.stop();
    CHECK_FALSE(server.running());

    // Non-loopback binds require explicit opt-in and numeric hosts only.
    oly::app::TaskWorkerOpsOptions second_options;
    second_options.host = "127.0.0.1";
    second_options.port = 0;
    oly::app::TaskWorkerOpsOptions open_options = second_options;
    open_options.port = 0;
    open_options.host = "0.0.0.0";
    oly::app::TaskWorkerOpsServer open(
        [&](const OpsHttpRequest& request) {
            return oly::app::route_task_worker_ops(request, snapshot, false, registry);
        },
        open_options);
    const auto denied = open.start();
    REQUIRE_FALSE(denied.has_value());
    CHECK(denied.error().code == "task_worker.ops_plaintext_denied");
    open_options.allow_non_loopback_plaintext = true;
    oly::app::TaskWorkerOpsServer allowed(
        [&](const OpsHttpRequest& request) {
            return oly::app::route_task_worker_ops(request, snapshot, false, registry);
        },
        open_options);
    const auto bound = allowed.start();
    REQUIRE(bound.has_value());
    allowed.stop();

    oly::app::TaskWorkerOpsOptions bad_host = second_options;
    bad_host.port = 0;
    bad_host.host = "localhost";
    oly::app::TaskWorkerOpsServer invalid(
        [&](const OpsHttpRequest& request) {
            return oly::app::route_task_worker_ops(request, snapshot, false, registry);
        },
        bad_host);
    const auto invalid_result = invalid.start();
    REQUIRE_FALSE(invalid_result.has_value());
    CHECK(invalid_result.error().code == "task_worker.ops_invalid_host");
}
