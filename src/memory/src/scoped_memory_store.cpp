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
    std::map<MemoryScope, ScopeMeta> metas;
    std::map<MemoryScope, ScopeIndex> indexes;
    std::function<std::int64_t()> clock;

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
        const RecordKey key{request.scope, request.memory};
        const auto it = records.find(key);
        if (it == records.end()) {
            return unexpected(err("memory.not_found", "memory not found"));
        }
        MemoryRecordView view = view_of(key, it->second);
        view.retention_state = retention_state(request.scope, request.memory);
        return view;
    }

    Result<MemoryListPage> list(const MemoryListRequest& request) {
        auto valid = validate_memory_list_request(request);
        if (!valid) return unexpected(valid.error());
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

    Result<Evaluation> evaluate(const MemoryRecallRequest& request) {
        auto valid = validate_memory_recall_request(request);
        if (!valid) return unexpected(valid.error());
        auto terms = memory_query_terms(request.query);
        if (!terms) return unexpected(terms.error());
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

} // namespace oly::memory
