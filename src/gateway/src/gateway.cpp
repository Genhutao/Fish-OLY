#include "oly/gateway/gateway.hpp"

#include "oly/log/log.hpp"

#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <set>

namespace oly::gateway {
namespace {

constexpr std::size_t kProgressBatch = 32;
constexpr auto kFallbackInterval = std::chrono::milliseconds{5};
// Providers may be shared by gateway shards with overlapping public refs.
std::atomic<uint64_t> next_native_attempt{uint64_t{1} << 63};

// 与 session/prompt_board 的启发式同思路；网关侧独立一份避免反向依赖
// 授予侧按整数计量（与 Ledger 的 double 预留同一次估算，向上取整不放松硬闸）。
uint64_t grant_units(const double estimate) noexcept {
    if (estimate <= 0.0) return 0;
    constexpr double kMax = 1e18;   // 避免 double → uint64 上界回绕
    return static_cast<uint64_t>(std::ceil(std::min(estimate, kMax)));
}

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

struct Gateway::AsyncState {
    struct Wait {
        KeyedReply reply;
        uint64_t now_ms;
        Clock::time_point submitted_at;
        Clock::time_point expiry;
        bool remote;

        uint64_t now(Clock::time_point at) const {
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                at - submitted_at).count();
            return now_ms + std::min(static_cast<uint64_t>(std::max<int64_t>(0, elapsed)),
                                     (std::numeric_limits<uint64_t>::max)() - now_ms);
        }
    };

    explicit AsyncState(boost::asio::any_io_executor ex) : executor(std::move(ex)) {}
    boost::asio::any_io_executor executor;
    std::map<uint64_t, Wait> waits;
    std::set<std::pair<Clock::time_point, uint64_t>> deadlines;
    std::set<uint64_t> ready;
    std::set<uint64_t> legacy;
    std::set<uint64_t> remote;
    uint64_t legacy_cursor = 0;
    std::size_t queued = 0;
    bool scheduled = false;
    Clock::time_point next_poll = Clock::time_point::max();
    std::weak_ptr<boost::asio::steady_timer> timer;
};

Gateway::Gateway(LLMProvider& provider, const Caps caps, quota::Ledger* ledger,
                 CredentialPool* pool, quota::GrantMeter* grant_meter)
    : provider_(provider), ledger_(ledger), grant_meter_(grant_meter), pool_(pool),
      provider_caps_(provider.caps()) {
    // P11：构造期把 Caps 编译成不可变快照（后续 apply_compiled 可换手）
    auto compiled = std::make_shared<CompiledConfig>();
    compiled->lane_depth = caps.lane_depth;
    compiled->breaker = caps.breaker;
    compiled->max_inflight = caps.max_inflight;
    compiled->max_switch = caps.max_switch;
    config_.store(std::move(compiled), std::memory_order_release);
    // 初值快照（未受理任何请求）：不调用读侧 saturation()，避免读到未发布 view_
    auto v = std::make_shared<ObservabilityView>();
    v->saturation = 0.0f;
    v->breaker_open = false;
    v->counters = c_;
    view_.store(std::move(v), std::memory_order_release);
}

Gateway::~Gateway() {
    // The owner is quiescent. Invalidate posted handlers, then disarm native
    // producers before the owner executor can be destroyed.
    lifetime_.reset();
    if (async_) {
        if (auto timer = async_->timer.lock()) (void)timer->cancel();
    }
    for (auto& [ref, flight] : in_flight_) {
        flight.provider->abort(flight.attempt);
        release(flight.entry);
    }
    for (auto& lane : lanes_) {
        for (auto& entry : lane) release(entry);
    }
    for (const auto& [ref, meta] : remote_meta_) {
        if (ledger_ != nullptr && meta.estimate > 0.0) {
            ledger_->release(meta.on_behalf_of.key(), meta.world_ref.key(), meta.estimate);
        }
        if (grant_meter_ != nullptr && meta.grant != 0) {
            grant_meter_->release(meta.on_behalf_of.key(), meta.grant);
        }
    }
    if (async_) {
        for (auto& [ref, wait] : async_->waits) {
            if (wait.reply) wait.reply(boost::asio::error::operation_aborted, ref, std::nullopt);
        }
    }
}

std::size_t Gateway::keyed_limit(const CompiledConfig& cfg, const bool include_remote) noexcept {
    std::size_t limit = cfg.max_inflight;
    const auto add_limit = [&limit](const std::size_t n) {
        limit += std::min(n, (std::numeric_limits<std::size_t>::max)() - limit);
    };
    for (auto n : cfg.lane_depth) add_limit(n);
    if (include_remote) add_limit(remote::kMailboxSlots);
    return limit;
}

uint64_t Gateway::submit_keyed(boost::asio::any_io_executor executor, CompletionRequest req,
                              const uint64_t now_ms, const Clock::time_point submitted_at,
                              KeyedReply reply) {
    if (!async_) async_ = std::make_unique<AsyncState>(std::move(executor));
    if (async_->waits.size() >= keyed_limit(*compiled(), remote_ != nullptr)) {
        PublishOnExit guard{*this};
        if (req.priority <= Priority::P1_Drama) ++c_.rejected_hi;
        else if (req.priority == Priority::P2_Ambient) ++c_.dropped_p2;
        else ++c_.dropped_p3;
        reply({}, 0, std::nullopt);
        return 0;
    }

    const bool remote = req.route == RouteKind::Remote;
    auto expiry = Clock::time_point::max();
    if (!remote && req.deadline_ms != 0) {
        const auto delay = req.deadline_ms > now_ms ? req.deadline_ms - now_ms : 0;
        const auto room = std::chrono::duration_cast<std::chrono::milliseconds>(
            expiry - submitted_at).count();
        if (delay < static_cast<uint64_t>(room)) {
            expiry = submitted_at + std::chrono::milliseconds(delay);
        }
    }
    // submit() allocates next_ref_ in this same owner turn. Install the
    // consumer first, including for BYOM (which publishes during submit).
    const auto it = async_->waits.emplace(next_ref_, AsyncState::Wait{
        std::move(reply), now_ms, submitted_at, expiry, remote}).first;
    const auto ref = submit(std::move(req), now_ms);
    if (ref == 0) {
        auto rejected = std::move(it->second.reply);
        async_->waits.erase(it);
        rejected({}, 0, std::nullopt);
    } else {
        if (remote) async_->remote.insert(ref);
        else ++async_->queued;
        if (expiry != Clock::time_point::max()) async_->deadlines.emplace(expiry, ref);
        schedule_keyed();
    }
    return ref;
}

void Gateway::abandon_keyed(const uint64_t ref) {
    if (!is_keyed(ref)) return;
    auto& wait = async_->waits.find(ref)->second;
    wait.reply = {};  // Late valid results still settle, but never reach the caller or manual pump.
    // BYOM already has a deadline. A local request without one needs a reclamation bound.
    if (!wait.remote && wait.expiry == Clock::time_point::max()) {
        wait.expiry = Clock::now();
        async_->deadlines.emplace(wait.expiry, ref);
    }
    schedule_keyed();
}

bool Gateway::is_keyed(const uint64_t ref) const {
    return async_ != nullptr && async_->waits.contains(ref);
}

void Gateway::deliver_keyed(Completion result) {
    const auto ref = result.request_ref;
    auto wait = async_->waits.extract(ref);
    if (wait.empty()) return;
    async_->deadlines.erase({wait.mapped().expiry, ref});
    async_->ready.erase(ref);
    async_->legacy.erase(ref);
    async_->remote.erase(ref);
    if (wait.mapped().reply) wait.mapped().reply({}, ref, std::move(result));
}

void Gateway::schedule_keyed() {
    if (!async_ || async_->scheduled || async_->waits.empty()) return;
    async_->scheduled = true;
    boost::asio::post(async_->executor, [weak = std::weak_ptr<Lifetime>(lifetime_)] {
        if (auto live = weak.lock()) live->owner->progress_keyed();
    });
}

void Gateway::progress_keyed() {
    async_->scheduled = false;
    const auto at = Clock::now();
    // Publish settlement/capacity before posting the terminal reply.
    auto deliver = [this](Completion c) {
        publish();
        deliver_keyed(std::move(c));
    };
    std::size_t budget = kProgressBatch;
    auto take = [this, at, &deliver](const uint64_t ref) {
        const auto f = in_flight_.find(ref);
        const auto started = c_.async_started;
        if (auto c = poll_inflight(f, async_->waits.at(ref).now(at))) deliver(std::move(*c));
        else if (started != c_.async_started) publish();
    };

    while (budget != 0 && !async_->deadlines.empty() && async_->deadlines.begin()->first <= at) {
        const auto ref = async_->deadlines.begin()->second;
        --budget;
        if (in_flight_.contains(ref)) {
            take(ref);
            continue;
        }
        // Rare path: a queued request can expire behind another lane entry.
        for (auto& lane : lanes_) {
            const auto q = std::find_if(lane.begin(), lane.end(), [ref](const Entry& e) {
                return e.ref == ref;
            });
            if (q == lane.end()) continue;
            auto entry = std::move(*q);
            lane.erase(q);
            --async_->queued;
            deliver(expire(entry, async_->waits.at(ref).now(at), provider_.name(), false));
            break;
        }
    }
    while (budget != 0 && !async_->ready.empty()) {
        const auto ref = *async_->ready.begin();
        async_->ready.erase(async_->ready.begin());
        --budget;
        take(ref);
    }

    if (budget != 0 && at >= async_->next_poll) {
        async_->next_poll = at + kFallbackInterval;
        // Legacy begin/take advances in round-robin order with a cap on
        // attempts per tick, including takes that did not produce a reply.
        const auto batch = std::min({budget, kProgressBatch / 2, async_->legacy.size()});
        for (std::size_t i = 0; i < batch && !async_->legacy.empty(); ++i) {
            auto f = async_->legacy.upper_bound(async_->legacy_cursor);
            if (f == async_->legacy.end()) f = async_->legacy.begin();
            async_->legacy_cursor = *f;
            --budget;
            take(*f);
        }
        if (budget != 0 && !async_->remote.empty()) {
            uint64_t remote_now = 0;
            for (const auto ref : async_->remote) {
                remote_now = std::max(remote_now, async_->waits.at(ref).now(at));
            }
            while (budget != 0 && !async_->remote.empty()) {
                auto c = pump_remote(remote_now);
                if (!c) break;
                --budget;
                if (is_keyed(c->request_ref)) deliver(std::move(*c));
                else {
                    legacy_remote_ready_.push_back(std::move(*c));
                    publish();
                }
            }
        }
    }
    while (budget != 0 && async_->queued != 0) {
        bool advanced = false;
        auto c = start_one(0, true, advanced);
        if (!advanced) break;
        --budget;
        if (c) deliver(std::move(*c));
        else publish();
    }
    if (budget == 0) schedule_keyed();
    arm_keyed_timer();
}

void Gateway::arm_keyed_timer() {
    auto wake = async_->deadlines.empty() ? Clock::time_point::max()
                                           : async_->deadlines.begin()->first;
    const bool needs_poll = !async_->remote.empty() || !async_->legacy.empty();
    if (needs_poll) {
        if (async_->next_poll == Clock::time_point::max()) {
            async_->next_poll = Clock::now() + kFallbackInterval;
        }
        wake = std::min(wake, async_->next_poll);
    } else {
        async_->next_poll = Clock::time_point::max();
    }
    if (auto prev = async_->timer.lock()) {
        if (prev->expiry() == wake) return;
        (void)prev->cancel();
    }
    if (wake == Clock::time_point::max()) {
        async_->timer.reset();
        return;
    }
    auto timer = std::make_shared<boost::asio::steady_timer>(async_->executor, wake);
    async_->timer = timer;
    timer->async_wait([weak = std::weak_ptr<Lifetime>(lifetime_), timer](const auto ec) {
        if (ec) return;
        if (auto live = weak.lock()) {
            auto& gw = *live->owner;
            if (gw.async_->timer.lock() != timer) return;
            gw.async_->timer.reset();
            gw.schedule_keyed();
        }
    });
}

void Gateway::apply_compiled(std::shared_ptr<const CompiledConfig> cfg) noexcept {
    if (cfg == nullptr) return;
    config_.store(std::move(cfg), std::memory_order_release);
    publish();   // 饱和度的分母（车道总深）随快照变化 → 观测面同步刷新
    schedule_keyed();   // A larger in-flight cap can unblock queued keyed work.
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

    // ── BYOM 分流：执行方是客户端 → 走远程路线 ─────────────────────────
    // 位置在能力闸之前：远程件的能力自述来自客户端声明，不来自服务器 provider，
    // 拿服务器 provider 的 caps 去裁决等于问错了对象。
    // 路线分流**不**绕过任何后续闸门（车道/熔断/配额/P09 无号），那些在
    // submit_remote 里按同一顺序重放一遍。
    if (req.route == RouteKind::Remote) {
        const auto lane_r = static_cast<std::size_t>(req.priority);
        return submit_remote(req, lane_r, now_ms);
    }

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
    uint64_t grant = 0;   // 订阅授予侧预留；0 = 无订阅/未启用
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
        // 第二道账：订阅授予。全局册已预留，这里拒了必须把全局预留退回——
        // 两本账要么一起占，要么一起不占，绝不留半笔在途。
        if (grant_meter_ != nullptr && req.on_behalf_of.key() != 0) {
            const auto gv = grant_meter_->reserve(req.on_behalf_of.key(), grant_units(estimate));
            if (gv.code == quota::GrantVerdict::Code::Exhausted) {
                ledger_->release(req.on_behalf_of.key(), req.world_ref.key(), estimate);
                if (pool_ != nullptr && cred.has_value()) pool_->release(*cred);
                if (lane <= 1) {
                    ++c_.quota_rejected;
                } else {
                    ++c_.quota_dropped;
                }
                OLY_LOG_WARN_RATE(24, 4, gateway, "gw deny kind=grant lane={} estimate={:.0f}",
                                  lane, estimate);
                return 0;
            }
            grant = gv.granted;
        }
    }

    const auto ref = next_ref_++;
    lanes_[lane].push_back(Entry{ref, std::move(req), estimate, probe, cred, grant});
    ++c_.submitted;
    OLY_LOG_DEBUG(gateway, "gw admit lane={} probe={} ref={} queued={}", lane, probe, ref,
                  queued());
    return ref;
}

std::optional<Completion> Gateway::pump(const uint64_t now_ms) {
    PublishOnExit guard{*this};

    if (!legacy_remote_ready_.empty()) {
        auto c = std::move(legacy_remote_ready_.front());
        legacy_remote_ready_.pop_front();
        return c;
    }
    for (std::size_t n = 0; n < kProgressBatch; ++n) {
        auto r = pump_remote(now_ms);
        if (!r) break;
        if (!is_keyed(r->request_ref)) return r;
        publish();
        deliver_keyed(std::move(*r));
        arm_keyed_timer();
    }

    for (auto it = in_flight_.begin(); it != in_flight_.end();) {
        const auto current = it++;
        if (is_keyed(current->first)) continue;
        if (auto c = poll_inflight(current, now_ms)) {
            schedule_keyed();  // A shared in-flight slot was freed.
            return c;
        }
    }
    bool advanced = false;
    return start_one(now_ms, false, advanced);
}

std::optional<Completion> Gateway::start_one(uint64_t now_ms, const bool keyed, bool& advanced) {
    const auto cfg = compiled();
    for (auto& lane : lanes_) {
        const auto q = std::find_if(lane.begin(), lane.end(), [this, keyed](const Entry& e) {
            return is_keyed(e.ref) == keyed;
        });
        if (q == lane.end()) continue;
        if (keyed) now_ms = async_->waits.find(q->ref)->second.now(Clock::now());
        if (q->req.deadline_ms != 0 && now_ms >= q->req.deadline_ms) {
            auto entry = std::move(*q);
            lane.erase(q);
            if (keyed) --async_->queued;
            advanced = true;
            return expire(entry, now_ms, provider_.name(), false);
        }
        if (in_flight_.size() >= cfg->max_inflight) return std::nullopt;

        InFlight flight;
        flight.entry = std::move(*q);
        lane.erase(q);
        if (keyed) --async_->queued;
        advanced = true;
        flight.started_ms = now_ms;
        if (begin_attempt(flight, provider_of(flight.entry.cred))) {
            const auto ref = flight.entry.ref;
            in_flight_.emplace(ref, std::move(flight));
            ++c_.async_started;
            return std::nullopt;
        }
        auto& entry = flight.entry;
        Completion c;

        // ── P09 调用 + 换号重试 ─────────────────────────────────────
        // 矩阵决定"换号/刷新/截断/放弃"；已推流形态一律不换（本形态无流式，
        // streamed 恒 false；流式接入后由适配器回带 wrote_any）。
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
            const uint32_t switch_cap = cfg != nullptr ? cfg->max_switch : 0;
            if (!decision.retry || switches >= switch_cap) break;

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
        return settle(entry, std::move(c), now_ms, call_us);
    }
    return std::nullopt;
}

bool Gateway::begin_attempt(InFlight& f, LLMProvider& target) {
    const auto ref = f.entry.ref;
    const bool native = target.notifies_ready();
    const auto attempt = native ? next_native_attempt.fetch_add(1, std::memory_order_relaxed) : ref;
    const bool notified = native && is_keyed(ref);
    if (notified) {
        if (!target.begin_notified(f.entry.req, attempt,
                [executor = async_->executor, weak = std::weak_ptr<Lifetime>(lifetime_), ref, attempt] {
                    boost::asio::post(executor, [weak, ref, attempt] {
                        if (auto live = weak.lock()) {
                            auto& gw = *live->owner;
                            const auto it = gw.in_flight_.find(ref);
                            if (it == gw.in_flight_.end() || it->second.attempt != attempt) return;
                            gw.async_->ready.insert(ref);
                            gw.schedule_keyed();
                        }
                    });
                })) return false;
    } else if (!target.begin(f.entry.req, attempt)) {
        return false;
    }
    f.provider = &target;
    f.attempt = attempt;
    if (is_keyed(ref)) {
        if (notified) async_->legacy.erase(ref);
        else async_->legacy.insert(ref);
    }
    return true;
}

void Gateway::release(Entry& entry) {
    if (pool_ != nullptr && entry.cred) pool_->release(*entry.cred);
    entry.cred.reset();
    if (ledger_ != nullptr && entry.estimate > 0.0) {
        ledger_->release(entry.req.on_behalf_of.key(), entry.req.world_ref.key(), entry.estimate);
        entry.estimate = 0.0;
    }
    if (grant_meter_ != nullptr && entry.grant != 0) {
        grant_meter_->release(entry.req.on_behalf_of.key(), entry.grant);
        entry.grant = 0;
    }
}

Completion Gateway::expire(Entry& entry, const uint64_t now_ms, std::string provider,
                           const bool in_flight) {
    ++c_.expired;
    release(entry);
    if (entry.probe) record_outcome(false, now_ms);
    if (in_flight) {
        ++c_.async_aborted;
        ++c_.failed;
        ++c_.error_class[static_cast<std::size_t>(ErrorClass::Other)];
    }
    OLY_LOG_WARN(gateway, "gw expire ref={} inflight={}", entry.ref, in_flight);
    Completion c;
    c.request_ref = entry.ref;
    c.provider = std::move(provider);
    c.error = "gateway:deadline";
    c.error_class = ErrorClass::Other;
    c.error_type = "deadline";
    return c;
}

// One attempt: nonblocking take or deadline reclamation, never both.
std::optional<Completion> Gateway::poll_inflight(std::map<uint64_t, InFlight>::iterator it,
                                                 const uint64_t now_ms) {
    const auto cfg = compiled();
    const uint32_t switch_cap = cfg->max_switch;
    auto& f = it->second;
    const auto wait = is_keyed(it->first) ? &async_->waits.find(it->first)->second : nullptr;
    if ((f.entry.req.deadline_ms != 0 && now_ms >= f.entry.req.deadline_ms) ||
        (wait != nullptr && Clock::now() >= wait->expiry)) {
        f.provider->abort(f.attempt);
        auto c = expire(f.entry, now_ms, f.provider->name(), true);
        c.switch_count = f.switches;
        in_flight_.erase(it);
        return c;
    }

    auto got = f.provider->take(f.attempt);
    if (!got) return std::nullopt;

    Completion c = std::move(*got);
    c.request_ref = f.entry.ref;
    if (f.provider != nullptr && c.provider.empty()) c.provider = f.provider->name();
    if (f.entry.cred.has_value() && pool_ != nullptr) {
        const auto creds = pool_->credentials();
        if (creds != nullptr && *f.entry.cred < creds->size()) {
            c.credential_id = (*creds)[*f.entry.cred].id;
        }
    }

    // ③ 失败重试：仍在异步面内完成（换号后重新 begin，不切换回同步）。
    //    与同步路径同一矩阵、同一上限——只是"等待"从不发生在网关 loop 上。
    if (!c.ok) {
        const auto info = classify_error(c.error);
        const auto decision = decide_retry(info, /*streamed=*/false);
        const bool have_cred = pool_ != nullptr && f.entry.cred.has_value();
        if (have_cred && decision.cooldown_ms > 0) {
            pool_->cool_down(*f.entry.cred, now_ms, info.cls);
            ++c_.cooldown_applied;
        }
        if (decision.retry && f.switches < switch_cap) {
            if (have_cred) pool_->release(*f.entry.cred);
            bool can_retry = true;
            if (decision.switch_key) {
                if (!have_cred) {
                    can_retry = false;   // 无池形态没有号可换
                } else {
                    pool_->note_switch(*f.entry.cred);
                    ++c_.switched;
                    auto next = pool_->acquire(now_ms);
                    if (!next.has_value()) {
                        f.entry.cred.reset();
                        can_retry = false;
                    } else {
                        f.entry.cred = next;
                    }
                }
            } else {
                if (decision.truncate) {
                    std::size_t half = f.entry.req.prompt.size() / 2;
                    while (half > 0 && (static_cast<unsigned char>(
                                            f.entry.req.prompt[half]) & 0xC0) == 0x80) {
                        --half;
                    }
                    f.entry.req.prompt.resize(half);
                }
                if (have_cred) pool_->hold(*f.entry.cred);
            }
            if (can_retry) {
                auto& t = provider_of(f.entry.cred);
                if (begin_attempt(f, t)) {
                    f.started_ms = now_ms;
                    ++f.switches;
                    ++c_.retried;
                    ++c_.async_started;
                    OLY_LOG_WARN(gateway, "gw retry kind=async ref={} cls={} type={} "
                                          "switch={} try={}",
                                 f.entry.ref, error_class_name(info.cls), info.type,
                                 decision.switch_key, f.switches);
                    return std::nullopt;   // 同一件已重新在途，别结算
                }
            }
        }
        c.switch_count = f.switches;
    } else {
        c.switch_count = f.switches;
    }

    Entry e = std::move(f.entry);
    in_flight_.erase(it);
    ++c_.async_completed;
    return settle(e, std::move(c), now_ms, 0);
}

// 统一结算：五态归档 / 释放号 / 计数 / 配额结算 / 熔断滑窗。
// 同步与异步两条路径共用——"结果怎么来的"不改变"结果怎么记账"。
Completion Gateway::settle(Entry& entry, Completion c, const uint64_t now_ms,
                           const uint64_t call_us) {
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
    const double actual = static_cast<double>(c.tokens_in) + c.tokens_out;
    if (ledger_ != nullptr && entry.estimate > 0.0) {
        ledger_->settle(now_ms, entry.req.on_behalf_of.key(), entry.req.world_ref.key(),
                        entry.estimate, actual);
    }
    if (entry.grant != 0 && grant_meter_ != nullptr) {
        grant_meter_->settle(entry.req.on_behalf_of.key(), entry.grant,
                             grant_units(actual));
        entry.grant = 0;   // 幂等：换号/重试不得重复结算
    }
    // 熔断滑窗只记供应商结果（deadline 不算供应商失败）
    record_outcome(c.ok, now_ms);
    return c;
}

float Gateway::saturation() const noexcept {
    return view()->saturation;   // B10：读侧只读原子快照（写侧 submit/pump 发布）
}

// ── BYOM：远程路线 ──────────────────────────────────────────────────────
// 受理。与内置路线共享车道/熔断/配额三道闸（顺序一致，便于对账），但：
//   · 无 P09 选号（客户端自己的密钥，服务器无号可选）；
//   · 能力闸换成**客户端自述**（Caps），不是 provider.caps()；
//   · 记录不落 lanes_（远程件不进队列：它的"队列"是客户端的 outbox）。
uint64_t Gateway::submit_remote(CompletionRequest& req, const std::size_t lane,
                                const uint64_t now_ms) {
    if (remote_meta_.size() + legacy_remote_ready_.size() >= remote::kMailboxSlots) {
        ++c_.remote_rejected;
        return 0;
    }
    if (remote_ == nullptr) {
        ++c_.remote_rejected;
        OLY_LOG_WARN_RATE(33, 4, gateway, "gw deny kind=byom_disabled lane={} total={}", lane,
                          c_.remote_rejected);
        return 0;   // BYOM 未接线：绝不悄悄改走服务器模型
    }

    // ── 能力闸（客户端自述，fail-closed）───────────────────────────────
    if (req.need.any()) {
        const auto caps = remote_->registry().caps_of(req.byom_client_id);
        if (!caps.has_value()) {
            ++c_.remote_rejected;
            return 0;   // 客户端未注册 = 能力未知 = 不支持
        }
        bool denied = false, partial = false;
        if (req.need.has(CapKind::Tools)) {
            if (!caps->tools) denied = true;
        }
        if (req.need.has(CapKind::Json)) {
            if (!caps->json) denied = true;
        }
        if (req.need.has(CapKind::Vision)) {
            if (!caps->vision) denied = true;
        }
        // 上下文：未声明按 0 处理 → 任何非空需求都算不足（宁拒不猜）。
        // 只做**下限**判断（够不够装下 prompt），不做"留多少给自己"的猜测。
        if (caps->max_context < req.prompt.size() / 4 + req.max_tokens) partial = true;
        if (denied) {
            ++c_.capability_denied;
            ++c_.remote_rejected;
            OLY_LOG_WARN_RATE(34, 4, gateway, "gw deny kind=capability remote client={}",
                              req.byom_client_id);
            return 0;
        }
        (partial ? c_.capability_partial : c_.capability_full) += 1;
    }

    // ── 熔断闸（按车道语义，同内置）───────────────────────────────────
    bool probe = false;
    if (!admit_by_breaker(now_ms, probe)) {
        if (lane <= 1) return 0;
        (lane == 2 ? c_.dropped_p2 : c_.dropped_p3) += 1;
        ++c_.breaker_dropped;
        return 0;
    }

    // ── 车道容量（远程件占**入口**额度但不入队）────────────────────────
    // 远程件的"在途"由 broker 的 pending 表计量，这里只做与内置一致的入口背压：
    // 车道满 = 系统整体过载（不分来源），就地拒绝让调用方退避。
    const auto cfg = compiled();
    const std::size_t lane_cap = cfg != nullptr ? cfg->lane_depth[lane] : std::size_t{0};
    if (queued() >= lane_cap && lane <= 1) {
        ++c_.rejected_hi;
        return 0;
    }

    // ── 配额硬墙（预留-结算语义完全同内置）─────────────────────────────
    double estimate = 0.0;
    uint64_t grant = 0;
    if (ledger_ != nullptr && (req.on_behalf_of.key() != 0 || req.world_ref.key() != 0)) {
        estimate = static_cast<double>(rough_tokens(req.prompt)) + req.max_tokens;
        const auto v =
            ledger_->reserve(now_ms, req.on_behalf_of.key(), req.world_ref.key(), estimate);
        if (v.code != quota::Verdict::Code::Ok) {
            if (lane <= 1) {
                ++c_.quota_rejected;
            } else {
                ++c_.quota_dropped;
            }
            ++c_.remote_rejected;
            return 0;
        }
        if (grant_meter_ != nullptr && req.on_behalf_of.key() != 0) {
            const auto gv = grant_meter_->reserve(req.on_behalf_of.key(), grant_units(estimate));
            if (gv.code == quota::GrantVerdict::Code::Exhausted) {
                ledger_->release(req.on_behalf_of.key(), req.world_ref.key(), estimate);
                if (lane <= 1) {
                    ++c_.quota_rejected;
                } else {
                    ++c_.quota_dropped;
                }
                ++c_.remote_rejected;
                return 0;
            }
            grant = gv.granted;
        }
    }

    // ── 登记（ref 由本网关统一分配：两条路线共用一个序号空间）──────────
    const auto ref = next_ref_++;
    // deadline：客户端不给自己也必须有上限（否则 pending 表无界）
    const uint64_t deadline =
        req.deadline_ms != 0 ? req.deadline_ms : now_ms + remote::kDefaultDeadlineMs;

    remote::Route route;
    route.session = req.byom_session;
    route.principal = req.actor;
    route.client_id = req.byom_client_id;

    const auto rc = remote_->open(ref, std::move(route), std::move(req.byom_model_id),
                                  std::move(req.prompt), req.max_tokens, deadline, now_ms);
    if (rc != remote::Broker::Open::Ok) {
        ++c_.remote_rejected;
        // 配额已预留但请求未发 → 立刻释放（不留悬挂占用）
        if (ledger_ != nullptr && estimate > 0.0) {
            ledger_->release(req.on_behalf_of.key(), req.world_ref.key(), estimate);
        }
        if (grant != 0 && grant_meter_ != nullptr) {
            grant_meter_->release(req.on_behalf_of.key(), grant);
        }
        return 0;
    }

    // 远程件的记账原料留在这里（broker 只持 routing，不持账目）：
    // 用一张旁挂表按 ref 保存，pump_remote 结算时取回。
    remote_meta_.emplace(ref, RemoteMeta{req.on_behalf_of, req.world_ref, estimate,
                                         static_cast<std::size_t>(lane), grant});
    ++c_.submitted;
    ++c_.remote_submitted;
    OLY_LOG_DEBUG(gateway, "gw admit kind=byom lane={} ref={} client={}", lane, ref,
                  remote_meta_.empty() ? "" : req.byom_client_id);
    return ref;
}

std::optional<Completion> Gateway::pump_remote(const uint64_t now_ms) {
    if (remote_ == nullptr) return std::nullopt;
    auto settled = remote_->poll(now_ms);
    if (!settled.has_value()) return std::nullopt;

    const auto it = remote_meta_.find(settled->ref);
    // 旁挂表缺条目 = 已结算（不该发生：poll 与 settle 在同一 loop 单写者）
    if (it == remote_meta_.end()) return std::nullopt;
    const auto meta = it->second;
    remote_meta_.erase(it);

    Completion c;
    c.request_ref = settled->ref;
    c.provider = "remote";
    c.remote = true;
    c.error_class = gateway::ErrorClass::Success;
    c.error_type = "ok";

    if (settled->timed_out) {
        c.ok = false;
        c.error = "byom:timeout";
        c.error_class = ErrorClass::Other;
        c.error_type = "timeout";
        ++c_.remote_timed_out;
    } else {
        c.ok = settled->reply.ok;
        c.text = std::move(settled->reply.text);
        c.error = std::move(settled->reply.error);
        c.tokens_in = settled->reply.tokens_in;
        c.tokens_out = settled->reply.tokens_out;
        if (!c.ok) {
            // 客户端回包的错误文本按不可信输入分类（复用同一分桶，便于对账）
            const auto info = classify_error(c.error);
            c.error_class = info.cls;
            c.error_type = info.type;
        } else {
            ++c_.remote_completed;
        }
    }

    ++c_.error_class[static_cast<std::size_t>(c.error_class)];
    if (c.ok) {
        ++c_.completed;
        c_.tokens_in_total += c.tokens_in;
        c_.tokens_out_total += c.tokens_out;
    } else {
        ++c_.failed;
        OLY_LOG_WARN(gateway, "gw fail kind=byom ref={} error={} cls={} waited_ms={}",
                     c.request_ref, c.error, error_class_name(c.error_class),
                     settled->waited_ms);
    }

    // 结算：BYOM 的 token 由客户端**自报**（remote.hpp 明确"仅作统计不作计费依据"），
    // 客户端可谎报 0 让 settle 退还全部预留 → 免费调用。因此成功时按服务器侧预留
    // estimate 计费（不退款），失败/超时按 0 全额退还。自报值仍进 c 与成本统计，
    // 与"仅作统计"一致；这里只切断它对配额/订阅闸的影响。内置 provider 的结算在
    // settle(Entry&) 走另一条路，用可信 token 多退少补，不受本改动影响。
    const double actual = c.ok ? meta.estimate : 0.0;
    if (ledger_ != nullptr && meta.estimate > 0.0) {
        ledger_->settle(now_ms, meta.on_behalf_of.key(), meta.world_ref.key(), meta.estimate,
                        actual);
    }
    if (meta.grant != 0 && grant_meter_ != nullptr) {
        grant_meter_->settle(meta.on_behalf_of.key(), meta.grant, grant_units(actual));
    }
    // 熔断滑窗：BYOM 的失败是**客户端侧**的（模型不可达/密钥错），与服务器
    // provider 的可用性无关 → 不计入熔断（否则用户的坏密钥能让所有人的流量降档）。
    // 成功同样不记（避免远程成功掩盖内置 provider 的真实故障率）。
    OLY_LOG_DEBUG(gateway, "gw pump kind=byom ref={} ok={} tin={} tout={}", c.request_ref, c.ok,
                  c.tokens_in, c.tokens_out);
    return c;
}

std::size_t Gateway::queued() const noexcept {
    std::size_t n = 0;
    for (const auto& lane : lanes_) n += lane.size();
    return n;
}

}   // namespace oly::gateway
