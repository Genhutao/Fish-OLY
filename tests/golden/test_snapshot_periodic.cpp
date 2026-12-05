// R2 周期快照端到端（docs/04-engineering.md）：把"崩溃后能靠周期快照少重放"这条功能钉死。
//
// 为什么必须真跑一遍：快照在停机路径（quiesce）早就有，但停机快照对**崩溃**毫无
// 帮助——崩溃时没有 quiesce。若周期快照没接上线，进程被 kill 后只能从流首重放。
// 本用例因此刻意**不走 quiesce** 直接停池（模拟崩溃），验证：
//   ① 运行期确实按周期落盘（不依赖停机）；
//   ② 崩溃后仅凭周期快照即可恢复出与快照位点一致的投影（消息不丢、不重）；
//   ③ 保留策略生效（每会话目录文件数 ≤ keep，磁盘不随拍数单调增长）。
#include <oly/core/ulid.hpp>
#include <oly/domain/domain.hpp>
#include <oly/exec/loop_pool.hpp>
#include <oly/logdb/store.hpp>
#include <oly/session/replay.hpp>
#include <oly/session/shard.hpp>
#include <oly/session/snapshot_writer.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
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

session::Command say(std::string text, std::string_view cmd_id) {
    session::Command c;
    c.id = CommandId::from_string(cmd_id).value();
    c.actor = pid_of(kRoot);
    c.action = session::CmdAction::SendMessage;
    c.text = std::move(text);
    return c;
}

std::vector<std::uint64_t> seqs_in(const std::filesystem::path& dir) {
    std::vector<std::uint64_t> out;
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec)) return out;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (entry.path().extension() != ".bin") continue;
        const auto stem = entry.path().stem().string();
        if (stem.size() != 21 || !stem.starts_with("snap-")) continue;
        out.push_back(static_cast<std::uint64_t>(std::stoull(stem.substr(5))));
    }
    std::sort(out.begin(), out.end());
    return out;
}

// 轮询等待（测试夹具用；生产路径无轮询——快照是异步加速器，不参与任何契约）
template <typename Fn>
bool wait_for(Fn&& fn, const std::chrono::milliseconds budget = std::chrono::milliseconds(5000)) {
    const auto deadline = std::chrono::steady_clock::now() + budget;
    while (std::chrono::steady_clock::now() < deadline) {
        if (fn()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return fn();
}

}   // namespace

TEST_CASE("R2：运行期周期快照落盘，崩溃后仅凭它恢复", "[golden][snapshot][periodic]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-periodic-snap-" + UlidFactory{}.next().str());
    const auto seg = dir / "seg";
    const auto snaps = dir / "snap";
    const auto side = snaps / sid_of(kSess).str();
    const auto sid = sid_of(kSess);
    constexpr int kMsgs = 5;

    domain::DomainRegistry reg;
    build_world(reg);

    session::SnapshotWriter::Options wo;
    wo.keep = 3;
    session::SnapshotWriter writer(wo);

    // ── 第一段：正常运行，靠周期拍落盘（quiesce 一次都不调）──────────
    std::uint64_t snap_anchor = 0;
    {
        auto pool = exec::LoopPool::create(1);
        REQUIRE(pool.has_value());
        session::Host::Deps hd{*pool, reg, snapshot_of(reg), 50, seg, snaps};
        hd.snapshot_writer = &writer;
        hd.snapshot_period_ms = 100;
        auto host = session::Host::create(hd);
        REQUIRE(host.has_value());
        REQUIRE(host->create_session(sid, 0).has_value());
        host->start();

        const char* ids[] = {"01ARZ3NDEKTSV4RRFFQ69G5G2Z", "01ARZ3NDEKTSV4RRFFQ69G5G30",
                             "01ARZ3NDEKTSV4RRFFQ69G5G31", "01ARZ3NDEKTSV4RRFFQ69G5G32",
                             "01ARZ3NDEKTSV4RRFFQ69G5G33"};
        for (int i = 0; i < kMsgs; ++i) {
            REQUIRE(host->post(sid, say("第" + std::to_string(i + 1) + "句。", ids[i])));
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
        }

        // 周期快照出现（不是停机快照：此刻尚未 quiesce），且已覆盖全部消息。
        // 只读一次并留住那份数据：先"探测"再"重新读一遍"会留下窗口（两次读之间
        // 写者可能又拍了新的一份），断言就会对着两份不同的快照做比较。
        std::optional<session::SnapshotData> snapped;
        REQUIRE(wait_for([&] {
            const auto latest = session::load_latest_snapshot(side);
            if (!latest.has_value() || !latest->has_value()) return false;
            if (latest->value().messages.size() < static_cast<std::size_t>(kMsgs)) return false;
            if (latest->value().seq < static_cast<std::uint64_t>(kMsgs)) return false;
            snapped = latest->value();
            return true;
        }));
        REQUIRE(snapped.has_value());
        snap_anchor = snapped->seq;
        REQUIRE(snap_anchor >= static_cast<std::uint64_t>(kMsgs));

        // 保留策略：拍了好几轮，目录里仍只有 keep 份
        const auto seqs = seqs_in(side);
        REQUIRE(seqs.size() <= 3);
        REQUIRE(seqs.back() == snap_anchor);

        // ── 模拟崩溃：直接停池，不走 quiesce（不产生停机快照）────────
        pool->stop();
    }

    // ── 第二段：同目录恢复，只能靠上面那份周期快照 ────────────────────
    {
        auto pool = exec::LoopPool::create(1);
        REQUIRE(pool.has_value());
        session::Host::Deps hd{*pool, reg, snapshot_of(reg), 50, seg, snaps};
        // 不挂周期快照：确认恢复读的是已落盘文件，而不是现场又拍一份
        auto host = session::Host::create(hd);
        REQUIRE(host.has_value());
        auto rr = host->recover_session(sid, 0);
        REQUIRE(rr.has_value());
        REQUIRE(*rr != nullptr);

        const auto& msgs = reg.session(sid)->messages;
        REQUIRE(msgs.size() == static_cast<std::size_t>(kMsgs));
        for (int i = 0; i < kMsgs; ++i) {
            REQUIRE(msgs[static_cast<std::size_t>(i)].text ==
                    "第" + std::to_string(i + 1) + "句。");
        }
        // 恢复出的持久游标不低于快照锚（快照 + 补齐重放，绝不倒退）
        REQUIRE(host->session(sid)->committed_seq() >= snap_anchor);
    }

    writer.shutdown();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

// 反证（可证伪）：恢复**确实消费**快照，而不是"永远全量重放、恰好结果一样"。
// 做法：快照里放一条日志中不存在的消息——只有真的读快照，它才会出现在投影里。
// 这条用例防的是"快照写了但没人读"（磁盘上有文件、恢复却走全量）这类静默退化。
// 注：上面端到端用例里 events 计数无法区分两者——recover 为重建幂等集始终全流读回
// （04 §5 恰一次判定），快照只跳过**投影折叠**，所以必须在这里单独钉住。
TEST_CASE("R2：恢复消费快照（反证：快照独有的消息进入投影）", "[golden][snapshot][periodic]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-snap-consume-" + UlidFactory{}.next().str());
    const auto sid = sid_of(kSess);
    auto store = logdb::SegmentStore::open(
        dir, events::StreamRef{events::StreamKind::Session, sid.bytes()}, 0);
    REQUIRE(store.has_value());

    session::SnapshotData snap;
    snap.seq = 0;
    snap.ticks = 7;
    snap.messages.push_back(domain::Msg{0, domain::PrincipalId{}, "仅存在于快照的消息"});

    const auto rec = session::recover(store.value(), snap);
    REQUIRE(rec.has_value());
    REQUIRE(rec->messages.size() == 1);
    REQUIRE(rec->messages.front().text == "仅存在于快照的消息");
    REQUIRE(rec->ticks == 7);

    // 事件流是空的（events=0）：这条消息**只可能**来自快照。
    // 不传快照时同一份存储根本恢复不出投影（head_seq 0 与 committed+1 锚不一致），
    // 因此上面三条断言若快照读取被摘掉就必然红。

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}
