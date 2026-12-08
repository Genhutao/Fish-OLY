// L1 迁移装配层（01 §9 / docs/03 §4）：运行期跨分片交接 + 路由改绑。
//
// 这是迁移协议在**真实多 loop** 下的形态（协议本体已在 test_migrate_state 覆盖）：
//   源 loop：begin_migration（落 out 事实 + 冻结）→ 摘除 runtime/store → 改绑
//   目标 loop：recover（同目录新 store 实例）→ finish_migration（import + 落 in 事实）
// 断言重心是"装配层没撒谎"：路由真的改了、会话真的换分片了、命令在新落点执行、
// 事件流里两条事实的 cutoff/digest 两侧逐字相同。
#include <oly/core/ulid.hpp>
#include <oly/domain/domain.hpp>
#include <oly/events/envelope.hpp>
#include <oly/exec/loop_pool.hpp>
#include <oly/logdb/store.hpp>
#include <oly/session/migration.hpp>
#include <oly/session/shard.hpp>

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <future>
#include <string>
#include <thread>
#include <vector>

using namespace oly;

namespace {

domain::PrincipalId pid_of(std::string_view s) {
    return domain::PrincipalId::from_string(s).value();
}

// 测试专用等待：条件只用**读面**判定（resident/is_migrating 都是 RCU 快照）。
// 绝不在等待里读运行时状态——那是与被测 loop 的 data race。
bool wait_until(const std::function<bool()>& fn, const int tries = 300) {
    for (int i = 0; i < tries; ++i) {
        if (fn()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

}   // namespace

TEST_CASE("迁移装配：运行期跨分片交接与路由改绑", "[golden][migrate][host]") {
    const auto root_dir = std::filesystem::temp_directory_path() /
                          ("oly-migrate-host-" + UlidFactory{}.next().str());
    const auto store_root = root_dir / "seg";
    const auto snap_root = root_dir / "snap";

    domain::DomainRegistry reg;
    const auto root = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    const auto alice = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FBW");
    const auto sess = SessionId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FDY").value();
    {
        domain::Principal r;
        r.id = r.owner = root;
        REQUIRE(reg.add_principal(r).has_value());
        domain::Principal a;
        a.id = alice;
        a.kind = domain::PrincipalKind::Persona;
        a.owner = root;
        REQUIRE(reg.add_principal(a).has_value());
        REQUIRE(reg.add_persona(alice, root, domain::CardBody{"苍月千鹤", "锚", ""}).has_value());
        domain::Session s;
        s.id = sess;
        s.owner = root;
        s.canon = "月下庭院。";
        s.members.push_back(domain::Member{root, domain::SessionRole::Owner, 0});
        s.members.push_back(domain::Member{alice, domain::SessionRole::Member, 0});
        REQUIRE(reg.create_session(s).has_value());
    }

    auto pool = exec::LoopPool::create(4);
    REQUIRE(pool.has_value());
    auto snapshot = std::make_shared<const domain::IdentitySnapshot>(reg.identity_snapshot(1));
    session::IdentitySource id_src = [snap = std::move(snapshot)] { return snap; };
    session::Host::Deps hd{*pool, reg, std::move(id_src), 50, store_root, snap_root};
    auto host = session::Host::create(hd);
    REQUIRE(host.has_value());
    REQUIRE(host->shard_count() == 4);

    REQUIRE(host->create_session(sess, 0).has_value());
    // 装配期挂驱动（不随 Shard deps 走，必须随迁移一起搬）
    std::vector<std::string> lines;
    for (int i = 1; i <= 8; ++i) lines.push_back("第" + std::to_string(i) + "句");
    REQUIRE(host->attach_autonomy(sess, alice,
                                  std::make_unique<session::ScriptedDriver>(lines, 1, 0)));
    // 默认路由 = M0 取模，不写路由表（路由表只保存迁移偏离项）。
    const auto from = host->loop_of(sess);
    REQUIRE(from.has_value());
    CHECK(*from == session::SessionRuntime::key(sess) % 4);
    CHECK(host->route_count() == 0);

    const std::size_t target = (*from + 2) % 4;
    const auto load_from_before = host->shard(*from).load();
    const auto load_target_before = host->shard(target).load();

    host->start();
    // 先让脚本驱动说几句（迁移时游标已有进度，迁移后才能验证"接续"而非"重头"）
    std::this_thread::sleep_for(std::chrono::milliseconds(180));

    // 同分片迁移 = 未受理（不是错误，是"无需迁移"）
    CHECK_FALSE(host->migrate_session(sess, *from, root, [](Result<void>) {}));

    // ── 跨分片迁移：等 done（在目标 loop 线程执行）──────────────────
    std::promise<std::pair<bool, std::string>> pr;
    auto fut = pr.get_future();
    REQUIRE(host->migrate_session(sess, target, root,
                                  [&pr](Result<void> r) {
                                      pr.set_value({r.has_value(),
                                                    r.has_value() ? std::string{}
                                                                  : r.error().code});
                                  }));
    REQUIRE(fut.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    const auto [ok, code] = fut.get();
    INFO("migrate error code: " << code);
    REQUIRE(ok);

    // ── 路由与归属都真的换了 ──────────────────────────────────────
    CHECK(host->loop_of(sess).value_or(999) == target);
    // 驻留判定走 RCU 读面（跨线程读 sessions_ 是 data race，测试也不例外）
    const auto key = session::SessionRuntime::key(sess);
    CHECK_FALSE(host->shard(*from).resident(key));
    REQUIRE(host->shard(target).resident(key));
    // 窗口已关：搬迁完成后不该残留"正在搬"
    CHECK_FALSE(host->is_migrating(sess));
    CHECK(host->resident(sess));
    CHECK(host->shard(*from).load() == load_from_before - 1);
    CHECK(host->shard(target).load() == load_target_before + 1);
    // 预算表核算：迁移只改"会话落在哪个 loop"，不改分片数，也不改线程数
    // （线程数 = 分片数，装配期定容）。这条断言防的是"随手把迁移实现成扩缩容"。
    CHECK(host->shard_count() == 4);
    CHECK(pool->size() == 4);

    // ── 新落点确实能受理命令（不是"搬过去了但接不上"）──────────────
    // 注意：运行期不读 registry 投影（loop 线程正在写），留到 stop() 后断言。
    session::Command cmd;
    cmd.id = CommandId::from_bytes(UlidFactory{}.next().bytes());
    cmd.actor = root;
    cmd.action = session::CmdAction::SendMessage;
    cmd.text = "迁移之后还在吗？";
    REQUIRE(host->post(sess, cmd));
    std::this_thread::sleep_for(std::chrono::milliseconds(300));   // 等目标分片拍泵受理 + 驱动续演

    host->stop();

    // ── 驱动随状态一起搬：迁移后角色继续按脚本**接续**发言 ─────────────
    // 这是本批的核心断言：若装配物没搬，目标侧没有任何 driver，迁移后不会再
    // 产生一条新消息（事件流完好、队列也在，只是"没人说话"）；若驱动从头上
    // 开始，会出现重复的"第1句"——两种失败都会让下面的顺序断言红。
    std::vector<std::string> spoken;
    bool has_user = false;
    for (const auto& m : reg.session(sess)->messages) {
        if (m.text.rfind("第", 0) == 0) spoken.push_back(m.text);
        if (m.text == "迁移之后还在吗？") has_user = true;
    }
    CHECK(has_user);
    REQUIRE(spoken.size() >= 4);   // 迁移前若干句 + 迁移后至少一句
    for (std::size_t i = 0; i < spoken.size() && i < lines.size(); ++i) {
        CAPTURE(i, spoken[i]);
        CHECK(spoken[i] == lines[i]);   // 严格按脚本序（重复/中断都会暴露）
    }

    // ── 事件流：created + out + message + in（顺序由事实决定）────────
    {
        auto store = logdb::SegmentStore::open(
            store_root / sess.str(),
            events::StreamRef{events::StreamKind::Session, sess.bytes()}, 0);
        REQUIRE(store.has_value());
        const auto all = store->read_range(0, 10000);
        REQUIRE(all.has_value());
        uint64_t expect = 0;
        for (const auto& e : all.value()) REQUIRE(e.seq == expect++);

        const events::EventEnvelope* out_ev = nullptr;
        const events::EventEnvelope* in_ev = nullptr;
        for (const auto& e : all.value()) {
            if (e.type == session::migration::kMigrateOut) out_ev = &e;
            if (e.type == session::migration::kMigrateIn) in_ev = &e;
        }
        REQUIRE(out_ev != nullptr);
        REQUIRE(in_ev != nullptr);
        CHECK(out_ev->command.is_nil());   // 审计事实不污染幂等集
        CHECK(in_ev->command.is_nil());
        const auto po = session::migration::decode_out(out_ev->payload_bin);
        const auto pi = session::migration::decode_in(in_ev->payload_bin);
        REQUIRE(po.has_value());
        REQUIRE(pi.has_value());
        CHECK(po->target_loop == target);
        CHECK(pi->from_loop == *from);
        // 两侧 cutoff/digest 逐字相同 = "搬的是同一段历史"
        CHECK(po->cutoff_seq == pi->cutoff_seq);
        CHECK(po->state_digest == pi->state_digest);
        // out 在 in 之前（先交出、后接管）
        CHECK(out_ev->seq < in_ev->seq);
    }
}

// 运维恢复（L1 剩余项）：迁移失败或停机后，会话只在磁盘——事件流完好、内存态没了。
// 本用例把会话从运行态摘除（模拟该状态），再用运维入口拉回来，断言"磁盘能重建"。
TEST_CASE("运维恢复：只在磁盘的会话可被拉回运行态", "[golden][migrate][host][recover]") {
    const auto root_dir = std::filesystem::temp_directory_path() /
                          ("oly-recover-host-" + UlidFactory{}.next().str());
    const auto store_root = root_dir / "seg";
    const auto snap_root = root_dir / "snap";

    domain::DomainRegistry reg;
    const auto root = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    const auto alice = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FBW");
    const auto sess = SessionId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FDY").value();
    {
        domain::Principal r;
        r.id = r.owner = root;
        REQUIRE(reg.add_principal(r).has_value());
        // I1：会话至少两名成员（不能自言自语）；恢复只需成员表，不挂驱动。
        domain::Principal a;
        a.id = alice;
        a.kind = domain::PrincipalKind::Persona;
        a.owner = root;
        REQUIRE(reg.add_principal(a).has_value());
        domain::Session s;
        s.id = sess;
        s.owner = root;
        s.canon = "月下庭院。";
        s.members.push_back(domain::Member{root, domain::SessionRole::Owner, 0});
        s.members.push_back(domain::Member{alice, domain::SessionRole::Member, 0});
        REQUIRE(reg.create_session(s).has_value());
    }

    auto pool = exec::LoopPool::create(2);
    REQUIRE(pool.has_value());
    auto snapshot = std::make_shared<const domain::IdentitySnapshot>(reg.identity_snapshot(1));
    session::IdentitySource id_src = [snap = std::move(snapshot)] { return snap; };
    session::Host::Deps hd{*pool, reg, std::move(id_src), 50, store_root, snap_root};
    auto host = session::Host::create(hd);
    REQUIRE(host.has_value());
    REQUIRE(host->create_session(sess, 0).has_value());
    const auto shard_idx = host->loop_of(sess);
    REQUIRE(shard_idx.has_value());

    host->start();
    // 先产生一条已落盘的消息：恢复后必须能从事件流重建它（证明复的是磁盘上的历史）
    session::Command c;
    c.id = CommandId::from_bytes(UlidFactory{}.next().bytes());
    c.actor = root;
    c.action = session::CmdAction::SendMessage;
    c.text = "恢复前的消息";
    REQUIRE(host->post(sess, c));
    std::this_thread::sleep_for(std::chrono::milliseconds(300));

    // ── 摘除运行时与段存储 = 会话"只在磁盘"（迁移失败后就是这个状态）──
    {
        session::Shard* sh = &host->shard_mut(*shard_idx);
        std::promise<void> p;
        auto f = p.get_future();
        boost::asio::post(sh->io(), [sh, &p, sess] {
            (void)sh->drop_session(sess);
            p.set_value();
        });
        REQUIRE(f.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    }
    CHECK_FALSE(host->resident(sess));
    // 关键区分：不驻留**但不是**在搬——读面必须给出这个差别，否则客户端会把它
    // 当作"迁移中"无限重试，而实际该走运维恢复。
    CHECK_FALSE(host->is_migrating(sess));
    CHECK(host->loop_of(sess) == shard_idx);   // 路由仍在（磁盘归属未变）

    // ── 运维恢复 ──────────────────────────────────────────────────
    std::atomic<bool> finished{false};
    std::atomic<bool> recovered{false};
    REQUIRE(host->recover_async(sess, [&](Result<void> r) {
        recovered.store(r.has_value());
        finished.store(true);
    }));
    REQUIRE(wait_until([&] { return finished.load(); }));
    CHECK(recovered.load());
    CHECK(host->resident(sess));
    CHECK_FALSE(host->is_migrating(sess));

    // 已驻留再恢复 = 失败可见（底层不静默忽略：报 session:exists，由 REST 层
    // 翻译成 409；若底层静默成功，运维就无从知道"这次恢复什么也没做"）
    std::atomic<bool> again_done{false};
    std::atomic<bool> again_ok{true};
    (void)host->recover_async(sess, [&](Result<void> r) {
        again_ok.store(r.has_value());
        again_done.store(true);
    });
    REQUIRE(wait_until([&] { return again_done.load(); }));
    CHECK_FALSE(again_ok.load());

    host->stop();

    // 恢复后投影含恢复前已落盘的消息（从事件流重放，不是内存残留）
    bool found = false;
    for (const auto& m : reg.session(sess)->messages) {
        if (m.text == "恢复前的消息") found = true;
    }
    CHECK(found);
}
