#include "oly/api/api_guard.hpp"

#include <algorithm>
#include <utility>

namespace oly::api {

RateLimiter::RateLimiter(RateConfig cfg) : cfg_(std::move(cfg)) {
    if (cfg_.slots == 0) cfg_.slots = 1;
    slots_.reserve(cfg_.slots);
    for (std::size_t i = 0; i < cfg_.slots; ++i) slots_.push_back(std::make_unique<Slot>());
    if (cfg_.rate_per_s > 0.0 && cfg_.burst > 0.0) {
        emission_us_ = 1000000.0 / cfg_.rate_per_s;
        // GCRA 容忍 = (burst-1) * emission：tat 初值即 now，首请求不提前，
        // 故 burst=1 → 容忍 0（严格间隔）；burst=N → 允许 N 次背靠背。
        // 写成 burst*emission 会多放一次（实测 3 次而非 2 次）。
        burst_us_ = (cfg_.burst - 1.0) * emission_us_;
    }
}

RateVerdict RateLimiter::admit(const uint64_t fingerprint, const uint64_t now_us) {
    if (emission_us_ <= 0.0) {
        return {RateVerdict::Code::Disabled, 0};   // 不限流：显式码，不能默认 Ok
    }
    // 定容表：线性探测有界（最多 4 槽）；槽满即拒，绝不扩容（DoS 面）。
    constexpr std::size_t kProbe = 4;
    const auto base = static_cast<std::size_t>(fingerprint % slots_.size());
    Slot* chosen = nullptr;
    for (std::size_t i = 0; i < kProbe; ++i) {
        Slot& s = *slots_[(base + i) % slots_.size()];
        const auto cur = s.fp.load(std::memory_order_acquire);
        if (cur == fingerprint) {
            chosen = &s;
            break;
        }
        if (cur == 0) {
            uint64_t expected = 0;
            if (s.fp.compare_exchange_strong(expected, fingerprint, std::memory_order_acq_rel,
                                             std::memory_order_acquire)) {
                s.tat_us.store(now_us, std::memory_order_relaxed);
                chosen = &s;
                break;
            }
            if (expected == fingerprint) {
                chosen = &s;
                break;
            }
        }
    }
    if (chosen == nullptr) {
        table_full_.fetch_add(1, std::memory_order_relaxed);
        return {RateVerdict::Code::TableFull, 1000};
    }

    // GCRA：tat = max(tat, now)；超出 burst 容忍 = 拒绝；否则 tat += emission。
    // 单原子 CAS（无锁）——多 io 线程并发落在同一令牌也只会有一次成功。
    for (;;) {
        auto tat = chosen->tat_us.load(std::memory_order_acquire);   // CAS 的 expected 必须可写
        const auto eff = std::max(tat, now_us);
        if (eff > now_us && static_cast<double>(eff - now_us) > burst_us_) {
            limited_.fetch_add(1, std::memory_order_relaxed);
            const double over = static_cast<double>(eff - now_us) - burst_us_;
            const auto retry = static_cast<uint64_t>(over / 1000.0) + 1;
            return {RateVerdict::Code::Limited,
                    static_cast<uint32_t>(std::min<uint64_t>(retry, 60000))};
        }
        const auto next = eff + static_cast<uint64_t>(emission_us_);
        if (chosen->tat_us.compare_exchange_weak(tat, next, std::memory_order_acq_rel,
                                                 std::memory_order_acquire)) {
            admitted_.fetch_add(1, std::memory_order_relaxed);
            return {};
        }
    }
}

ApiAudit::ApiAudit(const std::size_t capacity) {
    const auto n = std::max<std::size_t>(1, capacity);
    slots_.reserve(n);
    for (std::size_t i = 0; i < n; ++i) slots_.push_back(std::make_unique<EntrySlot>());
}

void ApiAudit::record(AuditEntry e) {
    e.seq = seq_.fetch_add(1, std::memory_order_relaxed) + 1;
    auto entry = std::make_shared<const AuditEntry>(std::move(e));
    (*slots_[static_cast<std::size_t>(e.seq - 1) % slots_.size()]).store(
        std::move(entry), std::memory_order_release);
}

bool valid_audit_decision_name(const std::string_view name) noexcept {
    return name == "admit" || name == "rate_limited" || name == "table_full" ||
           name == "anonymous" || name == "unknown_token";
}

std::vector<std::shared_ptr<const AuditEntry>> ApiAudit::snapshot(const std::size_t limit) const {
    ApiAuditQuery request;
    request.limit = limit;
    return query(request).entries;
}

ApiAuditPage ApiAudit::query(const ApiAuditQuery& request) const {
    ApiAuditPage page;
    const auto cap = static_cast<std::uint64_t>(slots_.size());
    if (cap == 0) return page;
    const auto limit = std::clamp<std::size_t>(request.limit, 1, max_api_audit_page_limit);
    const auto total = seq_.load(std::memory_order_acquire);
    if (total == 0) return page;
    const auto oldest = total > cap ? total - cap + 1 : 1;
    std::uint64_t upper = total;
    if (request.before_seq.has_value()) {
        if (*request.before_seq == 0) return page;
        upper = std::min(*request.before_seq - 1, total);
    }
    if (upper < oldest) return page;
    page.entries.reserve(limit + 1);
    for (std::uint64_t s = upper; s >= oldest; --s) {
        auto e = (*slots_[static_cast<std::size_t>((s - 1) % cap)]).load(std::memory_order_acquire);
        if (e == nullptr) continue;   // seq reserved by an in-flight writer not yet stored
        if (e->seq != s) break;       // slot already overwritten by a newer wrap-around epoch
        if (request.decision.has_value() && e->decision != *request.decision) continue;
        if (request.status.has_value() && e->status != *request.status) continue;
        page.entries.push_back(std::move(e));
        if (page.entries.size() > limit) {
            page.entries.resize(limit);
            page.truncated = true;
            break;
        }
    }
    return page;
}

}   // namespace oly::api
