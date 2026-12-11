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
};
struct ConfirmedReceipt {
    Receipt receipt;
    CommitEvidence evidence;
    bool replayed{};
};
struct NotCommitted {
    Error reason; // Positive evidence no change occurred; never infer from a timeout.
};
struct UnknownCommit {
    CommandKey key; // Reconcile under this SAME identity, never mint a retry identity.
    Error observation_error;
};
using WriteOutcome = std::variant<ConfirmedReceipt, NotCommitted, UnknownCommit>;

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
class TaskStore {
public:
    virtual ~TaskStore() = default;
    virtual Result<std::vector<TaskClaim>> claim_due(PartitionId partition, OwnerEpoch epoch,
                                                    UnixMillis now, UnixMillis claim_until,
                                                    std::uint32_t limit) = 0;
    virtual WriteOutcome install_result(const CommitBatch& result, TaskId task,
                                        Generation generation) = 0;
    // Reclaim increments generation. A possibly dispatched attempt becomes unknown;
    // expiry alone NEVER proves safe redispatch or releases the charge reservation.
    virtual Result<void> recover_claim(TaskId task, const StreamKey& stream,
                                       Generation expected, UnixMillis now) = 0;
};

} // namespace oly::cell
