#include "oly/schedule/schedule.hpp"

#include <algorithm>

namespace oly::schedule {

const char* time_type_name(const TimeType t) {
    switch (t) {
        case TimeType::AtTick: return "at_tick";
        case TimeType::EveryTicks: return "every_ticks";
    }
    return "unknown";
}

const char* task_kind_name(const TaskKind k) {
    switch (k) {
        case TaskKind::Command: return "command";
        case TaskKind::Read: return "read";
    }
    return "unknown";
}

namespace {

// 校验 timing：EveryTicks 必须带正间隔（0 间隔 = 事件风暴，拒绝）。
bool timing_valid(const Timing& t) {
    if (t.type == TimeType::AtTick) return true;
    return t.type == TimeType::EveryTicks && t.every_ticks > 0;
}

}   // namespace

Task* find_mut(std::vector<Task>& tasks, const uint64_t id) {
    // tasks 按 id 升序（追加即有序）
    const auto it = std::lower_bound(tasks.begin(), tasks.end(), id,
                                     [](const Task& t, uint64_t v) { return t.id < v; });
    return (it != tasks.end() && it->id == id) ? &*it : nullptr;
}

Result<Task> ScheduleHost::add(Task spec) {
    if (spec.owner.empty()) return unexpected(err("schedule:empty-owner", "任务归属不能为空"));
    if (spec.payload.empty()) return unexpected(err("schedule:empty-payload", "载荷不能为空"));
    if (!timing_valid(spec.timing))
        return unexpected(err("schedule:bad-timing", "EveryTicks 间隔必须 > 0"));
    spec.id = next_id_++;
    spec.revision = 1;
    spec.last_delivered = 0;
    spec.cancelled = false;
    tasks_.push_back(spec);   // id 单调 → 有序性保持
    return tasks_.back();
}

Result<Task> ScheduleHost::update_timing(const uint64_t id, const uint64_t expected_revision,
                                         const Timing timing) {
    Task* t = find_mut(tasks_, id);
    if (t == nullptr) return unexpected(err("schedule:no-task", "任务不存在"));
    if (t->cancelled) return unexpected(err("schedule:cancelled", "任务已作废，不可变更"));
    if (t->revision != expected_revision)
        return unexpected(err("schedule:stale-revision", "revision 过期（乐观并发拒绝）"));
    if (!timing_valid(timing))
        return unexpected(err("schedule:bad-timing", "EveryTicks 间隔必须 > 0"));
    t->timing = timing;
    ++t->revision;
    return *t;
}

Result<Task> ScheduleHost::cancel(const uint64_t id, const uint64_t expected_revision) {
    Task* t = find_mut(tasks_, id);
    if (t == nullptr) return unexpected(err("schedule:no-task", "任务不存在"));
    if (t->cancelled) return unexpected(err("schedule:cancelled", "任务已作废"));
    if (t->revision != expected_revision)
        return unexpected(err("schedule:stale-revision", "revision 过期（乐观并发拒绝）"));
    t->cancelled = true;   // 保留条目：审计与"考古"需要，投递侧跳过
    ++t->revision;
    return *t;
}

std::vector<Receipt> ScheduleHost::run_due(const uint64_t now_tick) {
    std::vector<Receipt> out;
    for (Task& t : tasks_) {
        if (t.cancelled) continue;
        const bool wake = (t.kind == TaskKind::Command);
        if (t.timing.type == TimeType::AtTick) {
            // 绝对到点：到过即游标锁定，时钟回拨/重启都不重发
            if (t.last_delivered == t.timing.at_tick) continue;
            if (t.timing.at_tick > now_tick) continue;
            t.last_delivered = t.timing.at_tick;
            out.push_back(Receipt{t.id, t.owner, t.timing.at_tick, t.kind, wake});
            continue;
        }
        // EveryTicks：网格 = anchor + k*every；停机错过的间隔合并为一次最新投递
        const uint64_t anchor = t.timing.from_tick;
        const uint64_t first = anchor + t.timing.every_ticks;
        if (now_tick < first) continue;
        const uint64_t latest =
            anchor + ((now_tick - anchor) / t.timing.every_ticks) * t.timing.every_ticks;
        // 游标语义：0 = 未投过（首拍从网格第一拍起）；否则必须严格超过已投拍
        const uint64_t cursor = (t.last_delivered != 0) ? t.last_delivered : anchor;
        if (latest <= cursor) continue;
        t.last_delivered = latest;
        out.push_back(Receipt{t.id, t.owner, latest, t.kind, wake});
    }
    return out;
}

std::optional<Task> ScheduleHost::find(const uint64_t id) const {
    const Task* t = find_mut(const_cast<std::vector<Task>&>(tasks_), id);
    if (t == nullptr) return std::nullopt;
    return *t;
}

std::size_t ScheduleHost::live_count() const {
    std::size_t n = 0;
    for (const Task& t : tasks_) {
        if (!t.cancelled) ++n;
    }
    return n;
}

std::optional<uint64_t> ScheduleHost::next_due_tick() const {
    std::optional<uint64_t> best;
    for (const Task& t : tasks_) {
        if (t.cancelled) continue;
        std::optional<uint64_t> due;
        if (t.timing.type == TimeType::AtTick) {
            if (t.last_delivered == t.timing.at_tick) continue;   // 已投完
            due = t.timing.at_tick;
        } else {
            const uint64_t cursor =
                (t.last_delivered != 0) ? t.last_delivered : t.timing.from_tick;
            due = cursor + t.timing.every_ticks;
        }
        if (!best || *due < *best) best = due;
    }
    return best;
}

std::vector<std::byte> ScheduleHost::encode_state() const {
    codec::Encoder e;
    e.u32(static_cast<uint32_t>(tasks_.size()));
    for (const Task& t : tasks_) {
        e.u64(t.id);
        e.text(t.owner);
        e.u8(static_cast<uint8_t>(t.timing.type));
        e.u64(t.timing.at_tick);
        e.u64(t.timing.every_ticks);
        e.u64(t.timing.from_tick);
        e.u8(static_cast<uint8_t>(t.kind));
        e.text(t.payload);
        e.u64(t.revision);
        e.u64(t.last_delivered);
        e.u8(t.cancelled ? 1 : 0);
    }
    e.u64(next_id_);
    return std::move(e).take();
}

Result<ScheduleHost> ScheduleHost::restore(const std::span<const std::byte> state) {
    codec::Decoder d(state);
    ScheduleHost host;
    const auto count = d.u32();
    host.tasks_.reserve(count);
    for (uint32_t i = 0; i < count && d.ok(); ++i) {
        Task t;
        t.id = d.u64();
        t.owner = d.text();
        t.timing.type = static_cast<TimeType>(d.u8());
        t.timing.at_tick = d.u64();
        t.timing.every_ticks = d.u64();
        t.timing.from_tick = d.u64();
        t.kind = static_cast<TaskKind>(d.u8());
        t.payload = d.text();
        t.revision = d.u64();
        t.last_delivered = d.u64();
        t.cancelled = d.u8() != 0;
        if (!d.ok()) break;
        // 损坏防御：id 有序、timing 合法（游标结构是投递一致性的根基，宁拒勿猜）
        if (t.timing.type == TimeType::EveryTicks && t.timing.every_ticks == 0)
            return unexpected(err("schedule:corrupt-state", "恢复失败：间隔任务 every=0"));
        if (!host.tasks_.empty() && host.tasks_.back().id >= t.id)
            return unexpected(err("schedule:corrupt-state", "恢复失败：id 无序"));
        host.tasks_.push_back(std::move(t));
    }
    if (!d.ok()) return unexpected(err("schedule:corrupt-state", "恢复失败：" + d.error().message));
    host.next_id_ = d.u64();
    if (!d.ok()) return unexpected(err("schedule:corrupt-state", "恢复失败：" + d.error().message));
    if (d.remaining() != 0)
        return unexpected(err("schedule:corrupt-state", "恢复失败：状态尾部多余字节"));
    return host;
}

}   // namespace oly::schedule
