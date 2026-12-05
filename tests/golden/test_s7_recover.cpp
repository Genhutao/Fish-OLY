// S7 恢复会话装配的高层回归（docs/04-engineering.md P1 正确性项）。
//
// recover_session 与 create_session 是两条独立装配路径（shard.cpp:57 与 :89）。
// 此前修过「恢复会话漏接 writer/post_to_loop」，其后果不是崩溃而是**静默降级**：
// 恢复后的会话退到进程级默认车道（失去本分片的组提交归属），且完成回调不回本
// loop（on_commit 在 writer 线程上外送 → WS 事件跨线程）。
//
// 这种缺陷只能靠「恢复后的写必须走到注入的车道」证伪，故本用例用独立
// WriterLane 实例 + 其 stats() 作探针：恢复的会话写了一批，该车道 batches
// 必须增加；若退回默认车道，探针计数恒 0。
#include <oly/core/ulid.hpp>
#include <oly/domain/domain.hpp>
#include <oly/exec/loop_pool.hpp>
#include <oly/exec/writer_lane.hpp>
#include <oly/session/autonomy.hpp>
#include <oly/session/shard.hpp>

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace oly;

namespace {

domain::PrincipalId pid_of(std::string_view s) {
    return domain::PrincipalId::from_string(s).value();
}

}   // namespace

TEST_CASE("S7：recover_session 装配——恢复会话共用注入的 writer 车道",
          "[golden][session][s7]") {
    const auto root_dir = std::filesystem::temp_directory_path() /
                          ("oly-s7-" + UlidFactory{}.next().str());
    const auto store_root = root_dir / "seg";
    const auto snap_root = root_dir / "snap";
    constexpr uint64_t kPeriod = 100;

    UlidFactory ulids([] {
        static uint64_t ms = 1'600'000'000'000ull;
        return ms++;
    });
    const auto sid = SessionId::from_bytes(ulids.next().bytes());
    const auto root = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    const auto alice = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FBW");

    const auto build_world = [&](domain::DomainRegistry& reg) {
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
        s.id = sid;
        s.owner = root;
        s.canon = "月下庭院。";
        s.members.push_back(domain::Member{root, domain::SessionRole::Owner, 0});
        s.members.push_back(domain::Member{alice, domain::SessionRole::Member, 0});
        REQUIRE(reg.create_session(s).has_value());
    };

    // ── 阶段 A：新建 → 若干拍（created + 若干消息落盘）─────────────────
    uint64_t seq_after_a = 0;
    {
        domain::DomainRegistry reg;
        build_world(reg);
        auto pool = exec::LoopPool::create(1);
        REQUIRE(pool.has_value());
        auto snap = std::make_shared<const domain::IdentitySnapshot>(reg.identity_snapshot(1));
        session::IdentitySource id_src = [s = std::move(snap)] { return s; };

        exec::WriterLane lane;   // 探针车道
        session::Host::Deps hd{*pool, reg, std::move(id_src), kPeriod, store_root, snap_root,
                               nullptr, &lane};
        auto host = session::Host::create(hd);
        REQUIRE(host.has_value());

        auto rt = host->create_session(sid, 0);
        REQUIRE(rt.has_value());
        // 脚本给足行数：拍驱动的提交是按拍合批的，行数不足会让驱动提前耗尽、
        // 后续拍 items=0（那就测不到写路径了）
        const std::vector<std::string> lines{
            "一。", "二。", "三。", "四。", "五。", "六。", "七。", "八。",
            "九。", "十。", "十一。", "十二。"};
        rt.value()->attach_autonomy(alice,
                                    std::make_unique<session::ScriptedDriver>(lines, 1, 0));
        host->start();
        std::this_thread::sleep_for(std::chrono::milliseconds(kPeriod * 5 + kPeriod * 20));
        host->stop();

        seq_after_a = host->session(sid)->committed_seq();
        REQUIRE(seq_after_a > 5);            // created + 至少 5 条消息
        REQUIRE(lane.stats().batches > 0);   // 阶段 A 确实走了注入车道
        REQUIRE(lane.stats().groups > 0);
    }

    // ── 阶段 B：恢复 → 继续若干拍 ─────────────────────────────────────
    {
        domain::DomainRegistry reg;
        build_world(reg);
        auto pool = exec::LoopPool::create(1);
        REQUIRE(pool.has_value());
        auto snap = std::make_shared<const domain::IdentitySnapshot>(reg.identity_snapshot(1));
        session::IdentitySource id_src = [s = std::move(snap)] { return s; };

        exec::WriterLane lane;   // 全新车道：本阶段计数从 0 起
        REQUIRE(lane.stats().batches == 0);

        session::Host::Deps hd{*pool, reg, std::move(id_src), kPeriod, store_root, snap_root,
                               nullptr, &lane};
        auto host = session::Host::create(hd);
        REQUIRE(host.has_value());

        // 关键：恢复路径。装配若漏接 writer，后续写落到 default_writer_lane，
        // 本车道 batches 恒 0 —— 下列断言即红（可证伪）。
        auto rt = host->recover_session(sid, 0);
        REQUIRE(rt.has_value());
        REQUIRE(rt.value()->committed_seq() == seq_after_a);   // 重放已追平 head
        // 恢复会话的重放不产生新写：车道尚未被触碰
        REQUIRE(lane.stats().batches == 0);

        const std::vector<std::string> lines{"甲。", "乙。", "丙。", "丁。", "戊。", "己。"};
        rt.value()->attach_autonomy(alice,
                                    std::make_unique<session::ScriptedDriver>(lines, 1, 0));
        host->start();
        std::this_thread::sleep_for(std::chrono::milliseconds(kPeriod * 5 + kPeriod * 20));
        host->stop();

        // 恢复后的会话必须推进 head，且**通过注入车道**落盘
        REQUIRE(host->session(sid)->committed_seq() > seq_after_a);
        REQUIRE(lane.stats().batches > 0);
        REQUIRE(lane.stats().syncs > 0);
        // 摊销有效：批数 ≥ 收口数（聚合窗起作用时严格大于）
        REQUIRE(lane.stats().batches >= lane.stats().syncs);
    }

    std::error_code ec;
    std::filesystem::remove_all(root_dir, ec);
}