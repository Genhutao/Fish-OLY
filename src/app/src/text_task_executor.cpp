#include "oly/app/text_task_executor.hpp"

#include "oly/cell_svc/text_task.hpp"
#include "oly/core/hash.hpp"
#include "oly/core/ulid.hpp"
#include "oly/gateway/http_provider.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>

namespace oly::app {
namespace {
using cell::TaskClaim;
using cell::TaskDispatchIntent;
using cell_svc::TaskCompletion;
using cell_svc::TaskPreparation;
using cell_svc::TextTaskEnvelope;

constexpr const char* supplier = "openai-http-text";
constexpr char effect_domain[] = "oly.cell_svc.text_task.effect.v1";

cell::UnixMillis wall_now_ms() noexcept {
    return cell::UnixMillis{static_cast<std::int64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count())};
}

std::string derive_effect_key(const TaskClaim& claim) {
    std::vector<std::byte> material;
    material.reserve(sizeof(effect_domain) + 3 * 16 + 2 * 8);
    const auto domain = std::as_bytes(std::span(effect_domain, sizeof(effect_domain) - 1));
    material.insert(material.end(), domain.begin(), domain.end());
    const auto append_id = [&](const auto& id) {
        material.insert(material.end(), id.bytes().begin(), id.bytes().end());
    };
    append_id(claim.task.stream.tenant);
    append_id(claim.task.stream.stream);
    append_id(claim.task.id);
    for (const auto number : {claim.generation.value, claim.task.attempt.value}) {
        for (int shift = 56; shift >= 0; shift -= 8)
            material.push_back(static_cast<std::byte>(
                (static_cast<std::uint64_t>(number) >> shift) & 255u));
    }
    return sha256(material).str();
}

Result<TextTaskEnvelope> decode_and_validate(const TaskClaim& claim,
                                            const TextTaskExecutorOptions& options) {
    auto decoded = cell_svc::decode_text_task_envelope(claim.task.input);
    if (!decoded)
        return unexpected(err("text_task.invalid_input", decoded.error().message));
    if (decoded->origin.key.resource != claim.task.stream ||
        decoded->origin.key.command != claim.task.origin ||
        claim.generation != claim.task.generation)
        return unexpected(err("text_task.scope_mismatch"));
    if (decoded->provider != options.trusted_provider ||
        decoded->model != options.trusted_model ||
        decoded->config_version != options.trusted_config_version)
        return unexpected(err("text_task.config_mismatch"));
    return std::move(*decoded);
}

// Allocation-free equivalent of the result codec's strict UTF-8 validation.
bool valid_utf8(std::string_view text) noexcept {
    std::size_t i = 0;
    while (i < text.size()) {
        const auto c = static_cast<unsigned char>(text[i++]);
        if (c <= 0x7f) continue;
        unsigned count = 0;
        unsigned char lower = 0x80, upper = 0xbf;
        if (c >= 0xc2 && c <= 0xdf) count = 1;
        else if (c >= 0xe0 && c <= 0xef) {
            count = 2;
            if (c == 0xe0) lower = 0xa0;
            if (c == 0xed) upper = 0x9f;
        } else if (c >= 0xf0 && c <= 0xf4) {
            count = 3;
            if (c == 0xf0) lower = 0x90;
            if (c == 0xf4) upper = 0x8f;
        } else return false;
        if (count > text.size() - i) return false;
        for (unsigned n = 0; n < count; ++n) {
            const auto next = static_cast<unsigned char>(text[i++]);
            if (next < (n == 0 ? lower : 0x80) ||
                next > (n == 0 ? upper : 0xbf)) return false;
        }
    }
    return true;
}

void put_integer(std::vector<std::byte>& bytes, std::size_t offset,
                 std::uint64_t value, std::size_t width) noexcept {
    while (width != 0) {
        bytes[offset + --width] = static_cast<std::byte>(value & 255u);
        value >>= 8;
    }
}
} // namespace

struct TextTaskExecutor::Impl {
    struct Job {
        TaskClaim claim;
        TextTaskEnvelope envelope;
        std::uint64_t ref{};
        // Only one deep result; the other 63 slots are unconstructed capacity.
        // This carrier can be handed to an empty caller vector without allocating.
        std::vector<TaskCompletion> delivery;
        std::vector<std::byte> no_usage;
        std::vector<std::byte> with_usage;
    };
    static_assert(std::is_nothrow_move_constructible_v<Job>);
    static_assert(std::is_nothrow_move_assignable_v<Job>);
    static_assert(std::is_nothrow_move_constructible_v<TaskCompletion>);
    static_assert(std::is_nothrow_move_assignable_v<TaskCompletion>);
    static_assert(std::is_nothrow_move_assignable_v<cell::CommitBatch>);
    static_assert(std::is_nothrow_move_assignable_v<std::optional<gateway::Completion>>);
    // The no-allocation splice below is pinned to the frozen result-v1 layout.
    static_assert(cell_svc::text_task_codec_version == 1 &&
                  cell_svc::text_task_result_schema_version == 1);

    Impl(std::shared_ptr<TextCompletionSource> source, TextTaskExecutorOptions options)
        : source_(std::move(source)), options_(std::move(options)),
          hint_(std::make_shared<std::atomic<bool>>(false)) {
        if (!source_ || options_.max_in_flight < 1 || options_.max_in_flight > 32 ||
            options_.trusted_provider.empty() || options_.trusted_model.empty() ||
            options_.trusted_config_version.empty())
            throw std::invalid_argument("TextTaskExecutor requires a source, max_in_flight 1..32, "
                                        "and complete trusted provider/model/config_version");
        jobs_.reserve(options_.max_in_flight);
        ready_.reserve(completion_capacity);
    }

    static constexpr auto completion_capacity = cell_svc::TaskExecutor::completion_capacity;

    bool has_capacity() const noexcept {
        return jobs_.size() < options_.max_in_flight &&
               jobs_.size() + ready_.size() < completion_capacity;
    }

    TaskPreparation prepare(const TaskClaim& claim) {
        TaskPreparation preparation;
        auto envelope = decode_and_validate(claim, options_);
        if (!envelope) {
            preparation.reason = envelope.error();
            return preparation;
        }
        preparation.intent.claim = {claim.task.id, claim.task.stream,
                                    envelope->admission_guard.epoch,
                                    claim.generation, claim.task.attempt};
        preparation.intent.supplier = supplier;
        preparation.intent.effect_key = derive_effect_key(claim);
        preparation.intent.supplier_supports_idempotency = false;
        preparation.kind = TaskPreparation::Kind::dispatch;
        return preparation;
    }

    // All allocating materialization work must finish BEFORE begin_notified.
    Job make_job(const TaskClaim& claim) {
        Job job;
        job.claim = claim;
        job.delivery.reserve(completion_capacity);
        job.delivery.emplace_back();
        auto& result = job.delivery.front();
        result.task = claim.task.id;
        result.stream = claim.task.stream;
        result.generation = claim.generation;
        result.reason.code.reserve(128);
        return job;
    }

    void stage_failure(Job&& job, std::string_view code) noexcept {
        auto& completion = job.delivery.front();
        completion.kind = TaskCompletion::Kind::unknown;
        completion.reason.code.assign(code.data(), code.size()); // <= reserved 128
        cell::CommitBatch empty;
        completion.result = std::move(empty);
        ready_.push_back(std::move(job)); // reserved, noexcept moves
    }

    void prepare_result(Job& job) {
        cell_svc::TextTaskResult result;
        result.provider = job.envelope.provider;
        result.model = job.envelope.model;
        auto absent = cell_svc::encode_text_task_result(result);
        if (!absent) throw std::runtime_error("text result template encoding failed");
        result.input_tokens = 0;
        result.output_tokens = 0;
        auto present = cell_svc::encode_text_task_result(result);
        if (!present) throw std::runtime_error("text result template encoding failed");
        job.no_usage = std::move(*absent);
        job.with_usage = std::move(*present);
        auto& completion = job.delivery.front();
        auto& batch = completion.result;
        batch.identity = job.envelope.origin;
        batch.digest = job.envelope.digest;
        batch.guard = job.envelope.admission_guard;
        batch.result_code = "model-text-ok";
        batch.result = job.no_usage;
        batch.result.reserve(cell_svc::max_text_task_result_bytes);
        batch.now = cell::UnixMillis{1};
        batch.retain_until = cell::UnixMillis{2};
        batch.terminal_state = cell::CommandState::committed;
        cell::FactDraft fact;
        fact.event = EventId::from_bytes(ids_.next().bytes());
        fact.kind = "model.text.completed";
        fact.payload = job.no_usage;
        fact.payload.reserve(cell_svc::max_text_task_result_bytes);
        batch.facts.push_back(std::move(fact));
        // validate_batch allocates (event uniqueness set). Run it only here.
        if (!cell::validate_batch(batch))
            throw std::runtime_error("text result batch validation failed");
    }

    void start(const TaskClaim& claim, const TaskDispatchIntent& intent) {
        // Same-attempt duplicate start cannot cause a second outbound request.
        for (const auto& job : jobs_) {
            if (job.claim.task.stream == claim.task.stream && job.claim.task.id == claim.task.id &&
                job.claim.generation == claim.generation &&
                job.claim.task.attempt == claim.task.attempt) return;
        }
        if (jobs_.size() + ready_.size() >= completion_capacity)
            throw std::logic_error("TextTaskExecutor start without capacity");
        auto job = make_job(claim);
        auto envelope = decode_and_validate(claim, options_);
        if (!envelope) {
            stage_failure(std::move(job), envelope.error().code);
            return;
        }
        job.envelope = std::move(*envelope);
        if (intent.claim.task != claim.task.id || intent.claim.stream != claim.task.stream ||
            intent.claim.generation != claim.generation || intent.claim.attempt != claim.task.attempt ||
            intent.supplier != supplier || intent.supplier_supports_idempotency ||
            intent.effect_key != derive_effect_key(claim)) {
            stage_failure(std::move(job), "text_task.intent_mismatch");
            return;
        }
        if (jobs_.size() >= options_.max_in_flight || next_ref_ == 0) {
            stage_failure(std::move(job), "text_task.capacity_exhausted");
            return;
        }
        gateway::CompletionRequest request;
        TextCompletionSource::Ready ready;
        try {
            prepare_result(job);
            job.ref = next_ref_++; // exhaustion fences future starts; never wraps to a reused ref
            request.prompt = job.envelope.prompt;
            request.max_tokens = job.envelope.max_output_bytes;
            request.actor = job.envelope.origin.key.principal;
            ready = [hint = hint_]() noexcept {
                hint->store(true, std::memory_order_release);
            };
        } catch (...) {
            stage_failure(std::move(job), "text_task.start_failed");
            return;
        }
        jobs_.push_back(std::move(job));
        bool begun = false;
        try {
            begun = source_->begin_notified(request, jobs_.back().ref, std::move(ready));
        } catch (...) {}
        if (!begun) {
            auto failed = std::move(jobs_.back());
            jobs_.pop_back();
            stage_failure(std::move(failed), "text_task.begin_failed");
        }
    }

    // No allocation, codec call, random ID generation, or structural validation
    // after take: all owning strings/vectors/facts already exist in job.delivery.
    void materialize(Job& job, const gateway::Completion& result) noexcept {
        auto& completion = job.delivery.front();
        const auto fail = [&](std::string_view code) noexcept {
            completion.kind = TaskCompletion::Kind::unknown;
            completion.reason.code.assign(code.data(), code.size());
            cell::CommitBatch empty;
            completion.result = std::move(empty);
        };
        if (!result.ok) { fail("text_task.upstream_failed"); return; }
        if (result.text.size() > job.envelope.max_output_bytes) {
            fail("text_task.output_bound"); return;
        }
        if (!valid_utf8(result.text)) { fail("text_task.result_encode_failed"); return; }
        const auto now = wall_now_ms();
        if (now.value < 0 || job.envelope.receipt_retention_ms >
                std::numeric_limits<std::int64_t>::max() - now.value) {
            fail("text_task.retention_overflow"); return;
        }
        auto& batch = completion.result;
        const auto& frame = result.usage_present ? job.with_usage : job.no_usage;
        constexpr std::size_t prefix = 16; // magic + codec + schema + output length
        const auto size = frame.size() + result.text.size();
        batch.result.resize(size); // <= reserved 128KiB for every legal output/name
        std::copy_n(frame.begin(), prefix, batch.result.begin());
        put_integer(batch.result, 12, result.text.size(), 4);
        const auto text = std::as_bytes(std::span(result.text.data(), result.text.size()));
        auto next = std::copy(text.begin(), text.end(), batch.result.begin() + prefix);
        std::copy(frame.begin() + prefix, frame.end(), next);
        if (result.usage_present) {
            put_integer(batch.result, size - 17, result.tokens_in, 8);
            put_integer(batch.result, size - 8, result.tokens_out, 8);
        }
        auto& payload = batch.facts.front().payload;
        payload.resize(size);
        std::copy(batch.result.begin(), batch.result.end(), payload.begin());
        batch.now = now;
        batch.retain_until = cell::UnixMillis{now.value + job.envelope.receipt_retention_ms};
        completion.kind = TaskCompletion::Kind::delivered;
    }

    void collect() noexcept {
        std::size_t index = 0;
        while (index < jobs_.size()) {
            std::optional<gateway::Completion> taken;
            bool failed = false;
            try { taken = source_->take(jobs_[index].ref); }
            catch (...) {
                failed = true;
                // Atomic no-throw close must return any already-published result.
                taken = source_->take_or_abort(jobs_[index].ref);
            }
            if (!taken && !failed) { ++index; continue; }
            auto job = std::move(jobs_[index]);
            jobs_.erase(jobs_.begin() + static_cast<std::ptrdiff_t>(index));
            if (taken) {
                materialize(job, *taken);
                ready_.push_back(std::move(job));
            } else stage_failure(std::move(job), "text_task.take_failed");
        }
    }

    std::uint32_t poll(std::vector<TaskCompletion>& out, std::uint32_t limit) {
        const auto bound = std::min(limit, completion_capacity);
        if (bound == 0) return 0;
        // Invalid caller storage is rejected BEFORE take/ownership changes.
        if (!out.empty() && out.capacity() - out.size() < limit)
            throw std::invalid_argument("TextTaskExecutor poll requires empty out or spare capacity");
        (void)hint_->exchange(false, std::memory_order_acq_rel);
        // Previously ready entries remain first. All new publications are now
        // immediately materialized; no deferred result can survive an empty poll.
        collect();
        const auto count = static_cast<std::uint32_t>(std::min<std::size_t>(bound, ready_.size()));
        if (count == 0) return 0;
        if (out.empty() && out.capacity() < count) {
            // Transfer one job's preallocated carrier, then append shallow moves.
            out.swap(ready_.front().delivery);
            ready_.erase(ready_.begin());
            for (std::uint32_t i = 1; i < count; ++i) {
                out.push_back(std::move(ready_.front().delivery.front()));
                ready_.erase(ready_.begin());
            }
        } else {
            for (std::uint32_t i = 0; i < count; ++i) {
                out.push_back(std::move(ready_.front().delivery.front()));
                ready_.erase(ready_.begin());
            }
        }
        return count;
    }

    void cancel(const cell::StreamKey& stream, cell::TaskId task,
                cell::Generation generation) noexcept {
        std::size_t index = 0;
        while (index < jobs_.size()) {
            const auto& current = jobs_[index];
            if (current.claim.task.stream != stream || current.claim.task.id != task ||
                current.claim.generation != generation) { ++index; continue; }
            auto taken = source_->take_or_abort(current.ref);
            auto job = std::move(jobs_[index]);
            jobs_.erase(jobs_.begin() + static_cast<std::ptrdiff_t>(index));
            if (taken) {
                materialize(job, *taken);
                ready_.push_back(std::move(job));
            }
        }
    }

    std::shared_ptr<TextCompletionSource> source_;
    const TextTaskExecutorOptions options_;
    std::shared_ptr<std::atomic<bool>> hint_;
    std::vector<Job> jobs_;
    std::vector<Job> ready_;
    UlidFactory ids_;
    std::uint64_t next_ref_{1};
};

HttpTextCompletionSource::HttpTextCompletionSource(gateway::HttpLLMProvider& provider) noexcept
    : provider_(provider) {}

bool HttpTextCompletionSource::begin_notified(const gateway::CompletionRequest& request,
                                              std::uint64_t ref, Ready ready) {
    return provider_.begin_notified(request, ref, std::move(ready));
}
std::optional<gateway::Completion> HttpTextCompletionSource::take(std::uint64_t ref) {
    return provider_.take(ref);
}
std::optional<gateway::Completion> HttpTextCompletionSource::take_or_abort(std::uint64_t ref) noexcept {
    return provider_.take_or_abort(ref);
}
TextTaskExecutor::TextTaskExecutor(std::shared_ptr<TextCompletionSource> source,
                                   TextTaskExecutorOptions options)
    : impl_(std::make_unique<Impl>(std::move(source), std::move(options))) {}
TextTaskExecutor::~TextTaskExecutor() = default;
bool TextTaskExecutor::has_capacity() const noexcept { return impl_->has_capacity(); }
TaskPreparation TextTaskExecutor::prepare(const TaskClaim& claim) { return impl_->prepare(claim); }
void TextTaskExecutor::start(const TaskClaim& claim, const TaskDispatchIntent& intent) {
    impl_->start(claim, intent);
}
std::uint32_t TextTaskExecutor::poll(std::vector<TaskCompletion>& out, std::uint32_t limit) {
    return impl_->poll(out, limit);
}
void TextTaskExecutor::request_cancel(const cell::StreamKey& stream, cell::TaskId task,
                                      cell::Generation generation) noexcept {
    impl_->cancel(stream, task, generation);
}
} // namespace oly::app
