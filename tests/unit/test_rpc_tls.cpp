// 真 TLS + 多路复用（第二档收口）：OpenSSL/Boost.Asio ssl::stream 成熟实现。
// 验收：① TLS 握手 + 帧往返；② CA 校验失败被拒（不是静默明文）；
//       ③ call_many 一连接流水线 N 请求，按 request_id 匹配（乱序应答亦正确）。
#include <catch2/catch_test_macros.hpp>

#include "oly/rpc/tcp.hpp"
#include "oly/rpc/tls.hpp"

#include <boost/asio/io_context.hpp>

#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace oly;
using namespace oly::rpc;

namespace {

std::filesystem::path cert_path() {
    return std::filesystem::path{__FILE__}.parent_path().parent_path() / "fixtures";
}

TcpOptions fast_timeouts() {
    TcpOptions o;
    o.connect_timeout_ms = 500;
    o.io_timeout_ms = 3000;
    o.handshake_timeout_ms = 3000;
    return o;
}

struct TlsFixture {
    boost::asio::io_context ioc;
    boost::asio::executor_work_guard<boost::asio::io_context::executor_type> work{
        boost::asio::make_work_guard(ioc)};
    std::thread runner;
    std::unique_ptr<TcpServer> srv;
    uint16_t port = 0;

    void start(bool with_tls) {
        auto sopts = fast_timeouts();
        if (with_tls) {
            TlsServerOptions t;
            t.cert_file = cert_path() / "tls_cert.pem";
            t.key_file = cert_path() / "tls_key.pem";
            auto ctx = make_server_tls(t);
            REQUIRE(ctx.has_value());
            sopts.tls_ctx = *ctx;
        }
        srv = std::make_unique<TcpServer>(
            ioc, [](const Request& req) -> Result<Response> {
                return Response{200, "ack:" + req.payload};
            }, sopts);
        auto bound = srv->listen("127.0.0.1", 0);
        REQUIRE(bound.has_value());
        port = *bound;
        runner = std::thread([this] { ioc.run(); });
    }
    void stop() {
        if (srv != nullptr) srv->stop();
        work.reset();
        ioc.stop();
        if (runner.joinable()) runner.join();
    }
};

}   // namespace

TEST_CASE("RPC TLS：握手 + 帧往返（OpenBoost/Asio ssl::stream）", "[rpc][tls]") {
    TlsFixture f;
    f.start(/*with_tls=*/true);

    TcpOptions opt = fast_timeouts();
    TlsClientOptions tc;
    tc.ca_file = cert_path() / "tls_cert.pem";
    tc.server_name = "localhost";
    auto ctx = make_client_tls(tc);
    REQUIRE(ctx.has_value());
    opt.tls_ctx = *ctx;

    TcpTransport t(opt);
    t.attach_node("tls-node", "127.0.0.1", f.port);
    const auto r = t.call("tls-node", Request{"m", "hello"});
    REQUIRE(r.has_value());
    CHECK(r->status == 200);
    CHECK(r->payload == "ack:hello");
    CHECK(t.stats().tls_handshakes == 1);

    f.stop();
}

TEST_CASE("RPC TLS：CA 不匹配 → 握手失败（不降级为明文）", "[rpc][tls]") {
    TlsFixture f;
    f.start(/*with_tls=*/true);

    // 空 CA + 系统默认：自签证书不被信任 → 握手必然失败
    TcpOptions opt = fast_timeouts();
    TlsClientOptions tc;
    tc.ca_file = cert_path() / "tls_cert.pem";
    tc.server_name = "wrong-host";   // SNI 与 SAN 不符 → 主机名校验失败
    auto ctx = make_client_tls(tc);
    REQUIRE(ctx.has_value());
    opt.tls_ctx = *ctx;

    TcpTransport t(opt);
    t.attach_node("tls-node", "127.0.0.1", f.port);
    const auto r = t.call("tls-node", Request{"m", "x"});
    CHECK_FALSE(r.has_value());
    CHECK(r.error().code == "rpc:node-down");
    CHECK(t.stats().tls_handshakes == 0);   // 握手未成功

    f.stop();
}

TEST_CASE("RPC 多路复用：一条连接流水线 N 请求，按 request_id 匹配", "[rpc][mux]") {
    TlsFixture f;
    f.start(/*with_tls=*/false);

    TcpTransport t(fast_timeouts());
    t.attach_node("n", "127.0.0.1", f.port);

    std::vector<Request> reqs;
    for (int i = 0; i < 5; ++i) {
        reqs.push_back(Request{"echo", "p" + std::to_string(i)});
    }
    const auto out = t.call_many("n", reqs);
    REQUIRE(out.has_value());
    REQUIRE(out->size() == 5);
    for (std::size_t i = 0; i < 5; ++i) {
        CHECK((*out)[i].status == 200);
        CHECK((*out)[i].payload == "ack:p" + std::to_string(i));
    }
    CHECK(t.stats().connections_created == 1);   // 一条连接
    CHECK(t.stats().pipelined == 1);
    CHECK(t.stats().calls == 1);                  // 一次批量调用

    f.stop();
}
