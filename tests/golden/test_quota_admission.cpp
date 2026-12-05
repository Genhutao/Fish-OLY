// 黄金场景：QuotaTree 接入准入 QuotaLease 阶段（P28 收尾接线，docs/04-engineering.md M2-5）。
//   验收：额度内消息照常入队；超限 → cmd.denied 恰一次（QuotaLease 归因）且
//   零 message.appended；额度归还（repay/expire）后恢复；未接树 = 旁路（既有
//   黄金流不变）；管理面动作（导演/时钟）零成本不受配额约束。
//
// 裁决记录：QuotaLease = 准入时按 UTF-8 字节 consume（单写者纪律下无在途
// 超卖，无需 reserve/commit 两段）；成本只依赖命令本身 → 重放确定。
#include <oly/core/id.hpp>
#include <oly/core/ulid.hpp>
#include <oly/domain/domain.hpp>
#include <oly/events/envelope.hpp>
#include <oly/exec/tick_wheel.hpp>
#include <oly/logdb/store.hpp>
#include <oly/quota/quota_tree.hpp>
#include <oly/session/session_runtime.hpp>

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

using namespace oly;

namespace {

domain::PrincipalId pid_of(std::string_view s) {
    return domain::PrincipalId::from_string(s).value();
}
SessionId sid_of(std::string_view s) {
    return SessionId::from_string(s).value();
}

constexpr const char* kRoot = "01ARZ3NDEKTSV4RRFFQ69G5FAV";
constexpr const char* kAlice = "01ARZ3NDEKTSV4RRFFQ69G5FBW";
constexpr const char* kSess = "01ARZ3NDEKTSV4RRFFQ69G5FDY";
constexpr uint64_t kTickMs = 1000;

void build_world(domain::DomainRegistry& reg) {
    domain::Principal r;
    r.id = r.owner = pid_of(kRoot);
    REQUIRE(reg.add_principal(r).has_value());
    domain::Principal p;
    p.id = pid_of(kAlice);
    p.kind = domain::PrincipalKind::Persona;
    p.owner = pid_of(kRoot);
    REQUIRE(reg.add_principal(p).has_value());
    domain::Session s;
    s.id = sid_of(kSess);
    s.owner = pid_of(kRoot);
    s.canon = "配额庭院。";
    s.members.push_back(domain::Member{s.owner, domain::SessionRole::Owner, 0});
    s.members.push_back(domain::Member{pid_of(kAlice), domain::SessionRole::Member, 0});
    REQUIRE(reg.create_session(s).has_value());
}

session::Command cmd_of(session::CmdAction action, const domain::PrincipalId actor,
                        std::string text = {}, uint64_t n = 0, std::string reason = {}) {
    session::Command c;
    c.id = CommandId::from_bytes(UlidFactory{}.next().bytes());
    c.actor = actor;
    c.action = action;
    c.text = std::move(text);
    c.read_seq = n;
    c.director_kind = std::move(reason);
    return c;
}

struct Fixture {
    std::filesystem::path dir;
    domain::DomainRegistry reg;
    std::optional<logdb::SegmentStore> store;
    exec::TickWheel wheel;
    quota::QuotaTree tree;

    explicit Fixture() {
        dir = std::filesystem::temp_directory_path() /
              ("oly-golden-quotaadm-" + UlidFactory{}.next().str());
        build_world(reg);
        auto s = logdb::SegmentStore::open(
            dir, events::StreamRef{events::StreamKind::Session, sid_of(kSess).bytes()}, 0);
        REQUIRE(s.has_value());
        store = std::move(s.value());
        // 配额树：根 = 世界池 1024；用户子节点 128（P28 授予面）
        tree.set_root(1, 1024);
        REQUIRE(tree.add_child(1, 2, 128).has_value());   // kRoot 用户节点
    }

    ~Fixture() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }

    session::SessionRuntime::Deps deps() {
        session::SessionRuntime::Deps d{reg, *store, wheel, kTickMs, {}};
        d.quota_consume = [this](const domain::PrincipalId /*actor*/, std::uint64_t cost) {
            // 装配映射（测试形态）：会话内全部发言计用户节点 2；
            // 真实装配按 actor 的 on_behalf_of 链根映射（部署拓扑决定）。
            return tree.consume(2, cost);
        };
        return d;
    }
};

std::vector<events::EventEnvelope> dump(logdb::SegmentStore& store) {
    auto all = store.read_range(0, 4096);
    REQUIRE(all.has_value());
    return all.value();
}

std::size_t count_type(const std::vector<events::EventEnvelope>& all, std::string_view type) {
    std::size_t n = 0;
    for (const auto& e : all) {
        if (e.type == type) ++n;
    }
    return n;
}

}   // namespace

TEST_CASE("P28 准入配额：超限拒绝恰一次 + 归还后恢复 + 管理面零成本", "[p28adm]") {
    Fixture fx;
    auto rt = session::SessionRuntime::create(sid_of(kSess), fx.deps(), 0);
    REQUIRE(rt.has_value());

    const auto alice = pid_of(kAlice);
    // 额度 128 字节：每条 50 字节 → 2 条入队（100），第 3 条超限拒绝
    const std::string msg(50, 'a');
    REQUIRE(rt->enqueue(cmd_of(session::CmdAction::SendMessage, alice, msg)) ==
            session::SessionRuntime::Enqueue::Ok);
    REQUIRE(rt->enqueue(cmd_of(session::CmdAction::SendMessage, alice, msg)) ==
            session::SessionRuntime::Enqueue::Ok);
    REQUIRE(rt->enqueue(cmd_of(session::CmdAction::SendMessage, alice, msg)) ==
            session::SessionRuntime::Enqueue::Ok);
    REQUIRE(rt->drain(64).value() > 0);

    const auto all = dump(*fx.store);
    CHECK(count_type(all, "message.appended") == 2);   // 前两条入队
    CHECK(count_type(all, "cmd.denied") == 1);         // 第三条恰一次拒绝
    // 归因面：denial 原因 = quota:lease-denied（payload 文本）
    for (const auto& e : all) {
        if (e.type == "cmd.denied") {
            const std::string text(reinterpret_cast<const char*>(e.payload_bin.data()),
                                   e.payload_bin.size());
            CHECK(text.find("quota:lease-denied") != std::string::npos);
        }
    }
    CHECK(fx.tree.view(2).consumed == 100);   // 只有成功入队者扣减

    // 管理面动作零成本：额度耗尽下导演注入/时钟命令不受限
    CHECK(fx.tree.view(2).limit - fx.tree.view(2).consumed < 50);   // 余量不足一条消息
    REQUIRE(rt->enqueue(cmd_of(session::CmdAction::DirectorInject, pid_of(kRoot),
                                  "导演注入不受配额约束。")) ==
            session::SessionRuntime::Enqueue::Ok);
    REQUIRE(rt->enqueue(cmd_of(session::CmdAction::ClockFastForward, pid_of(kRoot),
                                  "tick-jump", 5)) ==
            session::SessionRuntime::Enqueue::Ok);
    (void)rt->drain(64);
    CHECK(count_type(dump(*fx.store), "cmd.denied") == 1);   // 管理面零拒绝

    // 恢复路径 = P28 窗口再平衡：准入扣减是实销（consume 不回退——"归还"
    // 只作用于借入租约），额度救济走消费 EMA 对父余量的倾斜
    REQUIRE(fx.tree.rebalance(1, 1000, 0));
    CHECK(fx.tree.view(2).limit > 128);
    REQUIRE(rt->enqueue(cmd_of(session::CmdAction::SendMessage, alice, msg)) ==
            session::SessionRuntime::Enqueue::Ok);
    (void)rt->drain(64);
    CHECK(count_type(dump(*fx.store), "message.appended") == 3);
    CHECK(count_type(dump(*fx.store), "cmd.denied") == 1);   // 无新增拒绝
}

TEST_CASE("P28 旁路：未接树 = 既有黄金流不变", "[p28adm]") {
    Fixture fx;
    auto d = fx.deps();
    d.quota_consume = nullptr;   // 未接（既有装配形态）
    auto rt = session::SessionRuntime::create(sid_of(kSess), d, 0);
    REQUIRE(rt.has_value());

    const auto alice = pid_of(kAlice);
    const std::string msg(50, 'b');
    for (int i = 0; i < 5; ++i) {
        REQUIRE(rt->enqueue(cmd_of(session::CmdAction::SendMessage, alice, msg)) ==
                session::SessionRuntime::Enqueue::Ok);
    }
    (void)rt->drain(64);
    const auto all = dump(*fx.store);
    CHECK(count_type(all, "message.appended") == 5);   // 无配额拦截
    CHECK(count_type(all, "cmd.denied") == 0);
}
