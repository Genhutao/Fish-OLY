#include "oly/gateway/credential_pool.hpp"

#include "oly/log/log.hpp"

#include <algorithm>
#include <limits>

namespace oly::gateway {
namespace {

// 大小写不敏感前缀判断（不做 ICU/locale：错误文本来自适配器，ASCII 前缀足够）
bool starts_with_ci(const std::string_view s, const std::string_view p) noexcept {
    if (s.size() < p.size()) return false;
    for (std::size_t i = 0; i < p.size(); ++i) {
        char a = s[i];
        char b = p[i];
        if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
        if (a != b) return false;
    }
    return true;
}

bool contains_ci(const std::string_view hay, const std::string_view needle) noexcept {
    if (needle.empty() || hay.size() < needle.size()) return false;
    for (std::size_t i = 0; i + needle.size() <= hay.size(); ++i) {
        if (starts_with_ci(hay.substr(i), needle)) return true;
    }
    return false;
}

// is_network_text：网络类错误没有统一 err_type（适配器各自措辞），
// 这里用有限关键字表；识别不了就归 Other（宁可不换号也不误判）。
bool is_network_text(const std::string_view s) noexcept {
    return contains_ci(s, "network") || contains_ci(s, "econnreset") ||
           contains_ci(s, "etimedout") || contains_ci(s, "connection reset") ||
           contains_ci(s, "dns") || contains_ci(s, "socket");
}

}   // namespace

std::string_view error_class_name(const ErrorClass c) noexcept {
    switch (c) {
        case ErrorClass::Success: return "success";
        case ErrorClass::Auth: return "auth";
        case ErrorClass::Rate: return "rate";
        case ErrorClass::Quota: return "quota";
        case ErrorClass::Upstream: return "upstream";
        case ErrorClass::Other: return "other";
        case ErrorClass::Count: break;
    }
    return "other";
}

ErrorInfo classify_error(const std::string_view text) {
    ErrorInfo out;
    // 顺序即优先级：鉴权 > 限流 > 配额 > 上游 > 其他。
    // （429 既可能是 rate 也可能是 quota；适配器若明确说 quota 就以 quota 为准——
    //   两者换号的收益相同，但 cooldown 与告警口径不同。）
    if (contains_ci(text, "auth") || contains_ci(text, "401") || contains_ci(text, "403") ||
        contains_ci(text, "invalid api key") || contains_ci(text, "unauthorized")) {
        out.cls = ErrorClass::Auth;
        out.type = "auth_failed";
        return out;
    }
    if (contains_ci(text, "quota") || contains_ci(text, "insufficient")) {
        out.cls = ErrorClass::Quota;
        out.type = "quota_exhausted";
        return out;
    }
    if (contains_ci(text, "rate") || contains_ci(text, "429") ||
        contains_ci(text, "too many requests") || contains_ci(text, "overloaded")) {
        out.cls = ErrorClass::Rate;
        out.type = "rate_limited";
        return out;
    }
    if (starts_with_ci(text, "5") || contains_ci(text, "500") || contains_ci(text, "502") ||
        contains_ci(text, "503") || contains_ci(text, "504") || contains_ci(text, "upstream") ||
        contains_ci(text, "server error")) {
        out.cls = ErrorClass::Upstream;
        out.type = "upstream_5xx";
        return out;
    }
    if (contains_ci(text, "context") && (contains_ci(text, "length") ||
                                         contains_ci(text, "too_long") ||
                                         contains_ci(text, "too long"))) {
        out.cls = ErrorClass::Other;
        out.type = "context_too_long";
        return out;
    }
    if (is_network_text(text)) {
        out.cls = ErrorClass::Other;
        out.type = "network";
        return out;
    }
    out.cls = ErrorClass::Other;
    out.type = "unclassified";
    return out;
}

RetryDecision decide_retry(const ErrorInfo& err, const bool streamed, const bool via_proxy) {
    RetryDecision d;
    if (err.cls == ErrorClass::Success) return d;
    // 已推流：换号 = 换作者（语义断裂）。重试也不行：客户端已见到半截内容。
    if (streamed) return d;

    switch (err.cls) {
        case ErrorClass::Auth:
            // 同号刷新 token 后重试；不换号（换号掩盖凭据过期，运营看不见）
            d.retry = true;
            d.refresh_token = true;
            d.cooldown_ms = 0;
            return d;
        case ErrorClass::Rate:
            d.retry = true;
            d.switch_key = true;
            d.backoff_ms = 0;   // 换号即绕开当前桶，不再等
            d.cooldown_ms = CredentialPool::cooldown_for(ErrorClass::Rate);
            return d;
        case ErrorClass::Quota:
            d.retry = true;
            d.switch_key = true;
            d.cooldown_ms = CredentialPool::cooldown_for(ErrorClass::Quota);
            return d;
        case ErrorClass::Upstream:
            d.retry = true;
            d.switch_key = true;
            d.cooldown_ms = CredentialPool::cooldown_for(ErrorClass::Upstream);
            return d;
        case ErrorClass::Other:
            break;
        case ErrorClass::Success:
        case ErrorClass::Count:
            return d;
    }

    // Other：只有两种有明确处置的类型，其余不重试（未知错误重试 = 放大故障）
    if (err.type == "context_too_long") {
        d.retry = true;
        d.truncate = true;   // 同号截断上下文（换号无济于事：模型窗口是同样的）
        return d;
    }
    if (err.type == "network") {
        if (via_proxy) return d;   // 全局代理：换号无效（同一出口）
        d.retry = true;
        d.switch_key = true;
        d.cooldown_ms = CredentialPool::cooldown_for(ErrorClass::Other);
        return d;
    }
    return d;
}

CredentialPool::CredentialPool(std::vector<Credential> all, const std::size_t shards)
    : shards_(shards == 0 ? kDefaultShards : shards),
      slots_(std::move(all)),
      states_(slots_.size()) {
    auto snapshot = std::make_shared<const std::vector<Credential>>(slots_);
    creds_.store(std::move(snapshot), std::memory_order_release);
}

void CredentialPool::replace(std::vector<Credential> all) {
    // 状态按 credential_id 迁移：换表不该丢冷却（否则管理面一改配置就把熔断重置）
    std::vector<CredentialState> next(all.size());
    for (std::size_t i = 0; i < all.size(); ++i) {
        for (std::size_t j = 0; j < slots_.size(); ++j) {
            if (slots_[j].id == all[i].id) {
                next[i] = states_[j];
                break;
            }
        }
    }
    slots_ = std::move(all);
    states_ = std::move(next);
    auto snapshot = std::make_shared<const std::vector<Credential>>(slots_);
    creds_.store(std::move(snapshot), std::memory_order_release);
    next_shard_ = 0;
    OLY_LOG_DEBUG(gateway, "gw pool replace n={}", slots_.size());
}

std::optional<std::size_t> CredentialPool::acquire(const uint64_t now_ms) {
    if (slots_.empty()) {
        last_touched_ = 0;
        return std::nullopt;
    }
    // 稳态路径：只看一个分片（轮转起点），片内比 in_flight。
    // 这一片的可用号里取 in_flight 最小者；平手取 id 小者（确定性，与插入序无关）。
    const auto try_shard = [&](const std::size_t shard) -> std::optional<std::size_t> {
        std::optional<std::size_t> best;
        for (std::size_t i = shard; i < slots_.size(); i += shards_) {
            const auto& st = states_[i];
            if (st.cooldown_until > now_ms) continue;
            if (!best.has_value()) {
                best = i;
                continue;
            }
            const auto& cur = states_[*best];
            if (st.in_flight < cur.in_flight ||
                (st.in_flight == cur.in_flight && slots_[i].id < slots_[*best].id)) {
                best = i;
            }
        }
        return best;
    };

    std::size_t touched = 1;
    const std::size_t start = next_shard_;
    next_shard_ = (next_shard_ + 1) % shards_;
    if (auto pick = try_shard(start); pick.has_value()) {
        last_touched_ = touched;
        ++states_[*pick].in_flight;
        return pick;
    }
    // 失败路径（当前片全冷却）：顺次试其余分片；全池无可用才返回 nullopt。
    // 这条路径在"整池被限流"时才出现，扫全表是可接受的代价。
    for (std::size_t k = 1; k < shards_; ++k) {
        const std::size_t shard = (start + k) % shards_;
        ++touched;
        if (auto pick = try_shard(shard); pick.has_value()) {
            last_touched_ = touched;
            ++states_[*pick].in_flight;
            return pick;
        }
    }
    last_touched_ = touched;
    return std::nullopt;
}

void CredentialPool::release(const std::size_t idx) noexcept {
    if (idx < states_.size() && states_[idx].in_flight > 0) --states_[idx].in_flight;
}

void CredentialPool::hold(const std::size_t idx) noexcept {
    if (idx < states_.size()) ++states_[idx].in_flight;
}

void CredentialPool::cool_down(const std::size_t idx, const uint64_t now_ms,
                               const ErrorClass cls) {
    if (idx >= states_.size()) return;
    const uint64_t until = now_ms + cooldown_for(cls);
    auto& st = states_[idx];
    // 幂等：多次失败取较晚截止点（不因后到的短冷却提前解冻）
    st.cooldown_until = std::max(st.cooldown_until, until);
    OLY_LOG_DEBUG(gateway, "gw pool cooldown idx={} id={} cls={} until={}", idx, slots_[idx].id,
                  error_class_name(cls), st.cooldown_until);
}

void CredentialPool::note_switch(const std::size_t idx) noexcept {
    if (idx < states_.size()) ++states_[idx].switched;
}

CredentialState CredentialPool::state(const std::size_t idx) const noexcept {
    return idx < states_.size() ? states_[idx] : CredentialState{};
}

uint64_t CredentialPool::cooldown_for(const ErrorClass cls) noexcept {
    // 分半衰期（提案 §7 深化条）：限流/配额冷却长（桶恢复慢），上游 5xx 短（抖动），
    // 鉴权最长（等人工续期，但保留半衰以免永久拉黑）。
    switch (cls) {
        case ErrorClass::Rate: return 60'000;
        case ErrorClass::Quota: return 120'000;
        case ErrorClass::Upstream: return 10'000;
        case ErrorClass::Auth: return 300'000;
        case ErrorClass::Other: return 30'000;
        case ErrorClass::Success:
        case ErrorClass::Count: break;
    }
    return 0;
}

}   // namespace oly::gateway
