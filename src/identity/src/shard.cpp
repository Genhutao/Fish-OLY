#include "oly/identity/shard.hpp"

#include "oly/log/log.hpp"

#include <boost/asio/awaitable.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/use_awaitable.hpp>

#include <mutex>
#include <type_traits>
#include <utility>
#include <variant>

namespace oly::identity {

Result<std::unique_ptr<Shard>> Shard::create(const Deps deps) {
    // 堆式构造：协程帧捕获 this，对象地址必须稳定（禁止移动语义）
    std::unique_ptr<Shard> s(new Shard(deps, Channel(deps.io.get_executor(), deps.channel_capacity)));
    // 契约：**快照从创建起恒非空**。空指针初值会让读者在首条命令到达前解引用失败，
    // mutation 落地才发布——于是「create 之后、drain 之前」的任何读都是空指针，
    // 而 API 侧 4 处（tokens/me/personas/send）直接 `snapshot()->xxx` 解引用，
    // 因此创建时即发布 v1 空快照：读者永远拿到一份可用的
    // 一致视图（version=1，空表），而不是"存在但未初始化"的中间态。
    s->publish();
    // D2：谱系从创建起恒非空（与身份快照同纪律），避免读侧空指针分支。
    s->lineage_.store(std::make_shared<lineage::Lineage>(), std::memory_order_release);
    boost::asio::co_spawn(deps.io, s->run(), boost::asio::detached);
    return s;
}

Shard::Shard(const Deps deps, Channel&& ch)
    : io_(deps.io), inbox_(std::move(ch)), authority_(deps.authority),
      session_applied_(std::move(deps.on_session_applied)),
      identity_applied_(std::move(deps.on_identity_applied)) {}

Shard::~Shard() {
    // 生命周期契约：io 停止（pool.stop()）先于分片析构；泵协程捕获 this，
    // 通道随 io 一并消亡（asio channel 无同步 close——不做半关闭）。
}

bool Shard::post(Mutation m) {
    // 通道签名 = void(ec, Mutation)：消息显式携带 ec 槽位（本版 asio try_send 无计数参数）。
    // 投递与 run() 的接收登记互斥（channel 非线程安全，见头文件 ch_mu_ 注释）。
    {
        std::lock_guard lk(ch_mu_);
        if (inbox_.try_send(boost::system::error_code{}, std::move(m))) return true;
    }
    const auto rejected = rejected_.fetch_add(1, std::memory_order_relaxed) + 1;
    OLY_LOG_WARN_RATE(31, 4, identity, "identity post reject total={}", rejected);
    return false;
}

void Shard::drain_once() {
    std::vector<Mutation> batch;
    batch.reserve(64);
    for (;;) {
        Mutation m;
        bool got = false;
        {
            std::lock_guard lk(ch_mu_);
            got = inbox_.try_receive([&](boost::system::error_code, Mutation v) {
                m = std::move(v);
                return true;
            });
        }
        if (!got) break;
        if (apply(m).has_value()) batch.push_back(std::move(m));
    }
    if (!batch.empty()) after_apply_batch(batch);
}

boost::asio::awaitable<void> Shard::run() {
    for (;;) {
        Mutation first;
        // 只在**登记接收者**时持锁，await 之前释放（跨 co_await 持锁 = 自杀）。
        {
            boost::system::error_code ec;
            auto op = [&] {
                std::lock_guard lk(ch_mu_);
                return inbox_.async_receive(
                    boost::asio::redirect_error(boost::asio::use_awaitable, ec));
            }();
            try {
                first = co_await std::move(op);
            } catch (const boost::system::system_error&) {
                co_return;   // 通道关闭 / io 停止
            }
            if (ec) co_return;
        }
        // 唤醒即批（01 §5）：收一件后非阻塞清空余量，整批只发布/持久一次。
        std::vector<Mutation> batch;
        batch.reserve(64);
        if (apply(first).has_value()) batch.push_back(std::move(first));
        for (;;) {
            Mutation next;
            bool got = false;
            {
                std::lock_guard lk(ch_mu_);
                got = inbox_.try_receive([&](boost::system::error_code, Mutation v) {
                    next = std::move(v);
                    return true;
                });
            }
            if (!got) break;
            if (apply(next).has_value()) batch.push_back(std::move(next));
        }
        if (!batch.empty()) after_apply_batch(batch);
    }
}

void Shard::after_apply_batch(const std::vector<Mutation>& batch) {
    applied_.fetch_add(batch.size(), std::memory_order_relaxed);
    publish(batch.size());   // 版本按 mutation 数推进，快照只复制一次
    // Every mutation is appended as its own compact event before any session that
    // references it is exposed. The callee may also checkpoint periodically; the
    // per-mutation append keeps the common path O(1) instead of O(registry size).
    // A failed append keeps the whole batch's sessions off the runtime (the caller
    // must not expose state that may not survive a restart).
    bool durable_identity = true;
    if (identity_applied_) {
        for (const auto& m : batch) {
            if (!identity_applied_(m)) durable_identity = false;
        }
    }
    if (!durable_identity) return;

    // D1：先发布再回调——会话 runtime 装配读身份快照时，新会话权限已可见。
    // 谱系同样按批做一次 COW：逐条复制整棵谱系是另一条 O(N²)。
    auto lineage = lineage_.load(std::memory_order_acquire);
    std::shared_ptr<lineage::Lineage> next_lineage;
    for (const auto& m : batch) {
        if (const auto* c = std::get_if<CreateSessionCmd>(&m); c != nullptr) {
            if (session_applied_) session_applied_(c->session);
            // D2：新建会话默认登记为谱系根（canon 用自身 id 占位——M0 世界观是文本，
            // P26 指针模型落地后由 canon 指针替换）。fork 节点由 ForkSessionCmd 登记。
            if (lineage != nullptr && lineage->node(c->session.id) == std::nullopt) {
                if (!next_lineage) next_lineage = std::make_shared<lineage::Lineage>(*lineage);
                if (next_lineage->register_root(c->session.id, c->session.id).has_value()) {
                    lineage = next_lineage;   // 同批后续创建看到前一条的登记
                }
            }
        } else if (const auto* f = std::get_if<ForkSessionCmd>(&m); f != nullptr) {
            // fork 已经在 apply 内登记谱系；这里只装配新会话 runtime。
            if (session_applied_) session_applied_(f->session);
        }
    }
    if (next_lineage) lineage_.store(std::move(next_lineage), std::memory_order_release);
}

Result<void> Shard::apply(const Mutation& m) {
    const auto idx = m.index();
    const auto r = std::visit(
        [this](const auto& cmd) -> Result<void> {
            using T = std::decay_t<decltype(cmd)>;
            if constexpr (std::is_same_v<T, AddPrincipalCmd>) {
                return registry().shard_add_principal(cmd.principal);
            } else if constexpr (std::is_same_v<T, AddPersonaCmd>) {
                return registry().shard_add_persona(cmd.id, cmd.owner, cmd.body);
            } else if constexpr (std::is_same_v<T, PublishCardCmd>) {
                const auto r = registry().shard_publish_card(cmd.persona, cmd.body);
                if (!r) return unexpected(r.error());
                return {};
            } else if constexpr (std::is_same_v<T, CreateSessionCmd>) {
                return registry().shard_create_session(cmd.session);
            } else if constexpr (std::is_same_v<T, AddMemberCmd>) {
                return registry().shard_add_member(cmd.session, cmd.who, cmd.role);
            } else if constexpr (std::is_same_v<T, SetRoleCmd>) {
                return registry().shard_set_role(cmd.session, cmd.who, cmd.role);
            } else if constexpr (std::is_same_v<T, ForkSessionCmd>) {
                // D2：谱系先校验（不写未来 / 深度 / 兄弟隔离），通过后才写权威表；
                // 任一步失败都不发布任何新状态——不留孤儿分支。
                auto next = std::make_shared<lineage::Lineage>(
                    *lineage_.load(std::memory_order_acquire));
                // API 已按会话的真实提交边界校验 offset；这里把水位带到父节点，
                // 否则 lineage 的 committed 恒为 0，所有 fork 都会被"不写未来"拒。
                // 只在 offset 更大时推进（单调），不引入第二个水位真相源。
                if (const auto parent_node = next->node(cmd.parent);
                    parent_node.has_value() && parent_node->committed_seq < cmd.offset_seq) {
                    const auto ar = next->advance(cmd.parent, cmd.offset_seq);
                    if (!ar) return unexpected(ar.error());
                }
                const auto fr = next->fork(cmd.parent, cmd.offset_seq, cmd.session.id,
                                           std::nullopt, cmd.sandbox);
                if (!fr) return unexpected(fr.error());
                if (const auto cr = registry().shard_create_session(cmd.session); !cr)
                    return unexpected(cr.error());
                lineage_.store(std::move(next), std::memory_order_release);
                return {};
            } else if constexpr (std::is_same_v<T, DiscardBranchCmd>) {
                auto next = std::make_shared<lineage::Lineage>(
                    *lineage_.load(std::memory_order_acquire));
                const auto dr = next->discard(cmd.branch);
                if (!dr) return unexpected(dr.error());
                lineage_.store(std::move(next), std::memory_order_release);
                return {};
            } else if constexpr (std::is_same_v<T, RecordIdempotencyCmd>) {
                // 纯持久事实，不改域状态；hook 负责写 Identity 流。
                return {};
            }
        },
        m);
    if (r.has_value()) {   // 变更受理（E1.3 黑盒）：op = variant 槽位（0=主体…5=角色）
        OLY_LOG_DEBUG(identity, "identity apply op={} ok=1", idx);
    }
    return r;
}

void Shard::publish(const uint64_t delta) {
    const auto v = version_.load(std::memory_order_relaxed) + delta;
    // P1-2：发布仍是 single atomic store；成员表由 DomainRegistry 以不可变块
    // 共享（未变会话零拷贝，变更会话写时复制）。旧快照读者继续持有旧块，
    // 不阻塞本 loop 写入，也不会观察到半更新状态。
    auto snap = std::make_shared<const domain::IdentitySnapshot>(registry().identity_snapshot(v));
    OLY_LOG_DEBUG(identity, "identity publish ver={} principals={} personas={}", v,
                  snap->principals.size(), snap->personas.size());
    snapshot_.store(std::move(snap), std::memory_order_release);
    version_.store(v, std::memory_order_release);
}

}   // namespace oly::identity
