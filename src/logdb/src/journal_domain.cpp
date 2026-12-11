#include "oly/logdb/journal_domain.hpp"

#include <algorithm>
#include <limits>
#include <utility>

namespace oly::logdb {

class JournalDomain::WriteGuard {
public:
    enum class Mode { exclusive, pinned };

    WriteGuard(JournalDomain& domain, Mode mode) noexcept {
        auto state = domain.state_.load(std::memory_order_relaxed);
        for (;;) {
            const auto stage = state & kStageMask;
            const bool allowed = mode == Mode::exclusive
                ? stage == kBootstrap || stage == kDrained
                : stage == kLive || stage == kSealed;
            if (!allowed || (state & kWriting) != 0) return;
            if (domain.state_.compare_exchange_weak(state, state | kWriting,
                                                    std::memory_order_acquire,
                                                    std::memory_order_relaxed)) {
                state_ = &domain.state_;
                return;
            }
        }
    }

    ~WriteGuard() {
        if (state_) state_->fetch_and(~kWriting, std::memory_order_release);
    }
    WriteGuard(const WriteGuard&) = delete;
    WriteGuard& operator=(const WriteGuard&) = delete;

    explicit operator bool() const noexcept { return state_ != nullptr; }

private:
    std::atomic<State>* state_ = nullptr;
};

class JournalDomain::BoundStream final : public StreamLog {
public:
    BoundStream(std::shared_ptr<JournalDomain> domain, const events::StreamRef& stream,
                std::shared_ptr<const JournalCursor> cursor) noexcept
        : domain_(std::move(domain)), stream_(stream), cursor_(std::move(cursor)) {}

    const events::StreamRef& stream_ref() const noexcept override { return stream_; }
    WriteTarget write_target() noexcept override { return JournalWriteTarget{domain_.get(), stream_}; }

    std::uint64_t head_seq() const noexcept override { return cursor_->next_seq(); }
    std::optional<std::uint64_t> committed_seq() const noexcept override {
        const auto next = head_seq();
        if (next == 0) return std::nullopt;
        return next - 1;
    }
    bool sync_is_durable() const noexcept override { return true; }
    std::optional<std::uint64_t> durable_seq() const noexcept override { return committed_seq(); }

    Result<void> append(std::span<events::EventEnvelope> batch) override {
        const WriteGuard exclusive(*domain_, WriteGuard::Mode::exclusive);
        if (!exclusive) {
            return unexpected(err("logdb:state", "direct journal append requires exclusive ownership"));
        }
        for (const auto& fact : batch) {
            if (fact.stream != stream_) {
                return unexpected(err("logdb:batch", "journal batch does not match bound stream"));
            }
        }
        JournalBatch ready{batch};
        auto committed = domain_->journal_->commit_ready(std::span{&ready, 1});
        if (!committed) return unexpected(committed.error());
        if (*committed != 1) {
            return unexpected(err("logdb:batch", "journal did not commit the complete batch"));
        }
        return {};
    }

    Result<void> sync_recovered_prefix() override {
        const WriteGuard exclusive(*domain_, WriteGuard::Mode::exclusive);
        if (!exclusive) {
            return unexpected(err("logdb:state", "journal recovery proof requires exclusive ownership"));
        }
        // SharedJournal::open verified and synced the whole prefix before publishing
        // any handle. Subsequent successful commits were synced before publication.
        return {};
    }

    Result<std::vector<events::EventEnvelope>> read_range(std::uint64_t from_seq,
                                                          std::size_t limit) const override {
        std::vector<events::EventEnvelope> facts;
        const auto next = cursor_->next_seq();
        if (from_seq >= next || limit == 0) return facts;

        const auto end = from_seq + std::min<std::uint64_t>(next - from_seq, limit);
        while (from_seq < end) {
            const auto remaining = static_cast<std::size_t>(end - from_seq);
            auto page = domain_->journal_->read_range(stream_, from_seq, remaining);
            if (!page) return unexpected(page.error());
            if (page->empty() || page->size() > remaining) {
                return unexpected(err("logdb:corrupt", "journal range disagrees with bound cursor"));
            }
            for (auto& fact : *page) {
                if (fact.stream != stream_ || fact.seq != from_seq) {
                    return unexpected(err("logdb:corrupt", "journal range has wrong stream or sequence"));
                }
                facts.push_back(std::move(fact));
                ++from_seq;
            }
        }
        return facts;
    }

    Result<TailRead> read_tail(std::uint64_t before_seq, std::size_t limit,
                               std::string_view type_filter,
                               std::size_t record_budget) const override {
        return domain_->journal_->read_tail(stream_, before_seq, limit, type_filter, record_budget);
    }

private:
    const std::shared_ptr<JournalDomain> domain_;
    const events::StreamRef stream_;
    const std::shared_ptr<const JournalCursor> cursor_;
};

JournalWritePin::JournalWritePin(std::shared_ptr<JournalDomain> domain) noexcept
    : domain_(std::move(domain)) {}

JournalWritePin::~JournalWritePin() {
    if (domain_) domain_->release_pin();
}

JournalWritePin& JournalWritePin::operator=(JournalWritePin&& other) noexcept {
    if (this != &other) {
        if (domain_) domain_->release_pin();
        domain_ = std::move(other.domain_);
    }
    return *this;
}

Result<std::size_t> JournalWritePin::commit_ready(std::span<JournalBatch> batches) {
    if (!domain_) return unexpected(err("logdb:state", "journal commit requires a write pin"));
    // The lane serializes commits. Reject overlapping calls even if the same token
    // was used for both pins, rather than entering a non-concurrent backend writer.
    const JournalDomain::WriteGuard writer(*domain_, JournalDomain::WriteGuard::Mode::pinned);
    if (!writer) return unexpected(err("logdb:state", "journal already has an active writer"));
    return domain_->journal_->commit_ready(batches);
}

std::uint64_t JournalWritePin::sync_attempts() const noexcept {
    return domain_ ? domain_->sync_attempts() : 0;
}

JournalDomain::JournalDomain(std::unique_ptr<SharedJournal> journal) noexcept
    : journal_(std::move(journal)) {}

Result<std::shared_ptr<JournalDomain>> JournalDomain::open(const std::filesystem::path& path) {
    auto journal = SharedJournal::open(path);
    if (!journal) return unexpected(journal.error());
    return std::shared_ptr<JournalDomain>(new JournalDomain(std::move(*journal)));
}

Result<std::shared_ptr<JournalDomain>> JournalDomain::open(const std::filesystem::path& path,
                                                           SharedJournal::Options options) {
    auto journal = SharedJournal::open(path, options);
    if (!journal) return unexpected(journal.error());
    return std::shared_ptr<JournalDomain>(new JournalDomain(std::move(*journal)));
}

Result<std::size_t> JournalDomain::commit_bootstrap(std::span<JournalBatch> batches) {
    const WriteGuard exclusive(*this, WriteGuard::Mode::exclusive);
    if (!exclusive) {
        return unexpected(err("logdb:state", "bootstrap batch requires exclusive ownership"));
    }
    return journal_->commit_ready(batches);
}

Result<std::shared_ptr<StreamLog>> JournalDomain::bind(const events::StreamRef& stream) {
    auto cursor = journal_->pin_cursor(stream);
    if (!cursor) return unexpected(cursor.error());
    return std::shared_ptr<StreamLog>(
        std::make_shared<BoundStream>(shared_from_this(), stream, std::move(*cursor)));
}

std::vector<events::StreamRef> JournalDomain::streams() const {
    return journal_->stream_refs();
}

bool JournalDomain::contains(const events::StreamRef& stream) const {
    return journal_->contains(stream);
}

Result<void> JournalDomain::activate(std::shared_ptr<const void> writer_owner) {
    if (!writer_owner || writer_owner.use_count() == 0) {
        return unexpected(err("logdb:state", "journal activation requires an owned writer token"));
    }
    State expected = kBootstrap;
    if (!state_.compare_exchange_strong(expected, kBootstrap | kWriting,
                                        std::memory_order_acquire,
                                        std::memory_order_relaxed)) {
        return unexpected(err("logdb:state", "journal activation requires exclusive bootstrap"));
    }
    writer_owner_ = std::move(writer_owner);
    state_.store(kLive, std::memory_order_release);
    return {};
}

bool JournalDomain::seal() noexcept {
    auto state = state_.load(std::memory_order_relaxed);
    while ((state & kStageMask) == kLive) {
        const auto sealed = (state & ~kStageMask) | kSealed;
        if (state_.compare_exchange_weak(state, sealed, std::memory_order_acq_rel,
                                         std::memory_order_relaxed)) return true;
    }
    return false;
}

bool JournalDomain::finish_drain() noexcept {
    State expected = kSealed;
    return state_.compare_exchange_strong(expected, kDrained, std::memory_order_acq_rel,
                                           std::memory_order_relaxed);
}

JournalWritePin JournalDomain::try_pin(const void* writer_owner) noexcept {
    auto state = state_.load(std::memory_order_acquire);
    while ((state & kStageMask) == kLive) {
        // All live states follow the release publication of the immutable token.
        if (writer_owner != writer_owner_.get() ||
            state > std::numeric_limits<State>::max() - kPinUnit) return {};
        if (state_.compare_exchange_weak(state, state + kPinUnit,
                                         std::memory_order_acquire,
                                         std::memory_order_acquire)) {
            return JournalWritePin(shared_from_this());
        }
    }
    return {};
}

void JournalDomain::release_pin() noexcept {
    state_.fetch_sub(kPinUnit, std::memory_order_release);
}

std::uint64_t JournalDomain::sync_attempts() const noexcept {
    return journal_->sync_attempts();
}

SharedJournal::Status JournalDomain::status() const {
    return journal_->status();
}

}   // namespace oly::logdb
