#include "oly/session/deliberation.hpp"

#include "oly/session/toolhost.hpp"

#include "oly/codec/codec.hpp"
#include "oly/core/hash.hpp"
#include "oly/gateway/async.hpp"
#include "oly/log/log.hpp"

#include <boost/asio/bind_cancellation_slot.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/use_awaitable.hpp>

#include <algorithm>
#include <cstdint>
#include <ranges>
#include <unordered_set>

namespace oly::session {
namespace {

// ── 感知特征派生（06 §2.2 的 M0 实现）────────────────────────────
using Bigrams = std::unordered_set<uint16_t>;

Bigrams bigrams_of(const std::string_view s) {
    Bigrams out;
    if (s.size() < 2) return out;
    for (std::size_t i = 0; i + 1 < s.size(); ++i) {
        out.insert(static_cast<uint16_t>(static_cast<uint8_t>(s[i]) << 8 |
                                         static_cast<uint8_t>(s[i + 1])));
    }
    return out;
}

double jaccard(const Bigrams& a, const Bigrams& b) {
    if (a.empty() || b.empty()) return 0.0;
    std::size_t inter = 0;
    for (const auto g : a) {
        if (b.contains(g)) ++inter;
    }
    return static_cast<double>(inter) / static_cast<double>(a.size() + b.size() - inter);
}

double overlap_ratio(const Bigrams& a, const Bigrams& b) {
    if (b.empty()) return 0.0;
    std::size_t inter = 0;
    for (const auto g : a) {
        if (b.contains(g)) ++inter;
    }
    return static_cast<double>(inter) / static_cast<double>(b.size());
}

}   // namespace

DeliberationDriver::DeliberationDriver(const domain::PrincipalId persona, gateway::Gateway& gw,
                                       std::vector<std::string> reserve, const DeliberationConfig cfg)
    : persona_(persona), gw_(gw), reserve_(std::move(reserve)), cfg_(cfg) {}

TickOutcome DeliberationDriver::degrade(const DeliberationConfig& face) {
    TickOutcome oc;
    if (reserve_idx_ < reserve_.size()) {
        oc.speak = true;
        oc.fallback = true;
        oc.model = "reserve";
        oc.text = reserve_[reserve_idx_++];
        energy_ = std::max(0.0f, energy_ - 0.2f);
        streak_ += 1.0f;
        cooldown_ = face.score.hard_cooldown;
        return oc;
    }
    oc.silence_noted = true;
    return oc;
}

// ── 决策前置（一）：构造运行面 view + 状态推进 + 感知估分 + cheap 闸 ──
// false = 本拍不装配板（oc 已填降级/沉默）；true = 需装配并调网关。
// 世界键 = canon 的内容 ID（09 §2：世界 = 同 canon 会话族）。
// 三个语义后果，都是设计意图而非副作用：
//   ① 同 canon 的不同会话共享世界预算（"会话族"的字面含义）；
//   ② 切换 canon 即换世界 → 预算周期重置（改世界观不是改一句话）；
//   ③ 空 canon = 无世界 → nil 旁路（不把"没写世界观"的会话全算成一个世界）。
// 缓存只为省 SHA-256：canon 是冻结内容，不变就不重算。
ContentId DeliberationDriver::world_ref_of(const TickContext& ctx) {
    if (!cfg_.world_ref.is_nil()) return cfg_.world_ref;
    if (ctx.session == nullptr || ctx.session->canon.empty()) return {};
    if (ctx.session->canon != canon_seen_) {
        canon_seen_ = ctx.session->canon;
        world_seen_ = sha256(std::as_bytes(
            std::span<const char>(canon_seen_.data(), canon_seen_.size())));
    }
    return world_seen_;
}

// 08 §1：生效配置的行为面映射（字段台账——每行一个 Values 字段）：
//   tau_base       → face.score.tau_base
//   max_decisions  → face.score.max_decisions
//   hard_cooldown  → face.score.hard_cooldown
//   sat_gain       → face.sat_gain
//   recall_topk    → face.recall_limit
//   weights        → face.weights（同类型别名）
//   budgets        → face.budgets.share（地板/上限由 assemble_board 的
//                     clamp_budgets 统一裁决，此处不重复校验）
//   log_level      → 无（进程全局，不属行为面）
void apply_effective_values(const config::Values& v, DeliberationConfig& face) {
    face.score.tau_base = v.tau_base;
    face.score.max_decisions = v.max_decisions;
    face.score.hard_cooldown = v.hard_cooldown;
    face.sat_gain = v.sat_gain;
    face.recall_limit = v.recall_topk;
    face.weights = v.weights;
    face.budgets.share = v.budgets;
}

bool DeliberationDriver::evaluate(const TickContext& ctx, DeliberationConfig& face,
                                  TickOutcome& oc, Features& f) {
    // 运行面（E2.4 单源）
    face = cfg_;
    face.score.activity_ema = activity_ema_;
    // 世界键：canon 派生（09 §2：世界 = 同 canon 会话族）。
    // 不派生的话 face.world_ref 恒 nil → 世界维预算**永远旁路**，配置了也不生效，
    // 而配额读面会显示"满额"——又一个"配了不接线"的断点。显式注入优先（测试/直连）。
    if (face.world_ref.is_nil()) face.world_ref = world_ref_of(ctx);
    if (cfg_.effective != nullptr) {
        apply_effective_values(cfg_.effective->values, face);
        oc.config_id = cfg_.effective->content_id;
    }

    // 每拍状态推进 + 饱和度闭环
    energy_ = std::min(1.0f, energy_ + 0.05f);
    if (cooldown_ > 0) --cooldown_;
    float sat = gw_.saturation();
    if (face.quota_ledger != nullptr) {
        sat = std::max(sat, face.quota_ledger->world_pressure(ctx.now_ms, persona_.key(),
                                                              face.world_ref.key()));
    }
    sat = std::clamp(sat, 0.0f, 1.0f);
    oc.tau = speak_threshold(face.score) + face.sat_gain * sat;

    // 感知特征
    const auto* p = ctx.registry != nullptr ? ctx.registry->persona(persona_) : nullptr;
    const auto name = p != nullptr ? std::string_view(p->head().name) : std::string_view{};
    for (const auto& msg : ctx.new_messages) {
        if (!name.empty() && msg.text.find(name) != std::string::npos) f.mention = 1.0f;
        const bool from_user =
            ctx.session != nullptr && msg.actor == ctx.session->owner;
        f.urgency = std::max(f.urgency, from_user ? 1.0f : 0.4f);
    }
    constexpr float kRelation = 0.5f;
    constexpr float kReciprocity = 0.5f;
    {
        Bigrams canon_bigrams;
        if (ctx.session != nullptr) canon_bigrams = bigrams_of(ctx.session->canon);
        Bigrams window_bigrams;
        for (const auto& msg : ctx.window) {
            const auto bg = bigrams_of(msg.text);
            window_bigrams.insert(bg.begin(), bg.end());
            f.topic = static_cast<float>(std::max(static_cast<double>(f.topic),
                                                  overlap_ratio(canon_bigrams, bg)));
        }
        if (!ctx.new_messages.empty()) {
            Bigrams news;
            for (const auto& msg : ctx.new_messages) {
                const auto bg = bigrams_of(msg.text);
                news.insert(bg.begin(), bg.end());
            }
            f.novelty = static_cast<float>(1.0 - jaccard(news, window_bigrams));
        }
    }

    const float att = attention_of(face.weights, face.score, ctx.stream_key, ctx.tick, 0,
                                   f.mention, static_cast<float>(f.topic), kRelation,
                                   kReciprocity, static_cast<float>(f.novelty), f.urgency,
                                   energy_, streak_);
    oc.attention = att;

    // P33 cheap：被@必过；预算紧时抬高门槛；失败回退纯数值
    const bool cheap_ok = cheap_gate(f.mention, att, oc.tau, sat);
    if (att >= oc.tau && cooldown_ == 0 && !cheap_ok) {
        oc = degrade(face);
        return false;
    }
    if (att < oc.tau || cooldown_ != 0) {
        const float scores[1] = {att};
        const float mentioned[1] = {f.mention};
        oc.silence_noted = !collect_silences(ctx.stream_key, ctx.tick, scores, mentioned, oc.tau)
                                .empty();
        return false;
    }
    return true;
}

// ── 召回入参：只在会话 loop 读，不触发召回本身 ──────────────────────
std::optional<DeliberationDriver::RecallInputs> DeliberationDriver::recall_inputs(
    const TickContext& ctx, const DeliberationConfig& face) const {
    if (face.memory == nullptr || ctx.session == nullptr || ctx.window.empty()) return std::nullopt;
    std::vector<domain::PrincipalId> members;
    members.reserve(ctx.session->members.size());
    for (const auto& m : ctx.session->members) members.push_back(m.principal);
    if (members.empty()) return std::nullopt;
    auto view = face.memory->view();
    if (view == nullptr) return std::nullopt;

    RecallInputs in;
    in.view = std::move(view);
    if (face.relation_source) in.relation = face.relation_source();
    in.persona = persona_;
    in.members = std::move(members);
    // query 取最后一个新消息；无新消息则取窗尾（与内联路径逐字一致）
    in.query = ctx.new_messages.empty() ? ctx.window.back().text : ctx.new_messages.back().text;
    in.at_seq = ctx.window.back().seq;
    in.limit = face.recall_limit;
    return in;
}

// ── 纯函数召回：只读不可变 View + 值语义入参 → 可安全跨线程 ─────────
std::vector<memory::Recalled> DeliberationDriver::run_recall(const RecallInputs& in) {
    std::vector<memory::Recalled> hits;
    if (in.view == nullptr) return hits;
    if (in.relation != nullptr) {
        // 关系路命中只豁免相关性闸（与标签同构的零重合保底），不改五信号融合。
        // proposer 捕获 index 的 this——shared_ptr 在 RecallInputs 里活过整次召回。
        const auto proposer = in.relation->proposer();
        in.view->recall(in.persona, in.members, in.query, in.at_seq, in.limit, hits, &proposer);
    } else {
        in.view->recall(in.persona, in.members, in.query, in.at_seq, in.limit, hits);
    }
    return hits;
}

// ── 决策前置（二）：板装配 + req 构造（召回结果由调用方给）────────────
std::optional<gateway::CompletionRequest> DeliberationDriver::assemble(
    const TickContext& ctx, const DeliberationConfig& face,
    std::vector<memory::Recalled>& hits, std::vector<uint64_t>& cited_seqs) {
    const auto* p = ctx.registry != nullptr ? ctx.registry->persona(persona_) : nullptr;
    const auto name = p != nullptr ? std::string_view(p->head().name) : std::string_view{};

    // 装配提示板
    SlotInput in;
    if (p != nullptr) {
        const auto& head = p->head();
        in.identity = "名字：" + head.name + "\n锚点：" + head.core_anchor +
                      (head.description.empty() ? "" : "\n描述：" + head.description);
    }
    if (ctx.session != nullptr) in.canon = ctx.session->canon;
    in.state = "精力：" + std::to_string(static_cast<int>(energy_ * 100.0f)) + "%";
    for (const auto& msg :
         ctx.window | std::views::drop(std::max<std::ptrdiff_t>(
                          0, static_cast<std::ptrdiff_t>(ctx.window.size()) -
                                 static_cast<std::ptrdiff_t>(face.window_size)))) {
        in.recent.push_back(msg.text);
    }
    in.output = "以「" + std::string{name.empty() ? "角色" : name} +
                "」的口吻，输出一句符合场景的中文短句；只输出台词本身。";
    // Skills 槽（P17）：只喂**完整快照**的模型可见视图（过滤 model_invocable=false
    // 与 ToolRestriction）。目录不完整 → 整槽缺席：宁可没有清单，也不给半截清单。
    if (face.skill_catalog != nullptr) {
        const auto& snap = face.skill_catalog->cached();
        if (snap.complete) {
            for (const auto& k : skill::Catalog::model_view(snap)) {
                std::string line = k.name;
                if (!k.description.empty()) line += "：" + k.description;
                if (!k.when_to_use.empty()) line += "（" + k.when_to_use + "）";
                in.skills.emplace_back(1u, std::move(line));
            }
        }
    }
    // 召回结果由调用方给：同步路径内联算，异步路径来自计算池（结果同一份语义）。
    for (auto& h : hits) {
        in.memory.emplace_back(static_cast<float>(h.importance), std::move(h.content));
        cited_seqs.insert(cited_seqs.end(), h.source_seqs.begin(), h.source_seqs.end());
    }
    const auto board = assemble_board(face.context_tokens, in, {}, face.budgets);
    last_manifest_ = board.manifest;
    record_prepared(ctx, board);   // P08：模型可见即已记录（提交网关之前，shadow 层）

    gateway::CompletionRequest req;
    const auto rt = face.runtime_source ? face.runtime_source() : config::Runtime{};
    req.priority = gateway::Priority::P2_Ambient;
    req.prompt = render_prompt(board);
    req.max_tokens = rt.max_tokens;
    req.deadline_ms = ctx.now_ms + rt.deadline_ms;
    req.trace = ctx.tick;
    req.actor = persona_;
    req.on_behalf_of = ctx.session != nullptr ? ctx.session->owner : domain::PrincipalId{};
    req.world_ref = face.world_ref;
    return req;
}

// ── P08：模型可见即已记录 ────────────────────────────────────────────
void DeliberationDriver::record_prepared(const TickContext& ctx, const Assembled& board) {
    if (!ctx.record_shadow) return;   // 未接线（测试座/自管）：行为不变
    const auto prompt = render_prompt(board);
    const auto digest = sha256(std::span<const std::byte>(
        reinterpret_cast<const std::byte*>(prompt.data()), prompt.size()));
    codec::Encoder p;
    p.u64(ctx.tick);
    p.content(digest.bytes);   // 板字节摘要：同 seq 重放必须同摘要
    for (std::size_t i = 0; i < kSlotCount; ++i) {
        p.u32(static_cast<uint32_t>(board.manifest.used[i]));
    }
    for (std::size_t i = 0; i < kSlotCount; ++i) {
        p.u8(board.manifest.truncated[i] ? 1 : 0);
    }
    p.u32(static_cast<uint32_t>(board.manifest.total));
    p.u32(static_cast<uint32_t>(board.manifest.budget));
    ctx.record_shadow("decision.prepared", std::move(p).take());
}

// ── 决策后置：网关应答应用 + 状态推进 + trace + EMA ───────────────────
void DeliberationDriver::finish(const TickContext& ctx, const DeliberationConfig& face,
                                const std::optional<gateway::Completion>& rep, TickOutcome& oc,
                                const Features& f, std::vector<uint64_t> cited_seqs,
                                const bool gateway_engaged) {
    if (rep && rep->ok) {
        oc.speak = true;
        oc.text = rep->text;
        // P15/P17：回文过工具闸（宿主未接 / 目录未就绪 / 声明空 = 不裁决）。
        // oc.text 保存完整回文（message.appended 逐字节不变——工具调用本就
        // 写在围栏块里，是消息的一部分；闸只决定哪些调用可入命令队列）。
        if (tool_host_ != nullptr && tool_host_->tools_ready() && tool_host_->has_decls()) {
            tool::ToolGate gate = tool_host_->begin_turn();
            gate.feed(rep->text);
            auto gr = gate.finish_turn();
            oc.tool_calls = std::move(gr.accepted);
            oc.tool_dropped = std::move(gr.dropped);
        }
        oc.model = rep->provider;
        oc.tokens_in = rep->tokens_in;
        oc.tokens_out = rep->tokens_out;
        energy_ = std::max(0.0f, energy_ - 0.2f);
        streak_ += 1.0f;
        cooldown_ = face.score.hard_cooldown;
    } else if (gateway_engaged && !oc.cancelled) {
        oc = degrade(face);   // 网关失败/拒绝 → 阶梯（取消/未 engaged 不伪造降级）
    }
    // P19：五态归因先落到 outcome（degrade 会重置 oc，所以必须在降级之后填）——
    // 失败原因与"换了几个号"是 explain 的原料，不是日志专用信息。
    if (rep.has_value()) {
        oc.error_class = rep->error_class;
        oc.error_type = rep->error_type;
        oc.switch_count = rep->switch_count;
        // BYOM / 网关来源归因随五态一起落 outcome（degrade 重置后填，避免丢失）。
        // 失败应答也有 request_ref / remote——"这条失败是谁的路径"同样要可解释。
        oc.request_ref = rep->request_ref;
        oc.remote = rep->remote;
        oc.credential_id = rep->credential_id;
    } else if (gateway_engaged && !oc.cancelled) {
        // 受理即被拒（配额/池冷却/车道满）：没有适配器结果，但"为什么没走通"必须明确，
        // 否则 explain 会把拒绝显示成沉默。
        oc.error_class = gateway::ErrorClass::Other;
        oc.error_type = "gateway_rejected";
    }
    if (oc.speak || oc.silence_noted || oc.cancelled) {
        DecisionTrace t;
        t.tick = ctx.tick;
        t.attention = oc.attention;
        t.tau = oc.tau;
        t.mention = f.mention;
        t.topic = static_cast<float>(f.topic);
        t.novelty = static_cast<float>(f.novelty);
        t.urgency = f.urgency;
        t.speak = oc.speak;
        t.fallback = oc.fallback;
        t.silence_noted = oc.silence_noted;
        t.model = oc.model;
        t.tokens_in = oc.tokens_in;
        t.tokens_out = oc.tokens_out;
        t.manifest = last_manifest_;
        t.cited_seqs = std::move(cited_seqs);
        t.config_id = oc.config_id;
        t.world_ref = face.world_ref;
        t.error_class = oc.error_class;
        t.error_type = oc.error_type;
        t.switch_count = oc.switch_count;
        last_trace_ = std::move(t);
    }
    activity_ema_ = 0.9f * activity_ema_ + 0.1f * (oc.speak ? 1.0f : 0.0f);
}

TickOutcome DeliberationDriver::on_tick(const TickContext& ctx) {
    TickOutcome oc;
    DeliberationConfig face;
    std::vector<uint64_t> cited;
    Features f;
    std::optional<gateway::CompletionRequest> req;
    if (evaluate(ctx, face, oc, f)) {
        // 同步通路：召回内联（无计算池时就是这条路径，语义与旧 prepare 逐字一致）
        std::vector<memory::Recalled> hits;
        if (const auto ri = recall_inputs(ctx, face); ri.has_value()) hits = run_recall(*ri);
        req = assemble(ctx, face, hits, cited);
    }
    const bool engaged = req.has_value();
    std::optional<gateway::Completion> rep;
    if (req.has_value()) {
        if (const auto ref = gw_.submit(std::move(*req), ctx.now_ms); ref != 0) {
            rep = gw_.pump(ctx.now_ms);
        }
    }
    finish(ctx, face, rep, oc, f, std::move(cited), engaged);
    return oc;
}

boost::asio::awaitable<TickOutcome> DeliberationDriver::async_tick(const TickContext& ctx) {
    // 未绑定网关域执行器：回退同步通路（测试座 / 未接线形态）
    if (gw_exec_ == boost::asio::any_io_executor{}) co_return on_tick(ctx);

    TickOutcome oc;
    DeliberationConfig face;
    std::vector<uint64_t> cited;
    Features f;
    std::optional<gateway::CompletionRequest> req;
    if (evaluate(ctx, face, oc, f)) {
        std::vector<memory::Recalled> hits;
        if (const auto ri = recall_inputs(ctx, face); ri.has_value()) {
            if (compute_ != nullptr) {
                // 召回是纯函数 + 不可变 View → 投计算池，会话 loop 在
                // 召回期间可服务其他会话；池满时 await_compute 内联回退（有界降级）。
                RecallInputs in = *ri;
                hits = co_await exec::await_compute(
                    *compute_, [in = std::move(in)] { return run_recall(in); });
            } else {
                hits = run_recall(*ri);
            }
        }
        req = assemble(ctx, face, hits, cited);
    }
    const bool engaged = req.has_value();
    std::optional<gateway::Completion> rep;
    if (req.has_value()) {
        // E3.2：submit/pump 在网关 loop 执行，会话 loop 只 co_await（B2）。
        // 受理 + 驱动合并为**一次**往返（async_submit 后再单独驱动会
        // async_pump，两次 drive = 两个 channel + 两个协程帧 + 两份 std::function
        // 分配，而"提交后立刻驱动"本就是同一个原子动作）。
        // deadline 兜底等待上界（8s，GatewayAsync::drive 的 steady_timer 竞速）；
        // P12 取消标志在完成后检查——不伪造 speak。
        // 到期/取消/拒绝都走同一收口：oc.cancelled=true，绝不伪造完成或静默丢弃。
        constexpr auto kGatewayWait = std::chrono::milliseconds{8000};
        auto trip = co_await gateway::GatewayAsync::async_submit_pump(
            gw_exec_, gw_, std::move(*req), ctx.now_ms, kGatewayWait);
        bool cancelled = static_cast<bool>(trip.ec);
        if (!cancelled && !trip.rejected) rep = std::move(trip.result);
        // P12：断连/pause 期间发出的取消 → 丢弃应答，不伪造完成
        if (cancel_requested_.load(std::memory_order_acquire)) cancelled = true;
        if (cancelled) {
            rep.reset();
            oc.cancelled = true;
        }
        cancel_requested_.store(false, std::memory_order_relaxed);   // 下一拍复位
    }
    finish(ctx, face, rep, oc, f, std::move(cited), engaged);
    co_return oc;
}

void DeliberationDriver::cancel_inflight() {
    cancel_requested_.store(true, std::memory_order_release);
}

void DeliberationDriver::reset_for_rollback() {
    // 评分状态退回起点（与"首次经过该时间点"同构）：精力/连击/冷却/活跃 EMA/储备游标
    energy_ = 1.0f;
    streak_ = 0.0f;
    cooldown_ = 0;
    activity_ema_ = 0.0f;
    reserve_idx_ = 0;
    // 残留归因必须清掉：回滚后这些决策已不在有效时间线上，继续报告就是编造
    last_manifest_ = BoardManifest{};
    last_trace_.reset();
    cancel_requested_.store(false, std::memory_order_release);
    OLY_LOG_DEBUG(session, "session driver rollback_reset persona={}", persona_.str());
}

}   // namespace oly::session
