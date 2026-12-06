#include "oly/exec/writer_lane.hpp"

#include <oly/logdb/shared_journal.hpp>

#include <algorithm>
#include <cstdint>
#include <span>
#include <string_view>
#include <utility>

namespace oly::exec {
namespace {

constexpr auto no_batch = static_cast<std::size_t>(-1);

struct Domain {
    WriteTarget target;
    std::size_t first = no_batch;
    std::size_t last = no_batch;
    bool pending = false;
};

const void* target_address(const WriteTarget& target) noexcept {
    if (const auto* store = std::get_if<logdb::SegmentStore*>(&target)) return *store;
    if (const auto* journal = std::get_if<logdb::JournalWriteTarget>(&target)) return journal->domain;
    return nullptr;
}

// 物理对象指针 → lane / 分组桶。不用裸指针取模，以免对齐位造成集中。
std::size_t mix_ptr(const void* p) noexcept {
    auto v = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(p));
    v >>= 4;
    v ^= v >> 33;
    v *= 0xff51afd7ed558ccdULL;
    v ^= v >> 33;
    return static_cast<std::size_t>(v);
}

void fail_journal_suffix(std::span<WriteBatch> group, std::span<const std::size_t> next,
                         std::size_t first, std::string_view error) {
    for (auto i = first; i != no_batch; i = next[i]) {
        if (const auto& slot = group[i].slot) {
            slot->ok = false;
            slot->last_seq = 0;
            slot->error = error;
        }
    }
}

std::uint64_t commit_journal(logdb::JournalWritePin& journal, std::span<WriteBatch> group,
                             std::span<const std::size_t> next, std::size_t first,
                             std::vector<logdb::JournalBatch>& scratch) {
    scratch.clear();
    std::string_view invalid;
    for (auto i = first; i != no_batch; i = next[i]) {
        const auto& b = group[i];
        if (b.tier != WriteTier::Durable) {
            invalid = "shared journal requires Durable batches";
            break;
        }
        if (!b.slot || !b.slot->payload || b.slot->payload->empty()) {
            invalid = "shared journal requires non-empty batches";
            break;
        }
        const auto& binding = std::get<logdb::JournalWriteTarget>(b.target);
        if (b.slot->payload->front().stream != binding.stream) {
            invalid = "journal batch does not match bound stream";
            break;
        }
        scratch.push_back({*b.slot->payload});
    }

    // 车道独占本域写入。读取差值只计本轮实际同步尝试，包括同步失败。
    const auto before = journal.sync_attempts();
    auto remaining = std::span(scratch);
    auto cursor = first;
    while (!remaining.empty()) {
        const auto committed = journal.commit_ready(remaining);
        if (!committed) {
            fail_journal_suffix(group, next, cursor, committed.error().message);
            return journal.sync_attempts() - before;
        }
        if (*committed == 0 || *committed > remaining.size()) {
            fail_journal_suffix(group, next, cursor, "invalid shared journal commit count");
            return journal.sync_attempts() - before;
        }
        for (std::size_t n = 0; n < *committed; ++n, cursor = next[cursor]) {
            auto& slot = *group[cursor].slot;
            slot.last_seq = slot.payload->back().seq;
            slot.ok = true;
            slot.error.clear();
        }
        remaining = remaining.subspan(*committed);
    }
    // 不越过本地校验失败的批；已确认的前缀不回滚。
    if (!invalid.empty()) fail_journal_suffix(group, next, cursor, invalid);
    return journal.sync_attempts() - before;
}

// 通知只是回投；失效的接收方不得中断 writer 或吞掉其它通知。
template <class Callback, class... Args>
void notify_one(const Callback& callback, Args... args) noexcept {
    if (!callback) return;
    try {
        callback(args...);
    } catch (...) {
        // slot 的结果已发布；无从替失效的接收方重投。
    }
}

}   // namespace

WriterLane::WriterLane(Options opt, std::size_t lane_index)
    : opt_(opt), lane_index_(lane_index), q_(opt.capacity), waiters_(opt.credit_owners),
      worker_([this] { run(); }) {}

bool WriterLane::try_submit(WriteBatch b) {
    {
        std::lock_guard lk(mu_);
        if (stopping_ || outstanding_ >= opt_.capacity) {
            overflows_.fetch_add(1, std::memory_order_relaxed);
            if (!stopping_ && b.credit_waiter && b.credit_waiter->notify &&
                b.credit_waiter->owner < waiters_.size()) {
                auto& waiter = waiters_[b.credit_waiter->owner];
                if (!waiter) {
                    waiter = std::move(b.credit_waiter);
                    has_waiters_ = true;
                }
            }
            return false;
        }
        auto& next = q_[(head_ + queued_) % q_.size()];
        if (const auto* binding = std::get_if<logdb::JournalWriteTarget>(&b.target)) {
            if (binding->domain == nullptr) return false;
            auto pin = binding->domain->try_pin(journal_owner_.get());
            if (!pin) return false;
            next.journal_pin = std::move(pin);
        }
        // 成功路径不必持有额度 token，且其析构不在锁内。
        next.enqueued_at = opt_.coalesce_ms == 0 ? Clock::time_point{} : Clock::now();
        next.batch = WriteBatch{b.target, b.tier, b.submitted_ms, std::move(b.slot)};
        ++queued_;
        ++outstanding_;
    }
    cv_pop_.notify_one();
    return true;
}

Result<void> WriterLane::activate_journal(logdb::JournalDomain& domain) {
    std::lock_guard lk(mu_);
    if (stopping_) return unexpected(err("exec:writer-stopped", "writer lane is closed"));
    return domain.activate(journal_owner_);
}

void WriterLane::wait_idle() {
    std::unique_lock lk(mu_);
    cv_idle_.wait(lk, [&] { return outstanding_ == 0 && !notifying_; });
}

void WriterLane::shutdown() noexcept {
    {
        std::lock_guard lk(mu_);
        if (stopping_) return;
        stopping_ = true;
    }
    cv_pop_.notify_one();
    if (worker_.joinable()) worker_.join();
}

std::size_t WriterLane::queued() const noexcept {
    std::lock_guard lk(mu_);
    return queued_;
}

WriterLane::Stats WriterLane::stats() const noexcept {
    std::lock_guard lk(stats_mu_);
    return stats_;
}

void WriterLane::run() {
    const auto group_limit = std::min(opt_.capacity, std::max<std::size_t>(1, opt_.group_max));
    std::vector<WriteBatch> group;
    group.reserve(group_limit);
    std::vector<logdb::JournalWritePin> journal_pins;
    journal_pins.reserve(group_limit);
    // 半满散列表一次分组，按索引串起同域 FIFO，只重置用过的桶。
    std::vector<Domain> domains(group_limit * 2);
    std::vector<std::size_t> next(group_limit);
    std::vector<std::size_t> touched;
    touched.reserve(group_limit);
    std::vector<std::size_t> pending;
    pending.reserve(group_limit);
    std::vector<logdb::JournalBatch> journal_batches;
    journal_batches.reserve(group_limit);
    std::vector<CreditWaiter> ready(opt_.credit_owners);
    for (;;) {
        {
            std::unique_lock lk(mu_);
            cv_pop_.wait(lk, [&] { return stopping_ || queued_ != 0; });
            if (queued_ == 0) return;
            // 仅队首独处时等到它的入队截止；已在上组之后排足的时间不重复等。
            if (!stopping_ && opt_.coalesce_ms != 0 && queued_ == 1 && group_limit > 1) {
                const auto deadline = q_[head_].enqueued_at +
                                      std::chrono::milliseconds(opt_.coalesce_ms);
                cv_pop_.wait_until(lk, deadline, [&] { return stopping_ || queued_ > 1; });
            }
            while (queued_ != 0 && group.size() < group_limit) {
                group.push_back(std::move(q_[head_].batch));
                journal_pins.push_back(std::move(q_[head_].journal_pin));
                if (++head_ == q_.size()) head_ = 0;
                --queued_;
            }
        }

        // 1) SegmentStore 仍按组 FIFO 写入；SharedJournal 先串入同域的批链。
        for (std::size_t i = 0; i < group.size(); ++i) {
            auto& b = group[i];
            const auto* address = target_address(b.target);
            if (address == nullptr) continue;
            const auto* store = std::get_if<logdb::SegmentStore*>(&b.target);
            if (store != nullptr && !b.slot) continue;
            if (b.slot && b.slot->submitted_at_us != 0) b.slot->started_at_us = writer_steady_us();

            auto bucket = mix_ptr(address) % domains.size();
            while (domains[bucket].first != no_batch &&
                   (domains[bucket].target.index() != b.target.index() ||
                    target_address(domains[bucket].target) != address)) {
                if (++bucket == domains.size()) bucket = 0;
            }
            auto& domain = domains[bucket];
            if (domain.first == no_batch) {
                domain.target = b.target;
                domain.first = i;
                touched.push_back(bucket);
            } else {
                next[domain.last] = i;
            }
            domain.last = i;
            next[i] = no_batch;

            bool needs_sync = true;
            if (store != nullptr) {
                const auto r = (*store)->write_batch(*b.slot->payload, b.tier == WriteTier::Shadow);
                b.slot->last_seq = b.slot->payload->empty() ? 0 : b.slot->payload->back().seq;
                b.slot->ok = r.has_value();
                b.slot->error = r.has_value() ? std::string{} : r.error().message;
                needs_sync = r.has_value();
            }
            if (needs_sync && !domain.pending) {
                domain.pending = true;
                pending.push_back(bucket);
            }
        }
        // 2) SegmentStore 按首次成功写入顺序各 sync 一次（含 Shadow）；
        // SharedJournal 按后端上界逐段收口，一个域的错误不影响其他域。
        std::uint64_t syncs = 0;
        std::uint64_t journal_syncs = 0;
        for (const auto bucket : pending) {
            const auto& domain = domains[bucket];
            if (const auto* store = std::get_if<logdb::SegmentStore*>(&domain.target)) {
                ++syncs;
                const auto r = (*store)->sync();
                if (!r) {
                    for (auto i = domain.first; i != no_batch; i = next[i]) {
                        group[i].slot->ok = false;
                        group[i].slot->error = r.error().message;
                    }
                }
            } else {
                journal_syncs += commit_journal(journal_pins[domain.first], group, next,
                                                domain.first, journal_batches);
            }
        }
        {
            std::lock_guard lk(stats_mu_);
            ++stats_.groups;
            stats_.batches += group.size();
            stats_.syncs += syncs;
            stats_.journal_syncs += journal_syncs;
        }
        for (const auto bucket : touched) domains[bucket] = {};
        touched.clear();
        pending.clear();

        // 3) 全组结果发布后才归还额度，拒绝/登记与归还/取走等待方共用 mu_。
        for (auto& b : group) {
            if (b.slot == nullptr) continue;
            if (b.slot->started_at_us != 0) b.slot->finished_at_us = writer_steady_us();
            {
                std::lock_guard lk(b.slot->mu);
                b.slot->done.store(true, std::memory_order_release);
            }
            b.slot->cv.notify_all();
        }
        bool wake_credits;
        {
            std::lock_guard lk(mu_);
            notifying_ = true;
            outstanding_ -= group.size();
            wake_credits = std::exchange(has_waiters_, false);
            if (wake_credits) ready.swap(waiters_);
        }
        // 通知不预留额度，回调可提交新批或重新登记；下一组再处理新登记。
        for (auto& b : group) {
            if (b.slot != nullptr) notify_one(b.slot->notify);
        }
        if (wake_credits) {
            for (auto& waiter : ready) {
                if (!waiter) continue;
                notify_one(waiter->notify, lane_index_);
                waiter.reset();
            }
        }
        group.clear();
        // 回投结束才放行独占收尾，不能把队列空或 slot.done 当成写权已交回。
        journal_pins.clear();
        {
            std::lock_guard lk(mu_);
            notifying_ = false;
            if (outstanding_ == 0) cv_idle_.notify_all();
        }
    }
}

WriterPool::WriterPool(Options opt) {
    const std::size_t n = opt.lanes == 0 ? 4 : opt.lanes;
    lanes_.reserve(n);
    for (std::size_t i = 0; i < n; ++i) {
        lanes_.push_back(std::make_unique<WriterLane>(opt.lane, i));
    }
}

WriterPool::~WriterPool() { shutdown(); }

std::size_t WriterPool::lane_of(const WriteTarget& target) const noexcept {
    return mix_ptr(target_address(target)) % lanes_.size();
}

bool WriterPool::try_submit(WriteBatch b) {
    const auto lane = lane_of(b.target);
    return lanes_[lane]->try_submit(std::move(b));
}

Result<void> WriterPool::activate_journal(logdb::JournalDomain& domain) {
    return lanes_[lane_of(logdb::JournalWriteTarget{&domain, {}})]->activate_journal(domain);
}

void WriterPool::wait_idle() {
    for (auto& lane : lanes_) lane->wait_idle();
}

void WriterPool::shutdown() noexcept {
    for (auto& lane : lanes_) lane->shutdown();
}

WriterPool::Stats WriterPool::stats() const noexcept {
    Stats out;
    for (const auto& lane : lanes_) {
        const auto s = lane->stats();
        out.groups += s.groups;
        out.batches += s.batches;
        out.syncs += s.syncs;
        out.overflows += lane->overflows();
        out.journal_syncs += s.journal_syncs;
    }
    return out;
}

WriterLane& default_writer_lane() {
    // 故意泄漏（log 基建同型）：进程退出期 writer 线不 join，退出路径安全
    static WriterLane* lane = new WriterLane(WriterLane::Options{});
    return *lane;
}

}   // namespace oly::exec
