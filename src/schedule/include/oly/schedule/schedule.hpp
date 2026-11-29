// OLY · schedule —— 宿主级持久排程（P14，docs/14 §3 M2-6；提案 11 §3 / dsh schedule）。
//
// 问题：11 §3 的 schedule 是**会话投影**（排程表挂在投影上，随回滚/归档走）；
// 宿主级的定时任务（会话归档、迁移、跨会话剧本）没有归属、回执、追赶语义。
//
// 设计落点：
//   · 任务表存宿主（进程流/独立 shard 由宿主接线；本模块提供状态编解码），
//     字段 {id, owner, timing, target(payload), expected_revision}——
//     owner 与会话生命周期解耦：会话归档/迁移，任务仍在宿主手里。
//   · **管理写入与投递共用串行执行器**：本模块全部方法要求在同一条宿主
//     串行执行器上调用（单线程零锁，与 exec loop 对齐）；不做内部加锁。
//   · **回执只确认"命令已入会话队列"**：run_due 返回 Receipt（含 owner/due），
//     投递到会话 inbox 即回执成立；模型回复不构成回执——那是会话自己的
//     决策生命周期（P13），宿主排程不等它。
//   · **停机错过的间隔合并为一次最新投递**：EveryTicks 任务在时钟大跳后
//     只产生一条 Receipt（due = 网格上 ≤ now 的最新一拍），之后仍按原网格
//     走（不漂移、不补发历史间隔）。AtTick 绝对到点任务逐个投一次。
//   · **读任务不唤醒会话**：kind=Read 的 Receipt.wake=false——只随拍投递
//     （挂到会话队列的只读侧），轮式调度不给它开新拍。
//   · **变更发瞬态信令**：update/cancel 的成功返回即变更事实，瞬态信令
//     （WS 广播/刷新）由宿主接线层发，不入持久流。
//   · 乐观并发：变更须携带 expected_revision，不符即拒（归档/迁移期间的
//     并发变更竞争在执行器上串行化，但跨进程入口仍须防丢更新）。
//
// 时间类型裁剪：dsh 七种时间类型按 M2 需要收敛为两种虚拟拍类型
// （AtTick 绝对到点 / EveryTicks 间隔）；真实时间类型随宿主接线进 exec 层
// 再扩——本模块以"拍"为唯一时间轴，时钟跳跃语义由调用方注入 now_tick。
//
// 持久化：encode_state/restore 序列化整张任务表（含 last_delivered 游标）。
// 重启一致性靠游标持久化：恢复后 run_due 绝不重发已投区间（投递次数一致）。
#pragma once

#include "oly/codec/codec.hpp"
#include "oly/core/result.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace oly::schedule {

enum class TimeType : uint8_t { AtTick = 1, EveryTicks = 2 };
const char* time_type_name(TimeType t);

enum class TaskKind : uint8_t { Command = 1, Read = 2 };
const char* task_kind_name(TaskKind k);

struct Timing {
    TimeType type = TimeType::AtTick;
    uint64_t at_tick = 0;       // AtTick：绝对虚拟拍（到点投一次）
    uint64_t every_ticks = 0;   // EveryTicks：间隔（必须 > 0）
    uint64_t from_tick = 0;     // EveryTicks：网格锚点（首拍 = from + every）
};

struct Task {
    uint64_t id = 0;               // 宿主分配，单调递增
    std::string owner;             // 归属键（会话 key 或宿主实体；归档/迁移不丢）
    Timing timing;
    TaskKind kind = TaskKind::Command;
    std::string payload;           // 注入载荷（director 语义：narration/scene_event/ambient）
    uint64_t revision = 1;         // 乐观并发版本（每次成功变更 +1）
    uint64_t last_delivered = 0;   // 已投递的最新 due 拍（追赶合并依据；0 = 未投）
    bool cancelled = false;        // 作废（保留条目：审计需要，投递侧跳过）
};

struct Receipt {
    uint64_t task_id = 0;
    std::string owner;
    uint64_t due_tick = 0;    // 本次投递对应的应到拍（合并区间取最新）
    TaskKind kind = TaskKind::Command;
    bool wake = true;         // 读任务 = false：不唤醒会话
};

class ScheduleHost {
public:
    ScheduleHost() = default;

    // ── 管理写入（串行执行器上调用）────────────────────────────────────
    // 载荷校验：owner 非空、payload 非空、EveryTicks 的 every_ticks > 0。
    Result<Task> add(Task spec);
    // 乐观并发：expected_revision 不符 → seam 语境同款拒绝（schedule:stale-revision）。
    // 只允许改 timing（改载荷 = 取消 + 重加，语义不混淆）。
    Result<Task> update_timing(uint64_t id, uint64_t expected_revision, Timing timing);
    Result<Task> cancel(uint64_t id, uint64_t expected_revision);

    // ── 投递（串行执行器上调用；now_tick 可任意跳跃）───────────────────
    // 返回全部到点任务的回执。EveryTicks 大跳合并为一条（due=网格最新一拍），
    // AtTick 跳过区间内每个到点任务投一次。cancelled 任务不投。
    std::vector<Receipt> run_due(uint64_t now_tick);

    // ── 观测 ────────────────────────────────────────────────────────────
    std::optional<Task> find(uint64_t id) const;
    std::size_t live_count() const;          // 未作废任务数
    uint64_t next_id() const noexcept { return next_id_; }
    // 下一个即将到点的拍（调度器排程用；无活任务为 nullopt）
    std::optional<uint64_t> next_due_tick() const;

    // ── 持久化（重启恢复：游标随表走，投递次数跨重启一致）───────────────
    std::vector<std::byte> encode_state() const;
    static Result<ScheduleHost> restore(std::span<const std::byte> state);

private:
    std::vector<Task> tasks_;    // 按 id 升序（append-only 追加；作废不删）
    uint64_t next_id_ = 1;
};

}   // namespace oly::schedule
