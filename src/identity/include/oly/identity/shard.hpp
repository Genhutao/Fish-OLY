// OLY · identity —— 身份分片执行器（01 §1 / 02）：主体与身份流的可变状态
// 只属于本分片的 loop（单写者）；与会话域之间只有两种交互形态：
//   ① 有界通道受理变更命令（move-only 语义、满即拒 = 背压）
//   ② 只读版本化快照（atomic shared_ptr 无锁发布/读取，01 §1 I3 例外）
// 当前为单片执行器；按 principal_id hash 的多片路由尚未实现。
#pragma once

#include "oly/core/result.hpp"
#include "oly/domain/domain.hpp"
#include "oly/lineage/lineage.hpp"

#include <boost/asio/awaitable.hpp>
#include <boost/asio/experimental/channel.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/system/system_error.hpp>

#include <atomic>
#include <cstddef>
#include <memory>
#include <mutex>
#include <functional>
#include <string>
#include <variant>
#include <vector>

namespace oly::identity {

// 变更命令（04 §2 身份域动作子集；M0 形态 = 结构化命令，M1 换身份流事实事件驱动）
struct AddPrincipalCmd {
    domain::Principal principal;
};
struct AddPersonaCmd {
    domain::PrincipalId id;
    domain::PrincipalId owner;
    domain::CardBody body;
};
struct PublishCardCmd {
    domain::PrincipalId persona;
    domain::CardBody body;
};
struct CreateSessionCmd {
    domain::Session session;
};
struct AddMemberCmd {
    domain::SessionId session;
    domain::PrincipalId who;
    domain::SessionRole role;
};
struct SetRoleCmd {
    domain::SessionId session;
    domain::PrincipalId who;
    domain::SessionRole role;
};
// D2：fork = 谱系节点 + 权威会话插入（同一 Mutation，单写者 loop 内原子完成）。
struct ForkSessionCmd {
    domain::SessionId parent;
    uint64_t offset_seq = 0;
    domain::Session session;          // 新会话（成员由父链继承，事件不复制）
    bool sandbox = false;
};
struct DiscardBranchCmd {
    domain::SessionId branch;
};
// P1-7: node-level idempotency fact. It changes no domain state; it is encoded into
// the Identity stream so a restarted process can replay accepted legacy keys.
struct RecordIdempotencyCmd {
    std::string key;
    CommandId command;
    uint64_t epoch_ms = 0;
};

using Mutation = std::variant<AddPrincipalCmd, AddPersonaCmd, PublishCardCmd, CreateSessionCmd,
                              AddMemberCmd, SetRoleCmd, ForkSessionCmd, DiscardBranchCmd,
                              RecordIdempotencyCmd>;

class Shard {
public:
    struct Deps {
        boost::asio::io_context& io;
        std::size_t channel_capacity = 4096;   // 有界：满即拒（01 §4 背压点）
        // D0（docs/03-decisions.md 决策）：权威表由 Server 持有，分片只持引用。
        // 空 = 兼容形态（单测直连）；生产必须注入，否则仍是双源。
        domain::DomainRegistry* authority = nullptr;
        // D1：会话创建在身份分片 apply+publish 之后触发，用于把会话 runtime
        // 装配异步投递到所属会话 loop（跨 loop 单写者域，不由 API 线程直建）。
        std::function<void(const domain::Session&)> on_session_applied;
        // Durable identity mutation hook, after publish and before session assembly.
        // The callee encodes the mutation into the Identity stream (and may checkpoint).
        // false = the event was not accepted; the caller must not expose a session that
        // references identity state which may not survive a restart.
        std::function<bool(const Mutation&)> on_identity_applied;
    };

    // 在 deps.io 上 co_spawn 泵协程（须在 io 运行前入队或由其他线程触发均可）。
    // 堆式所有：协程帧捕获 this，禁止移动。
    static Result<std::unique_ptr<Shard>> create(Deps deps);
    ~Shard();
    Shard(const Shard&) = delete;
    Shard& operator=(const Shard&) = delete;

    // 跨线程受理变更：true = 已入队（最终一致地反映到快照）；false = 满（调用方限流重试）
    bool post(Mutation m);

    // 无锁读当前快照（C++20 atomic<shared_ptr>；快照不可变，读取方可长期持有）。
    // P1-2：快照内成员表是不可变共享块；旧读者继续持有旧块，后续发布不阻塞、
    // 也不原地改写它。
    std::shared_ptr<const domain::IdentitySnapshot> snapshot() const noexcept {
        return snapshot_.load(std::memory_order_acquire);
    }
    uint64_t snapshot_version() const noexcept {
        return version_.load(std::memory_order_acquire);
    }
    uint64_t applied() const noexcept { return applied_.load(std::memory_order_relaxed); }
    uint64_t rejected() const noexcept { return rejected_.load(std::memory_order_relaxed); }

    // 泵（供测试直驱；生产由 co_spawn 驱动）：清空通道内全部待处理变更并发布
    void drain_once();

    // D0：引导期写入权威表后主动发布一版快照（原镜像灌入被移除）。
    // 仅应在 Server::start() 冻结之前调用；分片自己 apply 时会自动 publish。
    void publish_now() { publish(); }

    // D1：装配期设置 / 析构前清除。只在 loop 内读取，设置在池启动前完成。
    void set_session_applied_hook(
        std::function<void(const domain::Session&)> hook) {
        session_applied_ = std::move(hook);
    }

    // D2：谱系只读投影。原子 shared_ptr，读侧无锁；写侧仅本分片 loop。
    std::shared_ptr<const lineage::Lineage> lineage_snapshot() const noexcept {
        return lineage_.load(std::memory_order_acquire);
    }

    boost::asio::io_context& io() const noexcept { return io_; }

private:
    using Channel = boost::asio::experimental::channel<void(boost::system::error_code, Mutation)>;

    Shard(Deps deps, Channel&& ch);

    boost::asio::awaitable<void> run();

    Result<void> apply(const Mutation& m);
    // D1：一批 apply 成功后统一收口——计数 + 一次发布 + 一次持久检查点 +
    // 会话建立回调。逐条发布/逐条写全量检查点会把批量建场放大成 O(N²)：
    // 100k 次创建 × 每次全表编码，既拖垮 CPU 也让身份流体积平方增长。
    void after_apply_batch(const std::vector<Mutation>& batch);
    // 版本号按已 apply 的 mutation 数推进；整批只复制/发布一次快照。
    void publish(uint64_t delta = 1);

    boost::asio::io_context& io_;
    Channel inbox_;
    // 通道操作序列化（关键）：asio `experimental::channel` **不是线程安全的**，
    // 而本通道天生跨线程用——生产者是 REST/其他 loop 线程（try_send），消费者是
    // 本分片 loop（run() 里 async_receive 登记）。两者并发改同一份内部链表时，
    // 实测后果不是崩溃而是**丢唤醒**：消息躺在队列里、泵协程却停在等待上，
    // 表现为 applied() 长时间落后（偶发 `applied==1` 而非 2）。
    // 解法 = 只把**通道状态转移**（登记/投递）互斥起来，绝不跨 co_await 持锁。
    mutable std::mutex ch_mu_;
    // D0：权威表引用优先；空时退回自有副本（测试直连形态）。
    // 引用不是所有权——Server 的 registry_ 生命期覆盖本分片（成员声明序保证）。
    domain::DomainRegistry* authority_;
    domain::DomainRegistry owned_registry_;
    domain::DomainRegistry& registry() noexcept {
        return authority_ != nullptr ? *authority_ : owned_registry_;
    }
    // D2：fork 的谱系登记与会话插入共用本 loop；COW 发布保证读者只看完整谱系。
    std::atomic<std::shared_ptr<const lineage::Lineage>> lineage_{};
    const domain::DomainRegistry& registry() const noexcept {
        return authority_ != nullptr ? *authority_ : owned_registry_;
    }
    std::atomic<std::shared_ptr<const domain::IdentitySnapshot>> snapshot_{};   // 空初版
    std::atomic<uint64_t> version_{0};
    std::atomic<uint64_t> applied_{0};
    std::atomic<uint64_t> rejected_{0};
    std::function<void(const domain::Session&)> session_applied_;
    std::function<bool(const Mutation&)> identity_applied_;
};

}   // namespace oly::identity
