// OLY · Cell: bounded transaction candidates and durable state contracts.
#pragma once

#include "oly/cell/command_identity.hpp"

#include <optional>
#include <string>
#include <vector>

namespace oly::cell {

inline constexpr std::uint32_t cell_schema_version = 1;
inline constexpr const char* cell_schema_candidate = "0001_cell_kernel_v1";

enum class CommandState { accepted, running, committed, denied, cancelled, failed };
enum class TaskState { ready, claimed, dispatching, result, unknown, terminal };
enum class OutboxState { pending, dispatching, delivered, unknown, cancelled };
enum class ReservationState { reserved, settled, released };
enum class Durability { local_flush, approved_replica_flush };

bool is_terminal(CommandState state) noexcept;
bool legal_transition(CommandState from, CommandState to) noexcept;
bool legal_transition(TaskState from, TaskState to) noexcept;

struct CommitEvidence {
    Durability level{Durability::local_flush};
    std::string database_instance;
    Generation role_generation;
    std::string commit_position; // Backend-specific, never inferred from row visibility.
};
struct Receipt {
    CommandIdentity identity;
    RequestDigest digest;
    CommandState state{CommandState::accepted};
    UnixMillis accepted_at;
    std::optional<UnixMillis> execution_deadline;
    std::optional<UnixMillis> terminal_at;
    std::optional<UnixMillis> retain_until;
    std::optional<StreamVersion> result_version;
    std::string result_code;
    std::vector<std::byte> result;
    bool reconciliation_pending{};
};
// The authenticated token and original absolute window cannot be rebound on retry.
// Existing accepted/terminal work is checked before any new-admission expiry test.
Result<void> validate_retry(const Receipt& existing, const CommandIdentity& identity,
                            const RequestDigest& digest);
struct InboxRecord {
    CommandKey key;
    CommandState state{CommandState::accepted};
    UnixMillis ready_at;
    Generation generation{1};
    std::optional<UnixMillis> claim_until;
    std::uint32_t input_schema{1};
    std::vector<std::byte> canonical_input;
};
// Independent blockers, including external attempts and fees, survive identity expiry.
struct RetentionBlockers {
    bool nonterminal_task{};
    bool unknown_attempt{};
    bool reserved_charge{};
    bool unpublished_outbox{};
    bool audit_or_recovery_hold{};
};
bool may_collect(const Receipt& receipt, UnixMillis now, const RetentionBlockers& blockers) noexcept;

struct FactDraft {
    EventId event;
    std::uint32_t schema_version{1};
    std::string kind;
    std::vector<std::byte> payload;
    std::optional<EventId> caused_by;
};
struct Fact {
    StreamKey stream;
    Sequence sequence;
    FactDraft data;
};
struct AclChange {
    PrincipalId principal;
    std::uint64_t permissions{}; // Zero revokes; persisted bigint uses bits 0..62.
};
struct TaskRecord {
    TaskId id;
    StreamKey stream;
    CommandId origin;
    TaskState state{TaskState::ready};
    Generation generation{1};
    Attempt attempt;
    UnixMillis ready_at;
    std::optional<UnixMillis> execution_deadline;
    std::optional<TicketId> ticket;
    std::vector<std::byte> input;
};
struct OutboxRecord {
    OutboxId id;
    StreamKey stream;
    CommandId origin;
    OutboxState state{OutboxState::pending};
    std::optional<TaskId> task;
    Generation generation{1};
    std::string effect_key; // Stable supplier key; unknown effects require reconciliation.
    std::vector<std::byte> payload;
};
struct ChargeReservation {
    TicketId ticket;
    PrincipalId principal;
    std::string unit;
    std::int64_t amount{};
};
struct ChargeSettlement {
    TicketId ticket;
    ReservationState state{ReservationState::settled};
    std::optional<std::int64_t> actual; // Missing usage cannot mean zero.
};

struct CommitGuard {
    PartitionId partition;
    OwnerEpoch epoch;
    StreamVersion expected;
    std::uint64_t required_permissions{};
};
// Snapshot assembled UNDER the authority transaction's row locks / serializable checks.
struct AuthoritySnapshot {
    PartitionOwner owner;
    StreamVersion version;
    Lifecycle lifecycle{Lifecycle::active};
    std::uint64_t permissions{};
};
Result<void> validate_guard(const StreamKey& stream, const CommitGuard& guard,
                            const AuthoritySnapshot& authority);

struct CommitBatch {
    CommandIdentity identity;
    RequestDigest digest;
    CommitGuard guard;
    UnixMillis now;
    CommandState terminal_state{CommandState::committed};
    std::string result_code;
    std::vector<std::byte> result;
    UnixMillis retain_until;
    Lifecycle lifecycle{Lifecycle::active};
    std::vector<std::byte> current_state;
    std::vector<FactDraft> facts;
    std::vector<AclChange> acl;
    std::vector<TaskRecord> tasks;
    std::vector<OutboxRecord> outbox;
    std::vector<ChargeReservation> reservations;
    std::vector<ChargeSettlement> settlements;
};
inline constexpr std::size_t max_commit_facts = 1024;
inline constexpr std::size_t max_commit_bytes = 4 * 1024 * 1024;
// Structural validation only. Authorization, fencing, identity reuse and funds are
// ALWAYS rechecked inside the storage transaction; this function cannot authorize writes.
Result<void> validate_batch(const CommitBatch& batch);

} // namespace oly::cell
