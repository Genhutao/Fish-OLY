#include "oly/world/world.hpp"

#include <algorithm>
#include <array>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace oly::world {
namespace {

using Bytes = std::vector<std::byte>;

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

} // namespace

bool legal_world_lifecycle_transition(cell::Lifecycle from, cell::Lifecycle to) noexcept {
    if (from == to) return true;
    switch (from) {
    case cell::Lifecycle::active:
        return to == cell::Lifecycle::frozen || to == cell::Lifecycle::archived;
    case cell::Lifecycle::frozen:
        return to == cell::Lifecycle::active || to == cell::Lifecycle::archived;
    case cell::Lifecycle::archived:
        return false;
    }
    return false;
}

bool is_known_world_permission_mask(PermissionMask mask) noexcept {
    return (mask & ~known_world_permissions) == 0;
}

bool valid_world_permission_mask(PermissionMask mask) noexcept {
    return mask != 0 && is_known_world_permission_mask(mask);
}

bool has_world_permission(PermissionMask effective, PermissionMask required) noexcept {
    return (effective & required) == required;
}

const char* grant_state_name(GrantState state) noexcept {
    switch (state) {
    case GrantState::active: return "active";
    case GrantState::expired: return "expired";
    case GrantState::revoked: return "revoked";
    case GrantState::all: return "all";
    }
    return "";
}

std::optional<GrantState> grant_state_from_name(std::string_view name) noexcept {
    if (name == "active") return GrantState::active;
    if (name == "expired") return GrantState::expired;
    if (name == "revoked") return GrantState::revoked;
    if (name == "all") return GrantState::all;
    return std::nullopt;
}

bool valid_role_name(std::string_view name) noexcept {
    if (name.empty() || name.size() > max_role_name_length) return false;
    if (name == "owner") return false;
    const auto first = static_cast<unsigned char>(name.front());
    if (first < 'a' || first > 'z') return false;
    for (const char c : name) {
        const auto value = static_cast<unsigned char>(c);
        const bool allowed = (value >= 'a' && value <= 'z') ||
                             (value >= '0' && value <= '9') ||
                             value == '_' || value == '.' || value == '-';
        if (!allowed) return false;
    }
    return true;
}

bool valid_role_name_prefix(const std::string_view name) noexcept {
    if (name.empty() || name.size() > max_role_name_length) return false;
    const auto first = static_cast<unsigned char>(name.front());
    if (first < 'a' || first > 'z') return false;
    for (const char c : name) {
        const auto value = static_cast<unsigned char>(c);
        const bool allowed = (value >= 'a' && value <= 'z') ||
                             (value >= '0' && value <= '9') ||
                             value == '_' || value == '.' || value == '-';
        if (!allowed) return false;
    }
    return true;
}

Result<void> validate_role_policy(const RolePolicy& policy) {
    if (!valid_role_name(policy.name)) {
        return unexpected(err("world.invalid_role_name"));
    }
    if (policy.revision == 0) {
        return unexpected(err("world.invalid_role_revision"));
    }
    if (!valid_world_permission_mask(policy.permissions)) {
        return unexpected(err("world.invalid_role_permissions"));
    }
    if (policy.max_delegation_depth > max_world_delegation_depth) {
        return unexpected(err("world.invalid_role_delegation_depth"));
    }
    return {};
}

Result<AuthorizingGrant> choose_authorizing_grant(std::span<const GrantCandidate> actor_grants,
                                                  PermissionMask requested_permissions,
                                                  cell::UnixMillis now) {
    const GrantCandidate* best = nullptr;
    for (const auto& candidate : actor_grants) {
        if (candidate.remaining_delegation == 0) continue;
        // expires == now is already expired; expiry is exclusive.
        if (candidate.expires_at && candidate.expires_at->value <= now.value) continue;
        if ((candidate.effective_permissions & requested_permissions) != requested_permissions) {
            continue;
        }
        if (best == nullptr || candidate.remaining_delegation > best->remaining_delegation ||
            (candidate.remaining_delegation == best->remaining_delegation &&
             candidate.id < best->id)) {
            best = &candidate;
        }
    }
    if (best == nullptr) {
        return unexpected(err("world.no_delegation_authority"));
    }
    return AuthorizingGrant{best->id, best->delegation_depth, best->remaining_delegation,
                            best->expires_at};
}

PermissionMask combine_grant_permissions(PermissionMask role_permissions,
                                         PermissionMask extra_permissions) noexcept {
    return role_permissions | extra_permissions;
}

Result<DelegatedGrantBounds> delegated_grant_bounds(const AuthorizingGrant& parent,
                                                    std::uint8_t role_max_depth) {
    if (role_max_depth > max_world_delegation_depth) {
        return unexpected(err("world.invalid_role_delegation_depth"));
    }
    if (parent.remaining_delegation == 0 ||
        parent.delegation_depth >= max_world_delegation_depth) {
        return unexpected(err("world.delegation_depth_exhausted"));
    }
    const auto depth = static_cast<std::uint8_t>(parent.delegation_depth + 1);
    const auto remaining =
        std::min(role_max_depth, static_cast<std::uint8_t>(parent.remaining_delegation - 1));
    return DelegatedGrantBounds{depth, remaining};
}

Result<void> validate_child_grant_terms(const AuthorizingGrant& parent,
                                        std::optional<cell::UnixMillis> child_expires_at,
                                        std::uint8_t role_max_depth) {
    if (auto bounds = delegated_grant_bounds(parent, role_max_depth); !bounds) {
        return unexpected(bounds.error());
    }
    if (parent.expires_at &&
        (!child_expires_at || child_expires_at->value > parent.expires_at->value)) {
        return unexpected(err("world.invalid_grant_expiry"));
    }
    return {};
}

Result<GrantId> grant_id_for(const cell::CommandKey& key) {
    Bytes bytes;
    // Domain-separated and length-framed so no field boundary is ambiguous.
    append_text(bytes, "oly.world.grant-id.v1");
    append_bytes(bytes, key.resource.tenant.bytes());
    append_bytes(bytes, key.resource.stream.bytes());
    append_bytes(bytes, key.principal.bytes());
    append_text(bytes, key.action);
    append_bytes(bytes, key.command.bytes());
    const auto digest = sha256(bytes);
    Ulid::Bytes id{};
    std::copy_n(digest.bytes.begin(), id.size(), id.begin());
    if (id == Ulid::Bytes{}) {
        return unexpected(err("world.grant_id_nil"));
    }
    return GrantId::from_bytes(id);
}

cell::StreamId world_stream_id(const WorldId& world) noexcept {
    return cell::StreamId::from_bytes(world.bytes());
}

WorldId world_id_from_stream(const cell::StreamId& stream) noexcept {
    return WorldId::from_bytes(stream.bytes());
}

} // namespace oly::world
