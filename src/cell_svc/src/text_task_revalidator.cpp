#include "oly/cell_svc/text_task_revalidator.hpp"

#include "oly/cell_pg/postgres_store.hpp"
#include "oly/cell_svc/text_task.hpp"

#include <chrono>
#include <limits>
#include <new>
#include <span>
#include <stdexcept>
#include <utility>

namespace oly::cell_svc {
namespace {

using namespace oly::cell;

constexpr const char* err_evidence_invalid = "cell.text_task_evidence_invalid";
constexpr const char* err_scope_mismatch = "cell.text_task_scope_mismatch";
constexpr const char* err_result_invalid = "cell.text_task_result_invalid";
constexpr const char* err_output_too_large = "cell.text_task_output_too_large";
constexpr const char* err_provider_mismatch = "cell.text_task_provider_mismatch";
constexpr const char* err_retention_invalid = "cell.text_task_retention_invalid";
constexpr const char* err_revalidation_denied = "cell.text_task_revalidation_denied";

bool same_identity(const CommandIdentity& a, const CommandIdentity& b) {
    return a.format == b.format && a.key == b.key &&
           a.issuer_generation == b.issuer_generation && a.issued_at == b.issued_at &&
           a.admission_until == b.admission_until && a.authentication == b.authentication;
}

// The claim, intent and completion must describe exactly one generation/attempt of one
// task on one stream. The task record's own generation/attempt are part of that identity.
bool same_claim_scope(const TaskKnownResult& known) {
    const auto& claim = known.claim;
    const auto& intent = known.intent.claim;
    const auto& completion = known.completion;
    return claim.task.generation == claim.generation &&
           intent.stream == claim.task.stream && intent.task == claim.task.id &&
           intent.generation == claim.generation && intent.attempt == claim.task.attempt &&
           completion.stream == claim.task.stream && completion.task == claim.task.id &&
           completion.generation == claim.generation;
}

UnixMillis wall_clock() {
    return UnixMillis{std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count()};
}

} // namespace

TextTaskRevalidator::TextTaskRevalidator(cell::PostgresCellStore& store,
                                         cell::PartitionId partition,
                                         cell::OwnerEpoch owner_epoch,
                                         std::optional<std::int64_t> max_retain_ms,
                                         std::function<cell::UnixMillis()> clock)
    : store_(store), partition_(partition), owner_epoch_(owner_epoch),
      max_retain_ms_(max_retain_ms), clock_(std::move(clock)) {}

Result<std::optional<cell::CommitBatch>> TextTaskRevalidator::revalidate(
    const TaskKnownResult& known) {
    try {
        // (a) The admitted task input is the versioned envelope. A frame that cannot be
        // decoded is not revalidated into anything installable.
        auto envelope = decode_text_task_envelope(
            std::span<const std::byte>(known.claim.task.input));
        if (!envelope) {
            return unexpected(err(err_evidence_invalid, envelope.error().code));
        }

        // (b) Strict scope binding. The envelope origin/digest must be exactly the identity
        // the known completion claims to have produced, and all task counters must agree.
        if (!same_claim_scope(known)) {
            return unexpected(err(err_scope_mismatch, "claim/intent/completion scope"));
        }
        const auto& origin = envelope->origin;
        if (origin.key.command != known.claim.task.origin ||
            origin.key.resource != known.claim.task.stream ||
            !same_identity(known.completion.result.identity, origin) ||
            known.completion.result.digest != envelope->digest) {
            return unexpected(err(err_scope_mismatch, "envelope does not bind the known result"));
        }

        // Only the pure-text executor's exact business shape may receive fresh authority.
        // A decodable model payload must not authorize unrelated mutations in its batch.
        const auto& batch = known.completion.result;
        if (known.completion.kind != TaskCompletion::Kind::delivered ||
            batch.terminal_state != cell::CommandState::committed ||
            batch.result_code != "model-text-ok" || batch.lifecycle != cell::Lifecycle::active ||
            !batch.current_state.empty() || !batch.acl.empty() || !batch.tasks.empty() ||
            !batch.outbox.empty() || !batch.reservations.empty() || !batch.settlements.empty() ||
            batch.facts.size() != 1 || batch.facts[0].kind != "model.text.completed" ||
            batch.facts[0].schema_version != 1 || batch.facts[0].payload != batch.result) {
            return unexpected(err(err_evidence_invalid, "invalid pure-text result batch shape"));
        }

        // (c) Validate the business payload against the server-fixed task configuration.
        auto result = decode_text_task_result(
            std::span<const std::byte>(known.completion.result.result));
        if (!result) {
            return unexpected(err(err_result_invalid, result.error().code));
        }
        if (result->output.size() > envelope->max_output_bytes) {
            return unexpected(err(err_output_too_large));
        }
        if (result->provider != envelope->provider || result->model != envelope->model) {
            return unexpected(err(err_provider_mismatch));
        }

        // (d) CURRENT authority only: never trust the original admission guard/epoch.
        const auto stream = origin.key.resource;
        const auto required = envelope->required_permissions;
        auto current = store_.authority(stream, origin.key.principal, required);
        if (!current) {
            // authority() reports an ACL/lifecycle denial as an error by design; map only
            // those two denial outcomes to this revalidator's stable code and propagate
            // every other read/fencing failure unchanged.
            if (current.error().code == "cell.permission_denied" ||
                current.error().code == "cell.lifecycle_denied") {
                return unexpected(err(err_revalidation_denied, current.error().message));
            }
            return unexpected(current.error());
        }
        const cell::AuthoritySnapshot& snapshot = current->snapshot;
        if (snapshot.lifecycle != cell::Lifecycle::active ||
            (snapshot.permissions & required) != required) {
            return unexpected(err(err_revalidation_denied));
        }
        // Installing under a cached/other-owner epoch would fence a different runner's
        // write. Partition equality is checked against the configured current authority.
        if (snapshot.owner.partition != partition_ || snapshot.owner.epoch != owner_epoch_) {
            return unexpected(err("cell.stale_owner"));
        }

        // (e) Build the fresh candidate. identity/digest/result/facts stay byte-for-byte as
        // the known completion produced them; only the guard and receipt lifetime are fresh.
        const auto now = clock_ ? clock_() : wall_clock();
        const auto retention = envelope->receipt_retention_ms;
        if (now.value < 0 || retention <= 0 ||
            retention > std::numeric_limits<std::int64_t>::max() - now.value ||
            (max_retain_ms_ && retention > *max_retain_ms_)) {
            return unexpected(err(err_retention_invalid));
        }

        auto fresh = known.completion.result;
        fresh.guard = cell::CommitGuard{cell::partition_for(stream), snapshot.owner.epoch,
                                        snapshot.version, required};
        fresh.now = now;
        fresh.retain_until = cell::UnixMillis{now.value + retention};
        if (auto valid = cell::validate_batch(fresh); !valid) {
            return unexpected(err(err_evidence_invalid, valid.error().code));
        }
        return std::optional<cell::CommitBatch>(std::move(fresh));
    } catch (const std::bad_alloc&) {
        return unexpected(err(err_evidence_invalid, "allocation failed"));
    } catch (const std::length_error&) {
        return unexpected(err(err_evidence_invalid, "length overflow"));
    }
}

} // namespace oly::cell_svc
