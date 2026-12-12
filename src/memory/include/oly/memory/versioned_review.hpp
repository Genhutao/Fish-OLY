// OLY · memory: scoped optimistic revisions over four existing review operations.
#pragma once

#include "oly/memory/identity_registry.hpp"
#include "oly/memory/memory.hpp"

namespace oly::memory {

inline constexpr const char* versioned_review_action = "memory.review.versioned";
inline constexpr const char* versioned_review_fact_type = "memory.review_versioned";
inline constexpr std::uint16_t versioned_review_schema = 1;
inline constexpr std::size_t max_versioned_review_text = 64 * 1024;
inline constexpr std::size_t max_versioned_review_payload =
    2 + (4 * 16 + 16 + 2 * 8 + 1 + 4 + 8) + (4 + 4 * 16 + 3 * 8 + 32) + (4 + 32) +
    max_versioned_review_text;

struct VersionedReviewRequest {
    IdentityScope scope;
    MemoryId memory;
    std::uint64_t candidate_revision{1};
    std::uint64_t expected_overlay_revision{};
    ReviewOp op{ReviewOp::Edit};
    // Edit only. Other operations require empty text and positive zero importance,
    // except PinImportance, whose importance must be finite and in [0,1].
    std::string content;
    double importance{};
};

struct VersionedReviewFact {
    VersionedReviewRequest request;
    cell::CommandIdentity identity;
    cell::RequestDigest digest;
};

struct VersionedReviewState {
    IdentityBinding binding;
    std::uint64_t overlay_revision{};
    Overlay overlay;
};

struct VersionedReviewResult {
    VersionedReviewState state;
    bool replayed{};
};

// No signing, admission, authorization or durable commit occurs in this component.
// The caller supplies the ORIGINAL authenticated identity and commits a fact before
// folding it. Actor need not equal owner here; authorization is the application's job.
Result<VersionedReviewFact> make_versioned_review(
    const VersionedReviewRequest& request, const cell::CommandIdentity& identity);
Result<std::vector<std::byte>> encode_versioned_review(const VersionedReviewFact& fact);
Result<VersionedReviewFact> decode_versioned_review(std::span<const std::byte> payload);
// Unsealed event: writer assigns sequence/metadata/chain and persists it.
Result<events::EventEnvelope> versioned_review_event(const VersionedReviewFact& fact);
// Exports ONE operation, not a replacement snapshot. Apply in overlay-revision order,
// once per committed command, after the caller's authorization/transaction checks.
// Re-exporting a replay is possible; callers must not reapply an old op over newer state.
Result<std::pair<ContentId, Review>> export_legacy_review(
    const IdentityRegistry& identities, const VersionedReviewFact& fact);

class VersionedReviewStore {
public:
    // Single writer. Registry must already contain the target registration. New commands
    // require exact candidate and overlay revisions; identical retries return the original
    // command result even after later overlay changes. Candidate contents/revision never change.
    Result<VersionedReviewResult> apply(const IdentityRegistry& identities,
                                       const VersionedReviewFact& fact);
    // Envelope hash/schema/identity checks only, not proof of commit or signature validity.
    // Durable reader validates stream order/chain; replay registrations before their reviews.
    Result<VersionedReviewResult> replay(const IdentityRegistry& identities,
                                        const events::EventEnvelope& event);
    Result<VersionedReviewState> get(const IdentityRegistry& identities,
                                    const IdentityScope& scope, MemoryId memory) const;
private:
    using CommandKey = std::tuple<cell::StreamKey, PrincipalId, std::string, CommandId>;
    struct Applied {
        VersionedReviewFact fact;
        VersionedReviewState result;
    };
    std::map<std::pair<IdentityScope, MemoryId>, VersionedReviewState> states_;
    std::map<CommandKey, Applied> commands_;
};

} // namespace oly::memory
