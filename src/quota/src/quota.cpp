#include "oly/quota/quota.hpp"

#include "oly/log/log.hpp"

#include <algorithm>

namespace oly::quota {
namespace {

constexpr double kEps = 1e-9;

}   // namespace

Ledger::Ledger(const Limits limits) : limits_(limits) { publish(); }

void Ledger::publish() {
    auto v = std::make_shared<PressureView>();
    v->buckets = buckets_;   // 不可变副本；写侧单线程、读侧原子加载
    view_.store(std::move(v), std::memory_order_release);
}

std::shared_ptr<const Ledger::PressureView> Ledger::view() const noexcept {
    return view_.load(std::memory_order_acquire);
}

Ledger::Bucket& Ledger::bucket(const uint64_t key) { return buckets_[key]; }

Ledger::Bucket* Ledger::find(const uint64_t key) {
    const auto it = buckets_.find(key);
    return it == buckets_.end() ? nullptr : &it->second;
}

const Ledger::Bucket* Ledger::find(const uint64_t key) const {
    const auto it = buckets_.find(key);
    return it == buckets_.end() ? nullptr : &it->second;
}

double Ledger::burst_available(const Bucket& b, const uint64_t now_ms) const {
    if (limits_.burst.rate_per_s <= 0.0 || limits_.burst.burst <= 0.0) return limits_.burst.burst;
    const double elapsed_s = static_cast<double>(now_ms - b.last_ms) / 1000.0;
    return std::min(limits_.burst.burst, b.tokens + elapsed_s * limits_.burst.rate_per_s);
}

double Ledger::volume_available(const Bucket& b, const uint64_t now_ms, const VolumeConfig& vc) const {
    if (vc.cap <= 0.0 || vc.window_ms == 0) return vc.cap;
    const bool rolled = now_ms - b.window_start >= vc.window_ms;
    return rolled ? vc.cap : vc.cap - b.volume_used;
}

Verdict Ledger::try_take(Bucket& b, const VolumeConfig& vc, const uint64_t now_ms,
                         const double want, const Verdict::Code on_empty) {
    Verdict v;
    const double vol = volume_available(b, now_ms, vc);
    if (vol + kEps < want) {
        v.code = on_empty;
        v.reset_ms = (vc.window_ms == 0)
                         ? now_ms
                         : b.window_start + ((now_ms - b.window_start) / vc.window_ms + 1) *
                                               vc.window_ms;   // 下一窗口起点（retry-after 原料）
        return v;
    }
    // 新桶满桶起步（首用即有突发额度；last_ms 未播种时不应按 0 存量计）
    if (!b.seeded) {
        b.tokens = limits_.burst.burst;
        b.seeded = true;
        b.last_ms = now_ms;
    }
    const double br = burst_available(b, now_ms);
    if (br + kEps < want) {
        v.code = Verdict::Code::BurstLimited;
        v.reset_ms = now_ms + static_cast<uint64_t>(
                                (want - br) / std::max(limits_.burst.rate_per_s, kEps) * 1000.0);
        OLY_LOG_WARN_RATE(23, 1, quota, "quota deny kind=burst want={:.0f} avail={:.0f} "
                                        "reset_ms={}",
                          want, br, v.reset_ms);
        return v;
    }
    // 窗口滚动（只在成功消费时推进——失败裁决不得挪动窗口，保证重置时间稳定）
    if (vc.window_ms != 0 && now_ms - b.window_start >= vc.window_ms) {
        b.window_start += (now_ms - b.window_start) / vc.window_ms * vc.window_ms;
        b.volume_used = 0.0;
    }
    b.tokens = br - want;
    b.last_ms = now_ms;
    b.volume_used += want;
    v.granted = want;
    return v;
}

Verdict Ledger::reserve(const uint64_t now_ms, const uint64_t principal_key,
                        const uint64_t world_key, const double want) {
    Verdict out;
    if (want <= 0.0) return out;
    // 世界维先行（09 §2 第二维度）：min(主体余, 世界余)——任一处触顶即受限
    if (world_key != 0) {
        auto& wb = bucket(world_key);
        const auto wv = try_take(wb, limits_.world, now_ms, want, Verdict::Code::WorldExhausted);
        if (wv.code != Verdict::Code::Ok) {
            OLY_LOG_WARN_RATE(21, 1, quota, "quota deny kind=world want={:.0f} reset_ms={}",
                              want, wv.reset_ms);
            return wv;
        }
        out = wv;
    }
    if (principal_key != 0) {
        auto& pb = bucket(principal_key);
        const auto pv =
            try_take(pb, limits_.volume, now_ms, want, Verdict::Code::VolumeExhausted);
        if (pv.code != Verdict::Code::Ok) {
            if (world_key != 0) {
                release(0, world_key, want);   // 回滚世界预留（原子性）
                publish();                      // 回滚也是写：同步快照
                OLY_LOG_DEBUG(quota, "quota rollback world_key={} want={:.0f}", world_key, want);
            }
            OLY_LOG_WARN_RATE(22, 1, quota,
                              "quota deny kind=volume principal_key={} want={:.0f} reset_ms={}",
                              principal_key, want, pv.reset_ms);
            return pv;
        }
        out = pv;
    }
    publish();   // D8：写侧变更后发布新快照（单写者，读侧无锁）
    return out;
}

void Ledger::settle(const uint64_t now_ms, const uint64_t principal_key,
                    const uint64_t world_key, const double reserved, const double actual) {
    const auto adjust = [](Bucket& b, const double delta) {
        if (delta > 0.0) {
            b.volume_used = std::max(0.0, b.volume_used - delta);   // 多退
        } else if (delta < 0.0) {
            b.volume_used += -delta;   // 少补（实耗超预留，容忍小幅透支）
        }
    };
    const double delta = reserved - actual;
    if (world_key != 0) {
        if (auto* wb = find(world_key); wb != nullptr) adjust(*wb, delta);
    }
    if (principal_key != 0) {
        if (auto* pb = find(principal_key); pb != nullptr) adjust(*pb, delta);
    }
    OLY_LOG_DEBUG(quota, "quota settle principal_key={} reserved={:.0f} actual={:.0f} "
                         "adjust={:.0f}",
                  principal_key, reserved, actual, delta);
    publish();
    (void)now_ms;
}

void Ledger::release(const uint64_t principal_key, const uint64_t world_key, const double want) {
    if (want <= 0.0) return;
    if (world_key != 0) {
        if (auto* wb = find(world_key); wb != nullptr)
            wb->volume_used = std::max(0.0, wb->volume_used - want);
    }
    if (principal_key != 0) {
        if (auto* pb = find(principal_key); pb != nullptr)
            pb->volume_used = std::max(0.0, pb->volume_used - want);
    }
    publish();
}

float Ledger::world_pressure(const uint64_t now_ms, const uint64_t principal_key,
                             const uint64_t world_key) const {
    // D8：读侧只读原子快照，不触碰写侧 buckets_（跨 loop 无数据竞争）。
    const auto snap = view();
    auto pressure_of = [&](const uint64_t key, const VolumeConfig& vc) {
        if (key == 0 || vc.cap <= 0.0 || vc.window_ms == 0) return 0.0f;
        const auto it = snap->buckets.find(key);
        const double avail =
            it != snap->buckets.end() ? volume_available(it->second, now_ms, vc) : vc.cap;
        return static_cast<float>(std::clamp(1.0 - avail / vc.cap, 0.0, 1.0));
    };
    const double pw = pressure_of(principal_key, limits_.volume);
    const double ww = pressure_of(world_key, limits_.world);
    return static_cast<float>(std::max(pw, ww));
}

Levels Ledger::levels(const uint64_t now_ms, const uint64_t principal_key,
                      const uint64_t world_key) const {
    // D8：只读原子快照。**不消费、不 publish**——读面不得改变配额状态。
    const auto snap = view();
    Levels out;
    out.burst_capacity = limits_.burst.burst;
    out.volume_capacity = limits_.volume.cap;
    out.world_capacity = limits_.world.cap;

    const auto bucket_of = [&](const uint64_t key) -> const Bucket* {
        if (key == 0) return nullptr;
        const auto it = snap->buckets.find(key);
        return it == snap->buckets.end() ? nullptr : &it->second;
    };
    const auto* pb = bucket_of(principal_key);
    const auto* wb = bucket_of(world_key);

    // 突发：未播种 = 满桶。把"还没用过"读成"已耗尽"会让运营误判限流。
    out.burst_available = (pb == nullptr || !pb->seeded) ? limits_.burst.burst
                                                         : burst_available(*pb, now_ms);

    const auto window_avail = [&](const Bucket* b, const VolumeConfig& vc) {
        if (vc.cap <= 0.0 || vc.window_ms == 0) return vc.cap;   // 未启用
        if (b == nullptr) return vc.cap;                          // 首用 = 满额
        return volume_available(*b, now_ms, vc);
    };
    const auto enabled = [](const VolumeConfig& vc) {
        return vc.cap > 0.0 && vc.window_ms > 0;
    };
    out.volume_available = window_avail(pb, limits_.volume);
    out.world_available = window_avail(wb, limits_.world);

    out.volume_limited = enabled(limits_.volume) && pb != nullptr && out.volume_available <= kEps;
    out.world_limited = enabled(limits_.world) && wb != nullptr && out.world_available <= kEps;
    const bool burst_on = limits_.burst.rate_per_s > 0.0 && limits_.burst.burst > 0.0;
    out.burst_limited = burst_on && out.burst_available <= kEps;

    // 恢复时刻：受限维度里最早的那个（运营真正要的是"什么时候能再发"）。
    // 突发维按"回满一桶"计（读面没有 want，不能沿用 try_take 的按需公式）。
    uint64_t reset = 0;
    const auto push = [&reset](const uint64_t at) {
        if (at == 0) return;
        reset = (reset == 0 || at < reset) ? at : reset;
    };
    if (out.burst_limited) {
        push(now_ms + static_cast<uint64_t>((limits_.burst.burst - out.burst_available) /
                                            std::max(limits_.burst.rate_per_s, kEps) * 1000.0));
    }
    if (out.volume_limited && pb != nullptr) {
        push(pb->window_start + ((now_ms - pb->window_start) / limits_.volume.window_ms + 1) *
                                    limits_.volume.window_ms);
    }
    if (out.world_limited && wb != nullptr) {
        push(wb->window_start + ((now_ms - wb->window_start) / limits_.world.window_ms + 1) *
                                    limits_.world.window_ms);
    }
    out.reset_ms = reset;
    out.pressure = world_pressure(now_ms, principal_key, world_key);
    return out;
}

}   // namespace oly::quota
