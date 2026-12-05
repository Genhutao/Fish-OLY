// 单元：记忆册落盘（docs/04-engineering.md R10）——往返逐位一致 / 覆盖判定 / 坏文件退回。
#include <oly/core/id.hpp>
#include <oly/memory/memory.hpp>
#include <oly/memory/memory_persist.hpp>

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace oly;

namespace {

const auto kOwner = PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FAV").value();
const auto kPersona = PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FBW").value();
const auto kSession = SessionId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FDY").value();

memory::LongTermEntry cand(const std::string& content, const uint64_t seq0, const double imp) {
    memory::LongTermEntry e;
    e.owner = kOwner;
    e.persona = kPersona;
    e.session = kSession;
    e.kind = memory::EntryKind::Summary;
    e.content = content;
    e.importance = imp;
    e.initial_importance = imp;
    e.source_seqs = {seq0, seq0 + 1};
    e.valid = memory::TimeRange{seq0, ~0ull};
    e.observed_seq = seq0 + 1;
    e.last_seq = seq0 + 3;
    e.confidence = 0.9;
    e.generation = 2;
    e.card_version = 3;
    e.tags = {"\u6708\u4e0b", "anchor"};
    return e;
}

// LongTermEntry \u672a\u63d0\u4f9b\u76f8\u7b49\u8fd0\u7b97\uff08\u5b83\u662f\u6570\u636e\u4f53\uff0c\u4e0d\u60f3\u7ed9\u8bed\u4e49\uff09\u2014\u2014\u8fd9\u91cc\u6309**\u5168\u5b57\u6bb5**\u6821\u9a8c\u3002
bool same_entry(const memory::LongTermEntry& a, const memory::LongTermEntry& b) {
    return a.id == b.id && a.owner == b.owner && a.persona == b.persona &&
           a.session.bytes() == b.session.bytes() && a.source_seqs == b.source_seqs &&
           a.card_version == b.card_version && a.kind == b.kind && a.content == b.content &&
           a.importance == b.importance && a.valid.from_seq == b.valid.from_seq &&
           a.valid.to_seq == b.valid.to_seq && a.generation == b.generation &&
           a.confidence == b.confidence && a.observed_seq == b.observed_seq &&
           a.supersedes == b.supersedes && a.initial_importance == b.initial_importance &&
           a.last_seq == b.last_seq && a.tags == b.tags;
}

struct TempFile {
    std::filesystem::path path;
    explicit TempFile(const std::string& tag)
        : path(std::filesystem::temp_directory_path() /
               ("oly-memdump-" + tag + "-" + oly::UlidFactory{}.next().str() + ".bin")) {}
    ~TempFile() {
        std::error_code ec;
        std::filesystem::remove(path, ec);
        std::filesystem::remove(path.string() + ".tmp", ec);
    }
};

}   // namespace

TEST_CASE("R10 记忆册落盘：导出→写→读→采用 逐位一致", "[unit][memory][persist]") {
    memory::Store src;
    std::vector<memory::LongTermEntry> batch{
        cand("\u6708\u4e0b\u521d\u89c1\uff0c\u8c08\u53ca\u951a\u70b9\u3002", 1, 0.5),
        cand("\u6842\u5f71\u4e0b\u5171\u996e\uff0c\u7ea6\u5b9a\u518d\u4f1a\u3002", 5, 0.3)};
    // \u4e00\u6761\u6307\u5411\u65e7\u6761\u7684\u66f4\u65b0\uff1a\u5931\u6548\u94fe\u5fc5\u987b\u8ddf\u7740\u843d\u76d8\uff08\u65f6\u95f4\u65c5\u884c\u9760\u5b83\uff09
    auto newer = cand("\u6842\u5f71\u4e0b\u5171\u996e\uff0c\u7ea6\u5b9a\u518d\u4f1a\u3002\uff08\u7ec6\u5316\uff09", 7, 0.35);
    newer.supersedes = MemoryId::from_bytes({});
    batch.push_back(newer);
    REQUIRE(src.submit_candidates(batch) == 3);
    src.publish();

    const auto items = src.export_entries();
    REQUIRE(items.size() == 3);
    // \u5bfc\u51fa\u7684\u6307\u7eb9\u5fc5\u987b\u4e0e\u91cd\u7b97\u4e00\u81f4\uff08\u8fd9\u662f"\u52a0\u8f7d\u65f6\u4e0d\u91cd\u7b97 SHA-256"\u7684\u524d\u63d0\uff09
    for (const auto& [fp, e] : items) REQUIRE(fp == memory::fingerprint(e));

    const TempFile file("roundtrip");
    REQUIRE(memory::save_memory_dump(file.path, items).has_value());

    auto loaded = memory::load_memory_dump(file.path);
    REQUIRE(loaded.has_value());
    REQUIRE(loaded.value().has_value());
    REQUIRE(loaded.value()->items.size() == 3);
    for (std::size_t i = 0; i < items.size(); ++i) {
        REQUIRE(loaded.value()->items[i].first == items[i].first);   // \u6307\u7eb9\u5b57\u8282\u76f8\u7b49
        REQUIRE(same_entry(loaded.value()->items[i].second, items[i].second));
    }

    // \u91c7\u7528\u5230\u7a7a\u518c\uff1a\u6761\u6570\u4e0e\u53ec\u56de\u540d\u6b21\u4e0e\u6e90\u518c\u4e00\u81f4
    memory::Store dst;
    auto copy = loaded.value()->items;
    dst.adopt(std::move(copy));
    REQUIRE(dst.candidate_count() == src.candidate_count());

    const std::vector<PrincipalId> members{kOwner, kPersona};
    std::vector<memory::Recalled> a, b;
    src.view()->recall(kPersona, members, "\u6842\u5f71\u4e0b\u5171\u996e", 99, 5, a);
    dst.view()->recall(kPersona, members, "\u6842\u5f71\u4e0b\u5171\u996e", 99, 5, b);
    REQUIRE(a.size() == b.size());
    REQUIRE_FALSE(a.empty());
    for (std::size_t i = 0; i < a.size(); ++i) {
        REQUIRE(a[i].id == b[i].id);
        REQUIRE(a[i].content == b[i].content);
    }
}

TEST_CASE("R10 覆盖判定：observed_seq 报出已折到的位点", "[unit][memory][persist]") {
    memory::Store st;
    REQUIRE(st.covered_seq(kSession, kPersona) == 0);   // \u7a7a\u518c = \u672a\u8986\u76d6
    std::vector<memory::LongTermEntry> batch{cand("a", 1, 0.5), cand("b", 9, 0.5)};
    REQUIRE(st.submit_candidates(batch) == 2);
    st.publish();
    // \u7b2c\u4e8c\u6761 observed_seq = 10\u3001last_seq = 12 \u21d2 \u53d6\u8f83\u5927\u8005 12
    REQUIRE(st.covered_seq(kSession, kPersona) == 12);
    // \u5176\u4ed6\u4f1a\u8bdd\u4e0d\u88ab\u6c61\u67d3
    REQUIRE(st.covered_seq(SessionId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FZZ").value(),
                           kPersona) == 0);
}

TEST_CASE("R10 坏文件退回：改字节 → 视同无快照", "[unit][memory][persist]") {
    memory::Store st;
    std::vector<memory::LongTermEntry> batch{cand("x", 1, 0.5)};
    REQUIRE(st.submit_candidates(batch) == 1);
    st.publish();
    const auto items = st.export_entries();

    const TempFile file("corrupt");
    REQUIRE(memory::save_memory_dump(file.path, items).has_value());

    // \u6539\u4e00\u4e2a body \u5b57\u8282\uff08\u4fdd\u7559\u5e27\u5934\uff09\u2192 \u5185\u5bb9\u54c8\u5e0c\u4e0d\u7b26 \u2192 nullopt\uff08\u9000\u56de\u91cd\u653e\uff09
    {
        std::fstream f(file.path, std::ios::in | std::ios::out | std::ios::binary);
        REQUIRE(f.good());
        f.seekg(-1, std::ios::end);
        char c = 0;
        f.read(&c, 1);
        c = static_cast<char>(c ^ 0x5A);
        f.clear();
        f.seekp(-1, std::ios::end);
        f.write(&c, 1);
    }
    auto bad = memory::load_memory_dump(file.path);
    REQUIRE(bad.has_value());
    REQUIRE_FALSE(bad.value().has_value());

    // \u4e0d\u5b58\u5728\u7684\u6587\u4ef6 = \u9996\u6b21\u542f\u52a8\uff08\u4e5f\u662f nullopt\uff0c\u4e0d\u662f\u9519\u8bef\uff09
    auto none = memory::load_memory_dump(file.path.string() + ".missing");
    REQUIRE(none.has_value());
    REQUIRE_FALSE(none.value().has_value());
}
