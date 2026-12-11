#include "oly/domain/domain.hpp"

#include "oly/codec/codec.hpp"
#include "oly/core/hash.hpp"

#include <algorithm>

namespace oly::domain {
namespace {

// 卡片体内容寻址（02 §1）：规范编码后 SHA-256
ContentId sha256_of_body(const CardBody& body) {
    codec::Encoder e;
    e.text(body.name);
    e.text(body.core_anchor);
    e.text(body.description);
    return sha256(e.span());
}

}   // namespace

Member* Session::member(const PrincipalId p) noexcept {
    const auto it = std::find_if(members.begin(), members.end(),
                                 [&](const Member& m) { return m.principal == p; });
    return it == members.end() ? nullptr : &*it;
}

const Member* Session::member(const PrincipalId p) const noexcept {
    const auto it = std::find_if(members.begin(), members.end(),
                                 [&](const Member& m) { return m.principal == p; });
    return it == members.end() ? nullptr : &*it;
}

uint64_t DomainRegistry::key(const PrincipalId& id) noexcept { return id_key(id); }

uint64_t DomainRegistry::key(const SessionId& id) noexcept { return id_key(id); }

Result<void> DomainRegistry::frozen_error() {
    return unexpected(err("domain:frozen", "identity table is frozen after bootstrap"));
}

namespace {
// 分片写与直写共用同一实现（语义逐位一致），仅由调用入口区分"是否引导期"。
// 用 lambda 包一层而非复制六份函数体——两份实现必然漂移（项目长期教训）。
template <class F>
auto shard_write(F&& f) -> decltype(f()) {
    return f();
}
}   // namespace

Result<void> DomainRegistry::shard_add_principal(Principal p) {
    return shard_write([&] { return add_principal_impl(std::move(p)); });
}
Result<void> DomainRegistry::shard_add_persona(PrincipalId id, PrincipalId owner, CardBody body) {
    return shard_write([&] { return add_persona_impl(id, owner, std::move(body)); });
}
Result<uint64_t> DomainRegistry::shard_publish_card(PrincipalId persona, CardBody body) {
    return shard_write([&] { return publish_card_impl(persona, std::move(body)); });
}
Result<void> DomainRegistry::shard_create_session(Session s) {
    return shard_write([&] { return create_session_impl(std::move(s)); });
}
Result<void> DomainRegistry::shard_add_member(SessionId sid, PrincipalId who, SessionRole role) {
    return shard_write([&] { return add_member_impl(sid, who, role); });
}
Result<void> DomainRegistry::shard_set_role(SessionId sid, PrincipalId who, SessionRole role) {
    return shard_write([&] { return set_role_impl(sid, who, role); });
}

Result<void> DomainRegistry::add_principal(Principal p) {
    if (identity_frozen_) return frozen_error();
    return add_principal_impl(std::move(p));
}
Result<void> DomainRegistry::add_principal_impl(Principal p) {
    const uint64_t k = key(p.id);
    if (principals_.contains(k)) return unexpected(err("domain:exists", "principal already exists"));
    principals_.emplace(k, std::move(p));
    return {};
}

Principal* DomainRegistry::principal(const PrincipalId id) noexcept {
    const auto it = principals_.find(key(id));
    return it == principals_.end() ? nullptr : &it->second;
}

const Principal* DomainRegistry::principal(const PrincipalId id) const noexcept {
    return const_cast<DomainRegistry*>(this)->principal(id);
}

Result<void> DomainRegistry::add_persona(const PrincipalId id, const PrincipalId owner, CardBody body) {
    if (identity_frozen_) return frozen_error();
    return add_persona_impl(id, owner, std::move(body));
}
Result<void> DomainRegistry::add_persona_impl(const PrincipalId id, const PrincipalId owner, CardBody body) {
    const uint64_t k = key(id);
    if (personas_.contains(k)) return unexpected(err("domain:exists", "persona already exists"));
    Persona p;
    p.id = id;
    p.owner = owner;
    CardRef ref;
    ref.seq = 1;
    ref.content = sha256_of_body(body);
    p.versions.push_back(ref);
    p.bodies.push_back(std::move(body));
    personas_.emplace(k, std::move(p));
    return {};
}

Result<uint64_t> DomainRegistry::publish_card(const PrincipalId persona, CardBody body) {
    if (identity_frozen_) {
        return unexpected(err("domain:frozen", "identity table is frozen after bootstrap"));
    }
    return publish_card_impl(persona, std::move(body));
}
Result<uint64_t> DomainRegistry::publish_card_impl(const PrincipalId persona, CardBody body) {
    auto* p = this->persona(persona);
    if (p == nullptr) return unexpected(err("domain:not-found", "persona not found"));
    CardRef ref;
    ref.seq = p->versions.back().seq + 1;
    ref.content = sha256_of_body(body);
    p->versions.push_back(ref);
    p->bodies.push_back(std::move(body));
    return ref.seq;
}

Persona* DomainRegistry::persona(const PrincipalId id) noexcept {
    const auto it = personas_.find(key(id));
    return it == personas_.end() ? nullptr : &it->second;
}

Result<void> DomainRegistry::create_session(Session s) {
    if (identity_frozen_) return frozen_error();
    return create_session_impl(std::move(s));
}
Result<void> DomainRegistry::create_session_impl(Session s) {
    const uint64_t k = key(s.id);
    if (sessions_.contains(k)) return unexpected(err("domain:exists", "session already exists"));
    if (s.members.size() < 2) return unexpected(err("domain:invalid", "session needs >= 2 members (I1)"));
    s.head_seq = 0;
    sessions_.emplace(k, std::move(s));
    return {};
}

Session* DomainRegistry::session(const SessionId id) noexcept {
    const auto it = sessions_.find(key(id));
    return it == sessions_.end() ? nullptr : &it->second;
}

const Session* DomainRegistry::session(const SessionId id) const noexcept {
    return const_cast<DomainRegistry*>(this)->session(id);
}

Result<void> DomainRegistry::add_member(const SessionId sid, const PrincipalId who, const SessionRole role) {
    if (identity_frozen_) return frozen_error();
    return add_member_impl(sid, who, role);
}
Result<void> DomainRegistry::add_member_impl(const SessionId sid, const PrincipalId who, const SessionRole role) {
    auto* s = session(sid);
    if (s == nullptr) return unexpected(err("domain:not-found", "session not found"));
    if (s->member(who) != nullptr) return unexpected(err("domain:exists", "already a member"));
    s->members.push_back(Member{who, role, 0});
    return {};
}

Result<void> DomainRegistry::set_role(const SessionId sid, const PrincipalId who, const SessionRole role) {
    if (identity_frozen_) return frozen_error();
    return set_role_impl(sid, who, role);
}
Result<void> DomainRegistry::set_role_impl(const SessionId sid, const PrincipalId who, const SessionRole role) {
    auto* s = session(sid);
    if (s == nullptr) return unexpected(err("domain:not-found", "session not found"));
    auto* m = s->member(who);
    if (m == nullptr) return unexpected(err("domain:not-found", "not a member"));
    m->role = role;
    return {};
}

IdentitySnapshot DomainRegistry::identity_snapshot(const uint64_t version) const {
    IdentitySnapshot s;
    s.version = version;
    s.principals = principals_;
    s.personas = personas_;
    s.sessions.reserve(sessions_.size());
    for (const auto& [k, sess] : sessions_) {
        SessionAccess a;
        a.id = sess.id;
        a.owner = sess.owner;
        // P1-2：成员块只在内容变化时重新分配；未变会话的 100k 成员向量在相邻
        // 快照间共享同一不可变块，避免每次发布整表深拷贝。比对本身是只读扫描，
        // 元素顺序/read_seq 与旧实现逐字一致（仅改所有权，不改内容/裁决）。
        const auto cached = member_blocks_.find(k);
        if (cached != member_blocks_.end() && cached->second != nullptr &&
            *cached->second == sess.members) {
            a.members = MemberBlock(cached->second);
        } else {
            auto block = std::make_shared<std::vector<Member>>(sess.members);
            member_blocks_[k] = block;
            a.members = MemberBlock(std::move(block));
        }
        a.presence = sess.presence; // P31：在场模式只读随快照（会话 loop 零锁读）
        s.sessions.emplace(k, std::move(a));
    }
    return s;
}

const Member* SessionAccess::member(const PrincipalId p) const noexcept {
    const auto key = ulid_key(p);
    for (const auto& m : members) {
        if (ulid_key(m.principal) == key) return &m;
    }
    return nullptr;
}

// P31：缺省 Social（不在表里 = 正常社交），与 Session::presence_of 同语义
PresenceMode SessionAccess::mode_of(const PrincipalId p) const noexcept {
    const auto it = presence.find(ulid_key(p));
    return it == presence.end() ? PresenceMode::Social : it->second.mode;
}

Presence Session::presence_of(const PrincipalId p) const noexcept {
    const auto it = presence.find(ulid_key(p));
    return it == presence.end() ? Presence{} : it->second;
}

Presence& Session::presence_slot(const PrincipalId p) { return presence[ulid_key(p)]; }

const SessionAccess* IdentitySnapshot::session(const SessionId id) const noexcept {
    const auto it = sessions.find(id_key(id));
    return it == sessions.end() ? nullptr : &it->second;
}

const Principal* IdentitySnapshot::principal(const PrincipalId id) const noexcept {
    const auto it = principals.find(id_key(id));
    return it == principals.end() ? nullptr : &it->second;
}

const Persona* IdentitySnapshot::persona(const PrincipalId id) const noexcept {
    const auto it = personas.find(id_key(id));
    return it == personas.end() ? nullptr : &it->second;
}

namespace {

// 链/可见性对"注册表或快照"共用一份逻辑（两者暴露同形的 principal/persona 查询）
template <typename Src>
bool chain_impl(const Src& src, const PrincipalId actor, const PrincipalId target) {
    // 沿创建链向上：链上任一主体（含 target 自身）对 target 全权（I4 超集不变量）
    PrincipalId cur = target;
    constexpr int kMaxDepth = 32;   // 链深上限：防环（创建链构造上无环，此为防御）
    for (int depth = 0; depth < kMaxDepth; ++depth) {
        if (cur == actor) return true;
        const Principal* p = src.principal(cur);
        if (p == nullptr) return false;
        if (p->owner.is_nil()) return false;   // 链根（自身即根）仍不匹配
        cur = p->owner;
    }
    return false;
}

template <typename Src>
bool interact_impl(const Src& src, const PrincipalId viewer, const PrincipalId target) {
    if (viewer == target) return true;
    if (chain_impl(src, viewer, target)) return true;
    const Principal* t = src.principal(target);
    if (t == nullptr) return false;
    switch (t->visibility) {
        case Visibility::Public:
            return true;
        case Visibility::Private:
            return false;
        case Visibility::Shared:
            return std::find(t->shared_with.begin(), t->shared_with.end(), viewer) !=
                   t->shared_with.end();
    }
    return false;
}

}   // namespace

bool in_ownership_chain(const DomainRegistry& reg, const PrincipalId actor, const PrincipalId target) {
    return chain_impl(reg, actor, target);
}

bool in_ownership_chain(const IdentitySnapshot& snap, const PrincipalId actor,
                        const PrincipalId target) {
    return chain_impl(snap, actor, target);
}

bool can_interact(const DomainRegistry& reg, const PrincipalId viewer, const PrincipalId target) {
    return interact_impl(reg, viewer, target);
}

bool can_interact(const IdentitySnapshot& snap, const PrincipalId viewer, const PrincipalId target) {
    return interact_impl(snap, viewer, target);
}

}   // namespace oly::domain
