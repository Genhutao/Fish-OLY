// P05 压缩事务锁与 surface replace（docs/04-engineering.md M2-4 / 提案 §4.2 P05）。
//   事务：start（上锁）→ 摘要 message.appended（durable）→ summary{shadowed_seqs} → end（解锁）。
//   有效视图 effective_view = fold(append / replace)：原文离场、摘要留下，日志全量留存。
//   三条验收：
//     ① 压缩后投影只剩摘要，日志仍可完整考古，recover 后投影逐条一致；
//     ② 回滚到压缩之前 → 那次替换被撤销，原文回到视图（否则"还给"不回来）；
//     ③ 有 start 无 end（进程被杀）→ recover 补写 board.compact.recovered 清锁，且幂等。
#include <oly/codec/codec.hpp>
#include <oly/core/id.hpp>
#include <oly/core/ulid.hpp>
#include <oly/domain/domain.hpp>
#include <oly/events/envelope.hpp>
#include <oly/exec/tick_wheel.hpp>
#include <oly/logdb/store.hpp>
#include <oly/session/replay.hpp>
#include <oly/session/session_runtime.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <filesystem>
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
constexpr const char* kBob = "01ARZ3NDEKTSV4RRFFQ69G5FCX";
constexpr const char* kSess = "01ARZ3NDEKTSV4RRFFQ69G5FDY";

void build_world(domain::DomainRegistry& reg) {
    domain::Principal r;
    r.id = r.owner = pid_of(kRoot);
    REQUIRE(reg.add_principal(r).has_value());
    domain::Principal p;
    p.id = pid_of(kAlice);
    p.kind = domain::PrincipalKind::Persona;
    p.owner = pid_of(kRoot);
    REQUIRE(reg.add_principal(p).has_value());
    REQUIRE(reg.add_persona(p.id, pid_of(kRoot), domain::CardBody{"苍月千鹤", "锚", ""}).has_value());
    domain::Principal b;
    b.id = pid_of(kBob);
    REQUIRE(reg.add_principal(b).has_value());
    domain::Session s;
    s.id = sid_of(kSess);
    s.owner = pid_of(kRoot);
    s.canon = "月下庭院。";
    s.members.push_back(domain::Member{s.owner, domain::SessionRole::Owner, 0});
    s.members.push_back(domain::Member{pid_of(kAlice), domain::SessionRole::Member, 0});
    s.members.push_back(domain::Member{pid_of(kBob), domain::SessionRole::Member, 0});
    REQUIRE(reg.create_session(s).has_value());
}

session::Command user_say(const std::string& text) {
    session::Command c;
    c.id = CommandId::from_bytes(UlidFactory{}.next().bytes());
    c.actor = pid_of(kRoot);
    c.action = session::CmdAction::SendMessage;
    c.text = text;
    return c;
}

session::Command persona_say(const std::string& text) {
    session::Command c;
    c.id = CommandId::from_bytes(UlidFactory{}.next().bytes());
    c.actor = pid_of(kAlice);
    c.action = session::CmdAction::SendMessage;
    c.text = text;
    return c;
}

session::Command compact(const domain::PrincipalId actor, const uint64_t from, const uint64_t to) {
    session::Command c;
    c.id = CommandId::from_bytes(UlidFactory{}.next().bytes());
    c.actor = actor;
    c.action = session::CmdAction::CompactBoard;
    c.from_seq = from;
    c.read_seq = to;
    return c;
}

session::Command director(const session::CmdAction action, const std::string& text = {}) {
    session::Command c;
    c.id = CommandId::from_bytes(UlidFactory{}.next().bytes());
    c.actor = pid_of(kRoot);
    c.action = action;
    c.text = text;
    return c;
}

std::vector<std::string> message_texts(domain::DomainRegistry& reg) {
    std::vector<std::string> out;
    for (const auto& m : reg.session(sid_of(kSess))->messages) out.push_back(m.text);
    return out;
}

std::size_t count_type(const logdb::SegmentStore& store, const std::string& type) {
    const auto all = store.read_range(0, 4096);
    REQUIRE(all.has_value());
    std::size_t n = 0;
    for (const auto& e : all.value()) {
        if (e.type == type) ++n;
    }
    return n;
}

std::filesystem::path temp_dir() {
    return std::filesystem::temp_directory_path() /
           ("oly-golden-compact-" + UlidFactory{}.next().str());
}

}   // namespace

TEST_CASE("P05 压缩：投影只剩摘要，日志仍全量，recover 后逐条一致", "[golden][compact]") {
    const auto dir = temp_dir();
    domain::DomainRegistry reg;
    build_world(reg);
    auto store = logdb::SegmentStore::open(
        dir, events::StreamRef{events::StreamKind::Session, sid_of(kSess).bytes()}, 0);
    REQUIRE(store.has_value());
    exec::TickWheel wheel;
    session::SessionRuntime::Deps deps{reg, *store, wheel, 1000, {}};

    {
        auto rt = session::SessionRuntime::create(sid_of(kSess), deps, 0);
        REQUIRE(rt.has_value());
        for (int i = 1; i <= 6; ++i) {
            REQUIRE(rt->enqueue(user_say("第" + std::to_string(i) + "句")) ==
                    session::SessionRuntime::Enqueue::Ok);
        }
        (void)rt->drain(64);
        REQUIRE(message_texts(reg).size() == 6);
        REQUIRE(count_type(*store, "message.appended") == 6);

        // 压缩 [1,6]：六句原文 → 一条摘要
        REQUIRE(rt->enqueue(compact(pid_of(kRoot), 1, 6)) ==
                session::SessionRuntime::Enqueue::Ok);
        (void)rt->drain(64);

        const auto after = message_texts(reg);
        REQUIRE(after.size() == 1);
        REQUIRE(after.front().find("第1句") != std::string::npos);
        REQUIRE(after.front().find("第6句") != std::string::npos);
        REQUIRE(after.front().find("；") != std::string::npos);
        REQUIRE(rt->compact_open() == 0);   // 事务收尾：锁已释放

        // 日志仍全量：6 条原文 + 1 条摘要（审计/考古不丢）
        REQUIRE(count_type(*store, "message.appended") == 7);
        REQUIRE(count_type(*store, "board.compact.start") == 1);
        REQUIRE(count_type(*store, "board.compact.summary") == 1);
        REQUIRE(count_type(*store, "board.compact.end") == 1);

        // 摘要消息的 causes 指向 summary（"这条摘要为何存在"可展开）
        const auto all = store->read_range(0, 4096);
        REQUIRE(all.has_value());
        bool cause_seen = false;
        for (const auto& e : all.value()) {
            if (e.type == "message.appended" && !e.causes.empty()) cause_seen = true;
            if (e.type == "board.compact.summary") {
                codec::Decoder d(e.payload_bin);
                const auto n = d.u32();
                REQUIRE(d.ok());
                REQUIRE(n == 6);   // 替换声明必须覆盖整个窗口
            }
        }
        REQUIRE(cause_seen);
    }

    // 折叠出的有效压缩窗：6 条原文全部记为 shadowed（供记忆过滤 02 §5.3 规则 5）
    {
        auto rec = session::recover(*store, std::nullopt);
        REQUIRE(rec.has_value());
        REQUIRE(rec->shadowed_seqs.size() == 6);
        REQUIRE(rec->messages.size() == 1);
    }
    auto rt2 = session::SessionRuntime::recover(sid_of(kSess), deps, 0);
    REQUIRE(rt2.has_value());
    const auto replayed = message_texts(reg);
    REQUIRE(replayed.size() == 1);   // effective_view 与线上一致（不是"又还原成 6 条"）
    REQUIRE(replayed.front().find("第1句") != std::string::npos);
    REQUIRE(rt2->compact_open() == 0);
    REQUIRE(count_type(*store, "board.compact.recovered") == 0);   // 无残留 → 不写恢复
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_CASE("P05 回滚到压缩之前：替换被撤销，原文回到视图", "[golden][compact]") {
    const auto dir = temp_dir();
    domain::DomainRegistry reg;
    build_world(reg);
    auto store = logdb::SegmentStore::open(
        dir, events::StreamRef{events::StreamKind::Session, sid_of(kSess).bytes()}, 0);
    REQUIRE(store.has_value());
    exec::TickWheel wheel;
    session::SessionRuntime::Deps deps{reg, *store, wheel, 1000, {}};

    {
        auto rt = session::SessionRuntime::create(sid_of(kSess), deps, 0);
        REQUIRE(rt.has_value());
        for (int i = 1; i <= 6; ++i) {
            REQUIRE(rt->enqueue(user_say("第" + std::to_string(i) + "句")) ==
                    session::SessionRuntime::Enqueue::Ok);
        }
        (void)rt->drain(64);
        REQUIRE(rt->enqueue(compact(pid_of(kRoot), 1, 6)) ==
                session::SessionRuntime::Enqueue::Ok);
        (void)rt->drain(64);
        REQUIRE(message_texts(reg).size() == 1);
    }

    // 回滚到 seq=3（压缩之前）：摘要与替换一起撤销 → 第 1..3 句回归
    auto rt2 = session::SessionRuntime::recover(sid_of(kSess), deps, 0);
    REQUIRE(rt2.has_value());
    REQUIRE(message_texts(reg).size() == 1);
    session::Command rb;
    rb.id = CommandId::from_bytes(UlidFactory{}.next().bytes());
    rb.actor = pid_of(kRoot);
    rb.action = session::CmdAction::DirectorRollback;
    rb.read_seq = 3;
    REQUIRE(rt2->enqueue(rb) == session::SessionRuntime::Enqueue::Ok);
    (void)rt2->drain(64);

    const auto after = message_texts(reg);
    REQUIRE(after.size() == 3);
    for (std::size_t i = 0; i < after.size(); ++i) {
        REQUIRE(after[i] == "第" + std::to_string(i + 1) + "句");
    }

    // 全量重放同一份日志 → 与回滚后的投影逐条一致（effective_view 确定性）
    auto rt3 = session::SessionRuntime::recover(sid_of(kSess), deps, 0);
    REQUIRE(rt3.has_value());
    REQUIRE(message_texts(reg) == after);
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_CASE("P05 崩溃残留：有 start 无 end → 补写 recovered 清锁且幂等", "[golden][compact]") {
    const auto dir = temp_dir();
    domain::DomainRegistry reg;
    build_world(reg);
    auto store = logdb::SegmentStore::open(
        dir, events::StreamRef{events::StreamKind::Session, sid_of(kSess).bytes()}, 0);
    REQUIRE(store.has_value());
    exec::TickWheel wheel;
    session::SessionRuntime::Deps deps{reg, *store, wheel, 1000, {}};

    uint64_t start_seq = 0;
    {
        auto rt = session::SessionRuntime::create(sid_of(kSess), deps, 0);
        REQUIRE(rt.has_value());
        REQUIRE(rt->enqueue(user_say("第一句")) == session::SessionRuntime::Enqueue::Ok);
        (void)rt->drain(64);
    }

    // 模拟"压缩到一半进程被杀"：只留下 start，没有 end
    {
        const auto all = store->read_range(0, 4096);
        REQUIRE(all.has_value());
        const uint64_t head = all.value().back().seq + 1;
        events::EventEnvelope e;
        e.stream = events::StreamRef{events::StreamKind::Session, sid_of(kSess).bytes()};
        e.seq = head;
        e.kind = events::EventKind::Fact;
        e.type = "board.compact.start";
        codec::Encoder p;
        p.u64(1);
        p.u64(1);
        e.payload_bin = std::move(p).take();
        events::seal(e);
        std::vector<events::EventEnvelope> batch{e};
        REQUIRE(store->append(batch).has_value());
        start_seq = head;
    }

    auto rt = session::SessionRuntime::recover(sid_of(kSess), deps, 0);
    REQUIRE(rt.has_value());
    REQUIRE(rt->compact_open() == 0);                                    // 锁已清
    REQUIRE(count_type(*store, "board.compact.recovered") == 1);         // 补写恢复事实
    // 崩溃前的原文没有被误删（无 summary 声明 → 不替换）
    REQUIRE(message_texts(reg).size() == 1);
    REQUIRE(message_texts(reg).front() == "第一句");

    // 幂等：再恢复一次不再补写
    auto again = session::SessionRuntime::recover(sid_of(kSess), deps, 0);
    REQUIRE(again.has_value());
    REQUIRE(count_type(*store, "board.compact.recovered") == 1);
    (void)start_seq;
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_CASE("P05 拒绝路径：非 owner / 空窗 / 冻结", "[golden][compact]") {
    const auto dir = temp_dir();
    domain::DomainRegistry reg;
    build_world(reg);
    auto store = logdb::SegmentStore::open(
        dir, events::StreamRef{events::StreamKind::Session, sid_of(kSess).bytes()}, 0);
    REQUIRE(store.has_value());
    exec::TickWheel wheel;
    session::SessionRuntime::Deps deps{reg, *store, wheel, 1000, {}};
    auto rt = session::SessionRuntime::create(sid_of(kSess), deps, 0);
    REQUIRE(rt.has_value());
    REQUIRE(rt->enqueue(user_say("第一句")) == session::SessionRuntime::Enqueue::Ok);
    (void)rt->drain(64);

    // 非 owner（普通成员）：denial 且不产生压缩事件
    REQUIRE(rt->enqueue(compact(pid_of(kBob), 1, 1)) == session::SessionRuntime::Enqueue::Ok);
    (void)rt->drain(64);
    REQUIRE(count_type(*store, "board.compact.start") == 0);
    REQUIRE(count_type(*store, "cmd.denied") == 1);

    // 空窗
    REQUIRE(rt->enqueue(compact(pid_of(kRoot), 100, 200)) ==
            session::SessionRuntime::Enqueue::Ok);
    (void)rt->drain(64);
    REQUIRE(count_type(*store, "board.compact.start") == 0);

    // 冻结（pause full）：只读
    REQUIRE(rt->enqueue(director(session::CmdAction::DirectorPause, "full")) ==
            session::SessionRuntime::Enqueue::Ok);
    (void)rt->drain(64);
    REQUIRE(rt->enqueue(compact(pid_of(kRoot), 1, 1)) == session::SessionRuntime::Enqueue::Ok);
    (void)rt->drain(64);
    REQUIRE(count_type(*store, "board.compact.start") == 0);
    REQUIRE(message_texts(reg).size() == 1);
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_CASE("P05 压缩：摘要按完整轮截断，不把一问一答拆开", "[golden][compact]") {
    // 轮级优先于消息级：四段（问1/答1/问2/答2）拼接 269 字节 > 240。
    // 轮1 = 问1(20) + 分隔符 + 答1(100) = 123；轮2 结束在 269。
    // 按轮截断 → 只保留完整轮1（123）；按消息截断则会留下轮2 的问2（146）。
    const auto dir = temp_dir();
    domain::DomainRegistry reg;
    build_world(reg);
    auto store = logdb::SegmentStore::open(
        dir, events::StreamRef{events::StreamKind::Session, sid_of(kSess).bytes()}, 0);
    REQUIRE(store.has_value());
    exec::TickWheel wheel;
    session::SessionRuntime::Deps deps{reg, *store, wheel, 1000, {}};
    auto rt = session::SessionRuntime::create(sid_of(kSess), deps, 0);
    REQUIRE(rt.has_value());

    const std::string q1 = "问甲" + std::string(14, 'q');    // 6 + 14 = 20 字节
    const std::string a1 = "答甲" + std::string(94, 'a');    // 6 + 94 = 100
    const std::string q2 = "问乙" + std::string(14, 'Q');    // 20
    const std::string a2 = "答乙" + std::string(114, 'A');   // 120
    REQUIRE(q1.size() == 20);
    REQUIRE(a1.size() == 100);
    REQUIRE(q2.size() == 20);
    REQUIRE(a2.size() == 120);

    REQUIRE(rt->enqueue(user_say(q1)) == session::SessionRuntime::Enqueue::Ok);
    REQUIRE(rt->enqueue(persona_say(a1)) == session::SessionRuntime::Enqueue::Ok);
    REQUIRE(rt->enqueue(user_say(q2)) == session::SessionRuntime::Enqueue::Ok);
    REQUIRE(rt->enqueue(persona_say(a2)) == session::SessionRuntime::Enqueue::Ok);
    (void)rt->drain(64);
    REQUIRE(rt->enqueue(compact(pid_of(kRoot), 1, 4)) == session::SessionRuntime::Enqueue::Ok);
    (void)rt->drain(64);

    const auto after = message_texts(reg);
    REQUIRE(after.size() == 1);
    const std::string& sum = after.front();
    REQUIRE(sum == q1 + "；" + a1);            // 恰好完整轮1
    REQUIRE(sum.size() == 123);
    // 轮2 任何片段都不出现——否则就是"我问了乙但摘要说没问"
    REQUIRE(sum.find("问乙") == std::string::npos);
    REQUIRE(sum.find("答乙") == std::string::npos);

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_CASE("P05 压缩：摘要超限按整条消息截断，不从句子中间劈开", "[golden][compact]") {
    // 三句各 90 字节 → 拼接 276 字节 > 240 上限。旧实现硬切在 240，会切开第二句；
    // 现在只能停在"两条消息的边界"（183 字节），宁可少留一句。
    const auto dir = temp_dir();
    domain::DomainRegistry reg;
    build_world(reg);
    auto store = logdb::SegmentStore::open(
        dir, events::StreamRef{events::StreamKind::Session, sid_of(kSess).bytes()}, 0);
    REQUIRE(store.has_value());
    exec::TickWheel wheel;
    session::SessionRuntime::Deps deps{reg, *store, wheel, 1000, {}};
    auto rt = session::SessionRuntime::create(sid_of(kSess), deps, 0);
    REQUIRE(rt.has_value());

    const std::string a = "甲" + std::string(87, 'x');   // 3 + 87 = 90 字节
    const std::string b = "乙" + std::string(87, 'y');
    const std::string c = "丙" + std::string(87, 'z');
    for (const auto* s : {&a, &b, &c}) {
        REQUIRE(rt->enqueue(user_say(*s)) == session::SessionRuntime::Enqueue::Ok);
    }
    (void)rt->drain(64);
    REQUIRE(rt->enqueue(compact(pid_of(kRoot), 1, 3)) == session::SessionRuntime::Enqueue::Ok);
    (void)rt->drain(64);

    const auto after = message_texts(reg);
    REQUIRE(after.size() == 1);
    const std::string& sum = after.front();
    // 整条边界截断：恰好是前两条 + 分隔符（90 + 3 + 90 = 183）
    REQUIRE(sum == a + "；" + b);
    REQUIRE(sum.size() == 183);
    // 反证：绝不能出现第三句的片段，也不能出现第二句被切一半的尾缀
    REQUIRE(sum.find("丙") == std::string::npos);
    REQUIRE(sum.find('z') == std::string::npos);

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}
