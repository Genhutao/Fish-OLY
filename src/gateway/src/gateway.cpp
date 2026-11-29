#include "oly/gateway/gateway.hpp"

#include "oly/log/log.hpp"

#include <algorithm>
#include <chrono>
#include <limits>

namespace oly::gateway {
namespace {

// 与 session/prompt_board 的启发式同思路；网关侧独立一份避免反向依赖
uint32_t rough_tokens(const std::string_view s) noexcept {
    std::size_t ascii = 0, wide = 0, other = 0;
    std::size_t i = 0;
    while (i < s.size()) {
        const auto b = static_cast<unsigned char>(s[i]);
        if (b < 0x80) {
            ++ascii;
            i += 1;
        } else if ((b & 0xF0) == 0xE0) {
            ++wide;
            i += 3;
        } else {
            ++other;
            i += (b >= 0xF0) ? 4 : 2;
        }
    }
    return static_cast<uint32_t>((ascii + 3) / 4 + (wide * 3 + 1) / 2 + other);
}

constexpr std::string_view kAmbient[] = {
    "夜色把石阶浸得更深了。",
    "风从檐角掠过，带走半句未说完的话。",
    "灯芯轻轻爆了个花。",
    "远处传来更漏的声响。",
    "她把目光放回原处，像什么都没发生。",
    "庭院里只剩一片月光。",
    "呼吸放得很轻，怕惊动了什么。",
    "这一刻安静得可以听见尘埃。",
};

}   // namespace

FakeProvider::FakeProvider(std::vector<std::string> scripted, const uint64_t fail_from)
    : scripted_(std::move(scripted)), fail_from_(fail_from) {}

Completion FakeProvider::complete(const CompletionRequest& req) {
    Completion c;
    c.provider = name();
    c.request_ref = req.trace;   // M0：以 trace 回带，网关 pump 会覆写为真 ref
    c.tokens_in = rough_tokens(req.prompt);
    const auto n = calls_++;
    if (n < fail_first_n_ || n >= fail_from_) {
        c.ok = false;
        c.error = error_text_.empty() ? "fake:failed#" + std::to_string(n) : error_text_;
        return c;
    }
    if (next_ < scripted_.size()) {
        c.text = scripted_[next_++];
    } else {
        // 表耗尽 → prompt 内容哈希选句（确定性；13 §2）
        auto bytes = req.prompt;
        const auto seed = sha256(std::span<const std::byte>(
            reinterpret_cast<const std::byte*>(bytes.data()), bytes.size()));
        const auto v = std::to_integer<uint64_t>(seed.bytes[0]) |
                       (std::to_integer<uint64_t>(seed.bytes[1]) << 8);
        c.text = std::string{kAmbient[v % std::size(kAmbient)]};
    }
    c.ok = true;
    c.tokens_out = rough_tokens(c.text);
    return c;
}

Gateway::Gateway(LLMProvider& provider, const Caps caps, quota::Ledger* ledger,
                 CredentialPool* pool)
    : provider_(provider), ledger_(ledger), pool_(pool), provider_caps_(provider.caps()) {
    // P11：构造期把 Caps 编译成不可变快照（后续 apply_compiled 可换手）
    auto compiled = std::make_shared<CompiledConfig>();
    compiled->lane_depth = caps.lane_depth;
    compiled->breaker = caps.breaker;
    config_.store(std::move(compiled), std::memory_order_release);
    // 初值快照（未受理任何请求）：不调用读侧 saturation()，避免读到未发布 view_
    auto v = std::make_shared<ObservabilityView>();
    v->saturation = 0.0f;
    v->breaker_open = false;
    v->counters = c_;
    view_.store(std::move(v), std::memory_order_release);
}

void Gateway::apply_compiled(std::shared_ptr<const CompiledConfig> cfg) noexcept {
    if (cfg == nullptr) return;
    config_.store(std::move(cfg), std::memory_order_release);
    publish();   // 饱和度的分母（车道总深）随快照变化 → 观测面同步刷新
}

void Gateway::publish() {
    auto v = std::make_shared<ObservabilityView>();
    // 饱和度/熔断读内部状态（写侧单写者可见），发布后读侧经快照获取
    const auto cfg = compiled();
    std::size_t cap = 0;
    for (std::size_t i = 0; i < 4; ++i) {
        if (cfg != nullptr) cap += cfg->lane_depth[i];
    }
    const float sat = (breaker_ != State::Closed || cap == 0)
                          ? 1.0f
                          : std::min(1.0f, static_cast<float>(queued()) / static_cast<float>(cap));
    v->saturation = sat;
    v->breaker_open = breaker_ != State::Closed;
    v->counters = c_;
    view_.store(std::move(v), std::memory_order_release);
}

std::shared_ptr<const Gateway::ObservabilityView> Gateway::view() const noexcept {
    return view_.load(std::memory_order_acquire);
}

bool Gateway::breaker_open() const noexcept { return view()->breaker_open; }

Gateway::Counters Gateway::counters() const noexcept { return view()->counters; }

bool Gateway::admit_by_breaker(const uint64_t now_ms, bool& probe) {
    probe = false;
    if (breaker_ == State::Closed) return true;
    const auto cfg = compiled();
    const uint64_t cooldown = cfg != nullptr ? cfg->breaker.cooldown_ms : 0;
    // 冷却期满 → 半开：放行单件探测（07 §5 半开探测恢复）
    if (breaker_ == State::Open && now_ms - opened_at_ms_ >= cooldown) {
        breaker_ = State::HalfOpen;
    }
    if (breaker_ == State::HalfOpen) {
        if (probe_in_flight_) return false;   // 探测件在途：其余请求仍拒
        probe = true;
        probe_in_flight_ = true;
        return true;
    }
    return false;
}

void Gateway::record_outcome(const bool ok, const uint64_t now_ms) {
    const auto cfg = compiled();
    const BreakerConfig bc = cfg != nullptr ? cfg->breaker : BreakerConfig{};
    if (breaker_ == State::HalfOpen) {
        probe_in_flight_ = false;
        if (ok) {
            breaker_ = State::Closed;   // 探测成功 → 闭合，滑窗重置
            outcomes_.clear();
            OLY_LOG_WARN(gateway, "gw breaker state=closed reason=probe_ok");
        } else {
            breaker_ = State::Open;   // 探测失败 → 重新熔断，新冷却
            opened_at_ms_ = now_ms;
            OLY_LOG_WARN(gateway, "gw breaker state=open reason=probe_fail cooldown_ms={}",
                         bc.cooldown_ms);
        }
        return;
    }
    outcomes_.push_back(ok);
    while (outcomes_.size() > bc.window) outcomes_.pop_front();
    if (breaker_ != State::Open && outcomes_.size() == bc.window) {
        std::size_t fails = 0;
        for (const auto o : outcomes_) {
            if (!o) ++fails;
        }
        if (static_cast<double>(fails) / static_cast<double>(outcomes_.size()) >= bc.fail_ratio) {
            breaker_ = State::Open;
            opened_at_ms_ = now_ms;
            ++c_.breaker_openings;
            outcomes_.clear();
            OLY_LOG_WARN(gateway, "gw breaker state=open reason=ratio fails={} window={}", fails,
                         bc.window);
        }
    }
}

std::optional<std::size_t> Gateway::acquire_credential(const uint64_t now_ms) {
    if (pool_ == nullptr) return std::nullopt;
    return pool_->acquire(now_ms);
}

LLMProvider& Gateway::provider_of(const std::optional<std::size_t>& cred) noexcept {
    if (pool_ == nullptr || !cred.has_value()) return provider_;
    const auto creds = pool_->credentials();
    if (creds == nullptr || *cred >= creds->size()) return provider_;
    auto* p = (*creds)[*cred].provider;
    return p != nullptr ? *p : provider_;
}

uint64_t Gateway::submit(CompletionRequest req, const uint64_t now_ms) {
    PublishOnExit guard{*this};   // 含拒绝/丢弃：计数变化也须可见

    // ── P07 能力闸（净化，fail-closed）─────────────────────────────
    // 先于熔断/车道/配额：不该送的调用不占任何资源，也不靠提示词兜底。
    // 任一所需能力 Unavailable → 拒；至少一项 Partial → 受理但记降级档
    // （工具/JSON 输出需调用方自行校验；Unavailable 绝不"试试看"）。
    if (req.need.any()) {
        bool denied = false, partial = false;
        for (std::size_t k = 0; k < kCapCount; ++k) {
            if (!req.need.want[k]) continue;
            const auto lv = provider_caps_.level[k];
            if (lv == CapLevel::Unavailable) {
                denied = true;
            } else if (lv == CapLevel::Partial) {
                partial = true;
            }
        }
        if (denied) {
            ++c_.capability_denied;
            OLY_LOG_WARN_RATE(14, 4, gateway, "gw deny kind=capability prio={} denied_total={}",
                              static_cast<int>(req.priority), c_.capability_denied);
            return 0;
        }
        (partial ? c_.capability_partial : c_.capability_full) += 1;
    }

    const auto lane = static_cast<std::size_t>(req.priority);
    // P11：本次调用取一份一致快照（车道深度与熔断参数同版本）
    const auto cfg = compiled();
    const std::size_t lane_cap =
        cfg != nullptr ? cfg->lane_depth[lane] : std::size_t{0};

    // ── 熔断闸（07 §5）：开期内 P2/P3 直接拒；P0/P1 仍过（会话侧降级兜底，
    //    P0 永不丢）；半开探测件单件放行 ─────────────────────────────
    bool probe = false;
    if (!admit_by_breaker(now_ms, probe)) {
        if (lane <= 1) return 0;   // P0/P1 过闸进供应商（失败走降级阶梯）
        (lane == 2 ? c_.dropped_p2 : c_.dropped_p3) += 1;
        ++c_.breaker_dropped;
        OLY_LOG_WARN_RATE(11, 4, gateway, "gw deny kind=breaker lane={} dropped_total={}",
                          lane, c_.breaker_dropped);
        return 0;
    }

    // ── 车道容量（07 §2）─────────────────────────────────────────
    if (lane <= 1) {
        if (lanes_[lane].size() >= lane_cap) {
            ++c_.rejected_hi;   // P0 永不丢：满即拒绝（调用方限流/退避）
            OLY_LOG_WARN_RATE(12, 4, gateway, "gw deny kind=lane_full lane={} rejected_hi={}",
                              lane, c_.rejected_hi);
            return 0;
        }
    } else {
        if (lanes_[lane].size() >= lane_cap) {
            (lane == 2 ? c_.dropped_p2 : c_.dropped_p3) += 1;
            OLY_LOG_WARN_RATE(13, 4, gateway, "gw drop kind=lane_full lane={} p2={} p3={}",
                              lane, c_.dropped_p2, c_.dropped_p3);
            return 0;
        }
    }

    // ── P09 选号（凭据池）───────────────────────────────────────────
    // 先于配额：拿不到号就不该占配额（否则配额被"发不出去的请求"扣住）。
    // 池内全冷却 = 暂时无可用上游：按车道语义拒绝/丢弃，并计数（不静默）。
    std::optional<std::size_t> cred;
    if (pool_ != nullptr) {
        cred = acquire_credential(now_ms);
        if (!cred.has_value()) {
            ++c_.credential_exhausted;
            if (lane <= 1) {
                ++c_.rejected_hi;
            } else {
                (lane == 2 ? c_.dropped_p2 : c_.dropped_p3) += 1;
            }
            OLY_LOG_WARN_RATE(15, 4, gateway, "gw deny kind=pool_exhausted lane={} total={}", lane,
                              c_.credential_exhausted);
            return 0;
        }
        ++c_.credential_acquired;
    }

    // ── 配额硬墙（09 §3.2 预留-结算；09 §5 差异化耗尽语义）─────────
    double estimate = 0.0;
    if (ledger_ != nullptr &&
        (req.on_behalf_of.key() != 0 || req.world_ref.key() != 0)) {
        estimate = static_cast<double>(rough_tokens(req.prompt)) + req.max_tokens;
        const auto v = ledger_->reserve(now_ms, req.on_behalf_of.key(), req.world_ref.key(),
                                        estimate);
        if (v.code != quota::Verdict::Code::Ok) {
            if (pool_ != nullptr && cred.has_value()) pool_->release(*cred);   // 不占号
            if (lane <= 1) {
                ++c_.quota_rejected;   // P0 硬失败（quota_exhausted 结构化错误原料）
            } else {
                ++c_.quota_dropped;   // P2/P3：不硬停，会话侧降级阶梯接管
            }
            OLY_LOG_WARN_RATE(14, 4, gateway, "gw deny kind=quota lane={} estimate={:.0f} "
                                             "rejected_hi={} dropped_lo={}",
                              lane, estimate, c_.quota_rejected, c_.quota_dropped);
            return 0;
        }
    }

    const auto ref = next_ref_++;
    lanes_[lane].push_back(Entry{ref, std::move(req), estimate, probe, cred});
    ++c_.submitted;
    OLY_LOG_DEBUG(gateway, "gw admit lane={} probe={} ref={} queued={}", lane, probe, ref,
                  queued());
    return ref;
}

std::optional<Completion> Gateway::pump(const uint64_t now_ms) {
    PublishOnExit guard{*this};
    for (auto& lane : lanes_) {
        if (lane.empty()) continue;
        auto entry = std::move(lane.front());
        lane.pop_front();

        Completion c;
        c.request_ref = entry.ref;
        c.provider = provider_.name();
        if (entry.req.deadline_ms != 0 && now_ms >= entry.req.deadline_ms) {
            // 到期回收：失败应答，预留随 deadline 释放（无悬挂占用，07 §3）
            ++c_.expired;
            if (pool_ != nullptr && entry.cred.has_value()) pool_->release(*entry.cred);
            if (ledger_ != nullptr && entry.estimate > 0.0) {
                ledger_->release(entry.req.on_behalf_of.key(), entry.req.world_ref.key(),
                                 entry.estimate);
            }
            OLY_LOG_WARN(gateway, "gw expire ref={} deadline_ms={} wait_ms={}", entry.ref,
                         entry.req.deadline_ms, now_ms - entry.req.deadline_ms);
            if (entry.probe) record_outcome(false, now_ms);
            c.ok = false;
            c.error = "gateway:deadline";
            c.error_class = ErrorClass::Other;
            c.error_type = "deadline";
            return c;
        }

        // ── P09 调用 + 换号重试 ─────────────────────────────────────
        // 矩阵决定"换号/刷新/截断/放弃"；已推流形态一律不换（本形态无流式，
        // streamed 恒 false；流式接入后由适配器回带 wrote_any）。
        // 上限 kMaxSwitch：重试与换号都是放大故障的手段，必须封顶。
        constexpr uint32_t kMaxSwitch = 2;
        uint32_t switches = 0;
        uint64_t call_us = 0;
        for (;;) {
            auto& target = provider_of(entry.cred);
            const auto t0 = std::chrono::steady_clock::now();
            c = target.complete(entry.req);
            call_us = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - t0)
                    .count());
            c.request_ref = entry.ref;
            c.provider = target.name();
            if (entry.cred.has_value() && pool_ != nullptr) {
                const auto creds = pool_->credentials();
                if (creds != nullptr && *entry.cred < creds->size()) {
                    c.credential_id = (*creds)[*entry.cred].id;
                }
            }
            if (c.ok) break;

            const auto info = classify_error(c.error);
            const auto decision = decide_retry(info, /*streamed=*/false);
            const bool have_cred = pool_ != nullptr && entry.cred.has_value();
            if (have_cred && decision.cooldown_ms > 0) {
                pool_->cool_down(*entry.cred, now_ms, info.cls);
                ++c_.cooldown_applied;
            }
            if (!decision.retry || switches >= kMaxSwitch) break;

            // 释放旧占位（重试要么换新号，要么原号重新占位）
            if (have_cred) pool_->release(*entry.cred);

            if (decision.switch_key) {
                if (!have_cred) break;   // 无池形态没有号可换
                pool_->note_switch(*entry.cred);
                ++c_.switched;
                auto next = pool_->acquire(now_ms);
                if (!next.has_value()) {
                    entry.cred.reset();   // 全池冷却：保留失败结果，不再重试
                    break;
                }
                entry.cred = next;
            } else {
                if (decision.truncate) {
                    // 同号截断：上下文过长换号无济于事（模型窗口一样大）
                    std::size_t half = entry.req.prompt.size() / 2;
                    while (half > 0 &&
                           (static_cast<unsigned char>(entry.req.prompt[half]) & 0xC0) == 0x80) {
                        --half;   // UTF-8 边界回退，不劈字
                    }
                    entry.req.prompt.resize(half);
                }
                // refresh_token / 同号重试：原号重新占位（不重新选号）
                if (have_cred) pool_->hold(*entry.cred);
            }
            ++switches;
            ++c_.retried;
            OLY_LOG_WARN(gateway, "gw retry ref={} cls={} type={} switch={} try={}", entry.ref,
                         error_class_name(info.cls), info.type, decision.switch_key, switches);
        }
        c.switch_count = switches;

        // 五态归档（成功也记：五态之和 = completed + failed）
        if (c.ok) {
            c.error_class = ErrorClass::Success;
            c.error_type = "ok";
        } else {
            const auto info = classify_error(c.error);
            c.error_class = info.cls;
            c.error_type = info.type;
        }
        ++c_.error_class[static_cast<std::size_t>(c.error_class)];

        if (pool_ != nullptr && entry.cred.has_value()) pool_->release(*entry.cred);

        if (c.ok) {
            ++c_.completed;
            c_.tokens_in_total += c.tokens_in;
            c_.tokens_out_total += c.tokens_out;
        } else {
            ++c_.failed;
            OLY_LOG_WARN(gateway, "gw fail ref={} error={} cls={} us={} switch={}", entry.ref,
                         c.error, error_class_name(c.error_class), call_us, c.switch_count);
        }
        OLY_LOG_DEBUG(gateway, "gw pump ref={} ok={} tin={} tout={} us={}", entry.ref, c.ok,
                      c.tokens_in, c.tokens_out, call_us);
        // 结算：真实用量多退少补（09 §3.2；少补容忍小幅透支）
        if (ledger_ != nullptr && entry.estimate > 0.0) {
            ledger_->settle(now_ms, entry.req.on_behalf_of.key(), entry.req.world_ref.key(),
                            entry.estimate,
                            static_cast<double>(c.tokens_in) + c.tokens_out);
        }
        // 熔断滑窗只记供应商结果（deadline 不算供应商失败）
        record_outcome(c.ok, now_ms);
        return c;
    }
    return std::nullopt;
}

float Gateway::saturation() const noexcept {
    return view()->saturation;   // B10：读侧只读原子快照（写侧 submit/pump 发布）
}

std::size_t Gateway::queued() const noexcept {
    std::size_t n = 0;
    for (const auto& lane : lanes_) n += lane.size();
    return n;
}

}   // namespace oly::gateway
