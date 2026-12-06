// 商业面 e2e（M3）：真实 HTTP 授予/撤销订阅 → 计费树水位读面 → 进程流重放。
// 验收要点：
//   ① 非 Owner 不能授予（凭据面不允许靠绕过 REST 提额）；
//   ② 授予先落 billing.subscription.changed、后换手账册（重启逐条重放 fingerprint 一致）；
//   ③ 计量经 GrantMeter 在同一棵树上生效，不另立一套"看起来对"的表。
#include <oly/api/server.hpp>
#include <oly/billing/billing.hpp>
#include <oly/core/id.hpp>
#include <oly/core/ulid.hpp>
#include <oly/domain/domain.hpp>

#include <catch2/catch_test_macros.hpp>

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>

#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;
using tcp = net::ip::tcp;
using namespace oly;

namespace {

domain::PrincipalId pid(const std::string_view s) {
    return domain::PrincipalId::from_string(s).value();
}

http::response<http::string_body> http_call(
    const uint16_t port, const http::verb method, const std::string& target,
    const std::string& body = {},
    const std::vector<std::pair<std::string, std::string>>& hdrs = {}) {
    net::io_context ioc;
    tcp::socket sock{ioc};
    sock.connect({net::ip::make_address("127.0.0.1"), port});
    http::request<http::string_body> req{method, target, 11};
    req.set(http::field::host, "127.0.0.1");
    for (const auto& [k, v] : hdrs) req.set(k, v);
    if (!body.empty()) {
        req.set(http::field::content_type, "application/json");
        req.body() = body;
        req.prepare_payload();
    }
    http::write(sock, req);
    beast::flat_buffer buf;
    http::response<http::string_body> res;
    http::read(sock, buf, res);
    boost::system::error_code ec;
    sock.close(ec);
    return res;
}

uint64_t number_field(const std::string& body, const std::string& key) {
    const auto at = body.find("\"" + key + "\":");
    if (at == std::string::npos) return 0;
    return std::stoull(body.substr(at + key.size() + 3));
}

struct TempDir {
    std::filesystem::path path;
    explicit TempDir(const std::string& tag)
        : path(std::filesystem::temp_directory_path() /
               ("oly-billing-e2e-" + tag + "-" + UlidFactory{}.next().str())) {}
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

}   // namespace

TEST_CASE("商业 e2e：订阅授予 → 水位读面 → 重启重放", "[golden][billing]") {
    TempDir dir{"flow"};
    const auto root = pid("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    const auto payer = pid("01ARZ3NDEKTSV4RRFFQ69G5FBW");
    const auto member = pid("01ARZ3NDEKTSV4RRFFQ69G5FBX");

    api::ServerConfig cfg;
    cfg.bind = "127.0.0.1";
    cfg.store_root = dir.path / "seg";
    cfg.snapshot_root = dir.path / "snap";
    cfg.session_loops = 1;
    cfg.platform_owner = root;
    cfg.billing_tiers = {{"free", 100, 86400000}, {"pro", 1000, 86400000}};
    cfg.billing_capacity = 4;

    uint16_t port = 0;
    uint64_t digest = 0;
    uint64_t final_digest = 0;
    {
        auto srv = api::Server::create(cfg);
        REQUIRE(srv.has_value());
        auto& s = **srv;
        s.auth().register_token("tok-root", root);
        s.auth().register_token("tok-member", member);
        const auto started = s.start();
        REQUIRE(started.has_value());
        port = *started;

        const std::string body = R"({"payer_principal_id":")" + payer.str() +
                                 R"(","member_principal_id":")" + member.str() +
                                 R"(","tier_id":"pro"})";
        // ① 非 Owner 授予 → 403（scope 再宽也不能越过 owner 门槛）
        const auto denied = http_call(port, http::verb::post, "/v1/billing/subscriptions",
                                      body, {{"Authorization", "Bearer tok-member"}});
        CHECK(denied.result_int() == 403);

        const auto granted = http_call(port, http::verb::post, "/v1/billing/subscriptions",
                                       body, {{"Authorization", "Bearer tok-root"}});
        INFO("grant body: " + granted.body());
        REQUIRE(granted.result_int() == 200);
        CHECK(number_field(granted.body(), "revision") == 1);
        digest = number_field(granted.body(), "digest");
        CHECK(digest != 0);

        const auto status = http_call(port, http::verb::get, "/v1/billing/status", {},
                                      {{"Authorization", "Bearer tok-root"}});
        REQUIRE(status.result_int() == 200);
        CHECK(number_field(status.body(), "seats") == 1);
        CHECK(number_field(status.body(), "granted") == 1000);
        CHECK(number_field(status.body(), "digest") == digest);

        const auto mine = http_call(port, http::verb::get, "/v1/billing/quotas/me", {},
                                    {{"Authorization", "Bearer tok-member"}});
        REQUIRE(mine.result_int() == 200);
        CHECK(mine.body().find("\"bypass\":false") != std::string::npos);
        CHECK(number_field(mine.body(), "limit") == 1000);

        // ③ 计量就打在同一棵树上（无订阅的 stranger 仍 Bypass）
        REQUIRE(s.billing_service()->reserve(member.key(), 300).code ==
                quota::GrantVerdict::Code::Ok);
        const auto held = http_call(port, http::verb::get, "/v1/billing/quotas/me", {},
                                    {{"Authorization", "Bearer tok-member"}});
        REQUIRE(held.result_int() == 200);
        CHECK(number_field(held.body(), "reserved") == 300);

        // 撤销 → Bypass；换档后 revision 单调，重启必须重放出同一摘要。
        const std::string revoke_body = R"({"member_principal_id":")" + member.str() + R"("})";
        const auto revoked = http_call(port, http::verb::post,
                                       "/v1/billing/subscriptions/revoke", revoke_body,
                                       {{"Authorization", "Bearer tok-root"}});
        REQUIRE(revoked.result_int() == 200);
        const std::string free_body = R"({"payer_principal_id":")" + payer.str() +
                                      R"(","member_principal_id":")" + member.str() +
                                      R"(","tier_id":"free"})";
        const auto again = http_call(port, http::verb::post, "/v1/billing/subscriptions",
                                     free_body, {{"Authorization", "Bearer tok-root"}});
        REQUIRE(again.result_int() == 200);
        CHECK(number_field(again.body(), "revision") == 3);
        final_digest = number_field(again.body(), "digest");
        s.stop();
    }

    // ② 重启：进程流事实逐条重放，档位/席位/指纹逐字一致；计量是进程内窗口（同 Ledger）。
    auto restarted = api::Server::create(cfg);
    const std::string restart_err = restarted.has_value()
                                        ? std::string{}
                                        : restarted.error().code + ": " + restarted.error().message;
    INFO("restart error: " << restart_err);
    REQUIRE(restarted.has_value());
    const auto st = (*restarted)->billing_service()->status();
    CHECK(st.revision == 3);
    CHECK(st.seats == 1);
    CHECK(st.granted == 100);
    CHECK(st.digest == final_digest);
    const auto seat = (*restarted)->billing_service()->seat(member);
    REQUIRE(seat.has_value());
    CHECK(seat->quota.limit == 100);
    CHECK(seat->quota.reserved == 0);
    (*restarted)->stop();
}
