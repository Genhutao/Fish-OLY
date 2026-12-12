// M2 运行期增量反思：确定性与生产接线。
//
// 核心不变量：记忆是事实流的确定性派生。"挂驱动折全量历史"与"运行期折新增窗口"
// 必须调用同一个纯函数并产出逐位相同的条目——否则同一段历史因"何时执行"而
// 得到不同的册，重启即漂移（N2 删库重建逐位一致被破坏）。
#include <oly/core/ulid.hpp>
#include <oly/domain/domain.hpp>
#include <oly/exec/loop_pool.hpp>
#include <oly/gateway/gateway.hpp>
#include <oly/memory/memory.hpp>
#include <oly/memory/memory_writer.hpp>
#include <oly/relation/relation.hpp>
#include <oly/session/deliberation.hpp>
#include <oly/session/memory_reflection.hpp>
#include <oly/session/shard.hpp>

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdio>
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

void add_msg(std::vector<domain::Msg>& msgs, uint64_t seq, std::string text) {
    msgs.push_back(domain::Msg{seq, pid_of(kRoot), std::move(text)});
}

bool same_entry(const memory::LongTermEntry& a, const memory::LongTermEntry& b) {
    return a.id == b.id && a.content == b.content && a.source_seqs == b.source_seqs &&
           a.observed_seq == b.observed_seq && a.valid.from_seq == b.valid.from_seq &&
           a.valid.to_seq == b.valid.to_seq && a.session == b.session && a.persona == b.persona &&
           a.importance == b.importance && a.kind == b.kind && a.supersedes == b.supersedes;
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

bool recalled(memory::Store& store, std::string_view needle) {
    const auto v = store.view();
    if (!v) return false;
    const domain::PrincipalId rooms[]{pid_of(kRoot)};
    std::vector<memory::Recalled> hits;
    v->recall(pid_of(kAlice), rooms, needle, 1000, 8, hits);
    for (const auto& h : hits) {
        if (h.content.find(needle) != std::string::npos) return true;
    }
    return false;
}

bool wait_recall(memory::Store& store, std::string_view needle) {
    for (int i = 0; i < 150; ++i) {
        if (recalled(store, needle)) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return false;
}

}   // namespace

TEST_CASE("反思：全量折叠与增量折叠逐位同构", "[golden][memory][reflection]") {
    const auto sid = sid_of(kSess);
    const auto persona = pid_of(kAlice);
    session::ReflectionPolicy p;
    p.window_msgs = 2;

    std::vector<domain::Msg> msgs;
    add_msg(msgs, 1, "青石上落了一片桂叶。");
    add_msg(msgs, 2, "她说今晚不必点灯。");
    add_msg(msgs, 3, "夜风起了。");
    add_msg(msgs, 4, "远处的钟响了一声。");
    add_msg(msgs, 5, "半窗不入册。");

    const auto all = session::rebuild_reflection(msgs, sid, persona, persona, p);
    REQUIRE(all.size() == 3);   // 5 条 / 窗口 2 = 2 完整窗口 + 1 残窗

    // 模拟"运行时先有 2 条、后来新增 3 条"：两次增量拼接 == 一次全量重建。
    std::vector<domain::Msg> head(msgs.begin(), msgs.begin() + 2);
    const auto first = session::rebuild_reflection(head, sid, persona, persona, p);
    REQUIRE(first.size() == 1);   // 恰好一窗，无残窗
    auto plus = session::reflect_memory(msgs, sid, persona, persona, p, 1, {});
    REQUIRE(plus.entries.size() == 2);   // 第二个完整窗口 + 残窗

    std::vector<memory::LongTermEntry> incr = first;
    for (auto& e : plus.entries) incr.push_back(std::move(e));
    REQUIRE(incr.size() == all.size());
    for (std::size_t i = 0; i < all.size(); ++i) {
        REQUIRE(same_entry(incr[i], all[i]));
    }

    // 残窗细化：再添两条 → 第 3 窗成立，新残窗 supersedes 上一残窗（ADD-only，不改旧条目）。
    msgs.push_back(domain::Msg{6, pid_of(kRoot), "又起风了。"});
    msgs.push_back(domain::Msg{7, pid_of(kRoot), "灯灭了。"});
    auto refined = session::reflect_memory(msgs, sid, persona, persona, p, 3, plus.tail_id);
    REQUIRE(refined.entries.size() == 1);
    REQUIRE(refined.entries.front().supersedes == plus.tail_id);

    // 重投递幂等：同窗口再折一次，submit 不新增。
    memory::Store st;
    REQUIRE(st.submit_candidates(all) == all.size());
    REQUIRE(st.submit_candidates(all) == 0);
    REQUIRE(st.candidate_count() == all.size());
}

TEST_CASE("反思：运行期新对话增量入册，写者在册外完成 publish", "[golden][memory][reflection][runtime]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-refl-" + UlidFactory{}.next().str());
    const auto seg = dir / "seg";
    const auto snaps = dir / "snap";
    const auto sid = sid_of(kSess);

    domain::DomainRegistry reg;
    build_world(reg);
    memory::Store store;
    memory::MemoryWriter writer(store);   // 单写者：submit+publish 不占会话 loop
    gateway::FakeProvider prov({"【千鹤】嗯。"});
    gateway::Gateway gw(prov);   // 驱动借用：须活到 Host 收尾之后
    session::ReflectionPolicy rp;
    rp.window_msgs = 2;   // 小窗口：两条消息即成为一个完整窗口

    auto pool = exec::LoopPool::create(1);
    REQUIRE(pool.has_value());
    session::Host::Deps hd{*pool, reg, snapshot_of(reg), 50, seg, snaps};
    hd.memory = &store;
    hd.memory_writer = &writer;
    hd.reflection_policy = rp;
    auto host = session::Host::create(hd);
    REQUIRE(host.has_value());
    // 未启动的池也须排空 writer 的完成通知，且断言失败时同样收尾。
    struct StopHost {
        session::Host& host;
        ~StopHost() { host.stop(); }
    } stop_host{*host};
    auto created = host->create_session(sid, 0);
    REQUIRE(created.has_value());
    auto* rt = *created;

    session::DeliberationConfig cfg;
    cfg.memory = &store;
    auto drv = std::make_unique<session::DeliberationDriver>(
        pid_of(kAlice), gw, std::vector<std::string>{"……"}, cfg);
    const bool attached = host->attach_autonomy(sid, pid_of(kAlice), std::move(drv));
    REQUIRE(attached);

    // 单写者纪律：SessionRuntime 归 loop 独占。本用例**不启动拍泵**，改在测试线程
    // 上直接驱动拍（自管模式）。此前既 start() 又手动 on_tick，等于两个线程同时
    // 驱动同一运行时——那是数据竞争，实测偶发 SIGSEGV。
    uint64_t now = 0;
    auto emit = [&](std::string text, uint64_t n) {
        char buf[32];
        // ULID 固定 26 字符 Crockford Base32：24 字符前缀 + 2 位序号。
        std::snprintf(buf, sizeof(buf), "01ARZ3NDEKTSV4RRFFQ69G5F%02llu",
                      static_cast<unsigned long long>(n));
        session::Command c;
        c.id = CommandId::from_string(buf).value();
        c.actor = pid_of(kRoot);
        c.action = session::CmdAction::SendMessage;
        c.text = std::move(text);
        REQUIRE(rt->enqueue(std::move(c)) == session::SessionRuntime::Enqueue::Ok);
        (void)rt->drain(64);
    };
    auto tick = [&](const uint64_t step) {
        now += step;
        (void)rt->advance_clock(now);   // 轮式到期 → on_tick → maybe_reflect
        (void)rt->drain(64);
    };

    // 第一个完整窗口 → 增量入册（写者线程发布，召回无锁读立即可见）。
    emit("青石上落了一片桂叶。", 1);
    emit("她说今晚不必点灯。", 2);
    tick(50);
    REQUIRE(wait_recall(store, "桂叶"));
    REQUIRE(writer.published() >= 1);

    // 第二个完整窗口 → 新消息同样入册，旧窗口仍在（不同时段场景互不取代）
    emit("夜风起了。", 3);
    emit("远处的钟响了一声。", 4);
    tick(50);
    REQUIRE(wait_recall(store, "夜风"));

    host->stop();   // 池未启动则内联 quiesce，并等待落盘之后的 writer notify 回投结束
    writer.wait_idle();
    REQUIRE(store.candidate_count() >= 2);
}

TEST_CASE("关系路：命名提及抽取为 Fact，倒排可重建并召回", "[golden][memory][relation][reflection]") {
    const auto sid = sid_of(kSess);
    const auto root = pid_of(kRoot), persona = pid_of(kAlice);
    std::vector<domain::Msg> msgs;
    add_msg(msgs, 1, "苍月千鹤今天到过庭院。");
    add_msg(msgs, 2, "她说起桂叶落了一地。");

    const session::RelationName names[]{{root, root.str()}, {persona, "苍月千鹤"}};
    const auto facts = session::extract_relation_facts(msgs, sid, root, persona, names);
    REQUIRE(facts.size() == 1);   // 仅第 1 条消息点名；第 2 条的"她"不是名字
    REQUIRE(facts.front().kind == memory::EntryKind::Fact);
    REQUIRE(facts.front().content == root.str() + "|mentions|苍月千鹤");
    REQUIRE(facts.front().source_seqs == std::vector<uint64_t>{1});
    REQUIRE(facts.front().observed_seq == 1);

    // 确定性：同输入两次抽取逐位相同。
    const auto again = session::extract_relation_facts(msgs, sid, root, persona, names);
    REQUIRE(again.size() == facts.size());
    REQUIRE(same_entry(again.front(), facts.front()));

    // 入册 → 发布 → 关系倒排重建（N2：删库重建逐位一致）。
    memory::Store store;
    REQUIRE(store.submit_candidates(facts) == 1);
    store.publish();
    const auto view = store.view();
    REQUIRE(view != nullptr);
    relation::RelationIndex idx, idx2;
    idx.rebuild(*view);
    idx2.rebuild(*view);
    REQUIRE(idx.entity_count() == idx2.entity_count());
    REQUIRE(idx.total_postings() == idx2.total_postings());
    REQUIRE(idx.total_postings() >= 2);   // subject 与 object 双侧入倒排

    // 关系路提案：查询命中实体 → 该 Fact 可越过相关性闸入册，propagator 与标签同构。
    std::vector<memory::Recalled> hits;
    const auto proposer = idx.proposer();
    const domain::PrincipalId rooms[]{root};
    view->recall(persona, rooms, "苍月千鹤", 100, 8, hits, &proposer);
    REQUIRE_FALSE(hits.empty());
    REQUIRE(hits.front().content == facts.front().content);
}

TEST_CASE("写者：满即拒保留原批，不阻塞调用方", "[golden][memory][reflection][backpressure]") {
    memory::Store store;
    memory::MemoryWriter writer(store, memory::MemoryWriter::Options{0});
    memory::LongTermEntry e;
    e.content = "满队列测试";
    e.source_seqs.push_back(1);
    std::vector<memory::LongTermEntry> batch{e};

    REQUIRE_FALSE(writer.try_submit(batch));
    REQUIRE(batch.size() == 1);   // 拒绝不得掏空提交方的批（否则重试会丢窗口）
    REQUIRE(writer.overflows() == 1);
    writer.shutdown();
}
