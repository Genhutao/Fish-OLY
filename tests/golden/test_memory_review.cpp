// 记忆审阅闭环（02 §5.4）：人工覆盖 = 事实，不是就地改库。
//
// 设计要点（也是本用例要钉死的三件事）：
//   ① 审阅落 `memory.reviewed` 事实 → 可重放、可审计；效果由记忆单写者应用；
//   ② 覆盖按**内容指纹**挂接 → 重启后候选重新归纳出来时覆盖自动复效
//      （人工劳动永不丢失，与"候选何时产出"无关）；
//   ③ 权限 = 会话 Owner（记忆跨会话长期生效，不能下放给 Admin）。
#include <oly/core/ulid.hpp>
#include <oly/domain/domain.hpp>
#include <oly/logdb/store.hpp>
#include <oly/memory/memory_writer.hpp>
#include <oly/session/shard.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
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
SessionId sid_of(std::string_view s) {
    return SessionId::from_string(s).value();
}

constexpr const char* kRoot = "01ARZ3NDEKTSV4RRFFQ69G5FAV";
constexpr const char* kAlice = "01ARZ3NDEKTSV4RRFFQ69G5FBW";
constexpr const char* kSess = "01ARZ3NDEKTSV4RRFFQ69G5FDY";

void build_world(domain::DomainRegistry& reg) {
    domain::Principal r;
    r.id = r.owner = pid_of(kRoot);
    REQUIRE(reg.add_principal(r).has_value());
    domain::Principal a;
    a.id = pid_of(kAlice);
    a.kind = domain::PrincipalKind::Persona;
    a.owner = pid_of(kRoot);
    REQUIRE(reg.add_principal(a).has_value());
    REQUIRE(reg.add_persona(pid_of(kAlice), pid_of(kRoot),
                            domain::CardBody{"苍月千鹤", "锚", ""})
                .has_value());
    domain::Session s;
    s.id = sid_of(kSess);
    s.owner = pid_of(kRoot);
    s.canon = "月下庭院。";
    s.members.push_back(domain::Member{pid_of(kRoot), domain::SessionRole::Owner, 0});
    s.members.push_back(domain::Member{pid_of(kAlice), domain::SessionRole::Member, 0});
    REQUIRE(reg.create_session(s).has_value());
}

session::IdentitySource snapshot_of(domain::DomainRegistry& reg) {
    auto snap = std::make_shared<const domain::IdentitySnapshot>(reg.identity_snapshot(1));
    return [s = std::move(snap)] { return s; };
}

MemoryId id_of(const memory::LongTermEntry& e) {
    const auto fp = memory::fingerprint(e);
    Ulid::Bytes b{};
    std::copy_n(fp.bytes.begin(), 16, b.begin());
    return MemoryId::from_bytes(b);
}

memory::LongTermEntry candidate(const std::string& content, const uint64_t seq) {
    memory::LongTermEntry e;
    e.owner = pid_of(kRoot);
    e.persona = pid_of(kAlice);
    e.session = sid_of(kSess);
    e.kind = memory::EntryKind::Summary;
    e.content = content;
    e.importance = 0.5;
    e.source_seqs = {seq};
    e.observed_seq = seq;
    e.valid = memory::TimeRange{seq, ~0ull};
    e.id = id_of(e);
    return e;
}

// 事实面断言走运行时的观测读面（read_window）：不另开段存储句柄读同一目录。
std::size_t count_type(const session::SessionRuntime& rt, std::string_view type) {
    const auto win = rt.read_window(0, 4096);
    std::size_t n = 0;
    for (const auto& e : win.events) {
        if (e.type == type) ++n;
    }
    return n;
}

session::Command review_cmd(domain::PrincipalId actor, const ContentId& target,
                            memory::ReviewOp op, std::string text) {
    session::Command c;
    c.id = CommandId::from_bytes(UlidFactory{}.next().bytes());
    c.actor = actor;
    c.action = session::CmdAction::ReviewMemory;
    c.memory_review.target = target;
    c.memory_review.op = op;
    c.text = std::move(text);
    return c;
}

}   // namespace

TEST_CASE("记忆审阅：编辑覆盖落事实、立刻生效，且重启后自动复效", "[golden][memory][review]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-review-" + UlidFactory{}.next().str());
    const auto seg = dir / "seg";
    const auto snaps = dir / "snap";
    const auto sid = sid_of(kSess);

    domain::DomainRegistry reg;
    build_world(reg);

    memory::Store store;
    memory::MemoryWriter writer(store);
    const auto entry = candidate("青石上落了一片桂叶", 2);
    REQUIRE(store.submit_candidates(std::span{&entry, 1}) == 1);
    store.publish();
    const auto target = memory::fingerprint(entry);
    REQUIRE(store.candidate_count() == 1);

    // ── 第一段：会话内提交审阅命令（owner）────────────────────────────
    {
        auto pool = exec::LoopPool::create(1);
        REQUIRE(pool.has_value());
        session::Host::Deps hd{*pool, reg, snapshot_of(reg), 50, seg, snaps};
        hd.memory = &store;
        hd.memory_writer = &writer;
        auto host = session::Host::create(hd);
        REQUIRE(host.has_value());
        auto created = host->create_session(sid, 0);
        REQUIRE(created.has_value());
        auto* rt = *created;

        REQUIRE(rt->enqueue(review_cmd(pid_of(kRoot), target, memory::ReviewOp::Edit,
                                       "青石上落了一片干枯的桂叶"))
                == session::SessionRuntime::Enqueue::Ok);
        (void)rt->drain(64);
        writer.wait_idle();

        REQUIRE(count_type(*rt, "memory.reviewed") == 1);
        REQUIRE(store.overlay_count() == 1);

        const auto view = store.view();
        REQUIRE(view != nullptr);
        REQUIRE(view->entry_count() == 1);
        // 读面：审阅面靠这三项拿到 target、判断现状、标记已审
        REQUIRE(view->active_at(0));
        REQUIRE(view->fingerprint_at(0) == target);
        REQUIRE(view->reviewed_at(0));
        const PrincipalId rooms[]{pid_of(kRoot)};
        std::vector<memory::Recalled> hits;
        view->recall(pid_of(kAlice), rooms, "桂叶", 2, 4, hits);
        REQUIRE(hits.size() == 1);
        REQUIRE(hits.front().content == "青石上落了一片干枯的桂叶");   // 覆盖生效
        REQUIRE(hits.front().reviewed);

        (void)rt->quiesce();
    }

    // ── 第二段：重启（新 Store + 同目录恢复）→ 只剩事实，覆盖靠重放回来 ──
    {
        memory::Store fresh;
        memory::MemoryWriter writer2(fresh);
        auto pool = exec::LoopPool::create(1);
        REQUIRE(pool.has_value());
        session::Host::Deps hd{*pool, reg, snapshot_of(reg), 50, seg, snaps};
        hd.memory = &fresh;
        hd.memory_writer = &writer2;
        auto host = session::Host::create(hd);
        REQUIRE(host.has_value());
        auto rr = host->recover_session(sid, 0);
        REQUIRE(rr.has_value());
        REQUIRE(*rr != nullptr);
        auto* rt = *rr;

        // 恢复时把审阅作为"待挂覆盖"入册（候选还没重新归纳出来）
        writer2.wait_idle();
        REQUIRE(fresh.overlay_count() == 1);

        // 模拟 attach 时的反思重算：同一条候选重新入册 → 覆盖按指纹自动挂接
        REQUIRE(fresh.submit_candidates(std::span{&entry, 1}) == 1);
        fresh.publish();
        const auto view = fresh.view();
        REQUIRE(view != nullptr);
        const PrincipalId rooms[]{pid_of(kRoot)};
        std::vector<memory::Recalled> hits;
        view->recall(pid_of(kAlice), rooms, "桂叶", 2, 4, hits);
        REQUIRE(hits.size() == 1);
        REQUIRE(hits.front().content == "青石上落了一片干枯的桂叶");   // 人工劳动回来了
        REQUIRE(hits.front().reviewed);

        (void)rt->quiesce();
    }

    writer.shutdown();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_CASE("记忆审阅：非 Owner 被拒（denied 事实，覆盖层不产生）", "[golden][memory][review]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-review-deny-" + UlidFactory{}.next().str());
    const auto seg = dir / "seg";
    const auto snaps = dir / "snap";
    const auto sid = sid_of(kSess);

    domain::DomainRegistry reg;
    build_world(reg);

    memory::Store store;
    memory::MemoryWriter writer(store);
    const auto entry = candidate("夜风起了", 2);
    REQUIRE(store.submit_candidates(std::span{&entry, 1}) == 1);
    store.publish();

    auto pool = exec::LoopPool::create(1);
    REQUIRE(pool.has_value());
    session::Host::Deps hd{*pool, reg, snapshot_of(reg), 50, seg, snaps};
    hd.memory = &store;
    hd.memory_writer = &writer;
    auto host = session::Host::create(hd);
    REQUIRE(host.has_value());
    auto created = host->create_session(sid, 0);
    REQUIRE(created.has_value());
    auto* rt = *created;

    // Alice 是成员但不是 Owner：审阅必须被权限闸拒绝
    REQUIRE(rt->enqueue(review_cmd(pid_of(kAlice), memory::fingerprint(entry),
                                   memory::ReviewOp::Edit, "篡改"))
            == session::SessionRuntime::Enqueue::Ok);
    (void)rt->drain(64);
    writer.wait_idle();

    REQUIRE(store.overlay_count() == 0);
    REQUIRE(count_type(*rt, "cmd.denied") >= 1);

    (void)rt->quiesce();
    writer.shutdown();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_CASE("记忆审阅：Edit→Delete→Restore 重启后仍保修订（字段级可重放）",
          "[golden][memory][review]") {
    // 证伪"restore = 移除覆盖键"方案：若那样实现，重启后 Delete 事实重放会
    // 让删除复活，且 Edit 的修订早已被整条替换冲掉。字段级折叠 + 显式 Restore
    // 两条事实各自只写自己的位，重放后 deleted=false 且 content 仍是修订版。
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-review-restore-" + UlidFactory{}.next().str());
    const auto seg = dir / "seg";
    const auto snaps = dir / "snap";
    const auto sid = sid_of(kSess);

    domain::DomainRegistry reg;
    build_world(reg);

    memory::Store store;
    memory::MemoryWriter writer(store);
    const auto entry = candidate("青石上落了一片桂叶", 2);
    REQUIRE(store.submit_candidates(std::span{&entry, 1}) == 1);
    store.publish();
    const auto target = memory::fingerprint(entry);

    {
        auto pool = exec::LoopPool::create(1);
        REQUIRE(pool.has_value());
        session::Host::Deps hd{*pool, reg, snapshot_of(reg), 50, seg, snaps};
        hd.memory = &store;
        hd.memory_writer = &writer;
        auto host = session::Host::create(hd);
        REQUIRE(host.has_value());
        auto created = host->create_session(sid, 0);
        REQUIRE(created.has_value());
        auto* rt = *created;

        // 改 → 删 → 救回：三条事实依次落盘
        REQUIRE(rt->enqueue(review_cmd(pid_of(kRoot), target, memory::ReviewOp::Edit,
                                       "青石上落了一片干枯的桂叶"))
                == session::SessionRuntime::Enqueue::Ok);
        (void)rt->drain(64);
        REQUIRE(rt->enqueue(review_cmd(pid_of(kRoot), target, memory::ReviewOp::Delete, ""))
                == session::SessionRuntime::Enqueue::Ok);
        (void)rt->drain(64);
        REQUIRE(rt->enqueue(review_cmd(pid_of(kRoot), target, memory::ReviewOp::Restore, ""))
                == session::SessionRuntime::Enqueue::Ok);
        (void)rt->drain(64);
        writer.wait_idle();

        REQUIRE(count_type(*rt, "memory.reviewed") == 3);
        const PrincipalId rooms[]{pid_of(kRoot)};
        std::vector<memory::Recalled> hits;
        store.view()->recall(pid_of(kAlice), rooms, "桂叶", 2, 4, hits);
        REQUIRE(hits.size() == 1);
        REQUIRE(hits.front().content == "青石上落了一片干枯的桂叶");
        (void)rt->quiesce();
    }

    // 重启：新 Store 只从事实重放
    {
        memory::Store fresh;
        memory::MemoryWriter writer2(fresh);
        auto pool = exec::LoopPool::create(1);
        REQUIRE(pool.has_value());
        session::Host::Deps hd{*pool, reg, snapshot_of(reg), 50, seg, snaps};
        hd.memory = &fresh;
        hd.memory_writer = &writer2;
        auto host = session::Host::create(hd);
        REQUIRE(host.has_value());
        auto rr = host->recover_session(sid, 0);
        REQUIRE(rr.has_value());
        REQUIRE(*rr != nullptr);
        auto* rt = *rr;
        writer2.wait_idle();

        // 同一条候选重新入册 → 重放出的覆盖按指纹挂接
        REQUIRE(fresh.submit_candidates(std::span{&entry, 1}) == 1);
        fresh.publish();
        const PrincipalId rooms[]{pid_of(kRoot)};
        std::vector<memory::Recalled> hits;
        fresh.view()->recall(pid_of(kAlice), rooms, "桂叶", 2, 4, hits);
        REQUIRE(hits.size() == 1);                                  // 删除没有复活
        REQUIRE(hits.front().content == "青石上落了一片干枯的桂叶");   // 修订仍在
        REQUIRE(hits.front().reviewed);
        (void)rt->quiesce();
    }

    writer.shutdown();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}
