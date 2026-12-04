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
    // 契约：**快照从创建起恒非空**。此前 snapshot_ 初值是空指针，只有第一条
    // mutation 落地才发布——于是「create 之后、drain 之前」的任何读都是空指针，
    // 而 API 侧 4 处（tokens/me/personas/send）直接 `snapshot()->xxx` 解引用，
    // 空快照即崩溃。发布 v1 空快照把这个窗口彻底消掉：读者永远拿到一份可用的
    // 一致视图（version=1，空表），而不是"存在但未初始化"的中间态。
    s->publish();
    boost::asio::co_spawn(deps.io, s->run(), boost::asio::detached);
    return s;
}

Shard::Shard(const Deps deps, Channel&& ch)
    : io_(deps.io), inbox_(std::move(ch)), authority_(deps.authority),
      session_applied_(std::move(deps.on_session_applied)) {}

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
    Mutation m;
    for (;;) {
        bool got = false;
        {
            std::lock_guard lk(ch_mu_);
            got = inbox_.try_receive([&](boost::system::error_code, Mutation v) {
                m = std::move(v);
                return true;
            });
        }
        if (!got) break;
        if (apply(m).has_value()) {
            after_apply(m);
        }
    }
}

boost::asio::awaitable<void> Shard::run() {
    for (;;) {
        Mutation m;
        // 只在**登记接收者**时持锁，await 之前释放（跨 co_await 持锁 = 自杀）。
        {
            boost::system::error_code ec;
            auto op = [&] {
                std::lock_guard lk(ch_mu_);
                return inbox_.async_receive(
                    boost::asio::redirect_error(boost::asio::use_awaitable, ec));
            }();
            try {
                m = co_await std::move(op);
            } catch (const boost::system::system_error&) {
                co_return;   // 通道关闭 / io 停止
            }
            if (ec) co_return;
        }
        // 唤醒即批（01 §5）：收一件后非阻塞清空余量
        if (apply(m).has_value()) {
            after_apply(m);
        }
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
            if (apply(next).has_value()) {
                after_apply(next);
            }
        }
    }
}

void Shard::after_apply(const Mutation& m) {
    applied_.fetch_add(1, std::memory_order_relaxed);
    publish();
    // D1：先发布再回调——会话 runtime 装配读身份快照时，新会话权限已可见。
    // 只在 CreateSessionCmd 成功路径触发；身份分片 loop 内调用，不阻塞 API 线程。
    if (const auto* c = std::get_if<CreateSessionCmd>(&m);
        c != nullptr && session_applied_) {
        session_applied_(c->session);
    }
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
            }
        },
        m);
    if (r.has_value()) {   // 变更受理（E1.3 黑盒）：op = variant 槽位（0=主体…5=角色）
        OLY_LOG_DEBUG(identity, "identity apply op={} ok=1", idx);
    }
    return r;
}

void Shard::publish() {
    const auto v = version_.load(std::memory_order_relaxed) + 1;
    auto snap = std::make_shared<const domain::IdentitySnapshot>(registry().identity_snapshot(v));
    OLY_LOG_DEBUG(identity, "identity publish ver={} principals={} personas={}", v,
                  snap->principals.size(), snap->personas.size());
    snapshot_.store(std::move(snap), std::memory_order_release);
    version_.store(v, std::memory_order_release);
}

}   // namespace oly::identity
