#include "oly/tool/tool_gate.hpp"

#include "oly/log/log.hpp"

#include <boost/json.hpp>
#include <boost/system/error_code.hpp>

#include <algorithm>
#include <string>
#include <vector>

namespace oly::tool {
namespace {

namespace json = boost::json;

// 规范化 JSON（键序稳定）：只重排 object 键，其余交给序列化器。
// 规范化是缓存键与去重键的前提——同一调用换个键序不该被当成新调用。
void canon_into(const json::value& v, std::string& out) {
    switch (v.kind()) {
        case json::kind::object: {
            const auto& o = v.get_object();
            std::vector<std::string_view> keys;
            keys.reserve(o.size());
            for (const auto& kv : o) keys.push_back(kv.key());
            std::sort(keys.begin(), keys.end());
            out += '{';
            bool first = true;
            for (const auto k : keys) {
                if (!first) out += ',';
                first = false;
                out += json::serialize(json::value(k));
                out += ':';
                canon_into(o.at(k), out);
            }
            out += '}';
            return;
        }
        case json::kind::array: {
            out += '[';
            bool first = true;
            for (const auto& e : v.get_array()) {
                if (!first) out += ',';
                first = false;
                canon_into(e, out);
            }
            out += ']';
            return;
        }
        default:
            out += json::serialize(v);
            return;
    }
}

std::string_view trim(const std::string_view s) {
    std::size_t b = 0, e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r')) ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r')) --e;
    return s.substr(b, e - b);
}

constexpr std::string_view kFence = "```";

}   // namespace

std::string_view drop_reason_name(const DropReason r) noexcept {
    switch (r) {
        case DropReason::None: return "none";
        case DropReason::Undeclared: return "undeclared";
        case DropReason::BadFormat: return "bad_format";
        case DropReason::Duplicate: return "duplicate";
        case DropReason::Incomplete: return "incomplete";
        case DropReason::CacheBypass: return "cache_bypass";
    }
    return "unknown";
}

std::string_view invalidate_reason_name(const InvalidateReason r) noexcept {
    switch (r) {
        case InvalidateReason::CanonSwitch: return "canon_switch";
        case InvalidateReason::CardVersion: return "card_version";
        case InvalidateReason::MemoryReviewed: return "memory_reviewed";
        case InvalidateReason::Rollback: return "rollback";
        case InvalidateReason::ToolUpgrade: return "tool_upgrade";
        case InvalidateReason::Manual: return "manual";
        case InvalidateReason::Count: break;
    }
    return "unknown";
}

ToolGate::ToolGate(std::vector<ToolDecl> decls) : decls_(std::move(decls)) {}

const ToolDecl* ToolGate::lookup(const std::string_view name) const noexcept {
    for (const auto& d : decls_) {
        if (d.name == name) return &d;
    }
    return nullptr;
}

void ToolGate::feed(const std::string_view chunk) {
    buf_.append(chunk);
    scan();
}

void ToolGate::scan() {
    for (;;) {
        const auto open = buf_.find(kFence, scan_pos_);
        if (open == std::string::npos) {
            // 没有围栏（或只剩被切开的半个标记）：保留末尾 2 字节，其余不再回看
            scan_pos_ = buf_.size() > 2 ? buf_.size() - 2 : 0;
            return;
        }
        const auto lang_end = buf_.find('\n', open + kFence.size());
        if (lang_end == std::string::npos) {
            scan_pos_ = open;   // 语言标记还没收完
            return;
        }
        const auto lang = trim(std::string_view{buf_}.substr(open + kFence.size(),
                                                            lang_end - (open + kFence.size())));
        const auto close = buf_.find(kFence, lang_end + 1);
        if (close == std::string::npos) {
            scan_pos_ = open;   // 等闭合（tool 块未闭合的判定在 finish_turn）
            return;
        }
        if (lang == "tool") {
            on_block(std::string_view{buf_}.substr(lang_end + 1, close - (lang_end + 1)));
        }
        // 非 tool 围栏 = 正文（逃生口）：整块跳过，内容永不裁决
        scan_pos_ = close + kFence.size();
        // 收缩已消费前缀，避免长回合里 buf_ 无限增长
        if (scan_pos_ >= 4096) {
            buf_.erase(0, scan_pos_);
            scan_pos_ = 0;
        }
    }
}

void ToolGate::on_block(const std::string_view body) {
    ++seen_blocks_;
    boost::system::error_code ec;
    auto v = json::parse(body, ec);
    if (ec || !v.is_object()) {
        dropped_.push_back({{}, DropReason::BadFormat});
        OLY_LOG_DEBUG(tool, "tool gate drop reason=bad_format bytes={}", body.size());
        return;
    }
    const auto& obj = v.get_object();
    const auto* name = obj.if_contains("name");
    if (name == nullptr || !name->is_string() || name->get_string().empty()) {
        dropped_.push_back({{}, DropReason::BadFormat});
        return;
    }
    ToolCall call;
    call.name = std::string{name->get_string()};
    if (const auto* args = obj.if_contains("args")) {
        canon_into(*args, call.args_json);
    } else {
        call.args_json = "{}";
    }

    // ① 声明闸：没声明过的工具名一律拒绝（不"猜"别名，不做模糊匹配）
    if (lookup(call.name) == nullptr) {
        dropped_.push_back({std::move(call), DropReason::Undeclared});
        OLY_LOG_DEBUG(tool, "tool gate drop reason=undeclared n_decls={}", decls_.size());
        return;
    }

    // ③ 重复闸：连续相同（名 + 规范化参数）第 3 次起丢弃并升级提示。
    // 连续 = 中间隔了别的调用就重新计数（偶发重试是正常行为，刷屏才要治）。
    const std::string key = call.name + '\x1f' + call.args_json;
    if (key == last_key_) {
        ++repeat_;
    } else {
        last_key_ = key;
        repeat_ = 1;
    }
    if (repeat_ >= 3) {
        escalate_ = true;
        dropped_.push_back({std::move(call), DropReason::Duplicate});
        OLY_LOG_DEBUG(tool, "tool gate drop reason=duplicate repeat={}", repeat_);
        return;
    }
    accepted_.push_back(std::move(call));
}

GateResult ToolGate::finish_turn() {
    if (!finished_) {
        finished_ = true;
        // 未闭合的 tool 块：轮末仍未闭合 = 残缺调用，判 Incomplete（不猜内容）
        const auto open = buf_.find(kFence, scan_pos_);
        if (open != std::string::npos) {
            const auto lang_end = buf_.find('\n', open + kFence.size());
            if (lang_end != std::string::npos) {
                const auto lang = trim(std::string_view{buf_}.substr(
                    open + kFence.size(), lang_end - (open + kFence.size())));
                if (lang == "tool" && buf_.find(kFence, lang_end + 1) == std::string::npos) {
                    dropped_.push_back({{}, DropReason::Incomplete});
                }
            } else if (std::string_view{buf_}.substr(open).starts_with("```tool")) {
                dropped_.push_back({{}, DropReason::Incomplete});
            }
        }
    }
    GateResult r;
    r.accepted = accepted_;
    r.dropped = dropped_;
    // 轮末闸：没有待执行调用 = 纯文本合法结束（不存在 "done" 伪工具）
    r.finished = accepted_.empty();
    r.escalate = escalate_;
    return r;
}

// ── P27 只读缓存 ───────────────────────────────────────────────────────
ToolCache::ToolCache(const std::size_t capacity, const uint64_t ttl_ms)
    : capacity_(capacity == 0 ? 1 : capacity), ttl_ms_(ttl_ms) {}

void ToolCache::configure(const std::size_t capacity, const uint64_t ttl_ms) {
    std::lock_guard lk(mu_);
    capacity_ = capacity == 0 ? 1 : capacity;
    ttl_ms_ = ttl_ms;
    // 缩容立即生效（最久未用先走），不等待自然淘汰
    while (map_.size() > capacity_) {
        map_.erase(order_.back());
        order_.pop_back();
        ++stats_.evictions;
    }
}

std::optional<CacheEntry> ToolCache::get(const CacheKey& key, const uint64_t now_ms) {
    std::lock_guard lk(mu_);
    if (!enabled_) {
        ++stats_.misses;   // 关闭态也计数：开关的效果必须可观测
        return std::nullopt;
    }
    const auto it = map_.find(key);
    if (it == map_.end()) {
        ++stats_.misses;
        return std::nullopt;
    }
    if (ttl_ms_ != 0 && now_ms > it->second.entry.stored_ms &&
        now_ms - it->second.entry.stored_ms > ttl_ms_) {
        ++stats_.expired;
        ++stats_.misses;
        order_.erase(it->second.order);
        map_.erase(it);
        return std::nullopt;
    }
    ++stats_.hits;
    order_.splice(order_.begin(), order_, it->second.order);   // LRU：提到队首
    return it->second.entry;
}

void ToolCache::put(const CacheKey& key, CacheEntry entry, const uint64_t now_ms) {
    std::lock_guard lk(mu_);
    if (!enabled_) return;
    if (entry.stored_ms == 0) entry.stored_ms = now_ms;
    const auto it = map_.find(key);
    if (it != map_.end()) {
        it->second.entry = std::move(entry);
        order_.splice(order_.begin(), order_, it->second.order);
        ++stats_.stores;
        return;
    }
    // 容量满 → 淘汰最久未用（队尾）
    if (map_.size() >= capacity_) {
        const auto& victim = order_.back();
        map_.erase(victim);
        order_.pop_back();
        ++stats_.evictions;
    }
    order_.push_front(key);
    map_.emplace(key, Slot{std::move(entry), order_.begin()});
    ++stats_.stores;
}

void ToolCache::erase_all_for(const std::string& tool_id) {
    for (auto it = map_.begin(); it != map_.end();) {
        if (it->first.tool_id == tool_id) {
            order_.erase(it->second.order);
            it = map_.erase(it);
        } else {
            ++it;
        }
    }
}

void ToolCache::invalidate(const InvalidateReason why, const std::string_view tool_id) {
    std::lock_guard lk(mu_);
    if (why == InvalidateReason::ToolUpgrade && !tool_id.empty()) {
        erase_all_for(std::string{tool_id});
    } else {
        map_.clear();
        order_.clear();
    }
    ++stats_.invalidations;
    OLY_LOG_DEBUG(tool, "tool cache invalidate reason={} size={}",
                  invalidate_reason_name(why), map_.size());
}

void ToolCache::invalidate_tool(const std::string_view tool_id) {
    std::lock_guard lk(mu_);
    erase_all_for(std::string{tool_id});
    ++stats_.invalidations;
}

ToolCache::Stats ToolCache::stats() const {
    std::lock_guard lk(mu_);
    return stats_;
}

std::size_t ToolCache::size() const {
    std::lock_guard lk(mu_);
    return map_.size();
}

void ToolCache::clear() {
    std::lock_guard lk(mu_);
    map_.clear();
    order_.clear();
}

}   // namespace oly::tool
