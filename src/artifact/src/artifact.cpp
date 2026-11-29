#include "oly/artifact/artifact.hpp"

#include "oly/codec/codec.hpp"
#include "oly/core/hash.hpp"

#include <algorithm>
#include <array>
#include <charconv>

namespace oly::artifact {
namespace {

constexpr std::size_t kHistoryCap = 64;   // 制品库滚动窗（备份里保留更久）

bool id_less(const ContentId& a, const ContentId& b) noexcept {
    return a.bytes < b.bytes;
}

}   // namespace

std::optional<Version> parse_version(const std::string_view text) {
    // 严格 "major.minor.patch"：多段/缺段/带后缀一律 nullopt（不猜语义）
    std::array<uint32_t, 3> parts{};
    std::size_t begin = 0;
    for (std::size_t i = 0; i < 3; ++i) {
        const auto dot = text.find('.', begin);
        const auto end = (i == 2) ? text.size() : dot;
        if (i < 2 && dot == std::string_view::npos) return std::nullopt;
        const auto piece = text.substr(begin, end - begin);
        if (piece.empty()) return std::nullopt;
        uint32_t v = 0;
        const auto [ptr, ec] = std::from_chars(piece.data(), piece.data() + piece.size(), v);
        if (ec != std::errc{} || ptr != piece.data() + piece.size()) return std::nullopt;
        if (v > 0xFFFF) return std::nullopt;
        parts[i] = v;
        begin = end + 1;
    }
    if (begin != text.size() + 1) return std::nullopt;   // 还有第四段
    return Version{static_cast<uint16_t>(parts[0]), static_cast<uint16_t>(parts[1]),
                   static_cast<uint16_t>(parts[2])};
}

std::string to_string(const Version& v) {
    return std::to_string(v.major) + "." + std::to_string(v.minor) + "." +
           std::to_string(v.patch);
}

const char* kind_name(const ArtifactKind k) {
    switch (k) {
        case ArtifactKind::Tool: return "tool";
        case ArtifactKind::Hook: return "hook";
        case ArtifactKind::Llm: return "llm";
        case ArtifactKind::Skill: return "skill";
        case ArtifactKind::Render: return "render";
    }
    return "unknown";
}

const char* state_name(const ReloadState s) {
    switch (s) {
        case ReloadState::Idle: return "idle";
        case ReloadState::Prepare: return "prepare";
        case ReloadState::Drain: return "drain";
        case ReloadState::Swap: return "swap";
        case ReloadState::Verify: return "verify";
        case ReloadState::Commit: return "commit";
    }
    return "unknown";
}

const char* reload_error_name(const ReloadError e) {
    switch (e) {
        case ReloadError::None: return "none";
        case ReloadError::Disabled: return "artifact:disabled";
        case ReloadError::ReplayLocked: return "artifact:replay-locked";
        case ReloadError::RateLimited: return "artifact:rate-limited";
        case ReloadError::BadSet: return "artifact:bad-set";
        case ReloadError::InFlight: return "artifact:in-flight";
        case ReloadError::NotPrepared: return "artifact:not-prepared";
        case ReloadError::VerifyFailed: return "artifact:verify-failed";
    }
    return "artifact:unknown";
}

const Artifact* ArtifactSet::find(const ArtifactKind kind, const ContentId& id) const noexcept {
    for (const auto& a : items) {
        if (a.kind == kind && a.id == id) return &a;
    }
    return nullptr;
}

ContentId compute_set_hash(ArtifactSet& set) {
    // 先排序：同集合不同构造顺序必须同哈希（否则重放对不上账）
    std::sort(set.items.begin(), set.items.end(), [](const Artifact& a, const Artifact& b) {
        if (a.kind != b.kind) return a.kind < b.kind;
        return id_less(a.id, b.id);
    });
    codec::Encoder e;
    e.u32(static_cast<uint32_t>(set.items.size()));
    for (const auto& a : set.items) {
        e.u8(static_cast<uint8_t>(a.kind));
        e.content(a.id.bytes);
        e.u16(a.version.major);
        e.u16(a.version.minor);
        e.u16(a.version.patch);
        e.u16(a.compat.major);
        e.u16(a.compat.min_minor);
        e.u32(static_cast<uint32_t>(a.deps.size()));
        for (const auto& d : a.deps) e.content(d.bytes);
        e.text(a.signature);
    }
    set.hash = sha256(e.span());
    return set.hash;
}

ArtifactHost::ArtifactHost(ArtifactSet initial, const bool enabled) : enabled_(enabled) {
    if (!initial.items.empty()) {
        (void)compute_set_hash(initial);
        history_.push_back(std::make_shared<const ArtifactSet>(initial));
        set_.store(history_.back(), std::memory_order_release);
    } else {
        // 空集也发一个稳定哈希：decision.recorded 总要有一个"当时用了什么制品"的值
        (void)compute_set_hash(initial);
        history_.push_back(std::make_shared<const ArtifactSet>(initial));
        set_.store(history_.back(), std::memory_order_release);
    }
}

Result<std::shared_ptr<const ArtifactSet>> ArtifactHost::require(const ContentId& set_hash) const {
    for (auto it = history_.rbegin(); it != history_.rend(); ++it) {
        if ((*it)->hash == set_hash) return *it;
    }
    // 显式失败：不存在的制品**不许**退回当前版本——那等于用新代码解释旧历史
    return unexpected(err("artifact:missing", "artifact set not in library"));
}

bool ArtifactHost::validate(const ArtifactSet& set) const {
    for (const auto& a : set.items) {
        if (a.signature.empty()) return false;              // 未签 = 不可发布
        if (!a.compat.accepts(a.version)) return false;     // 自己声明的范围都不收自己
        for (const auto& d : a.deps) {
            bool found = false;
            for (const auto& other : set.items) {
                if (other.id == d) {
                    found = true;
                    break;
                }
            }
            if (!found) return false;                       // 依赖必须在同一 set 里
        }
    }
    // 同 (kind,id) 不允许两份（遮蔽规则属于 P17 技能目录，不属于制品集）
    for (std::size_t i = 0; i < set.items.size(); ++i) {
        for (std::size_t j = i + 1; j < set.items.size(); ++j) {
            if (set.items[i].kind == set.items[j].kind && set.items[i].id == set.items[j].id) {
                return false;
            }
        }
    }
    return true;
}

ReloadError ArtifactHost::prepare(const std::string& scope, ArtifactSet next,
                                  const uint64_t now_ms) {
    if (!enabled()) return ReloadError::Disabled;
    if (replaying()) return ReloadError::ReplayLocked;   // 回放中途不换代码
    if (state_ != ReloadState::Idle) return ReloadError::NotPrepared;
    if (min_interval_ms_ != 0 && committed_once_ && now_ms >= last_commit_ms_ &&
        now_ms - last_commit_ms_ < min_interval_ms_) {
        return ReloadError::RateLimited;
    }
    if (!validate(next)) return ReloadError::BadSet;
    (void)compute_set_hash(next);
    pending_ = std::make_shared<const ArtifactSet>(std::move(next));
    scope_ = scope;
    started_ms_ = now_ms;
    state_ = ReloadState::Prepare;
    return ReloadError::None;
}

ReloadError ArtifactHost::drain(const std::size_t in_flight) {
    if (state_ != ReloadState::Prepare) return ReloadError::NotPrepared;
    // 在途请求还没走完 → 不许换：否则同一请求前半段旧制品、后半段新制品
    if (in_flight != 0) return ReloadError::InFlight;
    state_ = ReloadState::Drain;
    return ReloadError::None;
}

ReloadError ArtifactHost::swap() {
    if (state_ != ReloadState::Drain) return ReloadError::NotPrepared;
    previous_ = current();
    set_.store(pending_, std::memory_order_release);
    state_ = ReloadState::Swap;
    return ReloadError::None;
}

ReloadError ArtifactHost::verify(const bool healthy) {
    if (state_ != ReloadState::Swap) return ReloadError::NotPrepared;
    if (healthy) {
        state_ = ReloadState::Verify;
        return ReloadError::None;
    }
    // 坏制品自动回滚：换回旧指针是 O(1)，<1s 是宽松上界（这里实测是常数时间）
    set_.store(previous_, std::memory_order_release);
    pending_.reset();
    previous_.reset();
    state_ = ReloadState::Idle;
    ++rollbacks_;
    return ReloadError::VerifyFailed;
}

std::optional<Activation> ArtifactHost::commit(const uint64_t at_seq) {
    if (state_ != ReloadState::Verify) return std::nullopt;
    const auto live = current();
    if (live != nullptr) {
        history_.push_back(live);
        if (history_.size() > kHistoryCap) history_.erase(history_.begin());
    }
    Activation act;
    act.kind = (live != nullptr && !live->items.empty()) ? live->items.front().kind
                                                         : ArtifactKind::Tool;
    act.artifact_set_hash = live == nullptr ? ContentId{} : live->hash;
    act.scope = scope_;
    act.strategy = "drain-swap-verify";
    act.at_seq = at_seq;
    last_commit_ms_ = started_ms_;
    committed_once_ = true;
    pending_.reset();
    previous_.reset();
    scope_.clear();
    state_ = ReloadState::Idle;
    return act;
}

ReloadError ArtifactHost::abort() {
    if (state_ == ReloadState::Idle) return ReloadError::NotPrepared;
    const bool swapped = state_ == ReloadState::Swap || state_ == ReloadState::Verify;
    if (swapped) {
        set_.store(previous_, std::memory_order_release);
        ++rollbacks_;
    }
    pending_.reset();
    previous_.reset();
    scope_.clear();
    state_ = ReloadState::Idle;
    return ReloadError::None;
}

}   // namespace oly::artifact
