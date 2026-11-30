// 身份快照恒非空（结构契约回归）。
//
// 缺陷形态：identity::Shard 的 snapshot_ 初值是空指针，只有第一条变更落地才
// 发布。于是「Server::create 之后、身份分片 drain 之前」到达的任何依赖身份快照
// 的请求都会解引用空指针。API 侧有 4 处直接 `identity().snapshot()->xxx`
// （POST /v1/auth/tokens、GET /v1/me、GET /v1/personas/{id}、
//   POST /v1/sessions/{id}/messages 的权限 decide），全部在这个窗口内。
//
// 修复：Shard::create 发布 v1 空快照，使「快照从创建起恒非空」成为结构契约。
//
// 可证伪：不发布 v1 时，下面的 GET /v1/me 会在 snapshot()->principal() 处崩溃
// （访问空指针）；发布后返回 200 且 identity_known=false。
#include <oly/api/server.hpp>
#include <oly/core/ulid.hpp>
#include <oly/identity/shard.hpp>

#include <boost/asio/connect.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <string>

using namespace oly;
namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;
using tcp = net::ip::tcp;

namespace {

domain::PrincipalId pid_of(std::string_view s) {
    return domain::PrincipalId::from_string(s).value();
}

http::response<http::string_body> http_call(const uint16_t port, const http::verb method,
                                            const std::string& target,
                                            const std::string& body,
                                            const std::string& bearer) {
    net::io_context ioc;
    tcp::resolver resolver(ioc);
    beast::tcp_stream stream(ioc);
    const auto results = resolver.resolve("127.0.0.1", std::to_string(port));
    stream.connect(results);
    http::request<http::string_body> req{method, target, 11};
    req.set(http::field::host, "127.0.0.1");
    if (!bearer.empty()) req.set(http::field::authorization, "Bearer " + bearer);
    if (!body.empty()) {
        req.set(http::field::content_type, "application/json");
        req.body() = body;
    }
    req.prepare_payload();
    http::write(stream, req);
    beast::flat_buffer buffer;
    http::response<http::string_body> res;
    http::read(stream, buffer, res);
    boost::system::error_code ec;
    stream.socket().shutdown(tcp::socket::shutdown_both, ec);
    return res;
}

}   // namespace

TEST_CASE("身份快照恒非空：装配完成即可读，不依赖任何变更先落地", "[golden][api][identity]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-api-idsnap-" + UlidFactory{}.next().str());

    oly::api::ServerConfig cfg;
    cfg.port = 0;
    cfg.store_root = dir / "seg";
    cfg.snapshot_root = dir / "snap";
    cfg.session_loops = 1;

    auto srv = oly::api::Server::create(cfg);
    REQUIRE(srv.has_value());
    auto& s = **srv;

    // ① 分片层：create 之后立即非空（未 drain 任何 mutation）
    const auto snap = s.identity_shard().snapshot();
    REQUIRE(snap != nullptr);
    REQUIRE(s.identity_shard().snapshot_version() >= 1);

    // ② API 层：注册一个令牌（不经身份分片），直接打 GET /v1/me。
    //    未修复时这里会访问空快照崩溃；修复后返回 200 + identity_known=false
    //    （令牌有效但主体尚未进快照——正是"空视图"的正确语义）。
    const auto who = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    s.auth().register_token("tok-probe", who);
    const auto port = s.start();
    REQUIRE(port.has_value());

    const auto res = http_call(*port, http::verb::get, "/v1/me", {}, "tok-probe");
    REQUIRE(res.result_int() == 200);
    REQUIRE(res.body().find("\"identity_known\":false") != std::string::npos);
    REQUIRE(res.body().find(who.str()) != std::string::npos);

    s.stop();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}
