// M2-7 开放面：fork/flatten + 沙盒试演 + 祖先链记忆过滤的验收测试（docs/01-architecture.md/§5）。
// 验收：分叉推演可撤回 + flatten 校验 + 祖先链过滤。
#include <oly/lineage/lineage.hpp>

#include <catch2/catch_test_macros.hpp>

#include <string_view>

using namespace oly;
using namespace oly::lineage;

namespace {

SessionId sid(std::string_view s) { return SessionId::from_string(s).value(); }

const char* A = "01ARZ3NDEKTSV4RRFFQ69G5FAV";
const char* B = "01ARZ3NDEKTSV4RRFFQ69G5FBW";
const char* C = "01ARZ3NDEKTSV4RRFFQ69G5FCX";
const char* D = "01ARZ3NDEKTSV4RRFFQ69G5FDY";
const char* E = "01ARZ3NDEKTSV4RRFFQ69G5FE2";
const char* F = "01ARZ3NDEKTSV4RRFFQ69G5FF3";
const char* G = "01ARZ3NDEKTSV4RRFFQ69G5FG4";
const char* H = "01ARZ3NDEKTSV4RRFFQ69G5FH5";
const char* I9 = "01ARZ3NDEKTSV4RRFFQ69G5FJ6";
const char* J = "01ARZ3NDEKTSV4RRFFQ69G5FK7";
const char* Z = "01ARZ3NDEKTSV4RRFFQ69G5FM9";

}   // namespace

TEST_CASE("fork：空根会话可从位点 0 分叉，非根继承前缀仍拒绝", "[lineage]") {
    Lineage lin;
    REQUIRE(lin.register_root(sid(A), sid(A)).has_value());
    // 根没有继承段：位点 0 必须可 fork（REST 乐观 202 后 apply 不得静默失败）。
    const auto child = lin.fork(sid(A), 0, sid(B));
    REQUIRE(child.has_value());
    CHECK(child->depth == 1);
    CHECK(child->committed_seq == 0);
    // 非根分支的继承前缀仍不可再分叉，否则会重复祖先历史。
    const auto into_prefix = lin.fork(sid(B), 0, sid(C));
    REQUIRE_FALSE(into_prefix.has_value());
    CHECK(into_prefix.error().code == "lineage:fork-into-prefix");
}

TEST_CASE("fork：位点校验 + 深度上限 + 不写未来", "[lineage]") {
    Lineage lin;
    REQUIRE(lin.register_root(sid(A), sid(A)).has_value());
    REQUIRE(lin.advance(sid(A), 100).has_value());

    // offset 越过水位：拒绝（不写未来）
    auto future = lin.fork(sid(A), 101, sid(B));
    REQUIRE_FALSE(future.has_value());
    CHECK(future.error().code == "lineage:future-offset");

    // 正常分叉：B 从 A@20
    auto fb = lin.fork(sid(A), 20, sid(B));
    REQUIRE(fb.has_value());
    CHECK(fb->depth == 1);
    CHECK(fb->canon == sid(A));            // canon 继承
    CHECK(fb->committed_seq == 20);        // 新会话从分叉点起算
    // 同一 (S,E) 再分一条：兄弟互不可见
    REQUIRE(lin.fork(sid(A), 20, sid(C)).has_value());
    // 分叉换世界观：第二用途（B 先推进水位到 30）
    REQUIRE(lin.advance(sid(B), 50).has_value());
    auto fd = lin.fork(sid(B), 30, sid(D), sid(E));
    REQUIRE(fd.has_value());
    CHECK(fd->canon == sid(E));
    // 水位单调：倒退拒绝
    CHECK_FALSE(lin.advance(sid(A), 99).has_value());
}

TEST_CASE("fork 深度上限（独立 id 链）", "[lineage]") {
    Lineage lin;
    REQUIRE(lin.register_root(sid(A), sid(A)).has_value());
    REQUIRE(lin.advance(sid(A), 1000).has_value());
    SessionId cur = sid(A);
    const SessionId chain_ids[9] = {sid(A), sid(B), sid(C), sid(D), sid(E),
                                    sid(F), sid(G), sid(H), sid(I9)};
    for (int i = 1; i <= 8; ++i) {
        // 每级：水位不足以覆盖分叉位点时先推进，再在自有区间内分叉
        const uint64_t off = static_cast<uint64_t>(100 + i);
        if (lin.node(cur)->committed_seq < off) {
            REQUIRE(lin.advance(cur, off).has_value());
        }
        auto r = lin.fork(cur, off, chain_ids[i]);
        REQUIRE(r.has_value());
        cur = chain_ids[i];
    }
    CHECK(lin.node(cur)->depth == 8);
    auto over = lin.fork(cur, 10, sid(J));
    REQUIRE_FALSE(over.has_value());
    CHECK(over.error().code == "lineage:too-deep");
}

TEST_CASE("重放链与 flatten 校验", "[lineage]") {
    Lineage lin;
    REQUIRE(lin.register_root(sid(A), sid(A)).has_value());
    REQUIRE(lin.advance(sid(A), 100).has_value());
    REQUIRE(lin.fork(sid(A), 20, sid(B)).has_value());
    REQUIRE(lin.advance(sid(B), 50).has_value());
    REQUIRE(lin.fork(sid(B), 30, sid(C)).has_value());
    REQUIRE(lin.advance(sid(C), 40).has_value());

    // 重放链：A[1..20] + B[21..30] + C[31..40]
    const auto chain = lin.replay_chain(sid(C));
    REQUIRE(chain.size() == 3);
    CHECK(chain[0].session == sid(A));
    CHECK(chain[0].from_seq == 1);
    CHECK(chain[0].to_seq == 20);
    CHECK(chain[1].session == sid(B));
    CHECK(chain[1].from_seq == 21);
    CHECK(chain[1].to_seq == 30);
    CHECK(chain[2].session == sid(C));
    CHECK(chain[2].from_seq == 31);
    CHECK(chain[2].to_seq == 40);

    // flatten：连续校验通过，物化序 = 链序
    auto flat = lin.flatten(sid(C));
    REQUIRE(flat.has_value());
    CHECK(flat->size() == 3);
    CHECK((*flat)[0].from_seq == 1);
    CHECK((*flat)[2].to_seq == 40);

    // 根会话的重放链 = 自有全集
    const auto root_chain = lin.replay_chain(sid(A));
    REQUIRE(root_chain.size() == 1);
    CHECK(root_chain[0].from_seq == 1);
    CHECK(root_chain[0].to_seq == 100);

    // fork 进父继承前缀：拒绝——那段历史属于祖先 A，应直接 fork A
    Lineage bad;
    REQUIRE(bad.register_root(sid(A), sid(A)).has_value());
    REQUIRE(bad.advance(sid(A), 100).has_value());
    REQUIRE(bad.fork(sid(A), 80, sid(B)).has_value());
    REQUIRE(bad.advance(sid(B), 90).has_value());
    auto into_prefix = bad.fork(sid(B), 60, sid(C));
    REQUIRE_FALSE(into_prefix.has_value());
    CHECK(into_prefix.error().code == "lineage:fork-into-prefix");

    // 未知会话的链与物化：显式失败
    CHECK(lin.replay_chain(sid(Z)).empty());
    auto unknown = lin.flatten(sid(Z));
    REQUIRE_FALSE(unknown.has_value());
    CHECK(unknown.error().code == "lineage:no-session");
}

TEST_CASE("祖先链记忆过滤：分叉前共享、分叉后隔离", "[lineage]") {
    Lineage lin;
    REQUIRE(lin.register_root(sid(A), sid(A)).has_value());
    REQUIRE(lin.advance(sid(A), 100).has_value());
    REQUIRE(lin.fork(sid(A), 50, sid(B)).has_value());
    REQUIRE(lin.fork(sid(A), 50, sid(C)).has_value());   // 兄弟分支

    // A 的记忆：A/B/C 都可见（分叉前共享）
    CHECK(lin.memory_visible(sid(A), sid(A)));
    CHECK(lin.memory_visible(sid(B), sid(A)));
    CHECK(lin.memory_visible(sid(C), sid(A)));
    // B 的记忆：B 自身可见，C/A 不可见（分叉后隔离）
    CHECK(lin.memory_visible(sid(B), sid(B)));
    CHECK_FALSE(lin.memory_visible(sid(C), sid(B)));
    CHECK_FALSE(lin.memory_visible(sid(A), sid(B)));
    // 祖先判定：A 是 B/C 的祖先；B/C 互不是
    CHECK(lin.is_ancestor(sid(A), sid(B)));
    CHECK_FALSE(lin.is_ancestor(sid(B), sid(C)));
    CHECK(lin.is_ancestor(sid(B), sid(B)));   // 含自身
    CHECK_FALSE(lin.is_ancestor(sid(A), sid(Z)));
}

TEST_CASE("沙盒试演：可撤回 + 本体零污染 + 兄弟支不受影响", "[lineage]") {
    Lineage lin;
    REQUIRE(lin.register_root(sid(A), sid(A)).has_value());
    REQUIRE(lin.advance(sid(A), 100).has_value());
    REQUIRE(lin.fork(sid(A), 80, sid(B)).has_value());   // 主支

    // card.proposed → 自动 fork 试演会话（sandbox 标记）
    auto trial = lin.sandbox_trial(sid(A), 80, sid(E));
    REQUIRE(trial.has_value());
    CHECK(trial->sandbox);
    // 试聊 K 轮：水位推进
    REQUIRE(lin.advance(sid(E), 120).has_value());
    // 试演记忆只属于试演支
    CHECK(lin.memory_visible(sid(E), sid(E)));
    CHECK_FALSE(lin.memory_visible(sid(B), sid(E)));

    // 撤回：封存试演支（无子孙 → 1 个）
    auto discarded = lin.discard(sid(E));
    REQUIRE(discarded.has_value());
    CHECK(*discarded == 1);
    CHECK(lin.node(sid(E))->sealed);
    // 封存后不可分叉、不可复活
    CHECK_FALSE(lin.fork(sid(E), 120, sid(F)).has_value());
    // 主支零污染：照常分叉（B 先推进水位）
    REQUIRE(lin.advance(sid(B), 95).has_value());
    REQUIRE(lin.fork(sid(B), 90, sid(F)).has_value());
    // 记忆过滤在撤回后仍按谱系工作（审计保留：条目不删，只是分支死了）
    CHECK(lin.memory_visible(sid(E), sid(A)));   // 祖先记忆仍可考古

    // 撤回传播：带子孙的分支全封存
    auto t2 = lin.sandbox_trial(sid(A), 80, sid(D));
    REQUIRE(t2.has_value());
    REQUIRE(lin.advance(sid(D), 95).has_value());
    REQUIRE(lin.fork(sid(D), 90, sid(G)).has_value());   // 试演支下的分支
    auto discarded2 = lin.discard(sid(D));
    REQUIRE(discarded2.has_value());
    CHECK(*discarded2 == 2);   // D + G
    CHECK(lin.node(sid(G))->sealed);
    CHECK(lin.sealed_count() == 3);   // E, D, G
    // 根不可撤
    CHECK_FALSE(lin.discard(sid(A)).has_value());
}
