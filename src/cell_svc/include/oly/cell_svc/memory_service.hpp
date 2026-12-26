// OLY · cell_svc: F3 scoped memory service contract. Mutations are server-signed Cell
// command attempts over the session's deterministic stream identity; storage owns the
// durable command receipts and never returns a negative answer for an unknown COMMIT.
//
// Recall/explain take the domain `memory::MemoryRecallRequest` directly. Its explicit
// `include_ancestors` switch is resolved here (F5 seam): with a configured timeline store
// the persisted root -> viewer chain is converted into a `lineage::Lineage` and attached
// for the duration of the store call; without one the request fails closed with
// `timeline.lineage_unavailable` and never silently degrades to exact-session visibility.
#pragma once

#include "oly/cell/store.hpp"
#include "oly/memory/scoped_memory_store.hpp"

#include <cstdint>
#include <string>
#include <variant>

namespace oly::cell_svc {

using MemoryPutOutcome =
    std::variant<memory::MemoryRevisionResult, cell::NotCommitted, cell::UnknownCommit>;
using MemoryReviewOutcome =
    std::variant<memory::MemoryReviewResult, cell::NotCommitted, cell::UnknownCommit>;
using MemoryRetentionOutcome = std::variant<memory::MemoryRetentionResult,
                                            cell::NotCommitted, cell::UnknownCommit>;
using MemoryForgetOutcome = std::variant<memory::MemoryForgetResult,
                                         cell::NotCommitted, cell::UnknownCommit>;
using MemoryShareOutcome = std::variant<memory::MemoryShareResult,
                                        cell::NotCommitted, cell::UnknownCommit>;

struct PutMemoryRevisionRequest {
    memory::MemoryScope scope;
    oly::MemoryId memory;
    std::uint64_t expected_revision{};
    memory::MemoryRevisionInput input;
    // Required stable caller-retry key; the same command after UnknownCommit reconciles
    // the original attempt instead of becoming a second memory mutation.
    oly::CommandId command;
};

struct ReviewMemoryRequest {
    memory::MemoryScope scope;
    oly::MemoryId memory;
    std::uint64_t expected_candidate_revision{};
    std::uint64_t expected_overlay_revision{};
    memory::MemoryOverlayOp op{memory::MemoryOverlayOp::Accept};
    std::string content;
    double importance{};
    oly::MemoryId merge_target;
    oly::CommandId command;
};

struct GetMemoryRequest {
    memory::MemoryScope scope;
    oly::MemoryId memory;
    PrincipalId requester{};
    std::optional<memory::MemoryShareId> share_grant;
};

struct IssueMemoryShareRequest {
    cell::TenantId tenant;
    world::WorldId world;
    PrincipalId actor;
    PrincipalId grantee;
    PrincipalId persona;
    std::optional<SessionId> session;
    std::uint64_t permissions{memory::memory_share_perm_read};
    std::optional<std::int64_t> expires_at_ms;
    oly::CommandId command;
};

struct RevokeMemoryShareRequest {
    cell::TenantId tenant;
    world::WorldId world;
    PrincipalId actor;
    memory::MemoryShareId grant;
    oly::CommandId command;
};

struct SetMemoryRetentionRequest {
    memory::MemoryScope scope;
    std::int64_t retention_ms{0};
    oly::CommandId command;
};

struct ForgetMemoryRequest {
    memory::MemoryScope scope;
    oly::MemoryId memory;
    std::string reason;
    oly::CommandId command;
};

struct GetMemoryRetentionRequest {
    memory::MemoryScope scope;
};

struct GetMemoryForgetRequest {
    memory::MemoryScope scope;
    oly::MemoryId memory;
};

} // namespace oly::cell_svc
