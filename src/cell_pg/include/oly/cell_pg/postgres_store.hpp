// OLY · cell_pg: real PostgreSQL/libpq CellStore adapter (N1 first production candidate).
// This is NOT an in-memory fixture: every operation is a short server transaction with
// row locks and real durability. It never claims replica/HA durability.
#pragma once

#include "oly/cell/store.hpp"
#include "oly/scene/store.hpp"
#include "oly/world/store.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace oly::cell {

// Additional read-only port needed to build a CommitGuard without trusting a process cache.
// The snapshot is read in one repeatable-read transaction and the ACL/partition phase is
// validated at read time. A concurrent commit/ownership change still has to be revalidated
// inside the write transaction; this read only provides a candidate guard.
struct AuthorityRead {
    AuthoritySnapshot snapshot;
    CommitEvidence evidence;
};

// Atomic stream genesis: head 0 -> head 1 with one fact, initial ACL, terminal receipt and
// inbox in the same transaction. The schema requires facts.seq > 0, so "seq 0" is represented
// by the first fact at sequence 1 immediately after head 0. Repeated identical genesis
// identity/digest returns the original result; any other request for an existing stream is
// refused rather than overwriting it.
struct GenesisRequest {
    CommandIdentity identity;
    RequestDigest digest;
    StreamKey stream;
    CellId owner_cell;
    OwnerEpoch owner_epoch;
    std::vector<AclChange> initial_acl;
    std::uint32_t state_schema{1};
    std::vector<std::byte> current_state;
    FactDraft genesis_fact;
    std::vector<std::byte> canonical_input;
    UnixMillis retain_until;
};

struct StreamGenesis {
    StreamKey stream;
    StreamVersion version;
    Receipt receipt;
    CommitEvidence evidence;
    bool replayed{};
};

using GenesisOutcome = std::variant<StreamGenesis, NotCommitted, UnknownCommit>;

// Trusted control-plane input; command is fixed across retries, including unknown COMMIT.
// No caller digest is accepted. Secrets are hashed locally and never sent to PostgreSQL.
struct AuthorityQuota {
    PrincipalId principal;
    std::string unit;
    std::int64_t limit_amount{};
};
struct AuthorityAdmissionAccount {
    PrincipalId principal;
    std::int64_t max_pending{};
    // Omission preserves existing limits and permits creation without a byte cap.
    std::optional<std::int64_t> max_pending_bytes{};
};
struct AuthorityProvisionRequest {
    TenantId tenant;
    PartitionId partition;
    CommandId command;
    CellId cell;
    OwnerEpoch epoch;
    IdentitySigningKey signing_key;
    std::string issuer_key_reference;
    std::vector<AuthorityQuota> quotas; // At most 64 unique (principal, unit) accounts.
    // At most 64 unique principals. Empty retains the original v1 provision digest.
    std::vector<AuthorityAdmissionAccount> admission_accounts;
};
struct AuthorityProvisioned {
    RequestDigest digest;
    bool replayed{};
};
struct AuthorityProvisionUnknown {
    TenantId tenant;
    PartitionId partition;
    CommandId command;
    RequestDigest digest;
    Error observation_error;
};
using AuthorityProvisionOutcome =
    std::variant<AuthorityProvisioned, NotCommitted, AuthorityProvisionUnknown>;

// Pure canonical digest/validation helper. The store always recomputes this itself.
Result<RequestDigest> digest_authority_provision(const AuthorityProvisionRequest& request);

// Controlled online admission-account reconfiguration (migration 0015). Existing
// pending counts/bytes and metered receipts are never rewritten. Expected configuration
// values give optimistic concurrency; one durable command claim makes exact retries
// idempotent. active=false rejects all new metered admissions while allowing current
// commands to drain and release quota normally.
struct AuthorityAdmissionChange {
    PrincipalId principal;
    std::int64_t max_pending{};
    std::optional<std::int64_t> max_pending_bytes{}; // nullopt = unlimited bytes
    bool retired{};
    std::int64_t expected_max_pending{};
    std::optional<std::int64_t> expected_max_pending_bytes{};
    bool expected_retired{};
};
struct AdmissionReconfigureRequest {
    TenantId tenant;
    PartitionId partition;
    CommandId command;
    std::vector<AuthorityAdmissionChange> changes; // 1..64 unique principals
};
struct AdmissionReconfigured {
    RequestDigest digest;
    bool replayed{};
};
struct AdmissionReconfigureUnknown {
    TenantId tenant;
    PartitionId partition;
    CommandId command;
    RequestDigest digest;
    Error observation_error;
};
using AdmissionReconfigureOutcome =
    std::variant<AdmissionReconfigured, NotCommitted, AdmissionReconfigureUnknown>;
Result<RequestDigest> digest_admission_reconfigure(const AdmissionReconfigureRequest& request);

// Read-only admission-account/backlog audit for one tenant/partition (migration 0015).
// All values are aggregates for counters that operators can query without exposing
// principal IDs or command rows. Unmetered pending receipts predate a matching account
// (or were admitted in non-strict mode); count-only pending receipts were metered before
// migration 0014 and intentionally have no admission_bytes. Drift fields must be zero.
struct AdmissionAccountAudit {
    std::int64_t accounts{};
    std::int64_t retired_accounts{};
    std::int64_t pending_accounts{};
    std::int64_t pending_account_bytes{};
    std::int64_t metered_pending_receipts{};
    std::int64_t metered_pending_bytes{};
    std::int64_t count_only_pending_receipts{};
    std::int64_t unmetered_pending_receipts{};
    std::int64_t unmetered_pending_input_bytes{};
    std::int64_t overdue_pending_receipts{};
    std::int64_t account_count_mismatches{};
    std::int64_t account_bytes_mismatches{};
    std::int64_t receipt_bytes_mismatches{};
    bool clean() const noexcept {
        return account_count_mismatches == 0 && account_bytes_mismatches == 0 &&
               receipt_bytes_mismatches == 0;
    }
};

// Bounded, idempotent drain of historical undated pending commands (migration 0034).
// Only accepted/running receipts that predate automatic deadline expiry
// (execution_deadline_ms IS NULL) and predate admission metering or admission bytes
// (NOT admission_metered OR admission_bytes IS NULL), accepted at or before before_ms,
// are examined in one deterministic transaction. Evidence-free commands are
// terminalized as failed/legacy_drained, releasing normal admission counters and
// reserved tickets; commands with in-flight evidence are left untouched. A durable
// requested command claim makes exact retries return the stored counts.
inline constexpr std::int64_t max_legacy_drain_retention_ms = 365ll * 24 * 3600 * 1000;
inline constexpr std::uint32_t max_legacy_drain_limit = 64;
inline constexpr std::uint32_t max_legacy_drain_scan = 512;

struct LegacyBacklogDrainRequest {
    TenantId tenant;
    PartitionId partition;
    OwnerEpoch owner_epoch;
    CommandId command;
    std::int64_t before_ms{};
    std::int64_t retention_ms{};
    std::uint32_t limit{};
};
struct LegacyBacklogDrainReport {
    RequestDigest digest;
    std::uint32_t scanned{};
    std::uint32_t drained{};
    std::uint32_t skipped_evidence{};
    std::uint32_t skipped{};
    std::uint32_t deferred{};
    bool replayed{};
};
struct LegacyBacklogDrainUnknown {
    TenantId tenant;
    PartitionId partition;
    CommandId command;
    RequestDigest digest;
    Error observation_error;
};
using LegacyBacklogDrainOutcome =
    std::variant<LegacyBacklogDrainReport, NotCommitted, LegacyBacklogDrainUnknown>;
Result<RequestDigest> digest_legacy_backlog_drain(const LegacyBacklogDrainRequest& request);

struct PostgresStoreOptions {
    // libpq conninfo (keyword/value or URI). Never logged; may contain a password.
    std::string connection_string;
    // Socket handshake budget (minimum one second). libpq may resolve DNS synchronously;
    // use hostaddr in conninfo when connection setup must avoid DNS blocking.
    int connect_timeout_seconds{10};
    // Server-side timeouts. Zero disables the corresponding server-side timeout.
    int statement_timeout_ms{30000};
    int lock_timeout_ms{5000};
    bool verify_schema{true};
    // Positive client-side budget per query, including COMMIT and protocol cleanup.
    // Uses a monotonic absolute deadline; does not bound mutex wait or a whole transaction.
    // A COMMIT whose reply is lost/times out after sending remains UnknownCommit.
    int client_query_timeout_ms{30000};
    // Fixed slot bound (1..64). Open verifies one connection; other slots connect lazily.
    // Each operation exclusively leases one slot for its entire transaction.
    int pool_size{1};
    // Positive monotonic budget for waiting on a slot, independent of connect/query IO.
    // Saturation returns cell.pool_exhausted before a transaction/COMMIT is sent.
    int pool_acquire_timeout_ms{5000};
    // Migration 0012 meters configured accounts in the receipt transaction for
    // all writers. Strict mode also refuses new admit() calls without an account.
    bool require_admission_quota{};
};

// Classification of a COMMIT reply. Kept as a pure function so the safety rule
// "timeout/disconnect after COMMIT == unknown, never failure" is directly testable.
enum class PgCommitReplyKind { command_ok, server_error, no_reply, unexpected_status };
enum class PgCommitObservation { confirmed, not_committed, unknown };

PgCommitObservation classify_pg_commit_reply(PgCommitReplyKind reply, bool connection_healthy,
                                             bool transaction_idle, std::string_view sqlstate);

class PostgresCellStore final : public CellStore, public TaskStore, public TaskResultJournal,
                                public CommandExpiryStore,
                                public TaskResultInstallationReader, public TaskInstallCandidateStore,
                                public TaskInstallCandidateLookup, public TaskInstallCandidatePrevention,
                                public TaskInstallCandidateResolutionReader,
                                public TaskInstallSuccessorProposalStore, public TaskInstallSuccessorStore,
                                public TaskInstallSuccessorRecoveryReader,
                                public TaskInstallSuccessorInstallationReader,
                                public world::WorldStore, public scene::SceneStore {
public:
    // Connects immediately and (by default) verifies schema candidate 0001.
    static Result<std::unique_ptr<PostgresCellStore>> open(PostgresStoreOptions options);

    ~PostgresCellStore() override;
    PostgresCellStore(const PostgresCellStore&) = delete;
    PostgresCellStore& operator=(const PostgresCellStore&) = delete;

    WriteOutcome admit(const AdmissionRequest& request) override;
    // CommitBatch.current_state empty means "do not rewrite current state" in this adapter;
    // a non-empty value replaces it. This keeps message appends from bumping state_revision.
    WriteOutcome commit(const CommitBatch& batch) override;
    Result<ReceiptLookup> lookup(const CommandIdentity& identity, PrincipalId reader) override;
    Result<HistoryPage> history(const HistoryPageRequest& request) override;

    // Cancels an accepted/running command only after proving no dispatch, result
    // journal, candidate, charge or outbox evidence exists for it. Terminalizes its
    // receipt, inbox and undispatched ready/claimed tasks atomically. Replaying the
    // same key returns the stored cancelled receipt; other terminal states are refused.
    WriteOutcome cancel_command(const CancelCommandRequest& request);

    // Durable task claim. Every claim is a real row-locked transaction:
    //  * the partition must be ACTIVE at the supplied epoch, otherwise cell.stale_owner;
    //  * ready tasks are selected in (ready_at, task_id) order with FOR UPDATE SKIP LOCKED;
    //  * state becomes claimed with generation+1, attempt+1 and claim_until;
    //  * a lost COMMIT reply is an explicit cell.commit_unknown error, never a claim.
    Result<std::vector<TaskClaim>> claim_due(PartitionId partition, OwnerEpoch epoch,
                                             UnixMillis now, UnixMillis claim_until,
                                             std::uint32_t limit) override;
    // Atomically commits the result batch and terminalizes the task in the SAME transaction.
    // The task row is locked and validated (stream, current generation, non-terminal state)
    // before COMMIT; a stale generation/stage rolls the whole batch back. A replay of an
    // already-terminal receipt terminates the still-pending task if its generation matches.
    WriteOutcome install_result(const CommitBatch& result, TaskId task,
                                Generation generation) override;
    // Persisted outbound boundary. Validates partition owner/epoch, task stream/generation/
    // attempt and the current DB lease, then writes task_attempts(intent) + tasks.dispatching
    // atomically. Identical repeats are idempotent; different supplier/effect identity for
    // the same attempt is an explicit conflict. No external call happens in this method.
    TaskBoundaryOutcome begin_dispatch(const TaskDispatchIntent& intent) override;
    // Persists "hand-off to the external executor is imminent" before the runner starts it.
    // A COMMIT-unknown reply is reported as unknown and the runner must NOT call out.
    TaskBoundaryOutcome confirm_dispatch_sent(const TaskDispatchIntent& intent) override;
    // Safe retry is permitted only when the caller positively proves that no outbound
    // request was made. A claimed task or an intent-only dispatching task returns to ready
    // with generation+1; the task_attempts audit row is never deleted.
    TaskBoundaryOutcome retry_undispatched(const TaskClaimRef& claim) override;
    // Marks a sent dispatch unknown using the DB clock. It never fabricates a future lease
    // time and never releases the charge reservation.
    TaskBoundaryOutcome mark_dispatch_unknown(const TaskDispatchIntent& intent) override;
    // Current ACTIVE(epoch) authorizes discovery of ALL expired claims in the partition,
    // including those left by a previous owner. Keyset pages use the durable expiry index;
    // no task input/result payload is loaded. Limit is 1..64, expiry uses the DB clock.
    Result<TaskRecoveryPage> scan_expired_claims(
        PartitionId partition, OwnerEpoch epoch, std::uint32_t limit,
        const std::optional<TaskRecoveryCursor>& after = std::nullopt) override;
    // Rechecks current owner epoch and full claim scope after locking, then DB expiry.
    // sent/unknown attempts retain their reservation and become unknown, never ready.
    Result<void> recover_claim(const TaskClaimRef& claim, UnixMillis now) override;

    TaskBoundaryOutcome retain_result(const TaskResultRecord& record) override;
    Result<TaskResultPage> scan_retained_results(
        PartitionId partition, OwnerEpoch current_epoch, std::uint32_t limit,
        const std::optional<TaskResultKey>& after = std::nullopt) override;

    // Locks partition -> stream -> task -> journal without writing any durable rows.
    // Current epoch authorizes the read; original evidence and pending identity stay intact.
    Result<TaskResultInstallation> confirm_result_installation(
        const TaskResultInstallationRequest& request) override;

    Result<std::optional<TaskInstallCandidate>> lookup_candidate(
        const TaskResultInstallationRequest& request) override;

    Result<TaskInstallCandidateResolution> resolve_candidate(
        const TaskResultInstallationRequest& request, const InstallCandidateRef& candidate) override;

    TaskInstallCandidateOutcome retain_successor_proposal(
        const TaskResultRecord& record, const InstallCandidateRef& predecessor,
        const CommitBatch& batch) override;
    Result<std::optional<TaskInstallCandidate>> lookup_successor_proposal(
        const TaskInstallCandidateRequest& predecessor) override;

    Result<std::optional<TaskInstallSuccessorDiscovery>> discover_successor_activation(
        const TaskResultInstallationRequest& request) override;
    Result<TaskInstallSuccessorPage> scan_successor_activations(
        PartitionId partition, OwnerEpoch current_epoch, std::uint32_t limit,
        const std::optional<TaskResultKey>& after = std::nullopt) override;
    Result<TaskResultInstallation> confirm_successor_installation(
        const TaskInstallSuccessorRequest& request) override;

    TaskBoundaryOutcome activate_successor(const TaskInstallSuccessorRequest& request) override;
    Result<std::optional<TaskInstallSuccessorActivation>> lookup_successor_activation(
        const TaskInstallSuccessorRequest& request) override;
    WriteOutcome install_successor(const TaskInstallSuccessorRequest& request) override;
    Result<TaskResultInstallation> confirm_successor(
        const TaskInstallSuccessorRequest& request) override;

    TaskInstallCandidateOutcome retain_candidate(const TaskResultRecord& record,
                                                const CommitBatch& batch) override;
    Result<TaskInstallCandidatePage> scan_candidates(
        PartitionId partition, OwnerEpoch current_epoch, std::uint32_t limit,
        const std::optional<TaskResultKey>& after = std::nullopt) override;
    WriteOutcome install_candidate(const TaskInstallCandidateRequest& request) override;
    TaskBoundaryOutcome prevent_candidate(const TaskInstallCandidateRequest& request) override;
    Result<TaskResultInstallation> confirm_candidate(
        const TaskInstallCandidateRequest& request) override;

    // Explicit single-cell authority bootstrap/control-plane seam. It atomically ensures a
    // partition owner row and the tenant's signing-issuer window, verifying that existing
    // ownership/material is compatible instead of overwriting it. Data-plane callers may use
    // it only when a deployment explicitly opts into provisioning; normal writes never create
    // ownership. A lost COMMIT is reported as unknown/error, never as success.
    Result<void> ensure_authority(PartitionId partition, CellId cell, OwnerEpoch epoch,
                                  TenantId tenant, const IdentitySigningKey& signing_key,
                                  std::string_view issuer_key_reference);

    // Atomic partition + exact issuer + initial quota provisioning (migration 0005).
    // A matching durable command is replayed without recreating resources or resetting
    // quota usage. Unknown COMMIT must be reconciled with this SAME complete request.
    // This seam assumes trusted control-plane composition; it does not isolate DB roles.
    AuthorityProvisionOutcome provision_authority(const AuthorityProvisionRequest& request);

    // Reconfigures existing admission accounts atomically (migration 0015). New limits
    // cannot fall below current pending counts/bytes; matching expected values are
    // required. Retired accounts keep metering current commands but refuse new ones.
    // Exact replay of a durable command returns replayed without rechecking changed state.
    AdmissionReconfigureOutcome reconfigure_admission_accounts(
        const AdmissionReconfigureRequest& request);
    // Drains historical undated legacy receipts in a bounded transaction (migration 0034).
    // Only evidence-free commands are terminalized; holds and in-flight evidence are
    // preserved. Exact retries replay the stored terminal counts under the same command.
    LegacyBacklogDrainOutcome drain_legacy_backlog(const LegacyBacklogDrainRequest& request);
    CommandExpiryOutcome expire_due_commands(const CommandExpiryRequest& request) override;

    // Read-only audit of admission counters, live input bytes, and unmetered backlog.
    // Requires migration 0015 and returns aggregates only; it never writes or changes
    // retained evidence. Reads a single SQL snapshot using the database clock.
    Result<AdmissionAccountAudit> audit_admission_accounts(TenantId tenant, PartitionId partition);

    // Genesis/create-stream. Exactly one of {new stream, idempotent replay} can succeed;
    // an existing stream under another identity/digest is not overwritten.
    GenesisOutcome create_stream(const GenesisRequest& request);
    GenesisOutcome genesis(const GenesisRequest& request) { return create_stream(request); }

    // Reads the current authority snapshot under a consistent read transaction and
    // validates that the partition is ACTIVE and the reader holds required_permissions.
    // Evidence is always local_flush; callers must not upgrade it to HA evidence.
    // evidence.role_generation is the partition owner epoch validated by the transaction
    // (a local fencing generation, NOT an HA promotion generation).
    Result<AuthorityRead> authority(const StreamKey& stream, PrincipalId reader,
                                    std::uint64_t required_permissions);

    // World/Role/Permission store (migration 0017). World identities are bound to the
    // control stream whose stream_id equals the world's 16-byte WorldId. All operations
    // fail closed with cell.schema_upgrade_required when migration 0017 is absent.
    world::WorldCreateOutcome world_create(const world::WorldCreateRequest& request) override;
    world::WorldCommandOutcome world_commit(const world::WorldCommitRequest& request) override;
    Result<world::WorldView> read_world(const world::WorldKey& key,
                                        PrincipalId reader) override;
    Result<world::WorldPage> list_worlds(const world::WorldListRequest& request) override;
    Result<std::vector<world::RoleView>> list_world_roles(const world::WorldKey& key,
                                                          PrincipalId reader) override;
    Result<std::vector<world::GrantView>> list_world_grants(const world::WorldKey& key,
                                                             PrincipalId reader) override;

    // Scene / co-presence store (migration 0018). Control-plane mutations ride
    // world_commit; data-plane writes validate the world partition ACTIVE(epoch)
    // and reuse command identity/digest replay semantics. Heartbeats update only
    // the presence lease row and never advance the world stream head.
    scene::ScenePresenceOutcome enter_scene(const scene::SceneEnterRequest& request) override;
    scene::ScenePresenceOutcome heartbeat_scene(const scene::SceneHeartbeatRequest& request) override;
    scene::SceneLeaveOutcome leave_scene(const scene::SceneLeaveRequest& request) override;
    scene::SceneMessageOutcome send_scene_message(
        const scene::SceneMessageSendRequest& request) override;
    scene::SceneModerationOutcome moderate_scene_message(
        const scene::SceneMessageModerationRequest& request) override;
    scene::SceneRetentionOutcome set_scene_message_retention(
        const scene::SceneRetentionPolicyRequest& request) override;
    Result<scene::SceneView> get_scene(const scene::SceneKey& key,
                                       PrincipalId reader) override;
    Result<std::vector<scene::SceneView>> list_scenes(const world::WorldKey& key,
                                                      PrincipalId reader) override;
    Result<std::vector<scene::SceneParticipantView>> list_scene_participants(
        const scene::SceneKey& key, PrincipalId reader) override;
    Result<std::vector<scene::ScenePresenceView>> list_scene_presence(
        const scene::SceneKey& key, PrincipalId reader) override;
    Result<std::vector<scene::SceneVisitorGrantView>> list_scene_visitors(
        const scene::SceneKey& key, PrincipalId reader) override;
    Result<scene::SceneMessagePage> list_scene_messages(
        const scene::SceneKey& key, PrincipalId reader, std::uint64_t after_seq,
        std::uint32_t limit, std::uint32_t max_bytes, bool include_hidden) override;
    Result<scene::SceneRetentionPolicyView> get_scene_message_retention(
        const scene::SceneKey& key, PrincipalId reader) override;
    Result<scene::SceneModerationPage> list_scene_message_moderation(
        const scene::SceneModerationReadRequest& request) override;

private:
    Result<std::optional<TaskInstallCandidate>> observe_candidate(
        const TaskResultInstallationRequest& request, TaskInstallCandidateResolution* resolution);
    struct Impl;
    explicit PostgresCellStore(std::unique_ptr<Impl> impl);

    // Optional task termination folded into one CommitBatch transaction. The whole
    // business commit is rolled back if the task cannot be terminalized at the same point.
    struct TaskTermination {
        TaskId task;
        Generation generation;
    };
    struct SuccessorBinding {
        TaskInstallSuccessorRequest request;
    };
    Result<std::optional<TaskInstallSuccessorActivation>> observe_successor(
        const TaskInstallSuccessorRequest& request, TaskBoundaryOutcome* activation,
        TaskResultInstallation* confirmation);
    WriteOutcome commit_batch(const CommitBatch& batch,
                              const std::optional<TaskTermination>& termination,
                              const std::optional<TaskInstallCandidateRequest>& candidate = std::nullopt,
                              const std::optional<SuccessorBinding>& successor = std::nullopt);

    std::unique_ptr<Impl> impl_;
};

// Read-only history/lookup disclosure uses the same current ACL row as writes: a missing
// row or a preserved row with zero permissions is an explicit revoke and is denied.
// This adapter does not invent permission-bit meanings beyond "non-zero membership";
// callers that need specific write bits supply them through CommitGuard.

} // namespace oly::cell
