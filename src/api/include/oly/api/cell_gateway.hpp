// OLY · api: narrow, storage-agnostic cell gateway port.
// The HTTP/WS layer must never include libpq or reach a database directly. The application
// assembly implements this port over a CellService; methods are blocking and are only invoked
// from the bounded cell IO domain, never on a Beast reactor thread.
#pragma once

#include "oly/cell/contract.hpp"
#include "oly/cell/store.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace oly::api {

struct CellCreateRequest {
    cell::TenantId tenant;
    // Required non-nil stream identity. Reuse stream and command after a lost response.
    std::optional<cell::StreamId> stream;
    oly::PrincipalId creator;
    cell::CellId owner_cell;
    cell::OwnerEpoch owner_epoch;
    // Empty means the gateway grants the creator the full single-cell permission mask.
    std::vector<cell::AclChange> acl;
    std::vector<std::byte> current_state;
    std::uint32_t state_schema{1};
    std::string genesis_kind;
    std::vector<std::byte> genesis_payload;
    // Required non-nil caller-retry key, retained together with the stream identity.
    oly::CommandId command;
};

struct CellCreated {
    cell::StreamKey stream;
    cell::StreamVersion version;
    cell::Receipt receipt;
    cell::CommitEvidence evidence;
    bool replayed{};
};
using CellCreateOutcome = std::variant<CellCreated, cell::NotCommitted, cell::UnknownCommit>;

struct CellAppendRequest {
    cell::StreamKey stream;
    oly::PrincipalId sender;
    oly::CommandId command;
    std::uint64_t required_permissions{1ull << 1};
    std::string action;
    std::string kind;
    std::vector<std::byte> payload;
    std::vector<std::byte> canonical_input;
};

struct CellChangeMemberRequest {
    cell::StreamKey stream;
    oly::PrincipalId actor;
    oly::PrincipalId member;
    // Exact replacement mask, bits 0..62; zero explicitly revokes the member.
    std::uint64_t permissions{};
    // Required non-nil retry key. Reuse the complete request after an uncertain result.
    oly::CommandId command;
};

struct CellAppended {
    cell::Receipt receipt;
    cell::StreamVersion version;
    cell::CommitEvidence evidence;
    bool replayed{};
    std::uint32_t attempts{1};
};
using CellAppendOutcome = std::variant<CellAppended, cell::NotCommitted, cell::UnknownCommit>;

// Pure-text model task admission. The HTTP layer only supplies prompt/output bound;
// action, permissions and the supplier identity remain server-fixed.
struct CellModelTaskRequest {
    cell::StreamKey stream;
    oly::PrincipalId principal;
    oly::CommandId command;
    std::string prompt;
    std::uint32_t max_output_bytes{};
};

struct CellModelTaskAccepted {
    cell::Receipt receipt;
    cell::CommitEvidence evidence;
    bool replayed{};
    // Present on fresh admission and on same-command replay; absent only if the
    // implementation does not support task admissions (it must fail closed instead).
    std::optional<cell::TaskRecord> task;
};
using CellModelTaskOutcome =
    std::variant<CellModelTaskAccepted, cell::NotCommitted, cell::UnknownCommit>;

// Explicit cancellation of a caller-owned pending text task before dispatch/result evidence.
struct CellModelTaskCancelRequest {
    cell::StreamKey stream;
    oly::PrincipalId principal;
    oly::CommandId command;
};
struct CellModelTaskCancelled {
    cell::Receipt receipt;
    cell::CommitEvidence evidence;
    bool replayed{};
};
using CellModelTaskCancelOutcome =
    std::variant<CellModelTaskCancelled, cell::NotCommitted, cell::UnknownCommit>;

// Explicit cancellation of any caller-owned pending command for an explicit action.
struct CellCommandCancelRequest {
    cell::StreamKey stream;
    oly::PrincipalId principal;
    std::string action;
    oly::CommandId command;
    // Authenticated actor; nil means principal. A different actor must currently hold
    // member_manage permission on the stream.
    oly::PrincipalId actor;
};
using CellCommandCancelOutcome = CellModelTaskCancelOutcome;

// Authority is expressed with the portable contract types only; the api layer never
// includes the PostgreSQL adapter header.
struct CellAuthority {
    cell::AuthoritySnapshot snapshot;
    cell::CommitEvidence evidence;
};

// Blocking port. Implementations own identity issuance, version retries and evidence;
// they must never turn UnknownCommit into a negative terminal answer.
class CellGateway {
public:
    virtual ~CellGateway() = default;

    virtual CellCreateOutcome create_stream(const CellCreateRequest& request) = 0;
    virtual CellAppendOutcome append_message(const CellAppendRequest& request) = 0;
    // Optional for existing adapters; unsupported implementations must fail closed.
    virtual CellAppendOutcome change_member(const CellChangeMemberRequest&) {
        return cell::NotCommitted{err("cell.unsupported", "member changes are not supported")};
    }
    // Optional for existing adapters; unsupported implementations must fail closed.
    virtual CellModelTaskOutcome submit_model_task(const CellModelTaskRequest&) {
        return cell::NotCommitted{err("cell.unsupported", "model tasks are not supported")};
    }
    // Optional for existing adapters; unsupported implementations must fail closed.
    virtual CellModelTaskCancelOutcome cancel_model_task(const CellModelTaskCancelRequest&) {
        return cell::NotCommitted{err("cell.unsupported", "model task cancellation is not supported")};
    }
    // Optional for existing adapters; unsupported implementations must fail closed.
    virtual CellCommandCancelOutcome cancel_command(const CellCommandCancelRequest&) {
        return cell::NotCommitted{err("cell.unsupported", "command cancellation is not supported")};
    }
    virtual Result<CellAuthority> authority(const cell::StreamKey& stream,
                                            oly::PrincipalId reader,
                                            std::uint64_t required_permissions) = 0;
    virtual Result<cell::HistoryPage> history(const cell::HistoryPageRequest& request) = 0;
    virtual Result<cell::ReceiptLookup> lookup(const cell::CommandIdentity& identity,
                                               oly::PrincipalId reader) = 0;
};

} // namespace oly::api
