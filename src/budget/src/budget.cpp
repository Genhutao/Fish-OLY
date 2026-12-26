// OLY · budget: implementation of the pure F4 domain contract.
//
// Everything in this translation unit is deterministic and side-effect free: vocabulary
// mapping, tenant-scoped validation, canonical request digests, deterministic identity
// derivation, the one-way period state machine and exact integer tree algebra. Storage
// adapters own row locks, transaction boundaries and database-clock permission checks;
// the domain never reads a clock, never allocates persistent state and never talks to a
// network. Validation here is a *shape* check: signing authenticity, admission windows
// and "is this digest the one already in the receipt" stay the service/store contract.
#include "oly/budget/budget.hpp"

#include "oly/core/hash.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace oly::budget {
namespace {

using Bytes = std::vector<std::byte>;

// ── Canonical byte helpers ──────────────────────────────────────────────────
// Framing is big-endian with explicit u64 length prefixes, mirroring the Cell canonical
// request encoding (oly/cell/command_identity.hpp) so no two field boundaries are ever
// ambiguous.

void append_u64(Bytes& out, std::uint64_t value) {
    for (int shift = 56; shift >= 0; shift -= 8) {
        out.push_back(static_cast<std::byte>((value >> shift) & 0xffu));
    }
}

void append_u32(Bytes& out, std::uint32_t value) {
    for (int shift = 24; shift >= 0; shift -= 8) {
        out.push_back(static_cast<std::byte>((value >> shift) & 0xffu));
    }
}

void append_i64(Bytes& out, std::int64_t value) {
    append_u64(out, static_cast<std::uint64_t>(value));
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

// Deterministic entity identity: fixed ASCII domain tag first, then the complete
// canonical CommandKey (tenant, control stream, principal, action, command) and an
// optional command-local ordinal. The tag is length-framed so no two entity kinds, and
// no two actions of the same kind, can ever collide. The value is the first 16 bytes of
// SHA-256, matching the world/scene derivation rule.
template <typename Id>
Id derive_id(const cell::CommandKey& key, std::string_view domain,
             std::optional<std::uint32_t> ordinal = std::nullopt) {
    Bytes bytes;
    append_text(bytes, domain);
    append_bytes(bytes, key.resource.tenant.bytes());
    append_bytes(bytes, key.resource.stream.bytes());
    append_bytes(bytes, key.principal.bytes());
    append_text(bytes, key.action);
    append_bytes(bytes, key.command.bytes());
    if (ordinal.has_value()) append_u32(bytes, *ordinal);
    return Id::from_bytes(first_16(sha256(bytes)));
}

// ── Canonical request field helpers ────────────────────────────────────────
// digest_request frames each value with its length and sorts/unique-checks names, so a
// field value is the raw canonical encoding only (no inner framing for scalars).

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

// Canonical enumeration tag: an explicit event name keeps a digest semantically
// self-describing instead of relying only on the signed key's action string.
void add_event(cell::CanonicalRequest& canonical, std::string_view event) {
    add_text(canonical, "event", event);
}

// ── Vocabulary / enumeration predicates ────────────────────────────────────

bool valid_node_kind(BudgetNodeKind kind) noexcept {
    switch (kind) {
        case BudgetNodeKind::tenant:
        case BudgetNodeKind::world:
        case BudgetNodeKind::principal:
        case BudgetNodeKind::partition:
            return true;
    }
    return false;
}

bool valid_carryover_policy(BudgetCarryoverPolicy policy) noexcept {
    switch (policy) {
        case BudgetCarryoverPolicy::none:
        case BudgetCarryoverPolicy::carry:
            return true;
    }
    return false;
}

// ── Integer helpers ────────────────────────────────────────────────────────

// Saturating subtraction for noexcept totals: exact for every structurally valid node
// (all fields non-negative) and defined (never UB) for corrupt input.
std::int64_t saturating_sub(std::int64_t base, std::int64_t delta) noexcept {
    if (delta > 0 && base < std::numeric_limits<std::int64_t>::min() + delta) {
        return std::numeric_limits<std::int64_t>::min();
    }
    if (delta < 0 && base > std::numeric_limits<std::int64_t>::max() + delta) {
        return std::numeric_limits<std::int64_t>::max();
    }
    return base - delta;
}

// ── Validation helpers ─────────────────────────────────────────────────────

Result<void> require_digest(const cell::RequestDigest& provided,
                            Result<cell::RequestDigest> computed) {
    if (!computed.has_value()) return unexpected(computed.error());
    if (!(provided == *computed)) {
        return unexpected(err("budget.identity_conflict",
                              "request digest does not match the canonical request"));
    }
    return {};
}

Result<void> validate_ledger_scope(cell::TenantId tenant, std::string_view unit) {
    if (auto validated = validate_budget_tenant(tenant); !validated) return validated;
    if (!valid_budget_unit(unit)) {
        return unexpected(err("budget.invalid_unit",
                              "unit must be 1..64 bytes of [a-z0-9_.-] starting alphanumeric"));
    }
    return {};
}

// Mutation requests only carry the signed identity, so shape validation re-uses its
// principal; the store re-checks the identity against the authenticated caller.
Result<void> validate_mutation(const cell::CommandIdentity& identity, std::string_view action,
                               cell::TenantId tenant) {
    return validate_budget_command_identity(identity, action, tenant, identity.key.principal);
}

Result<void> validate_actor(PrincipalId actor) {
    if (actor.is_nil()) {
        return unexpected(err("budget.invalid_actor", "authenticated actor is required"));
    }
    return {};
}

Result<void> validate_page_limit(std::uint32_t limit, std::uint32_t maximum) {
    if (limit == 0 || limit > maximum) {
        return unexpected(err("budget.invalid_page", "page limit is outside 1..maximum"));
    }
    return {};
}

Result<void> validate_expiry(std::optional<std::int64_t> expires_at_ms) {
    if (expires_at_ms.has_value() && *expires_at_ms < 0) {
        return unexpected(err("budget.invalid_expiry", "expiry must be a non-negative timestamp"));
    }
    return {};
}

} // namespace

// ── Vocabulary ─────────────────────────────────────────────────────────────

const char* budget_node_kind_name(BudgetNodeKind kind) noexcept {
    switch (kind) {
        case BudgetNodeKind::tenant: return budget_node_kind_tenant;
        case BudgetNodeKind::world: return budget_node_kind_world;
        case BudgetNodeKind::principal: return budget_node_kind_principal;
        case BudgetNodeKind::partition: return budget_node_kind_partition;
    }
    return "";
}

std::optional<BudgetNodeKind> budget_node_kind_from_name(std::string_view name) noexcept {
    if (name == budget_node_kind_tenant) return BudgetNodeKind::tenant;
    if (name == budget_node_kind_world) return BudgetNodeKind::world;
    if (name == budget_node_kind_principal) return BudgetNodeKind::principal;
    if (name == budget_node_kind_partition) return BudgetNodeKind::partition;
    return std::nullopt;
}

const char* budget_period_state_name(BudgetPeriodState state) noexcept {
    switch (state) {
        case BudgetPeriodState::open: return "open";
        case BudgetPeriodState::closing: return "closing";
        case BudgetPeriodState::closed: return "closed";
    }
    return "";
}

std::optional<BudgetPeriodState> budget_period_state_from_name(std::string_view name) noexcept {
    if (name == "open") return BudgetPeriodState::open;
    if (name == "closing") return BudgetPeriodState::closing;
    if (name == "closed") return BudgetPeriodState::closed;
    return std::nullopt;
}

const char* budget_carryover_policy_name(BudgetCarryoverPolicy policy) noexcept {
    switch (policy) {
        case BudgetCarryoverPolicy::none: return "none";
        case BudgetCarryoverPolicy::carry: return "carry";
    }
    return "";
}

std::optional<BudgetCarryoverPolicy> budget_carryover_policy_from_name(
    std::string_view name) noexcept {
    if (name == "none") return BudgetCarryoverPolicy::none;
    if (name == "carry") return BudgetCarryoverPolicy::carry;
    return std::nullopt;
}

const char* budget_reservation_state_name(BudgetReservationState state) noexcept {
    switch (state) {
        case BudgetReservationState::reserved: return "reserved";
        case BudgetReservationState::settled: return "settled";
        case BudgetReservationState::released: return "released";
        case BudgetReservationState::expired: return "expired";
    }
    return "";
}

std::optional<BudgetReservationState> budget_reservation_state_from_name(
    std::string_view name) noexcept {
    if (name == "reserved") return BudgetReservationState::reserved;
    if (name == "settled") return BudgetReservationState::settled;
    if (name == "released") return BudgetReservationState::released;
    if (name == "expired") return BudgetReservationState::expired;
    return std::nullopt;
}

const char* budget_expiry_policy_name(BudgetExpiryPolicy policy) noexcept {
    switch (policy) {
        case BudgetExpiryPolicy::manual: return "manual";
        case BudgetExpiryPolicy::lease: return "lease";
    }
    return "";
}

std::optional<BudgetExpiryPolicy> budget_expiry_policy_from_name(
    std::string_view name) noexcept {
    if (name == "manual") return BudgetExpiryPolicy::manual;
    if (name == "lease") return BudgetExpiryPolicy::lease;
    return std::nullopt;
}

const char* budget_entry_kind_name(BudgetEntryKind kind) noexcept {
    switch (kind) {
        case BudgetEntryKind::grant: return "grant";
        case BudgetEntryKind::allocate: return "allocate";
        case BudgetEntryKind::reclaim: return "reclaim";
        case BudgetEntryKind::reserve: return "reserve";
        case BudgetEntryKind::release: return "release";
        case BudgetEntryKind::settle: return "settle";
        case BudgetEntryKind::carry_out: return "carry_out";
        case BudgetEntryKind::carry_in: return "carry_in";
        case BudgetEntryKind::downgrade: return "downgrade";
        case BudgetEntryKind::forfeit: return "forfeit";
        case BudgetEntryKind::transfer_out: return "transfer_out";
        case BudgetEntryKind::transfer_in: return "transfer_in";
        case BudgetEntryKind::expire: return "expire";
    }
    return "";
}

std::optional<BudgetEntryKind> budget_entry_kind_from_name(std::string_view name) noexcept {
    if (name == "grant") return BudgetEntryKind::grant;
    if (name == "allocate") return BudgetEntryKind::allocate;
    if (name == "reclaim") return BudgetEntryKind::reclaim;
    if (name == "reserve") return BudgetEntryKind::reserve;
    if (name == "release") return BudgetEntryKind::release;
    if (name == "settle") return BudgetEntryKind::settle;
    if (name == "carry_out") return BudgetEntryKind::carry_out;
    if (name == "carry_in") return BudgetEntryKind::carry_in;
    if (name == "downgrade") return BudgetEntryKind::downgrade;
    if (name == "forfeit") return BudgetEntryKind::forfeit;
    if (name == "transfer_out") return BudgetEntryKind::transfer_out;
    if (name == "transfer_in") return BudgetEntryKind::transfer_in;
    if (name == "expire") return BudgetEntryKind::expire;
    return std::nullopt;
}

// ── Scope and tree references ──────────────────────────────────────────────

Result<void> validate_budget_node_ref(const BudgetNodeRef& ref) {
    if (!valid_node_kind(ref.kind)) {
        return unexpected(err("budget.invalid_node_ref", "unknown budget node kind"));
    }
    const bool has_world = !ref.world.is_nil();
    const bool has_principal = !ref.principal.is_nil();
    switch (ref.kind) {
        case BudgetNodeKind::tenant:
            // The tenant root is the only address without a resource reference.
            if (has_world || has_principal || ref.partition_id != 0) {
                return unexpected(err("budget.invalid_node_ref",
                                      "tenant node must not name a world, principal or partition"));
            }
            return {};
        case BudgetNodeKind::world:
            if (!has_world || has_principal || ref.partition_id != 0) {
                return unexpected(err("budget.invalid_node_ref",
                                      "world node requires exactly one world id"));
            }
            return {};
        case BudgetNodeKind::principal:
            if (has_world || !has_principal || ref.partition_id != 0) {
                return unexpected(err("budget.invalid_node_ref",
                                      "principal node requires exactly one principal id"));
            }
            return {};
        case BudgetNodeKind::partition:
            // Partition nodes address a Cell virtual partition; zero is a valid partition
            // id, so the kind itself carries the "which field is authoritative" bit.
            if (has_world || has_principal || ref.partition_id < 0 ||
                ref.partition_id >= static_cast<std::int32_t>(cell::virtual_partition_count)) {
                return unexpected(err("budget.invalid_node_ref",
                                      "partition node requires a partition id in range and no "
                                      "world/principal reference"));
            }
            return {};
    }
    return unexpected(err("budget.invalid_node_ref", "unknown budget node kind"));
}

std::int64_t budget_node_available(const BudgetNodeView& node) noexcept {
    // limit - allocated_out - consumed - reserved; saturating so a corrupt stored head
    // still produces a defined value instead of signed-overflow UB.
    std::int64_t available = node.limit_amount;
    available = saturating_sub(available, node.allocated_out);
    available = saturating_sub(available, node.consumed);
    available = saturating_sub(available, node.reserved);
    return available;
}

// ── Deterministic identities ───────────────────────────────────────────────

cell::StreamId budget_control_stream_id(cell::TenantId tenant) {
    // Not a Cell stream: a purely tenant-scoped resource bit for signed budget commands.
    // Only the tenant participates, no clock and no other identity, so every command of
    // one tenant shares one stable resource value.
    Bytes bytes;
    append_text(bytes, "oly.budget.control-stream.v1");
    append_bytes(bytes, tenant.bytes());
    return cell::StreamId::from_bytes(first_16(sha256(bytes)));
}

BudgetPeriodId budget_period_id_for(const cell::CommandKey& key) {
    return derive_id<BudgetPeriodId>(key, "oly.budget.period-id.v1");
}

BudgetNodeId budget_node_id_for(const cell::CommandKey& key) {
    return derive_id<BudgetNodeId>(key, "oly.budget.node-id.v1");
}

BudgetEntryId budget_entry_id_for(const cell::CommandKey& key, std::uint32_t ordinal) {
    // The ordinal is the command-local entry sequence (at most four heads change per
    // command); it is part of the canonical derivation so paired entries never collide.
    return derive_id<BudgetEntryId>(key, "oly.budget.entry-id.v1", ordinal);
}

BudgetReservationId budget_reservation_id_for(const cell::CommandKey& key) {
    return derive_id<BudgetReservationId>(key, "oly.budget.reservation-id.v1");
}

BudgetGrantId budget_grant_id_for(const cell::CommandKey& key) {
    return derive_id<BudgetGrantId>(key, "oly.budget.grant-id.v1");
}

// ── Canonical request digests ──────────────────────────────────────────────
// Every mutation carries an explicit "schema" tag so a later encoding change is visible
// in the identity of new commands while old receipts keep verifying. Optional fields use
// an explicit has_ 0/1 tag followed by the value so "absent" can never be confused with
// an explicit zero. The signed key's scope already binds tenant/stream/principal/action
// (but not the command nonce), so the same semantic request is idempotent across retries
// while any semantic field change produces a different digest.

Result<cell::RequestDigest> digest_open_budget_period(const OpenBudgetPeriodRequest& request) {
    cell::CanonicalRequest canonical{};
    add_u64(canonical, "schema", budget_ledger_version);
    add_id(canonical, "tenant", request.tenant);
    add_text(canonical, "unit", request.unit);
    add_u64(canonical, "period_no", request.period_no);
    add_i64(canonical, "starts_at_ms", request.starts_at_ms);
    add_i64(canonical, "ends_at_ms", request.ends_at_ms);
    add_u64(canonical, "carryover_policy",
            static_cast<std::uint64_t>(request.carryover_policy));
    return cell::digest_request(request.identity.key, canonical);
}

Result<cell::RequestDigest> digest_begin_close_budget_period(
    const BeginCloseBudgetPeriodRequest& request) {
    cell::CanonicalRequest canonical{};
    add_u64(canonical, "schema", budget_ledger_version);
    add_id(canonical, "tenant", request.tenant);
    add_text(canonical, "unit", request.unit);
    add_u64(canonical, "period_no", request.period_no);
    return cell::digest_request(request.identity.key, canonical);
}

Result<cell::RequestDigest> digest_close_budget_period(const CloseBudgetPeriodRequest& request) {
    cell::CanonicalRequest canonical{};
    add_u64(canonical, "schema", budget_ledger_version);
    add_id(canonical, "tenant", request.tenant);
    add_text(canonical, "unit", request.unit);
    add_u64(canonical, "period_no", request.period_no);
    return cell::digest_request(request.identity.key, canonical);
}

Result<cell::RequestDigest> digest_grant_budget(const GrantBudgetRequest& request) {
    cell::CanonicalRequest canonical{};
    add_u64(canonical, "schema", budget_ledger_version);
    add_id(canonical, "tenant", request.tenant);
    add_text(canonical, "unit", request.unit);
    add_u64(canonical, "period_no", request.period_no);
    add_i64(canonical, "amount", request.amount);
    add_text(canonical, "source_ref", request.source_ref);
    return cell::digest_request(request.identity.key, canonical);
}

Result<cell::RequestDigest> digest_downgrade_budget(const DowngradeBudgetRequest& request) {
    cell::CanonicalRequest canonical{};
    add_u64(canonical, "schema", budget_ledger_version);
    add_id(canonical, "tenant", request.tenant);
    add_text(canonical, "unit", request.unit);
    add_u64(canonical, "period_no", request.period_no);
    add_i64(canonical, "amount", request.amount);
    return cell::digest_request(request.identity.key, canonical);
}

Result<cell::RequestDigest> digest_allocate_budget(const AllocateBudgetRequest& request) {
    cell::CanonicalRequest canonical{};
    add_u64(canonical, "schema", budget_ledger_version);
    add_id(canonical, "tenant", request.tenant);
    add_text(canonical, "unit", request.unit);
    add_u64(canonical, "period_no", request.period_no);
    add_id(canonical, "node_id", request.parent_node);
    // The child address is always encoded in full: the kind selects which reference is
    // authoritative, so a zeroed unused field is unambiguous rather than "absent".
    add_u64(canonical, "child_kind", static_cast<std::uint64_t>(request.child.kind));
    add_id(canonical, "child_world", request.child.world);
    add_id(canonical, "child_principal", request.child.principal);
    add_i64(canonical, "child_partition", request.child.partition_id);
    add_i64(canonical, "amount", request.amount);
    return cell::digest_request(request.identity.key, canonical);
}

Result<cell::RequestDigest> digest_reclaim_budget(const ReclaimBudgetRequest& request) {
    cell::CanonicalRequest canonical{};
    add_u64(canonical, "schema", budget_ledger_version);
    add_id(canonical, "tenant", request.tenant);
    add_text(canonical, "unit", request.unit);
    add_u64(canonical, "period_no", request.period_no);
    add_id(canonical, "node_id", request.node);
    add_i64(canonical, "amount", request.amount);
    return cell::digest_request(request.identity.key, canonical);
}

Result<cell::RequestDigest> digest_transfer_budget(const TransferBudgetRequest& request) {
    cell::CanonicalRequest canonical{};
    add_u64(canonical, "schema", budget_ledger_version);
    add_id(canonical, "tenant", request.tenant);
    add_text(canonical, "unit", request.unit);
    add_u64(canonical, "period_no", request.period_no);
    // Direction is semantic: swapping source and target is a different relocation, so
    // both roles are encoded under distinct names rather than as an unordered pair.
    add_id(canonical, "source_node", request.source_node);
    add_id(canonical, "target_node", request.target_node);
    add_i64(canonical, "amount", request.amount);
    return cell::digest_request(request.identity.key, canonical);
}

Result<cell::RequestDigest> digest_reserve_budget(const ReserveBudgetRequest& request) {
    cell::CanonicalRequest canonical{};
    add_u64(canonical, "schema", budget_ledger_version);
    add_id(canonical, "tenant", request.tenant);
    add_text(canonical, "unit", request.unit);
    add_u64(canonical, "period_no", request.period_no);
    add_id(canonical, "node_id", request.node);
    add_i64(canonical, "amount", request.amount);
    add_u64(canonical, "has_expires_at", request.expires_at_ms.has_value() ? 1u : 0u);
    if (request.expires_at_ms.has_value()) {
        add_i64(canonical, "expires_at_ms", *request.expires_at_ms);
    }
    // Manual expiry is the pre-lease default and is omitted from the digest so existing
    // reserve commands keep replaying; an explicit lease changes the intent and version.
    if (request.expiry_policy == BudgetExpiryPolicy::lease) {
        add_u64(canonical, "expiry_policy",
                static_cast<std::uint64_t>(request.expiry_policy));
    }
    return cell::digest_request(request.identity.key, canonical);
}

Result<cell::RequestDigest> digest_settle_budget(const SettleBudgetRequest& request) {
    cell::CanonicalRequest canonical{};
    add_u64(canonical, "schema", budget_ledger_version);
    add_id(canonical, "tenant", request.tenant);
    add_text(canonical, "unit", request.unit);
    add_u64(canonical, "period_no", request.period_no);
    add_id(canonical, "reservation_id", request.reservation);
    add_i64(canonical, "actual_amount", request.actual_amount);
    return cell::digest_request(request.identity.key, canonical);
}

Result<cell::RequestDigest> digest_release_budget(const ReleaseBudgetRequest& request) {
    cell::CanonicalRequest canonical{};
    add_u64(canonical, "schema", budget_ledger_version);
    add_id(canonical, "tenant", request.tenant);
    add_text(canonical, "unit", request.unit);
    add_u64(canonical, "period_no", request.period_no);
    add_id(canonical, "reservation_id", request.reservation);
    return cell::digest_request(request.identity.key, canonical);
}

Result<cell::RequestDigest> digest_expire_budget(const ExpireBudgetReservationRequest& request) {
    cell::CanonicalRequest canonical{};
    add_u64(canonical, "schema", budget_ledger_version);
    add_id(canonical, "tenant", request.tenant);
    add_text(canonical, "unit", request.unit);
    add_u64(canonical, "period_no", request.period_no);
    add_id(canonical, "reservation_id", request.reservation);
    return cell::digest_request(request.identity.key, canonical);
}

Result<cell::RequestDigest> digest_publish_budget_role(
    const PublishBudgetRoleRequest& request) {
    cell::CanonicalRequest canonical{};
    add_u64(canonical, "schema", budget_ledger_version);
    add_id(canonical, "tenant", request.tenant);
    add_text(canonical, "role_name", request.role_name);
    add_u64(canonical, "permissions", request.permissions);
    add_u64(canonical, "max_delegation_depth", request.max_delegation_depth);
    return cell::digest_request(request.identity.key, canonical);
}

Result<cell::RequestDigest> digest_issue_budget_grant(const IssueBudgetGrantRequest& request) {
    cell::CanonicalRequest canonical{};
    add_u64(canonical, "schema", budget_ledger_version);
    add_id(canonical, "tenant", request.tenant);
    add_id(canonical, "principal", request.principal);
    add_text(canonical, "role_name", request.role_name);
    add_u64(canonical, "role_revision", request.role_revision);
    add_u64(canonical, "extra_permissions", request.extra_permissions);
    add_u64(canonical, "has_parent_grant", request.parent_grant.has_value() ? 1u : 0u);
    if (request.parent_grant.has_value()) {
        add_id(canonical, "parent_grant", *request.parent_grant);
    }
    add_u64(canonical, "has_expires_at", request.expires_at_ms.has_value() ? 1u : 0u);
    if (request.expires_at_ms.has_value()) {
        add_i64(canonical, "expires_at_ms", *request.expires_at_ms);
    }
    return cell::digest_request(request.identity.key, canonical);
}

Result<cell::RequestDigest> digest_revoke_budget_grant(const RevokeBudgetGrantRequest& request) {
    cell::CanonicalRequest canonical{};
    add_u64(canonical, "schema", budget_ledger_version);
    add_id(canonical, "tenant", request.tenant);
    add_id(canonical, "grant_id", request.grant);
    return cell::digest_request(request.identity.key, canonical);
}

Result<cell::RequestDigest> digest_add_budget_owner(const AddBudgetOwnerRequest& request) {
    cell::CanonicalRequest canonical{};
    add_u64(canonical, "schema", budget_ledger_version);
    add_id(canonical, "tenant", request.tenant);
    add_id(canonical, "principal", request.principal);
    // Owner add/remove share an otherwise identical field set; the explicit event tag
    // keeps each digest self-describing independently of the signed key's action.
    add_event(canonical, "owner_add");
    return cell::digest_request(request.identity.key, canonical);
}

Result<cell::RequestDigest> digest_remove_budget_owner(const RemoveBudgetOwnerRequest& request) {
    cell::CanonicalRequest canonical{};
    add_u64(canonical, "schema", budget_ledger_version);
    add_id(canonical, "tenant", request.tenant);
    add_id(canonical, "principal", request.principal);
    add_event(canonical, "owner_remove");
    return cell::digest_request(request.identity.key, canonical);
}

// ── Scalar validation ─────────────────────────────────────────────────────

Result<void> validate_budget_tenant(cell::TenantId tenant) {
    if (tenant.is_nil()) {
        return unexpected(err("budget.invalid_tenant", "tenant is required"));
    }
    return {};
}

Result<void> validate_budget_period_no(std::uint64_t period_no) {
    // Period numbers are positive and must fit the signed bigint column.
    if (period_no == 0 ||
        period_no > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return unexpected(err("budget.invalid_period_no", "period_no must be 1..2^63-1"));
    }
    return {};
}

Result<void> validate_budget_time_window(std::int64_t starts_at_ms, std::int64_t ends_at_ms) {
    if (starts_at_ms < 0) {
        return unexpected(err("budget.invalid_window", "starts_at_ms must be non-negative"));
    }
    if (ends_at_ms <= starts_at_ms) {
        return unexpected(err("budget.invalid_window", "ends_at_ms must exceed starts_at_ms"));
    }
    return {};
}

Result<void> validate_budget_amount(std::int64_t amount) {
    if (amount <= 0) {
        return unexpected(err("budget.invalid_amount", "amount must be positive"));
    }
    return {};
}

Result<void> validate_budget_source_ref(std::string_view source_ref) {
    // Empty means "no external reference". Otherwise a bounded visible-ASCII token: no
    // control characters, no NUL and no non-ASCII bytes may reach storage or logs.
    if (source_ref.size() > max_budget_source_ref_bytes) {
        return unexpected(err("budget.invalid_source_ref", "source_ref exceeds 128 bytes"));
    }
    for (const char raw : source_ref) {
        const auto c = static_cast<unsigned char>(raw);
        if (c < 0x21 || c > 0x7e) {
            return unexpected(err("budget.invalid_source_ref",
                                  "source_ref must be visible ASCII without control bytes"));
        }
    }
    return {};
}

// ── Command identity ──────────────────────────────────────────────────────

Result<void> validate_budget_command_identity(const cell::CommandIdentity& identity,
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
        return unexpected(err("budget.invalid_identity",
                              "command identity does not match tenant, action or actor"));
    }
    return {};
}

// ── Period lifecycle ──────────────────────────────────────────────────────

bool budget_period_transition_allowed(BudgetPeriodState from, BudgetPeriodState to) noexcept {
    // Strictly one-way; re-entering the same state is not a transition.
    return (from == BudgetPeriodState::open && to == BudgetPeriodState::closing) ||
           (from == BudgetPeriodState::closing && to == BudgetPeriodState::closed);
}

// ── Integer / tree algebra ────────────────────────────────────────────────

Result<std::int64_t> budget_checked_add(std::int64_t base, std::int64_t delta) {
    if (delta > 0 && base > std::numeric_limits<std::int64_t>::max() - delta) {
        return unexpected(err("budget.amount_overflow", "int64 addition overflows"));
    }
    if (delta < 0 && base < std::numeric_limits<std::int64_t>::min() - delta) {
        return unexpected(err("budget.amount_overflow", "int64 addition overflows"));
    }
    return base + delta;
}

Result<std::int64_t> budget_checked_sub(std::int64_t base, std::int64_t delta) {
    if (delta < 0 && base > std::numeric_limits<std::int64_t>::max() + delta) {
        return unexpected(err("budget.amount_overflow", "int64 subtraction overflows"));
    }
    if (delta > 0 && base < std::numeric_limits<std::int64_t>::min() + delta) {
        return unexpected(err("budget.amount_overflow", "int64 subtraction overflows"));
    }
    return base - delta;
}

Result<void> validate_budget_node_totals(std::int64_t limit_amount,
                                         std::int64_t allocated_out,
                                         std::int64_t consumed,
                                         std::int64_t reserved) {
    if (limit_amount < 0 || allocated_out < 0 || consumed < 0 || reserved < 0) {
        return unexpected(err("budget.invalid_node_totals",
                              "budget node totals must be non-negative"));
    }
    auto committed = budget_checked_add(allocated_out, consumed);
    if (!committed.has_value()) return unexpected(committed.error());
    auto total = budget_checked_add(*committed, reserved);
    if (!total.has_value()) return unexpected(total.error());
    if (*total > limit_amount) {
        return unexpected(err("budget.node_overcommitted",
                              "allocated_out + consumed + reserved exceeds the node limit"));
    }
    return {};
}

Result<std::int64_t> budget_reclaimable(const BudgetNodeView& node) {
    // Reclaim only moves limit that is neither allocated to children nor consumed nor
    // reserved in flight. The node's own downward allocation must stay covered by its
    // limit (allocated_out + consumed + reserved <= limit), so the reclaimable amount is
    // exactly its available remainder.
    if (auto totals = validate_budget_node_totals(node.limit_amount, node.allocated_out,
                                                  node.consumed, node.reserved);
        !totals) {
        return unexpected(totals.error());
    }
    auto available = budget_node_available(node);
    if (available < 0) {
        return unexpected(err("budget.invalid_node_totals",
                              "allocated + consumed + reserved exceeds the node limit"));
    }
    return available;
}

Result<std::int64_t> budget_carryover_amount(const BudgetNodeView& root) {
    // Only the tenant root carries a remainder across a period boundary: child allocations
    // are granted for one period and are never rolled forward implicitly. A non-root view
    // therefore contributes zero (not an error) so close-time accumulation stays total.
    if (root.kind != BudgetNodeKind::tenant) return std::int64_t{0};
    if (auto totals = validate_budget_node_totals(root.limit_amount, root.allocated_out,
                                                  root.consumed, root.reserved);
        !totals) {
        return unexpected(totals.error());
    }
    // limit - allocated_out - consumed - reserved: the root's own unallocated remainder.
    return budget_node_available(root);
}

// ── Request validation ───────────────────────────────────────────────────

Result<void> validate_open_budget_period_request(const OpenBudgetPeriodRequest& request) {
    if (auto scope = validate_ledger_scope(request.tenant, request.unit); !scope) return scope;
    if (auto period = validate_budget_period_no(request.period_no); !period) return period;
    if (auto window = validate_budget_time_window(request.starts_at_ms, request.ends_at_ms);
        !window) {
        return window;
    }
    if (!valid_carryover_policy(request.carryover_policy)) {
        return unexpected(err("budget.invalid_carryover_policy", "unknown carryover policy"));
    }
    if (auto identity = validate_mutation(request.identity, budget_action_open_period,
                                          request.tenant);
        !identity) {
        return identity;
    }
    return require_digest(request.digest, digest_open_budget_period(request));
}

Result<void> validate_begin_close_budget_period_request(
    const BeginCloseBudgetPeriodRequest& request) {
    if (auto scope = validate_ledger_scope(request.tenant, request.unit); !scope) return scope;
    if (auto period = validate_budget_period_no(request.period_no); !period) return period;
    if (auto identity = validate_mutation(request.identity, budget_action_begin_close,
                                          request.tenant);
        !identity) {
        return identity;
    }
    return require_digest(request.digest, digest_begin_close_budget_period(request));
}

Result<void> validate_close_budget_period_request(const CloseBudgetPeriodRequest& request) {
    if (auto scope = validate_ledger_scope(request.tenant, request.unit); !scope) return scope;
    if (auto period = validate_budget_period_no(request.period_no); !period) return period;
    if (auto identity = validate_mutation(request.identity, budget_action_close_period,
                                          request.tenant);
        !identity) {
        return identity;
    }
    return require_digest(request.digest, digest_close_budget_period(request));
}

Result<void> validate_grant_budget_request(const GrantBudgetRequest& request) {
    if (auto scope = validate_ledger_scope(request.tenant, request.unit); !scope) return scope;
    if (auto period = validate_budget_period_no(request.period_no); !period) return period;
    if (auto amount = validate_budget_amount(request.amount); !amount) return amount;
    if (auto source = validate_budget_source_ref(request.source_ref); !source) return source;
    if (auto identity = validate_mutation(request.identity, budget_action_grant, request.tenant);
        !identity) {
        return identity;
    }
    return require_digest(request.digest, digest_grant_budget(request));
}

Result<void> validate_downgrade_budget_request(const DowngradeBudgetRequest& request) {
    // Same shape as a grant: an explicit root limit reduction that can never exceed the
    // root's still-available remainder (enforced by the store/trigger under the row lock).
    if (auto scope = validate_ledger_scope(request.tenant, request.unit); !scope) return scope;
    if (auto period = validate_budget_period_no(request.period_no); !period) return period;
    if (auto amount = validate_budget_amount(request.amount); !amount) return amount;
    if (auto identity = validate_mutation(request.identity, budget_action_downgrade,
                                          request.tenant);
        !identity) {
        return identity;
    }
    return require_digest(request.digest, digest_downgrade_budget(request));
}

Result<void> validate_allocate_budget_request(const AllocateBudgetRequest& request) {
    if (auto scope = validate_ledger_scope(request.tenant, request.unit); !scope) return scope;
    if (auto period = validate_budget_period_no(request.period_no); !period) return period;
    if (request.parent_node.is_nil()) {
        return unexpected(err("budget.invalid_node_ref", "parent node is required"));
    }
    if (auto child = validate_budget_node_ref(request.child); !child) return child;
    if (auto amount = validate_budget_amount(request.amount); !amount) return amount;
    if (auto identity = validate_mutation(request.identity, budget_action_allocate,
                                          request.tenant);
        !identity) {
        return identity;
    }
    return require_digest(request.digest, digest_allocate_budget(request));
}

Result<void> validate_reclaim_budget_request(const ReclaimBudgetRequest& request) {
    if (auto scope = validate_ledger_scope(request.tenant, request.unit); !scope) return scope;
    if (auto period = validate_budget_period_no(request.period_no); !period) return period;
    if (request.node.is_nil()) {
        return unexpected(err("budget.invalid_node_ref", "budget node is required"));
    }
    if (auto amount = validate_budget_amount(request.amount); !amount) return amount;
    if (auto identity = validate_mutation(request.identity, budget_action_reclaim,
                                          request.tenant);
        !identity) {
        return identity;
    }
    return require_digest(request.digest, digest_reclaim_budget(request));
}

Result<void> validate_transfer_budget_request(const TransferBudgetRequest& request) {
    if (auto scope = validate_ledger_scope(request.tenant, request.unit); !scope) return scope;
    if (auto period = validate_budget_period_no(request.period_no); !period) return period;
    if (request.source_node.is_nil() || request.target_node.is_nil()) {
        return unexpected(err("budget.invalid_transfer",
                              "source_node and target_node are required"));
    }
    if (request.source_node == request.target_node) {
        return unexpected(err("budget.invalid_transfer",
                              "source_node and target_node must differ"));
    }
    if (auto amount = validate_budget_amount(request.amount); !amount) return amount;
    if (auto identity = validate_mutation(request.identity, budget_action_transfer,
                                          request.tenant);
        !identity) {
        return identity;
    }
    return require_digest(request.digest, digest_transfer_budget(request));
}

Result<void> validate_reserve_budget_request(const ReserveBudgetRequest& request) {
    if (auto scope = validate_ledger_scope(request.tenant, request.unit); !scope) return scope;
    if (auto period = validate_budget_period_no(request.period_no); !period) return period;
    if (request.node.is_nil()) {
        return unexpected(err("budget.invalid_node_ref", "budget node is required"));
    }
    if (auto amount = validate_budget_amount(request.amount); !amount) return amount;
    if (auto expiry = validate_expiry(request.expires_at_ms); !expiry) return expiry;
    if (request.expiry_policy != BudgetExpiryPolicy::manual &&
        request.expiry_policy != BudgetExpiryPolicy::lease) {
        return unexpected(err("budget.invalid_expiry_policy",
                              "expiry_policy must be manual or lease"));
    }
    if (request.expiry_policy == BudgetExpiryPolicy::lease &&
        !request.expires_at_ms.has_value()) {
        return unexpected(err("budget.invalid_expiry",
                              "lease reservations require expires_at_ms"));
    }
    if (auto identity = validate_mutation(request.identity, budget_action_reserve,
                                          request.tenant);
        !identity) {
        return identity;
    }
    return require_digest(request.digest, digest_reserve_budget(request));
}

Result<void> validate_settle_budget_request(const SettleBudgetRequest& request) {
    if (auto scope = validate_ledger_scope(request.tenant, request.unit); !scope) return scope;
    if (auto period = validate_budget_period_no(request.period_no); !period) return period;
    if (request.reservation.is_nil()) {
        return unexpected(err("budget.invalid_reservation", "reservation is required"));
    }
    // Settlement may consume nothing (0) but never a negative amount; the upper bound
    // (actual <= reserved) is a row-locked storage invariant.
    if (request.actual_amount < 0) {
        return unexpected(err("budget.invalid_amount",
                              "settle actual amount must be non-negative"));
    }
    if (auto identity = validate_mutation(request.identity, budget_action_settle,
                                          request.tenant);
        !identity) {
        return identity;
    }
    return require_digest(request.digest, digest_settle_budget(request));
}

Result<void> validate_release_budget_request(const ReleaseBudgetRequest& request) {
    if (auto scope = validate_ledger_scope(request.tenant, request.unit); !scope) return scope;
    if (auto period = validate_budget_period_no(request.period_no); !period) return period;
    if (request.reservation.is_nil()) {
        return unexpected(err("budget.invalid_reservation", "reservation is required"));
    }
    if (auto identity = validate_mutation(request.identity, budget_action_release,
                                          request.tenant);
        !identity) {
        return identity;
    }
    return require_digest(request.digest, digest_release_budget(request));
}

Result<void> validate_expire_budget_request(const ExpireBudgetReservationRequest& request) {
    if (auto scope = validate_ledger_scope(request.tenant, request.unit); !scope) return scope;
    if (auto period = validate_budget_period_no(request.period_no); !period) return period;
    if (request.reservation.is_nil()) {
        return unexpected(err("budget.invalid_reservation", "reservation is required"));
    }
    if (auto identity = validate_mutation(request.identity, budget_action_expire,
                                          request.tenant);
        !identity) {
        return identity;
    }
    return require_digest(request.digest, digest_expire_budget(request));
}

Result<void> validate_publish_budget_role_request(const PublishBudgetRoleRequest& request) {
    if (auto tenant = validate_budget_tenant(request.tenant); !tenant) return tenant;
    if (!valid_budget_role_name(request.role_name)) {
        return unexpected(err("budget.invalid_role",
                              "role name must be 1..64 lowercase [a-z0-9_.-] and not owner"));
    }
    if (!valid_budget_permission_mask(request.permissions)) {
        return unexpected(err("budget.invalid_permissions",
                              "role permissions must be a non-zero known budget mask"));
    }
    if (request.max_delegation_depth > max_budget_delegation_depth) {
        return unexpected(err("budget.invalid_delegation_depth",
                              "max delegation depth exceeds the domain bound"));
    }
    if (auto identity = validate_mutation(request.identity, budget_action_publish_role,
                                          request.tenant);
        !identity) {
        return identity;
    }
    return require_digest(request.digest, digest_publish_budget_role(request));
}

Result<void> validate_issue_budget_grant_request(const IssueBudgetGrantRequest& request) {
    if (auto tenant = validate_budget_tenant(request.tenant); !tenant) return tenant;
    if (request.principal.is_nil()) {
        return unexpected(err("budget.invalid_principal", "grant principal is required"));
    }
    if (!valid_budget_role_name(request.role_name)) {
        return unexpected(err("budget.invalid_role",
                              "role name must be 1..64 lowercase [a-z0-9_.-] and not owner"));
    }
    if (request.role_revision == 0 ||
        request.role_revision >
            static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return unexpected(err("budget.invalid_role_revision",
                              "role revision must be a positive signed bigint"));
    }
    if (!is_known_budget_permission_mask(request.extra_permissions)) {
        return unexpected(err("budget.invalid_permissions",
                              "extra permissions may only use known budget bits"));
    }
    if (request.parent_grant.has_value() && request.parent_grant->is_nil()) {
        return unexpected(err("budget.invalid_parent_grant",
                              "parent grant, when present, must be non-nil"));
    }
    if (auto expiry = validate_expiry(request.expires_at_ms); !expiry) return expiry;
    if (auto identity = validate_mutation(request.identity, budget_action_issue_grant,
                                          request.tenant);
        !identity) {
        return identity;
    }
    return require_digest(request.digest, digest_issue_budget_grant(request));
}

Result<void> validate_revoke_budget_grant_request(const RevokeBudgetGrantRequest& request) {
    if (auto tenant = validate_budget_tenant(request.tenant); !tenant) return tenant;
    if (request.grant.is_nil()) {
        return unexpected(err("budget.invalid_grant", "grant is required"));
    }
    if (auto identity = validate_mutation(request.identity, budget_action_revoke_grant,
                                          request.tenant);
        !identity) {
        return identity;
    }
    return require_digest(request.digest, digest_revoke_budget_grant(request));
}

Result<void> validate_list_budget_entries_request(const ListBudgetEntriesRequest& request) {
    if (auto scope = validate_ledger_scope(request.tenant, request.unit); !scope) return scope;
    if (auto period = validate_budget_period_no(request.period_no); !period) return period;
    if (auto actor = validate_actor(request.actor); !actor) return actor;
    if (auto page = validate_page_limit(request.limit, max_budget_entry_page); !page) {
        return page;
    }
    if (request.node.has_value() && request.node->is_nil()) {
        return unexpected(err("budget.invalid_node_ref", "node filter must be non-nil"));
    }
    // Keyset cursor: (at_ms, entry_id) is only meaningful as an exclusive pair.
    const bool has_at = request.after_at_ms.has_value();
    const bool has_entry = request.after_entry.has_value();
    if (has_at != has_entry) {
        return unexpected(err("budget.invalid_cursor",
                              "entry cursor requires both after_at_ms and after_entry"));
    }
    if (has_at && *request.after_at_ms < 0) {
        return unexpected(err("budget.invalid_cursor", "cursor timestamp must be non-negative"));
    }
    if (has_entry && request.after_entry->is_nil()) {
        return unexpected(err("budget.invalid_cursor", "cursor entry id must be non-nil"));
    }
    return {};
}

Result<void> validate_list_budget_nodes_request(const ListBudgetNodesRequest& request) {
    if (auto scope = validate_ledger_scope(request.tenant, request.unit); !scope) return scope;
    if (auto period = validate_budget_period_no(request.period_no); !period) return period;
    if (auto actor = validate_actor(request.actor); !actor) return actor;
    if (auto page = validate_page_limit(request.limit, max_budget_node_page); !page) return page;
    if (request.kind.has_value() && !valid_node_kind(*request.kind)) {
        return unexpected(err("budget.invalid_node_ref", "unknown node kind filter"));
    }
    if (request.parent_node.has_value() && request.parent_node->is_nil()) {
        return unexpected(err("budget.invalid_node_ref", "parent filter must be non-nil"));
    }
    if (request.after_node.has_value() && request.after_node->is_nil()) {
        return unexpected(err("budget.invalid_cursor", "node cursor must be non-nil"));
    }
    return {};
}

Result<void> validate_list_budget_periods_request(const ListBudgetPeriodsRequest& request) {
    if (auto tenant = validate_budget_tenant(request.tenant); !tenant) return tenant;
    if (request.unit.has_value() && !valid_budget_unit(*request.unit)) {
        return unexpected(err("budget.invalid_unit",
                              "unit filter must be a valid budget unit"));
    }
    if (auto actor = validate_actor(request.actor); !actor) return actor;
    if (auto page = validate_page_limit(request.limit, max_budget_period_page); !page) {
        return page;
    }
    if (request.after_period_no.has_value()) {
        if (auto period = validate_budget_period_no(*request.after_period_no); !period) {
            return period;
        }
    }
    return {};
}

Result<void> validate_list_budget_reservations_request(
    const ListBudgetReservationsRequest& request) {
    if (auto scope = validate_ledger_scope(request.tenant, request.unit); !scope) return scope;
    if (auto period = validate_budget_period_no(request.period_no); !period) return period;
    if (auto actor = validate_actor(request.actor); !actor) return actor;
    if (auto page = validate_page_limit(request.limit, max_budget_reservation_page); !page) {
        return page;
    }
    if (request.state.has_value() &&
        budget_reservation_state_name(*request.state)[0] == '\0') {
        return unexpected(err("budget.invalid_reservation_state",
                              "unknown reservation state filter"));
    }
    if (request.node.has_value() && request.node->is_nil()) {
        return unexpected(err("budget.invalid_node_ref", "node filter must be non-nil"));
    }
    if (request.after_reservation.has_value() && request.after_reservation->is_nil()) {
        return unexpected(err("budget.invalid_cursor", "reservation cursor must be non-nil"));
    }
    return {};
}

Result<void> validate_list_due_budget_reservations_request(
    const ListDueBudgetReservationsRequest& request) {
    if (auto scope = validate_ledger_scope(request.tenant, request.unit); !scope) return scope;
    if (auto actor = validate_actor(request.actor); !actor) return actor;
    if (auto page = validate_page_limit(request.limit, max_budget_due_reservation_page);
        !page) {
        return page;
    }
    return {};
}

Result<void> validate_list_budget_roles_request(const ListBudgetRolesRequest& request) {
    if (auto tenant = validate_budget_tenant(request.tenant); !tenant) return tenant;
    if (auto actor = validate_actor(request.actor); !actor) return actor;
    if (auto page = validate_page_limit(request.limit, max_budget_role_page); !page) return page;
    // Keyset cursor: (role_name, revision) is an exclusive pair ordered by both.
    const bool has_name = request.after_role_name.has_value();
    const bool has_revision = request.after_revision.has_value();
    if (has_name != has_revision) {
        return unexpected(err("budget.invalid_cursor",
                              "role cursor requires both after_role_name and after_revision"));
    }
    if (has_name && !valid_budget_role_name(*request.after_role_name)) {
        return unexpected(err("budget.invalid_role", "invalid role cursor"));
    }
    if (has_revision &&
        (*request.after_revision == 0 ||
         *request.after_revision >
             static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))) {
        return unexpected(err("budget.invalid_cursor", "role revision cursor must be positive bigint"));
    }
    return {};
}

Result<void> validate_list_budget_grants_request(const ListBudgetGrantsRequest& request) {
    if (auto tenant = validate_budget_tenant(request.tenant); !tenant) return tenant;
    if (auto actor = validate_actor(request.actor); !actor) return actor;
    if (auto page = validate_page_limit(request.limit, max_budget_grant_page); !page) return page;
    if (request.principal.has_value() && request.principal->is_nil()) {
        return unexpected(err("budget.invalid_principal", "principal filter must be non-nil"));
    }
    if (request.after_grant.has_value() && request.after_grant->is_nil()) {
        return unexpected(err("budget.invalid_cursor", "grant cursor must be non-nil"));
    }
    return {};
}

Result<void> validate_list_budget_owners_request(const ListBudgetOwnersRequest& request) {
    if (auto tenant = validate_budget_tenant(request.tenant); !tenant) return tenant;
    if (auto actor = validate_actor(request.actor); !actor) return actor;
    if (auto page = validate_page_limit(request.limit, max_budget_owner_page); !page) return page;
    if (request.after_principal.has_value() && request.after_principal->is_nil()) {
        return unexpected(err("budget.invalid_cursor", "owner cursor must be non-nil"));
    }
    return {};
}

Result<void> validate_budget_period_report_request(
    const BudgetPeriodReportRequest& request) {
    if (auto scope = validate_ledger_scope(request.tenant, request.unit); !scope) return scope;
    if (auto period = validate_budget_period_no(request.period_no); !period) return period;
    if (auto actor = validate_actor(request.actor); !actor) return actor;
    return {};
}

} // namespace oly::budget
