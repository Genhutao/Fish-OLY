// OLY · Cell: storage ports, NOT a persistent implementation or a runtime adapter.
#pragma once

#include "oly/cell/contract.hpp"

#include <variant>

namespace oly::cell {

struct AdmissionRequest {
    CommandIdentity identity;
    RequestDigest digest;
    CommitGuard guard;
    UnixMillis now;
    std::optional<UnixMillis> execution_deadline;
    std::vector<std::byte> canonical_input;
    // Atomic durable-task admission: receipt(inbox) and ready task commit together, so an
    // accepted 202 never loses its task or creates two tasks on retry. Task identity is
    // allocated by trusted composition; a replay returns the existing task for this origin.
    struct TaskAdmission {
        TaskId task;
        UnixMillis ready_at;
        std::optional<TicketId> ticket;
        std::uint32_t input_schema{1};
        std::vector<std::byte> input; // Versioned opaque task input, <= 4 MiB.
    };
    std::optional<TaskAdmission> task;
    // Optional fixed task charge reserved atomically with the accepted receipt/task.
    // The reservation's origin must match this command and its ticket must be the
    // admitted task's ticket. Replay returns the original receipt/task without
    // reserving a second ticket; settlement/release happens once at terminalization.
    std::optional<ChargeReservation> charge;
};
inline constexpr std::size_t max_task_input_bytes = 4 * 1024 * 1024;
struct ConfirmedReceipt {
    Receipt receipt;
    CommitEvidence evidence;
    bool replayed{};
    // Present when the admission carried a task: fresh insertion or the original task on
    // replay. Absence for a task-bearing retry is an invariant failure, not "no task".
    std::optional<TaskRecord> task;
};
struct NotCommitted {
    Error reason; // Positive evidence no change occurred; never infer from a timeout.
};
struct UnknownCommit {
    CommandKey key; // Reconcile under this SAME identity, never mint a retry identity.
    Error observation_error;
};
using WriteOutcome = std::variant<ConfirmedReceipt, NotCommitted, UnknownCommit>;

// Explicit cancellation of a pending (accepted/running) command. The actor's current
// ACL and stream lifecycle are rechecked under partition/stream locks. Only commands
// with no attempt, journal, candidate, charge or outbox evidence may be cancelled;
// deterministic replay of the same key returns the stored cancelled receipt.
struct CancelCommandRequest {
    CommandKey key;
    PrincipalId actor;
    OwnerEpoch owner_epoch;
    std::uint64_t required_permissions{};
    std::int64_t retention_ms{};
};

enum class ReceiptObservation { found, absent, expired, unknown };
struct ReceiptLookup {
    ReceiptObservation observation{ReceiptObservation::unknown};
    std::optional<Receipt> receipt;
    std::optional<CommitEvidence> evidence;
};
struct HistoryPageRequest {
    StreamKey stream;
    PrincipalId reader;
    Sequence after;
    std::optional<Sequence> through; // First page freezes an authorized confirmed upper bound.
    std::uint32_t max_events{128};
    std::uint32_t max_bytes{256 * 1024};
    Durability required{Durability::local_flush};
};
struct HistoryPage {
    std::vector<Fact> facts;
    Sequence scanned_through;
    Sequence upper_bound;
    bool more{};
    CommitEvidence evidence;
};

// Blocking port: invoke in a bounded storage IO domain, never on a reactor/owner loop.
// Implementations provide real transactions; a process-local map is only a test fixture.
class CellStore {
public:
    virtual ~CellStore() = default;

    // Existing matching receipt is checked before admission expiry (even after restart).
    // Different digest => NotCommitted identity_conflict. New acceptance atomically writes
    // inbox + pending receipt, authenticates server-issued identity and uses DB wall time.
    // 202 is permitted ONLY after ConfirmedReceipt at the advertised durability level.
    virtual WriteOutcome admit(const AdmissionRequest& request) = 0;

    // Lock/check ACTIVE(epoch), complete stream version, current ACL/lifecycle and quota;
    // atomically append contiguous facts, update head/state/ACL, terminal receipt, inbox,
    // tasks, outbox and charge records. No external call while locks are held. A stale
    // writer cannot commit after the ownership barrier. Replays return the original result.
    // Timeout/connection loss after COMMIT => UnknownCommit until positive reconciliation.
    virtual WriteOutcome commit(const CommitBatch& batch) = 0;

    // Authorization is required even for expired identities. An authentic identity whose
    // receipt is accepted/running/unknown remains queryable after its admission deadline.
    // Cache miss is insufficient evidence of absence; unknown must not become failure.
    virtual Result<ReceiptLookup> lookup(const CommandIdentity& identity, PrincipalId reader) = 0;

    // Reads require current permissions, bounded bytes/events, a confirmed upper bound,
    // complete stream identity and evidence; they must not activate an actor/runtime.
    virtual Result<HistoryPage> history(const HistoryPageRequest& request) = 0;
};

// Durable task claim/fencing contract. Claims cannot authorize an external dispatch by
// themselves; effects require a persisted dispatch boundary and required commit evidence.
struct TaskClaim {
    TaskRecord task;
    Generation generation;
    UnixMillis claim_until;
    CommitEvidence evidence;
};

// Stable scope of one durable claim. Epoch is carried so every dispatch/recovery write
// revalidates the partition owner instead of trusting a process cache.
struct TaskClaimRef {
    TaskId task;
    StreamKey stream;
    OwnerEpoch epoch;
    Generation generation;
    Attempt attempt;
};
// Supplier/effect identity is persisted before any outbound call. The same intent may be
// replayed after an unknown COMMIT; a different intent for the same attempt is a conflict.
struct TaskDispatchIntent {
    TaskClaimRef claim;
    std::string supplier;
    std::string effect_key;
    bool supplier_supports_idempotency{};
};
enum class TaskBoundaryObservation { confirmed, not_committed, unknown };
struct TaskBoundaryOutcome {
    TaskBoundaryObservation observation{TaskBoundaryObservation::unknown};
    CommitEvidence evidence;
    bool replayed{};
    Error error;
};

// Keyset position in the durable expiry index. The complete ordering prevents one
// unrepairable/locally active task from starving other streams with the same expiry.
struct TaskRecoveryCursor {
    UnixMillis claim_until;
    TenantId tenant;
    TaskId task;
};
struct TaskRecoveryPage {
    std::vector<TaskClaimRef> claims;
    std::optional<TaskRecoveryCursor> next; // absent at end; callers wrap on a later pump
};

// Opaque, versioned evidence of a known result. The payload preserves the ORIGINAL
// claim/intent/completion; claim.epoch below is the CURRENT caller's authority.
// Decoding this evidence never authorizes replay of its original CommitGuard.
struct TaskResultKey {
    StreamKey stream;
    TaskId task;
    Generation generation;
    Attempt attempt;
};
struct TaskResultRecord {
    TaskClaimRef claim;
    std::uint32_t codec_version{};
    std::vector<std::byte> payload;
    ContentId payload_digest;
};
inline constexpr std::size_t max_task_result_payload_bytes = 16 * 1024 * 1024;
struct TaskResultPage {
    std::vector<TaskResultRecord> records;
    std::optional<TaskResultKey> next;
};

// Stable reference to the exact canonical original or revalidated installation batch.
// The reference is deterministic and can be reconstructed after a lost COMMIT reply.
struct InstallCandidateRef {
    CommandId id;
    ContentId batch_digest;
    friend bool operator==(const InstallCandidateRef&, const InstallCandidateRef&) = default;
};
struct TaskInstallCandidateRequest {
    TaskResultRecord record; // Original immutable schema-6 evidence; claim.epoch is current.
    InstallCandidateRef candidate;
};
struct TaskInstallCandidate {
    TaskResultRecord record;
    InstallCandidateRef candidate;
    CommitBatch batch; // Decoded canonical OLYB bytes persisted before installation.
    OwnerEpoch created_epoch;
    bool installed{};
};
struct TaskInstallCandidatePage {
    std::vector<TaskInstallCandidate> candidates;
    std::optional<TaskResultKey> next;
};
struct TaskInstallCandidateOutcome {
    TaskBoundaryOutcome boundary;
    // Present whenever the supplied batch can be canonically encoded, including UNKNOWN.
    std::optional<InstallCandidateRef> candidate;
};

// Blocking storage-lane port. UNKNOWN must retain caller ownership and be reconciled
// with the identical record; it never authorizes another external dispatch.
class TaskResultJournal {
public:
    virtual ~TaskResultJournal() = default;
    // Current ACTIVE epoch, current origin ACL, and exact live task/gen/attempt are
    // checked transactionally. Identical repeats are idempotent; payload conflicts fail.
    virtual TaskBoundaryOutcome retain_result(const TaskResultRecord& record) = 0;
    // Outstanding only, full-key order, limit 1..64. Returned claim.epoch is current_epoch;
    // the original epoch remains untouched inside payload. next absent ends this sweep.
    virtual Result<TaskResultPage> scan_retained_results(
        PartitionId partition, OwnerEpoch current_epoch, std::uint32_t limit,
        const std::optional<TaskResultKey>& after = std::nullopt) = 0;
    // No standalone ack: installation and its exact terminal receipt must commit together.
};

// Independent read port: adding installation confirmation must not change journal fakes.
// Copy identity/digest from the EXACT saved pending CommitBatch, not a reconstructed
// command. record carries the full ORIGINAL evidence; only record.claim.epoch is the
// CURRENT reader epoch. The pending batch's guard (possibly old) is never replayed.
struct TaskResultInstallationRequest {
    TaskResultRecord record;
    CommandIdentity identity;
    RequestDigest digest;
};
enum class TaskResultInstallationObservation { confirmed, unresolved };
struct TaskResultInstallation {
    TaskResultInstallationObservation observation{TaskResultInstallationObservation::unresolved};
    // Present only on confirmed. This is the recorded receipt, not a reconstructed batch.
    std::optional<Receipt> receipt;
    std::optional<CommitEvidence> evidence;
    Error reason; // Stable unresolved code; absence/mismatch never proves non-installation.
};
class TaskResultInstallationReader {
public:
    virtual ~TaskResultInstallationReader() = default;
    // Blocking authoritative READ, under CURRENT ACTIVE epoch + current origin ACL and
    // lifecycle in one consistent transaction. Checks precise task/stream/partition/gen/
    // attempt, immutable journal codec/payload/SHA256, installed command key/digest, full
    // authenticated identity in its terminal receipt, and task.result == receipt.result.
    // Positive codec versions are opaque and must match exactly; no service codec needed.
    // Confirmed means recorded installation of this identity/digest per commit replay's
    // contract; it does NOT prove equality of every saved CommitBatch field. No writes,
    // guard/epoch rewriting, standalone acknowledgment, or dispatch authority are granted.
    // Missing/outstanding journal => unresolved (cell.result_journal_missing /
    // cell.result_outstanding); task/receipt mismatch => cell.result_installation_unproven.
    // Authority, scope, payload, identity and IO errors are Result errors. Every unresolved
    // or error must retain caller ownership of pending evidence; never infer a failed write.
    virtual Result<TaskResultInstallation> confirm_result_installation(
        const TaskResultInstallationRequest& request) = 0;
};

// Independent read port: candidate-store implementations/fakes need not opt in.
// The request carries the exact ORIGINAL journal and full admitted identity/digest;
// only record.claim.epoch is CURRENT. No saved guard is rewritten or authorized.
class TaskInstallCandidateLookup {
public:
    virtual ~TaskInstallCandidateLookup() = default;
    // Blocking authoritative snapshot under CURRENT ACTIVE partition + origin ACL and
    // lifecycle, locking partition -> stream -> task -> journal -> candidate. Includes
    // installed and confirmed rows. Validates immutable journal and canonical candidate
    // bytes/reference, scope and complete authenticated command identity/digest.
    // nullopt is permitted only for an exact outstanding journal and installable task;
    // missing journal, installed-without-candidate and all mismatches/IO failures are
    // errors. Absence describes this snapshot only: a later retain may win/conflict.
    // Returns the saved batch/guard and installed flag without install/confirm writes
    // or dispatch authority. The storage lease is released before returning.
    virtual Result<std::optional<TaskInstallCandidate>> lookup_candidate(
        const TaskResultInstallationRequest& request) = 0;
};

// A terminal command can belong to a successor with the same identity and digest.
// Resolve the exact root separately, without confirming, installing or retiring it.
enum class TaskInstallCandidateResolutionKind { unresolved, root_prevented, root_installed };
struct TaskInstallCandidateResolution {
    TaskInstallCandidateResolutionKind kind{TaskInstallCandidateResolutionKind::unresolved};
    InstallCandidateRef candidate;
    std::optional<TaskResultInstallation> installation; // only for root_installed
};
class TaskInstallCandidateResolutionReader {
public:
    virtual ~TaskInstallCandidateResolutionReader() = default;
    virtual Result<TaskInstallCandidateResolution> resolve_candidate(
        const TaskResultInstallationRequest& request, const InstallCandidateRef& candidate) = 0;
};

// Independent permanent prevention port. The exact candidate reference and ORIGINAL
// journal bytes are the immutable idempotent request; only claim.epoch is current.
// This prevents installation only: it proves no external failure and grants no retry,
// redispatch or fee release. UNKNOWN is reconciled with this identical request.
class TaskInstallCandidatePrevention {
public:
    virtual ~TaskInstallCandidatePrevention() = default;
    virtual TaskBoundaryOutcome prevent_candidate(const TaskInstallCandidateRequest& request) = 0;
};

// Blocking port for one immutable fresh install candidate per original result key.
// Candidates are retained before business install, never replaced, and remain indexed
// until positive confirmation or permanent prevention. Candidate identity is deterministic from
// the full key and canonical batch; UNKNOWN therefore retains the same retry reference.
class TaskInstallCandidateStore {
public:
    virtual ~TaskInstallCandidateStore() = default;
    virtual TaskInstallCandidateOutcome retain_candidate(const TaskResultRecord& record,
                                                         const CommitBatch& batch) = 0;
    // Current ACTIVE epoch, keyset ordered by the complete TaskResultKey, limit 1..64,
    // combined original+batch payload bytes bounded to 16 MiB (one maximum row may exceed).
    // Includes installed but not yet confirmed candidates.
    virtual Result<TaskInstallCandidatePage> scan_candidates(
        PartitionId partition, OwnerEpoch current_epoch, std::uint32_t limit,
        const std::optional<TaskResultKey>& after = std::nullopt) = 0;
    // Loads the persisted canonical batch and binds its exact candidate reference to the
    // business transaction. No caller-provided batch or proof of non-commit is accepted.
    virtual WriteOutcome install_candidate(const TaskInstallCandidateRequest& request) = 0;
    // Marks confirmation only after exact candidate link + task/receipt/journal proof under
    // current authority. A missing/mismatched proof remains unresolved, never negative.
    virtual Result<TaskResultInstallation> confirm_candidate(
        const TaskInstallCandidateRequest& request) = 0;
};

// Independent evidence-only port: one immutable successor proposal per original result
// key, bound to the exact permanently prevented root candidate. This never replaces the
// root, grants installation authority, activates a head, or authorizes redispatch.
class TaskInstallSuccessorProposalStore {
public:
    virtual ~TaskInstallSuccessorProposalStore() = default;
    // record is the exact original journal evidence with CURRENT claim.epoch. On first
    // retention the complete fresh batch must pass current epoch/full-version/write
    // guards and differ from root bytes/ref. Identical retries recheck CURRENT authority
    // and exact evidence but do not reauthorize the saved guard after head/epoch changes;
    // they preserve the original created_epoch. UNKNOWN retains the same deterministic
    // candidate reference. A different proposal permanently conflicts. Confirmation of
    // retention is evidence only and never grants installation authority.
    virtual TaskInstallCandidateOutcome retain_successor_proposal(
        const TaskResultRecord& record, const InstallCandidateRef& predecessor,
        const CommitBatch& batch) = 0;
    // request.candidate is the exact root predecessor. Current authority, exact original,
    // canonical root and permanent prevention are checked before returning nullopt.
    // Returns saved batch/guard, current record.claim.epoch, original created_epoch and
    // installed=false. Saved guards are never rewritten or authorized by this read.
    virtual Result<std::optional<TaskInstallCandidate>> lookup_successor_proposal(
        const TaskInstallCandidateRequest& predecessor) = 0;
};

// Explicit activation and installation of the single saved proposal. UNKNOWN retains
// this complete immutable binding; only record.claim.epoch is current authority.
struct TaskInstallSuccessorRequest {
    TaskResultRecord record;
    InstallCandidateRef predecessor;
    InstallCandidateRef successor;
};
struct TaskInstallSuccessorActivation {
    TaskInstallCandidate candidate;
    OwnerEpoch activation_epoch;
    UnixMillis activated_at;
    std::optional<OwnerEpoch> installed_epoch;
    std::optional<UnixMillis> installed_at;
    std::optional<UnixMillis> confirmed_at;
};
struct TaskInstallSuccessorDiscovery {
    InstallCandidateRef predecessor;
    TaskInstallSuccessorActivation activation;
};
struct TaskInstallSuccessorPage {
    std::vector<TaskInstallSuccessorDiscovery> activations;
    std::optional<TaskResultKey> next;
};

// Independent authoritative read ports. Reads preserve original evidence, saved guards
// and confirmation timestamps and grant no activation, installation or dispatch authority.
class TaskInstallSuccessorRecoveryReader {
public:
    virtual ~TaskInstallSuccessorRecoveryReader() = default;
    // Full original journal + authenticated identity/digest discover the root binding,
    // including confirmed activations, under current ACTIVE epoch and origin authority.
    virtual Result<std::optional<TaskInstallSuccessorDiscovery>> discover_successor_activation(
        const TaskResultInstallationRequest& request) = 0;
    // Unconfirmed activations, including installed rows, in full result-key order.
    // Limit 1..64; original+canonical batch budget 16 MiB (first row at most 32 MiB).
    // Every nonempty page carries the last actual key, even for a short page.
    virtual Result<TaskInstallSuccessorPage> scan_successor_activations(
        PartitionId partition, OwnerEpoch current_epoch, std::uint32_t limit,
        const std::optional<TaskResultKey>& after = std::nullopt) = 0;
};
class TaskInstallSuccessorInstallationReader {
public:
    virtual ~TaskInstallSuccessorInstallationReader() = default;
    // Exact read-only task/journal/receipt proof; never writes confirmed_at.
    virtual Result<TaskResultInstallation> confirm_successor_installation(
        const TaskInstallSuccessorRequest& request) = 0;
};

class TaskInstallSuccessorStore {
public:
    virtual ~TaskInstallSuccessorStore() = default;
    // First activation requires the saved full fresh guard; exact replays require
    // current authority, preserving the saved guard and activation epoch.
    virtual TaskBoundaryOutcome activate_successor(const TaskInstallSuccessorRequest& request) = 0;
    // nullopt requires exact outstanding evidence and the exact saved proposal.
    // Installed rows require positive task/journal/full-origin-receipt proof.
    virtual Result<std::optional<TaskInstallSuccessorActivation>> lookup_successor_activation(
        const TaskInstallSuccessorRequest& request) = 0;
    virtual WriteOutcome install_successor(const TaskInstallSuccessorRequest& request) = 0;
    virtual Result<TaskResultInstallation> confirm_successor(
        const TaskInstallSuccessorRequest& request) = 0;
};

class TaskStore {
public:
    virtual ~TaskStore() = default;
    virtual Result<std::vector<TaskClaim>> claim_due(PartitionId partition, OwnerEpoch epoch,
                                                    UnixMillis now, UnixMillis claim_until,
                                                    std::uint32_t limit) = 0;
    virtual WriteOutcome install_result(const CommitBatch& result, TaskId task,
                                        Generation generation) = 0;

    // Persists the dispatch-intent boundary (task_attempts + tasks.dispatching) in one
    // transaction before any outbound request. It revalidates owner/epoch, generation,
    // attempt and the CURRENT DB lease. Repeating the identical intent is idempotent;
    // another supplier/effect key for the same attempt is cell.dispatch_intent_conflict.
    virtual TaskBoundaryOutcome begin_dispatch(const TaskDispatchIntent& intent) = 0;
    // Records that the runner is about to hand this intent to the external executor. It
    // must be called before starting the outbound request. Repeats are idempotent.
    virtual TaskBoundaryOutcome confirm_dispatch_sent(const TaskDispatchIntent& intent) = 0;
    // Safe retry is allowed ONLY after positive proof that no outbound request was made
    // (no boundary yet, or a persisted boundary still marked intent-only). The attempt
    // audit row is preserved; generation advances so old results are fenced.
    virtual TaskBoundaryOutcome retry_undispatched(const TaskClaimRef& claim) = 0;
    // Marks an already-sent/unknown dispatch as unknown using the database clock, without
    // forcing a fake future time. The charge reservation and attempt evidence are retained.
    virtual TaskBoundaryOutcome mark_dispatch_unknown(const TaskDispatchIntent& intent) = 0;

    // Authoritative, bounded discovery after restart. Epoch is the CURRENT caller's
    // ACTIVE partition authority, not the epoch that originally claimed a task. Expiry
    // is evaluated using the database clock. Only claimed/dispatching rows are returned;
    // unknown effects remain for reconciliation and are never eligible for redispatch.
    // Limit must be 1..64. A candidate is only a hint: recover_claim rechecks every guard.
    virtual Result<TaskRecoveryPage> scan_expired_claims(
        PartitionId partition, OwnerEpoch epoch, std::uint32_t limit,
        const std::optional<TaskRecoveryCursor>& after = std::nullopt) = 0;

    // Reclaim fences the CURRENT caller epoch, complete stream/task/generation/attempt
    // and DB lease under locks. Safe retry advances generation; possibly sent attempts
    // become unknown, retaining charge and evidence. Caller time never authorizes expiry.
    virtual Result<void> recover_claim(const TaskClaimRef& claim, UnixMillis now) = 0;
};

// Maintenance port for accepted/running commands whose persisted execution_deadline
// has elapsed. It is separate from TaskStore so stores opt in explicitly. A bounded
// call locks partition -> stream -> receipt -> task, terminalizes only commands with
// no attempt/journal/candidate/charge/outbox evidence (releasing admission counters via
// the normal triggers), and marks evidence-bearing commands reconciliation_pending
// without faking a terminal result. Expiry never invents external-effect proof.
struct CommandExpiryRequest {
    PartitionId partition;
    OwnerEpoch owner_epoch;
    std::int64_t retention_ms{}; // terminal receipt retention horizon, > 0
    std::uint32_t limit{};       // bounded scan size, 1..64
};
struct CommandExpiryReport {
    std::uint32_t expired{};
    std::uint32_t reconciliation_marked{};
    std::uint32_t skipped{}; // no longer due, held, non-active lifecycle or raced
};
struct CommandExpiryUnknown {
    PartitionId partition;
    OwnerEpoch owner_epoch;
    Error observation_error;
};
using CommandExpiryOutcome =
    std::variant<CommandExpiryReport, NotCommitted, CommandExpiryUnknown>;

class CommandExpiryStore {
public:
    virtual ~CommandExpiryStore() = default;
    // Outcomes are idempotent across exact retries: terminalized receipts are not
    // selected again and reconciliation_pending rows are excluded from future scans.
    virtual CommandExpiryOutcome expire_due_commands(const CommandExpiryRequest& request) = 0;
};

} // namespace oly::cell
