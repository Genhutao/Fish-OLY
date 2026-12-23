#include "oly/app/task_worker_ops.hpp"

#include "oly/log/log.hpp"

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/beast/core/error.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/http.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <exception>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace oly::app {
namespace {

namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;
using tcp = net::ip::tcp;

std::string_view path_of(const std::string_view target) noexcept {
    const auto qpos = target.find('?');
    return qpos == std::string_view::npos ? target : target.substr(0, qpos);
}

std::string json_error(const char* const code, const char* const message) {
    std::string out{"{\"error\":{\"code\":\""};
    out += code;
    out += "\",\"message\":\"";
    out += message;
    out += "\"}}";
    return out;
}

}  // namespace

TaskWorkerReadiness task_worker_readiness(const TaskStorageSnapshot& snapshot,
                                          const bool stop_requested) {
    TaskWorkerReadiness out;
    const bool stopping = stop_requested || snapshot.state == TaskStorageState::quiescing ||
                          snapshot.state == TaskStorageState::stopped || snapshot.quiesced;
    if (snapshot.state == TaskStorageState::failed || snapshot.lane_exited) {
        out.lane_reason = "task_worker.lane_exited";
    } else if (stopping) {
        out.lane_reason = "task_worker.stopping";
    } else if (snapshot.state != TaskStorageState::running) {
        out.lane_reason = "task_worker.starting";
    } else {
        out.lane_ok = true;
    }
    out.journal_ok = snapshot.journal_available;
    if (!out.journal_ok) out.journal_reason = "task_worker.journal_unavailable";
    out.ready = out.lane_ok && out.journal_ok;
    return out;
}

Result<void> register_task_worker_metrics(obs::MetricRegistry& registry,
                                          std::function<TaskStorageSnapshot()> snapshot,
                                          std::function<bool()> stop_requested) {
    if (!snapshot || !stop_requested) {
        return unexpected(err("obs.metric_observer_missing", "observer callback required"));
    }
    const auto counter = [&](const char* const name, const char* const help,
                             std::function<std::uint64_t(const TaskStorageSnapshot&)> pick) {
        return registry.add_observed_counter(
            name, help, [snapshot, pick = std::move(pick)] { return pick(snapshot()); });
    };
    const auto gauge = [&](const char* const name, const char* const help,
                           std::function<std::uint64_t(const TaskStorageSnapshot&)> pick) {
        return registry.add_observed_gauge(
            name, help, [snapshot, pick = std::move(pick)] { return pick(snapshot()); });
    };

    if (auto r = gauge("oly_task_worker_live", "1 while the task worker process is live",
                       [](const TaskStorageSnapshot&) { return std::uint64_t{1}; });
        !r) {
        return r;
    }
    if (auto r = gauge("oly_task_worker_ready",
                       "1 when the task worker storage lane and journal are ready",
                       [snapshot, stop_requested](const TaskStorageSnapshot& s) {
                           return task_worker_readiness(s, stop_requested()).ready ? 1u : 0u;
                       });
        !r) {
        return r;
    }
    if (auto r = gauge("oly_task_worker_quiesced", "1 when the storage lane is quiesced",
                       [](const TaskStorageSnapshot& s) {
                           return s.quiesced ? std::uint64_t{1} : std::uint64_t{0};
                       });
        !r) {
        return r;
    }
    if (auto r = gauge("oly_task_worker_lane_exited",
                       "1 when the storage lane thread has exited",
                       [](const TaskStorageSnapshot& s) {
                           return s.lane_exited ? std::uint64_t{1} : std::uint64_t{0};
                       });
        !r) {
        return r;
    }
    if (auto r = gauge("oly_task_worker_journal_available",
                       "1 when the bounded task result journal is available",
                       [](const TaskStorageSnapshot& s) {
                           return s.journal_available ? std::uint64_t{1} : std::uint64_t{0};
                       });
        !r) {
        return r;
    }
    if (auto r = gauge("oly_task_worker_queued_controls", "Bounded worker controls queued",
                       [](const TaskStorageSnapshot& s) {
                           return static_cast<std::uint64_t>(s.queued_controls);
                       });
        !r) {
        return r;
    }
    if (auto r = gauge("oly_task_worker_in_flight", "Task executions currently in flight",
                       [](const TaskStorageSnapshot& s) {
                           return static_cast<std::uint64_t>(s.in_flight);
                       });
        !r) {
        return r;
    }
    if (auto r = gauge("oly_task_worker_pending_results", "Known results pending publication",
                       [](const TaskStorageSnapshot& s) {
                           return static_cast<std::uint64_t>(s.pending_results);
                       });
        !r) {
        return r;
    }
    if (auto r = gauge("oly_task_worker_pending_recoveries",
                       "In-flight recovery slots currently held",
                       [](const TaskStorageSnapshot& s) {
                           return static_cast<std::uint64_t>(s.pending_recoveries);
                       });
        !r) {
        return r;
    }
    if (auto r = gauge("oly_task_worker_retained_outstanding",
                       "Outstanding journal rows on the last scanned page",
                       [](const TaskStorageSnapshot& s) {
                           return static_cast<std::uint64_t>(s.retained_outstanding);
                       });
        !r) {
        return r;
    }

    if (auto r = counter("oly_task_worker_pumps_total", "Storage lane pumps executed",
                         [](const TaskStorageSnapshot& s) { return s.pumps; });
        !r) {
        return r;
    }
    if (auto r = counter("oly_task_worker_ticks_coalesced_total",
                         "Worker ticks coalesced into a pending pump",
                         [](const TaskStorageSnapshot& s) { return s.ticks_coalesced; });
        !r) {
        return r;
    }
    if (auto r = counter("oly_task_worker_controls_rejected_total",
                         "Control enqueues rejected because the bounded queue was full",
                         [](const TaskStorageSnapshot& s) { return s.controls_rejected; });
        !r) {
        return r;
    }
    if (auto r = counter("oly_task_worker_completed_total",
                         "Task results observed as completed (not a success guarantee)",
                         [](const TaskStorageSnapshot& s) { return s.completed; });
        !r) {
        return r;
    }
    if (auto r = counter("oly_task_worker_unknown_total",
                         "Task outcomes observed as unknown/not confirmed",
                         [](const TaskStorageSnapshot& s) { return s.unknown; });
        !r) {
        return r;
    }
    if (auto r = counter("oly_task_worker_commands_expired_total",
                         "Commands terminalized by deadline expiry",
                         [](const TaskStorageSnapshot& s) { return s.commands_expired; });
        !r) {
        return r;
    }
    if (auto r = counter("oly_task_worker_command_expiries_marked_total",
                         "Commands marked reconciliation_pending with evidence",
                         [](const TaskStorageSnapshot& s) {
                             return s.command_expiries_marked;
                         });
        !r) {
        return r;
    }
    if (auto r = counter("oly_task_worker_command_expiry_errors_total",
                         "Command expiry scan errors (retried next pump)",
                         [](const TaskStorageSnapshot& s) {
                             return s.command_expiry_errors;
                         });
        !r) {
        return r;
    }
    if (auto r = counter("oly_task_worker_journal_retained_total",
                         "Journal rows retained after successful revalidation",
                         [](const TaskStorageSnapshot& s) { return s.journal_retained; });
        !r) {
        return r;
    }
    if (auto r = counter("oly_task_worker_journal_retried_total",
                         "Journal rows that failed revalidation and were retained",
                         [](const TaskStorageSnapshot& s) { return s.journal_retried; });
        !r) {
        return r;
    }
    if (auto r = counter("oly_task_worker_retained_scanned_total",
                         "Retained journal rows scanned",
                         [](const TaskStorageSnapshot& s) { return s.retained_scanned; });
        !r) {
        return r;
    }
    if (auto r = counter("oly_task_worker_revalidated_total", "Results revalidated",
                         [](const TaskStorageSnapshot& s) { return s.revalidated; });
        !r) {
        return r;
    }
    return {};
}

OpsHttpResponse route_task_worker_ops(const OpsHttpRequest& request,
                                      const TaskStorageSnapshot& snapshot,
                                      const bool stop_requested,
                                      const obs::MetricRegistry& metrics) {
    if (request.method != "GET") {
        return OpsHttpResponse{405, "application/json",
                               json_error("method_not_allowed", "GET required")};
    }
    const auto path = path_of(request.target);
    if (path == "/health/live") {
        return OpsHttpResponse{200, "application/json",
                               "{\"check\":\"live\",\"ok\":true,\"scope\":\"local_lifecycle\"}"};
    }
    if (path == "/health/ready") {
        const auto readiness = task_worker_readiness(snapshot, stop_requested);
        std::string body{"{\"check\":\"ready\",\"ok\":"};
        body += readiness.ready ? "true" : "false";
        body += ",\"scope\":\"worker_lane_and_storage\",\"components\":[{\"name\":\"worker_lane\","
                "\"ok\":";
        body += readiness.lane_ok ? "true" : "false";
        if (!readiness.lane_ok) {
            body += ",\"reason\":\"";
            body += readiness.lane_reason;
            body += '"';
        }
        body += "},{\"name\":\"journal\",\"ok\":";
        body += readiness.journal_ok ? "true" : "false";
        if (!readiness.journal_ok) {
            body += ",\"reason\":\"";
            body += readiness.journal_reason;
            body += '"';
        }
        body += "}]}";
        return OpsHttpResponse{readiness.ready ? 200u : 503u, "application/json",
                               std::move(body)};
    }
    if (path == "/metrics") {
        return OpsHttpResponse{200, "text/plain; version=0.0.4; charset=utf-8",
                               metrics.render_prometheus()};
    }
    return OpsHttpResponse{404, "application/json",
                           json_error("not_found", "unknown operations path")};
}

struct TaskWorkerOpsServer::Impl {
    struct Session;

    Impl(Handler h, TaskWorkerOpsOptions o) : handler(std::move(h)), options(std::move(o)) {}

    Handler handler;
    TaskWorkerOpsOptions options;
    net::io_context io;
    std::unique_ptr<tcp::acceptor> acceptor;
    std::vector<std::weak_ptr<Session>> sessions;
    std::thread thread;
    std::atomic<bool> running{false};
    std::atomic<bool> stop_requested{false};
    std::atomic<std::uint16_t> bound_port{0};

    void prune_sessions() {
        std::erase_if(sessions, [](const std::weak_ptr<Session>& weak) { return weak.expired(); });
    }

    void accept_next();
    void close_all();
};

struct TaskWorkerOpsServer::Impl::Session : std::enable_shared_from_this<Session> {
    Session(Impl& owner, tcp::socket s)
        : impl(owner), socket(std::move(s)), timer(socket.get_executor()) {
        const auto header_limit =
            static_cast<std::uint32_t>(std::min<std::size_t>(impl.options.max_header_bytes, 1u << 20));
        parser.header_limit(header_limit);
        parser.body_limit(1024);
    }

    void start() {
        auto self = shared_from_this();
        timer.expires_after(impl.options.io_timeout);
        timer.async_wait([self](const boost::system::error_code ec) {
            if (!ec) self->close();
        });
        http::async_read(
            socket, buffer, parser,
            [self](const boost::system::error_code ec, std::size_t) {
                self->timer.cancel();
                if (ec) {
                    self->close();
                    return;
                }
                const auto& req = self->parser.get();
                OpsHttpRequest in{std::string(req.method_string()), std::string(req.target())};
                OpsHttpResponse out;
                try {
                    out = self->impl.handler(in);
                } catch (...) {
                    out = OpsHttpResponse{500, "application/json",
                                          json_error("internal_error", "operations route failed")};
                }
                auto res = std::make_shared<http::response<http::string_body>>(
                    static_cast<http::status>(out.status), 11);
                res->set(http::field::server, "oly");
                res->set(http::field::content_type, out.content_type);
                res->set(http::field::connection, "close");
                res->body() = std::move(out.body);
                res->prepare_payload();
                http::async_write(self->socket, *res,
                                  [self, res](const boost::system::error_code, std::size_t) {
                                      self->close();
                                  });
            });
    }

    void close() noexcept {
        boost::system::error_code ec;
        timer.cancel();
        socket.shutdown(tcp::socket::shutdown_both, ec);
        socket.close(ec);
    }

    Impl& impl;
    tcp::socket socket;
    net::steady_timer timer;
    beast::flat_buffer buffer;
    http::request_parser<http::string_body> parser;
};

void TaskWorkerOpsServer::Impl::accept_next() {
    if (!acceptor || !acceptor->is_open() || stop_requested.load()) return;
    acceptor->async_accept([this](const boost::system::error_code ec, tcp::socket socket) {
        if (ec) {
            if (ec == net::error::operation_aborted || stop_requested.load()) return;
            OLY_LOG_WARN(app, "task worker ops accept failed code={}", ec.value());
            accept_next();
            return;
        }
        prune_sessions();
        auto session = std::make_shared<Session>(*this, std::move(socket));
        sessions.emplace_back(session);
        session->start();
        accept_next();
    });
}

void TaskWorkerOpsServer::Impl::close_all() {
    stop_requested.store(true);
    if (acceptor) {
        boost::system::error_code ec;
        acceptor->close(ec);
    }
    for (auto& weak : sessions) {
        if (auto session = weak.lock()) session->close();
    }
    sessions.clear();
}

TaskWorkerOpsServer::TaskWorkerOpsServer(Handler handler, TaskWorkerOpsOptions options)
    : impl_(std::make_unique<Impl>(std::move(handler), std::move(options))) {}

TaskWorkerOpsServer::~TaskWorkerOpsServer() { stop(); }

Result<std::uint16_t> TaskWorkerOpsServer::start() {
    if (impl_->thread.joinable() || impl_->running.load()) {
        return unexpected(err("task_worker.ops_already_started",
                              "operations server already started"));
    }
    if (!impl_->handler) {
        return unexpected(err("task_worker.ops_handler_missing", "ops handler required"));
    }
    boost::system::error_code ec;
    const auto address = net::ip::make_address(impl_->options.host, ec);
    if (ec) {
        return unexpected(err("task_worker.ops_invalid_host",
                              "operations host must be a numeric address"));
    }
    if (!address.is_loopback() && !impl_->options.allow_non_loopback_plaintext) {
        return unexpected(err("task_worker.ops_plaintext_denied",
                              "non-loopback operations bind requires explicit opt-in"));
    }
    const tcp::endpoint endpoint(address, impl_->options.port);
    impl_->acceptor = std::make_unique<tcp::acceptor>(impl_->io);
    impl_->acceptor->open(endpoint.protocol(), ec);
    if (ec) {
        impl_->acceptor.reset();
        return unexpected(err("task_worker.ops_bind_failed", "operations bind failed"));
    }
    impl_->acceptor->set_option(net::socket_base::reuse_address(true), ec);
    impl_->acceptor->bind(endpoint, ec);
    if (ec) {
        boost::system::error_code ignored;
        impl_->acceptor->close(ignored);
        impl_->acceptor.reset();
        return unexpected(err("task_worker.ops_bind_failed", "operations bind failed"));
    }
    impl_->acceptor->listen(net::socket_base::max_listen_connections, ec);
    if (ec) {
        boost::system::error_code ignored;
        impl_->acceptor->close(ignored);
        impl_->acceptor.reset();
        return unexpected(err("task_worker.ops_bind_failed", "operations bind failed"));
    }
    const auto local = impl_->acceptor->local_endpoint(ec);
    if (ec) {
        boost::system::error_code ignored;
        impl_->acceptor->close(ignored);
        impl_->acceptor.reset();
        return unexpected(err("task_worker.ops_bind_failed", "operations bind failed"));
    }
    impl_->bound_port.store(local.port(), std::memory_order_relaxed);
    impl_->stop_requested.store(false, std::memory_order_relaxed);
    // io_context stops when the previous run() returns after close_all(); restart it
    // before arming a new acceptor so the fresh listener thread actually polls.
    impl_->io.restart();
    impl_->accept_next();
    try {
        impl_->thread = std::thread([impl = impl_.get()] { impl->io.run(); });
    } catch (...) {
        impl_->stop_requested.store(true, std::memory_order_relaxed);
        boost::system::error_code ignored;
        if (impl_->acceptor) impl_->acceptor->close(ignored);
        impl_->acceptor.reset();
        return unexpected(err("task_worker.ops_start_failed",
                              "operations listener thread failed to start"));
    }
    impl_->running.store(true, std::memory_order_release);
    return local.port();
}

void TaskWorkerOpsServer::stop() noexcept {
    if (!impl_) return;
    if (impl_->thread.joinable()) {
        if (!impl_->stop_requested.load()) {
            net::post(impl_->io, [impl = impl_.get()] { impl->close_all(); });
        }
        impl_->thread.join();
    }
    impl_->running.store(false, std::memory_order_release);
}

bool TaskWorkerOpsServer::running() const noexcept {
    return impl_ && impl_->running.load(std::memory_order_acquire);
}

std::uint16_t TaskWorkerOpsServer::port() const noexcept {
    return impl_ ? impl_->bound_port.load(std::memory_order_relaxed) : 0;
}

}  // namespace oly::app
