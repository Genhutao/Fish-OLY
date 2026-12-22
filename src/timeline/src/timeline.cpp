// OLY · timeline: implementation of the pure F5 persistent lineage/timeline line.
//
// Everything in this translation unit is deterministic and side-effect free: vocabulary
// mapping, shape validation, canonical request digests, deterministic identities, the
// immutable cutpoint payload digest, the monotone watermark algebra, ancestor-chain
// construction and conversion into the pure lineage graph. Storage adapters own row locks,
// transaction boundaries, permission checks and the "is this the receipted digest" test;
// the domain never reads a clock, never allocates persistent state and never talks to a
// network. Validation here is a *shape* check: signature authenticity, admission windows
// and the parent watermark comparison under a row lock stay the service/store contract.
#include "oly/timeline/timeline.hpp"

#include "oly/core/hash.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace oly::timeline {
namespace {

using Bytes = std::vector<std::byte>;

// Canonical request schema tag for every timeline mutation. It is deliberately separate
// from the cutpoint payload schema version (which participates as its own field) so a
// future request-encoding revision becomes visible in new command identities only.
constexpr std::uint32_t timeline_request_schema_version = 1;

// Fixed ASCII domain tags. append_text frames them with a length prefix, so no tag can be
// a prefix of another and no tag/identity boundary is ever ambiguous.
constexpr std::string_view timeline_cut_id_domain = "oly.timeline.cut-id.v1";
constexpr std::string_view timeline_pin_id_domain = "oly.timeline.pin-id.v1";
constexpr std::string_view timeline_cut_digest_domain = "oly.timeline.cutpoint.v1";

// ── Canonical byte helpers ──────────────────────────────────────────────────
// Framing is big-endian with explicit u64 length prefixes, mirroring the Cell canonical
// request encoding (oly/cell/command_identity.hpp) so no two field boundaries collide.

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

void append_bytes(Bytes& out, std::span<const std::byte> bytes) {
    append_u64(out, static_cast<std::uint64_t>(bytes.size()));
    out.insert(out.end(), bytes.begin(), bytes.end());
}

// Fixed-width raw payload: used only by the cutpoint digest, whose tuple has no variable
// field, so the 16-byte identities are appended without a length prefix.
void append_raw_bytes(Bytes& out, std::span<const std::byte> bytes) {
    out.insert(out.end(), bytes.begin(), bytes.end());
}

void append_text(Bytes& out, std::string_view text) {
    append_bytes(out, std::as_bytes(std::span{text.data(), text.size()}));
}

template <typename Tag>
void append_raw_id(Bytes& out, const UlidId<Tag>& id) {
    append_raw_bytes(out, id.bytes());
}

Ulid::Bytes first_16(const ContentId& digest) {
    Ulid::Bytes id{};
    std::copy_n(digest.bytes.begin(), id.size(), id.begin());
    return id;
}

// Deterministic entity identity: fixed ASCII domain tag first, then the complete canonical
// CommandKey (tenant, control stream, principal, action, command). The tag is the first
// thing encoded, so distinct entity kinds and distinct actions can never collide. The
// value is the first 16 bytes of SHA-256, matching the world/scene/budget derivation rule.
template <typename Id>
Id derive_timeline_id(const cell::CommandKey& key, std::string_view domain) {
    Bytes bytes;
    append_text(bytes, domain);
    append_bytes(bytes, key.resource.tenant.bytes());
    append_bytes(bytes, key.resource.stream.bytes());
    append_bytes(bytes, key.principal.bytes());
    append_text(bytes, key.action);
    append_bytes(bytes, key.command.bytes());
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

template <typename Tag>
Bytes id_bytes(const UlidId<Tag>& id) {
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

template <typename Tag>
void add_id(cell::CanonicalRequest& canonical, std::string name, const UlidId<Tag>& id) {
    add_field(canonical, std::move(name), id_bytes(id));
}

// A provided digest must equal the recomputed one. A mismatch is an identity conflict, never
// a retryable failure: the same command identity may only ever replay the same request.
Result<void> require_digest(const cell::RequestDigest& provided,
                            Result<cell::RequestDigest> computed) {
    if (!computed.has_value()) return unexpected(computed.error());
    if (!(provided == *computed)) {
        return unexpected(err("timeline.identity_conflict",
                              "request digest does not match the canonical request"));
    }
    return {};
}

// ── Validation helpers ─────────────────────────────────────────────────────

bool valid_node_state(TimelineNodeState state) noexcept {
    switch (state) {
        case TimelineNodeState::active:
        case TimelineNodeState::sandbox:
        case TimelineNodeState::sealed:
            return true;
    }
    return false;
}

// Mutation requests only carry the signed identity, so shape validation re-uses its
// principal; the store re-checks the identity against the authenticated caller.
Result<void> validate_mutation(const cell::CommandIdentity& identity, std::string_view action,
                               cell::TenantId tenant) {
    return validate_timeline_command_identity(identity, action, tenant, identity.key.principal);
}

Result<void> validate_reader(PrincipalId reader) {
    if (reader.is_nil()) {
        return unexpected(err("timeline.invalid_reader", "authenticated reader is required"));
    }
    return {};
}

Result<void> validate_page_limit(std::uint32_t limit, std::uint32_t maximum) {
    if (limit == 0 || limit > maximum) {
        return unexpected(err("timeline.invalid_page", "page limit is outside 1..maximum"));
    }
    return {};
}

// One root -> leaf chain: one node per depth level, each child's parent is the previous
// node, the fork offset never points past the parent's committed watermark and every node
// lives in the requested (tenant, world) scope. Callers validate node shape first.
Result<void> validate_chain_sequence(const TimelineScope& scope, SessionId viewer,
                                     std::span<const TimelineNode> nodes) {
    if (nodes.empty()) {
        return unexpected(err("timeline.chain_invalid", "chain is empty"));
    }
    if (nodes.size() > static_cast<std::size_t>(max_timeline_depth) + 1) {
        return unexpected(err("timeline.chain_invalid", "chain exceeds the depth bound"));
    }
    const TimelineNode& root = nodes.front();
    if (root.parent.has_value() || root.fork_offset != 0 || root.depth != 0) {
        return unexpected(err("timeline.chain_invalid", "first chain node must be a root"));
    }
    for (std::size_t i = 0; i != nodes.size(); ++i) {
        const TimelineNode& node = nodes[i];
        if (node.tenant != scope.tenant || node.world != scope.world) {
            return unexpected(err("timeline.chain_invalid",
                                  "node scope does not match the chain scope"));
        }
        if (node.depth != static_cast<std::uint32_t>(i)) {
            return unexpected(err("timeline.chain_invalid",
                                  "node depth does not match its chain position"));
        }
        if (i == 0) continue;
        const TimelineNode& parent = nodes[i - 1];
        if (!node.parent.has_value() || *node.parent != parent.session) {
            return unexpected(err("timeline.chain_invalid",
                                  "node parent does not match the previous chain node"));
        }
        if (node.fork_offset > parent.committed_seq) {
            return unexpected(err("timeline.chain_invalid",
                                  "fork offset is beyond the parent committed watermark"));
        }
    }
    if (nodes.back().session != viewer) {
        return unexpected(err("timeline.chain_invalid", "viewer is not the last chain node"));
    }
    return {};
}

// A lineage-graph failure while replaying a validated chain is a chain problem: the
// persisted graph is inconsistent, not the caller's command identity.
Result<lineage::Lineage> lineage_chain_error(const Error& error) {
    return unexpected(err("timeline.chain_invalid", error.message));
}

} // namespace

// ── Vocabulary ─────────────────────────────────────────────────────────────

const char* timeline_node_state_name(TimelineNodeState state) noexcept {
    switch (state) {
        case TimelineNodeState::active: return "active";
        case TimelineNodeState::sandbox: return "sandbox";
        case TimelineNodeState::sealed: return "sealed";
    }
    return "";
}

std::optional<TimelineNodeState> timeline_node_state_from_name(std::string_view name) noexcept {
    if (name == "active") return TimelineNodeState::active;
    if (name == "sandbox") return TimelineNodeState::sandbox;
    if (name == "sealed") return TimelineNodeState::sealed;
    return std::nullopt;
}

TimelineNodeState timeline_node_state(const TimelineNode& node) noexcept {
    // Sealing is the irreversible terminal state, so it wins over the sandbox marker.
    if (node.sealed) return TimelineNodeState::sealed;
    if (node.sandbox) return TimelineNodeState::sandbox;
    return TimelineNodeState::active;
}

const char* timeline_cutpoint_state_name(TimelineCutpointState state) noexcept {
    switch (state) {
        case TimelineCutpointState::active: return "active";
        case TimelineCutpointState::pinned: return "pinned";
        case TimelineCutpointState::expired: return "expired";
    }
    return "";
}

std::optional<TimelineCutpointState> timeline_cutpoint_state_from_name(
    std::string_view name) noexcept {
    if (name == "active") return TimelineCutpointState::active;
    if (name == "pinned") return TimelineCutpointState::pinned;
    if (name == "expired") return TimelineCutpointState::expired;
    return std::nullopt;
}

TimelineCutpointState timeline_cutpoint_state_for(
    std::uint64_t active_pins, std::optional<std::int64_t> expires_at_ms,
    std::int64_t now_ms) noexcept {
    if (active_pins > 0) return TimelineCutpointState::pinned;
    if (expires_at_ms.has_value() && *expires_at_ms <= now_ms) {
        return TimelineCutpointState::expired;
    }
    return TimelineCutpointState::active;
}

// ── Scope and session validation ──────────────────────────────────────────

Result<void> validate_timeline_scope(const TimelineScope& scope) {
    if (!valid_timeline_scope_component(!scope.tenant.is_nil())) {
        return unexpected(err("timeline.invalid_scope", "tenant is required"));
    }
    if (!valid_timeline_scope_component(!scope.world.is_nil())) {
        return unexpected(err("timeline.invalid_scope", "world is required"));
    }
    return {};
}

Result<void> validate_timeline_session(SessionId session) {
    if (session.is_nil()) {
        return unexpected(err("timeline.invalid_session", "session is required"));
    }
    return {};
}

Result<void> validate_timeline_retention_reason(std::string_view reason) {
    // Empty means "no retention note". Otherwise a bounded printable-ASCII note: spaces are
    // allowed (this is human-facing evidence), but no control byte, no DEL and no non-ASCII
    // byte may reach storage or logs.
    if (reason.size() > max_timeline_retention_reason_bytes) {
        return unexpected(err("timeline.invalid_reason",
                              "retention reason exceeds the 128 byte bound"));
    }
    for (const char raw : reason) {
        const auto c = static_cast<unsigned char>(raw);
        if (c < 0x20 || c > 0x7e) {
            return unexpected(err("timeline.invalid_reason",
                                  "retention reason must be printable ASCII"));
        }
    }
    return {};
}

Result<void> validate_timeline_retention_window(std::uint64_t retention_ms) {
    if (retention_ms == 0) return {};
    if (retention_ms < min_timeline_retention_ms ||
        retention_ms > max_timeline_retention_ms) {
        return unexpected(err("timeline.invalid_retention",
                              "retention window must be 0 or 100 ms .. 10 years"));
    }
    return {};
}

// ── Command identity ──────────────────────────────────────────────────────

Result<void> validate_timeline_command_identity(const cell::CommandIdentity& identity,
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
        return unexpected(err("timeline.invalid_identity",
                              "command identity does not match tenant, action or actor"));
    }
    return {};
}

// ── Persisted node shape ──────────────────────────────────────────────────

Result<void> validate_timeline_node(const TimelineNode& node) {
    if (node.session.is_nil()) {
        return unexpected(err("timeline.invalid_node", "node session is required"));
    }
    if (node.tenant.is_nil() || node.world.is_nil()) {
        return unexpected(err("timeline.invalid_node", "node tenant/world are required"));
    }
    if (node.canon.is_nil()) {
        return unexpected(err("timeline.invalid_node", "node canon pointer is required"));
    }
    if (node.parent.has_value() && (node.parent->is_nil() || *node.parent == node.session)) {
        return unexpected(err("timeline.invalid_node",
                              "node parent must be a different non-nil session"));
    }
    if (node.depth > max_timeline_depth) {
        return unexpected(err("timeline.invalid_node", "node depth exceeds the lineage bound"));
    }
    if (!node.parent.has_value()) {
        if (node.fork_offset != 0 || node.depth != 0) {
            return unexpected(err("timeline.invalid_node",
                                  "root node requires fork_offset 0 and depth 0"));
        }
    } else if (node.depth == 0) {
        return unexpected(err("timeline.invalid_node", "derived node depth must be 1..8"));
    }
    if (node.created_at_ms < 0 || node.updated_at_ms < 0) {
        return unexpected(err("timeline.invalid_node", "node timestamps must be non-negative"));
    }
    return {};
}

// ── Mutation request validation ──────────────────────────────────────────

Result<void> validate_register_timeline_root_request(
    const RegisterTimelineRootRequest& request) {
    if (auto valid = validate_timeline_scope(request.scope); !valid) return valid;
    if (auto valid = validate_timeline_session(request.session); !valid) return valid;
    if (request.canon.is_nil()) {
        return unexpected(err("timeline.invalid_canon", "root canon pointer is required"));
    }
    if (auto valid =
            validate_mutation(request.identity, timeline_action_register_root,
                              request.scope.tenant);
        !valid) {
        return valid;
    }
    return require_digest(request.digest, digest_register_timeline_root(request));
}

Result<void> validate_advance_timeline_request(const AdvanceTimelineRequest& request) {
    if (auto valid = validate_timeline_scope(request.scope); !valid) return valid;
    if (auto valid = validate_timeline_session(request.session); !valid) return valid;
    if (auto valid =
            validate_mutation(request.identity, timeline_action_advance, request.scope.tenant);
        !valid) {
        return valid;
    }
    return require_digest(request.digest, digest_advance_timeline(request));
}

Result<void> validate_fork_timeline_request(const ForkTimelineRequest& request) {
    if (auto valid = validate_timeline_scope(request.scope); !valid) return valid;
    if (auto valid = validate_timeline_session(request.parent); !valid) return valid;
    if (auto valid = validate_timeline_session(request.new_session); !valid) return valid;
    if (request.parent == request.new_session) {
        return unexpected(err("timeline.invalid_fork",
                              "fork parent and new session must differ"));
    }
    if (request.canon.has_value() && request.canon->is_nil()) {
        return unexpected(err("timeline.invalid_canon",
                              "fork canon, when present, must be non-nil"));
    }
    if (auto valid =
            validate_mutation(request.identity, timeline_action_fork, request.scope.tenant);
        !valid) {
        return valid;
    }
    return require_digest(request.digest, digest_fork_timeline(request));
}

Result<void> validate_discard_timeline_request(const DiscardTimelineRequest& request) {
    if (auto valid = validate_timeline_scope(request.scope); !valid) return valid;
    if (auto valid = validate_timeline_session(request.branch); !valid) return valid;
    if (auto valid =
            validate_mutation(request.identity, timeline_action_discard, request.scope.tenant);
        !valid) {
        return valid;
    }
    return require_digest(request.digest, digest_discard_timeline(request));
}

Result<void> validate_rollback_timeline_request(const RollbackTimelineRequest& request) {
    if (auto valid = validate_timeline_scope(request.scope); !valid) return valid;
    if (auto valid = validate_timeline_session(request.source); !valid) return valid;
    if (auto valid = validate_timeline_session(request.new_session); !valid) return valid;
    if (request.source == request.new_session) {
        return unexpected(err("timeline.invalid_fork",
                              "rollback source and new session must differ"));
    }
    if (request.canon.has_value() && request.canon->is_nil()) {
        return unexpected(err("timeline.invalid_canon",
                              "rollback canon, when present, must be non-nil"));
    }
    if (auto valid =
            validate_mutation(request.identity, timeline_action_rollback,
                              request.scope.tenant);
        !valid) {
        return valid;
    }
    return require_digest(request.digest, digest_rollback_timeline(request));
}

Result<void> validate_create_timeline_cutpoint_request(
    const CreateTimelineCutpointRequest& request) {
    if (auto valid = validate_timeline_scope(request.scope); !valid) return valid;
    if (auto valid = validate_timeline_session(request.session); !valid) return valid;
    if (request.canon.is_nil()) {
        return unexpected(err("timeline.invalid_canon", "cutpoint canon pointer is required"));
    }
    if (request.schema_version == 0 ||
        request.schema_version > max_timeline_cut_schema_version) {
        return unexpected(err("timeline.invalid_cutpoint",
                              "cutpoint schema version is outside the supported range"));
    }
    if (auto valid = validate_timeline_retention_reason(request.reason); !valid) return valid;
    if (auto valid = validate_timeline_retention_window(request.retention_ms); !valid) {
        return valid;
    }
    if (auto valid =
            validate_mutation(request.identity, timeline_action_checkpoint,
                              request.scope.tenant);
        !valid) {
        return valid;
    }
    return require_digest(request.digest, digest_create_timeline_cutpoint(request));
}

Result<void> validate_pin_timeline_cutpoint_request(
    const PinTimelineCutpointRequest& request) {
    if (auto valid = validate_timeline_scope(request.scope); !valid) return valid;
    if (request.cut.is_nil()) {
        return unexpected(err("timeline.invalid_cutpoint", "cutpoint is required"));
    }
    if (auto valid = validate_timeline_retention_reason(request.reason); !valid) return valid;
    if (auto valid = validate_timeline_retention_window(request.retention_ms); !valid) {
        return valid;
    }
    if (auto valid =
            validate_mutation(request.identity, timeline_action_pin, request.scope.tenant);
        !valid) {
        return valid;
    }
    return require_digest(request.digest, digest_pin_timeline_cutpoint(request));
}

Result<void> validate_release_timeline_cutpoint_request(
    const ReleaseTimelineCutpointRequest& request) {
    if (auto valid = validate_timeline_scope(request.scope); !valid) return valid;
    if (request.cut.is_nil()) {
        return unexpected(err("timeline.invalid_cutpoint", "cutpoint is required"));
    }
    if (request.pin.is_nil()) {
        return unexpected(err("timeline.invalid_pin", "retention pin is required"));
    }
    if (auto valid =
            validate_mutation(request.identity, timeline_action_release,
                              request.scope.tenant);
        !valid) {
        return valid;
    }
    return require_digest(request.digest, digest_release_timeline_cutpoint(request));
}

Result<void> validate_reap_timeline_cutpoints_request(
    const ReapTimelineCutpointsRequest& request) {
    if (auto valid = validate_timeline_scope(request.scope); !valid) return valid;
    if (auto valid = validate_page_limit(request.limit, max_timeline_reap_limit); !valid) {
        return valid;
    }
    if (auto valid =
            validate_mutation(request.identity, timeline_action_reap, request.scope.tenant);
        !valid) {
        return valid;
    }
    return require_digest(request.digest, digest_reap_timeline_cutpoints(request));
}

// ── Read request validation ──────────────────────────────────────────────

Result<void> validate_list_timeline_nodes_request(const ListTimelineNodesRequest& request) {
    if (auto valid = validate_timeline_scope(request.scope); !valid) return valid;
    if (auto valid = validate_reader(request.reader); !valid) return valid;
    if (auto valid = validate_page_limit(request.limit, max_timeline_node_page); !valid) {
        return valid;
    }
    if (request.state.has_value() && !valid_node_state(*request.state)) {
        return unexpected(err("timeline.invalid_filter", "unknown node state filter"));
    }
    if (request.parent.has_value() && request.parent->is_nil()) {
        return unexpected(err("timeline.invalid_filter", "parent filter must be non-nil"));
    }
    // Single-column keyset cursor: only the cursor value itself has to be meaningful.
    if (request.after_session.has_value() && request.after_session->is_nil()) {
        return unexpected(err("timeline.invalid_cursor", "node cursor must be non-nil"));
    }
    return {};
}

Result<void> validate_list_timeline_cutpoints_request(
    const ListTimelineCutpointsRequest& request) {
    if (auto valid = validate_timeline_scope(request.scope); !valid) return valid;
    if (auto valid = validate_reader(request.reader); !valid) return valid;
    if (auto valid = validate_page_limit(request.limit, max_timeline_cutpoint_page); !valid) {
        return valid;
    }
    if (request.session.has_value() && request.session->is_nil()) {
        return unexpected(err("timeline.invalid_filter", "session filter must be non-nil"));
    }
    if (request.after_cut.has_value() && request.after_cut->is_nil()) {
        return unexpected(err("timeline.invalid_cursor", "cutpoint cursor must be non-nil"));
    }
    return {};
}

// ── Deterministic identities ─────────────────────────────────────────────

TimelineCutId timeline_cut_id_for(const cell::CommandKey& key) {
    return derive_timeline_id<TimelineCutId>(key, timeline_cut_id_domain);
}

TimelinePinId timeline_pin_id_for(const cell::CommandKey& key) {
    return derive_timeline_id<TimelinePinId>(key, timeline_pin_id_domain);
}

// ── Canonical cutpoint digest ────────────────────────────────────────────
// The tuple is fixed width: domain tag, tenant[16], world[16], session[16], cut_seq u64,
// canon[16], schema_version u32. It therefore never needs an inner length prefix; the tag
// itself is framed so the boundary between tag and tenant is unambiguous.
Result<ContentId> timeline_cut_digest(const TimelineScope& scope, SessionId session,
                                      std::uint64_t cut_seq, SessionId canon,
                                      std::uint32_t schema_version) {
    if (auto valid = validate_timeline_scope(scope); !valid) return unexpected(valid.error());
    if (auto valid = validate_timeline_session(session); !valid) {
        return unexpected(valid.error());
    }
    if (canon.is_nil()) {
        return unexpected(err("timeline.invalid_cutpoint", "cutpoint canon is required"));
    }
    if (schema_version == 0) {
        return unexpected(err("timeline.invalid_cutpoint",
                              "cutpoint schema version must be non-zero"));
    }
    Bytes bytes;
    append_text(bytes, timeline_cut_digest_domain);
    append_raw_id(bytes, scope.tenant);
    append_raw_id(bytes, scope.world);
    append_raw_id(bytes, session);
    append_u64(bytes, cut_seq);
    append_raw_id(bytes, canon);
    append_u32(bytes, schema_version);
    return sha256(bytes);
}

// ── Canonical request digests ────────────────────────────────────────────
// Every mutation carries an explicit "schema" tag so a later encoding change becomes
// visible in new command identities while old receipts keep verifying. Optional fields use
// an explicit has_ tag followed by the value so "absent" never equals an explicit zero.
// The signed key already binds tenant/stream/principal/action but not the command nonce,
// so the same semantic request replays across retries while any semantic field change
// produces a different digest.

Result<cell::RequestDigest> digest_register_timeline_root(
    const RegisterTimelineRootRequest& request) {
    cell::CanonicalRequest canonical{};
    add_u64(canonical, "schema", timeline_request_schema_version);
    add_id(canonical, "tenant", request.scope.tenant);
    add_id(canonical, "world", request.scope.world);
    add_id(canonical, "session", request.session);
    add_id(canonical, "canon", request.canon);
    return cell::digest_request(request.identity.key, canonical);
}

Result<cell::RequestDigest> digest_advance_timeline(const AdvanceTimelineRequest& request) {
    cell::CanonicalRequest canonical{};
    add_u64(canonical, "schema", timeline_request_schema_version);
    add_id(canonical, "tenant", request.scope.tenant);
    add_id(canonical, "world", request.scope.world);
    add_id(canonical, "session", request.session);
    add_u64(canonical, "committed_seq", request.committed_seq);
    return cell::digest_request(request.identity.key, canonical);
}

Result<cell::RequestDigest> digest_fork_timeline(const ForkTimelineRequest& request) {
    cell::CanonicalRequest canonical{};
    add_u64(canonical, "schema", timeline_request_schema_version);
    add_id(canonical, "tenant", request.scope.tenant);
    add_id(canonical, "world", request.scope.world);
    add_id(canonical, "parent", request.parent);
    add_u64(canonical, "fork_offset", request.fork_offset);
    add_id(canonical, "new_session", request.new_session);
    add_u64(canonical, "has_canon", request.canon.has_value() ? 1u : 0u);
    if (request.canon.has_value()) add_id(canonical, "canon", *request.canon);
    add_u64(canonical, "sandbox", request.sandbox ? 1u : 0u);
    return cell::digest_request(request.identity.key, canonical);
}

Result<cell::RequestDigest> digest_discard_timeline(const DiscardTimelineRequest& request) {
    cell::CanonicalRequest canonical{};
    add_u64(canonical, "schema", timeline_request_schema_version);
    add_id(canonical, "tenant", request.scope.tenant);
    add_id(canonical, "world", request.scope.world);
    add_id(canonical, "branch", request.branch);
    return cell::digest_request(request.identity.key, canonical);
}

Result<cell::RequestDigest> digest_rollback_timeline(const RollbackTimelineRequest& request) {
    cell::CanonicalRequest canonical{};
    add_u64(canonical, "schema", timeline_request_schema_version);
    add_id(canonical, "tenant", request.scope.tenant);
    add_id(canonical, "world", request.scope.world);
    add_id(canonical, "source", request.source);
    add_u64(canonical, "to_seq", request.to_seq);
    add_id(canonical, "new_session", request.new_session);
    add_u64(canonical, "has_canon", request.canon.has_value() ? 1u : 0u);
    if (request.canon.has_value()) add_id(canonical, "canon", *request.canon);
    return cell::digest_request(request.identity.key, canonical);
}

Result<cell::RequestDigest> digest_create_timeline_cutpoint(
    const CreateTimelineCutpointRequest& request) {
    cell::CanonicalRequest canonical{};
    add_u64(canonical, "schema", timeline_request_schema_version);
    add_id(canonical, "tenant", request.scope.tenant);
    add_id(canonical, "world", request.scope.world);
    add_id(canonical, "session", request.session);
    add_u64(canonical, "cut_seq", request.cut_seq);
    add_id(canonical, "canon", request.canon);
    add_u64(canonical, "cut_schema_version", request.schema_version);
    add_text(canonical, "reason", request.reason);
    if (request.retention_ms != 0) {
        add_u64(canonical, "retention_ms", request.retention_ms);
    }
    return cell::digest_request(request.identity.key, canonical);
}

Result<cell::RequestDigest> digest_pin_timeline_cutpoint(
    const PinTimelineCutpointRequest& request) {
    cell::CanonicalRequest canonical{};
    add_u64(canonical, "schema", timeline_request_schema_version);
    add_id(canonical, "tenant", request.scope.tenant);
    add_id(canonical, "world", request.scope.world);
    add_id(canonical, "cut_id", request.cut);
    add_text(canonical, "reason", request.reason);
    if (request.retention_ms != 0) {
        add_u64(canonical, "retention_ms", request.retention_ms);
    }
    return cell::digest_request(request.identity.key, canonical);
}

Result<cell::RequestDigest> digest_release_timeline_cutpoint(
    const ReleaseTimelineCutpointRequest& request) {
    cell::CanonicalRequest canonical{};
    add_u64(canonical, "schema", timeline_request_schema_version);
    add_id(canonical, "tenant", request.scope.tenant);
    add_id(canonical, "world", request.scope.world);
    add_id(canonical, "cut_id", request.cut);
    add_id(canonical, "pin_id", request.pin);
    return cell::digest_request(request.identity.key, canonical);
}

Result<cell::RequestDigest> digest_reap_timeline_cutpoints(
    const ReapTimelineCutpointsRequest& request) {
    cell::CanonicalRequest canonical{};
    add_u64(canonical, "schema", timeline_request_schema_version);
    add_id(canonical, "tenant", request.scope.tenant);
    add_id(canonical, "world", request.scope.world);
    add_u64(canonical, "limit", request.limit);
    return cell::digest_request(request.identity.key, canonical);
}

// ── Pure watermark algebra ───────────────────────────────────────────────

bool timeline_advance_allowed(std::uint64_t current, std::uint64_t next) noexcept {
    // Only a strictly larger watermark is a new commit. The current value is not a no-op
    // mutation, and a lower value is a conflict, never a rollback.
    return next > current;
}

bool timeline_cut_seq_allowed(std::uint64_t committed_seq, std::uint64_t cut_seq) noexcept {
    // A cutpoint may only name a prefix that has already been committed.
    return cut_seq <= committed_seq;
}

// ── Ancestor chain construction ──────────────────────────────────────────

Result<TimelineChain> build_timeline_chain(const TimelineScope& scope, SessionId viewer,
                                           std::vector<TimelineNode> nodes) {
    if (auto valid = validate_timeline_scope(scope); !valid) {
        return unexpected(valid.error());
    }
    if (auto valid = validate_timeline_session(viewer); !valid) {
        return unexpected(valid.error());
    }
    for (const TimelineNode& node : nodes) {
        if (auto valid = validate_timeline_node(node); !valid) {
            return unexpected(err("timeline.chain_invalid", valid.error().message));
        }
    }
    if (auto sequence = validate_chain_sequence(scope, viewer, nodes); !sequence) {
        return unexpected(sequence.error());
    }
    TimelineChain chain;
    chain.tenant = scope.tenant;
    chain.world = scope.world;
    chain.viewer = viewer;
    chain.nodes = std::move(nodes);
    return chain;
}

Result<lineage::Lineage> build_lineage_from_chain(const TimelineChain& chain) {
    if (chain.nodes.empty()) {
        return unexpected(err("timeline.chain_invalid", "chain is empty"));
    }
    const TimelineScope scope{chain.tenant, chain.world};
    if (scope.tenant.is_nil() || scope.world.is_nil()) {
        return unexpected(err("timeline.chain_invalid", "chain scope is required"));
    }
    if (chain.viewer.is_nil()) {
        return unexpected(err("timeline.chain_invalid", "chain viewer is required"));
    }
    for (const TimelineNode& node : chain.nodes) {
        if (auto valid = validate_timeline_node(node); !valid) {
            return unexpected(err("timeline.chain_invalid", valid.error().message));
        }
    }
    if (auto sequence = validate_chain_sequence(scope, chain.viewer, chain.nodes);
        !sequence) {
        return unexpected(sequence.error());
    }

    // Register the root, then reproduce each derived fork in chain order. Before forking a
    // child the parent is advanced to the committed watermark the chain recorded, which is
    // exactly the prefix a persisted fork offset was validated against.
    lineage::Lineage graph;
    const TimelineNode& root = chain.nodes.front();
    if (auto registered = graph.register_root(root.session, root.canon); !registered) {
        return lineage_chain_error(registered.error());
    }
    if (auto advanced = graph.advance(root.session, root.committed_seq); !advanced) {
        return lineage_chain_error(advanced.error());
    }
    for (std::size_t i = 1; i != chain.nodes.size(); ++i) {
        const TimelineNode& parent = chain.nodes[i - 1];
        const TimelineNode& child = chain.nodes[i];
        if (auto advanced = graph.advance(parent.session, parent.committed_seq); !advanced) {
            return lineage_chain_error(advanced.error());
        }
        auto forked = graph.fork(parent.session, child.fork_offset, child.session,
                                 std::optional<SessionId>{child.canon}, child.sandbox);
        if (!forked.has_value()) return lineage_chain_error(forked.error());
        if (auto advanced = graph.advance(child.session, child.committed_seq); !advanced) {
            return lineage_chain_error(advanced.error());
        }
    }
    return graph;
}

} // namespace oly::timeline
