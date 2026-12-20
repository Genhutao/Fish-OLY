// OLY · entitlement: implementation of the pure F4+ subscription ledger contract.
//
// Everything here is deterministic and side-effect free: vocabulary mapping, row shape
// validation, canonical request digests, deterministic subscription/translation
// identities and the deterministic budget CommandId used by the translation reconciler.
// Storage adapters own row locks, receipts, transactions and wall-clock timestamps.
#include "oly/entitlement/entitlement.hpp"

#include "oly/budget/budget.hpp"
#include "oly/core/hash.hpp"
#include "oly/core/ulid.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace oly::entitlement {
namespace {

using Bytes = std::vector<std::byte>;

// ── Canonical byte helpers (same framing as the other slices) ───────────────

void append_u64(Bytes& out, std::uint64_t value) {
    for (int shift = 56; shift >= 0; shift -= 8) {
        out.push_back(static_cast<std::byte>((value >> shift) & 0xffu));
    }
}

void append_bytes(Bytes& out, std::span<const std::byte> bytes) {
    append_u64(out, static_cast<std::uint64_t>(bytes.size()));
    out.insert(out.end(), bytes.begin(), bytes.end());
}

void append_text(Bytes& out, std::string_view text) {
    append_bytes(out, std::as_bytes(std::span{text.data(), text.size()}));
}

Ulid::Bytes first_16(const ContentId& digest) {
    Ulid::Bytes id{};
    std::copy_n(digest.bytes.begin(), id.size(), id.begin());
    return id;
}

template <typename Id>
Id derive_id(const cell::CommandKey& key, std::string_view domain) {
    Bytes bytes;
    append_text(bytes, domain);
    append_bytes(bytes, key.resource.tenant.bytes());
    append_bytes(bytes, key.resource.stream.bytes());
    append_bytes(bytes, key.principal.bytes());
    append_text(bytes, key.action);
    append_bytes(bytes, key.command.bytes());
    return Id::from_bytes(first_16(sha256(bytes)));
}

Bytes text_bytes(std::string_view text) {
    Bytes out;
    out.reserve(text.size());
    for (const char raw : text) {
        out.push_back(static_cast<std::byte>(static_cast<unsigned char>(raw)));
    }
    return out;
}

Bytes u64_bytes(std::uint64_t value) {
    Bytes out(8);
    for (std::size_t i = 0; i != 8; ++i) {
        out[i] = static_cast<std::byte>((value >> (56 - i * 8)) & 0xffu);
    }
    return out;
}

Bytes i64_bytes(std::int64_t value) {
    return u64_bytes(static_cast<std::uint64_t>(value));
}

template <typename Tag>
Bytes ulid_bytes(const UlidId<Tag>& id) {
    const auto& raw = id.bytes();
    return Bytes(raw.begin(), raw.end());
}

void add_field(cell::CanonicalRequest& canonical, std::string name, Bytes value) {
    canonical.fields.push_back(cell::RequestField{std::move(name), std::move(value)});
}

void add_text(cell::CanonicalRequest& canonical, std::string name, std::string_view text) {
    add_field(canonical, std::move(name), text_bytes(text));
}

void add_u64(cell::CanonicalRequest& canonical, std::string name, std::uint64_t value) {
    add_field(canonical, std::move(name), u64_bytes(value));
}

void add_i64(cell::CanonicalRequest& canonical, std::string name, std::int64_t value) {
    add_field(canonical, std::move(name), i64_bytes(value));
}

template <typename Tag>
void add_id(cell::CanonicalRequest& canonical, std::string name, const UlidId<Tag>& id) {
    add_field(canonical, std::move(name), ulid_bytes(id));
}

Result<void> require_digest(const cell::RequestDigest& provided,
                            Result<cell::RequestDigest> computed) {
    if (!computed.has_value()) return unexpected(computed.error());
    if (!(provided == *computed)) {
        return unexpected(err("entitlement.identity_conflict",
                              "request digest does not match the canonical request"));
    }
    return {};
}

Result<void> validate_mutation(const cell::CommandIdentity& identity, std::string_view action,
                               cell::TenantId tenant) {
    return validate_entitlement_command_identity(identity, action, tenant,
                                                 identity.key.principal);
}

Result<void> validate_actor(PrincipalId actor) {
    if (actor.is_nil()) {
        return unexpected(err("entitlement.invalid_actor", "authenticated actor is required"));
    }
    return {};
}

Result<void> validate_plan_and_amount(std::string_view plan_id, std::int64_t amount) {
    if (!valid_entitlement_plan(plan_id)) {
        return unexpected(err("entitlement.invalid_plan",
                              "plan must be 1..64 bytes of [a-z0-9_.-] starting lowercase"));
    }
    if (amount < 1) {
        return unexpected(err("entitlement.invalid_amount",
                              "grant amount must be a positive integer"));
    }
    if (amount > max_entitlement_amount) {
        return unexpected(err("entitlement.amount_overflow",
                              "grant amount exceeds the signed 64-bit bound"));
    }
    return {};
}

Result<void> validate_page(std::uint32_t limit, std::uint32_t maximum) {
    if (limit == 0 || limit > maximum) {
        return unexpected(
            err("entitlement.invalid_page", "page limit is outside 1..maximum"));
    }
    return {};
}

} // namespace

// ── Vocabulary ─────────────────────────────────────────────────────────────

const char* entitlement_state_name(EntitlementState state) noexcept {
    switch (state) {
        case EntitlementState::active: return "active";
        case EntitlementState::cancelled: return "cancelled";
    }
    return "";
}

std::optional<EntitlementState> entitlement_state_from_name(std::string_view name) noexcept {
    if (name == "active") return EntitlementState::active;
    if (name == "cancelled") return EntitlementState::cancelled;
    return std::nullopt;
}

const char* entitlement_translation_action_name(EntitlementTranslationAction action) noexcept {
    switch (action) {
        case EntitlementTranslationAction::grant: return "grant";
        case EntitlementTranslationAction::downgrade: return "downgrade";
    }
    return "";
}

std::optional<EntitlementTranslationAction> entitlement_translation_action_from_name(
    std::string_view name) noexcept {
    if (name == "grant") return EntitlementTranslationAction::grant;
    if (name == "downgrade") return EntitlementTranslationAction::downgrade;
    return std::nullopt;
}

const char* entitlement_role_translation_action_name(
    EntitlementRoleTranslationAction action) noexcept {
    switch (action) {
        case EntitlementRoleTranslationAction::grant_role: return "grant_role";
        case EntitlementRoleTranslationAction::revoke_role: return "revoke_role";
    }
    return "";
}

std::optional<EntitlementRoleTranslationAction> entitlement_role_translation_action_from_name(
    std::string_view name) noexcept {
    if (name == "grant_role") return EntitlementRoleTranslationAction::grant_role;
    if (name == "revoke_role") return EntitlementRoleTranslationAction::revoke_role;
    return std::nullopt;
}

const char* entitlement_translation_status_name(EntitlementTranslationStatus status) noexcept {
    switch (status) {
        case EntitlementTranslationStatus::pending: return "pending";
        case EntitlementTranslationStatus::applied: return "applied";
        case EntitlementTranslationStatus::blocked: return "blocked";
    }
    return "";
}

std::optional<EntitlementTranslationStatus> entitlement_translation_status_from_name(
    std::string_view name) noexcept {
    if (name == "pending") return EntitlementTranslationStatus::pending;
    if (name == "applied") return EntitlementTranslationStatus::applied;
    if (name == "blocked") return EntitlementTranslationStatus::blocked;
    return std::nullopt;
}

// ── Deterministic identities ───────────────────────────────────────────────

EntitlementSubscriptionId entitlement_subscription_id_for(const cell::CommandKey& key) {
    return derive_id<EntitlementSubscriptionId>(key, "oly.entitlement.subscription-id.v1");
}

EntitlementTranslationId entitlement_translation_id_for(const cell::CommandKey& key) {
    return derive_id<EntitlementTranslationId>(key, "oly.entitlement.translation-id.v1");
}

CommandId entitlement_budget_command_id_for(const EntitlementTranslationId& translation,
                                            EntitlementTranslationAction action,
                                            const CommandId& command) {
    Ulid::Bytes bytes{};
    const auto& command_bytes = command.bytes();
    std::copy_n(command_bytes.begin(), 6, bytes.begin());
    Bytes material;
    append_text(material, "oly.entitlement.budget-command.v1");
    append_bytes(material, translation.bytes());
    append_text(material, entitlement_translation_action_name(action));
    append_bytes(material, command_bytes);
    const auto hash = sha256(material);
    std::copy_n(hash.bytes.begin(), 10, bytes.begin() + 6);
    return CommandId::from_bytes(bytes);
}

std::string entitlement_source_ref(const EntitlementSubscriptionId& subscription,
                                   std::uint64_t revision) {
    return "entitlement:" + subscription.str() + ":" + std::to_string(revision);
}

EntitlementRoleTranslationId entitlement_role_translation_id_for(
    const EntitlementSubscriptionId& subscription, std::uint64_t revision,
    EntitlementRoleTranslationAction action) {
    Bytes material;
    append_text(material, "oly.entitlement.role-translation-id.v1");
    append_bytes(material, subscription.bytes());
    append_u64(material, revision);
    append_text(material, entitlement_role_translation_action_name(action));
    return EntitlementRoleTranslationId::from_bytes(first_16(sha256(material)));
}

world::GrantId entitlement_role_grant_id_for(const EntitlementRoleTranslationId& translation) {
    Bytes material;
    append_text(material, "oly.entitlement.role-grant-id.v1");
    append_bytes(material, translation.bytes());
    return world::GrantId::from_bytes(first_16(sha256(material)));
}

// ── Canonical digests ──────────────────────────────────────────────────────

Result<cell::RequestDigest> digest_subscribe_entitlement(
    const SubscribeEntitlementRequest& request) {
    cell::CanonicalRequest canonical{};
    add_u64(canonical, "schema", entitlement_request_schema_version);
    add_id(canonical, "tenant", request.tenant);
    add_text(canonical, "unit", request.unit);
    add_id(canonical, "subscriber", request.subscriber);
    add_text(canonical, "plan_id", request.plan_id);
    add_i64(canonical, "grant_amount", request.grant_amount);
    add_u64(canonical, "period_no", request.period_no);
    // Only a present role binding adds canonical fields, so digests of legacy
    // budget-only subscribe commands remain byte-identical across upgrades.
    if (request.role_binding) {
        add_id(canonical, "role_world", request.role_binding->world);
        add_text(canonical, "role_name", request.role_binding->role_name);
    }
    return cell::digest_request(request.identity.key, canonical);
}

Result<cell::RequestDigest> digest_upgrade_entitlement(const UpgradeEntitlementRequest& request) {
    cell::CanonicalRequest canonical{};
    add_u64(canonical, "schema", entitlement_request_schema_version);
    add_id(canonical, "tenant", request.tenant);
    add_id(canonical, "subscription", request.subscription);
    add_text(canonical, "plan_id", request.plan_id);
    add_i64(canonical, "grant_amount", request.new_grant_amount);
    return cell::digest_request(request.identity.key, canonical);
}

Result<cell::RequestDigest> digest_downgrade_entitlement(
    const DowngradeEntitlementRequest& request) {
    cell::CanonicalRequest canonical{};
    add_u64(canonical, "schema", entitlement_request_schema_version);
    add_id(canonical, "tenant", request.tenant);
    add_id(canonical, "subscription", request.subscription);
    add_text(canonical, "plan_id", request.plan_id);
    add_i64(canonical, "grant_amount", request.new_grant_amount);
    return cell::digest_request(request.identity.key, canonical);
}

Result<cell::RequestDigest> digest_cancel_entitlement(const CancelEntitlementRequest& request) {
    cell::CanonicalRequest canonical{};
    add_u64(canonical, "schema", entitlement_request_schema_version);
    add_id(canonical, "tenant", request.tenant);
    add_id(canonical, "subscription", request.subscription);
    return cell::digest_request(request.identity.key, canonical);
}

// ── Validation ─────────────────────────────────────────────────────────────

Result<void> validate_entitlement_tenant(cell::TenantId tenant) {
    if (tenant.is_nil()) {
        return unexpected(err("entitlement.invalid_tenant", "tenant is required"));
    }
    return {};
}

Result<void> validate_entitlement_plan(std::string_view plan_id) {
    if (!valid_entitlement_plan(plan_id)) {
        return unexpected(err("entitlement.invalid_plan",
                              "plan must be 1..64 bytes of [a-z0-9_.-] starting lowercase"));
    }
    return {};
}

Result<void> validate_entitlement_command_identity(const cell::CommandIdentity& identity,
                                                   std::string_view expected_action,
                                                   cell::TenantId tenant,
                                                   PrincipalId expected_actor) {
    const auto& key = identity.key;
    if (identity.format != cell::command_identity_version || key.resource.tenant.is_nil() ||
        key.resource.tenant != tenant || key.resource.stream.is_nil() ||
        key.principal.is_nil() || key.principal != expected_actor || key.command.is_nil() ||
        std::string_view(key.action) != expected_action ||
        identity.issuer_generation.value <= 0 || identity.issued_at.value < 0 ||
        identity.admission_until.value <= identity.issued_at.value ||
        identity.authentication.is_nil()) {
        return unexpected(err("entitlement.invalid_identity",
                              "command identity does not match tenant, action or actor"));
    }
    return {};
}

Result<void> validate_subscribe_entitlement_request(
    const SubscribeEntitlementRequest& request) {
    if (auto valid = validate_entitlement_tenant(request.tenant); !valid) return valid;
    if (!budget::valid_budget_unit(request.unit)) {
        return unexpected(err("entitlement.invalid_unit",
                              "unit must be 1..64 bytes of [a-z0-9_.-] starting alphanumeric"));
    }
    if (request.subscriber.is_nil()) {
        return unexpected(err("entitlement.invalid_subscriber", "subscriber is required"));
    }
    if (auto valid = validate_plan_and_amount(request.plan_id, request.grant_amount); !valid) {
        return valid;
    }
    if (request.period_no == 0 ||
        request.period_no >
            static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return unexpected(err("entitlement.invalid_period", "period_no must be a positive bigint"));
    }
    if (request.role_binding) {
        if (auto valid = validate_entitlement_role_binding(*request.role_binding); !valid) {
            return valid;
        }
    }
    if (auto valid = validate_mutation(request.identity, entitlement_action_subscribe,
                                       request.tenant);
        !valid) {
        return valid;
    }
    return require_digest(request.digest, digest_subscribe_entitlement(request));
}

Result<void> validate_upgrade_entitlement_request(const UpgradeEntitlementRequest& request) {
    if (auto valid = validate_entitlement_tenant(request.tenant); !valid) return valid;
    if (request.subscription.is_nil()) {
        return unexpected(err("entitlement.invalid_subscription", "subscription is required"));
    }
    if (auto valid = validate_plan_and_amount(request.plan_id, request.new_grant_amount); !valid) {
        return valid;
    }
    if (auto valid =
            validate_mutation(request.identity, entitlement_action_upgrade, request.tenant);
        !valid) {
        return valid;
    }
    return require_digest(request.digest, digest_upgrade_entitlement(request));
}

Result<void> validate_downgrade_entitlement_request(const DowngradeEntitlementRequest& request) {
    if (auto valid = validate_entitlement_tenant(request.tenant); !valid) return valid;
    if (request.subscription.is_nil()) {
        return unexpected(err("entitlement.invalid_subscription", "subscription is required"));
    }
    if (auto valid = validate_plan_and_amount(request.plan_id, request.new_grant_amount); !valid) {
        return valid;
    }
    if (auto valid =
            validate_mutation(request.identity, entitlement_action_downgrade, request.tenant);
        !valid) {
        return valid;
    }
    return require_digest(request.digest, digest_downgrade_entitlement(request));
}

Result<void> validate_cancel_entitlement_request(const CancelEntitlementRequest& request) {
    if (auto valid = validate_entitlement_tenant(request.tenant); !valid) return valid;
    if (request.subscription.is_nil()) {
        return unexpected(err("entitlement.invalid_subscription", "subscription is required"));
    }
    if (auto valid = validate_mutation(request.identity, entitlement_action_cancel,
                                       request.tenant);
        !valid) {
        return valid;
    }
    return require_digest(request.digest, digest_cancel_entitlement(request));
}

Result<void> validate_entitlement_subscription_row(const EntitlementSubscription& sub) {
    if (sub.subscription_id.is_nil() || sub.tenant.is_nil() || sub.subscriber.is_nil()) {
        return unexpected(err("entitlement.invalid_row", "subscription identity is incomplete"));
    }
    if (!budget::valid_budget_unit(sub.unit)) {
        return unexpected(err("entitlement.invalid_row", "subscription unit is invalid"));
    }
    if (!valid_entitlement_plan(sub.plan_id)) {
        return unexpected(err("entitlement.invalid_row", "subscription plan is invalid"));
    }
    if (sub.grant_amount < 1 || sub.grant_amount > max_entitlement_amount) {
        return unexpected(err("entitlement.invalid_row", "subscription amount is out of range"));
    }
    if (sub.period_no == 0 ||
        sub.period_no > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return unexpected(err("entitlement.invalid_row", "subscription period is invalid"));
    }
    switch (sub.state) {
        case EntitlementState::active:
        case EntitlementState::cancelled:
            break;
        default:
            return unexpected(err("entitlement.invalid_row", "subscription state is invalid"));
    }
    if (sub.revision == 0 || sub.applied_revision > sub.revision ||
        sub.revision > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return unexpected(err("entitlement.invalid_row", "subscription revisions are invalid"));
    }
    if (sub.created_at_ms < 0 || sub.updated_at_ms < sub.created_at_ms) {
        return unexpected(err("entitlement.invalid_row", "subscription timestamps are invalid"));
    }
    if (sub.role) {
        if (auto valid = validate_entitlement_role_binding(*sub.role); !valid) return valid;
    }
    return {};
}

Result<void> validate_entitlement_translation_row(const EntitlementTranslation& tr) {
    if (tr.translation_id.is_nil() || tr.tenant.is_nil() || tr.subscription.is_nil() ||
        tr.actor.is_nil() || tr.command.is_nil() || tr.budget_command.is_nil()) {
        return unexpected(err("entitlement.invalid_row", "translation identity is incomplete"));
    }
    if (!budget::valid_budget_unit(tr.unit)) {
        return unexpected(err("entitlement.invalid_row", "translation unit is invalid"));
    }
    if (tr.revision == 0 ||
        tr.revision > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return unexpected(err("entitlement.invalid_row", "translation revision is invalid"));
    }
    switch (tr.action) {
        case EntitlementTranslationAction::grant:
        case EntitlementTranslationAction::downgrade:
            break;
        default:
            return unexpected(err("entitlement.invalid_row", "translation action is invalid"));
    }
    if (tr.amount < 1 || tr.amount > max_entitlement_amount) {
        return unexpected(err("entitlement.invalid_row", "translation amount is invalid"));
    }
    if (tr.period_no == 0 ||
        tr.period_no > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return unexpected(err("entitlement.invalid_row", "translation period is invalid"));
    }
    if (tr.request_digest.version != cell::request_digest_version ||
        tr.request_digest.hash.is_nil()) {
        return unexpected(err("entitlement.invalid_row", "translation digest is invalid"));
    }
    if (tr.created_at_ms < 0 || tr.updated_at_ms < tr.created_at_ms) {
        return unexpected(err("entitlement.invalid_row", "translation timestamps are invalid"));
    }
    switch (tr.status) {
        case EntitlementTranslationStatus::pending:
            if (tr.budget_entry.has_value() || !tr.error_code.empty() ||
                tr.applied_at_ms.has_value()) {
                return unexpected(
                    err("entitlement.invalid_row", "pending translation carries a result"));
            }
            break;
        case EntitlementTranslationStatus::applied:
            if (!tr.budget_entry.has_value() || tr.budget_entry->is_nil() ||
                !tr.error_code.empty() || !tr.applied_at_ms.has_value() ||
                *tr.applied_at_ms < tr.created_at_ms || *tr.applied_at_ms > tr.updated_at_ms) {
                return unexpected(
                    err("entitlement.invalid_row", "applied translation lacks evidence"));
            }
            break;
        case EntitlementTranslationStatus::blocked:
            if (tr.budget_entry.has_value() || !valid_entitlement_error_code(tr.error_code) ||
                tr.applied_at_ms.has_value()) {
                return unexpected(
                    err("entitlement.invalid_row", "blocked translation lacks a valid code"));
            }
            break;
        default:
            return unexpected(err("entitlement.invalid_row", "translation status is invalid"));
    }
    return {};
}

Result<void> validate_get_entitlement_subscription_request(
    const GetEntitlementSubscriptionRequest& request) {
    if (auto valid = validate_entitlement_tenant(request.tenant); !valid) return valid;
    if (request.subscription.is_nil()) {
        return unexpected(err("entitlement.invalid_subscription", "subscription is required"));
    }
    return validate_actor(request.actor);
}

Result<void> validate_list_entitlement_subscriptions_request(
    const ListEntitlementSubscriptionsRequest& request) {
    if (auto valid = validate_entitlement_tenant(request.tenant); !valid) return valid;
    if (request.unit.has_value() && !budget::valid_budget_unit(*request.unit)) {
        return unexpected(err("entitlement.invalid_unit", "unit is invalid"));
    }
    if (auto valid = validate_page(request.limit, max_entitlement_subscription_page); !valid) {
        return valid;
    }
    if (request.after_subscription.has_value() && request.after_subscription->is_nil()) {
        return unexpected(err("entitlement.invalid_cursor", "after_subscription must be non-nil"));
    }
    return validate_actor(request.actor);
}

Result<void> validate_list_entitlement_subscription_translations_request(
    const ListEntitlementSubscriptionTranslationsRequest& request) {
    if (auto valid = validate_entitlement_tenant(request.tenant); !valid) return valid;
    if (request.subscription.is_nil()) {
        return unexpected(err("entitlement.invalid_subscription", "subscription is required"));
    }
    if (auto valid = validate_page(request.limit, max_entitlement_translation_page); !valid) {
        return valid;
    }
    if (request.after_revision.has_value() && *request.after_revision == 0) {
        return unexpected(err("entitlement.invalid_cursor", "after_revision must be positive"));
    }
    return validate_actor(request.actor);
}

Result<void> validate_list_entitlement_translations_request(
    const ListEntitlementTranslationsRequest& request) {
    if (auto valid = validate_entitlement_tenant(request.tenant); !valid) return valid;
    if (request.status.has_value()) {
        switch (*request.status) {
            case EntitlementTranslationStatus::pending:
            case EntitlementTranslationStatus::applied:
            case EntitlementTranslationStatus::blocked:
                break;
            default:
                return unexpected(
                    err("entitlement.invalid_status", "translation status filter is invalid"));
        }
    }
    if (auto valid = validate_page(request.limit, max_entitlement_translation_page); !valid) {
        return valid;
    }
    if (request.after_translation.has_value() && request.after_translation->is_nil()) {
        return unexpected(err("entitlement.invalid_cursor", "after_translation must be non-nil"));
    }
    return validate_actor(request.actor);
}

Result<void> validate_prepare_entitlement_translations_request(
    const PrepareEntitlementTranslationsRequest& request) {
    if (auto valid = validate_entitlement_tenant(request.tenant); !valid) return valid;
    if (!valid_entitlement_batch_limit(request.limit)) {
        return unexpected(err("entitlement.invalid_page",
                              "translation batch limit is outside 1..32"));
    }
    return validate_actor(request.actor);
}

Result<void> validate_complete_entitlement_translation_request(
    const CompleteEntitlementTranslationRequest& request) {
    if (auto valid = validate_entitlement_tenant(request.tenant); !valid) return valid;
    if (request.translation.is_nil()) {
        return unexpected(err("entitlement.invalid_translation", "translation is required"));
    }
    if (request.applied) {
        if (!request.budget_entry.has_value() || request.budget_entry->is_nil() ||
            !request.error_code.empty()) {
            return unexpected(err("entitlement.invalid_completion",
                                  "applied completion requires a budget entry and no error code"));
        }
    } else {
        if (request.budget_entry.has_value() ||
            !valid_entitlement_error_code(request.error_code)) {
            return unexpected(
                err("entitlement.invalid_completion",
                    "blocked completion requires a valid machine error code and no entry"));
        }
    }
    return {};
}

Result<void> validate_entitlement_role_binding(const EntitlementRoleBinding& binding) {
    if (binding.world.is_nil()) {
        return unexpected(err("entitlement.invalid_world",
                              "role binding world must be a non-nil ULID"));
    }
    if (!world::valid_role_name(binding.role_name)) {
        return unexpected(err(
            "entitlement.invalid_role",
            "role_name must be a lower-case world role name (not the reserved owner role)"));
    }
    return {};
}

Result<void> validate_entitlement_role_translation_row(
    const EntitlementRoleTranslation& tr) {
    if (tr.role_translation_id.is_nil() || tr.tenant.is_nil() || tr.subscription.is_nil() ||
        tr.world.is_nil() || tr.principal.is_nil() || tr.grant_id.is_nil() ||
        tr.actor.is_nil() || tr.command.is_nil()) {
        return unexpected(err("entitlement.invalid_row", "role translation identity is incomplete"));
    }
    if (!budget::valid_budget_unit(tr.unit)) {
        return unexpected(err("entitlement.invalid_row", "role translation unit is invalid"));
    }
    if (tr.revision == 0 ||
        tr.revision > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return unexpected(err("entitlement.invalid_row", "role translation revision is invalid"));
    }
    switch (tr.action) {
        case EntitlementRoleTranslationAction::grant_role:
        case EntitlementRoleTranslationAction::revoke_role:
            break;
        default:
            return unexpected(
                err("entitlement.invalid_row", "role translation action is invalid"));
    }
    if (!world::valid_role_name(tr.role_name)) {
        return unexpected(err("entitlement.invalid_row", "role translation role_name is invalid"));
    }
    if (tr.request_digest.version != cell::request_digest_version ||
        tr.request_digest.hash.is_nil()) {
        return unexpected(err("entitlement.invalid_row", "role translation digest is invalid"));
    }
    if (tr.created_at_ms < 0 || tr.updated_at_ms < tr.created_at_ms) {
        return unexpected(
            err("entitlement.invalid_row", "role translation timestamps are invalid"));
    }
    switch (tr.status) {
        case EntitlementTranslationStatus::pending:
            if (!tr.error_code.empty() || tr.applied_at_ms.has_value()) {
                return unexpected(
                    err("entitlement.invalid_row", "pending role translation carries a result"));
            }
            break;
        case EntitlementTranslationStatus::applied:
            if (!tr.error_code.empty() || !tr.applied_at_ms.has_value() ||
                *tr.applied_at_ms < tr.created_at_ms || *tr.applied_at_ms > tr.updated_at_ms) {
                return unexpected(
                    err("entitlement.invalid_row", "applied role translation lacks evidence"));
            }
            break;
        case EntitlementTranslationStatus::blocked:
            if (!valid_entitlement_error_code(tr.error_code) ||
                tr.applied_at_ms.has_value()) {
                return unexpected(
                    err("entitlement.invalid_row", "blocked role translation lacks a valid code"));
            }
            break;
        default:
            return unexpected(
                err("entitlement.invalid_row", "role translation status is invalid"));
    }
    return {};
}

Result<void> validate_list_entitlement_subscription_role_translations_request(
    const ListEntitlementSubscriptionRoleTranslationsRequest& request) {
    if (auto valid = validate_entitlement_tenant(request.tenant); !valid) return valid;
    if (request.subscription.is_nil()) {
        return unexpected(err("entitlement.invalid_subscription", "subscription is required"));
    }
    if (auto valid = validate_page(request.limit, max_entitlement_translation_page); !valid) {
        return valid;
    }
    if (request.after_revision.has_value() && *request.after_revision == 0) {
        return unexpected(err("entitlement.invalid_cursor", "after_revision must be positive"));
    }
    return validate_actor(request.actor);
}

Result<void> validate_list_entitlement_role_translations_request(
    const ListEntitlementRoleTranslationsRequest& request) {
    if (auto valid = validate_entitlement_tenant(request.tenant); !valid) return valid;
    if (request.status.has_value()) {
        switch (*request.status) {
            case EntitlementTranslationStatus::pending:
            case EntitlementTranslationStatus::applied:
            case EntitlementTranslationStatus::blocked:
                break;
            default:
                return unexpected(err("entitlement.invalid_status",
                                      "role translation status filter is invalid"));
        }
    }
    if (auto valid = validate_page(request.limit, max_entitlement_translation_page); !valid) {
        return valid;
    }
    if (request.after_translation.has_value() && request.after_translation->is_nil()) {
        return unexpected(
            err("entitlement.invalid_cursor", "after_role_translation must be non-nil"));
    }
    return validate_actor(request.actor);
}

Result<void> validate_prepare_entitlement_role_translations_request(
    const PrepareEntitlementRoleTranslationsRequest& request) {
    if (auto valid = validate_entitlement_tenant(request.tenant); !valid) return valid;
    if (!valid_entitlement_batch_limit(request.limit)) {
        return unexpected(err("entitlement.invalid_page",
                              "role translation batch limit is outside 1..32"));
    }
    return validate_actor(request.actor);
}

Result<void> validate_complete_entitlement_role_translation_request(
    const CompleteEntitlementRoleTranslationRequest& request) {
    if (auto valid = validate_entitlement_tenant(request.tenant); !valid) return valid;
    if (request.translation.is_nil()) {
        return unexpected(
            err("entitlement.invalid_translation", "role translation is required"));
    }
    if (request.applied) {
        if (!request.error_code.empty()) {
            return unexpected(
                err("entitlement.invalid_completion",
                    "applied role completion must not carry an error code"));
        }
    } else if (!valid_entitlement_error_code(request.error_code)) {
        return unexpected(
            err("entitlement.invalid_completion",
                "blocked role completion requires a valid machine error code"));
    }
    return {};
}

bool entitlement_subscription_transition_allowed(EntitlementState from,
                                                 EntitlementState to) noexcept {
    switch (from) {
        case EntitlementState::active:
            return to == EntitlementState::active || to == EntitlementState::cancelled;
        case EntitlementState::cancelled:
            return to == EntitlementState::active;
    }
    return false;
}

} // namespace oly::entitlement
