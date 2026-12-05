// OLY · session —— 快照协议（05 §5 / P20 版本治理，docs/04-engineering.md）：每流一快照文件。
//   文件 = [magic "OLYSNAP1"][u16 ver][u32 body_len][32B sha256(body)][body]
//     body v1 = {u64 seq}{u64 ticks}{u32 count}{(u64 seq,text)*}
//     body v2 = {u64 seq}{u64 ticks}{u32 count}{(u64 seq,ulid actor,text)*}
//   版本治理（P20 M1 形态）：相邻 upcaster 链（v1→v2，actor 未知置 nil——锚前消息
//   不回感知窗口的 M0 简化随 v2 消除）；写端 = tmp 文件 → rename 原子发布
//   （"writer→finalized" 两记录；released = 读端 upcaster 兼容窗内退役旧版）。
//   全量元数据记录（manifest 日志）由 PG 归档层承载。
//   落后于 head 永远合法（重放补缺口）；损坏/半写跳过取更旧；全部损坏 → 全量重放兜底。
//
//   ── R5 枚举淘汰窗口（docs/04-engineering.md R5）─────────────────────────
//   相邻 upcaster 是**必要**的历史兼容冗余（不能合并，不能删一半），但它
//   **不是永久**的：每一条升级分支都是一份需要长期维护的代码路径。淘汰判据与动作：
//     ① 判据（可观测）：上报告 `session.snapshot.upcast` WARN （load 命中时打印
//        ver 与路径）连续一个发布周期为零；实证 = 部署目录里已无旧版
//        快照文件（`snap-*.bin` 的 ver 字段可直接读）。
//     ② 动作：提高 `kMinReadableVer` 到新下沿 → 删掉对应 upcaster 分支与
//        其固定用例（`test_snapshot_replay` 的 v1 夹具）。**不要只删分支不提下沿**：
//        那样旧文件会被当成"全部损坏"静默退到全量重放——性能退化却没有报警。
//     ③ 现状：v1 仍在窗内（已知有 v1 夹具与旧部署目录）；v1 的
//        upcast 路径已加 WARN，下一个大版本更新时重新评估。
#pragma once

#include "oly/core/id.hpp"
#include "oly/core/result.hpp"
#include "oly/domain/domain.hpp"
#include "oly/session/scoring_state.hpp"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace oly::session {

struct SnapshotData {
    uint64_t seq = 0;     // 快照锚：含此 seq 的投影（= 拍快照时的 committed_seq）
    uint64_t ticks = 0;   // 拍计数（会话流）
    ContentId body_hash;
    std::vector<domain::Msg> messages;   // 投影（E2.1 单源形态：seq/actor/text）
    // P31 v3：在场模式（快照态）。键 = ulid_key(principal)（与 Session::presence 同键，
    // 8 字节前缀足够在本会话内定位，不必存完整 ULID）。
    // 锚之后的变化由 presence.mode_changed 事件重放补上；锚之前的不重放，
    // 所以必须随快照走，否则"独处中的角色"重启后会莫名回到社交。
    std::vector<std::pair<uint64_t, domain::Presence>> presence;
    // v4：角色驱动态（P2）。键 = ulid_key(principal)，按 key 升序写（字节稳定）。
    // 这些数不可从事实流重算（见 scoring_state.hpp 头注），不随快照走就等于
    // "重启后角色满血"——决策成本项与提示板 state 槽会一起变，产出的 prompt 也不同。
    std::vector<std::pair<uint64_t, ScoringState>> scoring;
};

// 拍快照：写 snap-{seq:016}.bin（tmp→rename 原子发布），返回内容哈希（清单锚）。
Result<ContentId> write_snapshot(const std::filesystem::path& dir, const SnapshotData& snap);

// 取最新有效快照（旧版本经 upcaster 读入等价）；无快照（或全部损坏）→ nullopt。
Result<std::optional<SnapshotData>> load_latest_snapshot(const std::filesystem::path& dir);

}   // namespace oly::session
