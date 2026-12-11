// OLY · domain —— 领域内核（02）：主体 / 角色卡片 / 会话 / 成员 / 权限的纯类型与注册表。
// 纯数据 + 纯函数：不依赖 exec（无 io_context）、不依赖 logdb（状态可由事件投影重建——
// M0 先直接维护态，M1 归纳管线接入后本注册表改为事实事件的物化投影，接口不变）。
#pragma once

#include "oly/core/id.hpp"
#include "oly/core/result.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace oly::domain {

enum class PrincipalKind : uint8_t { User = 1, Persona = 2 };
enum class Visibility : uint8_t { Private = 1, Public = 2, Shared = 3 };
enum class SessionRole : uint8_t { Owner = 1, Admin = 2, Member = 3 };   // 数值即权限高低

// core 强类型 ID 在本命名空间的别名（02 §1：全部对象可寻址）
using PrincipalId = oly::PrincipalId;
using SessionId   = oly::SessionId;
using MemoryId    = oly::MemoryId;

// ── 主体（A1：用户与角色同壳）──────────────────────────────────────────
struct Principal {
    PrincipalId id;
    PrincipalKind kind = PrincipalKind::User;
    PrincipalId owner;                       // 创建者；链根必为 User
    Visibility visibility = Visibility::Private;
    std::vector<PrincipalId> shared_with;    // Visibility::Shared 时的授权名单
};

// ── 角色卡片（A2：纯设定，版本链 append-only）─────────────────────────
struct CardBody {
    std::string name;
    std::string core_anchor;                 // 不可违背的一句话（提示板 Identity 槽地板件）
    std::string description;
};
struct CardRef {
    uint64_t seq = 0;                        // 版本号从 1 起
    ContentId content;                       // 内容寻址（02 §1）
};

struct Persona {
    PrincipalId id;                          // 角色同时是主体
    PrincipalId owner;                       // 创建者
    std::vector<CardRef> versions;           // 只增；回滚 = 指针移动（03 §2）
    std::vector<CardBody> bodies;            // 与 versions 一一对应（M0 驻内存；落 blob 随 M1）
    const CardBody& head() const noexcept { return bodies.back(); }
};

// ── P31 presence.mode（独处/休眠）──────────────────────────────────────
// 关键取舍：presence 是**快照态**，不是新事件源——它不改变成员表、不改变会话
// 是运行单元这一事实（I1 成员恒 ≥2）。solo 的角色仍在成员表里、仍收消息，
// 只是不进 attention 候选集（结构性掩码，不是降权）。
enum class PresenceMode : uint8_t { Social = 1, Solo = 2, Dormant = 3 };

inline constexpr const char* presence_mode_name(const PresenceMode m) noexcept {
    switch (m) {
        case PresenceMode::Social: return "social";
        case PresenceMode::Solo: return "solo";
        case PresenceMode::Dormant: return "dormant";
    }
    return "social";
}

struct Presence {
    PresenceMode mode = PresenceMode::Social;
    uint64_t since_tick = 0;   // 进入该模式的拍（虚拟拍号；explain 展开口径）
};

// P31 在场表：每会话通常 0–2 项。空态只占一个 vector（24B），不用
// unordered_map 的 64B + 桶数组；小表线性查找比哈希更快，也避免 100k
// 会话常驻的空表开销。接口保持 find/end/operator[]/size/clear/reserve/迭代。
class PresenceMap {
public:
    using Map = std::vector<std::pair<uint64_t, Presence>>;
    using iterator = Map::iterator;
    using const_iterator = Map::const_iterator;

    const_iterator find(const uint64_t key) const noexcept {
        return std::find_if(values_.begin(), values_.end(),
                            [key](const auto& item) { return item.first == key; });
    }
    iterator find(const uint64_t key) noexcept {
        return std::find_if(values_.begin(), values_.end(),
                            [key](const auto& item) { return item.first == key; });
    }
    const_iterator begin() const noexcept { return values_.begin(); }
    iterator begin() noexcept { return values_.begin(); }
    const_iterator end() const noexcept { return values_.end(); }
    iterator end() noexcept { return values_.end(); }

    std::size_t size() const noexcept { return values_.size(); }
    bool empty() const noexcept { return values_.empty(); }
    void clear() noexcept { values_.clear(); }
    void reserve(const std::size_t n) { values_.reserve(n); }

    Presence& operator[](const uint64_t key) {
        for (auto& [stored, presence] : values_) {
            if (stored == key) return presence;
        }
        values_.emplace_back(key, Presence{});
        return values_.back().second;
    }

private:
    Map values_;
};

// 个人时间线（P31）：独处时推进的"没有对话的生活"。由 (persona, day) 的纯函数
// 导出（种子化漂移，不调模型、可重放），驻会话侧派生态，不进身份域写路径。
struct PersonaTimeline {
    uint64_t last_day = 0;        // 最近一次漂移的日序号（虚拟拍 / 一天）
    uint8_t mood = 0;             // 0..7 情绪槽（量化：避免浮点跨平台漂移）
    uint8_t position = 0;         // 0..7 地点槽
    uint16_t energy_milli = 1000; // 0.4..0.9 的实际取值见 drift 实现
    uint32_t agenda_cursor = 0;   // 独处议程推进了多少次（0 = 从未漂移）
};

// ── 会话与成员（A3：运行单元；≥2 成员）────────────────────────────────
struct Member {
    PrincipalId principal;
    SessionRole role = SessionRole::Member;
    uint64_t read_seq = 0;                   // 已读游标（02 §4）

    friend bool operator==(const Member&, const Member&) = default;
};

// P1-2：发布边界上的不可变成员块。身份快照按 atomic shared_ptr 交给多个 loop 读，
// 早先每次 publish 都对每个会话做一次 `std::vector<Member>` 深拷贝（100k 会话约
// 6MB/版）。这里把成员向量放进 shared_ptr<const Vec>：未变更的会话在相邻快照间
// 共享同一块；只有真正写入（push_back/reserve/非 const 迭代）时才分离私有副本。
// 只读面（size/迭代/operator[]/member()）与 std::vector<Member> 语义逐字一致。
class MemberBlock {
public:
    using Vec = std::vector<Member>;
    using const_iterator = Vec::const_iterator;
    using iterator = Vec::iterator;

    MemberBlock() noexcept = default;
    explicit MemberBlock(Vec members)
        : block_(std::make_shared<Vec>(std::move(members))) {}
    explicit MemberBlock(std::shared_ptr<const Vec> block) noexcept
        : block_(std::move(block)) {}

    MemberBlock& operator=(Vec members) {
        // 底层对象始终以可变 Vec 构造，再以 shared_ptr<const Vec> 发布；
        // writable() 的 const_cast 只会作用于本来非 const 的对象。
        block_ = std::make_shared<Vec>(std::move(members));
        return *this;
    }

    // 只读发布面：零拷贝，返回同一不可变向量。
    const Vec& view() const noexcept {
        static const Vec kEmpty{};
        return block_ != nullptr ? *block_ : kEmpty;
    }
    operator const Vec&() const noexcept { return view(); }

    std::size_t size() const noexcept { return view().size(); }
    bool empty() const noexcept { return view().empty(); }
    std::size_t capacity() const noexcept { return view().capacity(); }
    const Member* data() const noexcept { return view().data(); }
    const Member& front() const noexcept { return view().front(); }
    const Member& back() const noexcept { return view().back(); }
    const Member& operator[](const std::size_t i) const noexcept { return view()[i]; }
    const_iterator begin() const noexcept { return view().begin(); }
    const_iterator end() const noexcept { return view().end(); }
    const_iterator cbegin() const noexcept { return view().cbegin(); }
    const_iterator cend() const noexcept { return view().cend(); }

    // 可变面（引导期构造 / 测试构造非 const 快照）：首次写时复制。
    Vec& writable() {
        if (!block_) {
            block_ = std::make_shared<Vec>();
        } else if (block_.use_count() > 1) {
            block_ = std::make_shared<Vec>(*block_);
        }
        return const_cast<Vec&>(*block_);
    }
    Member* data() noexcept { return writable().data(); }
    Member& front() noexcept { return writable().front(); }
    Member& back() noexcept { return writable().back(); }
    Member& operator[](const std::size_t i) noexcept { return writable()[i]; }
    iterator begin() noexcept { return writable().begin(); }
    iterator end() noexcept { return writable().end(); }
    void reserve(const std::size_t n) { writable().reserve(n); }
    void resize(const std::size_t n) { writable().resize(n); }
    void clear() noexcept { writable().clear(); }
    void push_back(const Member& m) { writable().push_back(m); }
    void push_back(Member&& m) { writable().push_back(std::move(m)); }
    template <class... Args>
    Member& emplace_back(Args&&... args) {
        return writable().emplace_back(std::forward<Args>(args)...);
    }

    // 诊断/断言用：0 = 空块；>1 = 多个快照/视图共享同一不可变块。
    long shared_count() const noexcept { return block_ ? block_.use_count() : 0; }

private:
    std::shared_ptr<const Vec> block_;
};

// 消息投影条目（E2.1 消息单源，docs/04-engineering.md）：seq/actor/text 的唯一驻留形态。
// 感知缓冲、快照、REST/WS 外投影全部引用此处（不再各自拷贝）。
struct Msg {
    uint64_t seq = 0;
    PrincipalId actor{};
    std::string text;

    friend bool operator==(const Msg&, const Msg&) = default;
};

struct Session {
    SessionId id;
    PrincipalId owner;                       // 创建者，可转让
    std::string canon;                       // 世界观（冻结内容；M0 直存文本，M1 换 blob 引用）
    bool canon_lock = false;                 // 冻结人格类配置（08 §3）
    std::vector<Member> members;             // ≥ 2（I1）
    uint64_t head_seq = 0;                   // 会话流头（含 seq 0 = created）
    std::vector<Msg> messages;               // 投影（单源；director.injected 同构入列）
    // P31：主体在场模式（键 = ulid_key(principal)）。缺省 = Social（不在表里也是社交）。
    PresenceMap presence;

    Member* member(PrincipalId p) noexcept;
    const Member* member(PrincipalId p) const noexcept;
    Presence presence_of(PrincipalId p) const noexcept;
    Presence& presence_slot(PrincipalId p);
};

// ── 注册表：领域状态的唯一持有者（单写者域内使用；跨线程只读共享由上层保证）──
struct IdentitySnapshot;
class DomainRegistry {
public:
    // 主体
    Result<void> add_principal(Principal p);              // 重复 ID 拒绝
    Principal* principal(PrincipalId id) noexcept;
    const Principal* principal(PrincipalId id) const noexcept;

    // 角色与卡片
    Result<void> add_persona(PrincipalId id, PrincipalId owner, CardBody body);
    Result<uint64_t> publish_card(PrincipalId persona, CardBody body);   // 新版本 seq
    Persona* persona(PrincipalId id) noexcept;

    // 会话
    Result<void> create_session(Session s);
    Session* session(SessionId id) noexcept;
    const Session* session(SessionId id) const noexcept;
    Result<void> add_member(SessionId sid, PrincipalId who, SessionRole role);
    Result<void> set_role(SessionId sid, PrincipalId who, SessionRole role);

    // 会话表容量预留（纯内存提示）：建场前按预期会话数调用，避免逐条插入时
    // 反复 rehash。不改变任何语义/持久格式，也不预建空条目。
    void reserve_sessions(std::size_t n) { sessions_.reserve(n); }

    // 身份域只读快照（01 §1 I3 例外）：身份分片单写者在每次变更后发布，
    // 会话 loop 经 atomic shared_ptr 无锁读取。version 随发布递增。
    IdentitySnapshot identity_snapshot(uint64_t version) const;

    // 引导装配完成后冻结身份主表直写（docs/01-architecture.md）。
    // 运行时身份/成员/卡片变更一律经身份分片受理，再以原子快照落到会话侧权限
    // （见 F3 的 IdentitySource）。冻结后主表变更返回 domain:frozen 显式错误，
    // 不再静默写入；**会话投影**（messages/head_seq/read_seq）不属主表，不受影响。
    void freeze_identity() noexcept { identity_frozen_ = true; }
    bool identity_frozen() const noexcept { return identity_frozen_; }

    // D0（docs/03-decisions.md）：分片写通路。冻结只禁止**绕过分片**的直写；
    // 经分片的变更是运行期唯一合法写入口，不受 frozen 影响。
    // 语义校验（重复/不存在/成员数）与直写完全一致——只是少了"引导期"门禁。
    // 调用方只有 identity::Shard；不得在 API/会话 loop 直接调用。
    Result<void> shard_add_principal(Principal p);
    Result<void> shard_add_persona(PrincipalId id, PrincipalId owner, CardBody body);
    Result<uint64_t> shard_publish_card(PrincipalId persona, CardBody body);
    Result<void> shard_create_session(Session s);
    Result<void> shard_add_member(SessionId sid, PrincipalId who, SessionRole role);
    Result<void> shard_set_role(SessionId sid, PrincipalId who, SessionRole role);

    std::size_t principal_count() const noexcept { return principals_.size(); }
    std::size_t session_count() const noexcept { return sessions_.size(); }
    // Persistence/read-only enumeration. Callers must not mutate through these views.
    const std::unordered_map<uint64_t, Principal>& all_principals() const noexcept {
        return principals_;
    }
    const std::unordered_map<uint64_t, Persona>& all_personas() const noexcept {
        return personas_;
    }
    const std::unordered_map<uint64_t, Session>& all_sessions() const noexcept {
        return sessions_;
    }

private:
    // 直写与分片写共用的语义实现（不含 frozen 检查，见 shard_* 入口）。
    Result<void> add_principal_impl(Principal p);
    Result<void> add_persona_impl(PrincipalId id, PrincipalId owner, CardBody body);
    Result<uint64_t> publish_card_impl(PrincipalId persona, CardBody body);
    Result<void> create_session_impl(Session s);
    Result<void> add_member_impl(SessionId sid, PrincipalId who, SessionRole role);
    Result<void> set_role_impl(SessionId sid, PrincipalId who, SessionRole role);

    std::unordered_map<uint64_t, Principal> principals_;   // ULID 前 8 字节作键
    std::unordered_map<uint64_t, Persona> personas_;
    std::unordered_map<uint64_t, Session> sessions_;
    // P1-2：按会话键缓存最近一版不可变成员块。identity_snapshot() 逐会话比对
    // 主表成员向量；相同则直接共享旧块，不同才分配新块（写时复制）。缓存只在
    // 分片 loop 的发布路径访问，读者仍只持有 shared_ptr<const IdentitySnapshot>。
    mutable std::unordered_map<uint64_t, std::shared_ptr<const std::vector<Member>>>
        member_blocks_;
    bool identity_frozen_ = false;   // F2：引导后只读（会话投影不受限）

    [[nodiscard]] static Result<void> frozen_error();

    static uint64_t key(const PrincipalId& id) noexcept;
    static uint64_t key(const SessionId& id) noexcept;
};

// ── 会话授权视图（快照内，01 §1 I3 / 修 F3）──────────────────────────
// 权限裁决所需的最小会话态：属主 + 成员角色。**不含消息投影**——快照按发布
// 频次共享不可变成员块（P1-2），此处 O(会话) 指针共享而非 O(会话×成员) 拷贝；
// 投影仍由会话单写者域持有。
// 运行期 add_member/set_role 经身份分片发布新快照 → 既有会话权限立即可见。
struct SessionAccess {
    SessionId id;
    PrincipalId owner;
    MemberBlock members;    // P1-2：发布共享不可变块；只读语义等同 std::vector<Member>
    PresenceMap presence;   // P31：在场模式随快照发布

    const Member* member(PrincipalId p) const noexcept;
    PresenceMode mode_of(PrincipalId p) const noexcept;
};

// ── 身份域只读快照（01 §1：跨 loop 只有通道与只读版本化内容）────────────
// 会话侧权限检查用它替代直接读注册表 → 零锁、零共享可变状态。
struct IdentitySnapshot {
    uint64_t version = 0;
    std::unordered_map<uint64_t, Principal> principals;
    std::unordered_map<uint64_t, Persona> personas;
    std::unordered_map<uint64_t, SessionAccess> sessions;   // F3：成员/角色变更落权限

    const Principal* principal(PrincipalId id) const noexcept;
    const Persona* persona(PrincipalId id) const noexcept;
    const SessionAccess* session(SessionId id) const noexcept;
};

// ULID 前 8 字节键（配额/在场/快照派生状态沿用；PrincipalId/SessionId 通用）。
// 唯一实现在 core/id.hpp：be64_key（大端，保字节序）——别名仅为既有调用点兼容。
// 注意：同毫秒的 ULID 前 6 字节是时间戳、第 7–8 字节只是 80-bit 随机段的高位，
// 大量同毫秒创建时这个前缀键会碰撞（批量建场的真实故障）。因此身份主表、
// 路由/轮式、ACL、API 派生缓存改用下面的 id_key；这里的 ulid_key 只为
// 已持久化的配额/快照派生键保持稳定。
template <typename Tag>
inline uint64_t ulid_key(const UlidId<Tag>& id) noexcept {
    return be64_key(id.bytes().data());
}

// 身份域 64 位桶键：对完整 16 字节做 FNV-1a。同毫秒 ULID 的低位随机段不同，
// 因此批量创建不会因前缀相同而互撞；只用于内存索引，不写入持久格式。
template <typename Tag>
inline uint64_t id_key(const UlidId<Tag>& id) noexcept {
    uint64_t h = 1469598103934665603ull;
    for (const auto b : id.bytes()) {
        h ^= static_cast<uint64_t>(std::to_integer<uint8_t>(b));
        h *= 1099511628211ull;
    }
    return h;
}

// 所有权链（02 §6 ①）：actor ∈ target 的创建链（含 target 自身）→ 全权
bool in_ownership_chain(const DomainRegistry& reg, PrincipalId actor, PrincipalId target);
bool in_ownership_chain(const IdentitySnapshot& snap, PrincipalId actor, PrincipalId target);

// 可见性裁决（② Visibility 决定能否建立关系）：viewer 能否"看见"目标
bool can_interact(const DomainRegistry& reg, PrincipalId viewer, PrincipalId target);
bool can_interact(const IdentitySnapshot& snap, PrincipalId viewer, PrincipalId target);

}   // namespace oly::domain
