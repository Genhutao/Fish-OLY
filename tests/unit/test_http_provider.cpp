// HTTP 供应商（OpenAI 兼容）的异步契约：begin 不阻塞、take 非阻塞、取走即删、
// abort 后不复活。用本机回环 beast 服务器做被测上游——不依赖外网，结果确定。
#include <oly/gateway/async.hpp>
#include <oly/gateway/http_provider.hpp>

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/socket_base.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/http.hpp>

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

using namespace oly;

namespace {

namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;
using tcp = net::ip::tcp;

// 极简回环 HTTP 服务器：固定应答体，非阻塞 accept 轮询（Windows 上从别的线程
// close 监听套接字不会唤醒阻塞中的 accept，只能轮询）。
class LoopbackServer {
public:
    LoopbackServer(std::string body, const unsigned status, bool echo = false)
        : acc_(io_), body_(std::move(body)), status_(status), echo_(echo) {
        const tcp::endpoint ep{net::ip::make_address("127.0.0.1"), 0};
        acc_.open(ep.protocol());
        acc_.set_option(net::socket_base::reuse_address(true));
        acc_.bind(ep);
        acc_.listen(8);
        acc_.non_blocking(true);
    }

    ~LoopbackServer() {
        stop_.store(true);
        if (thread_.joinable()) thread_.join();
    }

    unsigned short port() const { return acc_.local_endpoint().port(); }

    void start() { thread_ = std::thread([this] { serve(); }); }

private:
    void serve() {
        while (!stop_.load()) {
            boost::system::error_code ec;
            tcp::socket s(io_);
            acc_.accept(s, ec);
            if (ec) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                continue;
            }
            beast::flat_buffer buf;
            http::request<http::string_body> req;
            http::read(s, buf, req, ec);
            if (ec) continue;
            http::response<http::string_body> res{static_cast<http::status>(status_), 11};
            res.set(http::field::content_type, "application/json");
            res.body() = body_;
            if (echo_) {
                const auto content = req.body().find("shard-one") != std::string::npos
                                         ? "shard-one" : "shard-two";
                res.body() = std::string{R"({"choices":[{"message":{"content":")"} + content +
                             R"("}}],"usage":{"prompt_tokens":7,"completion_tokens":3}})";
            }
            res.prepare_payload();
            http::write(s, res, ec);
            s.shutdown(tcp::socket::shutdown_send, ec);
        }
    }

    net::io_context io_;
    tcp::acceptor acc_;
    std::string body_;
    unsigned status_;
    bool echo_;
    std::atomic<bool> stop_{false};
    std::thread thread_;
};

std::optional<gateway::Completion> poll_take(gateway::HttpLLMProvider& p, const uint64_t ref,
                                             const std::chrono::milliseconds cap) {
    const auto deadline = std::chrono::steady_clock::now() + cap;
    while (std::chrono::steady_clock::now() < deadline) {
        if (auto c = p.take(ref); c.has_value()) return c;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return std::nullopt;
}

}   // namespace

TEST_CASE("HTTP 供应商：begin/take 成功路径（文本 + token 用量）", "[gateway][http]") {
    LoopbackServer srv(
        R"({"choices":[{"message":{"content":"【千鹤】花开一瞬。"}}],)"
        R"("usage":{"prompt_tokens":7,"completion_tokens":3}})",
        200);
    srv.start();

    gateway::HttpLLMProvider::Config cfg;
    cfg.port = std::to_string(srv.port());
    cfg.timeout = std::chrono::milliseconds(2000);
    auto prov_r = gateway::HttpLLMProvider::create(cfg);
    REQUIRE(prov_r.has_value());
    auto& prov = **prov_r;

    gateway::CompletionRequest req;
    req.prompt = "苍月千鹤。";
    req.max_tokens = 64;
    REQUIRE(prov.begin(req, 7));   // 受理即返回，不等网络

    const auto got = poll_take(prov, 7, std::chrono::milliseconds(3000));
    REQUIRE(got.has_value());
    REQUIRE(got->ok);
    REQUIRE(got->text == "【千鹤】花开一瞬。");
    REQUIRE(got->provider == "http");
    REQUIRE(got->tokens_in == 7);
    REQUIRE(got->tokens_out == 3);
    REQUIRE_FALSE(prov.take(7).has_value());   // 取走即删（不重复交付）
}

TEST_CASE("HTTP 供应商：非 2xx 落五态分桶而非沉默", "[gateway][http]") {
    LoopbackServer srv(R"({"error":"overloaded"})", 503);
    srv.start();

    gateway::HttpLLMProvider::Config cfg;
    cfg.port = std::to_string(srv.port());
    cfg.timeout = std::chrono::milliseconds(2000);
    auto prov = gateway::HttpLLMProvider::create(cfg);
    REQUIRE(prov.has_value());

    gateway::CompletionRequest req;
    req.prompt = "x";
    REQUIRE((*prov)->begin(req, 11));
    const auto got = poll_take(**prov, 11, std::chrono::milliseconds(3000));
    REQUIRE(got.has_value());
    REQUIRE_FALSE(got->ok);
    REQUIRE(got->error_type == "503");
    REQUIRE(got->error_class == gateway::ErrorClass::Upstream);
}

TEST_CASE("HTTP 供应商：abort 之后不复活，同步面明确拒绝", "[gateway][http]") {
    LoopbackServer srv(R"({"choices":[{"message":{"content":"迟到"}}]})", 200);
    srv.start();

    gateway::HttpLLMProvider::Config cfg;
    cfg.port = std::to_string(srv.port());
    cfg.timeout = std::chrono::milliseconds(2000);
    auto prov = gateway::HttpLLMProvider::create(cfg);
    REQUIRE(prov.has_value());

    gateway::CompletionRequest req;
    req.prompt = "x";
    REQUIRE((*prov)->begin(req, 21));
    (*prov)->abort(21);
    // 给上游足够时间回包：即便它回来了，也不该出现在槽里
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    REQUIRE_FALSE((*prov)->take(21).has_value());

    const auto sync = (*prov)->complete(req);
    REQUIRE_FALSE(sync.ok);
    REQUIRE(sync.error_type == "async_only");
}

TEST_CASE("HTTP take_or_abort preserves an already published completion",
          "[gateway][http][close]") {
    LoopbackServer srv(
        R"({"choices":[{"message":{"content":"已到货"}}],)"
        R"("usage":{"prompt_tokens":5,"completion_tokens":2}})", 200);
    srv.start();

    gateway::HttpLLMProvider::Config cfg;
    cfg.port = std::to_string(srv.port());
    cfg.timeout = std::chrono::milliseconds(2000);
    auto prov = gateway::HttpLLMProvider::create(cfg);
    REQUIRE(prov.has_value());

    std::mutex mu;
    std::condition_variable cv;
    bool published = false;
    gateway::CompletionRequest req;
    req.prompt = "x";
    REQUIRE((*prov)->begin_notified(req, 31, [&] {
        std::lock_guard lk(mu);
        published = true;
        cv.notify_all();
    }));
    {
        std::unique_lock lk(mu);
        REQUIRE(cv.wait_for(lk, std::chrono::milliseconds(3000), [&] { return published; }));
    }
    // The result is already known when publication is closed: it must be transferred,
    // not erased like a plain abort would.
    const auto got = (*prov)->take_or_abort(31);
    REQUIRE(got.has_value());
    REQUIRE(got->ok);
    REQUIRE(got->text == "已到货");
    REQUIRE(got->usage_present);
    REQUIRE(got->tokens_in == 5);
    REQUIRE_FALSE((*prov)->take(31).has_value());
}

TEST_CASE("HTTP take_or_abort drops an in-flight reply without resurrection",
          "[gateway][http][close]") {
    LoopbackServer srv(R"({"choices":[{"message":{"content":"迟到"}}]})", 200);
    srv.start();

    gateway::HttpLLMProvider::Config cfg;
    cfg.port = std::to_string(srv.port());
    cfg.timeout = std::chrono::milliseconds(2000);
    auto prov = gateway::HttpLLMProvider::create(cfg);
    REQUIRE(prov.has_value());

    gateway::CompletionRequest req;
    req.prompt = "x";
    REQUIRE((*prov)->begin(req, 32));
    REQUIRE_FALSE((*prov)->take_or_abort(32).has_value());
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    REQUIRE_FALSE((*prov)->take(32).has_value());
}

TEST_CASE("HTTP reports missing usage as absent rather than zero", "[gateway][http][usage]") {
    LoopbackServer srv(R"({"choices":[{"message":{"content":"无语用"}}]})", 200);
    srv.start();

    gateway::HttpLLMProvider::Config cfg;
    cfg.port = std::to_string(srv.port());
    cfg.timeout = std::chrono::milliseconds(2000);
    auto prov = gateway::HttpLLMProvider::create(cfg);
    REQUIRE(prov.has_value());

    gateway::CompletionRequest req;
    req.prompt = "x";
    REQUIRE((*prov)->begin(req, 33));
    const auto got = poll_take(**prov, 33, std::chrono::milliseconds(3000));
    REQUIRE(got.has_value());
    REQUIRE(got->ok);
    REQUIRE_FALSE(got->usage_present);
}

TEST_CASE("HTTP notifies the correct owner when two gateway shards share one provider",
          "[gateway-async][http]") {
    using namespace std::chrono_literals;
    LoopbackServer srv("", 200, true);
    gateway::HttpLLMProvider::Config cfg;
    cfg.port = std::to_string(srv.port());
    cfg.timeout = 4s;
    cfg.io_threads = 2;
    auto provider = gateway::HttpLLMProvider::create(cfg);
    REQUIRE(provider);

    net::io_context owner1, owner2, caller;
    gateway::Gateway gw1(**provider), gw2(**provider);
    std::optional<gateway::GatewayAsync::RoundTrip> one, two;
    std::exception_ptr e1, e2;
    gateway::CompletionRequest r1, r2;
    r1.prompt = "shard-one";
    r2.prompt = "shard-two";
    net::co_spawn(caller, gateway::GatewayAsync::async_complete(owner1.get_executor(), gw1,
                  std::move(r1), 0, 5s), [&](std::exception_ptr e, auto trip) {
        e1 = std::move(e);
        one = std::move(trip);
    });
    net::co_spawn(caller, gateway::GatewayAsync::async_complete(owner2.get_executor(), gw2,
                  std::move(r2), 0, 5s), [&](std::exception_ptr e, auto trip) {
        e2 = std::move(e);
        two = std::move(trip);
    });
    caller.poll();
    owner1.poll();
    owner2.poll();
    REQUIRE(gw1.counters().async_started == 1);
    REQUIRE(gw2.counters().async_started == 1);
    // Both requests are registered before any response can reach the provider.
    srv.start();
    owner1.restart();
    owner2.restart();
    auto guard1 = net::make_work_guard(owner1);
    auto guard2 = net::make_work_guard(owner2);
    std::jthread thread1([&] { owner1.run(); });
    std::jthread thread2([&] { owner2.run(); });
    caller.run_for(6s);
    guard1.reset();
    guard2.reset();
    thread1.join();
    thread2.join();

    REQUIRE_FALSE(e1);
    REQUIRE_FALSE(e2);
    REQUIRE(one);
    REQUIRE(two);
    CHECK_FALSE(one->ec);
    CHECK_FALSE(two->ec);
    REQUIRE(one->result);
    REQUIRE(two->result);
    CHECK(one->request_ref == two->request_ref);  // Public ids remain shard-local.
    CHECK(one->result->text == "shard-one");
    CHECK(two->result->text == "shard-two");
    CHECK(one->result->tokens_in == 7);
    CHECK(two->result->tokens_out == 3);
    CHECK(gw1.counters().completed == 1);
    CHECK(gw2.counters().completed == 1);
}
