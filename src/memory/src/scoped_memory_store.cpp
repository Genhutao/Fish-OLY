// OLY · memory: single-process reference implementation of ScopedMemoryStore.
// Authority maps retain immutable candidate revisions, folded overlay state,
// one-to-one legacy bindings and idempotent command receipts. The derived
// per-scope index is updated incrementally and can be rebuilt from authority.
#include "oly/memory/scoped_memory_store.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <limits>
#include <map>
#include <set>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

namespace oly::memory {
namespace {

struct RecordKey {
    MemoryScope scope;
    MemoryId memory;
    friend bool operator==(const RecordKey&, const RecordKey&) = default;
    friend auto operator<=>(const RecordKey&, const RecordKey&) = default;
};

struct ShareKey {
    cell::TenantId tenant;
    world::WorldId world;
    MemoryShareId grant;
    friend bool operator==(const ShareKey&, const ShareKey&) = default;
    friend auto operator<=>(const ShareKey&, const ShareKey&) = default;
};

struct EmbKey {
    MemoryScope scope;
    MemoryId memory;
    std::uint64_t candidate_revision{};
    std::uint64_t overlay_revision{};
    std::string model_id;
    std::string model_version;
    friend bool operator==(const EmbKey&, const EmbKey&) = default;
    friend auto operator<=>(const EmbKey&, const EmbKey&) = default;
};

using ShareCommandKey = std::tuple<cell::TenantId, world::WorldId, CommandId>;

struct ShareReceipt {
    std::uint32_t digest_version{};
    ContentId digest_hash;
    MemoryShareId grant;
};

struct ReceiptKey {
    MemoryScope scope;
    std::string action;
    CommandId command;
    friend bool operator==(const ReceiptKey&, const ReceiptKey&) = default;
    friend auto operator<=>(const ReceiptKey&, const ReceiptKey&) = default;
};

struct LegacyKey {
    MemoryScope scope;
    ContentId fingerprint;
    friend bool operator==(const LegacyKey&, const LegacyKey&) = default;
    friend auto operator<=>(const LegacyKey&, const LegacyKey&) = default;
};

struct LegacyTargetKey {
    MemoryScope scope;
    MemoryId memory;
    std::uint64_t revision{};
    friend bool operator==(const LegacyTargetKey&, const LegacyTargetKey&) = default;
    friend auto operator<=>(const LegacyTargetKey&, const LegacyTargetKey&) = default;
};

struct AuthorityRecord {
    std::map<std::uint64_t, MemoryRevisionInput> revisions;
    std::uint64_t latest_revision{};
    std::int64_t recorded_at_ms{};
    MemoryOverlayState overlay;
};

struct PolicyRecord {
    std::uint64_t revision{};
    std::int64_t retention_ms{};
    PrincipalId actor;
    CommandId command;
    std::uint32_t digest_version{};
    ContentId digest_hash;
    std::int64_t created_at_ms{};
};

struct ForgetRecord {
    MemoryForgetView view;
    std::uint32_t digest_version{};
    ContentId digest_hash;
};

struct Receipt {
    std::uint32_t digest_version{};
    ContentId digest_hash;
    std::variant<MemoryRevisionResult, MemoryReviewResult, MemoryLegacyBindingResult> result;
};

struct IndexedDoc {
    MemoryRecordView view;
    std::vector<MemoryTermFrequency> terms;
};

struct ScopeIndex {
    std::map<MemoryId, IndexedDoc> docs;
    std::map<std::string, std::set<MemoryId>> term_postings;
    std::map<std::string, std::set<MemoryId>> subject_postings;
    std::map<std::string, std::set<MemoryId>> object_postings;
    std::map<std::string, std::set<MemoryId>> predicate_postings;
};

struct ScopeMeta {
    std::uint64_t watermark{};
    std::uint64_t active_docs{};
    std::uint64_t last_update_changed_records{};
    std::uint64_t last_update_terms_added{};
    std::uint64_t last_update_terms_removed{};
    std::uint64_t last_rebuild_records{};
};

struct Evaluation {
    MemoryRecallResult recall;
    std::vector<std::string> query_terms;
    std::vector<lineage::Segment> segments;
};

MemoryRecordView view_of(const RecordKey& key, const AuthorityRecord& record) {
    MemoryRecordView view;
    view.scope = key.scope;
    view.memory = key.memory;
    view.candidate_revision = record.latest_revision;
    const auto latest = record.revisions.find(record.latest_revision);
    if (latest != record.revisions.end()) view.revision = latest->second;
    view.overlay = record.overlay;
    view.effective_state = effective_memory_state(record.overlay);
    view.effective_content = record.overlay.edited_content
                                 ? *record.overlay.edited_content
                                 : view.revision.content;
    view.effective_importance =
        record.overlay.importance ? *record.overlay.importance : view.revision.importance;
    view.reviewed = record.overlay.revision > 0;
    return view;
}

void erase_postings(ScopeIndex& index, const IndexedDoc& doc) {
    for (const auto& term : doc.terms) {
        auto it = index.term_postings.find(term.term);
        if (it == index.term_postings.end()) continue;
        it->second.erase(doc.view.memory);
        if (it->second.empty()) index.term_postings.erase(it);
    }
    const auto erase_one = [&index, &doc](std::map<std::string, std::set<MemoryId>>& postings,
                                          const std::string& value) {
        auto it = postings.find(value);
        if (it == postings.end()) return;
        it->second.erase(doc.view.memory);
        if (it->second.empty()) postings.erase(it);
    };
    if (doc.view.revision.structure) {
        erase_one(index.subject_postings, doc.view.revision.structure->subject);
        erase_one(index.object_postings, doc.view.revision.structure->object);
        erase_one(index.predicate_postings, doc.view.revision.structure->predicate);
    }
}

bool valid_receipt(const Receipt& receipt, const cell::RequestDigest& digest) {
    return receipt.digest_version == digest.version &&
           receipt.digest_hash == digest.hash;
}

bool structure_matches(const MemoryStructure& structure, const MemoryRecallRequest& request) {
    if (request.subject && structure.subject != *request.subject) return false;
    if (request.predicate && structure.predicate != *request.predicate) return false;
    if (request.object && structure.object != *request.object) return false;
    return true;
}

bool structure_filter_present(const MemoryRecallRequest& request) {
    return request.subject.has_value() || request.predicate.has_value() ||
           request.object.has_value();
}

} // namespace

struct StoredMemoryContext {
    MemoryContextHeader header;
    std::vector<MemoryContextItem> pinned;
};

struct InMemoryScopedMemoryStore::Impl {
    explicit Impl(std::function<std::int64_t()> clock_ms)
        : clock(std::move(clock_ms)) {}

    bool forgotten(const MemoryScope& scope, MemoryId memory) const {
        return forgets.contains(RecordKey{scope, memory});
    }

    std::int64_t latest_retention_ms(const MemoryScope& scope) const {
        const auto it = policies.find(scope);
        if (it == policies.end() || it->second.empty()) return 0;
        return it->second.back().retention_ms;
    }

    MemoryRetentionState retention_state(const MemoryScope& scope, MemoryId memory) const {
        if (forgotten(scope, memory)) return MemoryRetentionState::forgotten;
        const auto record_it = records.find(RecordKey{scope, memory});
        if (record_it == records.end()) return MemoryRetentionState::retained;
        return compute_memory_retention_state(false, latest_retention_ms(scope),
                                              record_it->second.recorded_at_ms, clock());
    }

    MemoryRetentionPolicyView policy_view(const MemoryScope& scope,
                                          const PolicyRecord* record) const {
        MemoryRetentionPolicyView view;
        view.scope = scope;
        if (record != nullptr) {
            view.revision = record->revision;
            view.retention_ms = record->retention_ms;
            view.updated_by = record->actor;
            view.command = record->command;
            view.updated_at_ms = record->created_at_ms;
        }
        return view;
    }

    static bool valid_policy_digest(const PolicyRecord& record,
                                    const cell::RequestDigest& digest) {
        return record.digest_version == digest.version &&
               record.digest_hash == digest.hash;
    }

    static bool valid_forget_digest(const ForgetRecord& record,
                                    const cell::RequestDigest& digest) {
        return record.digest_version == digest.version &&
               record.digest_hash == digest.hash;
    }

    void remove_index_doc(const MemoryScope& scope, MemoryId memory, ScopeMeta& meta) {
        ScopeIndex& index = indexes[scope];
        std::uint64_t removed_terms = 0;
        auto old = index.docs.find(memory);
        if (old != index.docs.end()) {
            removed_terms = old->second.terms.size();
            erase_postings(index, old->second);
            index.docs.erase(old);
        }
        meta.active_docs = static_cast<std::uint64_t>(index.docs.size());
        meta.last_update_changed_records = 1;
        meta.last_update_terms_added = 0;
        meta.last_update_terms_removed = removed_terms;
    }

    std::map<RecordKey, AuthorityRecord> records;
    std::map<ReceiptKey, Receipt> receipts;
    std::map<LegacyKey, std::pair<MemoryId, std::uint64_t>> legacy_by_fingerprint;
    std::map<LegacyTargetKey, ContentId> legacy_by_target;
    std::map<MemoryScope, std::vector<PolicyRecord>> policies;
    std::map<RecordKey, ForgetRecord> forgets;
    std::map<std::pair<MemoryScope, CommandId>, RecordKey> forget_by_command;
    std::map<ShareKey, MemoryShareGrant> shares;
    std::map<ShareCommandKey, ShareReceipt> share_issue_receipts;
    std::map<ShareCommandKey, ShareReceipt> share_revoke_receipts;
    std::map<EmbKey, std::vector<double>> embeddings;
    std::shared_ptr<const MemoryEmbeddingProvider> embedding_provider;
    std::map<MemoryScope, ScopeMeta> metas;
    std::map<MemoryScope, ScopeIndex> indexes;
    std::function<std::int64_t()> clock;
    std::map<std::tuple<cell::TenantId, world::WorldId, MemoryContextId>, StoredMemoryContext>
        contexts;

    Result<MemoryContextView> context_view_of(const StoredMemoryContext& stored,
                                              PrincipalId requester,
                                              bool replayed) const {
        if (requester.is_nil() || requester != stored.header.requester) {
            return unexpected(err("memory.permission_denied",
                                  "context belongs to a different requester"));
        }
        const auto now = clock();
        if (now >= stored.header.expires_at_ms) {
            return unexpected(err("memory.context_expired",
                                  "pinned memory context has expired"));
        }
        MemoryContextView out;
        out.header = stored.header;
        out.pinned_item_count = stored.header.item_count;
        out.wall_ms = now;
        out.replayed = replayed;
        out.items.reserve(stored.pinned.size());
        for (const auto& item : stored.pinned) {
            if (item.scope.owner != requester) {
                if (!item.share_grant) {
                    return unexpected(err("memory.permission_denied",
                                          "cross-owner context item lacks share grant"));
                }
                const auto sit = shares.find(
                    ShareKey{item.scope.tenant, item.scope.world, *item.share_grant});
                if (sit == shares.end() ||
                    !memory_share_covers_scope(sit->second, item.scope,
                                               memory_share_perm_recall, now)) {
                    return unexpected(err("memory.permission_denied",
                                          "cross-owner share grant no longer authorizes replay"));
                }
            }
            const auto rit = records.find(RecordKey{item.scope, item.memory});
            if (rit == records.end()) {
                ++out.redacted_count;
                continue;
            }
            const auto& rec = rit->second;
            if (forgotten(item.scope, item.memory) ||
                retention_state(item.scope, item.memory) != MemoryRetentionState::retained ||
                rec.overlay.deleted ||
                effective_memory_state(rec.overlay) != MemoryEffectiveState::active) {
                ++out.redacted_count;
                continue;
            }
            out.items.push_back(item);
        }
        return out;
    }

    Result<MemoryContextView> materialize_memory_context(
        const MemoryContextPinRequest& request) {
        auto valid = validate_memory_context_pin_request(request);
        if (!valid) return unexpected(valid.error());
        const auto& r = request.recall;
        const PrincipalId requester = r.requester.is_nil() ? r.scope.owner : r.requester;
        const auto policy_digest = memory_context_policy_digest(request);
        const auto binding_key = memory_context_binding_key(
            r.scope.tenant, r.scope.world, r.scope.session, request.turn_seq, policy_digest);
        const auto context_id = memory_context_derive_id(
            r.scope.tenant, r.scope.world, binding_key);
        const auto key = std::make_tuple(r.scope.tenant, r.scope.world, context_id);
        if (auto it = contexts.find(key); it != contexts.end()) {
            return context_view_of(it->second, requester, true);
        }
        auto recalled = recall(r);
        if (!recalled) return unexpected(recalled.error());
        MemoryContextHeader header;
        header.tenant = r.scope.tenant;
        header.world = r.scope.world;
        header.context_id = context_id;
        header.binding_key = binding_key;
        header.policy_digest = policy_digest;
        header.session = r.scope.session;
        header.turn_seq = request.turn_seq;
        header.requester = requester;
        header.mode = r.mode;
        header.origin = request.origin;
        header.policy_label = request.policy_label;
        header.query = r.query;
        header.created_at_ms = clock();
        header.expires_at_ms = header.created_at_ms + request.ttl_ms;
        std::vector<MemoryContextItem> items;
        for (const auto& hit : recalled->hits) {
            if (items.size() >= request.recall.limit) break;
            MemoryContextItem item;
            item.ordinal = static_cast<std::uint32_t>(items.size());
            item.scope = hit.scope;
            item.memory = hit.memory;
            item.candidate_revision = hit.candidate_revision;
            item.overlay_revision = hit.overlay_revision;
            if (hit.scope.owner != requester) {
                if (!r.share_grant) {
                    return unexpected(err("memory.permission_denied",
                                          "cross-owner hit without share grant"));
                }
                item.share_grant = r.share_grant;
            }
            item.content = hit.content;
            item.score = hit.score;
            items.push_back(std::move(item));
        }
        header.item_count = static_cast<std::uint32_t>(items.size());
        header.context_digest = memory_context_items_digest(items);
        StoredMemoryContext stored{header, std::move(items)};
        auto inserted = contexts.emplace(key, std::move(stored));
        return context_view_of(inserted.first->second, requester, false);
    }

    Result<MemoryContextView> get_memory_context(const GetMemoryContextRequest& request) {
        auto valid = validate_get_memory_context_request(request);
        if (!valid) return unexpected(valid.error());
        for (const auto& [key, stored] : contexts) {
            if (std::get<0>(key) != request.tenant || std::get<1>(key) != request.world) continue;
            if (request.context_id) {
                if (stored.header.context_id == *request.context_id) {
                    return context_view_of(stored, request.requester, true);
                }
            } else {
                if (stored.header.session == *request.session &&
                    stored.header.turn_seq == request.turn_seq &&
                    stored.header.policy_digest == *request.policy_digest) {
                    return context_view_of(stored, request.requester, true);
                }
            }
        }
        return unexpected(err("memory.context_not_found", "pinned memory context not found"));
    }

    Result<std::uint32_t> gc_expired_memory_contexts(const cell::TenantId& tenant,
                                                     std::uint32_t limit) {
        if (tenant.is_nil() || limit == 0 || limit > 256) {
            return unexpected(err("memory.invalid_limit", "context gc limit must be 1..256"));
        }
        const auto now = clock();
        std::uint32_t removed{};
        for (auto it = contexts.begin(); it != contexts.end() && removed < limit;) {
            if (std::get<0>(it->first) == tenant &&
                it->second.header.expires_at_ms <= now) {
                it = contexts.erase(it);
                ++removed;
            } else {
                ++it;
            }
        }
        return removed;
    }

    void index_memory(const MemoryScope& scope, const MemoryId& memory, ScopeMeta& meta) {
        ScopeIndex& index = indexes[scope];
        std::uint64_t removed_terms = 0;
        auto old = index.docs.find(memory);
        if (old != index.docs.end()) {
            removed_terms = old->second.terms.size();
            erase_postings(index, old->second);
            index.docs.erase(old);
        }
        std::uint64_t added_terms = 0;
        const RecordKey key{scope, memory};
        const auto record_it = records.find(key);
        if (record_it != records.end()) {
            MemoryRecordView view = view_of(key, record_it->second);
            if (retention_state(scope, memory) == MemoryRetentionState::retained &&
                view.effective_state == MemoryEffectiveState::active) {
                auto parsed = memory_document_terms(view.effective_content);
                if (parsed) {
                    IndexedDoc doc;
                    doc.view = std::move(view);
                    doc.terms = std::move(*parsed);
                    for (const auto& term : doc.terms) {
                        index.term_postings[term.term].insert(memory);
                    }
                    if (doc.view.revision.structure) {
                        index.subject_postings[doc.view.revision.structure->subject].insert(memory);
                        index.object_postings[doc.view.revision.structure->object].insert(memory);
                        index.predicate_postings[doc.view.revision.structure->predicate].insert(
                            memory);
                    }
                    added_terms = doc.terms.size();
                    index.docs.emplace(memory, std::move(doc));
                }
            }
        }
        meta.active_docs = static_cast<std::uint64_t>(index.docs.size());
        meta.last_update_changed_records = 1;
        meta.last_update_terms_added = added_terms;
        meta.last_update_terms_removed = removed_terms;
    }

    Result<MemoryRevisionResult> put_revision(const MemoryPutRevisionRequest& request) {
        auto valid = validate_memory_put_revision_request(request);
        if (!valid) return unexpected(valid.error());
        if (forgotten(request.scope, request.memory)) {
            return unexpected(err("memory.forgotten_terminal",
                                  "forgotten memory rejects further writes"));
        }
        const ReceiptKey receipt_key{request.scope, memory_revision_put_action,
                                     request.identity.key.command};
        if (const auto existing = receipts.find(receipt_key); existing != receipts.end()) {
            if (!valid_receipt(existing->second, request.digest)) {
                return unexpected(err("memory.identity_conflict",
                                      "command key reused with different request"));
            }
            auto result = std::get<MemoryRevisionResult>(existing->second.result);
            result.replayed = true;
            return result;
        }
        const RecordKey key{request.scope, request.memory};
        auto it = records.find(key);
        const std::uint64_t latest = it == records.end() ? 0 : it->second.latest_revision;
        if (request.expected_revision != latest) {
            return unexpected(err("memory.revision_conflict",
                                  "expected revision does not match current head"));
        }
        if (latest >= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
            return unexpected(err("memory.revision_exhausted", "revision overflow"));
        }
        const std::uint64_t revision = latest + 1;
        AuthorityRecord& record = records[key];
        record.revisions.emplace(revision, request.input);
        record.latest_revision = revision;
        record.recorded_at_ms = request.identity.issued_at.value;
        ScopeMeta& meta = metas[request.scope];
        meta.watermark += 1;
        index_memory(request.scope, request.memory, meta);

        MemoryRevisionResult result;
        result.scope = request.scope;
        result.memory = request.memory;
        result.revision = revision;
        result.overlay = record.overlay;
        result.overlay_revision = record.overlay.revision;
        result.overlay_base_revision = record.overlay.base_candidate_revision;
        result.effective_state = effective_memory_state(record.overlay);
        const Receipt receipt{request.digest.version, request.digest.hash, result};
        receipts.emplace(receipt_key, receipt);
        return result;
    }

    Result<MemoryReviewResult> review(const MemoryReviewRequest& request) {
        auto valid = validate_memory_review_request(request);
        if (!valid) return unexpected(valid.error());
        if (forgotten(request.scope, request.memory)) {
            return unexpected(err("memory.forgotten_terminal",
                                  "forgotten memory rejects further reviews"));
        }
        if (request.op == MemoryOverlayOp::Merge &&
            forgotten(request.scope, request.merge_target)) {
            return unexpected(err("memory.forgotten_terminal",
                                  "forgotten merge target rejects writes"));
        }
        const ReceiptKey receipt_key{request.scope, memory_review_action,
                                     request.identity.key.command};
        if (const auto existing = receipts.find(receipt_key); existing != receipts.end()) {
            if (!valid_receipt(existing->second, request.digest)) {
                return unexpected(err("memory.identity_conflict",
                                      "command key reused with different request"));
            }
            auto result = std::get<MemoryReviewResult>(existing->second.result);
            result.replayed = true;
            return result;
        }
        const RecordKey key{request.scope, request.memory};
        auto it = records.find(key);
        if (it == records.end()) {
            return unexpected(err("memory.review_target_missing", "memory head not found"));
        }
        AuthorityRecord& record = it->second;
        if (record.latest_revision != request.expected_candidate_revision) {
            return unexpected(err("memory.review_candidate_conflict",
                                  "candidate revision does not match head"));
        }
        if (record.overlay.revision != request.expected_overlay_revision) {
            return unexpected(err("memory.review_overlay_conflict",
                                  "overlay revision does not match head"));
        }
        if (request.op == MemoryOverlayOp::Merge) {
            const RecordKey target{request.scope, request.merge_target};
            if (!records.contains(target)) {
                return unexpected(err("memory.review_merge_target_missing",
                                      "merge target not found in scope"));
            }
        }
        auto next = fold_memory_overlay(record.overlay, request);
        if (!next) return unexpected(next.error());
        if (next->revision != request.expected_overlay_revision + 1) {
            return unexpected(err("memory.review_overlay_conflict",
                                  "overlay revision did not advance by one"));
        }
        record.overlay = *next;
        ScopeMeta& meta = metas[request.scope];
        meta.watermark += 1;
        index_memory(request.scope, request.memory, meta);

        MemoryReviewResult result;
        result.scope = request.scope;
        result.memory = request.memory;
        result.candidate_revision = record.latest_revision;
        result.overlay = record.overlay;
        result.overlay_revision = record.overlay.revision;
        result.overlay_base_revision = record.overlay.base_candidate_revision;
        result.effective_state = effective_memory_state(record.overlay);
        const Receipt receipt{request.digest.version, request.digest.hash, result};
        receipts.emplace(receipt_key, receipt);
        return result;
    }

    Result<MemoryLegacyBindingResult> bind_legacy(const MemoryLegacyBindRequest& request) {
        auto valid = validate_memory_legacy_bind_request(request);
        if (!valid) return unexpected(valid.error());
        if (forgotten(request.scope, request.memory)) {
            return unexpected(err("memory.forgotten_terminal",
                                  "forgotten memory rejects legacy bindings"));
        }
        const ReceiptKey receipt_key{request.scope, memory_legacy_bind_action,
                                     request.identity.key.command};
        if (const auto existing = receipts.find(receipt_key); existing != receipts.end()) {
            if (!valid_receipt(existing->second, request.digest)) {
                return unexpected(err("memory.identity_conflict",
                                      "command key reused with different request"));
            }
            auto result = std::get<MemoryLegacyBindingResult>(existing->second.result);
            result.replayed = true;
            return result;
        }
        const RecordKey record_key{request.scope, request.memory};
        const auto record = records.find(record_key);
        if (record == records.end() ||
            !record->second.revisions.contains(request.candidate_revision)) {
            return unexpected(err("memory.legacy_target_missing",
                                  "legacy binding target revision not found"));
        }
        const LegacyKey legacy_key{request.scope, request.legacy_fingerprint};
        const LegacyTargetKey target_key{request.scope, request.memory,
                                         request.candidate_revision};
        bool inserted = false;
        if (const auto existing = legacy_by_fingerprint.find(legacy_key);
            existing != legacy_by_fingerprint.end()) {
            if (existing->second.first != request.memory ||
                existing->second.second != request.candidate_revision) {
                return unexpected(err("memory.legacy_binding_conflict",
                                      "legacy fingerprint already bound to another target"));
            }
        } else {
            if (const auto reverse = legacy_by_target.find(target_key);
                reverse != legacy_by_target.end() &&
                reverse->second != request.legacy_fingerprint) {
                return unexpected(err("memory.legacy_binding_conflict",
                                      "target revision already bound to another fingerprint"));
            }
            legacy_by_fingerprint.emplace(legacy_key,
                                          std::make_pair(request.memory,
                                                         request.candidate_revision));
            legacy_by_target.emplace(target_key, request.legacy_fingerprint);
            inserted = true;
        }
        if (inserted) metas[request.scope].watermark += 1;
        ScopeMeta& meta = metas[request.scope];
        meta.active_docs = static_cast<std::uint64_t>(indexes[request.scope].docs.size());
        MemoryLegacyBindingResult result;
        result.scope = request.scope;
        result.legacy_fingerprint = request.legacy_fingerprint;
        result.memory = request.memory;
        result.candidate_revision = request.candidate_revision;
        const Receipt receipt{request.digest.version, request.digest.hash, result};
        receipts.emplace(receipt_key, receipt);
        return result;
    }

    Result<MemoryRetentionResult> set_retention(
        const MemorySetRetentionRequest& request) {
        auto valid = validate_memory_set_retention_request(request);
        if (!valid) return unexpected(valid.error());
        auto& history = policies[request.scope];
        for (const auto& existing : history) {
            if (existing.command != request.identity.key.command) continue;
            if (!valid_policy_digest(existing, request.digest)) {
                return unexpected(err("memory.identity_conflict",
                                      "command key reused with different retention request"));
            }
            MemoryRetentionResult replayed;
            replayed.policy = policy_view(request.scope, &existing);
            replayed.replayed = true;
            return replayed;
        }
        PolicyRecord record;
        record.revision = history.empty() ? 1 : history.back().revision + 1;
        record.retention_ms = request.retention_ms;
        record.actor = request.identity.key.principal;
        record.command = request.identity.key.command;
        record.digest_version = request.digest.version;
        record.digest_hash = request.digest.hash;
        record.created_at_ms = clock();
        history.push_back(record);
        MemoryRetentionResult result;
        result.policy = policy_view(request.scope, &history.back());
        return result;
    }

    Result<MemoryRetentionPolicyView> get_retention(const MemoryScope& scope) {
        auto valid = validate_memory_scope(scope);
        if (!valid) return unexpected(valid.error());
        const auto it = policies.find(scope);
        if (it == policies.end() || it->second.empty()) {
            return policy_view(scope, nullptr);
        }
        return policy_view(scope, &it->second.back());
    }

    Result<MemoryForgetResult> forget(const MemoryForgetRequest& request) {
        auto valid = validate_memory_forget_request(request);
        if (!valid) return unexpected(valid.error());
        const RecordKey key{request.scope, request.memory};
        if (const auto by_command =
                forget_by_command.find({request.scope, request.identity.key.command});
            by_command != forget_by_command.end()) {
            const auto existing = forgets.find(by_command->second);
            if (existing == forgets.end()) {
                return unexpected(err("memory.storage_corrupt", "forget index is inconsistent"));
            }
            if (!valid_forget_digest(existing->second, request.digest)) {
                return unexpected(err("memory.identity_conflict",
                                      "command key reused with different forget request"));
            }
            MemoryForgetResult replayed;
            replayed.forget = existing->second.view;
            replayed.replayed = true;
            return replayed;
        }
        if (!records.contains(key)) {
            return unexpected(err("memory.not_found", "memory not found"));
        }
        if (forgets.contains(key)) {
            return unexpected(err("memory.forget_conflict",
                                  "memory is already permanently forgotten"));
        }
        ForgetRecord record;
        record.view.scope = request.scope;
        record.view.memory = request.memory;
        record.view.reason = request.reason;
        record.view.actor = request.identity.key.principal;
        record.view.command = request.identity.key.command;
        record.view.forgotten_at_ms = clock();
        record.digest_version = request.digest.version;
        record.digest_hash = request.digest.hash;
        forgets.emplace(key, record);
        forget_by_command.emplace(std::make_pair(request.scope, request.identity.key.command),
                                  key);
        ScopeMeta& meta = metas[request.scope];
        meta.watermark += 1;
        remove_index_doc(request.scope, request.memory, meta);
        MemoryForgetResult result;
        result.forget = record.view;
        return result;
    }

    Result<MemoryForgetView> get_forget(const MemoryScope& scope, MemoryId memory) {
        auto valid = validate_memory_scope(scope);
        if (!valid) return unexpected(valid.error());
        if (memory.is_nil()) {
            return unexpected(err("memory.invalid_memory", "memory id must be non-nil"));
        }
        const auto it = forgets.find(RecordKey{scope, memory});
        if (it == forgets.end()) {
            return unexpected(err("memory.forget_not_found",
                                  "memory has not been forgotten in this scope"));
        }
        return it->second.view;
    }

    Result<MemoryLegacyBindingResult> resolve_legacy(
        const MemoryLegacyResolveRequest& request) {
        auto scope = validate_memory_scope(request.scope);
        if (!scope) return unexpected(scope.error());
        if (request.legacy_fingerprint.is_nil()) {
            return unexpected(err("memory.invalid_legacy_fingerprint",
                                  "legacy fingerprint must be non-zero"));
        }
        const LegacyKey key{request.scope, request.legacy_fingerprint};
        const auto it = legacy_by_fingerprint.find(key);
        if (it == legacy_by_fingerprint.end()) {
            return unexpected(err("memory.legacy_fingerprint_unknown",
                                  "legacy fingerprint is not mapped"));
        }
        MemoryLegacyBindingResult result;
        result.scope = request.scope;
        result.legacy_fingerprint = request.legacy_fingerprint;
        result.memory = it->second.first;
        result.candidate_revision = it->second.second;
        return result;
    }

    Result<MemoryRecordView> get(const MemoryGetRequest& request) {
        auto scope = validate_memory_scope(request.scope);
        if (!scope) return unexpected(scope.error());
        if (request.memory.is_nil()) {
            return unexpected(err("memory.invalid_memory", "memory id must be non-nil"));
        }
        auto cross = cross_owner_grant(request.scope.tenant, request.scope.world,
                                       request.scope.owner, request.requester,
                                       request.share_grant, memory_share_perm_read);
        if (!cross) return unexpected(cross.error());
        if (*cross && !memory_share_covers_scope(**cross, request.scope,
                                                 memory_share_perm_read, clock())) {
            return unexpected(err("memory.permission_denied",
                                  "share grant does not cover this memory scope"));
        }
        const RecordKey key{request.scope, request.memory};
        const auto it = records.find(key);
        if (it == records.end()) {
            return unexpected(err("memory.not_found", "memory not found"));
        }
        MemoryRecordView view = view_of(key, it->second);
        view.retention_state = retention_state(request.scope, request.memory);
        return view;
    }

    bool share_active(const MemoryShareGrant& grant, std::int64_t now) const noexcept {
        if (grant.revoked_at_ms.has_value()) return false;
        return !(grant.expires_at_ms && now >= *grant.expires_at_ms);
    }

    // Resolves cross-owner grant for read surfaces. For self-access returns nullopt.
    Result<std::optional<MemoryShareGrant>> cross_owner_grant(
        cell::TenantId tenant, world::WorldId world, PrincipalId owner,
        PrincipalId requester, const std::optional<MemoryShareId>& share_id,
        std::uint64_t required_permission) {
        const PrincipalId effective = requester.is_nil() ? owner : requester;
        if (effective.is_nil()) {
            return unexpected(err("memory.invalid_query", "requester must be non-nil"));
        }
        if (share_id && share_id->is_nil()) {
            return unexpected(err("memory.invalid_query", "share id must be non-nil"));
        }
        if (effective == owner && !share_id) return std::optional<MemoryShareGrant>{};
        if (effective == owner && share_id) return std::optional<MemoryShareGrant>{};
        if (!share_id) {
            return unexpected(err("memory.invalid_query",
                                  "cross-owner read requires explicit share grant"));
        }
        const auto it = shares.find(ShareKey{tenant, world, *share_id});
        if (it == shares.end()) {
            return unexpected(err("memory.permission_denied",
                                  "share grant does not exist or is not valid"));
        }
        const MemoryShareGrant& g = it->second;
        if (g.grantor != owner || g.grantee != effective ||
            (g.permissions & required_permission) != required_permission ||
            !share_active(g, clock())) {
            return unexpected(err("memory.permission_denied",
                                  "share grant does not authorize this read"));
        }
        return std::optional<MemoryShareGrant>{g};
    }

    Result<MemoryShareResult> issue_share(const MemoryShareIssueRequest& request) {
        auto valid = validate_memory_share_issue_request(request);
        if (!valid) return unexpected(valid.error());
        const auto cmd_key = ShareCommandKey{request.tenant, request.world,
                                             request.identity.key.command};
        const auto now = clock();
        if (request.expires_at_ms && *request.expires_at_ms <= now) {
            return unexpected(err("memory.invalid_share",
                                  "share expiry must be after current clock"));
        }
        const auto existing_cmd = share_issue_receipts.find(cmd_key);
        if (existing_cmd != share_issue_receipts.end()) {
            const auto& rc = existing_cmd->second;
            if (rc.digest_version != request.digest.version ||
                rc.digest_hash != request.digest.hash) {
                return unexpected(err("memory.identity_conflict",
                                      "share issue command reused with different digest"));
            }
            const auto git = shares.find(ShareKey{request.tenant, request.world, rc.grant});
            if (git == shares.end()) {
                return unexpected(err("memory.storage_corrupt", "share receipt target missing"));
            }
            return MemoryShareResult{git->second, true};
        }
        const ShareKey key{request.tenant, request.world, request.grant_id};
        if (shares.contains(key)) {
            return unexpected(err("memory.identity_conflict", "share grant id already exists"));
        }
        MemoryShareGrant grant;
        grant.tenant = request.tenant;
        grant.world = request.world;
        grant.grant = request.grant_id;
        grant.grantor = request.grantor;
        grant.grantee = request.grantee;
        grant.persona = request.persona;
        grant.session = request.session;
        grant.permissions = request.permissions;
        grant.issued_at_ms = now;
        grant.expires_at_ms = request.expires_at_ms;
        grant.issue_command = request.identity.key.command;
        shares.emplace(key, grant);
        share_issue_receipts.emplace(cmd_key, ShareReceipt{request.digest.version,
                                                          request.digest.hash, grant.grant});
        return MemoryShareResult{grant, false};
    }

    Result<MemoryShareResult> revoke_share(const MemoryShareRevokeRequest& request) {
        auto valid = validate_memory_share_revoke_request(request);
        if (!valid) return unexpected(valid.error());
        const auto cmd_key = ShareCommandKey{request.tenant, request.world,
                                             request.identity.key.command};
        const auto existing_cmd = share_revoke_receipts.find(cmd_key);
        if (existing_cmd != share_revoke_receipts.end()) {
            const auto& rc = existing_cmd->second;
            if (rc.digest_version != request.digest.version ||
                rc.digest_hash != request.digest.hash) {
                return unexpected(err("memory.identity_conflict",
                                      "share revoke command reused with different digest"));
            }
            const auto git = shares.find(ShareKey{request.tenant, request.world, rc.grant});
            if (git == shares.end()) {
                return unexpected(err("memory.storage_corrupt", "share receipt target missing"));
            }
            return MemoryShareResult{git->second, true};
        }
        const ShareKey key{request.tenant, request.world, request.grant};
        auto it = shares.find(key);
        if (it == shares.end()) {
            return unexpected(err("memory.share_not_found", "share grant not found"));
        }
        if (it->second.grantor != request.grantor) {
            return unexpected(err("memory.permission_denied",
                                  "only grantor may revoke a memory share"));
        }
        if (it->second.revoked_at_ms.has_value()) {
            return unexpected(err("memory.share_already_revoked",
                                  "share grant is already revoked"));
        }
        const auto now = clock();
        it->second.revoked_at_ms = now < it->second.issued_at_ms ? it->second.issued_at_ms : now;
        it->second.revoke_command = request.identity.key.command;
        share_revoke_receipts.emplace(cmd_key, ShareReceipt{request.digest.version,
                                                           request.digest.hash, request.grant});
        return MemoryShareResult{it->second, false};
    }

    Result<MemoryShareGrant> get_share(const MemoryShareGetRequest& request) {
        auto valid = validate_memory_share_get_request(request);
        if (!valid) return unexpected(valid.error());
        const auto it = shares.find(ShareKey{request.tenant, request.world, request.grant});
        if (it == shares.end()) {
            return unexpected(err("memory.share_not_found", "share grant not found"));
        }
        const auto& g = it->second;
        if (g.grantor != request.requester && g.grantee != request.requester) {
            return unexpected(err("memory.permission_denied",
                                  "requester is not a party to this share grant"));
        }
        return g;
    }

    Result<MemorySharePage> list_shares(const MemoryShareListRequest& request) {
        auto valid = validate_memory_share_list_request(request);
        if (!valid) return unexpected(valid.error());
        const auto now = clock();
        MemorySharePage page;
        const auto start = request.after_grant
                               ? shares.upper_bound(ShareKey{request.tenant, request.world,
                                                            *request.after_grant})
                               : shares.lower_bound(ShareKey{request.tenant, request.world,
                                                            MemoryShareId{}});
        for (auto it = start; it != shares.end(); ++it) {
            const auto& g = it->second;
            if (g.tenant != request.tenant || g.world != request.world) break;
            if (request.direction == MemoryShareDirection::issued) {
                if (g.grantor != request.requester) continue;
                if (request.counterparty && g.grantee != *request.counterparty) continue;
            } else {
                if (g.grantee != request.requester) continue;
                if (request.counterparty && g.grantor != *request.counterparty) continue;
            }
            if (request.state != MemoryShareState::all) {
                const auto state = g.revoked_at_ms.has_value()
                                       ? MemoryShareState::revoked
                                       : (g.expires_at_ms && now >= *g.expires_at_ms
                                              ? MemoryShareState::expired
                                              : MemoryShareState::active);
                if (state != request.state) continue;
            }
            if (page.grants.size() == request.limit) {
                page.truncated = true;
                break;
            }
            page.grants.push_back(g);
        }
        return page;
    }

    Result<MemoryListPage> list(const MemoryListRequest& request) {
        auto valid = validate_memory_list_request(request);
        if (!valid) return unexpected(valid.error());
        auto cross = cross_owner_grant(request.scope.tenant, request.scope.world,
                                       request.scope.owner, request.requester,
                                       request.share_grant, memory_share_perm_read);
        if (!cross) return unexpected(cross.error());
        if (*cross) {
            const auto& g = **cross;
            if (request.scope.persona && *request.scope.persona != g.persona) {
                return unexpected(err("memory.permission_denied",
                                      "persona filter outside share grant boundary"));
            }
            if (g.session && request.scope.session &&
                *request.scope.session != *g.session) {
                return unexpected(err("memory.permission_denied",
                                      "session filter outside share grant boundary"));
            }
        }
        MemoryListPage page;
        // records is ordered by (tenant, world, owner, persona, session, memory), which
        // matches the (persona_id, session_id, memory_id) order used by the PG store.
        auto it = [&] {
            const cell::TenantId t = request.scope.tenant;
            const world::WorldId w = request.scope.world;
            const PrincipalId o = request.scope.owner;
            if (request.after_persona && request.after_session && request.after_memory) {
                return records.upper_bound(RecordKey{
                    MemoryScope{t, w, o, *request.after_persona, *request.after_session},
                    *request.after_memory});
            }
            if (request.after_memory && request.scope.persona && request.scope.session) {
                return records.upper_bound(RecordKey{
                    MemoryScope{t, w, o, *request.scope.persona, *request.scope.session},
                    *request.after_memory});
            }
            return records.lower_bound(RecordKey{
                MemoryScope{t, w, o, PrincipalId{}, SessionId{}}, MemoryId{}});
        }();
        for (; it != records.end(); ++it) {
            const auto& key = it->first;
            if (key.scope.tenant != request.scope.tenant ||
                key.scope.world != request.scope.world ||
                key.scope.owner != request.scope.owner) {
                break;
            }
            if (request.scope.persona && key.scope.persona != *request.scope.persona) continue;
            if (request.scope.session && key.scope.session != *request.scope.session) continue;
            if (*cross) {
                const auto& g = **cross;
                if (key.scope.persona != g.persona ||
                    (g.session && key.scope.session != *g.session)) continue;
            }
            MemoryRecordView view = view_of(key, it->second);
            view.retention_state = retention_state(key.scope, key.memory);
            if (request.kind && view.revision.kind != *request.kind) continue;
            if (request.effective_state &&
                view.effective_state != *request.effective_state) {
                continue;
            }
            if (request.retention_state &&
                view.retention_state != *request.retention_state) {
                continue;
            }
            if (page.memories.size() == request.limit) {
                page.truncated = true;
                break;
            }
            page.memories.push_back(std::move(view));
        }
        return page;
    }

    void set_embedding_provider(std::shared_ptr<const MemoryEmbeddingProvider> provider) {
        embedding_provider = std::move(provider);
    }

    Result<std::vector<MemoryEmbeddingSample>> list_pending_embeddings(
        const MemoryEmbeddingPendingQuery& query) {
        auto valid = validate_memory_embedding_pending_query(query);
        if (!valid) return unexpected(valid.error());
        std::vector<MemoryEmbeddingSample> out;
        for (const auto& [key, record] : records) {
            if (key.scope.tenant != query.tenant) continue;
            if (query.world && key.scope.world != *query.world) continue;
            MemoryRecordView view = view_of(key, record);
            if (view.effective_state != MemoryEffectiveState::active) continue;
            if (retention_state(key.scope, key.memory) != MemoryRetentionState::retained) {
                continue;
            }
            const EmbKey ek{key.scope, key.memory, record.latest_revision, view.overlay.revision,
                            query.profile.model_id, query.profile.model_version};
            if (embeddings.contains(ek)) continue;
            out.push_back(MemoryEmbeddingSample{key.scope, key.memory, record.latest_revision,
                                               view.overlay.revision,
                                               view.effective_content});
            if (out.size() == query.limit) break;
        }
        return out;
    }

    Result<MemoryEmbeddingRecordResult> record_embeddings(
        const std::vector<MemoryEmbeddingRecord>& records_in) {
        if (records_in.size() > 64) {
            return unexpected(err("memory.invalid_limit", "embedding record batch must be <=64"));
        }
        for (const auto& rec : records_in) {
            auto valid = validate_memory_embedding_record(rec);
            if (!valid) return unexpected(valid.error());
        }
        MemoryEmbeddingRecordResult result;
        for (const auto& rec : records_in) {
            if (forgotten(rec.scope, rec.memory)) {
                ++result.deduplicated;
                continue;
            }
            // Apply float32 rounding identically to PostgreSQL storage for exact parity.
            auto packed = pack_embedding_f32_le(rec.values, rec.profile.dimensions);
            if (!packed) return unexpected(packed.error());
            auto rounded = unpack_embedding_f32_le(*packed);
            if (!rounded) return unexpected(rounded.error());
            const EmbKey key{rec.scope, rec.memory, rec.candidate_revision,
                             rec.overlay_revision, rec.profile.model_id,
                             rec.profile.model_version};
            auto [it, inserted] = embeddings.emplace(key, std::move(*rounded));
            (void)it;
            if (inserted) ++result.inserted;
            else ++result.deduplicated;
        }
        return result;
    }

    Result<Evaluation> evaluate_vector(const MemoryRecallRequest& request,
                                       const MemoryEmbeddingProfile& profile,
                                       const std::vector<double>& query_vec,
                                       const std::vector<std::string>& terms,
                                       std::vector<lineage::Segment> segments,
                                       std::optional<MemoryShareGrant> cross_grant) {
        Evaluation eval;
        eval.query_terms = terms;
        eval.segments = std::move(segments);
        auto& stats = eval.recall.stats;
        stats.query_terms = static_cast<std::uint32_t>(terms.size());
        stats.visible_scopes = static_cast<std::uint32_t>(eval.segments.size());
        std::set<std::string> qset(terms.begin(), terms.end());

        std::vector<MemoryRecordView> lex_views;
        std::vector<std::pair<MemoryRecordView, std::vector<double>>> vec_pairs;
        std::uint64_t total_active = 0;
        std::uint64_t embedded_active = 0;
        bool lane_truncated = false;

        for (const auto& seg : eval.segments) {
            MemoryScope scope = request.scope;
            scope.session = seg.session;
            const auto meta = metas.find(scope);
            if (meta != metas.end()) stats.watermark = std::max(stats.watermark, meta->second.watermark);
            const auto it_idx = indexes.find(scope);
            if (it_idx == indexes.end()) continue;
            const ScopeIndex& index = it_idx->second;
            std::vector<MemoryRecordView> seg_lex;
            std::vector<std::pair<MemoryRecordView, std::vector<double>>> seg_vec;
            for (const auto& [mid, doc] : index.docs) {
                const auto& v = doc.view;
                const auto ret = retention_state(scope, mid);
                const bool active_now = v.effective_state == MemoryEffectiveState::active &&
                                        ret == MemoryRetentionState::retained;
                const std::uint64_t seq = v.revision.source_seq;
                const bool in_seg = seq >= seg.from_seq && seq <= seg.to_seq;
                if (active_now && in_seg) {
                    ++total_active;
                    const EmbKey ek{scope, mid, v.candidate_revision, v.overlay.revision,
                                    profile.model_id, profile.model_version};
                    if (embeddings.contains(ek)) ++embedded_active;
                }
                if (!active_now || !in_seg) continue;
                if (request.kind && v.revision.kind != *request.kind) continue;
                if (request.valid_at_ms) {
                    const std::int64_t t = *request.valid_at_ms;
                    if (v.revision.valid_from_ms > t ||
                        (v.revision.valid_to_ms && t >= *v.revision.valid_to_ms)) continue;
                }
                if (request.as_of_ms && v.revision.observed_at_ms > *request.as_of_ms) continue;
                if (structure_filter_present(request) &&
                    (!v.revision.structure ||
                     !structure_matches(*v.revision.structure, request))) continue;
                if (cross_grant &&
                    !memory_share_covers_scope(*cross_grant, v.scope,
                                               memory_share_perm_recall, clock())) continue;

                if (request.mode != MemoryRecallMode::vector) {
                    bool term_hit = qset.empty();
                    if (!qset.empty()) {
                        for (const auto& tf : doc.terms) {
                            if (qset.contains(tf.term)) {
                                term_hit = true;
                                break;
                            }
                        }
                    }
                    if (term_hit) seg_lex.push_back(v);
                }
                const EmbKey ek{scope, mid, v.candidate_revision, v.overlay.revision,
                                profile.model_id, profile.model_version};
                const auto eit = embeddings.find(ek);
                if (eit != embeddings.end()) seg_vec.emplace_back(v, eit->second);
            }
            auto cmp_lex = [](const MemoryRecordView& a, const MemoryRecordView& b) {
                if (a.revision.observed_at_ms != b.revision.observed_at_ms) {
                    return a.revision.observed_at_ms > b.revision.observed_at_ms;
                }
                return a.memory < b.memory;
            };
            std::sort(seg_lex.begin(), seg_lex.end(), cmp_lex);
            if (seg_lex.size() > request.candidate_limit) {
                seg_lex.resize(request.candidate_limit);
                lane_truncated = true;
            }
            for (auto& v : seg_lex) lex_views.push_back(std::move(v));

            std::sort(seg_vec.begin(), seg_vec.end(),
                      [](const auto& a, const auto& b) {
                          if (a.first.revision.observed_at_ms != b.first.revision.observed_at_ms) {
                              return a.first.revision.observed_at_ms > b.first.revision.observed_at_ms;
                          }
                          return a.first.memory < b.first.memory;
                      });
            if (seg_vec.size() > request.vector_candidate_limit) {
                seg_vec.resize(request.vector_candidate_limit);
                lane_truncated = true;
            }
            for (auto& p : seg_vec) vec_pairs.push_back(std::move(p));
        }

        std::sort(lex_views.begin(), lex_views.end(),
                  [](const MemoryRecordView& a, const MemoryRecordView& b) {
                      if (a.revision.observed_at_ms != b.revision.observed_at_ms) {
                          return a.revision.observed_at_ms > b.revision.observed_at_ms;
                      }
                      if (a.memory != b.memory) return a.memory < b.memory;
                      return a.scope.session < b.scope.session;
                  });
        if (lex_views.size() > request.candidate_limit) {
            lex_views.resize(request.candidate_limit);
            lane_truncated = true;
        }
        std::sort(vec_pairs.begin(), vec_pairs.end(),
                  [](const auto& a, const auto& b) {
                      if (a.first.revision.observed_at_ms != b.first.revision.observed_at_ms) {
                          return a.first.revision.observed_at_ms > b.first.revision.observed_at_ms;
                      }
                      if (a.first.memory != b.first.memory) return a.first.memory < b.first.memory;
                      return a.first.scope.session < b.first.scope.session;
                  });
        if (vec_pairs.size() > request.vector_candidate_limit) {
            vec_pairs.resize(request.vector_candidate_limit);
            lane_truncated = true;
        }

        stats.vector_uncovered_docs = total_active - embedded_active;
        stats.vector_coverage_q16 =
            total_active == 0
                ? 65536u
                : static_cast<std::uint32_t>(
                      (embedded_active * 65536ull + total_active / 2) / total_active);
        if (request.vector_consistency == MemoryVectorConsistency::strict &&
            stats.vector_uncovered_docs > 0) {
            return unexpected(err("memory.vector_index_stale",
                                  "vector embeddings incomplete in visible scopes"));
        }

        auto fused = fuse_memory_vector_lanes(lex_views, vec_pairs, query_vec, request);
        if (!fused) return unexpected(fused.error());
        stats.candidates_considered = fused->size();
        stats.truncated = lane_truncated || fused->size() > request.limit;
        if (fused->size() > request.limit) fused->resize(request.limit);
        eval.recall.hits = std::move(*fused);
        return eval;
    }

    Result<Evaluation> evaluate(const MemoryRecallRequest& request) {
        auto valid = validate_memory_recall_request(request);
        if (!valid) return unexpected(valid.error());
        auto terms = memory_query_terms(request.query);
        if (!terms) return unexpected(terms.error());
        auto cross = cross_owner_grant(request.scope.tenant, request.scope.world,
                                       request.scope.owner, request.requester,
                                       request.share_grant, memory_share_perm_recall);
        if (!cross) return unexpected(cross.error());
        std::optional<MemoryShareGrant> cross_grant;
        if (*cross) {
            if ((*cross)->persona != request.scope.persona) {
                return unexpected(err("memory.permission_denied",
                                      "persona outside share grant boundary"));
            }
            cross_grant = **cross;
        }
        std::vector<lineage::Segment> segments;
        if (request.include_persona_sessions) {
            std::set<SessionId> session_set;
            for (const auto& [meta_scope, ignored] : metas) {
                (void)ignored;
                if (meta_scope.tenant == request.scope.tenant &&
                    meta_scope.world == request.scope.world &&
                    meta_scope.owner == request.scope.owner &&
                    meta_scope.persona == request.scope.persona) {
                    session_set.insert(meta_scope.session);
                }
            }
            if (session_set.size() > max_scoped_memory_persona_sessions) {
                return unexpected(err("memory.visibility_limit_exceeded",
                                      "persona session count exceeds recall visibility bound"));
            }
            const std::vector<SessionId> ordered(session_set.begin(), session_set.end());
            auto segs = memory_visibility_segments(request, ordered);
            if (!segs) return unexpected(segs.error());
            segments = std::move(*segs);
        } else {
            auto segs = memory_visibility_segments(request);
            if (!segs) return unexpected(segs.error());
            segments = std::move(*segs);
        }

        if (cross_grant && cross_grant->session) {
            std::vector<lineage::Segment> narrowed;
            for (const auto& seg : segments) {
                if (seg.session == *cross_grant->session) narrowed.push_back(seg);
            }
            segments = std::move(narrowed);
        }
        if (request.mode != MemoryRecallMode::lexical) {
            auto resolved_vec = resolve_recall_query_vector(request, embedding_provider);
            if (!resolved_vec) return unexpected(resolved_vec.error());
            return evaluate_vector(request, resolved_vec->first, resolved_vec->second, *terms,
                                   std::move(segments), cross_grant);
        }

        Evaluation eval;
        eval.query_terms = *terms;
        eval.segments = std::move(segments);
        auto& stats = eval.recall.stats;
        stats.index_version = memory_index_version;
        stats.visible_scopes = static_cast<std::uint32_t>(eval.segments.size());
        stats.query_terms = static_cast<std::uint32_t>(eval.query_terms.size());

        for (const auto& segment : eval.segments) {
            if (const auto meta = metas.find(MemoryScope{request.scope.tenant,
                                                         request.scope.world,
                                                         request.scope.owner,
                                                         request.scope.persona,
                                                         segment.session});
                meta != metas.end()) {
                stats.watermark = std::max(stats.watermark, meta->second.watermark);
            }
        }

        struct PassingCandidate {
            MemoryScope scope;
            MemoryId memory;
            const IndexedDoc* doc;
        };
        std::set<RecordKey> seen_keys;
        std::vector<PassingCandidate> passing;
        for (const auto& segment : eval.segments) {
            MemoryScope scope = request.scope;
            scope.session = segment.session;
            const auto index_it = indexes.find(scope);
            if (index_it == indexes.end()) continue;
            const ScopeIndex& index = index_it->second;
            std::set<MemoryId> candidates;
            if (!eval.query_terms.empty()) {
                for (const auto& term : eval.query_terms) {
                    const auto posting = index.term_postings.find(term);
                    if (posting == index.term_postings.end()) continue;
                    candidates.insert(posting->second.begin(), posting->second.end());
                }
            } else if (request.subject) {
                const auto posting = index.subject_postings.find(*request.subject);
                if (posting != index.subject_postings.end()) {
                    candidates.insert(posting->second.begin(), posting->second.end());
                }
            } else if (request.predicate) {
                const auto posting = index.predicate_postings.find(*request.predicate);
                if (posting != index.predicate_postings.end()) {
                    candidates.insert(posting->second.begin(), posting->second.end());
                }
            } else if (request.object) {
                const auto posting = index.object_postings.find(*request.object);
                if (posting != index.object_postings.end()) {
                    candidates.insert(posting->second.begin(), posting->second.end());
                }
            } else {
                for (const auto& [memory, ignored] : index.docs) {
                    (void)ignored;
                    candidates.insert(memory);
                }
            }
            for (const auto& memory : candidates) {
                const auto doc_it = index.docs.find(memory);
                if (doc_it == index.docs.end()) continue;
                const IndexedDoc& doc = doc_it->second;
                const RecordKey key{scope, memory};
                if (!seen_keys.insert(key).second) continue;
                if (cross_grant &&
                    !memory_share_covers_scope(*cross_grant, scope,
                                               memory_share_perm_recall, clock())) {
                    ++stats.rejected_scope;
                    continue;
                }
                if (retention_state(scope, memory) != MemoryRetentionState::retained) {
                    ++stats.rejected_retention;
                    continue;
                }
                if (doc.view.effective_state != MemoryEffectiveState::active) {
                    ++stats.rejected_hidden;
                    continue;
                }
                if (request.kind && doc.view.revision.kind != *request.kind) {
                    ++stats.rejected_kind;
                    continue;
                }
                const std::uint64_t seq = doc.view.revision.source_seq;
                if (seq < segment.from_seq || seq > segment.to_seq) {
                    ++stats.rejected_lineage;
                    continue;
                }
                if (request.valid_at_ms) {
                    const std::int64_t t = *request.valid_at_ms;
                    const auto& rev = doc.view.revision;
                    if (rev.valid_from_ms > t ||
                        (rev.valid_to_ms && t >= *rev.valid_to_ms)) {
                        ++stats.rejected_temporal;
                        continue;
                    }
                }
                if (request.as_of_ms && doc.view.revision.observed_at_ms > *request.as_of_ms) {
                    ++stats.rejected_temporal;
                    continue;
                }
                if (structure_filter_present(request)) {
                    if (!doc.view.revision.structure ||
                        !structure_matches(*doc.view.revision.structure, request)) {
                        ++stats.rejected_structure;
                        continue;
                    }
                }
                passing.push_back(PassingCandidate{scope, memory, &doc});
            }
        }
        // Match the PostgreSQL pre-limit ordering (observed_at_ms DESC, memory_id ASC,
        // session_id ASC) before applying candidate_limit so reference and PG recall
        // select the same candidate set under truncation pressure.
        std::sort(passing.begin(), passing.end(),
                  [](const PassingCandidate& a, const PassingCandidate& b) {
                      if (a.doc->view.revision.observed_at_ms !=
                          b.doc->view.revision.observed_at_ms) {
                          return a.doc->view.revision.observed_at_ms >
                                 b.doc->view.revision.observed_at_ms;
                      }
                      if (a.memory != b.memory) return a.memory < b.memory;
                      return a.scope.session < b.scope.session;
                  });
        stats.truncated = passing.size() > request.candidate_limit;
        if (passing.size() > request.candidate_limit) {
            passing.resize(request.candidate_limit);
        }
        stats.candidates_considered = passing.size();
        for (const auto& item : passing) {
            const MemoryRecordView& view = item.doc->view;
            auto score = score_memory_record(view, request, eval.query_terms);
            if (!score) return unexpected(score.error());
            MemoryHit hit;
            hit.scope = item.scope;
            hit.memory = item.memory;
            hit.candidate_revision = view.candidate_revision;
            hit.overlay_revision = view.overlay.revision;
            hit.overlay_base_revision = view.overlay.base_candidate_revision;
            hit.content = view.effective_content;
            hit.effective_importance = view.effective_importance;
            hit.state = view.effective_state;
            hit.reviewed = view.reviewed;
            hit.score = *score;
            hit.kind = view.revision.kind;
            eval.recall.hits.push_back(std::move(hit));
        }
        std::sort(eval.recall.hits.begin(), eval.recall.hits.end(),
                  [](const MemoryHit& a, const MemoryHit& b) {
                      if (a.score.total_q16 != b.score.total_q16) {
                          return a.score.total_q16 > b.score.total_q16;
                      }
                      if (a.memory != b.memory) return a.memory < b.memory;
                      if (a.scope.session != b.scope.session) {
                          return a.scope.session < b.scope.session;
                      }
                      return a.candidate_revision < b.candidate_revision;
                  });
        if (eval.recall.hits.size() > request.limit) eval.recall.hits.resize(request.limit);
        return eval;
    }

    Result<MemoryRecallResult> recall(const MemoryRecallRequest& request) {
        auto eval = evaluate(request);
        if (!eval) return unexpected(eval.error());
        return std::move(eval->recall);
    }

    Result<MemoryExplainResult> explain(const MemoryRecallRequest& request) {
        auto eval = evaluate(request);
        if (!eval) return unexpected(eval.error());
        MemoryExplainResult out;
        out.recall = std::move(eval->recall);
        out.query_terms = std::move(eval->query_terms);
        out.visibility = std::move(eval->segments);
        out.candidate_limit = request.candidate_limit;
        return out;
    }

    Result<MemoryRebuildResult> rebuild_scope(const MemoryScope& scope) {
        auto valid = validate_memory_scope(scope);
        if (!valid) return unexpected(valid.error());
        ScopeIndex rebuilt;
        std::uint64_t total_records = 0;
        for (const auto& [key, record] : records) {
            if (!(key.scope == scope)) continue;
            ++total_records;
            if (retention_state(scope, key.memory) != MemoryRetentionState::retained) {
                continue;
            }
            const MemoryRecordView view = view_of(key, record);
            if (view.effective_state != MemoryEffectiveState::active) continue;
            auto terms = memory_document_terms(view.effective_content);
            if (!terms) return unexpected(terms.error());
            IndexedDoc doc;
            doc.view = view;
            doc.terms = std::move(*terms);
            for (const auto& term : doc.terms) {
                rebuilt.term_postings[term.term].insert(key.memory);
            }
            if (doc.view.revision.structure) {
                rebuilt.subject_postings[doc.view.revision.structure->subject].insert(
                    key.memory);
                rebuilt.object_postings[doc.view.revision.structure->object].insert(key.memory);
                rebuilt.predicate_postings[doc.view.revision.structure->predicate].insert(
                    key.memory);
            }
            rebuilt.docs.emplace(key.memory, std::move(doc));
        }
        const std::uint64_t active = static_cast<std::uint64_t>(rebuilt.docs.size());
        indexes[scope] = std::move(rebuilt);
        ScopeMeta& meta = metas[scope];
        meta.active_docs = active;
        meta.last_update_changed_records = 0;
        meta.last_update_terms_added = 0;
        meta.last_update_terms_removed = 0;
        meta.last_rebuild_records = total_records;
        MemoryRebuildResult result;
        result.scope = scope;
        result.rebuilt_records = total_records;
        result.active_docs = active;
        result.watermark = meta.watermark;
        return result;
    }

    Result<MemoryIndexStats> index_stats(const MemoryScope& scope) {
        auto valid = validate_memory_scope(scope);
        if (!valid) return unexpected(valid.error());
        MemoryIndexStats stats;
        const auto it = metas.find(scope);
        if (it == metas.end()) return stats;
        stats.index_version = memory_index_version;
        stats.watermark = it->second.watermark;
        stats.active_docs = it->second.active_docs;
        stats.last_update_changed_records = it->second.last_update_changed_records;
        stats.last_update_terms_added = it->second.last_update_terms_added;
        stats.last_update_terms_removed = it->second.last_update_terms_removed;
        stats.last_rebuild_records = it->second.last_rebuild_records;
        return stats;
    }
};

InMemoryScopedMemoryStore::InMemoryScopedMemoryStore()
    : InMemoryScopedMemoryStore([]() {
          return std::chrono::duration_cast<std::chrono::milliseconds>(
                     std::chrono::system_clock::now().time_since_epoch())
              .count();
      }) {}

InMemoryScopedMemoryStore::InMemoryScopedMemoryStore(
    std::function<std::int64_t()> clock_ms)
    : impl_(std::make_unique<Impl>(std::move(clock_ms))) {}
InMemoryScopedMemoryStore::~InMemoryScopedMemoryStore() = default;

Result<MemoryRevisionResult> InMemoryScopedMemoryStore::put_revision(
    const MemoryPutRevisionRequest& request) {
    return impl_->put_revision(request);
}

Result<MemoryReviewResult> InMemoryScopedMemoryStore::review(
    const MemoryReviewRequest& request) {
    return impl_->review(request);
}

Result<MemoryLegacyBindingResult> InMemoryScopedMemoryStore::bind_legacy(
    const MemoryLegacyBindRequest& request) {
    return impl_->bind_legacy(request);
}

Result<MemoryRetentionResult> InMemoryScopedMemoryStore::set_retention(
    const MemorySetRetentionRequest& request) {
    return impl_->set_retention(request);
}

Result<MemoryRetentionPolicyView> InMemoryScopedMemoryStore::get_retention(
    const MemoryScope& scope) {
    return impl_->get_retention(scope);
}

Result<MemoryForgetResult> InMemoryScopedMemoryStore::forget(
    const MemoryForgetRequest& request) {
    return impl_->forget(request);
}

Result<MemoryForgetView> InMemoryScopedMemoryStore::get_forget(
    const MemoryScope& scope, MemoryId memory) {
    return impl_->get_forget(scope, memory);
}

Result<MemoryLegacyBindingResult> InMemoryScopedMemoryStore::resolve_legacy(
    const MemoryLegacyResolveRequest& request) {
    return impl_->resolve_legacy(request);
}

Result<MemoryRecordView> InMemoryScopedMemoryStore::get(const MemoryGetRequest& request) {
    return impl_->get(request);
}

Result<MemoryListPage> InMemoryScopedMemoryStore::list(const MemoryListRequest& request) {
    return impl_->list(request);
}

Result<MemoryRecallResult> InMemoryScopedMemoryStore::recall(
    const MemoryRecallRequest& request) {
    return impl_->recall(request);
}

Result<MemoryExplainResult> InMemoryScopedMemoryStore::explain(
    const MemoryRecallRequest& request) {
    return impl_->explain(request);
}

Result<MemoryRebuildResult> InMemoryScopedMemoryStore::rebuild_scope(
    const MemoryScope& scope) {
    return impl_->rebuild_scope(scope);
}

Result<MemoryIndexStats> InMemoryScopedMemoryStore::index_stats(const MemoryScope& scope) {
    return impl_->index_stats(scope);
}

Result<MemoryShareResult> InMemoryScopedMemoryStore::issue_share(
    const MemoryShareIssueRequest& request) {
    return impl_->issue_share(request);
}

Result<MemoryShareResult> InMemoryScopedMemoryStore::revoke_share(
    const MemoryShareRevokeRequest& request) {
    return impl_->revoke_share(request);
}

Result<MemoryShareGrant> InMemoryScopedMemoryStore::get_share(
    const MemoryShareGetRequest& request) {
    return impl_->get_share(request);
}

Result<MemorySharePage> InMemoryScopedMemoryStore::list_shares(
    const MemoryShareListRequest& request) {
    return impl_->list_shares(request);
}

Result<std::vector<MemoryEmbeddingSample>> InMemoryScopedMemoryStore::list_pending_embeddings(
    const MemoryEmbeddingPendingQuery& query) {
    return impl_->list_pending_embeddings(query);
}

Result<MemoryEmbeddingRecordResult> InMemoryScopedMemoryStore::record_embeddings(
    const std::vector<MemoryEmbeddingRecord>& records) {
    return impl_->record_embeddings(records);
}

void InMemoryScopedMemoryStore::set_embedding_provider(
    std::shared_ptr<const MemoryEmbeddingProvider> provider) {
    impl_->set_embedding_provider(std::move(provider));
}

Result<MemoryContextView> InMemoryScopedMemoryStore::materialize_memory_context(
    const MemoryContextPinRequest& request) {
    return impl_->materialize_memory_context(request);
}

Result<MemoryContextView> InMemoryScopedMemoryStore::get_memory_context(
    const GetMemoryContextRequest& request) {
    return impl_->get_memory_context(request);
}

Result<std::uint32_t> InMemoryScopedMemoryStore::gc_expired_memory_contexts(
    const cell::TenantId& tenant, std::uint32_t limit) {
    return impl_->gc_expired_memory_contexts(tenant, limit);
}

} // namespace oly::memory
