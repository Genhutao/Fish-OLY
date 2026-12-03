// OLY · session · canon —— Canon 版本指针与在线切换（P26，docs/14 §3 M2-7；
// 提案 §4.6 P26 / dsh fork 存父前缀 / 03 §4 已具备祖先链与绑定封存）。
//
// 问题：Canon 不可变是对的，但"改世界观只能 fork"把一次运营规则更新变成
// 世界分裂。
//
// 设计落点（提案原文）：
//   · Canon 仍是不可变 blob：切换**不产生新 canon 内容**，只移动指针。
//   · 会话持 `canon_cid` **指针**：`canon.switched{target, reason, at_seq, by}`
//     （Owner/Admin 权限在准入管线裁决——本模块只管指针状态机与生效语义）。
//   · **只有 seq > at_seq 的决策用新 canon**：effective_at(seq) = 最后一条
//     at_seq < seq 的切换目标；历史 message 保留原 canon——消息事件在
//     append-only 日志中本就不携带 canon 字段，旧 seq 的解释权不被追改。
//   · **旧版本永不删**：history 追加-only；回滚 = 再写一条 switch 回旧值
//     （机制上就是又一次普通切换，无特殊路径）。
//   · **默认关闭**（产品选择开启）：flag 关闭时 switch 命令在会话层直接
//     denial（cmd.denied / canon:switch-disabled），事件流零影响——关闭态
//     与既有黄金流逐字节一致。
//   · 角色一致性靠 Identity/Canon 地板槽与黄金锚点回归保证（裁剪原文）。
//
// 线程契约：属会话单写者域，串行访问。
#pragma once

#include "oly/core/id.hpp"
#include "oly/core/result.hpp"

#include <string>
#include <vector>

namespace oly::session::canon {

// 一条切换记录（canon.switched 事实的内存形态；append-only，永不删）
struct SwitchRecord {
    uint64_t at_seq = 0;      // 切换位点：只有 seq > at_seq 用新 canon
    std::string target;       // 新 canon 内容（M0 直存文本；blob 化随 canon_cid 接入）
    std::string reason;       // 切换原因（审计）
    PrincipalId by{};         // 操作者（Owner/Admin，权限面已在准入裁决）
};

class Pointer {
public:
    explicit Pointer(std::string initial) : initial_(std::move(initial)) {}

    // 产品开关：默认关闭。关闭态 apply_switch 一律拒绝（会话层据此写 denial）。
    void set_enabled(const bool on) noexcept { enabled_ = on; }
    bool enabled() const noexcept { return enabled_; }

    // 记录一次切换。权限（Owner/Admin）与 flag 检查在调用方（会话准入管线）；
    // 本函数只负责指针状态机：目标非空 + 位点单调（at_seq 严格递增——
    // 同拍二次切换是误用，拒绝）。
    Result<const SwitchRecord*> apply_switch(const uint64_t at_seq, std::string target,
                                             std::string reason, const PrincipalId by) {
        if (!enabled_)
            return unexpected(err("canon:switch-disabled", "canon 切换未启用（产品开关关闭）"));
        if (target.empty())
            return unexpected(err("canon:empty-target", "切换目标不能为空"));
        if (!history_.empty() && at_seq <= history_.back().at_seq)
            return unexpected(err("canon:stale-seq", "切换位点必须严格递增"));
        history_.push_back(SwitchRecord{at_seq, std::move(target), std::move(reason), by});
        return &history_.back();
    }

    // seq 生效 canon：最后一次 at_seq < seq 的切换目标；无切换 → 初始 canon。
    // 等于切换位点本身的 seq 仍用旧 canon（"只有 seq > at_seq 才用新的"）。
    const std::string& effective_at(const uint64_t seq) const {
        const SwitchRecord* last = nullptr;
        for (const SwitchRecord& r : history_) {
            if (r.at_seq < seq) last = &r;
        }
        return last != nullptr ? last->target : initial_;
    }

    const std::string& initial() const noexcept { return initial_; }
    const std::vector<SwitchRecord>& history() const noexcept { return history_; }   // 永不删

    // 恢复：用事件流折叠出的（初始 canon + 完整历史）重建指针。
    // **与产品开关无关**——恢复不是切换动作，关闭态的历史也必须复原，
    // 否则重启后 effective_at 会对任何 seq 都返回最新 canon（时间旅行篡改叙事）。
    // 位点必须严格递增（effective_at 的哨兵前提）；不满足说明事件流损坏，
    // 整批拒绝而不是塞进去——宁缺不猜。
    Result<void> restore(std::string initial, std::vector<SwitchRecord> history) {
        for (std::size_t i = 1; i < history.size(); ++i) {
            if (history[i].at_seq <= history[i - 1].at_seq) {
                return unexpected(err("canon:bad-history", "switch history not increasing"));
            }
        }
        initial_ = std::move(initial);
        history_ = std::move(history);
        return {};
    }

private:
    std::string initial_;
    std::vector<SwitchRecord> history_;
    bool enabled_ = false;
};

}   // namespace oly::session::canon
