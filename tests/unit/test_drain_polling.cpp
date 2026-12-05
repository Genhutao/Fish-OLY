// P8：单槽背压的完成兜底（docs/04-engineering.md）。
//
// 背景：`in_flight_` 是**单槽**——有在途批时不提交新批（协作背压，内存有界）。
// 完成只能由 writer 的 notify 派发（post 回会话 loop）。若这条回投丢失
// （loop 已停 / post 被丢弃 / writer 异常），slot 永不 reset，该会话后续批
// **永久被挡**——不崩溃、不报错，只是从此静默不再落盘。
//
// 救命机制是 `drain_impl` 开头的 `run_ready_completions()`：它轮询 slot 的 done
// 标志。本用例钉住这个机制——任何重构把它删掉，下面的断言必须红。
//
// 判据（可证伪）：
//   ① 通知被丢弃时，首拍 drain 后 committed 镜像**不推进**（证明"丢失"被真实模拟）；
//   ② 但 writer 已把数据落盘（store 前沿推进）；
//   ③ 第二拍 drain 必须收束到 store 前沿（轮询兜底生效）；
//   ④ 单槽已释放：再投一批仍能受理并落盘（"永久被挡"的直接反证）。
#include <oly/core/ulid.hpp>
#include <oly/domain/domain.hpp>
#include <oly/exec/tick_wheel.hpp>
#include <oly/logdb/store.hpp>
#include <oly/session/session_runtime.hpp>

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <functional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace oly;

namespace {

domain::PrincipalId pid_of(std::string_view s) {
    return domain::PrincipalId::from_string(s).value();
}

struct TempDir {
    std::filesystem::path path;
    explicit TempDir(const std::string& tag)
        : path(std::filesystem::temp_directory_path() /
               ("oly-drain-" + tag + "-" + UlidFactory{}.next().str())) {}
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

session::Command make_msg(const domain::PrincipalId actor, std::string text) {
    session::Command c;
    c.id = CommandId::from_bytes(UlidFactory{}.next().bytes());
    c.actor = actor;
    c.action = session::CmdAction::SendMessage;
    c.text = std::move(text);
    return c;
}

}   // namespace

TEST_CASE("P8 完成兜底：通知丢失时下一拍 drain 仍收束在途批", "[unit][session][drain]") {
    const TempDir dir("poll");
    const auto root = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    const auto alice = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FBW");
    const auto sid = SessionId::from_bytes(UlidFactory{}.next().bytes());

    domain::DomainRegistry reg;
    {
        domain::Principal r;
        r.id = r.owner = root;
        REQUIRE(reg.add_principal(r).has_value());
        domain::Principal p;
        p.id = alice;
        p.kind = domain::PrincipalKind::Persona;
        p.owner = root;
        REQUIRE(reg.add_principal(p).has_value());
        domain::Session s;
        s.id = sid;
        s.owner = root;
        s.canon = "月下庭院。";
        s.members.push_back(domain::Member{root, domain::SessionRole::Owner, 0});
        s.members.push_back(domain::Member{alice, domain::SessionRole::Member, 0});
        REQUIRE(reg.create_session(s).has_value());
    }

    auto opened = logdb::SegmentStore::open(
        dir.path / "seg", events::StreamRef{events::StreamKind::Session, sid.bytes()}, 0);
    REQUIRE(opened.has_value());
    logdb::SegmentStore store(std::move(opened.value()));

    exec::TickWheel wheel;
    session::SessionRuntime::Deps deps{reg, store, wheel};
    deps.tick_period_ms = 1000;
    // 关键：完成回投**故意丢弃**——等价于"post 到已停的 loop"。
    // 异步形态下 drain 不等结果，所以完成只能靠下一拍轮询发现。
    int dropped = 0;
    deps.post_to_loop = [&dropped](std::function<void()> fn) {
        (void)fn;   // 不执行 → notify 丢失
        ++dropped;
    };

    auto created = session::SessionRuntime::create(sid, std::move(deps), 0);
    REQUIRE(created.has_value());
    auto& rt = created.value();

    REQUIRE(rt.enqueue(make_msg(root, "青石上落了一片桂叶。")) ==
            session::SessionRuntime::Enqueue::Ok);

    const auto before = rt.committed_seq();
    const auto f1 = rt.drain_async(8);
    REQUIRE(f1.has_value());
    REQUIRE(*f1 > 0);   // 确实产生了事实

    // ① 通知被丢弃 → 镜像游标不推进（提交是异步的，drain 不等）
    REQUIRE(rt.committed_seq() == before);

    // ② 数据已由 writer 落盘（store 前沿推进）——"丢失的是通知，不是数据"。
    // 注意时序：store 游标在 write_batch 时推进，而 slot->done 在 fsync 收口之后
    // 才置位（"先持久后可见"）。所以要等 notify 被派发（done 必已在其之前置位），
    // 而不是等 store 游标。dropped 是本用例的探针：notify 被调用一次即 +1。
    for (int i = 0; i < 500000 && dropped == 0; ++i) {
        std::this_thread::yield();
    }
    REQUIRE(dropped > 0);   // notify 已派发 → done 必已置位
    const uint64_t store_head = store.committed_seq().value_or(0);
    REQUIRE(store_head > before);

    // ③ 第二拍：drain_impl 开头的 run_ready_completions 必须发现 done 并收束
    const auto f2 = rt.drain_async(8);
    REQUIRE(f2.has_value());
    REQUIRE(rt.committed_seq() == store_head);

    // ④ 单槽已释放：再来一批仍能受理并落盘（"永久被挡"的反证）
    const int dropped_before = dropped;
    REQUIRE(rt.enqueue(make_msg(root, "井水很甜。")) ==
            session::SessionRuntime::Enqueue::Ok);
    const auto f3 = rt.drain_async(8);
    REQUIRE(f3.has_value());
    REQUIRE(*f3 > 0);
    for (int i = 0; i < 500000 && dropped == dropped_before; ++i) {
        std::this_thread::yield();
    }
    REQUIRE(dropped > dropped_before);   // 第二批同样走到了 writer 完成
    REQUIRE(store.committed_seq().value_or(0) > store_head);

    // 再走一拍收束，确认没有残留卡住
    (void)rt.drain_async(8);
    REQUIRE(rt.committed_seq() == store.committed_seq().value_or(0));
}
