// 黄金 e2e（10 / 13 §1 M0"API 最小集"）：真实 Beast 客户端全链。
//   REST：auth/tokens → me → persona 查询 → 消息投递（幂等重放）→ 命令状态
//         → 历史读取 → 读游标推进
//   WS  ：/v1/stream —— subscribe(since 重放→sync) → 实时 event → 瞬态 signal
#include <oly/api/server.hpp>
#include <oly/core/id.hpp>
#include <oly/core/ulid.hpp>
#include <oly/domain/domain.hpp>
#include <oly/memory/memory.hpp>
#include <oly/quota/quota.hpp>
#include <oly/session/autonomy.hpp>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;
namespace bj = boost::json;

using tcp = net::ip::tcp;

using namespace oly;

namespace {

domain::PrincipalId pid_of(std::string_view s) {
    return domain::PrincipalId::from_string(s).value();
}

// 同步 HTTP 客户端：一次连接一发
http::response<http::string_body> http_call(const uint16_t port, const http::verb method,
                                            const std::string& target, const std::string& body = {},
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

std::string http_body(const http::response<http::string_body>& res) { return res.body(); }

// 同步 WS 客户端
struct WsClient {
    net::io_context ioc;
    beast::websocket::stream<tcp::socket> ws{ioc};
    beast::flat_buffer buf;

    void connect(const uint16_t port, const std::string& token) {
        ws.next_layer().connect({net::ip::make_address("127.0.0.1"), port});
        ws.set_option(beast::websocket::stream_base::decorator([&](http::request<http::empty_body>& req) {
            req.set(http::field::authorization, "Bearer " + token);
        }));
        ws.handshake("127.0.0.1", "/v1/stream");
    }

    void send(const std::string& frame) {
        ws.write(net::buffer(frame));
    }

    std::string read_frame(const int timeout_ms = 3000) {
        // async_read 与定时器竞速：超时取消读取，测试永不悬挂
        std::optional<std::string> out;
        auto bufp = std::make_shared<beast::flat_buffer>();
        net::steady_timer timer{ioc};
        timer.expires_after(std::chrono::milliseconds(timeout_ms));
        bool read_done = false, timed = false;
        ws.async_read(*bufp, [&](boost::system::error_code ec, std::size_t) {
            read_done = true;
            out = ec ? std::string{} : beast::buffers_to_string(bufp->data());
            timer.cancel();
        });
        timer.async_wait([&](boost::system::error_code ec) {
            if (!ec) {   // 自然到期：取消读取
                timed = true;
                out = std::string{};
                boost::system::error_code cec;
                ws.next_layer().cancel(cec);
            }
        });
        ioc.run();
        ioc.restart();
        (void)read_done;
        (void)timed;
        return out.value_or(std::string{});
    }
};

// 轮询直至谓词成立（命令异步生效）
template <typename F>
bool poll_until(F&& pred, const int timeout_ms = 3000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return pred();
}

}   // namespace

TEST_CASE("API e2e：REST 全链 + WS 事件流", "[golden][api]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-api-e2e-" + UlidFactory{}.next().str());

    oly::api::ServerConfig cfg;
    cfg.port = 0;
    cfg.store_root = dir / "seg";
    cfg.snapshot_root = dir / "snap";
    cfg.session_loops = 2;
    cfg.tick_period_ms = 50;
    cfg.platform_owner = PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FAV").value();
    auto srv = oly::api::Server::create(cfg);
    REQUIRE(srv.has_value());
    auto& s = **srv;

    // ── 引导世界 ───────────────────────────────────────────────────
    const auto root = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    const auto persona = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FBW");
    {
        domain::Principal r;
        r.id = r.owner = root;
        REQUIRE(s.registry().add_principal(r).has_value());
        domain::Principal a;
        a.id = persona;
        a.kind = domain::PrincipalKind::Persona;
        a.owner = root;
        REQUIRE(s.registry().add_principal(a).has_value());
        REQUIRE(s.registry()
                    .add_persona(persona, root, domain::CardBody{"苍月千鹤", "锚", ""})
                    .has_value());
        // 加成员写路由的目标：Public 可见，供 AddMember 的 Visibility 裁决通过。
        domain::Principal nb;
        nb.id = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FDZ");
        nb.owner = root;
        nb.visibility = domain::Visibility::Public;
        REQUIRE(s.registry().add_principal(nb).has_value());
    }
    auto& host = s.bootstrap_host();
    const auto sid = SessionId::from_bytes(UlidFactory{}.next().bytes());
    {
        domain::Session sess;
        sess.id = sid;
        sess.owner = root;
        sess.canon = "月下庭院。";
        sess.members.push_back(domain::Member{root, domain::SessionRole::Owner, 0});
        sess.members.push_back(domain::Member{persona, domain::SessionRole::Member, 0});
        REQUIRE(s.registry().create_session(sess).has_value());
        const auto rt = host.create_session(sid, 0);
        REQUIRE(rt.has_value());
        // 角色自治（M0 脚本驱动）：拍驱动发言 → REST 阶段落若干句 → WS 重放可断言
        std::vector<std::string> lines;
        for (int i = 0; i < 12; ++i) lines.push_back("【千鹤】夜话" + std::to_string(i + 1) + "。");
        rt.value()->attach_autonomy(persona,
                                    std::make_unique<session::ScriptedDriver>(lines, 1, 0));
    }
    // D0：全部引导写入（主体/角色/卡片/会话）完成后一次性发布快照——
    // 早期版本在 create_session 之前 publish，快照缺会话，读面会漏掉它。
    s.identity_shard().publish_now();
    s.allow(sid, root);
    s.allow(sid, persona);
    s.auth().register_token("tok-root", root);
    s.auth().register_token("tok-persona", persona);
    // 链外、对私有 persona 不可交互的第三方：验证 versions 正文读面的越权拒绝。
    s.auth().register_token("tok-newbie", pid_of("01ARZ3NDEKTSV4RRFFQ69G5FDZ"));

    const auto port = s.start();
    REQUIRE(port.has_value());

    // ── REST：鉴权 + me ────────────────────────────────────────────
    {
        const auto res = http_call(*port, http::verb::post, "/v1/auth/tokens",
                                   R"({"principal_id":"01ARZ3NDEKTSV4RRFFQ69G5FAV"})");
        REQUIRE(res.result_int() == 200);
    }
    {
        const auto res = http_call(*port, http::verb::get, "/v1/me", {},
                                   {{"Authorization", "Bearer tok-root"}});
        REQUIRE(res.result_int() == 200);
        REQUIRE(http_body(res).find(root.str()) != std::string::npos);
    }
    {
        const auto res = http_call(*port, http::verb::get, "/v1/me", {});
        REQUIRE(res.result_int() == 401);   // 缺 token
    }
    {
        const auto res = http_call(*port, http::verb::get, "/v1/personas/" + persona.str(), {},
                                   {{"Authorization", "Bearer tok-root"}});
        REQUIRE(res.result_int() == 200);
        REQUIRE(http_body(res).find("苍月千鹤") != std::string::npos);
    }
    {
        // 工具面读面：装配是否真的把工具挂上，外部可核验（否则只能读代码/翻日志）
        const auto res = http_call(*port, http::verb::get, "/v1/tools", {},
                                   {{"Authorization", "Bearer tok-root"}});
        REQUIRE(res.result_int() == 200);
        const auto body = http_body(res);
        REQUIRE(body.find("\"ready\":true") != std::string::npos);
        REQUIRE(body.find("text.echo") != std::string::npos);
        REQUIRE(body.find("in_process") != std::string::npos);
    }
    {
        // 技能读面：只列模型面（user_invocable / layer 不混进来）
        const auto res = http_call(*port, http::verb::get, "/v1/skills", {},
                                   {{"Authorization", "Bearer tok-root"}});
        REQUIRE(res.result_int() == 200);
        REQUIRE(http_body(res).find("\"complete\":true") != std::string::npos);
    }
    {
        const auto res = http_call(*port, http::verb::get, "/v1/tools", {});
        REQUIRE(res.result_int() == 401);   // 同上：读面也要 token
    }
    {
        // R19 热调：PATCH → 原子快照 → GET 读到新值，revision 前进。
        const auto before = http_call(*port, http::verb::get, "/v1/config", {},
                                      {{"Authorization", "Bearer tok-root"}});
        REQUIRE(before.result_int() == 200);
        REQUIRE(http_body(before).find("\"deadline_ms\":8000") != std::string::npos);

        const auto patched = http_call(
            *port, http::verb::patch, "/v1/config",
            R"({"deadline_ms":3000,"max_tokens":64,"gw_max_inflight":512})",
            {{"Authorization", "Bearer tok-root"}});
        REQUIRE(patched.result_int() == 200);
        const auto body = http_body(patched);
        REQUIRE(body.find("\"deadline_ms\":3000") != std::string::npos);
        REQUIRE(body.find("\"max_tokens\":64") != std::string::npos);
        REQUIRE(body.find("\"max_inflight\":512") != std::string::npos);
        const bool revision_ok = body.find("\"revision\":1") != std::string::npos ||
                                 body.find("\"revision\":2") != std::string::npos;
        REQUIRE(revision_ok);

        const auto after = http_call(*port, http::verb::get, "/v1/config", {},
                                     {{"Authorization", "Bearer tok-root"}});
        REQUIRE(http_body(after).find("\"deadline_ms\":3000") != std::string::npos);

        // 坏补丁整体拒绝：unknown key 与越界值都不改 revision / 不改快照
        const auto bad = http_call(*port, http::verb::patch, "/v1/config",
                                   R"({"deadline_ms":0})",
                                   {{"Authorization", "Bearer tok-root"}});
        REQUIRE(bad.result_int() == 400);
        const auto typo = http_call(*port, http::verb::patch, "/v1/config",
                                    R"({"deadline_mx":3000})",
                                    {{"Authorization", "Bearer tok-root"}});
        REQUIRE(typo.result_int() == 400);
        const auto after2 = http_call(*port, http::verb::get, "/v1/config", {},
                                      {{"Authorization", "Bearer tok-root"}});
        REQUIRE(http_body(after2).find("\"deadline_ms\":3000") != std::string::npos);

        // 配置热调历史读面：上面那次成功 PATCH 记两条（runtime / gateway 各一），
        // 两条坏补丁不得入历史。keys 只记键名不记值，actor 是平台 Owner。
        const auto hist = http_call(*port, http::verb::get, "/v1/config/history", {},
                                    {{"Authorization", "Bearer tok-root"}});
        REQUIRE(hist.result_int() == 200);
        const auto hbody = http_body(hist);
        REQUIRE(hbody.find("\"count\":2") != std::string::npos);
        REQUIRE(hbody.find("\"scope\":\"runtime\"") != std::string::npos);
        REQUIRE(hbody.find("\"scope\":\"gateway\"") != std::string::npos);
        REQUIRE(hbody.find("\"deadline_ms\"") != std::string::npos);
        REQUIRE(hbody.find("\"gw_max_inflight\"") != std::string::npos);
        REQUIRE(hbody.find(root.str()) != std::string::npos);   // actor 可归因
        // keys 只记键名：runtime 条形如 ["deadline_ms","max_tokens"]，
        // 若把值也记进去会出现 "deadline_ms":3000 之类，这里确保没有值字段。
        REQUIRE(hbody.find("\"deadline_ms\":3000") == std::string::npos);
    }
    {
        // 平台包络读面（docs/02 §路由表承诺）：暴露实际生效的包络，
        // 运营可核对"承诺边界"与"实际钳制"同源。缺省包络 k_max=8。
        const auto res = http_call(*port, http::verb::get, "/v1/configs/envelope", {},
                                   {{"Authorization", "Bearer tok-root"}});
        REQUIRE(res.result_int() == 200);
        const auto body = http_body(res);
        REQUIRE(body.find("\"k_max\":8") != std::string::npos);
        REQUIRE(body.find("\"budget_floor_identity\"") != std::string::npos);
        REQUIRE(body.find("\"cooldown_max\":20") != std::string::npos);
    }
    {
        // R4 运行期包络下发：202 只表示"已发表并排入广播"，全量生效由读面判定。
        // 可证伪点：值真的变了、applied 真的到 true、坏包络真的被拒且不改动当前值。
        const std::vector<std::pair<std::string, std::string>> rh{
            {"Authorization", "Bearer tok-root"}};
        const std::vector<std::pair<std::string, std::string>> ph{
            {"Authorization", "Bearer tok-persona"}};
        const std::string env_url = "/v1/configs/envelope";

        // 非平台 Owner：承诺边界是全局参数，不开放给普通主体
        CHECK(http_call(*port, http::verb::put, env_url, R"({"k_max":4})", ph).result_int() ==
              403);
        // 未知字段：拼错的键必须当场暴露，不静默忽略
        CHECK(http_call(*port, http::verb::put, env_url, R"({"k_mx":4})", rh).result_int() == 400);
        // 自相矛盾的包络：tau_floor 必须在 (0,1]
        CHECK(http_call(*port, http::verb::put, env_url, R"({"tau_floor":0})", rh).result_int() ==
              400);
        // 空补丁：没有要改的东西，不产生空洞的 revision
        CHECK(http_call(*port, http::verb::put, env_url, "{}", rh).result_int() == 400);

        const auto put = http_call(*port, http::verb::put, env_url, R"({"k_max":4})", rh);
        REQUIRE(put.result_int() == 202);
        const auto pv = bj::parse(http_body(put));
        CHECK(bj::value_to<uint64_t>(pv.at("revision")) == 1);
        CHECK_FALSE(bj::value_to<bool>(pv.at("applied")));   // 广播未完成，不假装生效

        // 完成判据：读面 applied 转为 true，且值确实换了（不是只改了代数）
        REQUIRE(poll_until([&] {
            const auto r = http_call(*port, http::verb::get, env_url, {}, rh);
            if (r.result_int() != 200) return false;
            const auto v = bj::parse(http_body(r));
            return bj::value_to<uint64_t>(v.at("revision")) == 1 &&
                   bj::value_to<bool>(v.at("applied"));
        }));
        {
            const auto v = bj::parse(http_body(http_call(*port, http::verb::get, env_url, {}, rh)));
            CHECK(bj::value_to<uint64_t>(v.at("k_max")) == 4);
            CHECK(bj::value_to<uint64_t>(v.at("applied_revision")) == 1);
            CHECK(bj::value_to<uint64_t>(v.at("shard_count")) >= 1);
            // 未触及的字段保持原值（补丁语义，不是"漏传当 0"）
            CHECK(bj::value_to<uint64_t>(v.at("cooldown_max")) == 20);
            CHECK(bj::value_to<double>(v.at("budget_slot_max")) > 0.0);
        }
        // 坏包络被拒时当前包络不变（revision 不前进、值不回退）
        CHECK(http_call(*port, http::verb::put, env_url, R"({"tau_floor":5})", rh).result_int() ==
              400);
        {
            const auto v = bj::parse(http_body(http_call(*port, http::verb::get, env_url, {}, rh)));
            CHECK(bj::value_to<uint64_t>(v.at("revision")) == 1);
            CHECK(bj::value_to<uint64_t>(v.at("k_max")) == 4);
        }
    }
    {
        // 文档承诺的四个只读路由（docs/02 §路由表）：全部从身份快照/配额册派生，
        // 不新增第二真相源。可证伪点：数据必须与引导态一致、缺 token 401。
        const auto hdr = std::vector<std::pair<std::string, std::string>>{
            {"Authorization", "Bearer tok-root"}};

        // me/sessions：root 拥有引导的会话
        const auto ms = http_call(*port, http::verb::get, "/v1/me/sessions", {}, hdr);
        REQUIRE(ms.result_int() == 200);
        const auto msv = bj::parse(http_body(ms));
        CHECK(bj::value_to<uint64_t>(msv.at("count")) >= 1);
        CHECK(http_body(ms).find(sid.str()) != std::string::npos);
        CHECK(http_call(*port, http::verb::get, "/v1/me/sessions", {}).result_int() == 401);

        // personas/{id}/versions[/seq]：卡片版本历史
        const auto vs = http_call(*port, http::verb::get,
                                  "/v1/personas/" + persona.str() + "/versions", {}, hdr);
        REQUIRE(vs.result_int() == 200);
        const auto vsv = bj::parse(http_body(vs));
        CHECK(bj::value_to<uint64_t>(vsv.at("count")) >= 1);
        const auto v1 = http_call(*port, http::verb::get,
                                  "/v1/personas/" + persona.str() + "/versions/1", {}, hdr);
        REQUIRE(v1.result_int() == 200);
        CHECK(http_body(v1).find("苍月千鹤") != std::string::npos);
        // 不存在的版本：404，不退回 head（否则"要历史"被读成"当前"）
        CHECK(http_call(*port, http::verb::get,
                        "/v1/personas/" + persona.str() + "/versions/9999", {}, hdr)
                  .result_int() == 404);
        // 越权：链外且对私有 persona 不可交互的 newbie 读正文 → 403（不泄露 core_anchor）
        CHECK(http_call(*port, http::verb::get,
                        "/v1/personas/" + persona.str() + "/versions", {},
                        {{"Authorization", "Bearer tok-newbie"}})
                  .result_int() == 403);

        // quotas/me：固定 token 主体，缺配也须显式降级而非静默
        const auto qm = http_call(*port, http::verb::get, "/v1/quotas/me", {}, hdr);
        REQUIRE(qm.result_int() == 200);
        // 装配没接配额册时显式降级（enabled=false），不伪造一个 principal 水位；
        // 接了则必须按 token 主体查（principal 字段存在）。
        const auto qmv = bj::parse(http_body(qm));
        if (bj::value_to<bool>(qmv.at("enabled"))) {
            CHECK(http_body(qm).find(root.str()) != std::string::npos);
        } else {
            CHECK(http_body(qm).find("degraded_reason") != std::string::npos);
        }

        // sessions/{id}/members：成员表与引导态一致（root owner + persona member）
        const auto mb = http_call(*port, http::verb::get,
                                  "/v1/sessions/" + sid.str() + "/members", {}, hdr);
        REQUIRE(mb.result_int() == 200);
        const auto mbv = bj::parse(http_body(mb));
        CHECK(bj::value_to<uint64_t>(mbv.at("count")) == 2);
        CHECK(http_body(mb).find(persona.str()) != std::string::npos);
        CHECK(http_call(*port, http::verb::get,
                        "/v1/sessions/" + sid.str() + "/members", {}).result_int() == 401);
    }
    {
        // 文档承诺的三个写路由：发布卡片 / 加成员 / 改角色，经身份分片异步生效。
        // 可证伪点：成功写后快照可见、越权拒绝、非法参数 400。
        const auto rh = std::vector<std::pair<std::string, std::string>>{
            {"Authorization", "Bearer tok-root"}};
        const auto ph = std::vector<std::pair<std::string, std::string>>{
            {"Authorization", "Bearer tok-persona"}};
        const auto members_url = "/v1/sessions/" + sid.str() + "/members";

        // 改角色：owner(root) 把 persona 提升为 Admin，快照角色随之更新
        const auto role = http_call(*port, http::verb::put,
                                    members_url + "/" + persona.str() + "/role",
                                    R"({"role":"admin"})", rh);
        REQUIRE(role.result_int() == 202);
        REQUIRE(poll_until([&] {
            const auto r = http_call(*port, http::verb::get, members_url, {}, rh);
            const auto v = bj::parse(http_body(r));
            for (const auto& m : v.at("members").as_array()) {
                if (bj::value_to<std::string>(m.at("principal_id")) == persona.str())
                    return bj::value_to<uint64_t>(m.at("role")) == 2;   // Admin
            }
            return false;
        }));
        // 非法角色 400（不静默降级为 Member）
        CHECK(http_call(*port, http::verb::put,
                        members_url + "/" + persona.str() + "/role",
                        R"({"role":"superuser"})", rh).result_int() == 400);

        // 加成员：Admin+(persona 现为 Admin) 加一个新主体成功
        const auto newbie = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FDZ");
        const auto add = http_call(*port, http::verb::post, members_url,
                                   R"({"principal_id":")" + newbie.str() + R"(","role":"member"})",
                                   ph);
        REQUIRE(add.result_int() == 202);
        REQUIRE(poll_until([&] {
            const auto r = http_call(*port, http::verb::get, members_url, {}, rh);
            return http_body(r).find(newbie.str()) != std::string::npos;
        }));
        // 越权：刚加的 Member 无 token；用 persona(Admin) 改角色给 owner → 403
        // （SetRole 限 Owner，Admin 不能动 Owner）
        CHECK(http_call(*port, http::verb::put,
                        members_url + "/" + root.str() + "/role",
                        R"({"role":"member"})", ph).result_int() == 403);

        // DoS 防线：JSON 值类型错（数字冒充字符串）会让 bj::value_to 抛异常。
        // 修复前会穿到协程外 terminate 整个进程；修复后必须只回 500，服务不死。
        // 这一条能跑过本身就是"进程没被一次坏请求打垮"的证据。
        CHECK(http_call(*port, http::verb::post, members_url,
                        R"({"principal_id":123,"role":"member"})", rh).result_int() == 500);
        CHECK(http_call(*port, http::verb::put,
                        members_url + "/" + persona.str() + "/role",
                        R"({"role":{"nested":1}})", rh).result_int() == 500);
        // 崩溃未发生后，服务仍正常响应（后续大段用例继续跑即证）。

        // 发布卡片：owner(root) 发布 persona 新卡片，版本数 +1
        const auto vb = http_call(*port, http::verb::get,
                                  "/v1/personas/" + persona.str() + "/versions", {}, rh);
        const auto before_n = bj::value_to<uint64_t>(bj::parse(http_body(vb)).at("count"));
        const auto card = http_call(*port, http::verb::put,
                                    "/v1/personas/" + persona.str() + "/card",
                                    R"({"name":"苍月千鹤·新","core_anchor":"新锚"})", rh);
        REQUIRE(card.result_int() == 202);
        REQUIRE(poll_until([&] {
            const auto r = http_call(*port, http::verb::get,
                                     "/v1/personas/" + persona.str() + "/versions", {}, rh);
            return bj::value_to<uint64_t>(bj::parse(http_body(r)).at("count")) == before_n + 1;
        }));
        // 非法 body 400
        CHECK(http_call(*port, http::verb::put,
                        "/v1/personas/" + persona.str() + "/card",
                        R"({})", rh).result_int() == 400);
    }
    {
        // 进程流审计读面：PATCH config 已落两条 config.patched 事实（runtime + gateway）。
        // 可证伪：事实存在、scope/keys/revision 正确、owner-only 鉴权、坏补丁不产事实。
        const auto rh = std::vector<std::pair<std::string, std::string>>{
            {"Authorization", "Bearer tok-root"}};
        const auto pe = http_call(*port, http::verb::get, "/v1/process/events", {}, rh);
        REQUIRE(pe.result_int() == 200);
        const auto pv = bj::parse(http_body(pe));
        CHECK(bj::value_to<uint64_t>(pv.at("count")) >= 2);
        bool saw_runtime = false, saw_gateway = false, saw_envelope = false;
        for (const auto& e : pv.at("events").as_array()) {
            CHECK_FALSE(bj::value_to<std::string>(e.at("hash")).empty());
            const auto type = bj::value_to<std::string>(e.at("type"));
            if (type == "config.patched") {
                const auto scope = bj::value_to<std::string>(e.at("scope"));
                if (scope == "runtime") {
                    saw_runtime = true;
                    bool has_deadline = false, has_typo = false;
                    for (const auto& k : e.at("keys").as_array()) {
                        const auto name = bj::value_to<std::string>(k);
                        if (name == "deadline_ms") has_deadline = true;
                        if (name == "deadline_mx") has_typo = true;   // 坏补丁的键
                    }
                    CHECK(has_deadline);
                    CHECK_FALSE(has_typo);   // 坏补丁 400，不得落成事实
                } else if (scope == "gateway") {
                    saw_gateway = true;
                }
            } else if (type == "envelope.applied") {
                // 包络下发事实：字段名 + 内容指纹（不记值），与 config.patched 分开
                saw_envelope = true;
                CHECK(bj::value_to<uint64_t>(e.at("revision")) == 1);
                CHECK_FALSE(bj::value_to<std::string>(e.at("digest")).empty());
                bool has_kmax = false;
                for (const auto& k : e.at("keys").as_array()) {
                    if (bj::value_to<std::string>(k) == "k_max") has_kmax = true;
                }
                CHECK(has_kmax);
            } else {
                FAIL("unexpected process fact type: " << type);
            }
        }
        CHECK(saw_runtime);
        CHECK(saw_gateway);
        CHECK(saw_envelope);
        // 非 platform owner 读审计面 → 403
        CHECK(http_call(*port, http::verb::get, "/v1/process/events", {},
                        {{"Authorization", "Bearer tok-persona"}}).result_int() == 403);
        CHECK(http_call(*port, http::verb::get, "/v1/process/events", {}).result_int() == 401);
        // since 过滤：从末位点之后读，应为空且非 truncated
        const auto tail = http_call(*port, http::verb::get, "/v1/process/events?since=9999", {}, rh);
        REQUIRE(tail.result_int() == 200);
        const auto tv = bj::parse(http_body(tail));
        CHECK(bj::value_to<uint64_t>(tv.at("count")) == 0);
        CHECK_FALSE(bj::value_to<bool>(tv.at("truncated")));
        // limit=1：还有更多事件 → truncated=true（客户端据此续读，不再静默截断）
        const auto one = http_call(*port, http::verb::get, "/v1/process/events?limit=1", {}, rh);
        REQUIRE(one.result_int() == 200);
        const auto ov = bj::parse(http_body(one));
        CHECK(bj::value_to<uint64_t>(ov.at("count")) == 1);
        CHECK(bj::value_to<bool>(ov.at("truncated")));
    }
    {
        // R19 sandbox 读面/热调：能力位可读、REST 不能凭空声明后端
        const auto get = http_call(*port, http::verb::get, "/v1/sandbox", {},
                                   {{"Authorization", "Bearer tok-root"}});
        REQUIRE(get.result_int() == 200);
        REQUIRE(http_body(get).find("\"backend\":\"\"") != std::string::npos);
        const auto patch = http_call(*port, http::verb::patch, "/v1/sandbox",
                                     R"({"partial_action":"warn","cpu_ms":1000})",
                                     {{"Authorization", "Bearer tok-root"}});
        REQUIRE(patch.result_int() == 200);
        const auto bad = http_call(*port, http::verb::post, "/v1/sandbox/backend",
                                   R"({"name":"made-up"})",
                                   {{"Authorization", "Bearer tok-root"}});
        REQUIRE(bad.result_int() == 404);   // 宿主没注册过 → 拒绝（不靠口头承诺）
        const auto noauth = http_call(*port, http::verb::patch, "/v1/sandbox",
                                      R"({"partial_action":"warn"})");
        REQUIRE(noauth.result_int() == 401);
    }

    // ── REST：消息投递（幂等重放）+ 命令状态轮询 ──────────────────
    std::string cmd1;
    {
        const auto res = http_call(*port, http::verb::post, "/v1/sessions/" + sid.str() + "/messages",
                                   R"({"text":"（用户）庭院安好。"})",
                                   {{"Authorization", "Bearer tok-root"},
                                    {"Idempotency-Key", "idem-1"}});
        REQUIRE(res.result_int() == 202);
        const auto v = bj::parse(http_body(res));
        cmd1 = bj::value_to<std::string>(v.at("command_id"));
        REQUIRE(cmd1.size() == 26);
    }
    {
        // 幂等键重放：同一 command_id
        const auto res = http_call(*port, http::verb::post, "/v1/sessions/" + sid.str() + "/messages",
                                   R"({"text":"（用户）庭院安好。"})",
                                   {{"Authorization", "Bearer tok-root"},
                                    {"Idempotency-Key", "idem-1"}});
        REQUIRE(res.result_int() == 202);
        const auto v = bj::parse(http_body(res));
        REQUIRE(bj::value_to<std::string>(v.at("command_id")) == cmd1);
        REQUIRE(bj::value_to<bool>(v.at("replayed")));
    }
    {
        bool landed = false;
        std::string state;
        REQUIRE(poll_until([&] {
            const auto res = http_call(*port, http::verb::get, "/v1/commands/" + cmd1, {},
                                       {{"Authorization", "Bearer tok-root"}});
            const auto v = bj::parse(http_body(res));
            state = bj::value_to<std::string>(v.at("state"));
            const auto& evs = v.at("result_events").as_array();
            landed = !evs.empty() && state == "accepted";
            return landed;
        }));
    }
    {
        // 非成员发言 → denial 入审计（commands 状态 denied）
        const auto stranger_tok = "tok-stranger";
        s.auth().register_token(stranger_tok, pid_of("01ARZ3NDEKTSV4RRFFQ69G5FCX"));
        const auto res = http_call(*port, http::verb::post,
                                   "/v1/sessions/" + sid.str() + "/messages",
                                   R"({"text":"闯入"})",
                                   {{"Authorization", "Bearer " + std::string{stranger_tok}}});
        REQUIRE(res.result_int() == 202);
        const auto v = bj::parse(http_body(res));
        const auto cid = bj::value_to<std::string>(v.at("command_id"));
        REQUIRE(poll_until([&] {
            const auto r2 = http_call(*port, http::verb::get, "/v1/commands/" + cid, {},
                                      {{"Authorization", "Bearer tok-root"}});
            return http_body(r2).find("\"denied\"") != std::string::npos;
        }));
    }

    // ── REST：历史读取 ─────────────────────────────────────────────
    {
        bool ok = false;
        REQUIRE(poll_until([&] {
            const auto res = http_call(*port, http::verb::get,
                                       "/v1/sessions/" + sid.str() + "/messages", {},
                                       {{"Authorization", "Bearer tok-root"}});
            ok = res.result_int() == 200 &&
                 http_body(res).find("庭院安好") != std::string::npos &&
                 http_body(res).find("闯入") == std::string::npos;   // denial 非消息
            return ok;
        }));
    }

    // ── REST：读游标推进 ───────────────────────────────────────────
    {
        const auto res = http_call(*port, http::verb::put, "/v1/sessions/" + sid.str() + "/read",
                                   R"({"seq":2})",
                                   {{"Authorization", "Bearer tok-root"}});
        REQUIRE(res.result_int() == 202);
        const auto v = bj::parse(http_body(res));
        const auto cid = bj::value_to<std::string>(v.at("command_id"));
        REQUIRE(poll_until([&] {
            const auto r2 = http_call(*port, http::verb::get, "/v1/commands/" + cid, {},
                                      {{"Authorization", "Bearer tok-root"}});
            return http_body(r2).find("\"accepted\"") != std::string::npos &&
                   http_body(r2).find("result_events") != std::string::npos;
        }));
        // read.advance 不产事实 → 事件数为 0 但命令已受理
    }

    // ── WS：订阅重放 → 实时 → 瞬态信令 ─────────────────────────────
    {
        WsClient c1;
        c1.connect(*port, "tok-root");
        // 确定性锚点：等第 3 条角色应答落流再订阅（避免订阅时机抖动导致重放条数不足）
        REQUIRE(poll_until([&] {
            const auto res = http_call(*port, http::verb::get,
                                       "/v1/sessions/" + sid.str() + "/messages", {},
                                       {{"Authorization", "Bearer tok-root"}});
            return http_body(res).find("夜话3") != std::string::npos;
        }));

        // 时间旅行 state 读面：at_seq=0（创世）必须没有消息，当前态必须有消息。
        // 这是对"截断复用同一 fold"的可证伪断言——若 at_seq 被忽略，历史态会
        // 显示当前消息，本用例必红。
        {
            const auto base = "/v1/sessions/" + sid.str() + "/state";
            const auto genesis = http_call(*port, http::verb::get, base + "?at_seq=0", {},
                                           {{"Authorization", "Bearer tok-root"}});
            REQUIRE(genesis.result_int() == 200);
            const auto gv = bj::parse(http_body(genesis));
            REQUIRE(gv.at("messages").as_array().empty());
            CHECK(bj::value_to<std::string>(gv.at("canon_initial")) == "月下庭院。");

            const auto now = http_call(*port, http::verb::get, base, {},
                                       {{"Authorization", "Bearer tok-root"}});
            REQUIRE(now.result_int() == 200);
            const auto nv = bj::parse(http_body(now));
            CHECK_FALSE(nv.at("messages").as_array().empty());
            CHECK(bj::value_to<uint64_t>(nv.at("head_seq")) > 1);

            // 鉴权：缺 token → 401
            CHECK(http_call(*port, http::verb::get, base, {}).result_int() == 401);
        }

        c1.send(bj::serialize(bj::value{bj::object{
            {"op", "subscribe"},
            {"streams", bj::array{"session:" + sid.str()}},
            {"since", bj::object{{"session:" + sid.str(), 0}}},
        }}));

        std::string sync;
        int replayed_msgs = 0;
        for (int i = 0; i < 50; ++i) {
            const auto f = c1.read_frame();
            if (f.empty()) break;
            const auto v = bj::parse(f);
            const auto op = bj::value_to<std::string>(v.at("op"));
            if (op == "sync") {
                sync = f;
                break;   // sync 之后进入实时
            }
            if (op == "event" &&
                bj::value_to<std::string>(v.at("type")) == "message.appended") {
                ++replayed_msgs;   // since=0 → seq0(created) 不重放，消息全部补齐
            }
        }
        REQUIRE(!sync.empty());
        REQUIRE(sync.find("\"to_seq\"") != std::string::npos);
        REQUIRE(replayed_msgs >= 3);   // 用户插话 + 两条角色应答

        // 实时事件：HTTP 投递 → WS 到达
        {
            (void)http_call(*port, http::verb::post, "/v1/sessions/" + sid.str() + "/messages",
                            R"({"text":"（用户）实时一条。"})",
                            {{"Authorization", "Bearer tok-root"}, {"Idempotency-Key", "idem-2"}});
            bool live = false;
            for (int i = 0; i < 200 && !live; ++i) {
                const auto f = c1.read_frame();
                if (f.empty()) continue;
                const auto v = bj::parse(f);
                if (bj::value_to<std::string>(v.at("op")) == "event" &&
                    bj::value_to<std::string>(v.at("type")) == "message.appended" &&
                    bj::value_to<std::string>(v.at("text")) == "（用户）实时一条。") {
                    live = true;
                }
            }
            REQUIRE(live);
        }

        // 瞬态信令：第二连接收到 typing（零持久化）
        {
            WsClient c2;
            c2.connect(*port, "tok-root");
            c2.send(bj::serialize(bj::value{bj::object{
                {"op", "subscribe"},
                {"streams", bj::array{"session:" + sid.str()}},
                {"since", bj::object{{"session:" + sid.str(), 0}}},
            }}));
            // 必须等 c2 完成重放（收到 sync = 订阅已登记）再发 signal。
            // 只读一帧是错的：本会话有 300 条历史，首帧是 event 而非 sync；
            // 此时订阅尚未登记，signal 会丢失（负载越高越容易踩，属测试假设错误）。
            for (int i = 0; i < 200; ++i) {
                const auto f = c2.read_frame();
                if (f.empty()) break;
                if (f.find("\"op\":\"sync\"") != std::string::npos) break;
            }

            c1.send(bj::serialize(bj::value{bj::object{
                {"op", "signal"},
                {"stream", "session:" + sid.str()},
                {"type", "typing"},
                {"payload", bj::object{{"who", "root"}}},
            }}));
            bool got = false;
            for (int i = 0; i < 200 && !got; ++i) {
                const auto f = c2.read_frame();
                if (f.empty()) continue;
                if (f.find("\"signal\"") != std::string::npos &&
                    f.find("\"typing\"") != std::string::npos) {
                    got = true;
                }
            }
            REQUIRE(got);
        }
    }

    {
        // L1 迁移运维入口：route 只读读面 + 平台 Owner 门禁 + 只受理不等待
        const std::vector<std::pair<std::string, std::string>> rh{
            {"Authorization", "Bearer tok-root"}};
        const std::vector<std::pair<std::string, std::string>> ph{
            {"Authorization", "Bearer tok-persona"}};
        const std::string route_url = "/v1/sessions/" + sid.str() + "/route";
        const auto r0 = http_call(*port, http::verb::get, route_url, {}, rh);
        REQUIRE(r0.result_int() == 200);
        const auto rv = bj::parse(http_body(r0));
        CHECK(bj::value_to<uint64_t>(rv.at("shard_count")) == 2);   // cfg.session_loops = 2
        CHECK(bj::value_to<bool>(rv.at("bound")));
        CHECK(bj::value_to<bool>(rv.at("resident")));
        CHECK_FALSE(bj::value_to<bool>(rv.at("migrating")));
        const auto cur_shard = bj::value_to<uint64_t>(rv.at("shard"));

        const std::string mig_url = "/v1/sessions/" + sid.str() + "/migrate";
        // 跨分片搬会话是全局运维动作：非平台 Owner 一律 403
        CHECK(http_call(*port, http::verb::post, mig_url, R"({"target_shard":1})", ph)
                  .result_int() == 403);
        // 参数边界：越界 400；当前分片 409（未受理 ≠ 错误，调用方无需重试）
        CHECK(http_call(*port, http::verb::post, mig_url, R"({"target_shard":9})", rh)
                  .result_int() == 400);
        CHECK(http_call(*port, http::verb::post, mig_url,
                        R"({"target_shard":)" + std::to_string(cur_shard) + "}", rh)
                  .result_int() == 409);

        // 合法迁移：202 = 已排入。重试覆盖"此刻恰有未落盘事实"（export 会拒绝）
        const uint64_t dst_shard = cur_shard == 0 ? 1 : 0;
        const std::string mig_body =
            R"({"target_shard":)" + std::to_string(dst_shard) + "}";
        REQUIRE(poll_until([&] {
            const auto r = http_call(*port, http::verb::post, mig_url, mig_body, rh);
            return r.result_int() == 202;
        }));
        // 完成判据只有 route 读面：bound 指向目标且目标已驻留
        REQUIRE(poll_until([&] {
            const auto r = http_call(*port, http::verb::get, route_url, {}, rh);
            if (r.result_int() != 200) return false;
            const auto v = bj::parse(http_body(r));
            return bj::value_to<uint64_t>(v.at("shard")) == dst_shard &&
                   bj::value_to<bool>(v.at("resident"));
        }));
        // 新落点确实受理命令（迁移不是"搬完就坏"）
        CHECK(http_call(*port, http::verb::post, "/v1/sessions/" + sid.str() + "/messages",
                        R"({"text":"迁移之后还在吗？"})", rh)
                  .result_int() == 202);

        // 运维恢复入口：门禁与"已驻留"竞态都必须是显式失败
        const std::string rec_url = "/v1/sessions/" + sid.str() + "/recover";
        CHECK(http_call(*port, http::verb::post, rec_url, "{}", ph).result_int() == 403);
        // 已驻留 → 409：恢复会打开同一目录的段存储，与运行中的实例互斥
        CHECK(http_call(*port, http::verb::post, rec_url, "{}", rh).result_int() == 409);
        // 不存在的会话 → 404（不是 409：没有"可恢复的东西"）
        CHECK(http_call(*port, http::verb::post,
                        "/v1/sessions/01ARZ3NDEKTSV4RRFFQ69G5FZZ/recover", "{}", rh)
                  .result_int() == 404);
    }

    s.stop();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

// ── F1 回归（docs/04-engineering.md / M2-3）：订阅重放自断连 ────────────────────
// 旧形态：重放 kReplayLimit 帧同步灌入 ws_outbound_capacity=256 的出站队列，
// 无节奏 post → 历史 >255 帧的流，新订阅必然被当慢消费者断开（sync 帧永不到达）。
// 现形态：重放帧独立水位 + 每 kReplayChunk 帧让出 io 线程，订阅深史不断连。
TEST_CASE("F1：>255 帧历史流订阅不断连", "[golden][api][f1]") {
    constexpr std::size_t kMsgs = 300;   // 越过 256 水位，且需多轮分帧
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-api-f1-" + UlidFactory{}.next().str());

    oly::api::ServerConfig cfg;
    cfg.port = 0;
    cfg.store_root = dir / "seg";
    cfg.snapshot_root = dir / "snap";
    cfg.session_loops = 1;
    cfg.tick_period_ms = 10;   // 快拍：交互道排空快，避免投递被 429 拖慢
    auto srv = oly::api::Server::create(cfg);
    REQUIRE(srv.has_value());
    auto& s = **srv;

    const auto root = pid_of("01ARZ3NDEKTSV4RRFFQ69G5GA0");
    {
        domain::Principal r;
        r.id = r.owner = root;
        REQUIRE(s.registry().add_principal(r).has_value());
        s.identity_shard().publish_now();   // D0：权威表单一写入后发布快照
    }
    auto& host = s.bootstrap_host();
    const auto sid = SessionId::from_bytes(UlidFactory{}.next().bytes());
    {
        domain::Session sess;
        sess.id = sid;
        sess.owner = root;
        sess.canon = "长夜庭院。";
        sess.members.push_back(domain::Member{root, domain::SessionRole::Owner, 0});
        sess.members.push_back(domain::Member{pid_of("01ARZ3NDEKTSV4RRFFQ69G5GB1"),
                                              domain::SessionRole::Member, 0});
        REQUIRE(s.registry().create_session(sess).has_value());
        REQUIRE(host.create_session(sid, 0).has_value());
    }
    s.allow(sid, root);
    s.auth().register_token("tok-root", root);
    const auto port = s.start();
    REQUIRE(port.has_value());

    // 灌入 kMsgs 条用户消息：交互道容量 256，须按批「投 → 等追平」，
    // 否则超界命令会在 pump_inbox 被丢弃（背压语义，非本用例关注点）。
    //
    // 追平必须等 **committed_seq**（已落盘边界），不能等 head_seq（投影值）：
    // 投影在 emit_fact 即前进，最后一批尚未 fsync；此时订阅重放读日志会少几帧
    // （实测差 44 = 最后一批 64 未落盘的一部分）。这正是「先持久后可见」的判据。
    const auto committed_seq = [&]() -> uint64_t {
        const auto res = http_call(*port, http::verb::get, "/v1/sessions/" + sid.str(), {},
                                   {{"Authorization", "Bearer tok-root"}});
        if (res.result_int() != 200) return 0;
        return bj::value_to<uint64_t>(bj::parse(http_body(res)).at("committed_seq"));
    };
    {
        UlidFactory cmds;
        std::size_t posted = 0;
        while (posted < kMsgs) {
            const auto chunk = std::min<std::size_t>(64, kMsgs - posted);
            for (std::size_t i = 0; i < chunk; ++i) {
                session::Command c;
                c.id = CommandId::from_bytes(cmds.next().bytes());
                c.actor = root;
                c.action = session::CmdAction::SendMessage;
                c.text = "（用户）历史第" + std::to_string(posted + i) + "条";
                REQUIRE(host.post(sid, std::move(c)));
            }
            posted += chunk;
            // 追平到**持久**边界：committed_seq = 1(created) + posted
            REQUIRE(poll_until([&] { return committed_seq() >= posted + 1; }, 10000));
        }
        REQUIRE(committed_seq() == kMsgs + 1);
    }

    // 订阅 since=0：重放全部历史（300 帧）后必须仍收到 sync，且连接存活
    WsClient c;
    c.connect(*port, "tok-root");
    c.send(bj::serialize(bj::value{bj::object{
        {"op", "subscribe"},
        {"streams", bj::array{"session:" + sid.str()}},
        {"since", bj::object{{"session:" + sid.str(), 0}}},
    }}));
    std::string sync;
    std::size_t replayed = 0;
    for (std::size_t i = 0; i < kMsgs * 4 + 200; ++i) {
        const auto f = c.read_frame();
        if (f.empty()) break;   // 断连/超时：sync 将为空 → 下方断言红
        const auto v = bj::parse(f);
        const auto op = bj::value_to<std::string>(v.at("op"));
        if (op == "sync") {
            sync = f;
            break;
        }
        if (op == "event" && bj::value_to<std::string>(v.at("type")) == "message.appended") {
            ++replayed;
        }
    }
    REQUIRE(!sync.empty());              // 未自断连（旧实现的失败点）
    REQUIRE(replayed == kMsgs);          // 重放无截断
    REQUIRE(sync.find("\"to_seq\"") != std::string::npos);

    // 断连后仍能收实时事件：证明订阅仍活
    (void)http_call(*port, http::verb::post, "/v1/sessions/" + sid.str() + "/messages",
                    R"({"text":"（用户）重放之后一条。"})",
                    {{"Authorization", "Bearer tok-root"}, {"Idempotency-Key", "f1-live"}});
    bool live = false;
    for (int i = 0; i < 300 && !live; ++i) {
        const auto f = c.read_frame();
        if (f.empty()) continue;
        const auto v = bj::parse(f);
        if (bj::value_to<std::string>(v.at("op")) == "event" &&
            bj::value_to<std::string>(v.at("type")) == "message.appended" &&
            bj::value_to<std::string>(v.at("text")) == "（用户）重放之后一条。") {
            live = true;
        }
    }
    REQUIRE(live);

    s.stop();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

// ── E3.5 扇出（docs/04-engineering.md）：stream → 连接集二级索引 ────────────────────
// 原实现每条事件广播全部连接（O(全部)）并逐连接加锁；现按 stream 索引只触达
// 订阅者（O(订阅者)）。本用例锁定语义面：跨流不串扰、退订即失效。
TEST_CASE("E3.5 扇出：按流索引投递（订阅隔离 + 退订生效）", "[golden][api][fanout]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-api-fanout-" + UlidFactory{}.next().str());
    oly::api::ServerConfig cfg;
    cfg.port = 0;
    cfg.store_root = dir / "seg";
    cfg.snapshot_root = dir / "snap";
    cfg.session_loops = 1;
    cfg.tick_period_ms = 10;
    auto srv = oly::api::Server::create(cfg);
    REQUIRE(srv.has_value());
    auto& s = **srv;

    const auto root = pid_of("01ARZ3NDEKTSV4RRFFQ69G5JA0");
    const auto mate = pid_of("01ARZ3NDEKTSV4RRFFQ69G5JB1");
    {
        domain::Principal r;
        r.id = r.owner = root;
        REQUIRE(s.registry().add_principal(r).has_value());
        domain::Principal m;
        m.id = mate;
        m.kind = domain::PrincipalKind::Persona;
        m.owner = root;
        REQUIRE(s.registry().add_principal(m).has_value());
        REQUIRE(s.registry()
                    .add_persona(mate, root, domain::CardBody{"苍月千鹤", "锚", ""})
                    .has_value());
        s.identity_shard().publish_now();   // D0：权威表单一写入后发布快照
    }
    auto& host = s.bootstrap_host();
    const auto s1 = SessionId::from_bytes(UlidFactory{}.next().bytes());
    const auto s2 = SessionId::from_bytes(UlidFactory{}.next().bytes());
    for (const auto sid : {s1, s2}) {
        domain::Session sess;
        sess.id = sid;
        sess.owner = root;
        sess.canon = "月下庭院。";
        sess.members.push_back(domain::Member{root, domain::SessionRole::Owner, 0});
        sess.members.push_back(domain::Member{mate, domain::SessionRole::Member, 0});
        REQUIRE(s.registry().create_session(sess).has_value());
        REQUIRE(host.create_session(sid, 0).has_value());
        s.allow(sid, root);
    }
    s.auth().register_token("tok-root", root);
    const auto port = s.start();
    REQUIRE(port.has_value());

    const auto subscribe = [](WsClient& c, const SessionId& sid) {
        c.send(bj::serialize(bj::value{bj::object{
            {"op", "subscribe"},
            {"streams", bj::array{"session:" + sid.str()}},
            {"since", bj::object{{"session:" + sid.str(), 0}}},
        }}));
    };
    const auto drain_sync = [](WsClient& c) {
        for (int i = 0; i < 60; ++i) {
            const auto f = c.read_frame(2000);
            if (f.empty()) return false;
            if (f.find("\"sync\"") != std::string::npos) return true;
        }
        return false;
    };
    const auto saw_text = [](WsClient& c, const std::string& want) {
        for (int i = 0; i < 40; ++i) {
            const auto f = c.read_frame(500);
            if (f.empty()) continue;
            if (f.find(want) != std::string::npos) return true;
        }
        return false;
    };

    WsClient c1, c2, c3;
    c1.connect(*port, "tok-root");
    c2.connect(*port, "tok-root");
    c3.connect(*port, "tok-root");
    subscribe(c1, s1);
    subscribe(c2, s1);
    subscribe(c3, s2);   // 只订阅 S2
    REQUIRE(drain_sync(c1));
    REQUIRE(drain_sync(c2));
    REQUIRE(drain_sync(c3));

    UlidFactory cmds;
    const auto post_to = [&](const SessionId& sid, const std::string& text) {
        session::Command c;
        c.id = CommandId::from_bytes(cmds.next().bytes());
        c.actor = root;
        c.action = session::CmdAction::SendMessage;
        c.text = text;
        REQUIRE(host.post(sid, std::move(c)));
    };

    // ① S1 发言：S1 的两个订阅者收到，S2 的订阅者不得收到（跨流不串扰）
    post_to(s1, "扇出-A-1");
    REQUIRE(saw_text(c1, "扇出-A-1"));
    REQUIRE(saw_text(c2, "扇出-A-1"));
    REQUIRE(c3.read_frame(400).empty());

    // ② c2 退订 S1：同一事件不再触达 c2
    c2.send(bj::serialize(bj::value{bj::object{
        {"op", "unsubscribe"},
        {"streams", bj::array{"session:" + s1.str()}},
    }}));
    post_to(s1, "扇出-A-2");
    REQUIRE(saw_text(c1, "扇出-A-2"));
    REQUIRE(c2.read_frame(400).empty());

    s.stop();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

// ── P18/P29：统一入口顺序 + 分层契约 ─────────────────────────────────────
// P18：trace_id → 鉴权 → 幂等键 → schema 校验 → 资源解析 → 权限 decide → 命令入队；
//      拒绝不解析资源、不唤醒角色（非成员 Peer 调用零会话激活）。
// P29：/v1 stable vs /v1/experimental（显式 opt-in + stage 响应头）。
TEST_CASE("P18/P29：契约分层 + 入口段序 + 零激活拒绝", "[golden][api-contract]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-api-contract-" + UlidFactory{}.next().str());

    oly::api::ServerConfig cfg;
    cfg.port = 0;
    cfg.store_root = dir / "seg";
    cfg.snapshot_root = dir / "snap";
    cfg.tick_period_ms = 50;
    auto srv = oly::api::Server::create(cfg);
    REQUIRE(srv.has_value());
    auto& s = **srv;

    const auto root = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    const auto persona = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FBW");
    const auto peer = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FCX");   // 非成员 Peer
    {
        domain::Principal r;
        r.id = r.owner = root;
        REQUIRE(s.registry().add_principal(r).has_value());
        domain::Principal a;
        a.id = persona;
        a.kind = domain::PrincipalKind::Persona;
        a.owner = root;
        REQUIRE(s.registry().add_principal(a).has_value());
        domain::Principal p;
        p.id = peer;
        REQUIRE(s.registry().add_principal(p).has_value());
        s.identity_shard().publish_now();   // D0：权威表单一写入后发布快照
    }
    auto& host = s.bootstrap_host();
    const auto sid = SessionId::from_bytes(UlidFactory{}.next().bytes());
    {
        domain::Session sess;
        sess.id = sid;
        sess.owner = root;
        sess.canon = "月下庭院。";
        sess.members.push_back(domain::Member{root, domain::SessionRole::Owner, 0});
        sess.members.push_back(domain::Member{persona, domain::SessionRole::Member, 0});
        REQUIRE(s.registry().create_session(sess).has_value());
        REQUIRE(host.create_session(sid, 0).has_value());
    }
    s.allow(sid, root);
    s.auth().register_token("tok-root", root);
    s.auth().register_token("tok-peer", peer);   // 非成员 Peer 的合法 token

    const auto port = s.start();
    REQUIRE(port.has_value());

    // ── P29：stage 响应头 + 实验命名空间 opt-in ─────────────────────────
    {
        const auto res = http_call(*port, http::verb::get, "/v1/me", {},
                                   {{"Authorization", "Bearer tok-root"}});
        REQUIRE(res.result_int() == 200);
        CHECK(std::string{res["X-OLY-Contract-Stage"]} == "stable");
    }
    {
        // 无 opt-in → 412（机制层拒绝在路由之前）
        const auto res = http_call(*port, http::verb::get, "/v1/experimental/contract");
        CHECK(res.result_int() == 412);
        CHECK(std::string{res["X-OLY-Contract-Stage"]} == "experimental");
        // 显式 opt-in → 200（鉴权仍须过：实验端点不豁免 Bearer）
        const auto ok = http_call(*port, http::verb::get, "/v1/experimental/contract", {},
                                  {{"X-OLY-Experimental", "opt-in"},
                                   {"Authorization", "Bearer tok-root"}});
        CHECK(ok.result_int() == 200);
        CHECK(std::string{ok["X-OLY-Contract-Stage"]} == "experimental");
        // 实验命名空间未登记端点 → 404（仍属 experimental stage）
        const auto nf = http_call(*port, http::verb::get, "/v1/experimental/nope", {},
                                  {{"X-OLY-Experimental", "opt-in"},
                                   {"Authorization", "Bearer tok-root"}});
        CHECK(nf.result_int() == 404);
        CHECK(std::string{nf["X-OLY-Contract-Stage"]} == "experimental");
    }

    // ── P18 ④：schema 校验先于资源解析（坏 body 在不存在的会话上 → 400 非 404）──
    {
        const auto res =
            http_call(*port, http::verb::post, "/v1/sessions/01ARZ3NDEKTSV4RRFFQ69G5ZZZ/messages",
                      R"({"nope":1})", {{"Authorization", "Bearer tok-root"}});
        CHECK(res.result_int() == 400);
    }

    // ── P18 ③：幂等键先于 schema（同键 + 坏 body → 仍按重放应答）──────────
    std::string cid;
    {
        const auto res = http_call(*port, http::verb::post,
                                   "/v1/sessions/" + sid.str() + "/messages",
                                   R"({"text":"（用户）契约。"})",   // NOLINT
                                   {{"Authorization", "Bearer tok-root"},
                                    {"Idempotency-Key", "p18-idem"}});
        REQUIRE(res.result_int() == 202);
        cid = bj::value_to<std::string>(bj::parse(http_body(res)).at("command_id"));
    }
    {
        const auto res = http_call(*port, http::verb::post,
                                   "/v1/sessions/" + sid.str() + "/messages",
                                   R"({"broken":true})",   // NOLINT
                                   {{"Authorization", "Bearer tok-root"},
                                    {"Idempotency-Key", "p18-idem"}});
        REQUIRE(res.result_int() == 202);   // 重放短路，不进 schema
        const auto v = bj::parse(http_body(res));
        CHECK(bj::value_to<std::string>(v.at("command_id")) == cid);
        CHECK(bj::value_to<bool>(v.at("replayed")));
    }

    // A request explicitly asking for durability must not silently downgrade on the default server.
    {
        const auto res = http_call(*port, http::verb::post, "/v1/sessions/" + sid.str() + "/messages",
                                   R"({"text":"explicit opt-in"})",
                                   {{"Authorization", "Bearer tok-root"},
                                    {"X-OLY-Durable-Receipt", "1"}, {"Idempotency-Key", "p18-idem"}});
        CHECK(res.result_int() == 412);
        CHECK_FALSE(bj::parse(res.body()).as_object().contains("command_id"));
    }

    // ── P18 ⑥：非成员 Peer 调用零会话激活 ───────────────────────────────
    uint64_t head_before = 0;
    {
        const auto res = http_call(*port, http::verb::get, "/v1/sessions/" + sid.str(), {},
                                   {{"Authorization", "Bearer tok-root"}});
        REQUIRE(res.result_int() == 200);
        head_before = bj::value_to<uint64_t>(bj::parse(http_body(res)).at("head_seq"));
    }
    {
        // decide 拒绝：命令登记为 denied（202 + command_id，审计面契约不变），
        // 不入会话队列——零激活
        const auto res = http_call(*port, http::verb::post,
                                   "/v1/sessions/" + sid.str() + "/messages",
                                   R"({"text":"（路人）借道发言。"})",   // NOLINT 语法合法、语义越权
                                   {{"Authorization", "Bearer tok-peer"}});
        REQUIRE(res.result_int() == 202);
        const auto poll_cid = bj::value_to<std::string>(bj::parse(http_body(res)).at("command_id"));
        CHECK(poll_until([&] {
            const auto r2 = http_call(*port, http::verb::get, "/v1/commands/" + poll_cid, {},
                                      {{"Authorization", "Bearer tok-root"}});
            return http_body(r2).find("\"denied\"") != std::string::npos;
        }));
    }
    {
        const auto res = http_call(*port, http::verb::get, "/v1/sessions/" + sid.str(), {},
                                   {{"Authorization", "Bearer tok-root"}});
        const auto head_after = bj::value_to<uint64_t>(bj::parse(http_body(res)).at("head_seq"));
        CHECK(head_after == head_before);   // 会话未被激活（无事件追加）
    }

    s.stop();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_CASE("Durable message receipts are scoped, confirmed, and recovered", "[golden][api][durable-receipts]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-api-receipts-" + UlidFactory{}.next().str());
    std::uint64_t now = 20'000;
    UlidFactory ids([&] { return now++; });
    const auto root = domain::PrincipalId::from_bytes(ids.next().bytes());
    const auto peer = domain::PrincipalId::from_bytes(ids.next().bytes());
    const auto observer = domain::PrincipalId::from_bytes(ids.next().bytes());
    const auto first = SessionId::from_bytes(ids.next().bytes());
    const auto second = SessionId::from_bytes(ids.next().bytes());
    const auto unverified = SessionId::from_bytes(ids.next().bytes());

    oly::api::ServerConfig cfg;
    cfg.port = 0;
    cfg.store_root = dir / "seg";
    cfg.snapshot_root = dir / "snap";
    cfg.durable_message_receipts = true;
    cfg.session_loops = 1;
    cfg.api_io_threads = 3;
    cfg.tick_period_ms = 20;
    cfg.snapshot_period_ms = 0;

    const auto bootstrap = [&](api::Server& s, bool recovering) {
        for (const auto who : {root, peer, observer}) {
            domain::Principal p;
            p.id = p.owner = who;
            REQUIRE(s.registry().add_principal(p).has_value());
        }
        s.auth().register_token("root", root);
        s.auth().register_token("peer", peer);
        for (const auto id : {first, second, unverified}) {
            domain::Session sess;
            sess.id = id;
            sess.owner = root;
            sess.members.push_back({root, domain::SessionRole::Owner, 0});
            sess.members.push_back({observer, domain::SessionRole::Member, 0});
            if (!recovering && id == first) sess.members.push_back({peer, domain::SessionRole::Member, 0});
            REQUIRE(s.registry().create_session(sess).has_value());
            s.allow(id, root);
        }
        s.identity_shard().publish_now();
        auto& host = s.bootstrap_host();
        for (const auto id : {first, second}) {
            const auto runtime = recovering ? host.recover_session(id, 0) : host.create_session(id, 0);
            REQUIRE(runtime.has_value());
        }
    };
    const auto path = [](const SessionId id) { return "/v1/sessions/" + id.str() + "/messages"; };
    const auto stream = [](const SessionId id) { return "session:" + id.str(); };
    const auto authorization = [](const std::string& user) {
        return std::vector<std::pair<std::string, std::string>>{{"Authorization", "Bearer " + user}};
    };
    const auto send = [&](uint16_t port, SessionId id, const std::string& user, const std::string& body,
                          const std::string& key = "retry-key") {
        auto headers = authorization(user);
        headers.emplace_back("X-OLY-Durable-Receipt", "1");
        if (!key.empty()) headers.emplace_back("Idempotency-Key", key);
        return http_call(port, http::verb::post, path(id), body, headers);
    };
    const auto lookup = [&](uint16_t port, const std::string& cid, const std::string& user = "root") {
        const auto res = http_call(port, http::verb::get, "/v1/commands/" + cid, {}, authorization(user));
        REQUIRE(res.result_int() == 200);
        return bj::parse(res.body()).as_object();
    };
    const auto history = [&](uint16_t port, SessionId id) {
        const auto res = http_call(port, http::verb::get, path(id), {}, authorization("root"));
        REQUIRE(res.result_int() == 200);
        return bj::parse(res.body()).at("messages").as_array();
    };
    const auto subscribe = [&](WsClient& ws, SessionId id) {
        ws.send(bj::serialize(bj::object{{"op", "subscribe"}, {"streams", bj::array{stream(id)}}}));
    };
    const auto read = [](WsClient& ws) {
        const auto frame = ws.read_frame();
        REQUIRE_FALSE(frame.empty());
        return bj::parse(frame).as_object();
    };
    const auto state = [](const bj::object& body) { return bj::value_to<std::string>(body.at("state")); };
    const auto command_id = [](const auto& res) {
        REQUIRE(res.result_int() == 202);
        return bj::value_to<std::string>(bj::parse(res.body()).at("command_id"));
    };

    std::string cid, other_actor, other_session;
    uint64_t seq = 0;
    {
        auto server = api::Server::create(cfg);
        REQUIRE(server.has_value());
        auto& s = **server;
        bootstrap(s, false);
        const auto p = s.start();
        REQUIRE(p.has_value());

        // Park the owning loop through its existing executor so admission/confirmation cannot
        // race these assertions. HTTP and WS remain on their independent executors.
        auto entered = std::make_shared<std::promise<void>>();
        auto ready = entered->get_future();
        struct Unpark {
            std::promise<void> promise;
            bool released = false;
            void release() { if (!released) { released = true; promise.set_value(); } }
            ~Unpark() { release(); }
        } unpark;
        auto resume = unpark.promise.get_future().share();
        net::post(s.bootstrap_host().shard_mut(0).io(), [entered, resume] {
            entered->set_value();
            resume.wait();
        });
        REQUIRE(ready.wait_for(std::chrono::seconds(3)) == std::future_status::ready);

        CHECK(send(*p, first, "root", R"({"text":"alpha"})", "").result_int() == 400);
        CHECK(send(*p, first, "root", R"({"text":"alpha"})", std::string(129, 'x')).result_int() == 400);
        const auto post = send(*p, first, "root", R"({"text":"alpha"})");
        cid = command_id(post);
        const auto provisional = bj::parse(post.body()).as_object();
        CHECK(state(provisional) == "pending");
        CHECK_FALSE(provisional.contains("durable"));
        const auto pending = lookup(*p, cid);
        CHECK(state(pending) == "pending");
        CHECK(pending.at("result_events").as_array().empty());
        CHECK_FALSE(pending.contains("durable"));
        CHECK(state(lookup(*p, cid, "peer")) == "unknown");
        CHECK(history(*p, first).empty());
        CHECK(history(*p, first).empty());

        WsClient live;
        live.connect(*p, "root");
        subscribe(live, unverified);
        const auto no_proof = read(live);
        CHECK(no_proof.at("op") == "error");
        CHECK(no_proof.at("code") == "unavailable");
        subscribe(live, first);
        const auto initial_sync = read(live);
        REQUIRE(initial_sync.at("op") == "sync");
        CHECK(bj::value_to<uint64_t>(initial_sync.at("to_seq")) == 0);

        const auto retry = send(*p, first, "root", R"( {"text":"\u0061lpha"} )");
        CHECK(command_id(retry) == cid);
        const auto replay = bj::parse(retry.body()).as_object();
        CHECK(replay.at("replayed").as_bool());
        CHECK(state(replay) == "pending");
        CHECK(send(*p, first, "root", R"({"text":"beta"})").result_int() == 409);
        other_actor = command_id(send(*p, first, "peer", R"({"text":"peer message"})"));
        other_session = command_id(send(*p, second, "root", R"({"text":"other session"})"));
        CHECK(cid != other_actor);
        CHECK(cid != other_session);
        CHECK(other_actor != other_session);

        // Fill the parked shard's inbox. Repeating an unsent legacy or durable POST must
        // still get 429, rather than replaying a provisional record for a rejected try_post.
        auto& host = s.bootstrap_host();
        std::size_t filled = 0;
        while (filled < 65536 && host.post(unverified, session::Command{})) ++filled;
        REQUIRE(filled < 65536);
        auto legacy = authorization("root");
        legacy.emplace_back("Idempotency-Key", "rejected-legacy");
        for (int attempt = 0; attempt < 2; ++attempt) {
            CHECK(http_call(*p, http::verb::post, path(first), R"({"text":"rejected"})", legacy).result_int() == 429);
            CHECK(send(*p, first, "root", R"({"text":"rejected"})", "rejected-durable").result_int() == 429);
        }

        unpark.release();
        for (const auto& id : {cid, other_actor, other_session}) {
            const auto user = id == other_actor ? "peer" : "root";
            REQUIRE(poll_until([&] { return state(lookup(*p, id, user)) == "committed"; }));
        }
        const auto confirmed = lookup(*p, cid);
        REQUIRE(confirmed.at("durable").as_bool());
        const auto& events = confirmed.at("result_events").as_array();
        REQUIRE(events.size() == 1);
        CHECK(events[0].at("type") == "message.appended");
        seq = bj::value_to<uint64_t>(events[0].at("seq"));
        const auto first_live = read(live);
        CHECK(first_live.at("op") == "event");
        CHECK(first_live.at("text") == "alpha");
        CHECK(bj::value_to<uint64_t>(first_live.at("seq")) == seq);
        CHECK(read(live).at("text") == "peer message");
        CHECK(history(*p, first).size() == 2);
        CHECK(history(*p, second).size() == 1);
        s.stop();
    }

    {
        auto server = api::Server::create(cfg);
        REQUIRE(server.has_value());
        auto& s = **server;
        bootstrap(s, true);
        const auto p = s.start();
        REQUIRE(p.has_value());

        const auto recovered = lookup(*p, cid);   // No POST in the new process before lookup.
        REQUIRE(state(recovered) == "committed");
        CHECK(recovered.at("durable").as_bool());
        CHECK(bj::value_to<uint64_t>(recovered.at("result_events").at(0).at("seq")) == seq);
        CHECK(state(lookup(*p, cid, "peer")) == "unknown");
        CHECK(state(lookup(*p, other_actor, "peer")) == "unknown");  // Same subject, no current membership.
        CHECK(send(*p, first, "peer", R"({"text":"peer message"})").result_int() == 403);
        CHECK(send(*p, first, "root", R"({"text":"beta"})").result_int() == 409);
        const auto retry = send(*p, first, "root", R"({"text":"alpha"})");
        CHECK(command_id(retry) == cid);
        const auto replay = bj::parse(retry.body()).as_object();
        CHECK(state(replay) == "committed");
        CHECK(replay.at("durable").as_bool());
        CHECK(replay.at("replayed").as_bool());
        const auto messages = history(*p, first);
        REQUIRE(messages.size() == 2);
        CHECK(messages.at(1).at("text") == "alpha");
        CHECK(history(*p, first).size() == 2);
        CHECK(history(*p, second).size() == 1);

        WsClient ws;
        ws.connect(*p, "root");
        subscribe(ws, first);
        const auto alpha = read(ws);
        CHECK(alpha.at("text") == "alpha");
        CHECK(bj::value_to<uint64_t>(alpha.at("seq")) == seq);
        const auto peer_message = read(ws);
        CHECK(peer_message.at("text") == "peer message");
        const auto sync = read(ws);
        CHECK(sync.at("op") == "sync");
        CHECK(bj::value_to<uint64_t>(sync.at("to_seq")) >= bj::value_to<uint64_t>(peer_message.at("seq")));
        s.stop();
    }
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_CASE("Shared session journal confirms and reopens two loopback streams", "[golden][api][shared-session-journal]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-api-shared-" + UlidFactory{}.next().str());
    const auto root = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    const auto peer = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FBW");
    const auto first_bytes = UlidFactory{}.next().bytes();
    auto second_bytes = first_bytes;
    second_bytes.front() ^= std::byte{1};   // distinct route key, still a valid ULID byte form
    const std::array ids{SessionId::from_bytes(first_bytes), SessionId::from_bytes(second_bytes)};
    const std::array<std::string, 2> texts{"first stream", "second stream"};
    std::array<std::string, 2> commands;
    std::array<uint64_t, 2> seqs{};
    const std::vector<std::pair<std::string, std::string>> auth{{"Authorization", "Bearer root"}};
    auto strict = auth;
    strict.emplace_back("X-OLY-Durable-Receipt", "1");
    strict.emplace_back("Idempotency-Key", "same-key-for-both-streams");
    auto dynamic_headers = auth;
    dynamic_headers.emplace_back("X-OLY-Durable-Receipt", "1");
    dynamic_headers.emplace_back("Idempotency-Key", "dynamic-session-key");
    SessionId created_sid{};
    domain::PrincipalId created_persona{};
    std::string created_cmd;
    uint64_t created_seq = 0;
    const auto path = [&](std::size_t i) { return "/v1/sessions/" + ids[i].str(); };
    const auto lookup = [&](uint16_t port, std::size_t i) {
        const auto res = http_call(port, http::verb::get, "/v1/commands/" + commands[i], {}, auth);
        REQUIRE(res.result_int() == 200);
        return bj::parse(res.body()).as_object();
    };
    const auto check_history = [&](uint16_t port, std::size_t i) {
        const auto res = http_call(port, http::verb::get, path(i) + "/messages", {}, auth);
        REQUIRE(res.result_int() == 200);
        const auto value = bj::parse(res.body());
        const auto& rows = value.at("messages").as_array();
        REQUIRE(rows.size() == 1);
        CHECK(bj::value_to<std::string>(rows[0].at("text")) == texts[i]);
        CHECK(bj::value_to<uint64_t>(rows[0].at("seq")) == seqs[i]);
    };
    const auto bootstrap = [&](api::Server& s, bool shared) {
        // Bootstrap runs once per Server instance; only seed what this instance lacks.
        const auto ensure_principal = [&](const domain::PrincipalId who) {
            if (s.registry().principal(who) != nullptr) return;
            domain::Principal p;
            p.id = p.owner = who;
            REQUIRE(s.registry().add_principal(p).has_value());
        };
        ensure_principal(root);
        ensure_principal(peer);
        for (const auto id : ids) {
            if (s.registry().session(id) == nullptr) {
                domain::Session sess;
                sess.id = id;
                sess.owner = root;
                sess.members.push_back({root, domain::SessionRole::Owner, 0});
                sess.members.push_back({peer, domain::SessionRole::Member, 0});
                REQUIRE(s.registry().create_session(sess).has_value());
            }
            s.allow(id, root);
        }
        s.identity_shard().publish_now();
        s.auth().register_token("root", root);
        auto& host = s.bootstrap_host();
        for (const auto id : ids) {
            const auto opened = shared ? host.open_session(id, 0) : host.create_session(id, 0);
            if (!opened) {
                FAIL_CHECK("open_session failed: " << opened.error().code << " / "
                                                   << opened.error().message);
            }
            REQUIRE(opened.has_value());
        }
    };
    api::ServerConfig cfg;
    cfg.store_root = dir / "seg";
    cfg.snapshot_root = dir / "snap";
    cfg.shared_session_journal = true;
    cfg.durable_message_receipts = true;
    cfg.platform_owner = root;
    cfg.tick_period_ms = 20;
    cfg.snapshot_period_ms = 0;
    const auto wal = cfg.store_root / "session.wal";

    auto nonstrict = cfg;
    nonstrict.durable_message_receipts = false;
    REQUIRE_FALSE(api::Server::create(nonstrict).has_value());
    CHECK_FALSE(std::filesystem::exists(cfg.store_root));

    {
        auto server = api::Server::create(cfg);
        REQUIRE(server.has_value());
        auto& s = **server;
        bootstrap(s, true);
        const auto port = s.start();
        REQUIRE(port.has_value());
        CHECK(http_call(*port, http::verb::post, path(0) + "/messages", R"({"text":"legacy"})", auth).result_int() == 412);
        CHECK(http_call(*port, http::verb::post, "/v1/sessions", "{}", auth).result_int() == 400);
        CHECK(http_call(*port, http::verb::post, path(0) + "/fork", "{}", auth).result_int() == 412);
        CHECK(http_call(*port, http::verb::get, path(0) + "/explain", {}, auth).result_int() == 412);
        CHECK(http_call(*port, http::verb::get, path(0) + "/state?at_seq=0", {}, auth).result_int() == 412);
        CHECK(http_call(*port, http::verb::get, path(0), {}, auth).result_int() == 200);
        const auto sessions = http_call(*port, http::verb::get, "/v1/me/sessions", {}, auth);
        REQUIRE(sessions.result_int() == 200);
        CHECK(bj::parse(sessions.body()).at("sessions").as_array().size() == 2);
        // A persona created after the journal owner is live is checkpointed on the
        // Identity stream before a session may reference it.
        const auto persona_res = http_call(
            *port, http::verb::post, "/v1/personas",
            R"({"name":"Dynamic Persona","core_anchor":"anchor"})", auth);
        REQUIRE(persona_res.result_int() == 202);
        created_persona = domain::PrincipalId::from_string(
                              bj::value_to<std::string>(bj::parse(persona_res.body()).at("persona_id")))
                              .value();
        REQUIRE_FALSE(created_persona.is_nil());
        REQUIRE(poll_until([&] {
            return http_call(*port, http::verb::get,
                             "/v1/personas/" + created_persona.str(), {}, auth)
                       .result_int() == 200;
        }));
        // A session created after the journal owner is live commits genesis through the
        // writer lane and becomes resident without a process restart.
        const auto created = http_call(
            *port, http::verb::post, "/v1/sessions",
            bj::serialize(bj::object{
                {"canon", "dynamic room"},
                {"canon_lock", true},
                {"members", bj::array{
                     bj::object{{"principal_id", root.str()}, {"role", "owner"}},
                     bj::object{{"principal_id", created_persona.str()}, {"role", "member"}}}}}),
            auth);
        REQUIRE(created.result_int() == 202);
        created_sid = SessionId::from_string(
                          bj::value_to<std::string>(bj::parse(created.body()).at("session_id")))
                          .value();
        REQUIRE_FALSE(created_sid.is_nil());
        const auto created_path = "/v1/sessions/" + created_sid.str();
        REQUIRE(poll_until([&] {
            const auto res = http_call(*port, http::verb::post, created_path + "/messages",
                                       R"({"text":"dynamic room"})", dynamic_headers);
            if (res.result_int() != 202) return false;
            created_cmd = bj::value_to<std::string>(bj::parse(res.body()).at("command_id"));
            return true;
        }));
        REQUIRE(poll_until([&] {
            const auto res = http_call(*port, http::verb::get, "/v1/commands/" + created_cmd, {}, auth);
            if (res.result_int() != 200) return false;
            const auto value = bj::parse(res.body());
            if (bj::value_to<std::string>(value.at("state")) != "committed") return false;
            created_seq = bj::value_to<uint64_t>(value.at("result_events").at(0).at("seq"));
            return true;
        }));
        {
            const auto res = http_call(*port, http::verb::get, created_path + "/messages", {}, auth);
            REQUIRE(res.result_int() == 200);
            const auto parsed = bj::parse(res.body());
            const auto& rows = parsed.at("messages").as_array();
            REQUIRE(rows.size() == 1);
            CHECK(bj::value_to<std::string>(rows[0].at("text")) == "dynamic room");
            CHECK(bj::value_to<uint64_t>(rows[0].at("seq")) == created_seq);
        }
        // Leave real process-stream segments alongside the WAL; they must not block reopen.
        REQUIRE(http_call(*port, http::verb::patch, "/v1/config", R"({"deadline_ms":7000})", auth).result_int() == 200);
        for (std::size_t i = 0; i < ids.size(); ++i) {
            const auto post = http_call(*port, http::verb::post, path(i) + "/messages",
                                        bj::serialize(bj::object{{"text", texts[i]}}), strict);
            REQUIRE(post.result_int() == 202);
            commands[i] = bj::value_to<std::string>(bj::parse(post.body()).at("command_id"));
        }
        CHECK(commands[0] != commands[1]);
        for (std::size_t i = 0; i < ids.size(); ++i) {
            REQUIRE(poll_until([&] { return lookup(*port, i).at("state") == "committed"; }));
            const auto receipt = lookup(*port, i);
            REQUIRE(receipt.at("durable").as_bool());
            const auto& events = receipt.at("result_events").as_array();
            REQUIRE(events.size() == 1);
            CHECK(events[0].at("type") == "message.appended");
            seqs[i] = bj::value_to<uint64_t>(events[0].at("seq"));
            check_history(*port, i);
        }
        CHECK(http_call(*port, http::verb::post, path(0) + "/director",
                        R"({"op":"pause","mode":"autonomy"})", auth).result_int() == 202);
        s.stop();
    }
    REQUIRE(std::filesystem::is_regular_file(wal));
    REQUIRE_FALSE(std::filesystem::is_empty(cfg.store_root / "process"));
    const auto wal_size = std::filesystem::file_size(wal);
    for (const auto id : ids) CHECK_FALSE(std::filesystem::exists(cfg.store_root / id.str()));

    auto disabled = cfg;
    disabled.shared_session_journal = false;
    const auto refused = api::Server::create(disabled);
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().code == "api:shared-session-journal-present");
    CHECK(std::filesystem::file_size(wal) == wal_size);

    {
        auto server = api::Server::create(cfg);
        REQUIRE(server.has_value());
        auto& s = **server;
        bootstrap(s, true);
        const auto port = s.start();
        REQUIRE(port.has_value());
        for (std::size_t i = 0; i < ids.size(); ++i) {
            const auto receipt = lookup(*port, i);
            REQUIRE(receipt.at("state") == "committed");
            CHECK(receipt.at("durable").as_bool());
            CHECK(bj::value_to<uint64_t>(receipt.at("result_events").at(0).at("seq")) == seqs[i]);
            check_history(*port, i);
        }
        // Startup discovery rebuilt the dynamically created session from its genesis
        // and exposed the same reader, receipt and history after the restart.
        const auto persona = http_call(*port, http::verb::get,
                                       "/v1/personas/" + created_persona.str(), {}, auth);
        REQUIRE(persona.result_int() == 200);
        CHECK(bj::value_to<std::string>(bj::parse(persona.body()).at("name")) == "Dynamic Persona");
        const auto discovered = http_call(*port, http::verb::get,
                                          "/v1/sessions/" + created_sid.str(), {}, auth);
        REQUIRE(discovered.result_int() == 200);
        CHECK(bj::value_to<bool>(bj::parse(discovered.body()).at("canon_lock")));
        const auto all_sessions = http_call(*port, http::verb::get, "/v1/me/sessions", {}, auth);
        REQUIRE(all_sessions.result_int() == 200);
        CHECK(bj::parse(all_sessions.body()).at("sessions").as_array().size() == 3);
        const auto dynamic_receipt =
            http_call(*port, http::verb::get, "/v1/commands/" + created_cmd, {}, auth);
        REQUIRE(dynamic_receipt.result_int() == 200);
        {
            const auto value = bj::parse(dynamic_receipt.body());
            CHECK(bj::value_to<std::string>(value.at("state")) == "committed");
            CHECK(bj::value_to<uint64_t>(value.at("result_events").at(0).at("seq")) == created_seq);
        }
        {
            const auto res = http_call(*port, http::verb::get,
                                       "/v1/sessions/" + created_sid.str() + "/messages", {}, auth);
            REQUIRE(res.result_int() == 200);
            const auto parsed = bj::parse(res.body());
            const auto& rows = parsed.at("messages").as_array();
            REQUIRE(rows.size() == 1);
            CHECK(bj::value_to<std::string>(rows[0].at("text")) == "dynamic room");
            CHECK(bj::value_to<uint64_t>(rows[0].at("seq")) == created_seq);
        }
        WsClient ws;
        ws.connect(*port, "root");
        const auto stream = "session:" + ids[1].str();
        ws.send(bj::serialize(bj::object{{"op", "subscribe"}, {"streams", bj::array{stream}}}));
        const auto event = bj::parse(ws.read_frame());
        CHECK(event.at("op") == "event");
        CHECK(bj::value_to<std::string>(event.at("stream")) == stream);
        CHECK(bj::value_to<std::string>(event.at("text")) == texts[1]);
        const auto sync = bj::parse(ws.read_frame());
        CHECK(sync.at("op") == "sync");
        s.stop();
    }
    for (const auto id : ids) CHECK_FALSE(std::filesystem::exists(cfg.store_root / id.str()));
    CHECK_FALSE(std::filesystem::exists(cfg.store_root / created_sid.str()));

    auto legacy = disabled;
    legacy.store_root = dir / "legacy-seg";
    legacy.snapshot_root = dir / "legacy-snap";
    {
        auto server = api::Server::create(legacy);
        REQUIRE(server.has_value());
        bootstrap(**server, false);
        REQUIRE((*server)->start().has_value());
        (*server)->stop();
    }
    REQUIRE_FALSE(std::filesystem::is_empty(legacy.store_root / ids[0].str()));
    legacy.shared_session_journal = true;
    const auto refused_legacy = api::Server::create(legacy);
    REQUIRE_FALSE(refused_legacy.has_value());
    CHECK(refused_legacy.error().code == "api:session-storage");
    CHECK_FALSE(std::filesystem::exists(legacy.store_root / "session.wal"));

    auto orphan = cfg;
    orphan.store_root = dir / "new-seg";
    orphan.snapshot_root = legacy.snapshot_root;
    std::filesystem::create_directories(orphan.snapshot_root / ids[0].str());
    REQUIRE_FALSE(api::Server::create(orphan).has_value());
    CHECK_FALSE(std::filesystem::exists(orphan.store_root));

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

// 共享日志模式的能力边界（P1-8）：fork/discard/lineage、migrate/handoff、
// 导演面 step/inject/rollback/recall 以及 tier/replica 读写面必须显式 412 + error.code，
// 不能静默 404 或返回 200 空操作；tier/replica/handoff 配置在 create 阶段拒绝；
// 白名单内的在线建流、元数据/成员读面、messages 与 pause/resume 保持可用。
TEST_CASE("共享日志模式：不支持能力显式 412", "[golden][api][shared][route-guard]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-api-shared-route-guard-" + UlidFactory{}.next().str());
    const auto root = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    const auto persona = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FBW");
    const std::vector<std::pair<std::string, std::string>> auth{
        {"Authorization", "Bearer root"}};

    api::ServerConfig cfg;
    cfg.store_root = dir / "seg";
    cfg.snapshot_root = dir / "snap";
    cfg.shared_session_journal = true;
    cfg.durable_message_receipts = true;
    cfg.platform_owner = root;
    cfg.tick_period_ms = 20;
    cfg.snapshot_period_ms = 0;

    // create 阶段就拒绝 tier/replica/handoff：不支持的能力不能先装配再半可用。
    {
        auto tier = cfg;
        tier.tier_dir = dir / "tier";
        const auto refused = api::Server::create(tier);
        REQUIRE_FALSE(refused.has_value());
        CHECK(refused.error().code == "api:shared-session-config");
    }
    {
        auto replica = cfg;
        replica.replica_peer_node = "peer";
        const auto refused = api::Server::create(replica);
        REQUIRE_FALSE(refused.has_value());
        CHECK(refused.error().code == "api:shared-session-config");
    }
    {
        auto handoff = cfg;
        handoff.handoff_peer_node = "peer";
        const auto refused = api::Server::create(handoff);
        REQUIRE_FALSE(refused.has_value());
        CHECK(refused.error().code == "api:shared-session-config");
    }

    auto server = api::Server::create(cfg);
    REQUIRE(server.has_value());
    auto& s = **server;
    const auto ensure = [&](const domain::PrincipalId who, const bool is_persona) {
        if (s.registry().principal(who) != nullptr) return;
        domain::Principal p;
        p.id = who;
        p.owner = is_persona ? root : who;
        if (is_persona) p.kind = domain::PrincipalKind::Persona;
        REQUIRE(s.registry().add_principal(p).has_value());
    };
    ensure(root, false);
    ensure(persona, true);
    s.identity_shard().publish_now();
    s.auth().register_token("root", root);

    const auto port = s.start();
    REQUIRE(port.has_value());

    // 在线建会话在共享模式仍可用（身份 mutation + writer 车道）。
    const auto created = http_call(
        *port, http::verb::post, "/v1/sessions",
        bj::serialize(bj::object{
            {"canon", "shared route guard room"},
            {"members", bj::array{
                 bj::object{{"principal_id", root.str()}, {"role", "owner"}},
                 bj::object{{"principal_id", persona.str()}, {"role", "member"}}}}}),
        auth);
    REQUIRE(created.result_int() == 202);
    const auto created_value = bj::parse(created.body());
    const auto sid = SessionId::from_string(
        bj::value_to<std::string>(created_value.at("session_id")));
    REQUIRE(sid.has_value());
    const auto path = "/v1/sessions/" + sid->str();
    REQUIRE(poll_until([&] {
        return http_call(*port, http::verb::get, path, {}, auth).result_int() == 200;
    }));

    const auto expect_412 = [&](const http::verb method, const std::string& target,
                                const std::string& body,
                                const char* code = "shared_session_route_disabled") {
        const auto res = http_call(*port, method, target, body, auth);
        REQUIRE(res.result_int() == 412);
        const auto value = bj::parse(res.body());
        CHECK(bj::value_to<std::string>(value.at("error").at("code")) == code);
    };

    // 谱系面：fork / discard / lineage 全部显式 412（含 DELETE 写法）。
    expect_412(http::verb::post, path + "/fork", "{}");
    expect_412(http::verb::post, path + "/discard", "{}");
    expect_412(http::verb::delete_, path + "/fork", "");
    expect_412(http::verb::get, path + "/lineage", "");
    // 迁移 / 跨节点交接。
    expect_412(http::verb::post, path + "/migrate", "{}");
    expect_412(http::verb::post, path + "/handoff", "{}");
    // 导演面只保留 pause/resume；其余 op 在入队前拒绝。
    expect_412(http::verb::post, path + "/director", R"({"op":"step","n":1})");
    expect_412(http::verb::post, path + "/director", R"({"op":"inject","text":"x"})");
    expect_412(http::verb::post, path + "/director", R"({"op":"rollback","to_seq":0})");
    expect_412(http::verb::post, path + "/director", R"({"op":"recall","seq":0})");
    // 共享模式要求持久回执头：缺头是显式 412，不是静默降级。
    expect_412(http::verb::post, path + "/messages", R"({"text":"x"})",
               "durable_receipt_required");

    // 白名单内的能力必须确实可用。
    CHECK(http_call(*port, http::verb::get, path, {}, auth).result_int() == 200);
    REQUIRE(poll_until([&] {
        return http_call(*port, http::verb::get, path + "/members", {}, auth).result_int() == 200;
    }));
    REQUIRE(poll_until([&] {
        return http_call(*port, http::verb::post, path + "/director",
                         R"({"op":"pause","mode":"autonomy"})", auth).result_int() == 202;
    }));
    REQUIRE(poll_until([&] {
        return http_call(*port, http::verb::post, path + "/director",
                         R"({"op":"resume"})", auth).result_int() == 202;
    }));

    auto durable_auth = auth;
    durable_auth.emplace_back("X-OLY-Durable-Receipt", "1");
    durable_auth.emplace_back("Idempotency-Key", "route-guard-1");
    std::string command;
    REQUIRE(poll_until([&] {
        const auto res = http_call(*port, http::verb::post, path + "/messages",
                                   R"({"text":"guard"})", durable_auth);
        if (res.result_int() != 202) return false;
        const auto value = bj::parse(res.body());
        command = bj::value_to<std::string>(value.at("command_id"));
        return true;
    }));
    REQUIRE(poll_until([&] {
        const auto lookup = http_call(*port, http::verb::get, "/v1/commands/" + command, {},
                                      auth);
        if (lookup.result_int() != 200) return false;
        return bj::value_to<std::string>(bj::parse(lookup.body()).at("state")) == "committed";
    }));
    const auto history = http_call(*port, http::verb::get, path + "/messages", {}, auth);
    REQUIRE(history.result_int() == 200);
    CHECK(bj::parse(history.body()).at("messages").as_array().size() == 1);

    // tier/replica 在共享模式下没有可用能力：读面与写面都必须显式 412，
    // 不能以 200 {"enabled":false} 或 200 {"sent":0} 造出半可用读面。
    expect_412(http::verb::get, "/v1/tier/status", "");
    expect_412(http::verb::get, "/v1/replica/status", "");
    expect_412(http::verb::post, "/v1/replica/sync", "");

    s.stop();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

// 共享日志自治：驱动工厂在会话激活时装配（启动 open_session / 在线建流恢复），
// 不再需要段模式的引导期 attach。暂停/恢复仍走共享路由白名单。
TEST_CASE("共享日志自治：启动发现与在线建流都装配决策驱动",
          "[golden][api][shared][autonomy]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-api-shared-autonomy-" + UlidFactory{}.next().str());
    const auto root = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    const auto persona = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FBW");
    const auto sid = SessionId::from_bytes(UlidFactory{}.next().bytes());
    SessionId online{};
    const std::string line = "（共享自治）灯还亮着。";
    const std::vector<std::pair<std::string, std::string>> auth{
        {"Authorization", "Bearer root"}};

    api::ServerConfig cfg;
    cfg.store_root = dir / "seg";
    cfg.snapshot_root = dir / "snap";
    cfg.shared_session_journal = true;
    cfg.durable_message_receipts = true;
    cfg.platform_owner = root;
    cfg.tick_period_ms = 20;
    cfg.snapshot_period_ms = 0;

    const auto count_line = [&](const uint16_t port, const SessionId& id) {
        const auto res = http_call(port, http::verb::get,
                                   "/v1/sessions/" + id.str() + "/messages", {}, auth);
        if (res.result_int() != 200) return std::size_t{0};
        // 解析结果必须落到具名值：直接绑临时 value 的子对象会在分号处悬垂。
        const auto value = bj::parse(res.body());
        const auto& rows = value.at("messages").as_array();
        std::size_t n = 0;
        for (const auto& row : rows) {
            if (bj::value_to<std::string>(row.at("text")) == line) ++n;
        }
        return n;
    };

    const auto bootstrap = [&](api::Server& s) {
        const auto ensure = [&](const domain::PrincipalId who, const bool is_persona) {
            if (s.registry().principal(who) != nullptr) return;
            domain::Principal p;
            p.id = who;
            p.owner = who;
            if (is_persona) {
                p.kind = domain::PrincipalKind::Persona;
                p.owner = root;
            }
            REQUIRE(s.registry().add_principal(p).has_value());
        };
        ensure(root, false);
        ensure(persona, true);
        if (s.registry().session(sid) == nullptr) {
            domain::Session sess;
            sess.id = sid;
            sess.owner = root;
            sess.members.push_back({root, domain::SessionRole::Owner, 0});
            sess.members.push_back({persona, domain::SessionRole::Member, 0});
            REQUIRE(s.registry().create_session(sess).has_value());
        }
        s.allow(sid, root);
        s.identity_shard().publish_now();
        s.auth().register_token("root", root);
        // 必须在 bootstrap_host() 之前注入：Host 构造时把工厂分发给各分片。
        s.set_autonomy_factory([persona, line](const SessionId, const domain::PrincipalId p)
                                   -> std::unique_ptr<session::AutonomyDriver> {
            if (p != persona) return nullptr;
            return std::make_unique<session::ScriptedDriver>(
                std::vector<std::string>{line, line, line, line}, 10, 0);
        });
        auto& host = s.bootstrap_host();
        const auto opened = host.open_session(sid, 0);
        if (!opened) {
            FAIL_CHECK("open_session failed: " << opened.error().code << " / "
                                               << opened.error().message);
        }
        REQUIRE(opened.has_value());
    };

    std::size_t sid_before = 0;
    std::size_t online_before = 0;
    {
        auto server = api::Server::create(cfg);
        REQUIRE(server.has_value());
        auto& s = **server;
        bootstrap(s);
        const auto port = s.start();
        REQUIRE(port.has_value());
        // 预装会话：open_session 装配的驱动在 owner 开拍后产出自治消息。
        REQUIRE(poll_until([&] { return count_line(*port, sid) >= 1; }));

        // 在线建流：genesis 经 writer 提交后激活 runtime，驱动随激活装配。
        const auto created = http_call(
            *port, http::verb::post, "/v1/sessions",
            bj::serialize(bj::object{
                {"canon", "online autonomy room"},
                {"members", bj::array{
                     bj::object{{"principal_id", root.str()}, {"role", "owner"}},
                     bj::object{{"principal_id", persona.str()}, {"role", "member"}}}}}),
            auth);
        REQUIRE(created.result_int() == 202);
        online = SessionId::from_string(
                     bj::value_to<std::string>(bj::parse(created.body()).at("session_id")))
                     .value();
        REQUIRE_FALSE(online.is_nil());
        REQUIRE(poll_until([&] { return count_line(*port, online) >= 1; }));

        // 共享路由只保留 pause/resume：暂停后轮式摘除，不再产出自治消息。
        CHECK(http_call(*port, http::verb::post, "/v1/sessions/" + online.str() + "/director",
                        R"({"op":"pause","mode":"autonomy"})", auth).result_int() == 202);
        const auto paused_count = count_line(*port, online);
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        CHECK(count_line(*port, online) == paused_count);
        CHECK(http_call(*port, http::verb::post, "/v1/sessions/" + online.str() + "/director",
                        R"({"op":"resume"})", auth).result_int() == 202);
        REQUIRE(poll_until([&] { return count_line(*port, online) > paused_count; }));

        sid_before = count_line(*port, sid);
        online_before = count_line(*port, online);
        s.stop();
    }

    {
        auto server = api::Server::create(cfg);
        REQUIRE(server.has_value());
        auto& s = **server;
        bootstrap(s);
        const auto port = s.start();
        REQUIRE(port.has_value());
        // 重启：预装会话由 open_session 恢复并重新挂驱动；在线会话由 WAL 发现恢复。
        REQUIRE(poll_until([&] { return count_line(*port, sid) > sid_before; }));
        REQUIRE(poll_until([&] { return count_line(*port, online) > online_before; }));
        s.stop();
    }

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

// 共享日志滚段：小段容量下跨段历史、manifest 与重启恢复。
TEST_CASE("共享日志滚段：跨段历史与重启恢复", "[golden][api][shared][rollover]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-api-shared-rollover-" + UlidFactory{}.next().str());
    const auto root = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    const auto persona = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FBW");
    const auto sid = SessionId::from_bytes(UlidFactory{}.next().bytes());
    const std::vector<std::pair<std::string, std::string>> auth{
        {"Authorization", "Bearer root"}};
    constexpr std::size_t kMessages = 12;
    const std::string base_text(300, 'x');
    std::array<std::string, kMessages> commands;
    std::array<std::string, kMessages> texts;
    for (std::size_t i = 0; i < kMessages; ++i) texts[i] = base_text + std::to_string(i);

    api::ServerConfig cfg;
    cfg.store_root = dir / "seg";
    cfg.snapshot_root = dir / "snap";
    cfg.shared_session_journal = true;
    cfg.durable_message_receipts = true;
    cfg.platform_owner = root;
    cfg.tick_period_ms = 1000;
    cfg.snapshot_period_ms = 0;
    // Small but valid bounds: a group is ~0.5 KiB, so three groups fit one segment.
    cfg.shared_journal_max_file_bytes = 2048;
    cfg.shared_journal_max_group_bytes = 1024;
    cfg.shared_journal_max_segments = 8;
    const auto path = "/v1/sessions/" + sid.str();

    const auto bootstrap = [&](api::Server& s) {
        const auto ensure = [&](const domain::PrincipalId who, const bool is_persona) {
            if (s.registry().principal(who) != nullptr) return;
            domain::Principal p;
            p.id = who;
            p.owner = who;
            if (is_persona) {
                p.kind = domain::PrincipalKind::Persona;
                p.owner = root;
            }
            REQUIRE(s.registry().add_principal(p).has_value());
        };
        ensure(root, false);
        ensure(persona, true);
        if (s.registry().session(sid) == nullptr) {
            domain::Session sess;
            sess.id = sid;
            sess.owner = root;
            sess.members.push_back({root, domain::SessionRole::Owner, 0});
            sess.members.push_back({persona, domain::SessionRole::Member, 0});
            REQUIRE(s.registry().create_session(sess).has_value());
        }
        s.allow(sid, root);
        s.identity_shard().publish_now();
        s.auth().register_token("root", root);
        s.auth().register_token("member", persona);
        const auto opened = s.bootstrap_host().open_session(sid, 0);
        if (!opened) {
            FAIL_CHECK("open_session failed: " << opened.error().code << " / "
                                               << opened.error().message);
        }
        REQUIRE(opened.has_value());
    };

    const auto check_history = [&](const uint16_t port) {
        const auto res = http_call(port, http::verb::get, path + "/messages", {}, auth);
        REQUIRE(res.result_int() == 200);
        const auto value = bj::parse(res.body());
        const auto& rows = value.at("messages").as_array();
        REQUIRE(rows.size() == kMessages);
        // Strict history is newest-first (the REST contract's tail order).
        for (std::size_t i = 0; i < kMessages; ++i) {
            CHECK(bj::value_to<std::string>(rows[i].at("text")) ==
                  texts[kMessages - 1 - i]);
        }
    };

    {
        auto server = api::Server::create(cfg);
        REQUIRE(server.has_value());
        auto& s = **server;
        bootstrap(s);
        const auto port = s.start();
        REQUIRE(port.has_value());
        for (std::size_t i = 0; i < kMessages; ++i) {
            auto headers = auth;
            headers.emplace_back("X-OLY-Durable-Receipt", "1");
            headers.emplace_back("Idempotency-Key", "rollover-" + std::to_string(i));
            const auto res = http_call(*port, http::verb::post, path + "/messages",
                                       bj::serialize(bj::object{{"text", texts[i]}}), headers);
            REQUIRE(res.result_int() == 202);
            commands[i] = bj::value_to<std::string>(
                bj::parse(res.body()).at("command_id"));
            // One message per drain keeps the batch inside the small group bound
            // and makes segment boundaries deterministic.
            REQUIRE(poll_until([&] {
                const auto lookup = http_call(*port, http::verb::get,
                                              "/v1/commands/" + commands[i], {}, auth);
                if (lookup.result_int() != 200) return false;
                return bj::value_to<std::string>(bj::parse(lookup.body()).at("state")) ==
                       "committed";
            }));
        }
        check_history(*port);
        {
            const auto status = http_call(*port, http::verb::get,
                                          "/v1/shared-journal/status", {}, auth);
            REQUIRE(status.result_int() == 200);
            const auto value = bj::parse(status.body());
            CHECK(value.at("enabled").as_bool());
            CHECK(bj::value_to<uint64_t>(value.at("max_file_bytes")) ==
                  cfg.shared_journal_max_file_bytes);
            CHECK(bj::value_to<uint64_t>(value.at("max_group_bytes")) ==
                  cfg.shared_journal_max_group_bytes);
            CHECK(bj::value_to<uint64_t>(value.at("max_segments")) ==
                  cfg.shared_journal_max_segments);
            const auto segments = bj::value_to<uint64_t>(value.at("segments"));
            CHECK(segments >= 2);
            CHECK(bj::value_to<uint64_t>(value.at("active_segment")) + 1 == segments);
            CHECK(bj::value_to<uint64_t>(value.at("total_bytes")) > 0);
            CHECK(bj::value_to<uint64_t>(value.at("capacity_bytes")) ==
                  cfg.shared_journal_max_file_bytes * cfg.shared_journal_max_segments);
            CHECK(value.as_object().contains("resident_sessions"));
            CHECK(bj::value_to<uint64_t>(value.at("resident_sessions")) >= 1);
            CHECK(bj::value_to<uint64_t>(value.at("resident_limit_per_shard")) ==
                  cfg.max_resident_sessions);
            CHECK(bj::value_to<uint64_t>(value.at("shards")) == cfg.session_loops);
            CHECK(value.as_object().contains("activation_backlog"));
            CHECK(value.as_object().contains("activatable_sessions"));
        }
        {
            const std::vector<std::pair<std::string, std::string>> member_auth{
                {"Authorization", "Bearer member"}};
            const auto denied = http_call(*port, http::verb::get,
                                          "/v1/shared-journal/status", {}, member_auth);
            CHECK(denied.result_int() == 403);
        }
        {
            // Shared mode keeps only metadata reads, messages, pause/resume and create.
            const auto route_status = [&](const http::verb method, const std::string& target,
                                          const std::string& body = {}) {
                return http_call(*port, method, target, body, auth).result_int();
            };
            CHECK(route_status(http::verb::post, path + "/fork") == 412);
            CHECK(route_status(http::verb::post, path + ":archive") == 412);
            CHECK(route_status(http::verb::post, path + "/migrate") == 412);
            CHECK(route_status(http::verb::get, path + "/lineage") == 412);
            CHECK(route_status(http::verb::post, path + "/director",
                               bj::serialize(bj::object{{"op", "inject"}, {"text", "x"}})) == 412);
        }
        CHECK(std::filesystem::is_regular_file(cfg.store_root / "session.wal.manifest"));
        CHECK(std::filesystem::is_regular_file(cfg.store_root / "session.wal.000001"));
        s.stop();
    }

    {
        auto server = api::Server::create(cfg);
        REQUIRE(server.has_value());
        auto& s = **server;
        bootstrap(s);
        const auto port = s.start();
        REQUIRE(port.has_value());
        check_history(*port);
        for (std::size_t i = 0; i < kMessages; ++i) {
            const auto res = http_call(*port, http::verb::get, "/v1/commands/" + commands[i],
                                       {}, auth);
            REQUIRE(res.result_int() == 200);
            CHECK(bj::value_to<std::string>(bj::parse(res.body()).at("state")) == "committed");
        }
        s.stop();
    }

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_CASE("共享日志容量耗尽：停写、状态读面与扩容重启", "[golden][api][shared][capacity]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-api-shared-capacity-" + UlidFactory{}.next().str());
    const auto root = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    const auto persona = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FBW");
    const auto sid = SessionId::from_bytes(UlidFactory{}.next().bytes());
    const std::vector<std::pair<std::string, std::string>> auth{
        {"Authorization", "Bearer root"}};
    const std::string base_text(300, 'c');
    const auto path = "/v1/sessions/" + sid.str();

    api::ServerConfig cfg;
    cfg.store_root = dir / "seg";
    cfg.snapshot_root = dir / "snap";
    cfg.shared_session_journal = true;
    cfg.durable_message_receipts = true;
    cfg.platform_owner = root;
    cfg.tick_period_ms = 1000;
    cfg.snapshot_period_ms = 0;
    cfg.shared_journal_max_file_bytes = 2048;
    cfg.shared_journal_max_group_bytes = 1024;
    cfg.shared_journal_max_segments = 2;

    const auto bootstrap = [&](api::Server& s) {
        const auto ensure = [&](const domain::PrincipalId who, const bool is_persona) {
            if (s.registry().principal(who) != nullptr) return;
            domain::Principal p;
            p.id = who;
            p.owner = who;
            if (is_persona) {
                p.kind = domain::PrincipalKind::Persona;
                p.owner = root;
            }
            REQUIRE(s.registry().add_principal(p).has_value());
        };
        ensure(root, false);
        ensure(persona, true);
        if (s.registry().session(sid) == nullptr) {
            domain::Session sess;
            sess.id = sid;
            sess.owner = root;
            sess.members.push_back({root, domain::SessionRole::Owner, 0});
            sess.members.push_back({persona, domain::SessionRole::Member, 0});
            REQUIRE(s.registry().create_session(sess).has_value());
        }
        s.allow(sid, root);
        s.identity_shard().publish_now();
        s.auth().register_token("root", root);
        const auto opened = s.bootstrap_host().open_session(sid, 0);
        if (!opened) {
            FAIL_CHECK("open_session failed: " << opened.error().code << " / "
                                               << opened.error().message);
        }
        REQUIRE(opened.has_value());
    };

    const auto post_and_wait = [&](const uint16_t port, const std::string& text,
                                   const std::string& key) {
        auto headers = auth;
        headers.emplace_back("X-OLY-Durable-Receipt", "1");
        headers.emplace_back("Idempotency-Key", key);
        const auto res = http_call(port, http::verb::post, path + "/messages",
                                   bj::serialize(bj::object{{"text", text}}), headers);
        REQUIRE(res.result_int() == 202);
        const auto cid = bj::value_to<std::string>(bj::parse(res.body()).at("command_id"));
        return poll_until([&] {
            const auto lookup = http_call(port, http::verb::get, "/v1/commands/" + cid, {}, auth);
            if (lookup.result_int() != 200) return false;
            return bj::value_to<std::string>(bj::parse(lookup.body()).at("state")) ==
                   "committed";
        });
    };

    std::size_t committed = 0;
    {
        auto server = api::Server::create(cfg);
        REQUIRE(server.has_value());
        auto& s = **server;
        bootstrap(s);
        const auto port = s.start();
        REQUIRE(port.has_value());
        constexpr std::size_t kAttempts = 24;
        for (; committed < kAttempts; ++committed) {
            if (!post_and_wait(*port, base_text + std::to_string(committed),
                               "capacity-" + std::to_string(committed))) {
                break;
            }
        }
        CHECK(committed > 0);
        CHECK(committed < kAttempts);
        const auto status = http_call(*port, http::verb::get,
                                      "/v1/shared-journal/status", {}, auth);
        REQUIRE(status.result_int() == 200);
        const auto value = bj::parse(status.body());
        CHECK(bj::value_to<uint64_t>(value.at("segments")) ==
              cfg.shared_journal_max_segments);
        CHECK(bj::value_to<uint64_t>(value.at("active_segment")) + 1 ==
              cfg.shared_journal_max_segments);
        CHECK(bj::value_to<uint64_t>(value.at("total_bytes")) <=
              bj::value_to<uint64_t>(value.at("capacity_bytes")));
        // The failed batch never publishes; already confirmed history stays readable.
        const auto history = http_call(*port, http::verb::get, path + "/messages", {}, auth);
        REQUIRE(history.result_int() == 200);
        CHECK(bj::parse(history.body()).at("messages").as_array().size() == committed);
        s.stop();
    }

    // Raising the segment bound is the offline recovery path: the journal opens the
    // existing prefix and rolls the next group into a fresh segment.
    cfg.shared_journal_max_segments = 4;
    {
        auto server = api::Server::create(cfg);
        REQUIRE(server.has_value());
        auto& s = **server;
        bootstrap(s);
        const auto port = s.start();
        REQUIRE(port.has_value());
        const auto status = http_call(*port, http::verb::get,
                                      "/v1/shared-journal/status", {}, auth);
        REQUIRE(status.result_int() == 200);
        const auto value = bj::parse(status.body());
        CHECK(bj::value_to<uint64_t>(value.at("max_segments")) == 4);
        CHECK(bj::value_to<uint64_t>(value.at("capacity_bytes")) ==
              cfg.shared_journal_max_file_bytes * 4);
        REQUIRE(post_and_wait(*port, base_text + "after-expand", "capacity-after-expand"));
        const auto after = http_call(*port, http::verb::get,
                                     "/v1/shared-journal/status", {}, auth);
        REQUIRE(after.result_int() == 200);
        const auto after_value = bj::parse(after.body());
        CHECK(bj::value_to<uint64_t>(after_value.at("segments")) >= 3);
        const auto history = http_call(*port, http::verb::get, path + "/messages", {}, auth);
        REQUIRE(history.result_int() == 200);
        const auto history_value = bj::parse(history.body());
        const auto& rows = history_value.at("messages").as_array();
        REQUIRE(rows.size() == committed + 1);
        CHECK(bj::value_to<std::string>(rows[0].at("text")) == base_text + "after-expand");
        s.stop();
    }

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_CASE("共享日志归档：启动归档、重启读回与 live 清理", "[golden][api][shared][archive]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-api-shared-archive-" + UlidFactory{}.next().str());
    const auto root = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    const auto persona = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FBW");
    const auto sid = SessionId::from_bytes(UlidFactory{}.next().bytes());
    const std::vector<std::pair<std::string, std::string>> auth{
        {"Authorization", "Bearer root"}};
    constexpr std::size_t kMessages = 20;
    const std::string base_text(300, 'a');
    std::array<std::string, kMessages> texts;
    for (std::size_t i = 0; i < kMessages; ++i) texts[i] = base_text + std::to_string(i);
    const auto path = "/v1/sessions/" + sid.str();

    api::ServerConfig cfg;
    cfg.store_root = dir / "seg";
    cfg.snapshot_root = dir / "snap";
    cfg.shared_session_journal = true;
    cfg.durable_message_receipts = true;
    cfg.platform_owner = root;
    cfg.tick_period_ms = 1000;
    cfg.snapshot_period_ms = 0;
    cfg.shared_journal_max_file_bytes = 2048;
    cfg.shared_journal_max_group_bytes = 1024;
    cfg.shared_journal_max_segments = 8;
    cfg.shared_journal_archive_root = dir / "archive";
    cfg.shared_journal_retain_segments = 1;

    const auto bootstrap = [&](api::Server& s) {
        const auto ensure = [&](const domain::PrincipalId who, const bool is_persona) {
            if (s.registry().principal(who) != nullptr) return;
            domain::Principal p;
            p.id = who;
            p.owner = who;
            if (is_persona) {
                p.kind = domain::PrincipalKind::Persona;
                p.owner = root;
            }
            REQUIRE(s.registry().add_principal(p).has_value());
        };
        ensure(root, false);
        ensure(persona, true);
        if (s.registry().session(sid) == nullptr) {
            domain::Session sess;
            sess.id = sid;
            sess.owner = root;
            sess.members.push_back({root, domain::SessionRole::Owner, 0});
            sess.members.push_back({persona, domain::SessionRole::Member, 0});
            REQUIRE(s.registry().create_session(sess).has_value());
        }
        s.allow(sid, root);
        s.identity_shard().publish_now();
        s.auth().register_token("root", root);
        const auto opened = s.bootstrap_host().open_session(sid, 0);
        if (!opened) {
            FAIL_CHECK("open_session failed: " << opened.error().code << " / "
                                               << opened.error().message);
        }
        REQUIRE(opened.has_value());
    };

    const auto check_history = [&](const uint16_t port) {
        const auto res = http_call(port, http::verb::get, path + "/messages", {}, auth);
        REQUIRE(res.result_int() == 200);
        const auto value = bj::parse(res.body());
        CHECK(value.at("messages").as_array().size() == kMessages);
    };

    {
        auto server = api::Server::create(cfg);
        REQUIRE(server.has_value());
        auto& s = **server;
        bootstrap(s);
        const auto port = s.start();
        REQUIRE(port.has_value());
        for (std::size_t i = 0; i < kMessages; ++i) {
            auto headers = auth;
            headers.emplace_back("X-OLY-Durable-Receipt", "1");
            headers.emplace_back("Idempotency-Key", "archive-" + std::to_string(i));
            const auto res = http_call(*port, http::verb::post, path + "/messages",
                                       bj::serialize(bj::object{{"text", texts[i]}}), headers);
            REQUIRE(res.result_int() == 202);
            const auto cid = bj::value_to<std::string>(bj::parse(res.body()).at("command_id"));
            REQUIRE(poll_until([&] {
                const auto lookup = http_call(*port, http::verb::get,
                                              "/v1/commands/" + cid, {}, auth);
                if (lookup.result_int() != 200) return false;
                return bj::value_to<std::string>(bj::parse(lookup.body()).at("state")) ==
                       "committed";
            }));
        }
        check_history(*port);
        const auto status = http_call(*port, http::verb::get,
                                      "/v1/shared-journal/status", {}, auth);
        REQUIRE(status.result_int() == 200);
        const auto value = bj::parse(status.body());
        CHECK(bj::value_to<std::string>(value.at("archive_root")) ==
              cfg.shared_journal_archive_root.string());
        CHECK(bj::value_to<uint64_t>(value.at("archived_segments")) == 0);
        s.stop();
    }
    {
        auto server = api::Server::create(cfg);
        REQUIRE(server.has_value());
        auto& s = **server;
        bootstrap(s);
        const auto port = s.start();
        REQUIRE(port.has_value());
        check_history(*port);
        const auto status = http_call(*port, http::verb::get,
                                      "/v1/shared-journal/status", {}, auth);
        REQUIRE(status.result_int() == 200);
        const auto value = bj::parse(status.body());
        const auto segments = bj::value_to<uint64_t>(value.at("segments"));
        const auto live = bj::value_to<uint64_t>(value.at("live_segments"));
        const auto archived = bj::value_to<uint64_t>(value.at("archived_segments"));
        CHECK(archived > 0);
        CHECK(live + archived == segments);
        CHECK(bj::value_to<uint64_t>(value.at("live_bytes")) +
                  bj::value_to<uint64_t>(value.at("archived_bytes")) ==
              bj::value_to<uint64_t>(value.at("total_bytes")));
        CHECK(std::filesystem::is_regular_file(cfg.shared_journal_archive_root /
                                               "session.wal.000000"));
        CHECK(std::filesystem::is_regular_file(cfg.shared_journal_archive_root /
                                               "session.wal.archive"));
        s.stop();
    }
    {
        auto server = api::Server::create(cfg);
        REQUIRE(server.has_value());
        auto& s = **server;
        bootstrap(s);
        const auto port = s.start();
        REQUIRE(port.has_value());
        check_history(*port);
        // Cataloged live copies are removed on the next open; archive reads still work.
        CHECK_FALSE(std::filesystem::exists(cfg.store_root / "session.wal"));
        CHECK_FALSE(std::filesystem::exists(cfg.store_root / "session.wal.000001"));
        const auto status = http_call(*port, http::verb::get,
                                      "/v1/shared-journal/status", {}, auth);
        REQUIRE(status.result_int() == 200);
        const auto value = bj::parse(status.body());
        CHECK(bj::value_to<uint64_t>(value.at("archived_segments")) > 0);
        s.stop();
    }

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

// R9 回归：老会话重启后，REST 尾窗必须仍含历史消息。
// 未修复时 msg_tail_ 仅由启动后的 on_commit 增量构建——第一条新消息创建 key，
// 此后 REST 只读 tail，历史消息静默消失。本用例两段 Server 共用 store_root，
// 第二段 recover_session 后产生新消息，必须同时看到历史与增量。
TEST_CASE("R9：老会话重启后 REST 尾窗含历史消息", "[golden][api][r9]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-api-r9-" + UlidFactory{}.next().str());
    const auto root = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    const auto persona = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FBW");
    const auto sid = SessionId::from_bytes(UlidFactory{}.next().bytes());

    oly::api::ServerConfig cfg;
    cfg.port = 0;
    cfg.store_root = dir / "seg";
    cfg.snapshot_root = dir / "snap";
    cfg.session_loops = 1;
    cfg.tick_period_ms = 30;

    const auto bootstrap = [&](oly::api::Server& s) {
        domain::Principal r;
        r.id = r.owner = root;
        REQUIRE(s.registry().add_principal(r).has_value());
        domain::Principal a;
        a.id = persona;
        a.kind = domain::PrincipalKind::Persona;
        a.owner = root;
        REQUIRE(s.registry().add_principal(a).has_value());
        REQUIRE(s.registry()
                    .add_persona(persona, root, domain::CardBody{"苍月千鹤", "锚", ""})
                    .has_value());
        s.identity_shard().publish_now();   // D0：权威表单一写入后发布快照
        domain::Session sess;
        sess.id = sid;
        sess.owner = root;
        sess.canon = "庭院。";
        sess.members.push_back(domain::Member{root, domain::SessionRole::Owner, 0});
        sess.members.push_back(domain::Member{persona, domain::SessionRole::Member, 0});
        REQUIRE(s.registry().create_session(sess).has_value());
        s.allow(sid, root);
        s.auth().register_token("tok-root", root);
    };
    const auto post_msg = [&](const uint16_t port, const std::string& text) {
        const auto res = http_call(port, http::verb::post,
                                   "/v1/sessions/" + sid.str() + "/messages",
                                   R"({"text":")" + text + R"("})",
                                   {{"Authorization", "Bearer tok-root"}});
        REQUIRE(res.result_int() == 202);
        const auto v = bj::parse(http_body(res));
        return bj::value_to<std::string>(v.at("command_id"));
    };
    const auto accepted = [&](const uint16_t port, const std::string& cid) {
        return poll_until([&] {
            const auto r = http_call(port, http::verb::get, "/v1/commands/" + cid, {},
                                     {{"Authorization", "Bearer tok-root"}});
            return http_body(r).find("\"accepted\"") != std::string::npos;
        });
    };
    const auto messages_body = [&](const uint16_t port) {
        const auto r = http_call(port, http::verb::get,
                                 "/v1/sessions/" + sid.str() + "/messages", {},
                                 {{"Authorization", "Bearer tok-root"}});
        REQUIRE(r.result_int() == 200);
        return http_body(r);
    };

    uint16_t port1 = 0;
    {
        auto srv = oly::api::Server::create(cfg);
        REQUIRE(srv.has_value());
        auto& s = **srv;
        bootstrap(s);
        REQUIRE(s.bootstrap_host().create_session(sid, 0).has_value());
        const auto p = s.start();
        REQUIRE(p.has_value());
        port1 = *p;
        REQUIRE(accepted(port1, post_msg(port1, "历史消息R9")));
        REQUIRE(poll_until([&] { return messages_body(port1).find("历史消息R9") != std::string::npos; }));
        s.stop();
    }

    {
        auto srv = oly::api::Server::create(cfg);
        REQUIRE(srv.has_value());
        auto& s = **srv;
        bootstrap(s);
        // 关键：恢复而非新建——此时 msg_tail_ 为空，历史事件只在段文件中
        REQUIRE(s.bootstrap_host().recover_session(sid, 0).has_value());
        const auto p = s.start();
        REQUIRE(p.has_value());
        REQUIRE(accepted(*p, post_msg(*p, "新消息R9")));

        bool both = false;
        REQUIRE(poll_until([&] {
            const auto body = messages_body(*p);
            both = body.find("历史消息R9") != std::string::npos &&
                   body.find("新消息R9") != std::string::npos;
            return both;
        }));
        CHECK(both);
        s.stop();
    }
}

TEST_CASE("API e2e：记忆审阅 restore 闭环（state 三态可观测）", "[golden][api][memory]") {
    // A1 验收：REST 能调 restore；读面 state 依次 active/deleted/active。
    // 这是 B4 的运维半边——核心语义已由 test_memory_review 钉死，此处只证
    // "外部客户端能看见删除效果并把它救回来"。
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-api-review-" + UlidFactory{}.next().str());

    oly::api::ServerConfig cfg;
    cfg.port = 0;
    cfg.store_root = dir / "seg";
    cfg.snapshot_root = dir / "snap";
    cfg.session_loops = 1;
    cfg.tick_period_ms = 50;
    cfg.platform_owner = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    auto srv = oly::api::Server::create(cfg);
    REQUIRE(srv.has_value());
    auto& s = **srv;

    const auto root = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    const auto persona = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FBW");
    {
        domain::Principal r;
        r.id = r.owner = root;
        REQUIRE(s.registry().add_principal(r).has_value());
        domain::Principal a;
        a.id = persona;
        a.kind = domain::PrincipalKind::Persona;
        a.owner = root;
        REQUIRE(s.registry().add_principal(a).has_value());
        REQUIRE(s.registry()
                    .add_persona(persona, root, domain::CardBody{"苍月千鹤", "锚", ""})
                    .has_value());
        s.identity_shard().publish_now();   // D0：权威表单一写入后发布快照
    }
    auto& host = s.bootstrap_host();
    const auto sid = SessionId::from_bytes(UlidFactory{}.next().bytes());
    {
        domain::Session sess;
        sess.id = sid;
        sess.owner = root;
        sess.canon = "月下庭院。";
        sess.members.push_back(domain::Member{root, domain::SessionRole::Owner, 0});
        sess.members.push_back(domain::Member{persona, domain::SessionRole::Member, 0});
        REQUIRE(s.registry().create_session(sess).has_value());
        REQUIRE(host.create_session(sid, 0).has_value());
    }

    // 注入一条候选到跨会话共享的记忆册
    memory::LongTermEntry e;
    e.owner = root;
    e.persona = persona;
    e.session = sid;
    e.kind = memory::EntryKind::Summary;
    e.content = "青石上落了一片桂叶";
    e.importance = 0.5;
    e.source_seqs = {1};
    e.observed_seq = 1;
    e.valid = memory::TimeRange{1, ~0ull};
    REQUIRE(s.memory().submit_candidates(std::span{&e, 1}) == 1);
    s.memory().publish();
    const auto target = memory::fingerprint(e);

    s.allow(sid, root);
    s.auth().register_token("tok-root", root);
    const auto port = s.start();
    REQUIRE(port.has_value());

    const std::string base = "/v1/sessions/" + sid.str() + "/memory";
    auto post_review = [&](const std::string& op, const std::string& extra) {
        return http_call(*port, http::verb::post, base + "/reviews",
                         "{\"target\":\"" + target.str() + "\",\"op\":\"" + op + "\"" + extra +
                             "}",
                         {{"Authorization", "Bearer tok-root"}});
    };
    auto get_state = [&]() -> std::string {
        const auto res = http_call(*port, http::verb::get, base, {},
                                   {{"Authorization", "Bearer tok-root"}});
        const auto v = bj::parse(http_body(res));
        const auto& items = v.at("items").as_array();
        if (items.empty()) return "";
        return bj::value_to<std::string>(items.at(0).at("state"));
    };

    // edit：修订文本生效
    REQUIRE(post_review("edit", ",\"content\":\"青石上落了一片干枯的桂叶\"").result_int() == 202);
    REQUIRE(poll_until([&] { return get_state() == "active"; }));

    // delete：读面必须看得见（旧实现只返回 active，运营无法验证删除）
    REQUIRE(post_review("delete", "").result_int() == 202);
    REQUIRE(poll_until([&] { return get_state() == "deleted"; }));

    // restore：救回，内容仍是修订版（REST 层也走字段级折叠）
    REQUIRE(post_review("restore", "").result_int() == 202);
    REQUIRE(poll_until([&] { return get_state() == "active"; }));
    {
        const auto res = http_call(*port, http::verb::get, base, {},
                                   {{"Authorization", "Bearer tok-root"}});
        REQUIRE(http_body(res).find("青石上落了一片干枯的桂叶") != std::string::npos);
    }

    // 坏 op → 400；无 token → 401
    REQUIRE(post_review("resurrect", "").result_int() == 400);
    REQUIRE(http_call(*port, http::verb::get, base, {}, {}).result_int() == 401);

    s.stop();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_CASE("API e2e：配额水位读面（C1）——读面必须反映真实配额册", "[golden][api][quota]") {
    // C1 验收：配额能拦住请求，但"还剩多少/为什么被拦/何时恢复"必须外部可见。
    // 反向验证见下：把读面改成常数 0 → 本用例按预测变红。
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-api-quota-" + UlidFactory{}.next().str());

    // 主体窗口 100 / 长窗口（测试期内不滚动）；世界维关闭。
    quota::Limits limits;
    limits.burst = {.rate_per_s = 1e6, .burst = 1e6};
    limits.volume = {.cap = 100.0, .window_ms = 3'600'000};
    limits.world = {.cap = 0.0, .window_ms = 0};
    quota::Ledger ledger(limits);

    oly::api::ServerConfig cfg;
    cfg.port = 0;
    cfg.store_root = dir / "seg";
    cfg.snapshot_root = dir / "snap";
    cfg.session_loops = 1;
    cfg.tick_period_ms = 50;
    cfg.platform_owner = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    cfg.quota_ledger = &ledger;
    auto srv = oly::api::Server::create(cfg);
    REQUIRE(srv.has_value());
    auto& s = **srv;

    const auto root = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    {
        domain::Principal r;
        r.id = r.owner = root;
        REQUIRE(s.registry().add_principal(r).has_value());
        s.identity_shard().publish_now();   // D0：权威表单一写入后发布快照
    }
    s.auth().register_token("tok-root", root);
    const auto port = s.start();
    REQUIRE(port.has_value());

    const std::string path = "/v1/quota?principal=" + root.str();
    const auto auth = std::vector<std::pair<std::string, std::string>>{
        {"Authorization", "Bearer tok-root"}};

    const auto get_quota = [&]() {
        const auto res = http_call(*port, http::verb::get, path, {}, auth);
        REQUIRE(res.result_int() == 200);
        return bj::parse(http_body(res));
    };

    // ① 未消费：装配可见、容量正确、未受限（把"还没用过"读成"已耗尽"会误导运营）
    {
        const auto v = get_quota();
        CHECK(bj::value_to<bool>(v.at("enabled")));
        CHECK(bj::value_to<double>(v.at("volume").at("capacity")) == Catch::Approx(100.0));
        CHECK(bj::value_to<double>(v.at("volume").at("available")) == Catch::Approx(100.0));
        CHECK_FALSE(bj::value_to<bool>(v.at("volume").at("limited")));
        CHECK(bj::value_to<std::string>(v.at("degraded_reason")).empty());
        // 未指定世界键 → 世界维必须标 enabled=false（否则"满额"会被误读成"预算没花"）
        CHECK_FALSE(bj::value_to<bool>(v.at("world").at("enabled")));
    }

    // 指定世界键后才查询世界维（读面不得替调用方假设世界身份）
    {
        const auto res = http_call(*port, http::verb::get, path + "&world=" + root.str(), {},
                                   auth);
        REQUIRE(res.result_int() == 200);
        const auto v = bj::parse(http_body(res));
        CHECK(bj::value_to<bool>(v.at("world").at("enabled")));
    }

    // ② 耗尽该主体：读面必须跟着变（这正是"读面接的是真账本"的证据）
    REQUIRE(ledger.reserve(s.quota_now_ms(), domain::ulid_key(root), 0, 100.0).code ==
            quota::Verdict::Code::Ok);
    {
        const auto v = get_quota();
        CHECK(bj::value_to<double>(v.at("volume").at("available")) == Catch::Approx(0.0));
        CHECK(bj::value_to<bool>(v.at("volume").at("limited")));
        CHECK(bj::value_to<std::string>(v.at("degraded_reason")) == "quota:volume-exhausted");
        CHECK(bj::value_to<uint64_t>(v.at("reset_ms")) > 0);   // 何时恢复必须可读
        CHECK(bj::value_to<float>(v.at("pressure")) == Catch::Approx(1.0));
    }

    // ③ 未带 token → 401（读面不得成为未鉴权的资源探测口）
    CHECK(http_call(*port, http::verb::get, path, {}, {}).result_int() == 401);

    s.stop();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_CASE("API e2e：命令解释读面（C2）——鉴权/参数/未命中三态", "[golden][api][explain]") {
    // 归因解码的正确性由 [explain] 单测钉死；这里只验读面的**边界**：
    // 谁能看、参数不全会怎样、没扫到与"没有归因"是否被区分。
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-api-explain-" + UlidFactory{}.next().str());

    oly::api::ServerConfig cfg;
    cfg.port = 0;
    cfg.store_root = dir / "seg";
    cfg.snapshot_root = dir / "snap";
    cfg.session_loops = 1;
    cfg.tick_period_ms = 50;
    cfg.platform_owner = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    auto srv = oly::api::Server::create(cfg);
    REQUIRE(srv.has_value());
    auto& s = **srv;

    const auto root = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    const auto persona = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FBW");
    const auto stranger = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FCX");
    {
        domain::Principal r;
        r.id = r.owner = root;
        REQUIRE(s.registry().add_principal(r).has_value());
        domain::Principal a;
        a.id = persona;
        a.kind = domain::PrincipalKind::Persona;
        a.owner = root;
        REQUIRE(s.registry().add_principal(a).has_value());
        REQUIRE(s.registry()
                    .add_persona(persona, root, domain::CardBody{"苍月千鹤", "锚", ""})
                    .has_value());
        domain::Principal x;
        x.id = x.owner = stranger;   // 非会话成员
        REQUIRE(s.registry().add_principal(x).has_value());
        s.identity_shard().publish_now();   // D0：权威表单一写入后发布快照
    }
    auto& host = s.bootstrap_host();
    const auto sid = SessionId::from_bytes(UlidFactory{}.next().bytes());
    {
        domain::Session sess;
        sess.id = sid;
        sess.owner = root;
        sess.canon = "月下庭院。";
        sess.members.push_back(domain::Member{root, domain::SessionRole::Owner, 0});
        sess.members.push_back(domain::Member{persona, domain::SessionRole::Member, 0});
        REQUIRE(s.registry().create_session(sess).has_value());
        REQUIRE(host.create_session(sid, 0).has_value());
    }

    s.allow(sid, root);
    s.auth().register_token("tok-root", root);
    s.auth().register_token("tok-stranger", stranger);
    const auto port = s.start();
    REQUIRE(port.has_value());

    const std::string base = "/v1/sessions/" + sid.str() + "/explain";
    const auto root_h = std::vector<std::pair<std::string, std::string>>{
        {"Authorization", "Bearer tok-root"}};
    const auto stranger_h = std::vector<std::pair<std::string, std::string>>{
        {"Authorization", "Bearer tok-stranger"}};
    const std::string any_cid = "01ARZ3NDEKTSV4RRFFQ69G5FZZ";

    // ① 未鉴权 → 401
    CHECK(http_call(*port, http::verb::get, base + "?command_id=" + any_cid, {}, {})
              .result_int() == 401);

    // ② 参数缺失/非法 → 400（解释的单位是命令，不给目标就不该返回全流）
    CHECK(http_call(*port, http::verb::get, base, {}, root_h).result_int() == 400);
    CHECK(http_call(*port, http::verb::get, base + "?command_id=not-a-ulid", {}, root_h)
              .result_int() == 400);

    // ③ 非成员 → 403（解释会暴露决策/在场归因，不是公开面）
    CHECK(http_call(*port, http::verb::get, base + "?command_id=" + any_cid, {}, stranger_h)
              .result_int() == 403);

    // ④ 成员 + 不存在的命令 → 200 且 found=false，并给出扫描窗口
    //    （"没这个命令"与"扫不到"必须分得开：truncated 标注扫描边界）
    {
        const auto res =
            http_call(*port, http::verb::get, base + "?command_id=" + any_cid, {}, root_h);
        REQUIRE(res.result_int() == 200);
        const auto v = bj::parse(http_body(res));
        CHECK_FALSE(bj::value_to<bool>(v.at("found")));
        CHECK(bj::value_to<std::string>(v.at("command_id")) == any_cid);
        CHECK(v.at("scanned").as_object().contains("truncated"));
        CHECK(v.at("scanned").as_object().contains("count"));
        CHECK(v.at("timeline").as_array().empty());
    }

    s.stop();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_CASE("API e2e：记忆召回解释读面 + 谱系硬过滤（P1）", "[golden][api][memory][readface]") {
    // docs/02-runtime.md 承诺了召回解释读面；这里用真实 Beast 客户端证伪：
    // ① explain 的每项必须由 View::recall 产出且字段齐全；
    // ② memory 列表把同根旁支剔除并让 lineage_filtered 增加。
    // 反向验证：删掉服务端 lineage 过滤，② 的 count/filtered/sibling 断言必红。
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-api-readface-" + UlidFactory{}.next().str());

    oly::api::ServerConfig cfg;
    cfg.port = 0;
    cfg.store_root = dir / "seg";
    cfg.snapshot_root = dir / "snap";
    cfg.session_loops = 1;
    cfg.tick_period_ms = 50;
    cfg.platform_owner = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    auto srv = oly::api::Server::create(cfg);
    REQUIRE(srv.has_value());
    auto& s = **srv;

    const auto root = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    const auto persona = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FBW");
    {
        domain::Principal r;
        r.id = r.owner = root;
        REQUIRE(s.registry().add_principal(r).has_value());
        domain::Principal a;
        a.id = persona;
        a.kind = domain::PrincipalKind::Persona;
        a.owner = root;
        REQUIRE(s.registry().add_principal(a).has_value());
        REQUIRE(s.registry()
                    .add_persona(persona, root, domain::CardBody{"苍月千鹤", "锚", ""})
                    .has_value());
        s.identity_shard().publish_now();
    }
    s.bootstrap_host();
    s.auth().register_token("tok-root", root);
    const auto port = s.start();
    REQUIRE(port.has_value());
    const auto hdr = std::vector<std::pair<std::string, std::string>>{
        {"Authorization", "Bearer tok-root"}};

    // 会话必须经身份分片创建，才会登记进 lineage_snapshot（D2）。
    auto create_session = [&](const std::string& canon) -> SessionId {
        const std::string body =
            R"({"canon":")" + canon + R"(","members":[)" +
            R"({"principal_id":")" + root.str() + R"(","role":"owner"},)" +
            R"({"principal_id":")" + persona.str() + R"(","role":"member"}]})";
        const auto res = http_call(*port, http::verb::post, "/v1/sessions", body, hdr);
        REQUIRE(res.result_int() == 202);
        const auto v = bj::parse(http_body(res));
        const auto id = SessionId::from_string(bj::value_to<std::string>(v.at("session_id")));
        REQUIRE(id.has_value());
        REQUIRE(poll_until([&] {
            const auto snap = s.identity_shard().snapshot();
            const auto lin = s.identity_shard().lineage_snapshot();
            return snap != nullptr && snap->session(*id) != nullptr && lin != nullptr &&
                   lin->node(*id).has_value();
        }));
        return *id;
    };
    auto fork_session = [&](const SessionId parent) -> SessionId {
        SessionId child{};
        // 身份分片已发布但 runtime 可能还没装配；fork 端点 404 时重试。
        const bool accepted = poll_until([&] {
            const auto res = http_call(*port, http::verb::post,
                                       "/v1/sessions/" + parent.str() + "/fork", "{}", hdr);
            if (res.result_int() != 202) return false;
            const auto v = bj::parse(http_body(res));
            const auto id = SessionId::from_string(bj::value_to<std::string>(v.at("session_id")));
            if (!id.has_value()) return false;
            child = *id;
            return true;
        });
        REQUIRE(accepted);
        REQUIRE(poll_until([&] {
            const auto lin = s.identity_shard().lineage_snapshot();
            return lin != nullptr && lin->node(child).has_value();
        }));
        return child;
    };
    auto make_entry = [&](const SessionId where, const std::string& content,
                          const uint64_t seq) {
        memory::LongTermEntry e;
        e.owner = root;
        e.persona = persona;
        e.session = where;
        e.kind = memory::EntryKind::Summary;
        e.content = content;   // alpha / bravo / zulu：两两无公共二元组
        e.importance = 0.5;
        e.source_seqs = {seq};
        e.observed_seq = seq;
        e.valid = memory::TimeRange{1, ~0ull};
        return e;
    };
    auto get_list = [&](const std::string& base) -> bj::object {
        const auto res = http_call(*port, http::verb::get, base, {}, hdr);
        REQUIRE(res.result_int() == 200);
        const auto v = bj::parse(http_body(res));
        return v.as_object();
    };

    const auto root_sid = create_session("月下庭院。");
    const auto self_sid = fork_session(root_sid);
    const auto sibling_sid = fork_session(root_sid);

    const auto alpha = make_entry(root_sid, "alpha", 1);
    const auto bravo = make_entry(self_sid, "bravo", 2);
    std::vector<memory::LongTermEntry> first{alpha, bravo};
    REQUIRE(s.memory().submit_candidates(std::span<const memory::LongTermEntry>{first}) == 2);
    s.memory().publish();
    const auto alpha_target = memory::fingerprint(alpha).str();

    const std::string self_base = "/v1/sessions/" + self_sid.str() + "/memory";
    {
        // 祖先链可见：未引入旁支时，本分支看到 root + self 两条，过滤计数为 0。
        const auto before = get_list(self_base);
        CHECK(bj::value_to<uint64_t>(before.at("count")) == 2);
        CHECK(bj::value_to<uint64_t>(before.at("lineage_filtered")) == 0);
    }

    const auto zulu = make_entry(sibling_sid, "zulu", 3);
    REQUIRE(s.memory().submit_candidates(std::span{&zulu, 1}) == 1);
    s.memory().publish();
    {
        const auto after = get_list(self_base);
        CHECK(bj::value_to<uint64_t>(after.at("count")) == 2);
        CHECK(bj::value_to<uint64_t>(after.at("lineage_filtered")) == 1);
        const std::string body = bj::serialize(bj::value{after});
        CHECK(body.find("alpha") != std::string::npos);   // 祖先仍可见
        CHECK(body.find("bravo") != std::string::npos);   // 自身仍可见
        CHECK(body.find("zulu") == std::string::npos);    // 旁支不可见（去过滤必红）
    }

    const std::string explain_base = self_base + "/explain";
    {
        const auto res = http_call(
            *port, http::verb::get,
            explain_base + "?query=alpha&limit=10&at_seq=100", {}, hdr);
        REQUIRE(res.result_int() == 200);
        const auto v = bj::parse(http_body(res));
        const auto& obj = v.as_object();
        CHECK(bj::value_to<std::string>(obj.at("query")) == "alpha");
        CHECK(bj::value_to<uint64_t>(obj.at("at_seq")) == 100);
        const auto& items = obj.at("items").as_array();
        REQUIRE(items.size() == 1);
        CHECK(bj::value_to<uint64_t>(obj.at("count")) == items.size());
        CHECK_FALSE(bj::value_to<bool>(obj.at("truncated")));
        const auto& item = items.at(0).as_object();
        for (const char* key : {"target", "id", "content", "observed_seq", "state",
                                "active", "reviewed", "source_seqs"}) {
            CHECK(item.contains(key));   // 8 个字段缺一即红
        }
        CHECK(bj::value_to<std::string>(item.at("target")) == alpha_target);
        CHECK_FALSE(bj::value_to<std::string>(item.at("id")).empty());
        CHECK(bj::value_to<std::string>(item.at("content")) == "alpha");
        CHECK(bj::value_to<uint64_t>(item.at("observed_seq")) == 1);
        CHECK(bj::value_to<std::string>(item.at("state")) == "active");
        CHECK(bj::value_to<bool>(item.at("active")));
        CHECK_FALSE(bj::value_to<bool>(item.at("reviewed")));
        CHECK(item.at("source_seqs").as_array().size() == 1);
    }
    {
        // explain 走同一谱系谓词：旁支召回命中也不能越界可见。
        const auto res = http_call(
            *port, http::verb::get,
            explain_base + "?query=zulu&limit=10&at_seq=100", {}, hdr);
        REQUIRE(res.result_int() == 200);
        const auto v = bj::parse(http_body(res));
        CHECK(bj::value_to<uint64_t>(v.as_object().at("count")) == 0);
        CHECK(v.as_object().at("items").as_array().empty());
    }
    {
        // 未鉴权仍 401：读面沿用 session memory 的权限校验。
        CHECK(http_call(*port, http::verb::get, explain_base + "?query=alpha", {}, {})
                  .result_int() == 401);
    }

    s.stop();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_CASE("共享日志：常驻预算回收后按需恢复并重绑读面", "[golden][api][shared-session-journal]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-api-shared-resident-" + UlidFactory{}.next().str());
    const auto root = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    const auto peer = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FBW");
    const auto first = SessionId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FDY").value();
    const auto second = SessionId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FEZ").value();
    const auto auth = std::vector<std::pair<std::string, std::string>>{
        {"Authorization", "Bearer root"}};

    api::ServerConfig cfg;
    cfg.port = 0;
    cfg.store_root = dir / "seg";
    cfg.snapshot_root = dir / "snap";
    cfg.shared_session_journal = true;
    cfg.durable_message_receipts = true;
    cfg.platform_owner = root;
    cfg.session_loops = 1;
    cfg.api_io_threads = 2;
    cfg.tick_period_ms = 20;
    cfg.snapshot_period_ms = 0;
    cfg.max_resident_sessions = 1;   // 两个会话必须轮流被回收

    const auto bootstrap = [&](api::Server& s) {
        domain::Principal r;
        r.id = r.owner = root;
        REQUIRE(s.registry().add_principal(r).has_value());
        domain::Principal p;
        p.id = p.owner = peer;
        REQUIRE(s.registry().add_principal(p).has_value());
        for (const auto id : {first, second}) {
            domain::Session sess;
            sess.id = id;
            sess.owner = root;
            sess.canon = "常驻预算庭院";
            sess.members.push_back({root, domain::SessionRole::Owner, 0});
            sess.members.push_back({peer, domain::SessionRole::Member, 0});
            REQUIRE(s.registry().create_session(sess).has_value());
            s.allow(id, root);
        }
        s.identity_shard().publish_now();
        s.auth().register_token("root", root);
        auto& host = s.bootstrap_host();
        // 批量 genesis：两块会话一次持久同步，再逐个恢复装配（覆盖批量引导路径）。
        const std::array batch{first, second};
        const auto opened = host.open_sessions_batch(batch, 0);
        REQUIRE(opened.has_value());
    };

    const auto post_message = [&](const uint16_t port, const SessionId sid,
                                  const std::string& key, const std::string& text) {
        const std::string body = "{\"text\":\"" + text + "\"}";
        for (int attempt = 0; attempt < 300; ++attempt) {
            const auto res = http_call(port, http::verb::post,
                                       "/v1/sessions/" + sid.str() + "/messages", body,
                                       {{"Authorization", "Bearer root"},
                                        {"X-OLY-Durable-Receipt", "1"},
                                        {"Idempotency-Key", key}});
            if (res.result_int() == 202) return true;
            if (res.result_int() != 503) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        return false;
    };

    const auto history_has = [&](const uint16_t port, const SessionId sid,
                                 const std::string& text) {
        for (int attempt = 0; attempt < 300; ++attempt) {
            const auto res = http_call(port, http::verb::get,
                                       "/v1/sessions/" + sid.str() + "/messages", {}, auth);
            if (res.result_int() == 200) {
                const auto j = bj::parse(res.body());
                for (const auto& m : j.at("messages").as_array()) {
                    if (bj::value_to<std::string>(m.at("text")) == text) return true;
                }
            } else if (res.result_int() != 503) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        return false;
    };

    {
        auto server = api::Server::create(cfg);
        REQUIRE(server.has_value());
        auto& s = **server;
        bootstrap(s);
        const auto port = s.start();
        REQUIRE(port.has_value());
        // 等拍泵按预算回收至少一个会话，再验证两条命令都能穿过激活窗口。
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        REQUIRE(post_message(*port, first, "resident-1", "alpha"));
        REQUIRE(post_message(*port, second, "resident-2", "beta"));
        REQUIRE(history_has(*port, first, "alpha"));
        REQUIRE(history_has(*port, second, "beta"));
        s.stop();
    }

    {
        auto server = api::Server::create(cfg);
        REQUIRE(server.has_value());
        auto& s = **server;
        s.auth().register_token("root", root);
        const auto port = s.start();
        REQUIRE(port.has_value());
        REQUIRE(history_has(*port, first, "alpha"));
        REQUIRE(history_has(*port, second, "beta"));
        s.stop();
    }

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_CASE("共享日志：持久回执全局索引上限显式拒绝", "[golden][api][shared][receipt-cap]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-api-receipt-cap-" + UlidFactory{}.next().str());
    const auto root = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    const auto peer = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FBW");
    const auto first = SessionId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FF0").value();
    const auto second = SessionId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FF1").value();

    api::ServerConfig cfg;
    cfg.port = 0;
    cfg.store_root = dir / "seg";
    cfg.snapshot_root = dir / "snap";
    cfg.shared_session_journal = true;
    cfg.durable_message_receipts = true;
    cfg.platform_owner = root;
    cfg.session_loops = 1;
    cfg.api_io_threads = 2;
    cfg.tick_period_ms = 20;
    cfg.snapshot_period_ms = 0;
    cfg.max_resident_sessions = 8;
    cfg.max_receipt_entries = 1;
    {
        auto invalid = cfg;
        invalid.max_receipt_entries = 0;
        CHECK_FALSE(api::Server::create(invalid).has_value());
    }

    auto server = api::Server::create(cfg);
    REQUIRE(server.has_value());
    auto& s = **server;
    domain::Principal r;
    r.id = r.owner = root;
    REQUIRE(s.registry().add_principal(r).has_value());
    domain::Principal p;
    p.id = p.owner = peer;
    REQUIRE(s.registry().add_principal(p).has_value());
    for (const auto id : {first, second}) {
        domain::Session sess;
        sess.id = id;
        sess.owner = root;
        sess.canon = "回执上限庭院";
        sess.members.push_back({root, domain::SessionRole::Owner, 0});
        sess.members.push_back({peer, domain::SessionRole::Member, 0});
        REQUIRE(s.registry().create_session(sess).has_value());
        s.allow(id, root);
    }
    s.identity_shard().publish_now();
    s.auth().register_token("root", root);
    const std::array ids{first, second};
    REQUIRE(s.bootstrap_host().open_sessions_batch(ids, 0).has_value());
    const auto port = s.start();
    REQUIRE(port.has_value());

    const auto post = [&](const SessionId sid, const std::string& key) {
        return http_call(*port, http::verb::post, "/v1/sessions/" + sid.str() + "/messages",
                         R"({"text":"capacity"})",
                         {{"Authorization", "Bearer root"},
                          {"X-OLY-Durable-Receipt", "1"},
                          {"Idempotency-Key", key}});
    };

    const auto accepted = post(first, "cap-1");
    REQUIRE(accepted.result_int() == 202);
    const auto rejected = post(second, "cap-2");
    CHECK(rejected.result_int() == 429);
    CHECK(bj::value_to<std::string>(bj::parse(rejected.body()).at("error").at("code")) ==
          "receipt_capacity");

    // 首个回执提交后（committed=1，pending=0），全局上限仍然拒绝新键。
    const auto command = bj::value_to<std::string>(bj::parse(accepted.body()).at("command_id"));
    for (int attempt = 0; attempt < 200; ++attempt) {
        const auto lookup = http_call(*port, http::verb::get, "/v1/commands/" + command, {},
                                      {{"Authorization", "Bearer root"}});
        if (lookup.result_int() == 200 &&
            bj::value_to<std::string>(bj::parse(lookup.body()).at("state")) == "committed") {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(post(second, "cap-3").result_int() == 429);

    s.stop();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_CASE("持久回执窗口：会话窗口满即回收最老，重放得到 409 而不是再执行一次",
          "[golden][api][shared][receipt-window]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-api-receipt-window-" + UlidFactory{}.next().str());
    const auto root = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    const auto peer = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FBW");
    const auto sid = SessionId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FF2").value();

    api::ServerConfig cfg;
    cfg.port = 0;
    cfg.store_root = dir / "seg";
    cfg.snapshot_root = dir / "snap";
    cfg.shared_session_journal = true;
    cfg.durable_message_receipts = true;
    cfg.platform_owner = root;
    cfg.session_loops = 1;
    cfg.api_io_threads = 2;
    cfg.tick_period_ms = 20;
    cfg.snapshot_period_ms = 0;
    cfg.max_resident_sessions = 8;
    cfg.max_receipts_per_session = 2;   // 第三条提交时回收第一条
    cfg.receipt_ttl_ms = 60'000;        // 本用例只验会话窗口，不靠时间

    auto server = api::Server::create(cfg);
    REQUIRE(server.has_value());
    auto& s = **server;
    domain::Principal r;
    r.id = r.owner = root;
    REQUIRE(s.registry().add_principal(r).has_value());
    domain::Principal p;
    p.id = p.owner = peer;
    REQUIRE(s.registry().add_principal(p).has_value());
    {
        domain::Session sess;
        sess.id = sid;
        sess.owner = root;
        sess.canon = "回执窗口庭院";
        sess.members.push_back({root, domain::SessionRole::Owner, 0});
        sess.members.push_back({peer, domain::SessionRole::Member, 0});
        REQUIRE(s.registry().create_session(sess).has_value());
        s.allow(sid, root);
    }
    s.identity_shard().publish_now();
    s.auth().register_token("root", root);
    REQUIRE(s.bootstrap_host().open_sessions_batch(std::array{sid}, 0).has_value());
    const auto port = s.start();
    REQUIRE(port.has_value());

    const auto post = [&](const std::string& key) {
        return http_call(*port, http::verb::post, "/v1/sessions/" + sid.str() + "/messages",
                         R"({"text":"window"})",
                         {{"Authorization", "Bearer root"},
                          {"X-OLY-Durable-Receipt", "1"},
                          {"Idempotency-Key", key}});
    };
    const auto wait_committed = [&](const std::string& command) {
        for (int attempt = 0; attempt < 300; ++attempt) {
            const auto lookup = http_call(*port, http::verb::get, "/v1/commands/" + command, {},
                                          {{"Authorization", "Bearer root"}});
            if (lookup.result_int() == 200 &&
                bj::value_to<std::string>(bj::parse(lookup.body()).at("state")) == "committed") {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return false;
    };
    const auto command_of = [](const auto& res) {
        return bj::value_to<std::string>(bj::parse(res.body()).at("command_id"));
    };

    const auto r1 = post("win-1");
    REQUIRE(r1.result_int() == 202);
    REQUIRE(wait_committed(command_of(r1)));
    const auto r2 = post("win-2");
    REQUIRE(r2.result_int() == 202);
    REQUIRE(wait_committed(command_of(r2)));
    // 第三条：会话窗口满，第一条被回收（而不是停止记录）。
    const auto r3 = post("win-3");
    REQUIRE(r3.result_int() == 202);
    REQUIRE(wait_committed(command_of(r3)));

    const auto expired = post("win-1");
    CHECK(expired.result_int() == 409);
    CHECK(bj::value_to<std::string>(bj::parse(expired.body()).at("error").at("code")) ==
          "idempotent-expired");
    // 窗口内的键仍然是"重放"，不是过期。
    const auto fresh = post("win-3");
    REQUIRE(fresh.result_int() == 202);
    CHECK(bj::parse(fresh.body()).at("replayed").as_bool());

    const auto status = http_call(*port, http::verb::get, "/v1/receipts/status", {},
                                  {{"Authorization", "Bearer root"}});
    REQUIRE(status.result_int() == 200);
    const auto body = bj::parse(status.body()).as_object();
    CHECK(body.at("evicted").as_int64() >= 1);
    CHECK(body.at("expired_hits").as_int64() == 1);
    CHECK(body.at("tombstones").as_int64() >= 1);
    CHECK(body.at("max_per_session").as_int64() == 2);

    s.stop();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_CASE("持久回执窗口：TTL 过期后重放显式拒绝（不是静默重复执行）",
          "[golden][api][shared][receipt-ttl]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-api-receipt-ttl-" + UlidFactory{}.next().str());
    const auto root = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    const auto peer = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FBW");
    const auto sid = SessionId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FF3").value();

    api::ServerConfig cfg;
    cfg.port = 0;
    cfg.store_root = dir / "seg";
    cfg.snapshot_root = dir / "snap";
    cfg.shared_session_journal = true;
    cfg.durable_message_receipts = true;
    cfg.platform_owner = root;
    cfg.session_loops = 1;
    cfg.api_io_threads = 2;
    cfg.tick_period_ms = 20;
    cfg.snapshot_period_ms = 0;
    cfg.max_resident_sessions = 8;
    cfg.receipt_ttl_ms = 1500;   // 短窗口：测完窗口内再等它过期

    auto server = api::Server::create(cfg);
    REQUIRE(server.has_value());
    auto& s = **server;
    domain::Principal r;
    r.id = r.owner = root;
    REQUIRE(s.registry().add_principal(r).has_value());
    domain::Principal p;
    p.id = p.owner = peer;
    REQUIRE(s.registry().add_principal(p).has_value());
    {
        domain::Session sess;
        sess.id = sid;
        sess.owner = root;
        sess.canon = "回执窗口庭院";
        sess.members.push_back({root, domain::SessionRole::Owner, 0});
        sess.members.push_back({peer, domain::SessionRole::Member, 0});
        REQUIRE(s.registry().create_session(sess).has_value());
        s.allow(sid, root);
    }
    s.identity_shard().publish_now();
    s.auth().register_token("root", root);
    REQUIRE(s.bootstrap_host().open_sessions_batch(std::array{sid}, 0).has_value());
    const auto port = s.start();
    REQUIRE(port.has_value());

    const auto post = [&](const std::string& key) {
        return http_call(*port, http::verb::post, "/v1/sessions/" + sid.str() + "/messages",
                         R"({"text":"ttl"})",
                         {{"Authorization", "Bearer root"},
                          {"X-OLY-Durable-Receipt", "1"},
                          {"Idempotency-Key", key}});
    };

    const auto first = post("ttl-1");
    REQUIRE(first.result_int() == 202);
    const auto command = bj::value_to<std::string>(bj::parse(first.body()).at("command_id"));
    bool committed = false;
    for (int attempt = 0; attempt < 300 && !committed; ++attempt) {
        const auto lookup = http_call(*port, http::verb::get, "/v1/commands/" + command, {},
                                      {{"Authorization", "Bearer root"}});
        committed = lookup.result_int() == 200 &&
                    bj::value_to<std::string>(bj::parse(lookup.body()).at("state")) == "committed";
        if (!committed) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(committed);

    // 窗口内：仍是重放。
    const auto replay = post("ttl-1");
    REQUIRE(replay.result_int() == 202);
    CHECK(bj::parse(replay.body()).at("replayed").as_bool());

    std::this_thread::sleep_for(std::chrono::milliseconds(1700));
    const auto expired = post("ttl-1");
    CHECK(expired.result_int() == 409);
    CHECK(bj::value_to<std::string>(bj::parse(expired.body()).at("error").at("code")) ==
          "idempotent-expired");
    // 已提交历史不受影响：过期只作用于"能否重放"，不是删除消息。
    const auto history = http_call(*port, http::verb::get,
                                   "/v1/sessions/" + sid.str() + "/messages", {},
                                   {{"Authorization", "Bearer root"}});
    CHECK(history.result_int() == 200);
    CHECK(history.body().find("ttl") != std::string::npos);

    s.stop();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_CASE("服务配置：资源边界显式拒绝", "[unit][api][config]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-api-config-" + UlidFactory{}.next().str());
    const auto root = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    const auto base = [&] {
        api::ServerConfig cfg;
        cfg.port = 0;
        cfg.store_root = dir / "seg";
        cfg.snapshot_root = dir / "snap";
        cfg.platform_owner = root;
        cfg.session_loops = 1;
        cfg.api_io_threads = 1;
        cfg.tick_period_ms = 20;
        return cfg;
    };
    const auto rejected = [&](auto mutate) {
        auto cfg = base();
        mutate(cfg);
        return !api::Server::create(cfg).has_value();
    };

    CHECK(rejected([](api::ServerConfig& c) { c.session_loops = 0; }));
    CHECK(rejected([](api::ServerConfig& c) { c.session_loops = 257; }));
    CHECK(rejected([](api::ServerConfig& c) { c.api_io_threads = 0; }));
    CHECK(rejected([](api::ServerConfig& c) { c.api_io_threads = 257; }));
    CHECK(rejected([](api::ServerConfig& c) { c.max_resident_sessions = 0; }));
    CHECK(rejected([](api::ServerConfig& c) { c.max_resident_sessions = 1'000'001; }));
    CHECK(rejected([](api::ServerConfig& c) { c.max_receipt_entries = 0; }));
    CHECK(rejected([](api::ServerConfig& c) { c.max_receipt_entries = 100'000'001; }));
    CHECK(rejected([](api::ServerConfig& c) { c.max_receipts_per_session = 0; }));
    CHECK(rejected([](api::ServerConfig& c) { c.max_receipts_per_session = 4097; }));
    CHECK(rejected([](api::ServerConfig& c) { c.tick_period_ms = 0; }));
    // 段模式：每驻留会话一个 stdio 流，loops × max_resident 不得超过 6144。
    CHECK(rejected([](api::ServerConfig& c) {
        c.session_loops = 4;
        c.max_resident_sessions = 2'000;
    }));
    // 共享日志单文件不受 stdio 水位约束；同一组合应可装配。
    {
        auto cfg = base();
        cfg.session_loops = 4;
        cfg.max_resident_sessions = 2'000;
        cfg.shared_session_journal = true;
        cfg.durable_message_receipts = true;
        auto server = api::Server::create(cfg);
        CHECK(server.has_value());
        if (server.has_value()) (*server)->stop();
    }

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_CASE("共享日志：批量 genesis 跨 32768 块边界后激活第 2 块会话",
          "[golden][api][shared][bootstrap-boundary]") {
    constexpr std::size_t kSessions = 32769;   // 32768 + 1：强制第二块
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-api-bootstrap-boundary-" + UlidFactory{}.next().str());
    const auto root = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    const auto peer = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FBW");

    api::ServerConfig cfg;
    cfg.port = 0;
    cfg.store_root = dir / "seg";
    cfg.snapshot_root = dir / "snap";
    cfg.shared_session_journal = true;
    cfg.durable_message_receipts = true;
    cfg.platform_owner = root;
    cfg.session_loops = 1;
    cfg.api_io_threads = 2;
    cfg.tick_period_ms = 20;
    cfg.snapshot_period_ms = 0;
    cfg.max_resident_sessions = 1024;

    auto server = api::Server::create(cfg);
    REQUIRE(server.has_value());
    auto& s = **server;
    domain::Principal r;
    r.id = r.owner = root;
    REQUIRE(s.registry().add_principal(r).has_value());
    domain::Principal p;
    p.id = p.owner = peer;
    REQUIRE(s.registry().add_principal(p).has_value());

    UlidFactory ulids;
    std::vector<SessionId> ids;
    ids.reserve(kSessions);
    s.registry().reserve_sessions(kSessions);
    s.reserve_acl(kSessions);
    for (std::size_t i = 0; i < kSessions; ++i) {
        const auto id = SessionId::from_bytes(ulids.next().bytes());
        domain::Session sess;
        sess.id = id;
        sess.owner = root;
        sess.canon = "批量边界庭院";
        sess.members.push_back({root, domain::SessionRole::Owner, 0});
        sess.members.push_back({peer, domain::SessionRole::Member, 0});
        REQUIRE(s.registry().create_session(sess).has_value());
        ids.push_back(id);
    }
    s.allow_many(ids, root);
    s.identity_shard().publish_now();
    s.auth().register_token("root", root);

    auto& host = s.bootstrap_host();
    REQUIRE(host.open_sessions_batch(ids, 0).has_value());
    // 32768 条一块 + 1 条一块；只装配常驻预算，其余可激活。
    CHECK(host.resident_sessions() == cfg.max_resident_sessions);
    CHECK(host.resident(ids.front()));
    CHECK_FALSE(host.resident(ids.back()));

    const auto port = s.start();
    REQUIRE(port.has_value());
    const auto path = "/v1/sessions/" + ids.back().str() + "/messages";
    std::string command;
    for (int attempt = 0; attempt < 300; ++attempt) {
        const auto res = http_call(*port, http::verb::post, path, R"({"text":"second chunk"})",
                                   {{"Authorization", "Bearer root"},
                                    {"X-OLY-Durable-Receipt", "1"},
                                    {"Idempotency-Key", "boundary-1"}});
        if (res.result_int() == 202) {
            command = bj::value_to<std::string>(bj::parse(res.body()).at("command_id"));
            break;
        }
        if (res.result_int() != 503) FAIL("unexpected status " << res.result_int());
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE_FALSE(command.empty());

    for (int attempt = 0; attempt < 300; ++attempt) {
        const auto lookup = http_call(*port, http::verb::get, "/v1/commands/" + command, {},
                                      {{"Authorization", "Bearer root"}});
        if (lookup.result_int() == 200 &&
            bj::value_to<std::string>(bj::parse(lookup.body()).at("state")) == "committed") {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    const auto history = http_call(*port, http::verb::get, path, {},
                                   {{"Authorization", "Bearer root"}});
    REQUIRE(history.result_int() == 200);
    const auto parsed = bj::parse(history.body());
    const auto& rows = parsed.at("messages").as_array();
    REQUIRE(rows.size() == 1);
    CHECK(bj::value_to<std::string>(rows[0].at("text")) == "second chunk");

    s.stop();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_CASE("共享日志：每会话回执上限拒绝新键但旧键可重放",
          "[golden][api][shared][receipt-per-session]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-api-receipt-session-" + UlidFactory{}.next().str());
    const auto root = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    const auto peer = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FBW");
    const auto sid = SessionId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FF2").value();

    api::ServerConfig cfg;
    cfg.port = 0;
    cfg.store_root = dir / "seg";
    cfg.snapshot_root = dir / "snap";
    cfg.shared_session_journal = true;
    cfg.durable_message_receipts = true;
    cfg.platform_owner = root;
    cfg.session_loops = 1;
    cfg.api_io_threads = 2;
    cfg.tick_period_ms = 20;
    cfg.snapshot_period_ms = 0;
    cfg.max_resident_sessions = 8;
    cfg.max_receipts_per_session = 2;

    auto server = api::Server::create(cfg);
    REQUIRE(server.has_value());
    auto& s = **server;
    domain::Principal r;
    r.id = r.owner = root;
    REQUIRE(s.registry().add_principal(r).has_value());
    domain::Principal p;
    p.id = p.owner = peer;
    REQUIRE(s.registry().add_principal(p).has_value());
    domain::Session sess;
    sess.id = sid;
    sess.owner = root;
    sess.canon = "每会话回执庭院";
    sess.members.push_back({root, domain::SessionRole::Owner, 0});
    sess.members.push_back({peer, domain::SessionRole::Member, 0});
    REQUIRE(s.registry().create_session(sess).has_value());
    s.allow(sid, root);
    s.identity_shard().publish_now();
    s.auth().register_token("root", root);
    const std::array ids{sid};
    REQUIRE(s.bootstrap_host().open_sessions_batch(ids, 0).has_value());
    const auto port = s.start();
    REQUIRE(port.has_value());

    const auto post = [&](const std::string& key, const std::string& text) {
        return http_call(*port, http::verb::post, "/v1/sessions/" + sid.str() + "/messages",
                         bj::serialize(bj::object{{"text", text}}),
                         {{"Authorization", "Bearer root"},
                          {"X-OLY-Durable-Receipt", "1"},
                          {"Idempotency-Key", key}});
    };

    const auto first = post("ps-1", "one");
    REQUIRE(first.result_int() == 202);
    const auto second = post("ps-2", "two");
    REQUIRE(second.result_int() == 202);
    const auto first_command = bj::value_to<std::string>(bj::parse(first.body()).at("command_id"));
    const auto second_command =
        bj::value_to<std::string>(bj::parse(second.body()).at("command_id"));
    const auto wait_committed = [&](const std::string& command) {
        for (int attempt = 0; attempt < 300; ++attempt) {
            const auto lookup = http_call(*port, http::verb::get, "/v1/commands/" + command, {},
                                          {{"Authorization", "Bearer root"}});
            if (lookup.result_int() == 200 &&
                bj::value_to<std::string>(bj::parse(lookup.body()).at("state")) == "committed") {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return false;
    };
    REQUIRE(wait_committed(first_command));
    REQUIRE(wait_committed(second_command));

    // 会话窗口已满（committed=2）：第三条回收最老的一条，而不是拒绝新键——
    // 事件已经落盘，拒绝受理只会让客户端永远拿不到回执。
    const auto third = post("ps-3", "three");
    REQUIRE(third.result_int() == 202);

    // 被回收的键是"过期"：既不能重放成 202，也不能当新命令再执行一次。
    const auto expired = post("ps-1", "one");
    REQUIRE(expired.result_int() == 409);
    CHECK(bj::value_to<std::string>(bj::parse(expired.body()).at("error").at("code")) ==
          "idempotent-expired");

    // 窗口内的键仍命中（命中检查先于容量检查）。
    const auto replay = post("ps-3", "three");
    REQUIRE(replay.result_int() == 202);
    CHECK(bj::value_to<bool>(bj::parse(replay.body()).at("replayed")));

    s.stop();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_CASE("共享日志：周期快照后重启恢复快照与 WAL 尾",
          "[golden][api][shared][snapshot-restart]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-api-shared-snapshot-" + UlidFactory{}.next().str());
    const auto root = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    const auto peer = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FBW");
    const auto sid = SessionId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FF3").value();
    const auto auth = std::vector<std::pair<std::string, std::string>>{
        {"Authorization", "Bearer root"}};

    api::ServerConfig cfg;
    cfg.port = 0;
    cfg.store_root = dir / "seg";
    cfg.snapshot_root = dir / "snap";
    cfg.shared_session_journal = true;
    cfg.durable_message_receipts = true;
    cfg.platform_owner = root;
    cfg.session_loops = 1;
    cfg.api_io_threads = 2;
    cfg.tick_period_ms = 20;
    cfg.snapshot_period_ms = 20;   // 让周期快照在停机前落盘
    cfg.max_resident_sessions = 8;

    const auto bootstrap = [&](api::Server& s) {
        const auto ensure_principal = [&](const domain::PrincipalId who) {
            if (s.registry().principal(who) != nullptr) return;
            domain::Principal p;
            p.id = p.owner = who;
            REQUIRE(s.registry().add_principal(p).has_value());
        };
        ensure_principal(root);
        ensure_principal(peer);
        if (s.registry().session(sid) == nullptr) {
            domain::Session sess;
            sess.id = sid;
            sess.owner = root;
            sess.canon = "快照重启庭院";
            sess.members.push_back({root, domain::SessionRole::Owner, 0});
            sess.members.push_back({peer, domain::SessionRole::Member, 0});
            REQUIRE(s.registry().create_session(sess).has_value());
        }
        s.allow(sid, root);
        s.identity_shard().publish_now();
        s.auth().register_token("root", root);
        REQUIRE(s.bootstrap_host().open_session(sid, 0).has_value());
    };

    std::string command;
    {
        auto server = api::Server::create(cfg);
        REQUIRE(server.has_value());
        auto& s = **server;
        bootstrap(s);
        const auto port = s.start();
        REQUIRE(port.has_value());
        const auto res = http_call(*port, http::verb::post,
                                   "/v1/sessions/" + sid.str() + "/messages",
                                   R"({"text":"snapshot tail"})",
                                   {{"Authorization", "Bearer root"},
                                    {"X-OLY-Durable-Receipt", "1"},
                                    {"Idempotency-Key", "snapshot-1"}});
        REQUIRE(res.result_int() == 202);
        command = bj::value_to<std::string>(bj::parse(res.body()).at("command_id"));
        for (int attempt = 0; attempt < 300; ++attempt) {
            const auto lookup = http_call(*port, http::verb::get, "/v1/commands/" + command, {},
                                          auth);
            if (lookup.result_int() == 200 &&
                bj::value_to<std::string>(bj::parse(lookup.body()).at("state")) == "committed") {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        s.stop();
    }
    // 停机快照应已落盘；重启必须合并快照与 WAL 尾。
    CHECK(std::filesystem::exists(cfg.snapshot_root / sid.str()));

    {
        auto server = api::Server::create(cfg);
        REQUIRE(server.has_value());
        auto& s = **server;
        bootstrap(s);
        const auto port = s.start();
        REQUIRE(port.has_value());
        const auto history = http_call(*port, http::verb::get,
                                       "/v1/sessions/" + sid.str() + "/messages", {}, auth);
        REQUIRE(history.result_int() == 200);
        const auto parsed = bj::parse(history.body());
        const auto& rows = parsed.at("messages").as_array();
        REQUIRE(rows.size() == 1);
        CHECK(bj::value_to<std::string>(rows[0].at("text")) == "snapshot tail");
        s.stop();
    }

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_CASE("分组会话段：REST 读写、能力边界与重启发现",
          "[golden][api][grouped]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-api-grouped-" + UlidFactory{}.next().str());
    const auto root = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    const auto peer = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FBW");
    const auto sid = SessionId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FF4").value();
    const auto auth = std::vector<std::pair<std::string, std::string>>{
        {"Authorization", "Bearer root"}};

    api::ServerConfig cfg;
    cfg.port = 0;
    cfg.store_root = dir / "seg";
    cfg.snapshot_root = dir / "snap";
    cfg.grouped_session_segments = true;
    cfg.platform_owner = root;
    cfg.session_loops = 2;
    cfg.api_io_threads = 2;
    cfg.tick_period_ms = 20;
    cfg.snapshot_period_ms = 0;
    cfg.max_resident_sessions = 4;

    const auto add_principals = [&](api::Server& s) {
        const auto ensure = [&](const domain::PrincipalId who) {
            if (s.registry().principal(who) != nullptr) return;
            domain::Principal p;
            p.id = p.owner = who;
            REQUIRE(s.registry().add_principal(p).has_value());
        };
        ensure(root);
        ensure(peer);
    };

    const auto post_message = [&](const uint16_t port, const std::string& text,
                                  const std::string& key) {
        const auto res = http_call(
            port, http::verb::post, "/v1/sessions/" + sid.str() + "/messages",
            bj::serialize(bj::object{{"text", text}}),
            {{"Authorization", "Bearer root"}, {"Idempotency-Key", key}});
        REQUIRE(res.result_int() == 202);
    };

    // Legacy (non-durable) commands have no receipt cursor state; poll the projected
    // history, which is exactly the read surface the test cares about.
    const auto wait_messages = [&](const uint16_t port, const std::size_t expected) {
        for (int attempt = 0; attempt < 300; ++attempt) {
            const auto res = http_call(port, http::verb::get,
                                       "/v1/sessions/" + sid.str() + "/messages", {}, auth);
            if (res.result_int() == 200 &&
                bj::parse(res.body()).at("messages").as_array().size() >= expected) {
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        FAIL("history did not reach " << expected << " messages");
    };

    {
        auto server = api::Server::create(cfg);
        REQUIRE(server.has_value());
        auto& s = **server;
        add_principals(s);
        domain::Session sess;
        sess.id = sid;
        sess.owner = root;
        sess.canon = "分组段庭院";
        sess.members.push_back({root, domain::SessionRole::Owner, 0});
        sess.members.push_back({peer, domain::SessionRole::Member, 0});
        REQUIRE(s.registry().create_session(sess).has_value());
        s.allow(sid, root);
        s.identity_shard().publish_now();
        s.auth().register_token("root", root);
        const std::array ids{sid};
        REQUIRE(s.bootstrap_host().open_sessions_batch(ids, 0).has_value());
        const auto port = s.start();
        REQUIRE(port.has_value());

        post_message(*port, "grouped-one", "grouped-1");
        wait_messages(*port, 1);
        const auto history = http_call(*port, http::verb::get,
                                       "/v1/sessions/" + sid.str() + "/messages", {}, auth);
        REQUIRE(history.result_int() == 200);
        const auto parsed = bj::parse(history.body());
        REQUIRE(parsed.at("messages").as_array().size() == 1);
        CHECK(bj::value_to<std::string>(parsed.at("messages").as_array()[0].at("text")) ==
              "grouped-one");

        const auto status = http_call(*port, http::verb::get, "/v1/shared-journal/status", {},
                                      auth);
        REQUIRE(status.result_int() == 200);
        const auto js = bj::parse(status.body());
        CHECK(bj::value_to<std::string>(js.at("mode")) == "grouped");
        CHECK(bj::value_to<bool>(js.at("enabled")));
        CHECK(js.at("journals").as_array().size() == 2);

        // Unsupported journal-backed routes must be explicit 412, not silent 404.
        const auto tier = http_call(*port, http::verb::get, "/v1/tier/status", {}, auth);
        CHECK(tier.result_int() == 412);
        const auto replica = http_call(*port, http::verb::get, "/v1/replica/status", {}, auth);
        CHECK(replica.result_int() == 412);
        const auto fork = http_call(*port, http::verb::post,
                                    "/v1/sessions/" + sid.str() + "/fork", "{}", auth);
        CHECK(fork.result_int() == 412);
        CHECK(bj::value_to<std::string>(bj::parse(fork.body()).at("error").at("code")) ==
              "grouped_session_route_disabled");
        const auto step = http_call(*port, http::verb::post,
                                    "/v1/sessions/" + sid.str() + "/director",
                                    R"({"op":"step"})", auth);
        CHECK(step.result_int() == 412);

        s.stop();
    }

    // Restart: registry only knows principals; the session must be rebuilt from its
    // journal genesis and the message replay must continue from the confirmed prefix.
    {
        auto server = api::Server::create(cfg);
        REQUIRE(server.has_value());
        auto& s = **server;
        add_principals(s);
        s.auth().register_token("root", root);
        const auto port = s.start();
        REQUIRE(port.has_value());
        const auto history = http_call(*port, http::verb::get,
                                       "/v1/sessions/" + sid.str() + "/messages", {}, auth);
        REQUIRE(history.result_int() == 200);
        const auto parsed = bj::parse(history.body());
        REQUIRE(parsed.at("messages").as_array().size() == 1);
        CHECK(bj::value_to<std::string>(parsed.at("messages").as_array()[0].at("text")) ==
              "grouped-one");
        post_message(*port, "grouped-two", "grouped-2");
        wait_messages(*port, 2);
        const auto after = http_call(*port, http::verb::get,
                                     "/v1/sessions/" + sid.str() + "/messages", {}, auth);
        REQUIRE(after.result_int() == 200);
        CHECK(bj::parse(after.body()).at("messages").as_array().size() == 2);
        s.stop();
    }

    CHECK(std::filesystem::exists(cfg.store_root / "sessions" / "shard-0" / "session.wal"));
    CHECK(std::filesystem::exists(cfg.store_root / "sessions" / "shard-1" / "session.wal"));
    CHECK_FALSE(std::filesystem::exists(cfg.store_root / sid.str()));
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_CASE("段模式身份流：运行期角色/会话经 Identity 段跨重启恢复",
          "[golden][api][identity-persist]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-api-identity-" + UlidFactory{}.next().str());
    const auto root = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    const auto auth = std::vector<std::pair<std::string, std::string>>{
        {"Authorization", "Bearer root"}};
    std::string persona_text;
    std::string session_text;
    std::string idem_command;

    api::ServerConfig cfg;
    cfg.port = 0;
    cfg.store_root = dir / "seg";
    cfg.snapshot_root = dir / "snap";
    cfg.identity_dir = dir / "identity";
    cfg.platform_owner = root;
    cfg.session_loops = 1;
    cfg.api_io_threads = 2;
    cfg.tick_period_ms = 20;
    cfg.snapshot_period_ms = 0;
    cfg.max_resident_sessions = 8;

    const auto add_root = [&](api::Server& s) {
        domain::Principal p;
        p.id = p.owner = root;
        REQUIRE(s.registry().add_principal(p).has_value());
        s.identity_shard().publish_now();
        s.auth().register_token("root", root);
    };

    {
        auto server = api::Server::create(cfg);
        REQUIRE(server.has_value());
        auto& s = **server;
        add_root(s);
        (void)s.bootstrap_host();
        const auto port = s.start();
        REQUIRE(port.has_value());

        const auto created = http_call(*port, http::verb::post, "/v1/personas",
                                       R"({"name":"千鹤"})", auth);
        REQUIRE(created.result_int() == 202);
        persona_text = bj::value_to<std::string>(bj::parse(created.body()).at("persona_id"));
        for (int attempt = 0; attempt < 200; ++attempt) {
            const auto got = http_call(*port, http::verb::get, "/v1/personas/" + persona_text,
                                       {}, auth);
            if (got.result_int() == 200) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }

        const auto session = http_call(
            *port, http::verb::post, "/v1/sessions",
            bj::serialize(bj::object{
                {"canon", "身份流庭院"},
                {"members", bj::array{
                    bj::object{{"principal_id", root.str()}, {"role", "owner"}},
                    bj::object{{"principal_id", persona_text}, {"role", "member"}}}}}),
            auth);
        REQUIRE(session.result_int() == 202);
        session_text = bj::value_to<std::string>(bj::parse(session.body()).at("session_id"));
        for (int attempt = 0; attempt < 200; ++attempt) {
            const auto got = http_call(*port, http::verb::get, "/v1/sessions/" + session_text,
                                       {}, auth);
            if (got.result_int() == 200) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        const auto message = http_call(
            *port, http::verb::post, "/v1/sessions/" + session_text + "/messages",
            bj::serialize(bj::object{{"text", "幂等事实"}}),
            {{"Authorization", "Bearer root"}, {"Idempotency-Key", "idem-persist-1"}});
        REQUIRE(message.result_int() == 202);
        idem_command =
            bj::value_to<std::string>(bj::parse(message.body()).at("command_id"));
        // Identity facts are persisted asynchronously by the identity loop.
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        s.stop();
    }

    REQUIRE(std::filesystem::exists(cfg.identity_dir));
    REQUIRE_FALSE(std::filesystem::exists(cfg.identity_dir / "session.wal"));

    {
        auto server = api::Server::create(cfg);
        REQUIRE(server.has_value());
        auto& s = **server;
        add_root(s);   // CLI 种子；其余身份事实由 Identity 段重放
        (void)s.bootstrap_host();
        const auto port = s.start();
        REQUIRE(port.has_value());

        const auto persona = http_call(*port, http::verb::get, "/v1/personas/" + persona_text,
                                       {}, auth);
        REQUIRE(persona.result_int() == 200);
        CHECK(bj::value_to<std::string>(bj::parse(persona.body()).at("name")) == "千鹤");

        s.allow(SessionId::from_string(session_text).value(), root);
        const auto sess = http_call(*port, http::verb::get, "/v1/sessions/" + session_text, {},
                                    auth);
        REQUIRE(sess.result_int() == 200);
        CHECK(bj::value_to<std::string>(bj::parse(sess.body()).at("canon")) == "身份流庭院");

        // Persistent idempotency: the same key must replay the original command id
        // instead of enqueueing a second command after restart.
        const auto replay = http_call(
            *port, http::verb::post, "/v1/sessions/" + session_text + "/messages",
            bj::serialize(bj::object{{"text", "幂等事实"}}),
            {{"Authorization", "Bearer root"}, {"Idempotency-Key", "idem-persist-1"}});
        REQUIRE(replay.result_int() == 202);
        const auto replayed_json = bj::parse(replay.body());
        CHECK(bj::value_to<bool>(replayed_json.at("replayed")));
        CHECK(bj::value_to<std::string>(replayed_json.at("command_id")) == idem_command);
        s.stop();
    }

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_CASE("分组会话段：活动段残尾截断后重启保留已确认消息",
          "[golden][api][grouped][crash]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-api-grouped-crash-tail-" + UlidFactory{}.next().str());
    const auto root = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    const auto peer = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FBW");
    const auto sid1 = SessionId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FF4").value();
    const auto sid2 = SessionId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FF3").value();
    const auto auth = std::vector<std::pair<std::string, std::string>>{
        {"Authorization", "Bearer root"}};

    api::ServerConfig cfg;
    cfg.port = 0;
    cfg.store_root = dir / "seg";
    cfg.snapshot_root = dir / "snap";
    cfg.grouped_session_segments = true;
    cfg.platform_owner = root;
    cfg.session_loops = 1;   // 单分片：两个会话都落在 shard-0 的活动段
    cfg.api_io_threads = 1;
    cfg.tick_period_ms = 20;
    cfg.snapshot_period_ms = 0;
    cfg.max_resident_sessions = 4;

    const auto add_principals = [&](api::Server& s) {
        const auto ensure = [&](const domain::PrincipalId who) {
            if (s.registry().principal(who) != nullptr) return;
            domain::Principal p;
            p.id = p.owner = who;
            REQUIRE(s.registry().add_principal(p).has_value());
        };
        ensure(root);
        ensure(peer);
    };
    const auto post_message = [&](const uint16_t port, const SessionId sid,
                                  const std::string& text, const std::string& key) {
        const auto res = http_call(
            port, http::verb::post, "/v1/sessions/" + sid.str() + "/messages",
            bj::serialize(bj::object{{"text", text}}),
            {{"Authorization", "Bearer root"}, {"Idempotency-Key", key}});
        REQUIRE(res.result_int() == 202);
    };
    const auto wait_messages = [&](const uint16_t port, const SessionId sid,
                                   const std::size_t expected) {
        for (int attempt = 0; attempt < 200; ++attempt) {
            const auto res = http_call(port, http::verb::get,
                                       "/v1/sessions/" + sid.str() + "/messages", {}, auth);
            if (res.result_int() == 200 &&
                bj::parse(res.body()).at("messages").as_array().size() >= expected) {
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        FAIL("history did not reach " << expected << " messages");
    };

    const auto wal = cfg.store_root / "sessions" / "shard-0" / "session.wal";
    {
        auto server = api::Server::create(cfg);
        REQUIRE(server.has_value());
        auto& s = **server;
        add_principals(s);
        domain::Session first;
        first.id = sid1;
        first.owner = root;
        first.canon = "残尾庭院一";
        first.members.push_back({root, domain::SessionRole::Owner, 0});
        first.members.push_back({peer, domain::SessionRole::Member, 0});
        REQUIRE(s.registry().create_session(first).has_value());
        domain::Session second = first;
        second.id = sid2;
        second.canon = "残尾庭院二";
        REQUIRE(s.registry().create_session(second).has_value());
        s.allow(sid1, root);
        s.allow(sid2, root);
        s.identity_shard().publish_now();
        s.auth().register_token("root", root);
        const std::array ids{sid1, sid2};
        REQUIRE(s.bootstrap_host().open_sessions_batch(ids, 0).has_value());
        const auto port = s.start();
        REQUIRE(port.has_value());
        post_message(*port, sid1, "torn-tail-kept", "crash-tail-1");
        wait_messages(*port, sid1, 1);
        s.stop();
    }

    REQUIRE(std::filesystem::is_regular_file(wal));
    const auto before_append = std::filesystem::file_size(wal);
    REQUIRE(before_append > 16u);
    constexpr std::size_t kTornBytes = 7;
    {
        // 只追加 7 个非零字节，远小于一个最小完整组的帧长。这段尾部从未被
        // commit 确认，也没有任何事件经投影对外可见；重开时把它当成撕裂尾
        // 整体丢弃是安全的，而任何已确认消息都位于完整组内，不会随之丢失。
        const std::array<char, kTornBytes> torn{'\x01', '\x02', '\x03', '\x04',
                                                '\x05', '\x06', '\x07'};
        std::ofstream out(wal, std::ios::binary | std::ios::app);
        REQUIRE(out.good());
        out.write(torn.data(), static_cast<std::streamsize>(torn.size()));
        out.close();
        CHECK(out.good());
    }
    CHECK(std::filesystem::file_size(wal) == before_append + kTornBytes);

    {
        auto server = api::Server::create(cfg);
        REQUIRE(server.has_value());
        auto& s = **server;
        add_principals(s);
        s.auth().register_token("root", root);
        const auto port = s.start();
        REQUIRE(port.has_value());
        const auto history = http_call(*port, http::verb::get,
                                       "/v1/sessions/" + sid1.str() + "/messages", {},
                                       auth);
        REQUIRE(history.result_int() == 200);
        const auto parsed = bj::parse(history.body());
        const auto& rows = parsed.at("messages").as_array();
        REQUIRE(rows.size() == 1);
        CHECK(bj::value_to<std::string>(rows[0].at("text")) == "torn-tail-kept");
        // open 阶段只回到追加前的组边界：残尾被截掉，已确认前缀一字节不动。
        CHECK(std::filesystem::file_size(wal) == before_append);
        post_message(*port, sid1, "after-tail-repair", "crash-tail-2");
        wait_messages(*port, sid1, 2);
        s.stop();
    }

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_CASE("分组会话段：完整组 CRC 损坏必须 fail-closed",
          "[golden][api][grouped][crash]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-api-grouped-crash-crc-" + UlidFactory{}.next().str());
    const auto root = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    const auto peer = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FBW");
    const auto sid1 = SessionId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FF4").value();
    const auto sid2 = SessionId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FF3").value();
    const auto auth = std::vector<std::pair<std::string, std::string>>{
        {"Authorization", "Bearer root"}};

    api::ServerConfig cfg;
    cfg.port = 0;
    cfg.store_root = dir / "seg";
    cfg.snapshot_root = dir / "snap";
    cfg.grouped_session_segments = true;
    cfg.platform_owner = root;
    cfg.session_loops = 1;
    cfg.api_io_threads = 1;
    cfg.tick_period_ms = 20;
    cfg.snapshot_period_ms = 0;
    cfg.max_resident_sessions = 4;

    const auto add_principals = [&](api::Server& s) {
        const auto ensure = [&](const domain::PrincipalId who) {
            if (s.registry().principal(who) != nullptr) return;
            domain::Principal p;
            p.id = p.owner = who;
            REQUIRE(s.registry().add_principal(p).has_value());
        };
        ensure(root);
        ensure(peer);
    };
    const auto post_message = [&](const uint16_t port, const SessionId sid,
                                  const std::string& text, const std::string& key) {
        const auto res = http_call(
            port, http::verb::post, "/v1/sessions/" + sid.str() + "/messages",
            bj::serialize(bj::object{{"text", text}}),
            {{"Authorization", "Bearer root"}, {"Idempotency-Key", key}});
        REQUIRE(res.result_int() == 202);
    };
    const auto wait_messages = [&](const uint16_t port, const SessionId sid,
                                   const std::size_t expected) {
        for (int attempt = 0; attempt < 200; ++attempt) {
            const auto res = http_call(port, http::verb::get,
                                       "/v1/sessions/" + sid.str() + "/messages", {}, auth);
            if (res.result_int() == 200 &&
                bj::parse(res.body()).at("messages").as_array().size() >= expected) {
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        FAIL("history did not reach " << expected << " messages");
    };

    const auto wal = cfg.store_root / "sessions" / "shard-0" / "session.wal";
    {
        auto server = api::Server::create(cfg);
        REQUIRE(server.has_value());
        auto& s = **server;
        add_principals(s);
        domain::Session first;
        first.id = sid1;
        first.owner = root;
        first.canon = "完整帧庭院一";
        first.members.push_back({root, domain::SessionRole::Owner, 0});
        first.members.push_back({peer, domain::SessionRole::Member, 0});
        REQUIRE(s.registry().create_session(first).has_value());
        domain::Session second = first;
        second.id = sid2;
        second.canon = "完整帧庭院二";
        REQUIRE(s.registry().create_session(second).has_value());
        s.allow(sid1, root);
        s.allow(sid2, root);
        s.identity_shard().publish_now();
        s.auth().register_token("root", root);
        const std::array ids{sid1, sid2};
        REQUIRE(s.bootstrap_host().open_sessions_batch(ids, 0).has_value());
        const auto port = s.start();
        REQUIRE(port.has_value());
        post_message(*port, sid1, "confirmed-before-corruption", "crash-crc-1");
        wait_messages(*port, sid1, 1);
        s.stop();
    }

    REQUIRE(std::filesystem::is_regular_file(wal));
    const auto clean_size = std::filesystem::file_size(wal);
    REQUIRE(clean_size > 16u);

    // 组布局：u32 size、u64 ordinal、u32 batch count、批内 u32 记录数、
    // 重复的 u32 记录长度 + envelope，最后 u32 CRC。正文从文件头 16 字节之后
    // 开始；逐组按 size 前缀走到最后一个完整组。
    constexpr std::size_t kFileHeaderBytes = 16;
    constexpr std::size_t kU32 = 4;
    constexpr std::size_t kGroupHeaderBytes = 2 * kU32 + 8;   // size + ordinal + batches
    std::vector<char> raw(static_cast<std::size_t>(clean_size));
    {
        std::ifstream in(wal, std::ios::binary);
        REQUIRE(in.good());
        in.read(raw.data(), static_cast<std::streamsize>(raw.size()));
        REQUIRE(in.gcount() == static_cast<std::streamsize>(raw.size()));
    }
    const auto group_bytes_at = [&raw](const std::size_t at) {
        return static_cast<std::uint32_t>(static_cast<unsigned char>(raw[at])) |
               (static_cast<std::uint32_t>(static_cast<unsigned char>(raw[at + 1])) << 8) |
               (static_cast<std::uint32_t>(static_cast<unsigned char>(raw[at + 2])) << 16) |
               (static_cast<std::uint32_t>(static_cast<unsigned char>(raw[at + 3])) << 24);
    };
    std::size_t offset = kFileHeaderBytes;
    std::size_t last_group = kFileHeaderBytes;
    bool framed = false;
    while (offset + kU32 <= raw.size()) {
        const auto bytes = static_cast<std::size_t>(group_bytes_at(offset));
        if (bytes < kGroupHeaderBytes + 2 * kU32 || bytes > raw.size() - offset) break;
        last_group = offset;
        framed = true;
        offset += bytes;
    }
    REQUIRE(framed);
    REQUIRE(offset == raw.size());   // 干净停机的日志必须恰好按组帧结束
    // 翻最后一个完整组 G+20 的字节：G+0..3 是 size 前缀（不动），G+4..15 是
    // 序号/批数，G+16 是批内记录数，G+20 是首条记录的长度前缀。文件长度保持
    // 不变，只有覆盖整组的 CRC 失配——recover_group 先校验 CRC，所以在解析
    // 记录前就失败。完整帧不能像残尾一样丢弃：它可能已被确认并对外可见，
    // 静默回滚等于丢已确认数据，因此必须 fail-closed。
    const auto flip_at = last_group + kGroupHeaderBytes + kU32;
    REQUIRE(flip_at < raw.size());
    {
        std::fstream file(wal, std::ios::binary | std::ios::in | std::ios::out);
        REQUIRE(file.good());
        const auto pos = static_cast<std::streamoff>(flip_at);
        file.seekg(pos);
        char byte = 0;
        file.get(byte);
        REQUIRE(file.good());
        file.seekp(pos);
        file.put(static_cast<char>(static_cast<unsigned char>(byte) ^ 0xFFU));
        REQUIRE(file.good());
    }
    const auto damaged_size = std::filesystem::file_size(wal);
    CHECK(damaged_size == clean_size);

    const auto refused = api::Server::create(cfg);
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().code == "logdb:corrupt");
    CHECK(refused.error().message.find("CRC") != std::string::npos);
    REQUIRE(std::filesystem::exists(wal));
    CHECK(std::filesystem::file_size(wal) == damaged_size);

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_CASE("分组会话段：journal 拓扑与会话循环数不符拒绝启动",
          "[golden][api][grouped][crash]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-api-grouped-crash-topology-" + UlidFactory{}.next().str());
    const auto root = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    const auto peer = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FBW");
    const auto sid1 = SessionId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FF4").value();
    const auto sid2 = SessionId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FF3").value();

    api::ServerConfig cfg;
    cfg.port = 0;
    cfg.store_root = dir / "seg";
    cfg.snapshot_root = dir / "snap";
    cfg.grouped_session_segments = true;
    cfg.platform_owner = root;
    cfg.session_loops = 1;
    cfg.api_io_threads = 1;
    cfg.tick_period_ms = 20;
    cfg.snapshot_period_ms = 0;
    cfg.max_resident_sessions = 4;

    const auto add_principals = [&](api::Server& s) {
        const auto ensure = [&](const domain::PrincipalId who) {
            if (s.registry().principal(who) != nullptr) return;
            domain::Principal p;
            p.id = p.owner = who;
            REQUIRE(s.registry().add_principal(p).has_value());
        };
        ensure(root);
        ensure(peer);
    };

    const auto sessions_root = cfg.store_root / "sessions";
    const auto wal = sessions_root / "shard-0" / "session.wal";
    const auto manifest = sessions_root / "shard-0" / "session.wal.manifest";
    {
        auto server = api::Server::create(cfg);
        REQUIRE(server.has_value());
        auto& s = **server;
        add_principals(s);
        domain::Session first;
        first.id = sid1;
        first.owner = root;
        first.canon = "拓扑庭院一";
        first.members.push_back({root, domain::SessionRole::Owner, 0});
        first.members.push_back({peer, domain::SessionRole::Member, 0});
        REQUIRE(s.registry().create_session(first).has_value());
        domain::Session second = first;
        second.id = sid2;
        second.canon = "拓扑庭院二";
        REQUIRE(s.registry().create_session(second).has_value());
        const std::array ids{sid1, sid2};
        REQUIRE(s.bootstrap_host().open_sessions_batch(ids, 0).has_value());
        const auto port = s.start();
        REQUIRE(port.has_value());
        s.stop();
    }

    REQUIRE(std::filesystem::is_regular_file(wal));
    REQUIRE(std::filesystem::is_regular_file(manifest));
    const auto wal_bytes = std::filesystem::file_size(wal);
    const auto manifest_bytes = std::filesystem::file_size(manifest);

    // shard 目录集是持久化的分区布局事实。用 2 个会话循环打开只有 shard-0 的
    // 存储，会把按 key % loops 路由的会话指向错误分片；这里必须在打开任何
    // journal 之前拒绝，而不是“顺手”新建 shard-1 或改写原日志。
    auto widened = cfg;
    widened.session_loops = 2;
    const auto refused = api::Server::create(widened);
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().code == "api:session-topology");
    CHECK(refused.error().message.find("session_loops") != std::string::npos);
    REQUIRE(std::filesystem::exists(wal));
    REQUIRE(std::filesystem::exists(manifest));
    CHECK(std::filesystem::file_size(wal) == wal_bytes);
    CHECK(std::filesystem::file_size(manifest) == manifest_bytes);
    CHECK_FALSE(std::filesystem::exists(sessions_root / "shard-1"));

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_CASE("共享日志：回执键跨回收激活与重启仍可重放",
          "[golden][api][shared][receipt-lifecycle]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-api-receipt-lifecycle-" + UlidFactory{}.next().str());
    const auto root = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    const auto peer = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FBW");
    const auto sid_a = SessionId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FF2").value();
    const auto sid_b = SessionId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FF3").value();

    api::ServerConfig cfg;
    cfg.port = 0;
    cfg.store_root = dir / "seg";
    cfg.snapshot_root = dir / "snap";
    cfg.shared_session_journal = true;
    cfg.durable_message_receipts = true;
    cfg.platform_owner = root;
    cfg.session_loops = 1;
    cfg.api_io_threads = 2;
    cfg.tick_period_ms = 20;
    cfg.snapshot_period_ms = 0;
    cfg.max_resident_sessions = 1;          // batch assembly leaves B activatable
    cfg.max_receipts_per_session = 4;       // 本用例验"回收后再激活"，需要 life-1 存活

    const auto add_principals = [&](api::Server& s) {
        const auto ensure = [&](const domain::PrincipalId who) {
            if (s.registry().principal(who) != nullptr) return;
            domain::Principal p;
            p.id = p.owner = who;
            REQUIRE(s.registry().add_principal(p).has_value());
        };
        ensure(root);
        ensure(peer);
    };
    const auto make_session = [&](api::Server& s, const SessionId sid, const std::string& canon) {
        if (s.registry().session(sid) != nullptr) return;
        domain::Session sess;
        sess.id = sid;
        sess.owner = root;
        sess.canon = canon;
        sess.members.push_back({root, domain::SessionRole::Owner, 0});
        sess.members.push_back({peer, domain::SessionRole::Member, 0});
        REQUIRE(s.registry().create_session(sess).has_value());
    };
    const auto post = [&](const uint16_t port, const SessionId sid, const std::string& key,
                          const std::string& text) {
        return http_call(port, http::verb::post, "/v1/sessions/" + sid.str() + "/messages",
                         bj::serialize(bj::object{{"text", text}}),
                         {{"Authorization", "Bearer root"},
                          {"X-OLY-Durable-Receipt", "1"},
                          {"Idempotency-Key", key}});
    };
    const auto post_until_202 = [&](const uint16_t port, const SessionId sid,
                                    const std::string& key, const std::string& text) {
        for (int attempt = 0; attempt < 300; ++attempt) {
            const auto res = post(port, sid, key, text);
            if (res.result_int() == 202) return res;
            REQUIRE(res.result_int() == 503);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        FAIL("durable post did not become accepted");
    };
    const auto wait_messages = [&](const uint16_t port, const SessionId sid,
                                   const std::size_t expected) {
        for (int attempt = 0; attempt < 300; ++attempt) {
            const auto res = http_call(port, http::verb::get,
                                       "/v1/sessions/" + sid.str() + "/messages", {},
                                       {{"Authorization", "Bearer root"}});
            if (res.result_int() == 200 &&
                bj::parse(res.body()).at("messages").as_array().size() >= expected) {
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        FAIL("history did not reach expected size");
    };

    std::string first_command;
    {
        auto server = api::Server::create(cfg);
        REQUIRE(server.has_value());
        auto& s = **server;
        add_principals(s);
        make_session(s, sid_a, "回执生命周期 A");
        make_session(s, sid_b, "回执生命周期 B");
        s.allow(sid_a, root);
        s.allow(sid_b, root);
        s.identity_shard().publish_now();
        s.auth().register_token("root", root);
        const std::array ids{sid_a, sid_b};
        REQUIRE(s.bootstrap_host().open_sessions_batch(ids, 0).has_value());
        const auto port = s.start();
        REQUIRE(port.has_value());

        const auto first = post_until_202(*port, sid_a, "life-1", "one");
        first_command = bj::value_to<std::string>(bj::parse(first.body()).at("command_id"));
        REQUIRE(post_until_202(*port, sid_a, "life-2", "two").result_int() == 202);
        wait_messages(*port, sid_a, 2);
        // 会话窗口未满（上限 4）：第三个键照常受理，life-1 因此仍在窗口内。
        REQUIRE(post(*port, sid_a, "life-3", "three").result_int() == 202);

        // B 由批量装配预算标记为可激活；激活它会同步回收 A。
        REQUIRE(post_until_202(*port, sid_b, "life-b", "b-one").result_int() == 202);
        auto& host = s.bootstrap_host();
        for (int attempt = 0; attempt < 300; ++attempt) {
            if (host.resident(sid_b) && !host.resident(sid_a)) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        CHECK(host.resident(sid_b));
        CHECK_FALSE(host.resident(sid_a));

        // A 已被回收，旧键必须先命中回执而不是容量/404；首次可能 503 激活。
        const auto replayed = post_until_202(*port, sid_a, "life-1", "one");
        const auto replayed_json = bj::parse(replayed.body());
        CHECK(bj::value_to<bool>(replayed_json.at("replayed")));
        CHECK(bj::value_to<std::string>(replayed_json.at("command_id")) == first_command);
        s.stop();
    }

    {
        auto server = api::Server::create(cfg);
        REQUIRE(server.has_value());
        auto& s = **server;
        add_principals(s);
        s.auth().register_token("root", root);
        const auto port = s.start();
        REQUIRE(port.has_value());

        const auto replayed = post_until_202(*port, sid_a, "life-1", "one");
        const auto replayed_json = bj::parse(replayed.body());
        CHECK(bj::value_to<bool>(replayed_json.at("replayed")));
        CHECK(bj::value_to<std::string>(replayed_json.at("command_id")) == first_command);
        wait_messages(*port, sid_a, 2);

        const auto conflict = post(*port, sid_a, "life-1", "different");
        CHECK(conflict.result_int() == 409);
        s.stop();
    }

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}
