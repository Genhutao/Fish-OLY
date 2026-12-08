// R2 周期快照端到端（docs/04-engineering.md）：把"崩溃后能靠周期快照少重放"这条功能钉死。
//
// 为什么必须真跑一遍：快照在停机路径（quiesce）早就有，但停机快照对**崩溃**毫无
// 帮助——崩溃时没有 quiesce。若周期快照没接上线，进程被 kill 后只能从流首重放。
// 本用例因此刻意**不走 quiesce** 直接停池（模拟崩溃），验证：
//   ① 运行期确实按周期落盘（不依赖停机）；
//   ② 崩溃后仅凭周期快照即可恢复出与快照位点一致的投影（消息不丢、不重）；
//   ③ 保留策略生效（每会话目录文件数 ≤ keep，磁盘不随拍数单调增长）。
#include <oly/core/hash.hpp>
#include <oly/core/ulid.hpp>
#include <oly/domain/domain.hpp>
#include <oly/exec/loop_pool.hpp>
#include <oly/exec/writer_lane.hpp>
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
#include <span>
#include <string>
#include <thread>
#include <variant>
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

void add_session(domain::DomainRegistry& reg, const SessionId sid) {
    domain::Session s;
    s.id = sid;
    s.owner = pid_of(kRoot);
    s.canon = "月下庭院。";
    s.members.push_back(domain::Member{pid_of(kRoot), domain::SessionRole::Owner, 0});
    s.members.push_back(domain::Member{pid_of(kAlice), domain::SessionRole::Member, 0});
    REQUIRE(reg.create_session(s).has_value());
}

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
    add_session(reg, sid_of(kSess));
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

session::Command tracked_say(std::string text, std::string_view cmd_id) {
    auto c = say(std::move(text), cmd_id);
    c.receipt_digest = sha256(std::as_bytes(std::span{c.text.data(), c.text.size()}));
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

// 手动写者：将提交、实际 IO、slot 完成与 loop 收束拆成确定性的四步。
class ManualWriter final : public exec::WriterSink {
public:
    bool try_submit(exec::WriteBatch b) override {
        ++attempts;
        if (!accept) return false;
        if (batch_) {
            if (b.credit_waiter) {
                // This deterministic, one-owner writer coalesces repeated registrations.
                if (credit_waiter_) REQUIRE(credit_waiter_ == b.credit_waiter);
                credit_waiter_ = std::move(b.credit_waiter);
            }
            return false;
        }
        batch_.emplace(std::move(b));
        return true;
    }

    void wait_idle() override { REQUIRE_FALSE(batch_.has_value()); }
    std::size_t lane_of(const logdb::WriteTarget& target) const noexcept override {
        const auto store = std::get_if<logdb::SegmentStore*>(&target);
        return store != nullptr && *store != nullptr ? 1 : 0;
    }

    std::shared_ptr<const exec::WriterCreditWaiter> credit_waiter() const { return credit_waiter_; }
    std::size_t batch_size() const { return batch_ ? batch_->slot->payload->size() : 0; }
    uint64_t submitted_at_us() const { return batch_ ? batch_->slot->submitted_at_us : 0; }

    logdb::SegmentStore& store() {
        REQUIRE(batch_.has_value());
        const auto target = std::get<logdb::SegmentStore*>(batch_->target);
        REQUIRE(target != nullptr);
        return *target;
    }

    void write() {
        auto& st = store();
        REQUIRE(st.write_batch(*batch_->slot->payload, /*page_flush=*/true).has_value());
    }

    void finish(bool ok, bool notify = true) {
        REQUIRE(batch_.has_value());
        const auto lane = lane_of(batch_->target);
        auto slot = std::move(batch_->slot);
        batch_.reset();
        slot->ok = ok;
        if (!ok) slot->error = "injected sync failure";
        slot->done.store(true, std::memory_order_release);
        slot->cv.notify_all();
        if (notify && slot->notify) slot->notify();
        auto waiter = std::move(credit_waiter_);
        if (notify && waiter) waiter->notify(lane);
    }

    void confirm(bool notify = true) {
        write();
        REQUIRE(store().sync().has_value());
        finish(true, notify);
    }

    bool accept = true;
    std::size_t attempts = 0;

private:
    std::optional<exec::WriteBatch> batch_;
    std::shared_ptr<const exec::WriterCreditWaiter> credit_waiter_;
};

// The logical handle is not the writer's physical destination.
class StreamFacade final : public logdb::StreamLog {
public:
    explicit StreamFacade(logdb::SegmentStore& store) : store_(store) {}

    const events::StreamRef& stream_ref() const noexcept override { return store_.stream_ref(); }
    Result<std::vector<events::EventEnvelope>> read_range(uint64_t from, std::size_t limit) const override {
        return store_.read_range(from, limit);
    }
    Result<logdb::TailRead> read_tail(uint64_t before, std::size_t limit, std::string_view type,
                                     std::size_t budget) const override {
        return store_.read_tail(before, limit, type, budget);
    }
    Result<void> append(std::span<events::EventEnvelope> batch) override { return store_.append(batch); }
    logdb::WriteTarget write_target() noexcept override { return store_.write_target(); }
    uint64_t head_seq() const noexcept override { return store_.head_seq(); }
    std::optional<uint64_t> committed_seq() const noexcept override { return store_.committed_seq(); }
    bool sync_is_durable() const noexcept override { return store_.sync_is_durable(); }
    std::optional<uint64_t> durable_seq() const noexcept override { return store_.durable_seq(); }
    Result<void> sync_recovered_prefix() override { return store_.sync_recovered_prefix(); }

private:
    logdb::SegmentStore& store_;
};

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

TEST_CASE("R2：周期快照只投递已确认、已收口的投影", "[golden][snapshot][periodic]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-periodic-guard-" + UlidFactory{}.next().str());
    const auto sid = sid_of(kSess);
    const auto side = dir / "snap" / sid.str();
    {
        domain::DomainRegistry reg;
        build_world(reg);
        boost::asio::io_context io;
        ManualWriter lane;
        session::SnapshotWriter writer;
        // 不运行拍泵；在同一线程上手动推进拍和收束回调，无 sleep 或时序竞争。
        session::Shard::Deps deps{io, reg, snapshot_of(reg), 1000, dir / "seg", dir / "snap"};
        deps.writer = &lane;
        deps.snapshot_writer = &writer;
        deps.snapshot_period_ms = 10;
        auto shard = session::Shard::create(deps);
        REQUIRE(shard.has_value());
        auto created = (*shard)->create_session(sid, 0);
        REQUIRE(created.has_value());
        auto* rt = *created;
        const auto queue_message = [&](const char* text, const char* id) {
            REQUIRE(rt->enqueue(say(text, id)) == session::SessionRuntime::Enqueue::Ok);
            REQUIRE(rt->drain_async(64).has_value());
        };
        const auto assert_skipped = [&](uint64_t now, uint64_t written, const char* code) {
            const auto explicit_snap = rt->snapshot_now();
            REQUIRE_FALSE(explicit_snap.has_value());
            REQUIRE(explicit_snap.error().code == code);
            (*shard)->on_beat(now);
            writer.wait_idle();
            REQUIRE(writer.written() == written);
        };

        queue_message("已确认", "01ARZ3NDEKTSV4RRFFQ69G5G30");
        auto& store = lane.store();
        lane.write();
        // 故意提前回执：即使 loop 确认位点前进，也不能代替 store 的 fsync 位点。
        lane.finish(true);
        REQUIRE(rt->drain_async(0).has_value());
        REQUIRE(rt->committed_seq() == 1);
        REQUIRE(store.durable_seq() == 0);
        assert_skipped(0, 0, "session:snapshot-unconfirmed");
        REQUIRE(store.sync().has_value());

        // 队列拒绝：投影已经含第二条消息，但事实仍在 pending_facts_。
        lane.accept = false;
        queue_message("等待收口", "01ARZ3NDEKTSV4RRFFQ69G5G31");
        REQUIRE(rt->session().messages.size() == 2);
        REQUIRE(store.durable_seq() == 1);
        assert_skipped(10, 0, "session:snapshot-busy");

        // 在途：即使 writer 已经 fsync，也必须等本 loop 收束 BatchSlot。
        lane.accept = true;
        REQUIRE(rt->drain_async(0).has_value());
        lane.write();
        REQUIRE(store.committed_seq() == 2);
        REQUIRE(store.durable_seq() == 1);
        assert_skipped(20, 0, "session:snapshot-busy");
        REQUIRE(store.sync().has_value());
        lane.finish(true);
        assert_skipped(30, 0, "session:snapshot-busy");
        REQUIRE(rt->drain_async(0).has_value());
        REQUIRE(rt->committed_seq() == 2);

        (*shard)->on_beat(40);
        writer.wait_idle();
        REQUIRE(writer.written() == 1);
        auto latest = session::load_latest_snapshot(side);
        REQUIRE(latest.has_value());
        REQUIRE(latest->has_value());
        REQUIRE(latest->value().seq == 2);
        REQUIRE(latest->value().messages.size() == 2);
        const auto resumed = session::recover(store, *latest);
        const auto full = session::recover(store, std::nullopt);
        REQUIRE(resumed.has_value());
        REQUIRE(full.has_value());
        REQUIRE(resumed->messages == full->messages);
        REQUIRE(resumed->messages == rt->session().messages);
        REQUIRE(resumed->head_seq == 3);
        (*shard)->on_beat(50);
        writer.wait_idle();
        REQUIRE(writer.written() == 1);

        // 模拟 write_batch 后收口失败；后续成功批会推进两个游标，但不能消除污染。
        queue_message("收口失败", "01ARZ3NDEKTSV4RRFFQ69G5G32");
        lane.write();
        lane.finish(false);
        REQUIRE(rt->drain_async(0).has_value());
        assert_skipped(60, 1, "session:snapshot-tainted");
        queue_message("后续收口成功", "01ARZ3NDEKTSV4RRFFQ69G5G33");
        lane.write();
        REQUIRE(store.sync().has_value());
        lane.finish(true);
        REQUIRE(rt->drain_async(0).has_value());
        REQUIRE(rt->committed_seq() == 4);
        REQUIRE(store.durable_seq() == 4);
        REQUIRE(rt->session().head_seq == 5);
        assert_skipped(70, 1, "session:snapshot-tainted");
        REQUIRE(seqs_in(side) == std::vector<uint64_t>{2});
    }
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

TEST_CASE("Session runtime confirms and replays through a logical stream facade",
          "[golden][session][receipt]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-runtime-stream-" + UlidFactory{}.next().str());
    const auto sid = sid_of(kSess);
    const events::StreamRef ref{events::StreamKind::Session, sid.bytes()};
    auto other_bytes = sid.bytes();
    other_bytes.back() ^= std::byte{1};  // Same routing key, different complete stream identity.
    const auto other = SessionId::from_bytes(other_bytes);
    const auto cmd = tracked_say("via stream facade", "01ARZ3NDEKTSV4RRFFQ69G5G30");
    {
        domain::DomainRegistry reg;
        build_world(reg);
        // 键不再依赖“前 8 字节相同”：让 other 也存在于注册表，才能走到
        // 流身份校验（否则先报 session:not-found）。
        auto other_sess = *reg.session(sid);
        other_sess.id = other;
        REQUIRE(reg.create_session(std::move(other_sess)).has_value());
        auto store = logdb::SegmentStore::open(dir, ref, 0);
        REQUIRE(store.has_value());
        StreamFacade stream(*store);
        exec::TickWheel wheel;
        ManualWriter writer;
        session::SessionRuntime::Deps deps{reg, stream, wheel, 1000, {}, snapshot_of(reg)};
        deps.durable_message_receipts = true;
        deps.writer = &writer;

        const auto wrong = session::SessionRuntime::create(other, deps, 0);
        REQUIRE_FALSE(wrong.has_value());
        REQUIRE(wrong.error().code == "session:stream-mismatch");
        REQUIRE(stream.head_seq() == 0);

        auto rt = session::SessionRuntime::create(sid, deps, 0);
        REQUIRE(rt.has_value());
        REQUIRE(rt->enqueue(cmd) == session::SessionRuntime::Enqueue::Ok);
        REQUIRE(rt->drain_async(64).has_value());
        REQUIRE(&writer.store() == &*store);
        writer.confirm();
        REQUIRE(rt->drain_async(0).has_value());
        REQUIRE(rt->committed_seq() == 1);
        REQUIRE(stream.durable_seq() == 1);
    }
    {
        domain::DomainRegistry reg;
        build_world(reg);
        // 同上一段：other 必须在注册表里，才能走到流身份校验。
        auto other_sess = *reg.session(sid);
        other_sess.id = other;
        REQUIRE(reg.create_session(std::move(other_sess)).has_value());
        auto store = logdb::SegmentStore::open(dir, ref, 0);
        REQUIRE(store.has_value());
        StreamFacade facade(*store);
        logdb::StreamLog& stream = facade;
        REQUIRE(stream.sync_recovered_prefix().has_value());
        const auto replay = session::recover(stream, std::nullopt, /*durable_message_receipts=*/true);
        REQUIRE(replay.has_value());
        REQUIRE(replay->message_receipts.size() == 1);
        REQUIRE(replay->message_receipts.front().digest == cmd.receipt_digest);

        exec::TickWheel wheel;
        session::SessionRuntime::Deps deps{reg, stream, wheel, 1000, {}, snapshot_of(reg)};
        const auto wrong = session::SessionRuntime::recover(other, deps, 0);
        REQUIRE_FALSE(wrong.has_value());
        REQUIRE(wrong.error().code == "session:stream-mismatch");
        const auto rt = session::SessionRuntime::recover(sid, deps, 0);
        REQUIRE(rt.has_value());
        REQUIRE(rt->committed_seq() == 1);
        REQUIRE(rt->session().messages.size() == 1);
        REQUIRE(rt->session().messages.front().text == cmd.text);
    }
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_CASE("Strict receipt writer requires fsync and latches an ambiguous failure",
          "[golden][session][receipt]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-receipt-guard-" + UlidFactory{}.next().str());
    const auto sid = sid_of(kSess);
    const auto first = tracked_say("first", "01ARZ3NDEKTSV4RRFFQ69G5G30");
    const auto next = tracked_say("next", "01ARZ3NDEKTSV4RRFFQ69G5G31");
    using Enqueue = session::SessionRuntime::Enqueue;
    {
        domain::DomainRegistry reg;
        build_world(reg);
        boost::asio::io_context io;
        ManualWriter writer;
        std::vector<events::EventEnvelope> published;
        session::Shard::Deps deps{io, reg, snapshot_of(reg), 1000, dir / "seg", dir / "snap"};
        deps.writer = &writer;
        deps.durable_message_receipts = true;
        deps.sink = [&](const auto& e) { published.push_back(e); };
        auto shard = session::Shard::create(deps);
        REQUIRE(shard.has_value());
        auto rt = (*shard)->create_session(sid, 0);
        REQUIRE(rt.has_value());

        REQUIRE((*rt)->enqueue(first) == Enqueue::Ok);
        REQUIRE((*rt)->drain_async(64).has_value());
        REQUIRE((*rt)->enqueue(first) == Enqueue::Duplicate);
        REQUIRE((*rt)->enqueue(next) == Enqueue::Ok);
        auto& store = writer.store();
        writer.write();
        REQUIRE(store.committed_seq() == 1);
        REQUIRE(store.durable_seq() == 0);
        SECTION("premature success acknowledgement") { writer.finish(true); }
        SECTION("explicit writer failure") { writer.finish(false); }

        REQUIRE_FALSE((*rt)->drain_async(64).has_value());
        REQUIRE((*rt)->committed_seq() == 0);
        REQUIRE(published.empty());
        REQUIRE((*rt)->session().messages.size() == 1);
        REQUIRE((*rt)->enqueue(first) == Enqueue::Duplicate);
        auto rejected = next;
        rejected.id = CommandId::from_string("01ARZ3NDEKTSV4RRFFQ69G5G32").value();
        REQUIRE((*rt)->enqueue(rejected) == Enqueue::WriterFailed);
        // A later fsync may make the ambiguous prefix recoverable, never a live acknowledgement.
        REQUIRE(store.sync().has_value());
        REQUIRE_FALSE((*rt)->quiesce().has_value());
        REQUIRE(published.empty());
        REQUIRE(store.head_seq() == 2);
        writer.wait_idle();
    }
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_CASE("Strict ready dispatch batches touched sessions without a beat or recursive completion",
          "[golden][session][receipt][ready]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-receipt-ready-" + UlidFactory{}.next().str());
    const auto sid = sid_of(kSess);
    auto other_bytes = sid.bytes();
    other_bytes.front() ^= std::byte{1};
    const auto other = SessionId::from_bytes(other_bytes);
    const auto a = tracked_say("first", "01ARZ3NDEKTSV4RRFFQ69G5G30");
    const auto b = tracked_say("second", "01ARZ3NDEKTSV4RRFFQ69G5G31");
    const auto c = tracked_say("third", "01ARZ3NDEKTSV4RRFFQ69G5G32");
    {
        domain::DomainRegistry reg;
        build_world(reg);
        add_session(reg, other);
        auto pool = exec::LoopPool::create(1);
        REQUIRE(pool.has_value());
        auto& io = pool->at(0);
        ManualWriter writer;
        std::vector<CommandId> published;
        session::Host::Deps deps{*pool, reg, snapshot_of(reg), 3600000, dir / "seg", dir / "snap"};
        deps.writer = &writer;
        deps.durable_message_receipts = true;
        deps.receipt_ready_dispatch = true;
        deps.receipt_timing = true;
        deps.sink = [&](const auto& e) { published.push_back(e.command); };
        auto host = session::Host::create(deps);
        REQUIRE(host.has_value());
        auto rt = host->create_session(sid, 0);
        auto untouched = host->create_session(other, 0);
        REQUIRE(rt.has_value());
        REQUIRE(untouched.has_value());
        // Arm the far-future timer without starting a worker or executing a beat.
        (void)io.poll();
        REQUIRE((*untouched)->enqueue(a) == session::SessionRuntime::Enqueue::Ok);

        REQUIRE(host->post(sid, a));
        REQUIRE(host->post(sid, b));
        REQUIRE(io.poll_one() == 1);
        REQUIRE(writer.attempts == 1);
        REQUIRE(writer.batch_size() == 2);
        REQUIRE(writer.submitted_at_us() != 0);
        REQUIRE(io.poll_one() == 0);
        REQUIRE((*untouched)->pending() == 1);
        REQUIRE((*untouched)->session().messages.empty());

        REQUIRE(host->post(sid, c));
        REQUIRE(io.poll_one() == 1);
        REQUIRE((*rt)->pending() == 1);
        REQUIRE(io.poll_one() == 0);
        REQUIRE(writer.attempts == 1);
        REQUIRE(published.empty());

        writer.confirm();
        REQUIRE(published.empty());
        REQUIRE(io.poll_one() == 1);  // Confirmation publishes, but only posts the next drain.
        REQUIRE(published == (std::vector<CommandId>{a.id, b.id}));
        REQUIRE((*rt)->committed_seq() == 2);
        REQUIRE(writer.attempts == 1);
        REQUIRE(io.poll_one() == 1);
        REQUIRE(writer.batch_size() == 1);
        writer.confirm();
        REQUIRE(io.poll_one() == 1);
        REQUIRE(published == (std::vector<CommandId>{a.id, b.id, c.id}));
        REQUIRE((*rt)->committed_seq() == 3);
        REQUIRE(io.poll_one() == 0);
        REQUIRE(host->shard(0).beat_ms().size() == 0);
        REQUIRE((*untouched)->pending() == 1);
    }
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_CASE("Strict ready dispatch yields between bounded owner turns",
          "[golden][session][receipt][ready]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-receipt-ready-budget-" + UlidFactory{}.next().str());
    const auto sid = sid_of(kSess);
    {
        domain::DomainRegistry reg;
        build_world(reg);
        boost::asio::io_context io;
        ManualWriter writer;
        session::Shard::Deps deps{io, reg, snapshot_of(reg), 3600000, dir / "seg", dir / "snap"};
        deps.writer = &writer;
        deps.durable_message_receipts = true;
        deps.receipt_ready_dispatch = true;
        deps.inbox_capacity = 65;
        auto shard = session::Shard::create(deps);
        REQUIRE(shard.has_value());
        auto rt = (*shard)->create_session(sid, 0);
        REQUIRE(rt.has_value());
        (void)io.poll();

        // Fill two drain budgets with no-fact commands: after the inbox is empty, only the
        // owner continuation can advance the work, since no writer completion is pending yet.
        session::Command filler;
        filler.actor = pid_of(kRoot);
        filler.action = session::CmdAction::AdvanceRead;
        for (std::size_t i = 0; i < 128; ++i) {
            REQUIRE((*rt)->enqueue(filler) == session::SessionRuntime::Enqueue::Ok);
        }
        UlidFactory ids([] { return uint64_t{1}; }, {});
        for (std::size_t i = 0; i < 65; ++i) {
            REQUIRE((*shard)->post(sid, tracked_say("queued", ids.next().str())));
        }
        REQUIRE_FALSE((*shard)->post(sid, tracked_say("rejected", ids.next().str())));

        REQUIRE(io.poll_one() == 1);
        REQUIRE((*rt)->pending() == 128);  // One delivery is still in the shard inbox.
        REQUIRE(writer.attempts == 0);
        REQUIRE(io.poll_one() == 1);
        REQUIRE((*rt)->pending() == 65);  // Inbox is now empty, still no batch to complete.
        REQUIRE(writer.attempts == 0);
        REQUIRE(io.poll_one() == 1);
        REQUIRE(writer.batch_size() == 64);
        REQUIRE(writer.submitted_at_us() == 0);
        REQUIRE((*rt)->pending() == 1);
        REQUIRE(io.poll_one() == 0);
        writer.confirm();
        REQUIRE(io.poll_one() == 1);  // Complete batch.
        REQUIRE(io.poll_one() == 1);  // Drain the last delivery.
        REQUIRE(writer.batch_size() == 1);
        writer.confirm();
        REQUIRE(io.poll_one() == 1);
        REQUIRE(io.poll_one() == 0);
        REQUIRE((*rt)->committed_seq() == 65);
        REQUIRE((*shard)->beat_ms().size() == 0);
    }
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_CASE("Strict ready dispatch parks a full writer and preserves the beat fallback",
          "[golden][session][receipt][ready]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-receipt-ready-full-" + UlidFactory{}.next().str());
    const auto sid = sid_of(kSess);
    const auto a = tracked_say("first", "01ARZ3NDEKTSV4RRFFQ69G5G30");
    const auto b = tracked_say("second", "01ARZ3NDEKTSV4RRFFQ69G5G31");
    {
        domain::DomainRegistry reg;
        build_world(reg);
        boost::asio::io_context io;
        ManualWriter writer;
        writer.accept = false;
        std::vector<CommandId> published;
        session::Shard::Deps deps{io, reg, snapshot_of(reg), 3600000, dir / "seg", dir / "snap"};
        deps.writer = &writer;
        deps.durable_message_receipts = true;
        deps.receipt_ready_dispatch = true;
        deps.sink = [&](const auto& e) { published.push_back(e.command); };
        auto shard = session::Shard::create(deps);
        REQUIRE(shard.has_value());
        auto rt = (*shard)->create_session(sid, 0);
        REQUIRE(rt.has_value());
        (void)io.poll();

        REQUIRE((*shard)->post(sid, a));
        REQUIRE(io.poll_one() == 1);
        REQUIRE(writer.attempts == 1);
        REQUIRE(io.poll_one() == 0);
        REQUIRE((*shard)->post(sid, b));
        REQUIRE(io.poll_one() == 1);
        REQUIRE(io.poll_one() == 0);
        REQUIRE(writer.attempts == 1);
        REQUIRE((*rt)->pending() == 1);
        REQUIRE(published.empty());

        writer.accept = true;
        REQUIRE(io.poll_one() == 0);
        (*shard)->on_beat(0);
        REQUIRE(writer.attempts == 2);
        REQUIRE(writer.batch_size() == 1);

        SECTION("Confirmed batch continues ready; a lost notify is rescued by the beat") {
            writer.confirm();
            REQUIRE(io.poll_one() == 1);
            REQUIRE(published == std::vector<CommandId>{a.id});
            REQUIRE(io.poll_one() == 1);
            REQUIRE(writer.attempts == 3);
            REQUIRE(writer.batch_size() == 1);
            writer.confirm(/*notify=*/false);
            REQUIRE(io.poll_one() == 0);
            REQUIRE(published.size() == 1);
            (*shard)->on_beat(1);  // No wheel entry is due and no command is queued.
            REQUIRE(published == (std::vector<CommandId>{a.id, b.id}));
        }
        SECTION("Failed batch latches without scheduling further work") {
            writer.finish(false);
            REQUIRE(io.poll_one() == 1);
            REQUIRE(io.poll_one() == 0);
            REQUIRE(writer.attempts == 2);
            REQUIRE(published.empty());
            REQUIRE((*rt)->pending() == 1);
            REQUIRE((*rt)->committed_seq() == 0);
            auto c = tracked_say("third", "01ARZ3NDEKTSV4RRFFQ69G5G32");
            REQUIRE((*rt)->enqueue(std::move(c)) == session::SessionRuntime::Enqueue::WriterFailed);
        }
    }
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_CASE("Writer credit retries a parked receipt batch without a beat or duplicate submission",
          "[golden][session][receipt][ready][writer_credit]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-receipt-credit-" + UlidFactory{}.next().str());
    const auto sid = sid_of(kSess);
    auto other_bytes = sid.bytes();
    other_bytes.front() ^= std::byte{1};
    const auto other = SessionId::from_bytes(other_bytes);
    const auto a = tracked_say("in flight", "01ARZ3NDEKTSV4RRFFQ69G5G30");
    const auto b = tracked_say("parked", "01ARZ3NDEKTSV4RRFFQ69G5G31");
    {
        domain::DomainRegistry reg;
        build_world(reg);
        add_session(reg, other);
        boost::asio::io_context io;
        ManualWriter writer;
        std::vector<CommandId> published;
        session::Shard::Deps deps{io, reg, snapshot_of(reg), 3600000, dir / "seg", dir / "snap"};
        deps.writer = &writer;
        deps.durable_message_receipts = true;
        deps.receipt_ready_dispatch = true;
        deps.writer_credit_owner = 3;
        deps.sink = [&](const auto& e) { published.push_back(e.command); };
        auto shard = session::Shard::create(deps);
        REQUIRE(shard.has_value());
        REQUIRE((*shard)->create_session(sid, 0).has_value());
        auto parked = (*shard)->create_session(other, 0);
        REQUIRE(parked.has_value());
        (void)io.poll();

        REQUIRE((*shard)->post(sid, a));
        REQUIRE((*shard)->post(other, b));
        REQUIRE(io.poll_one() == 1);
        REQUIRE(writer.attempts == 2);
        REQUIRE(io.poll_one() == 0);
        auto waiter = writer.credit_waiter();
        REQUIRE(waiter != nullptr);
        REQUIRE(waiter->owner == 3);
        const auto lane = writer.lane_of(writer.store().write_target());

        writer.confirm();
        REQUIRE(writer.attempts == 2);  // The writer callback may post, never retry inline.
        REQUIRE(published.empty());
        SECTION("Real credit wakes the owner; a duplicate hint does not resubmit") {
            waiter->notify(lane);
            REQUIRE(io.poll_one() == 1);  // First batch completion.
            REQUIRE(published == std::vector<CommandId>{a.id});
            REQUIRE(writer.attempts == 2);
            REQUIRE(io.poll_one() == 1);  // Lane credit.
            REQUIRE(writer.attempts == 3);
            REQUIRE(io.poll_one() == 1);  // Duplicate hint.
            REQUIRE((*shard)->beat_ms().size() == 0);
        }
        SECTION("Beat drains the parked key before the queued credit arrives") {
            (*shard)->on_beat(0);
            REQUIRE(writer.attempts == 3);
            (void)io.poll();  // Both the first completion and the capacity hint are now stale.
        }
        REQUIRE(io.poll_one() == 0);
        REQUIRE(writer.attempts == 3);
        REQUIRE(writer.batch_size() == 1);
        REQUIRE((*parked)->committed_seq() == 0);
        REQUIRE(published == std::vector<CommandId>{a.id});
        writer.confirm();
        REQUIRE(io.poll_one() == 1);
        REQUIRE(io.poll_one() == 0);
        REQUIRE((*parked)->committed_seq() == 1);
        REQUIRE(published == (std::vector<CommandId>{a.id, b.id}));

        shard->reset();
        waiter->notify(lane);
        REQUIRE(io.poll_one() == 0);  // A retained waiter cannot wake a destroyed shard.
    }
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_CASE("Receipt-ready callbacks cannot drive a quiesced or destroyed shard",
          "[golden][session][receipt][ready]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-receipt-ready-stop-" + UlidFactory{}.next().str());
    const auto sid = sid_of(kSess);
    {
        domain::DomainRegistry reg;
        build_world(reg);
        boost::asio::io_context io;
        ManualWriter writer;
        session::Shard::Deps deps{io, reg, snapshot_of(reg), 3600000, dir / "seg", dir / "snap"};
        deps.writer = &writer;
        deps.durable_message_receipts = true;
        deps.receipt_ready_dispatch = true;
        auto shard = session::Shard::create(deps);
        REQUIRE(shard.has_value());
        REQUIRE((*shard)->create_session(sid, 0).has_value());
        (void)io.poll();
        const auto cmd = tracked_say("queued before stop", "01ARZ3NDEKTSV4RRFFQ69G5G30");
        REQUIRE((*shard)->post(sid, cmd));

        SECTION("quiesce before the callback executes") {
            (*shard)->quiesce();
            REQUIRE_FALSE((*shard)->post(sid, cmd));
        }
        SECTION("destroy with a callback still queued") { shard->reset(); }
        REQUIRE(io.poll_one() == 1);
        REQUIRE(io.poll_one() == 0);
        REQUIRE(writer.attempts == 0);
    }
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_CASE("Strict bootstrap restores snapshot-prefix receipts and never replays them live",
          "[golden][session][receipt]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-receipt-bootstrap-" + UlidFactory{}.next().str());
    const auto sid = sid_of(kSess);
    const auto actor = pid_of(kRoot);
    const auto tracked = tracked_say("tracked", "01ARZ3NDEKTSV4RRFFQ69G5G30");
    const auto same_id_other_text = tracked_say("equivocation", "01ARZ3NDEKTSV4RRFFQ69G5G30");
    const auto legacy = say("legacy", "01ARZ3NDEKTSV4RRFFQ69G5G31");
    using Enqueue = session::SessionRuntime::Enqueue;
    {
        domain::DomainRegistry reg;
        build_world(reg);
        auto pool = exec::LoopPool::create(1);
        REQUIRE(pool.has_value());
        ManualWriter writer;
        std::vector<events::EventEnvelope> published;
        uint64_t bootstrap_next = 0;
        std::shared_ptr<const logdb::StreamReader> reader;
        session::Host::Deps deps{*pool, reg, snapshot_of(reg), 1000, dir / "seg", dir / "snap"};
        deps.writer = &writer;
        deps.durable_message_receipts = true;
        deps.sink = [&](const auto& e) { published.push_back(e); };
        deps.receipt_bootstrap = [&](auto id, auto next, const auto& found, auto stream) {
            REQUIRE(id == sid);
            REQUIRE(found.empty());
            bootstrap_next = next;
            reader = std::move(stream);
        };
        auto host = session::Host::create(deps);
        REQUIRE(host.has_value());
        auto rt = host->create_session(sid, 0);
        REQUIRE(rt.has_value());
        REQUIRE(bootstrap_next == 1);
        REQUIRE(published.empty());

        REQUIRE((*rt)->enqueue(tracked) == Enqueue::Ok);
        REQUIRE((*rt)->enqueue(tracked) == Enqueue::Duplicate);
        REQUIRE((*rt)->enqueue(same_id_other_text) == Enqueue::ReceiptConflict);
        REQUIRE((*rt)->enqueue(legacy) == Enqueue::Ok);
        REQUIRE((*rt)->drain_async(64).has_value());
        REQUIRE(reader.get() == static_cast<const logdb::StreamReader*>(&writer.store()));
        writer.write();
        REQUIRE(writer.store().sync().has_value());
        REQUIRE(published.empty());
        writer.finish(true);
        REQUIRE((*rt)->drain_async(0).has_value());
        REQUIRE(published.size() == 2);
        const auto digest = session::decode_message_receipt(published[0]);
        REQUIRE(digest.has_value());
        REQUIRE(*digest == tracked.receipt_digest);
        const auto absent = session::decode_message_receipt(published[1]);
        REQUIRE(absent.has_value());
        REQUIRE_FALSE(absent->has_value());
        auto truncated = published[0];
        truncated.payload_bin.pop_back();
        REQUIRE_FALSE(session::decode_message_receipt(truncated).has_value());
        REQUIRE((*rt)->snapshot_now().has_value());
    }
    {
        domain::DomainRegistry reg;
        build_world(reg);
        auto pool = exec::LoopPool::create(2);
        REQUIRE(pool.has_value());
        ManualWriter writer;
        std::shared_ptr<const logdb::StreamReader> reader;
        std::vector<session::MessageReceipt> receipts;
        uint64_t next = 0;
        std::size_t live_count = 0;
        session::Host* host_ptr = nullptr;
        session::Host::Deps deps{*pool, reg, snapshot_of(reg), 1000, dir / "seg", dir / "snap"};
        deps.writer = &writer;
        deps.durable_message_receipts = true;
        deps.sink = [&](const auto&) { ++live_count; };
        deps.receipt_bootstrap = [&](auto id, auto exclusive, const auto& found, auto stream) {
            REQUIRE(id == sid);
            REQUIRE_FALSE(host_ptr->resident(id));
            REQUIRE(stream != nullptr);
            reader = std::move(stream);
            next = exclusive;
            receipts = found;
        };
        auto host = session::Host::create(deps);
        REQUIRE(host.has_value());
        host_ptr = &*host;
        auto rt = host->recover_session(sid, 0);
        REQUIRE(rt.has_value());
        REQUIRE(host->resident(sid));
        REQUIRE(next == 3);
        REQUIRE((*rt)->committed_seq() == next - 1);
        REQUIRE(live_count == 0);
        REQUIRE(receipts.size() == 1);
        REQUIRE(receipts[0].actor == actor);
        REQUIRE(receipts[0].id == tracked.id);
        REQUIRE(receipts[0].digest == tracked.receipt_digest);
        REQUIRE(receipts[0].seq == 1);
        REQUIRE((*rt)->session().messages.size() == 2);

        // AdvanceRead produces no fact but still churns the legacy seen window.
        UlidFactory ids([] { return uint64_t{1}; }, {});
        for (std::size_t i = 0; i < session::kSeenCap + 1; ++i) {
            session::Command churn;
            churn.id = CommandId::from_bytes(ids.next().bytes());
            churn.actor = actor;
            churn.action = session::CmdAction::AdvanceRead;
            REQUIRE((*rt)->enqueue(churn) == Enqueue::Ok);
            if (i % 64 == 63) REQUIRE((*rt)->drain_async(64).has_value());
        }
        REQUIRE((*rt)->drain_async(64).has_value());
        REQUIRE((*rt)->enqueue(tracked) == Enqueue::Duplicate);
        REQUIRE((*rt)->enqueue(same_id_other_text) == Enqueue::ReceiptConflict);
        REQUIRE((*rt)->session().messages.size() == 2);
        REQUIRE(live_count == 0);
        writer.wait_idle();

        REQUIRE_FALSE(host->recover_async(sid, [](Result<void>) {}));
        REQUIRE_FALSE(host->migrate_session(sid, 1 - host->loop_of(sid).value(), actor, [](Result<void>) {}));
        REQUIRE_FALSE(host->export_handoff(sid, actor, [](Result<std::string>) {}));
        REQUIRE_FALSE(host->import_handoff(sid, "", actor, [](Result<void>) {}));
        REQUIRE(host->resident(sid));
        REQUIRE_FALSE((*rt)->migrating());
        const auto tail = reader->read_range(next - 1, 2);
        REQUIRE(tail.has_value());
        REQUIRE(tail->size() == 1);
        REQUIRE(tail->front().seq == next - 1);
        REQUIRE(tail->front().command == legacy.id);
    }
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_CASE("Strict receipts release retryable drops and confirmed denials without claiming success",
          "[golden][session][receipt]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-receipt-drop-" + UlidFactory{}.next().str());
    const auto sid = sid_of(kSess);
    const auto cmd = tracked_say("retry", "01ARZ3NDEKTSV4RRFFQ69G5G30");
    using Enqueue = session::SessionRuntime::Enqueue;
    {
        domain::DomainRegistry reg;
        build_world(reg);
        boost::asio::io_context io;
        ManualWriter writer;
        bool permit = false;
        std::vector<std::string> called;
        session::Shard::Deps deps{io, reg, snapshot_of(reg), 1000, dir / "seg", dir / "snap"};
        deps.writer = &writer;
        deps.durable_message_receipts = true;
        deps.sink = [&](const auto& e) { called.push_back(e.type); };
        deps.quota_consume = [&](domain::PrincipalId, uint64_t) -> Result<void> {
            if (permit) return {};
            return unexpected(err("test:quota", "deny"));
        };
        deps.receipt_retryable_drop = [&](auto stream, auto id, auto actor, auto digest) {
            REQUIRE(stream == sid);
            REQUIRE(id == cmd.id);
            REQUIRE(actor == cmd.actor);
            REQUIRE(digest == cmd.receipt_digest);
            called.push_back("drop");
        };
        auto shard = session::Shard::create(deps);
        REQUIRE(shard.has_value());
        auto rt = (*shard)->create_session(sid, 0);
        REQUIRE(rt.has_value());

        session::Command filler;
        filler.actor = cmd.actor;
        filler.action = session::CmdAction::AdvanceRead;
        for (std::size_t i = 0; i < 256; ++i) REQUIRE((*rt)->enqueue(filler) == Enqueue::Ok);
        REQUIRE((*shard)->post(sid, cmd));
        (*shard)->on_beat(0);
        REQUIRE(called == std::vector<std::string>{"drop"});
        REQUIRE((*rt)->drain_async(256).has_value()); // Remove the legacy fillers.

        REQUIRE((*rt)->enqueue(cmd) == Enqueue::Ok);
        REQUIRE((*rt)->drain_async(64).has_value());
        REQUIRE((*rt)->enqueue(cmd) == Enqueue::Duplicate);
        writer.write();
        REQUIRE(writer.store().sync().has_value());
        REQUIRE(called == std::vector<std::string>{"drop"});
        writer.finish(true);
        REQUIRE((*rt)->drain_async(0).has_value());
        REQUIRE(called == (std::vector<std::string>{"drop", "cmd.denied", "drop"}));
        REQUIRE((*rt)->session().messages.empty());

        permit = true;
        REQUIRE((*rt)->enqueue(cmd) == Enqueue::Ok);
        REQUIRE((*rt)->drain_async(64).has_value());
        writer.write();
        REQUIRE(writer.store().sync().has_value());
        writer.finish(true);
        REQUIRE((*rt)->drain_async(0).has_value());
        REQUIRE(called == (std::vector<std::string>{"drop", "cmd.denied", "drop", "message.appended"}));
        REQUIRE((*rt)->session().messages.size() == 1);
        REQUIRE((*rt)->enqueue(cmd) == Enqueue::Duplicate);
        writer.wait_idle();
    }
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_CASE("Shared Host settles retained facts only after owner barriers",
          "[golden][snapshot][shared-journal]") {
    class RejectingWriter final : public exec::WriterSink {
    public:
        Result<void> activate_journal(logdb::JournalDomain& journal) override {
            return lane.activate_journal(journal);
        }
        bool try_submit(exec::WriteBatch batch) override {
            if (!reject.load()) return lane.try_submit(std::move(batch));
            attempted.store(true);
            return false;
        }
        void wait_idle() override { lane.wait_idle(); }
        exec::WriterLane lane;
        std::atomic<bool> reject{false};
        std::atomic<bool> attempted{false};
    };
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-shared-host-" + UlidFactory{}.next().str());
    std::filesystem::create_directories(dir);
    const auto path = dir / "journal.log";
    const auto sid = sid_of(kSess);
    const auto first = tracked_say("writer lane", "01ARZ3NDEKTSV4RRFFQ69G5G30");
    const auto second = tracked_say("retained", "01ARZ3NDEKTSV4RRFFQ69G5G31");
    bool stopped_before_barrier = false;
    {
        domain::DomainRegistry reg;
        build_world(reg);
        RejectingWriter writer;
        auto journal = logdb::JournalDomain::open(path);
        auto pool = exec::LoopPool::create(2);
        REQUIRE(journal);
        REQUIRE(pool);
        session::Host::Deps deps{*pool, reg, snapshot_of(reg), 3600000, dir / "seg", dir / "snap"};
        deps.writer = &writer;
        deps.durable_message_receipts = true;
        deps.receipt_ready_dispatch = true;
        deps.shared_session_journal = *journal;
        std::atomic<unsigned> published{0};
        deps.sink = [&](const auto&) { ++published; };
        auto host = session::Host::create(deps);
        REQUIRE(host);
        REQUIRE(host->open_session(sid, 0));
        REQUIRE_FALSE(host->post(sid, first));
        REQUIRE(host->activate_shared_journal());
        REQUIRE_FALSE(host->activate_shared_journal());
        host->start();
        REQUIRE_FALSE(host->open_session(sid, 0));
        // Shared live creation is idempotent for an already-open session.
        REQUIRE(host->schedule_create_session(sid));
        REQUIRE(host->post(sid, first));
        REQUIRE(wait_for([&] { return published.load() == 1; }));
        writer.reject.store(true);
        REQUIRE(host->post(sid, second));
        REQUIRE(wait_for([&] { return writer.attempted.load(); }));
        SECTION("owners still running") {}
        SECTION("owner pool already stopped") {
            pool->stop();
            stopped_before_barrier = true;
        }
        host->stop();
        REQUIRE_FALSE(host->post(sid, second));
        REQUIRE(published.load() == (stopped_before_barrier ? 1u : 2u));
        REQUIRE_FALSE(std::filesystem::exists(dir / "seg"));
    }
    {
        domain::DomainRegistry reg;
        build_world(reg);
        exec::WriterLane writer;
        auto journal = logdb::JournalDomain::open(path);
        auto pool = exec::LoopPool::create(1);
        REQUIRE(journal);
        REQUIRE(pool);
        session::Host::Deps deps{*pool, reg, snapshot_of(reg), 1000, dir / "seg", dir / "snap"};
        deps.writer = &writer;
        deps.durable_message_receipts = true;
        deps.shared_session_journal = *journal;
        auto host = session::Host::create(deps);
        REQUIRE(host);
        auto rt = host->open_session(sid, 0);
        REQUIRE(rt);
        REQUIRE((*rt)->session().messages.size() == (stopped_before_barrier ? 1u : 2u));
        REQUIRE((*rt)->session().messages.front().text == first.text);
        if (!stopped_before_barrier) REQUIRE((*rt)->session().messages.back().text == second.text);
    }
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}
