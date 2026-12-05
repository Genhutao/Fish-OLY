// 时间旅行截断重放（recover_at）：只折 seq<=at_seq 的事实，得到历史投影。
//
// 判据（可证伪）：
//   ① at_seq 早于某事件 → 该事件效果在投影中缺席（消息/在场/虚拟拍）；
//   ② at_seq = 流尾 与常规 recover(nullopt) 投影逐字段一致（同一 fold，非第二真相源）；
//   ③ at_seq 超出流尾 → 夹到当前态，不报错、不编造；
//   ④ 快照含未来态时，recover_at 忽略快照，不把未来消息混进历史答案。
#include <oly/codec/codec.hpp>
#include <oly/core/id.hpp>
#include <oly/core/ulid.hpp>
#include <oly/events/envelope.hpp>
#include <oly/logdb/store.hpp>
#include <oly/session/replay.hpp>

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

using namespace oly;

namespace {

events::StreamRef make_stream() {
    events::StreamRef s;
    s.kind = events::StreamKind::Session;
    s.id = SessionId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FAV").value().bytes();
    return s;
}

events::EventEnvelope make_event(const std::string& type, std::vector<std::byte> payload) {
    events::EventEnvelope e;
    e.stream = make_stream();
    e.type = type;
    e.actor = PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FBW").value();
    e.command = CommandId::from_bytes(UlidFactory{}.next().bytes());
    e.kind = events::EventKind::Fact;
    e.payload_bin = std::move(payload);
    return e;
}

std::vector<std::byte> created_payload(const std::string& canon) {
    codec::Encoder p;
    p.text(canon);
    p.u32(0);   // members
    return std::move(p).take();
}

std::vector<std::byte> message_payload(const std::string& text) {
    codec::Encoder p;
    p.ulid(PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FBW").value().bytes());
    p.text(text);
    return std::move(p).take();
}

std::vector<std::byte> presence_payload(const std::uint8_t mode) {
    codec::Encoder p;
    p.ulid(PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FBW").value().bytes());
    p.u8(mode);
    p.text("mention");
    p.u64(0);
    return std::move(p).take();
}

std::vector<std::byte> canon_payload(const std::string& target, const uint64_t at_seq) {
    codec::Encoder p;
    p.text(target);
    p.text("operational");
    p.u64(at_seq);
    return std::move(p).take();
}

struct TempDir {
    std::filesystem::path path;
    explicit TempDir(const std::string& tag)
        : path(std::filesystem::temp_directory_path() /
               ("oly-replay-at-" + tag + "-" + UlidFactory{}.next().str())) {}
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

// seq: 0=created, 1..3=message(A,B,C), 4=presence(solo), 5=canon.switched(新 canon)
struct Fixture {
    TempDir dir{"fx"};
    std::optional<logdb::SegmentStore> store;

    Fixture() {
        auto s = logdb::SegmentStore::open(dir.path, make_stream(), 0);
        REQUIRE(s.has_value());
        store = std::move(*s);
        std::vector<events::EventEnvelope> batch;
        batch.push_back(make_event("session.created", created_payload("旧canon")));
        batch.push_back(make_event("message.appended", message_payload("A")));
        batch.push_back(make_event("message.appended", message_payload("B")));
        batch.push_back(make_event("message.appended", message_payload("C")));
        batch.push_back(make_event("presence.mode_changed", presence_payload(2)));  // solo
        batch.push_back(make_event("canon.switched", canon_payload("新canon", 4)));
        REQUIRE(store->append(batch).has_value());
        REQUIRE(store->committed_seq() == std::optional<uint64_t>{5});
    }
};

std::vector<std::string> texts(const session::Recovered& r) {
    std::vector<std::string> out;
    for (const auto& m : r.messages) out.push_back(m.text);
    return out;
}

}   // namespace

TEST_CASE("recover_at：at_seq 早于事件时该事件效果缺席", "[unit][session][replay-at]") {
    Fixture fx;

    // 折到 seq=1（created + A）：只有 A，没有 B/C；presence/canon 未发生。
    const auto r1 = session::recover_at(*fx.store, 1);
    REQUIRE(r1.has_value());
    REQUIRE(texts(*r1).size() == 1);
    CHECK(texts(*r1)[0] == "A");
    CHECK(r1->presence.empty());
    CHECK_FALSE(r1->canon.has_value());          // 还没有切换事件
    CHECK(r1->canon_initial == "旧canon");
    CHECK(r1->head_seq == 2);

    // 折到 seq=3：A/B/C 都在，presence/canon 仍未发生。
    const auto r3 = session::recover_at(*fx.store, 3);
    REQUIRE(r3.has_value());
    REQUIRE(texts(*r3).size() == 3);
    CHECK(r3->presence.empty());
    CHECK(r3->head_seq == 4);

    // 折到 seq=4：presence 已入投影。
    const auto r4 = session::recover_at(*fx.store, 4);
    REQUIRE(r4.has_value());
    CHECK(texts(*r4).size() == 3);
    CHECK(r4->presence.size() == 1);
    CHECK_FALSE(r4->canon.has_value());

    // 折到 seq=5：canon 切换已入投影，effective_at 边界正确。
    const auto r5 = session::recover_at(*fx.store, 5);
    REQUIRE(r5.has_value());
    CHECK(r5->canon == "新canon");
    CHECK(r5->canon_history.size() == 1);
}

TEST_CASE("recover_at：流尾与常规 recover 同源，超界夹到当前态", "[unit][session][replay-at]") {
    Fixture fx;

    const auto full = session::recover(*fx.store, std::nullopt);
    REQUIRE(full.has_value());
    const auto at_tail = session::recover_at(*fx.store, 5);
    REQUIRE(at_tail.has_value());
    CHECK(texts(*at_tail) == texts(*full));            // 逐字段同源
    CHECK(at_tail->presence.size() == full->presence.size());
    CHECK(at_tail->canon == full->canon);
    CHECK(at_tail->head_seq == full->head_seq);

    // 超出流尾：夹到当前态，不报错。
    const auto beyond = session::recover_at(*fx.store, 999);
    REQUIRE(beyond.has_value());
    CHECK(texts(*beyond) == texts(*full));
    CHECK(beyond->head_seq == full->head_seq);

    // at_seq=0：只有创世投影（session.created 折入，消息全无）。
    const auto genesis = session::recover_at(*fx.store, 0);
    REQUIRE(genesis.has_value());
    CHECK(genesis->messages.empty());
    CHECK(genesis->canon_initial == "旧canon");
    CHECK(genesis->head_seq == 1);
}

TEST_CASE("recover_at：忽略快照中的未来态，不混入历史答案", "[unit][session][replay-at]") {
    Fixture fx;
    // 构造一个"当前快照"：含全部 3 条消息 + solo presence + 新 canon，锚在 seq=5。
    session::SnapshotData snap;
    snap.seq = 5;
    snap.ticks = 10;
    snap.messages = {
        domain::Msg{1, PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FBW").value(), "A"},
        domain::Msg{2, PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FBW").value(), "B"},
        domain::Msg{3, PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FBW").value(), "C"},
    };
    // recover_at 的公开签名不接受快照；本用例验证它内部从不读快照——
    // 通过对比"传快照的常规 recover"与 recover_at 在早期位点的差异来证伪。
    // 若实现误把快照投影折入，r1 会出现 3 条消息（未来态污染）。
    const auto r1 = session::recover_at(*fx.store, 1);
    REQUIRE(r1.has_value());
    REQUIRE(texts(*r1).size() == 1);
    CHECK(texts(*r1)[0] == "A");   // 只有 A，B/C（快照里有）不得出现

    // 对照：常规 recover 带快照时确实读到 3 条——证明快照本身含未来态，
    // 上面的 r1 干净恰恰因为 recover_at 忽略了快照。
    const auto with_snap = session::recover(*fx.store, snap);
    REQUIRE(with_snap.has_value());
    CHECK(texts(*with_snap).size() == 3);
}
