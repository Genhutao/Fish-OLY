#include "oly/seam/seam.hpp"

#include <algorithm>

namespace oly::seam {

const char* hook_kind_name(const HookKind k) {
    switch (k) {
        case HookKind::Observe: return "observe";
        case HookKind::Waterfall: return "waterfall";
        case HookKind::Serial: return "serial";
    }
    return "unknown";
}

// ── Scope ───────────────────────────────────────────────────────────────

Scope::Scope(std::string key, const Scope* parent, const void* owner)
    : key_(std::move(key)), parent_(parent), owner_(owner) {}

std::vector<const Scope*> Scope::chain() const {
    std::vector<const Scope*> out;
    for (const Scope* s = this; s != nullptr; s = s->parent_) out.push_back(s);
    std::reverse(out.begin(), out.end());   // root → self
    return out;
}

// ── Registration ────────────────────────────────────────────────────────

void Registration::UndoList::run() {
    for (auto it = ops.rbegin(); it != ops.rend(); ++it) (*it)();
    ops.clear();
}

void Registration::arm(PostFn post, std::thread::id owner) {
    post_ = std::move(post);
    owner_ = owner;
    armed_ = true;
}

void Registration::add_undo(std::function<void()> fn) {
    if (undo_ == nullptr) undo_ = std::make_unique<UndoList>();
    undo_->ops.push_back(std::move(fn));
}

Registration::~Registration() {
    if (armed_) release();
}

Registration::Registration(Registration&& other) noexcept
    : undo_(std::move(other.undo_)), post_(std::move(other.post_)),
      owner_(other.owner_), armed_(std::exchange(other.armed_, false)) {}

Registration& Registration::operator=(Registration&& other) noexcept {
    if (this != &other) {
        if (armed_) release();
        undo_ = std::move(other.undo_);
        post_ = std::move(other.post_);
        owner_ = other.owner_;
        armed_ = std::exchange(other.armed_, false);
    }
    return *this;
}

void Registration::detach() noexcept {
    if (undo_ != nullptr) undo_->ops.clear();
    armed_ = false;
}

std::size_t Registration::pending_undos() const noexcept {
    return undo_ == nullptr ? 0 : undo_->ops.size();
}

void Registration::release() {
    // 幂等：release 过一次后 ops 已清空；二次析构/重放撤销均为空操作。
    if (undo_ == nullptr || undo_->ops.empty()) {
        armed_ = false;
        return;
    }
    const bool on_owner = (owner_ == std::this_thread::get_id());
    if (on_owner || post_ == nullptr) {
        // owner loop 内联（或单线程宿主退化）：直接逆序撤销。
        undo_->run();
    } else {
        // 跨 loop：撤销链本体（UndoList 就是 UndoTask 子类）打包成 move-only
        // 任务投递回原 loop 执行；投递后本令牌清空，幂等性保持。
        post_(std::move(undo_));
    }
    undo_.reset();
    armed_ = false;
}

// ── OlyContext ──────────────────────────────────────────────────────────

OlyContext::OlyContext(PostFn post) : post_(std::move(post)), owner_(std::this_thread::get_id()) {
    scopes_.emplace_back("global", nullptr, this);
}

Result<Scope*> OlyContext::make_scope(const Scope& parent, std::string key) {
    if (key.empty()) return unexpected(err("seam:empty-key", "scope key 不能为空"));
    for (const Scope& s : scopes_) {
        if (s.parent_ == &parent && s.key_ == key)
            return unexpected(err("seam:duplicate-key", "同父下 scope key 重复: " + key));
    }
    scopes_.emplace_back(std::move(key), &parent, this);
    return &scopes_.back();
}

Result<void> OlyContext::check_scope(const Scope& s, const void* self) {
    if (s.owner_ != self)
        return unexpected(err("seam:foreign-scope", "scope 属于另一个 OlyContext"));
    return {};
}

Result<Registration> OlyContext::register_tool(Scope& s, ToolEntry entry) {
    Registration reg;
    if (auto c = check_scope(s, this); !c) return unexpected(std::move(c).error());
    if (auto r = do_register_tool(s, std::move(entry), reg); !r)
        return unexpected(std::move(r).error());
    reg.arm(post_, owner_);
    return std::move(reg);
}

Result<Registration> OlyContext::register_hook(Scope& s, HookEntry entry) {
    Registration reg;
    if (auto c = check_scope(s, this); !c) return unexpected(std::move(c).error());
    if (auto r = do_register_hook(s, std::move(entry), reg); !r)
        return unexpected(std::move(r).error());
    reg.arm(post_, owner_);
    return std::move(reg);
}

Result<Registration> OlyContext::register_llm(Scope& s, LlmEntry entry) {
    Registration reg;
    if (auto c = check_scope(s, this); !c) return unexpected(std::move(c).error());
    if (auto r = do_register_llm(s, std::move(entry), reg); !r)
        return unexpected(std::move(r).error());
    reg.arm(post_, owner_);
    return std::move(reg);
}

Result<Registration> OlyContext::restrict_tool(Scope& s, std::string tool_name) {
    Registration reg;
    if (auto c = check_scope(s, this); !c) return unexpected(std::move(c).error());
    if (auto r = do_restrict(s, std::move(tool_name), reg); !r)
        return unexpected(std::move(r).error());
    reg.arm(post_, owner_);
    return std::move(reg);
}

Result<Registration> OlyContext::install(Scope& s, PluginSpec spec) {
    if (auto c = check_scope(s, this); !c) return unexpected(std::move(c).error());
    Registration reg;   // 未 arm：撤销链先累积
    for (auto& t : spec.tools) {
        if (auto r = do_register_tool(s, std::move(t), reg); !r) {
            reg.release();   // 事务回滚：本插件已做的全部撤销，兄弟注册不受影响
            return unexpected(std::move(r).error());
        }
    }
    for (auto& h : spec.hooks) {
        if (auto r = do_register_hook(s, std::move(h), reg); !r) {
            reg.release();
            return unexpected(std::move(r).error());
        }
    }
    for (auto& l : spec.llms) {
        if (auto r = do_register_llm(s, std::move(l), reg); !r) {
            reg.release();
            return unexpected(std::move(r).error());
        }
    }
    reg.arm(post_, owner_);
    return std::move(reg);
}

// 注册实现：条目落层，撤销闭包按"条目地址核对 + 按名删除"写——幂等的关键是
// 先确认层里现在那条还是当初注册的那条，再删；否则空转。
Result<void> OlyContext::do_register_tool(Scope& s, ToolEntry entry, Registration& reg) {
    if (entry.name.empty())
        return unexpected(err("seam:empty-name", "tool 名不能为空"));
    auto [it, ok] = s.tools_.emplace(entry.name, std::move(entry));
    if (!ok)
        return unexpected(err("seam:duplicate", "tool 重复注册: " + it->first));
    const ToolEntry* addr = &it->second;
    reg.add_undo([layer = &s.tools_, name = it->first, addr] {
        const auto found = layer->find(name);
        if (found != layer->end() && &found->second == addr) layer->erase(found);
    });
    return {};
}

Result<void> OlyContext::do_register_hook(Scope& s, HookEntry entry, Registration& reg) {
    if (entry.name.empty())
        return unexpected(err("seam:empty-name", "hook 名不能为空"));
    if (entry.fn == nullptr)
        return unexpected(err("seam:empty-hook", "hook 回调不能为空"));
    const auto key = std::make_pair(entry.name, static_cast<uint8_t>(entry.kind));
    auto [it, ok] = s.hooks_.emplace(key, std::move(entry));
    if (!ok)
        return unexpected(err("seam:duplicate", "hook 重复注册: " + it->first.first));
    const HookEntry* addr = &it->second;
    reg.add_undo([layer = &s.hooks_, key, addr] {
        const auto found = layer->find(key);
        if (found != layer->end() && &found->second == addr) layer->erase(found);
    });
    return {};
}

Result<void> OlyContext::do_register_llm(Scope& s, LlmEntry entry, Registration& reg) {
    if (entry.name.empty())
        return unexpected(err("seam:empty-name", "llm 名不能为空"));
    auto [it, ok] = s.llms_.emplace(entry.name, std::move(entry));
    if (!ok)
        return unexpected(err("seam:duplicate", "llm 重复注册: " + it->first));
    const LlmEntry* addr = &it->second;
    reg.add_undo([layer = &s.llms_, name = it->first, addr] {
        const auto found = layer->find(name);
        if (found != layer->end() && &found->second == addr) layer->erase(found);
    });
    return {};
}

Result<void> OlyContext::do_restrict(Scope& s, std::string tool_name, Registration& reg) {
    if (tool_name.empty())
        return unexpected(err("seam:empty-name", "restrict 目标名不能为空"));
    auto [it, ok] = s.restricted_.emplace(tool_name, nullptr);
    if (!ok)
        return unexpected(err("seam:duplicate", "restrict 重复: " + tool_name));
    reg.add_undo([layer = &s.restricted_, name = it->first] {
        layer->erase(name);   // 令牌值为 null，按名删即可（同层不重复，天然幂等）
    });
    return {};
}

std::vector<ToolEntry> OlyContext::resolve_tools(const Scope& s) const {
    // 合并顺序 root→self：restrict 先过滤"继承项"（当前已合并进来的），
    // 再叠本层注册——本层自己的同名条目不受本层 restrict 影响。
    std::map<std::string, ToolEntry> merged;
    for (const Scope* layer : s.chain()) {
        for (const auto& [name, _] : layer->restricted_) merged.erase(name);
        for (const auto& [name, entry] : layer->tools_) merged.insert_or_assign(name, entry);
    }
    std::vector<ToolEntry> out;
    out.reserve(merged.size());
    for (auto& [_, entry] : merged) out.push_back(entry);
    return out;
}

std::optional<ToolEntry> OlyContext::find_tool(const Scope& s, const std::string_view name) const {
    for (const auto& t : resolve_tools(s)) {
        if (t.name == name) return t;
    }
    return std::nullopt;
}

std::vector<LlmEntry> OlyContext::resolve_llms(const Scope& s) const {
    std::map<std::string, LlmEntry> merged;
    for (const Scope* layer : s.chain()) {
        for (const auto& [name, entry] : layer->llms_) merged.insert_or_assign(name, entry);
    }
    std::vector<LlmEntry> out;
    out.reserve(merged.size());
    for (auto& [_, entry] : merged) out.push_back(entry);
    return out;
}

void OlyContext::dispatch_observe(const Scope& s, const std::string_view name,
                                  const std::string_view event) const {
    for (const Scope* layer : s.chain()) {
        const auto it =
            layer->hooks_.find(std::pair<std::string, uint8_t>{std::string(name),
                                                               static_cast<uint8_t>(HookKind::Observe)});
        if (it != layer->hooks_.end() && it->second.fn) (void)it->second.fn(event);
    }
}

Result<std::string> OlyContext::dispatch_waterfall(const Scope& s, const std::string_view name,
                                                   std::string value) const {
    for (const Scope* layer : s.chain()) {
        const auto it =
            layer->hooks_.find(std::pair<std::string, uint8_t>{std::string(name),
                                                               static_cast<uint8_t>(HookKind::Waterfall)});
        if (it == layer->hooks_.end() || !it->second.fn) continue;
        const HookOutcome out = it->second.fn(value);
        if (out.modified) value = out.value;
        if (out.stop) break;   // 短路：保留当前值返回（策略拒绝 ≠ 错误）
    }
    return value;
}

bool OlyContext::dispatch_serial(const Scope& s, const std::string_view name,
                                 const std::string_view event) const {
    for (const Scope* layer : s.chain()) {
        const auto it =
            layer->hooks_.find(std::pair<std::string, uint8_t>{std::string(name),
                                                               static_cast<uint8_t>(HookKind::Serial)});
        if (it == layer->hooks_.end() || !it->second.fn) continue;
        if (const HookOutcome out = it->second.fn(event); out.stop) return true;
    }
    return false;
}

std::size_t OlyContext::live_entries() const {
    std::size_t n = 0;
    for (const Scope& s : scopes_) n += s.tools_.size() + s.llms_.size() + s.hooks_.size() + s.restricted_.size();
    return n;
}

}   // namespace oly::seam
