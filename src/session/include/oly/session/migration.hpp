// OLY · session —— L1 迁移事实（05 §6 / docs/03 §4）：事件名、规范载荷、状态指纹。
//
// 两条事实都在**会话流**里（不另开流）：迁移是会话自身的历史，读写同一条流才
// 能保证 seq 连续、哈希链不断——另开流会让"这个会话搬过几次"散落在两处。
//
// 它们不改投影：重放遇到未知事件按忽略处理，所以 `session.migrate.*` 只提供
// 审计与核对能力（谁在何时把会话从哪个 loop 搬到哪个 loop、搬的是不是同一份状态），
// 不承担状态重建职责——可交接状态按设计就不进事件流（见 MigratableState 注释）。
#pragma once

#include "oly/core/id.hpp"
#include "oly/session/session_runtime.hpp"

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace oly::session::migration {

inline constexpr const char* kMigrateOut = "session.migrate.out";
inline constexpr const char* kMigrateIn = "session.migrate.in";

// out 载荷：cutoff_seq(u64) | target_loop(u32) | state_digest(32)
struct OutPayload {
    uint64_t cutoff_seq = 0;   // 交出时的最后已提交 seq（= out 事实的前一条）
    uint32_t target_loop = 0;  // 目标 loop 分片号
    ContentId state_digest{};  // 交接状态指纹
};

// in 载荷：cutoff_seq(u64) | from_loop(u32) | state_digest(32)
// cutoff 与 digest 必须与 out 逐字相同——不同即"搬错了"，审计能一眼看出。
struct InPayload {
    uint64_t cutoff_seq = 0;
    uint32_t from_loop = 0;
    ContentId state_digest{};
};

std::vector<std::byte> encode_out(const OutPayload& p);
std::vector<std::byte> encode_in(const InPayload& p);
std::optional<OutPayload> decode_out(std::span<const std::byte> raw);
std::optional<InPayload> decode_in(std::span<const std::byte> raw);

// 关键字段指纹（规范编码 → sha256），用于两侧核对"搬的是同一份状态"。
//
// 覆盖：幂等集（**有序**）、两道队列的命令身份与载荷（id/action/actor/text/
// read_seq/from_seq/director_kind/inbox_target）、审阅候选（条数 + 目标指纹 + op）、
// reflection 游标（persona/full/fact_count/tail/pending 条数）、生命周期与游标
// （turn/step/context_only/manual_step/perceived_seq）与时钟/时间点。
//
// 不覆盖 pending_facts：迁移前必须为空（否则与目标侧 in 事实争 seq），由协议拒绝。
// 不覆盖记忆正文（LongTermEntry）：它属记忆册、跨流共享，两侧本来就指向同一份。
ContentId digest_migratable(const MigratableState& s);

}   // namespace oly::session::migration
