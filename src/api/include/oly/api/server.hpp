// OLY · api —— 服务器装配（10）：REST（命令与查询）+ WS（事件流）的唯一入口。
// M0 最小面（13 §1"API 最小集"）：
//   REST: auth/tokens · me · personas 查询/创建 · sessions 查询 · messages 读写 ·
//         read 游标推进 · commands 状态（幂等键同源）
//   WS:   /v1/stream —— subscribe(since 重放→sync) / event 实时 / signal 瞬态信令 /
//         ping-pong。slow_consumer 断开 + last_seq（01 §4 背压）。
// 已知 M0 限制（M1 换型）：会话创建走引导装配（POST /v1/sessions 未开放——
// 需身份流驱动的结构化注册表变更）；WS 心跳定时器、订阅鉴权 ACL 静态登记。
#pragma once

#include "oly/api/auth.hpp"
#include "oly/config/config.hpp"
#include "oly/domain/domain.hpp"
#include "oly/exec/loop_pool.hpp"
#include "oly/memory/memory.hpp"
#include "oly/memory/memory_writer.hpp"
#include "oly/relation/relation.hpp"
#include "oly/exec/writer_lane.hpp"
#include "oly/identity/shard.hpp"
#include "oly/session/shard.hpp"
#include "oly/session/snapshot_writer.hpp"
#include "oly/session/toolhost.hpp"
#include "oly/tool/builtin_tools.hpp"
#include "oly/tool/tool_executor.hpp"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>

namespace oly::api {

struct ServerConfig {
    std::string bind = "127.0.0.1";
    uint16_t port = 0;   // 0 = 临时端口（测试）
    std::filesystem::path store_root = "data/seg";
    std::filesystem::path snapshot_root = "data/snap";
    std::size_t session_loops = 2;
    std::size_t api_io_threads = 2;   // E3.3 api io 池（acceptor 独占 io0 + 连接散列分片）
    uint64_t tick_period_ms = 100;
    std::size_t ws_outbound_capacity = 256;   // 每订阅者有界缓冲（01 §4 背压）
    // 组提交车道（P1 上限参数化：此前硬编码 128/2ms）。capacity 满即拒批
    // → 会话拍间重试；coalesce_ms 是聚合窗（挂起时长上界构成项）。
    std::size_t writer_capacity = 128;
    uint32_t writer_coalesce_ms = 2;
    // 网关上限（R3：此前 server_main 恒传 Caps{} 默认值，部署期无法定容）。
    // 在途上限无界 = 队列搬进内存；重试/换号是放大故障的手段，必须封顶。
    std::size_t gw_max_inflight = 256;
    uint32_t gw_max_switch = 2;
    // R2 周期快照：period = 0 关闭（只留停机快照）。keep = 每会话保留份数
    // （最新一份损坏时仍可回退，同时避免磁盘随拍数单调增长）。
    uint32_t snapshot_period_ms = 30000;
    std::size_t snapshot_keep = 3;
    // 记忆册条目上界（0 = 不限）：超界时丢最旧的失效条（残窗链的考古层），
    // 活跃条与保留窗内的时间旅行不受影响。
    std::size_t memory_max_entries = 200000;
    // R4 运营下发：平台包络（启动期从 OLY_ENVELOPE_FILE 读入，缺省 = 进程内常量）。
    // **同一份**包络贯穿会话预检与 finalize——两处取不同源会让"承诺边界"与
    // "实际钳制"分歧（§6.11 的教训）。
    config::Envelope envelope{};
    // 技能清单（部署下发，OLY_SKILLS_FILE；空 = Skills 槽缺席）。
    // 只描述"模型能调用什么"，不伪造实现：清单里的技能必须有对应工具声明，
    // 否则模型会按清单去调用不存在的工具。
    std::vector<skill::Skill> skills{};
};

class Server {
public:
    // 堆式装配（io 线程/锁成员不可移动；协程与 sink 捕获要求地址稳定）
    static Result<std::unique_ptr<Server>> create(ServerConfig cfg = {});
    ~Server();

    // ── 引导期（start 前调用；单线程）─────────────────────────────
    domain::DomainRegistry& registry() noexcept { return registry_; }
    Auth& auth() noexcept { return *auth_; }
    identity::Shard& identity_shard() noexcept { return *identity_; }
    // 长期记忆册（跨会话共享；记忆是事实流的确定性派生，不单独持久化）
    memory::Store& memory() noexcept { return memory_; }
    // 工具面：声明集合 + 执行器（生产 attach 的入口；空声明集 = 工具面关闭）
    session::ToolHost& tool_host() noexcept { return tool_host_; }
    tool::ToolRegistry& tool_registry() noexcept { return tool_registry_; }
    // 技能目录（只读；生产挂着 StaticProvider 时快照恒完整）
    const skill::Catalog& skill_catalog() const noexcept { return skill_catalog_; }
    // 关系路派生索引快照（随 View 换手在写者线程重建；无锁读）。
    std::shared_ptr<const relation::RelationIndex> relation() const noexcept {
        return relation_index_.load(std::memory_order_acquire);
    }
    session::Host& bootstrap_host();   // 装配多 loop 会话宿主（幂等）
    void allow(domain::SessionId sid, domain::PrincipalId who);   // 订阅 ACL 登记

    // ── 运行期 ─────────────────────────────────────────────────────
    Result<uint16_t> start();   // 绑定监听，返回实际端口（临时端口场景）
    void stop() noexcept;

    const ServerConfig& config() const noexcept { return cfg_; }

    struct Impl;   // http/ws 状态（public 仅为自由函数具名；成员全私有）
    std::unique_ptr<Impl> impl_;

private:
    Server() = default;

    ServerConfig cfg_;
    std::unique_ptr<exec::LoopPool> session_pool_;
    std::unique_ptr<exec::LoopPool> identity_pool_;
    std::unique_ptr<exec::WriterPool> writer_lane_;   // Wave 2：按 store 分片的写池
    domain::DomainRegistry registry_;
    std::unique_ptr<identity::Shard> identity_;
    std::optional<session::Host> host_;
    // R2 周期快照写者：声明在 host_ 之后 → 析构先于 host_（分片析构不再触达它）。
    // 停机序里 Server::stop 会先 wait_idle 排空队列（含 quiesce 拍的那批）。
    std::unique_ptr<session::SnapshotWriter> snapshot_writer_;
    memory::Store memory_;
    // 声明先于 writer：析构逆序保证 writer 先 join，索引后消亡。
    std::atomic<std::shared_ptr<const relation::RelationIndex>> relation_index_{
        std::make_shared<const relation::RelationIndex>()};
    // 声明在 memory_ 之后 → 析构先于 store（writer 停机 join 时 store 仍存活）。
    // 工具面（P15/P17）：生产默认启用。内置工具是**代码注册的纯函数**
    // （Isolation::InProcess），部署清单进来的工具默认 External——没有沙箱后端时
    // 一律 fail-closed，不会因为"忘了接后端"就裸跑。
    tool::ToolRegistry tool_registry_;
    sandbox::Gate tool_gate_;
    tool::ToolExecutor tool_executor_{tool_registry_, tool_gate_};
    session::ToolHost tool_host_;
    skill::Catalog skill_catalog_;   // 部署清单来源；空表 = 目录可用但无技能
    memory::MemoryWriter memory_writer_{memory_};
    std::unique_ptr<Auth> auth_;
};

}   // namespace oly::api
