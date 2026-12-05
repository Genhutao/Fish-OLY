// 真 TCP 传输（M2 多节点换型实现）单测。
// 验收：① 业务调用面与 Local/Loop 逐字一致（同一 Channel/Handler）；
//   ② 大载荷与并发往返不串帧；③ 节点不可达 → 传输错误（不是业务错误）；
//   ④ 坏帧被拒绝且不影响后续请求。
#include <catch2/catch_test_macros.hpp>

#include "oly/rpc/tcp.hpp"

#include <boost/asio/buffer.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/read.hpp>
#include <boost/asio/write.hpp>

#include <atomic>
#include <memory>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

using namespace oly;
using namespace oly::rpc;

namespace {

struct ServerFixture {
    boost::asio::io_context ioc;
    boost::asio::executor_work_guard<boost::asio::io_context::executor_type> work{
        boost::asio::make_work_guard(ioc)};
    std::thread runner;
    std::atomic<int> served{0};

    std::unique_ptr<TcpServer> make_server() {
        return std::make_unique<TcpServer>(ioc, [this](const Request& req) -> Result<Response> {
            served.fetch_add(1, std::memory_order_relaxed);
            if (req.method == "boom") return Response{409, "business:conflict"};
            if (req.payload == "fail") return unexpected(err("rpc:handler", "handler broke"));
            return Response{200, "ack:" + req.payload};
        });
    }

    void start() {
        runner = std::thread([this] { ioc.run(); });
    }
    void stop() {
        work.reset();
        ioc.stop();
        if (runner.joinable()) runner.join();
    }
};

TcpOptions fast_timeouts() {
    TcpOptions o;
    o.connect_timeout_ms = 300;
    o.io_timeout_ms = 3000;
    return o;
}

}   // namespace

TEST_CASE("TCP 传输：与 Local 同一调用面（业务/失败/大载荷）", "[rpc][tcp]") {
    ServerFixture f;
    auto srv = f.make_server();
    const auto port = srv->listen("127.0.0.1", 0);
    REQUIRE(port.has_value());
    f.start();

    TcpTransport t(fast_timeouts());
    t.attach_node("node-a", "127.0.0.1", *port);
    Channel ch(t);

    const auto ok = ch.call("node-a", "session.append", "hello");
    REQUIRE(ok.has_value());
    CHECK(ok->status == 200);
    CHECK(ok->payload == "ack:hello");

    // 业务错误走 status（跨节点错误契约不变）
    const auto biz = ch.call("node-a", "boom", "x");
    REQUIRE(biz.has_value());
    CHECK(biz->status == 409);
    CHECK(biz->payload == "business:conflict");

    // handler 返回 error → 5xx（传输层仍成功）
    const auto handler_fail = ch.call("node-a", "m", "fail");
    REQUIRE(handler_fail.has_value());
    CHECK(handler_fail->status == 500);
    CHECK(handler_fail->payload.find("rpc:handler") != std::string::npos);

    // 大载荷：跨多次 socket 读也必须整帧还原（1 MiB）
    const std::string big(1u << 20, 'x');
    const auto large = ch.call("node-a", "blob", big);
    REQUIRE(large.has_value());
    CHECK(large->status == 200);
    CHECK(large->payload.size() == big.size() + 4);
    CHECK(large->payload == "ack:" + big);

    // 节点未登记：与 Local/Loop 同一条错误码
    const auto nf = ch.call("node-x", "m", "p");
    CHECK_FALSE(nf.has_value());
    CHECK(nf.error().code == "rpc:no-route");
    CHECK(t.calls() == static_cast<std::uint64_t>(4));   // no-route 不计入已发调用
    CHECK(t.failures() == 0);

    srv->stop();
    f.stop();
}

TEST_CASE("TCP 传输：节点不可达是传输错误（不是业务 5xx）", "[rpc][tcp]") {
    // 取一个刚解绑的端口：本机无人监听 → connect 立刻失败
    boost::asio::io_context probe;
    boost::asio::ip::tcp::acceptor a(probe);
    boost::system::error_code ec;
    a.open(boost::asio::ip::tcp::v4(), ec);
    a.bind({boost::asio::ip::make_address("127.0.0.1"), 0}, ec);
    const auto dead_port = a.local_endpoint().port();
    a.close(ec);

    TcpTransport t(fast_timeouts());
    t.attach_node("dead", "127.0.0.1", dead_port);
    const auto r = t.call("dead", Request{"m", "p"});
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().code == "rpc:node-down");
    CHECK(t.failures() == 1);
}

TEST_CASE("TCP 传输：并发往返不串帧", "[rpc][tcp]") {
    ServerFixture f;
    auto srv = f.make_server();
    const auto port = srv->listen("127.0.0.1", 0);
    REQUIRE(port.has_value());
    f.start();

    TcpTransport t(fast_timeouts());
    t.attach_node("n", "127.0.0.1", *port);

    constexpr int kThreads = 4;
    constexpr int kCalls = 20;
    std::atomic<int> bad{0};
    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (int i = 0; i < kThreads; ++i) {
        workers.emplace_back([&, i] {
            Channel ch(t);
            for (int k = 0; k < kCalls; ++k) {
                const std::string payload =
                    "t" + std::to_string(i) + "-" + std::to_string(k);
                const auto r = ch.call("n", "echo", payload);
                if (!r.has_value() || r->status != 200 || r->payload != "ack:" + payload) {
                    bad.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    for (auto& w : workers) w.join();

    CHECK(bad.load() == 0);
    CHECK(f.served.load() == kThreads * kCalls);
    CHECK(t.calls() == static_cast<std::uint64_t>(kThreads * kCalls));
    CHECK(t.failures() == 0);

    srv->stop();
    f.stop();
}

TEST_CASE("TCP 传输：坏帧（超界长度）被拒绝且服务继续可用", "[rpc][tcp]") {
    ServerFixture f;
    auto srv = f.make_server();
    const auto port = srv->listen("127.0.0.1", 0);
    REQUIRE(port.has_value());
    f.start();

    // 手工发一个"长度前缀声称 16MB"的帧（超过上限）= 恶意/错版本的典型形态
    {
        boost::asio::io_context ioc;
        boost::asio::ip::tcp::socket s(ioc);
        boost::system::error_code ec;
        s.connect({boost::asio::ip::make_address("127.0.0.1"), *port}, ec);
        REQUIRE_FALSE(ec);
        const char hdr[4] = {0x01, 0x00, 0x00, 0x00};   // 16 MiB
        boost::asio::write(s, boost::asio::buffer(hdr, 4), ec);
        REQUIRE_FALSE(ec);
        // 服务端应在读帧头后立刻断开：读到 EOF/复位即符合预期
        char sink[16];
        boost::asio::read(s, boost::asio::buffer(sink, 16), ec);
        CHECK(ec);   // 没有正常应答
        s.close(ec);
    }

    // 坏帧不该把监听打坏：正常请求仍然成功
    TcpTransport t(fast_timeouts());
    t.attach_node("n", "127.0.0.1", *port);
    const auto ok = t.call("n", Request{"m", "ok"});
    REQUIRE(ok.has_value());
    CHECK(ok->status == 200);
    CHECK(ok->payload == "ack:ok");

    srv->stop();
    f.stop();
}
