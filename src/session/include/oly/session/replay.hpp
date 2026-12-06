// OLY · session —— 启动重放（05 §6）：最近快照 → 载入投影 → seq+1 重放补缺口；
// 无快照 → 全量重放（确定性 fold 事实事件）。会话迁移（换 loop/换节点）走同一份代码。
// fold 只折事实域：message.appended → 投影/感知缓冲；created/tick/denial 不改投影。
// 幂等集跨重启重建（04 §5 恰一次准入的事件侧来源：envelope.command）。
#pragma once

#include "oly/core/id.hpp"
#include "oly/core/result.hpp"
#include "oly/domain/domain.hpp"
#include "oly/events/envelope.hpp"
#include "oly/logdb/stream_log.hpp"
#include "oly/memory/memory.hpp"
#include "oly/session/canon.hpp"
#include "oly/session/snapshot.hpp"

#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <unordered_set>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace oly::session {

struct MessageReceipt {
    CommandId id;
    domain::PrincipalId actor;
    ContentId digest;
    uint64_t seq;
};

constexpr std::size_t kDurableReceiptsPerSession = 4096;
constexpr uint8_t kMessageReceiptVersion = 1;

// A successful empty result denotes a legacy message (no receipt trailer).
Result<std::optional<ContentId>> decode_message_receipt(const events::EventEnvelope& e);

struct Recovered {
    uint64_t head_seq = 0;             // 下一待写 seq（= 最后已提交 + 1）
    uint64_t ticks = 0;                // 拍计数（事件 tick 最大值）
    std::vector<domain::Msg> messages;                        // 事实投影（单源形态）
    std::vector<CommandId> command_ids;                       // 幂等集重建
    std::vector<std::pair<uint64_t, std::vector<std::byte>>> config_patches;   // (seq, patch)，08 §1
    std::unordered_set<uint64_t> recalled_seqs;               // message.recalled 标记集（04 §2）
    std::vector<std::pair<uint64_t, uint64_t>> tick_seq;      // (tick, seq) 轨迹（回滚重算 ticks）
    uint64_t superseded_from = 0;                             // 回滚水位（11 §4；0 = 未回滚）
    bool paused = false;                                      // director.paused（11 §2）
    bool frozen = false;                                      // pause full（只读冻结）
    // P23 完整层：durable 前沿（最近一条非 shadow 事实的 seq）——shadow 保留窗锚点。
    // 恢复后必须精确复原，否则"窗口外已剪除"的判定会漂移（多报或少报剪除）。
    uint64_t durable_head = 0;
    // P05：有效视图 = fold(append / replace)。压缩窗以 board.compact.summary 的
    // shadowed_seqs 表达：被替换的原文从投影移除，摘要消息本身（message.appended）留下。
    // 日志仍全量留存（可审计、可考古），重建走同一 fold → effective_view 一致。
    std::vector<uint64_t> shadowed_seqs;
    // P05 崩溃检测：有 start 无 end/recovered = 上次进程在压缩中途死掉。
    // 0 = 无遗留；非 0 = 遗留 start 的 seq（调用方补写 board.compact.recovered 清锁）。
    uint64_t dangling_compaction = 0;
    // P32 虚拟时钟：rate 由 clock.set_rate 折叠、skipped 由 clock.skipped 折叠；
    // virtual_tick 取**最近一条携带绝对虚拟拍号的事件**（clock.skipped / decision.recorded
    // 尾部）。恢复语义是"从最后锚点继续"，不是"逐拍重算"——虚拟时间不需要在重启时
    // 精确到拍，但快进留下的跳变必须原样复原（否则 2 天的跳过会被当成 2 天的执行）。
    uint32_t rate_milli = 1000;
    uint64_t virtual_tick = 0;
    uint64_t skipped_total = 0;
    uint8_t clock_scope = 0;
    // P31 在场模式：presence 是快照态，但**迁移**有事件（presence.mode_changed）。
    // 重放折叠迁移即可复原"谁在独处/谁已休眠"，不需要把整张表塞进每条快照。
    std::unordered_map<uint64_t, domain::Presence> presence;
    bool dormant = false;   // world.dormant_entered 出现过（会话整体休眠中）
    // P26：锚后发生过 canon 切换 → 最后一次切换目标（无切换 = nullopt）。
    // 恢复方据此把注册表 canon 复原到最新目标（历史 message 不携带 canon 字段）。
    std::optional<std::string> canon;
    // R8：**初始 canon**（session.created 的开篇载荷）。只记"最新目标"是不够的——
    // Pointer 需要 initial 才能回答"早于第一次切换的 seq 当时是什么 canon"。
    std::string canon_initial;
    // R8：完整切换历史（at_seq / target / reason / by）。恢复必须复原它，
    // 否则 history 为空 → effective_at 对任何 seq 都返回最新 canon。
    std::vector<canon::SwitchRecord> canon_history;

    // 记忆审阅（memory.reviewed）：人工覆盖层。恢复期以"待挂覆盖"入册——候选由
    // attach 时的反思重算产出，覆盖按内容指纹自动挂接（02 §5.4 重建协议：
    // 人工劳动永不丢失，与候选产出顺序无关）。
    std::vector<std::pair<ContentId, memory::Review>> reviews;
    std::vector<MessageReceipt> message_receipts;   // Strict startup, in event order.
};

// store：本会话流（读端校验，末尾对齐 committed 游标）。snap 为空 → 从创世全量重放。
Result<Recovered> recover(const logdb::StreamLog& store, std::optional<SnapshotData> snap,
                          bool durable_message_receipts = false);

// 时间旅行 / 考古视图：只折 seq <= at_seq 的事实，得到该位点的历史投影。
// 与 recover() **共用同一 fold**（只读投影不是第二真相源）：从创世读全链、
// 忽略快照（快照是当前态，含 at_seq 之后的内容）、seq > at_seq 的事件不折，
// 末尾不做 committed 锚校验（历史位点本就落后于完成游标）。
// at_seq 超出完成游标时夹到尾部（= 当前态）；这是"要历史但没有那么远"的诚实降级。
// 返回的 head_seq = 实际折到的最后 seq + 1（= at_seq+1 或流尾+1）。
Result<Recovered> recover_at(const logdb::StreamReader& store, uint64_t at_seq);

}   // namespace oly::session
