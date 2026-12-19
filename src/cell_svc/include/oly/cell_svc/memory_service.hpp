// OLY · cell_svc: F3 scoped memory service contract. Mutations are server-signed Cell
// command attempts over the session's deterministic stream identity; storage owns the
// durable command receipts and never returns a negative answer for an unknown COMMIT.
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
};

} // namespace oly::cell_svc
