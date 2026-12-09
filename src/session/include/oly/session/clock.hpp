// OLY · session —— 虚拟时钟（docs/01-architecture.md）。
//
// 三层结构（关键：只有第 ② 层是本文件，另两层刻意"不存在新机制"）：
//   ① 物理层 = loop 的中央 TickWheel（固定 tick_period，01 §2）。**不存在 per-user
//      时钟 loop**——变速不改拍频、不新增线程、不新增调度器；20 万会话的地基不动。
//   ② 导演层 = 本结构：每物理拍推进 `rate` 个虚拟拍（session / world /
//      principal_attributed 三种作用域，只影响事件归属与审批门禁，不影响调度）。
//   ③ 用户视图层 = virtual_tick / clock.skipped 投影（目前仅内部/测试读面，
//      尚无 /clock HTTP 路由）。
//
// 语义纪律：
//   · 暂停 = 会话从轮式摘槽（11 §2），**不补拍**——所以本结构无需感知"暂停"，
//     它只在物理拍真的到来时推进（物理拍不来 = 虚拟时间停住）。
//   · 快进 = 跳变（clock.skipped{from,to,reason}），**不逐拍补算、不触发模型调用**：
//     两天的虚拟时间不能在两秒内变成两天的决策（既烧钱又改变世界线）。
//   · 变速只改"每拍走多远"，速率用千分比整数表达（1000 = 1×，4000 = 4×），
//     余数进位累积——1.001× 这种速率不会因逐拍截断而永久丢失时间。
#pragma once

#include <cstdint>
#include <string>
#include <utility>

namespace oly::session {

// 变速作用域（P32 ②）：会话自身 / 同一 Canon 会话族 / 归属到某主体。
// 后两者会牵动他人会话 → 准入侧升权到 Admin（permissions::Action::ClockControl）。
enum class ClockScope : std::uint8_t {
    Session = 0,             // 仅本会话（Owner 可发起）
    World = 1,               // 同 Canon 会话族（Admin+）
    PrincipalAttributed = 2, // 归属主体名下（Admin+；审计按 principal 归因）
};

inline constexpr const char* clock_scope_name(const ClockScope s) noexcept {
    switch (s) {
        case ClockScope::Session: return "session";
        case ClockScope::World: return "world";
        case ClockScope::PrincipalAttributed: return "principal_attributed";
    }
    return "session";
}

class VirtualClock {
public:
    static constexpr std::uint32_t kUnit = 1000;              // 1× 的千分比
    static constexpr std::uint32_t kMinRateMilli = 1;          // 0.001×（最慢）
    static constexpr std::uint32_t kMaxRateMilli = 64 * kUnit; // 64×（最快）

    std::uint64_t virtual_tick() const noexcept { return virtual_tick_; }
    std::uint32_t rate_milli() const noexcept { return rate_milli_; }
    std::uint64_t skipped_total() const noexcept { return skipped_total_; }
    ClockScope scope() const noexcept { return scope_; }

    // 物理拍推进：virtual += physical_ticks × rate（整数累加 + 余数进位）。
    // 返回新增的虚拟拍整数部分（调用方一般不用，测试用来核对速率）。
    std::uint64_t on_physical_ticks(const std::uint64_t physical_ticks) noexcept {
        const std::uint64_t total = acc_ + physical_ticks * rate_milli_;
        acc_ = static_cast<std::uint32_t>(total % kUnit);
        const std::uint64_t whole = total / kUnit;
        virtual_tick_ += whole;
        return whole;
    }

    // 快进（跳变而非补算）：返回 (from, to) 供 clock.skipped 事件使用。
    // 语义是"这段时间被跳过"——虚拟时间前进，但没有任何拍被真的执行。
    std::pair<std::uint64_t, std::uint64_t> fast_forward(const std::uint64_t virtual_delta) noexcept {
        const std::uint64_t from = virtual_tick_;
        virtual_tick_ += virtual_delta;
        skipped_total_ += virtual_delta;
        return {from, virtual_tick_};
    }

    // 变速（越界钳制，不报错——0.0001× 与 1000× 都不是合法请求，但拒绝会让
    // 客户端陷入重试；钳制到边界并让 set_rate 事件如实记下生效值）。
    // 返回旧速率（事件 payload："从多少改到多少"两头都要可查）。
    std::uint32_t set_rate(const std::uint32_t rate_milli, const ClockScope scope) noexcept {
        const std::uint32_t old = rate_milli_;
        rate_milli_ = rate_milli < kMinRateMilli ? kMinRateMilli
                                                 : (rate_milli > kMaxRateMilli ? kMaxRateMilli
                                                                               : rate_milli);
        scope_ = scope;
        return old;
    }

    // 重放/恢复：从事件流复原（rate/skipped 由 clock.set_rate / clock.skipped 折叠而来，
    // virtual_tick 由 (拍号差 × 速率) 精确积出——见 replay.cpp 的同一份算术）。
    void restore(const std::uint64_t virtual_tick, const std::uint32_t rate_milli,
                 const std::uint64_t skipped_total, const ClockScope scope) noexcept {
        virtual_tick_ = virtual_tick;
        rate_milli_ = rate_milli < kMinRateMilli ? kMinRateMilli
                                                 : (rate_milli > kMaxRateMilli ? kMaxRateMilli
                                                                               : rate_milli);
        skipped_total_ = skipped_total;
        scope_ = scope;
        acc_ = 0;
    }

private:
    std::uint64_t virtual_tick_ = 0;
    std::uint32_t rate_milli_ = kUnit;
    std::uint64_t skipped_total_ = 0;
    ClockScope scope_ = ClockScope::Session;
    std::uint32_t acc_ = 0;   // 千分比余数（进位用；不进快照，重放重算）
};

}   // namespace oly::session
