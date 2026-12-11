#pragma once

#include "oly/logdb/shared_journal.hpp"
#include "oly/logdb/stream_log.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <vector>

namespace oly::logdb {

class JournalDomain;

// An admitted lane batch keeps the domain alive and prevents it from draining.
class JournalWritePin final {
public:
    JournalWritePin() noexcept = default;
    ~JournalWritePin();
    JournalWritePin(JournalWritePin&&) noexcept = default;
    JournalWritePin& operator=(JournalWritePin&&) noexcept;
    JournalWritePin(const JournalWritePin&) = delete;
    JournalWritePin& operator=(const JournalWritePin&) = delete;

    explicit operator bool() const noexcept { return static_cast<bool>(domain_); }
    Result<std::size_t> commit_ready(std::span<JournalBatch> batches);
    std::uint64_t sync_attempts() const noexcept;

private:
    friend class JournalDomain;
    explicit JournalWritePin(std::shared_ptr<JournalDomain> domain) noexcept;
    std::shared_ptr<JournalDomain> domain_;
};

// One verified, synchronized journal and its single, non-reusable writer generation.
class JournalDomain final : public std::enable_shared_from_this<JournalDomain> {
public:
    static Result<std::shared_ptr<JournalDomain>> open(const std::filesystem::path& path);
    static Result<std::shared_ptr<JournalDomain>> open(const std::filesystem::path& path,
                                                       SharedJournal::Options options);
    // For assembly. Repeated bindings share the journal's authoritative stream cursor.
    Result<std::shared_ptr<StreamLog>> bind(const events::StreamRef& stream);
    // 引导期批量提交：多个新流的 genesis 一次组帧、一次真实同步，成功后统一
    // 发布各流游标。仅 kBootstrap 独占阶段；返回本组实际提交的 batch 数
    // （单组容量不足时小于入参，调用方对剩余前缀再次提交）。
    Result<std::size_t> commit_bootstrap(std::span<JournalBatch> batches);
    // Confirmed streams at entry, for startup discovery. No visibility is granted by this list.
    std::vector<events::StreamRef> streams() const;
    // Confirmed-prefix membership without reserving an empty cursor.
    bool contains(const events::StreamRef& stream) const;

    // Publish the lane's unique owned token once; retaining it prevents address reuse.
    Result<void> activate(std::shared_ptr<const void> writer_owner);
    // No new pins after sealing; admitted pins may commit and deliver completions.
    bool seal() noexcept;
    // Only succeeds once sealed and all admitted pins are gone.
    bool finish_drain() noexcept;
    JournalWritePin try_pin(const void* writer_owner) noexcept;

    std::uint64_t sync_attempts() const noexcept;
    SharedJournal::Status status() const;

private:
    friend class JournalWritePin;
    class BoundStream;
    class WriteGuard;

    using State = std::uint32_t;
    enum Stage : State { kBootstrap, kLive, kSealed, kDrained };
    static constexpr State kStageMask = 3;
    static constexpr State kWriting = 4;
    static constexpr State kPinUnit = 8;
    static_assert(std::atomic<State>::is_always_lock_free);

    explicit JournalDomain(std::unique_ptr<SharedJournal> journal) noexcept;
    void release_pin() noexcept;

    const std::unique_ptr<SharedJournal> journal_;
    // Low bits: phase + one active writer operation. High bits: admitted pins.
    std::atomic<State> state_{kBootstrap};
    // Assigned while activation owns the write bit; immutable once live is published.
    std::shared_ptr<const void> writer_owner_;
};

}   // namespace oly::logdb
