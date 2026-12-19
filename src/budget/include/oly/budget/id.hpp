// OLY · budget: strong identifiers, tenant budget permission bits and bounded
// vocabulary for the F4 accounting slice (header-only so services/codecs can name
// the types without a link-time dependency cycle).
#pragma once

#include "oly/core/id.hpp"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string_view>

namespace oly::budget {

struct TagBudgetPeriod {};
struct TagBudgetNode {};
struct TagBudgetEntry {};
struct TagBudgetReservation {};
struct TagBudgetGrant {};

using BudgetPeriodId = UlidId<TagBudgetPeriod>;
using BudgetNodeId = UlidId<TagBudgetNode>;
using BudgetEntryId = UlidId<TagBudgetEntry>;
using BudgetReservationId = UlidId<TagBudgetReservation>;
using BudgetGrantId = UlidId<TagBudgetGrant>;

// Budget resources are governed inside one tenant. The permission algebra mirrors the
// world slice: low bit stays Cell read, budget actions live at bit8+, owner is implicit.
using BudgetPermissionMask = std::uint64_t;
inline constexpr BudgetPermissionMask budget_perm_read = 1ull << 0;
inline constexpr BudgetPermissionMask budget_perm_allocate = 1ull << 8;
inline constexpr BudgetPermissionMask budget_perm_spend = 1ull << 9;
inline constexpr BudgetPermissionMask budget_perm_manage_periods = 1ull << 10;
inline constexpr BudgetPermissionMask budget_perm_manage_grants = 1ull << 11;
inline constexpr BudgetPermissionMask budget_perm_manage_owners = 1ull << 12;
inline constexpr BudgetPermissionMask budget_all_permissions =
    budget_perm_read | budget_perm_allocate | budget_perm_spend | budget_perm_manage_periods |
    budget_perm_manage_grants | budget_perm_manage_owners;
inline constexpr BudgetPermissionMask budget_owner_implicit_permissions = budget_all_permissions;

inline constexpr bool is_known_budget_permission_mask(BudgetPermissionMask mask) noexcept {
    return (mask & ~budget_all_permissions) == 0;
}
inline constexpr bool valid_budget_permission_mask(BudgetPermissionMask mask) noexcept {
    return mask != 0 && is_known_budget_permission_mask(mask);
}

// One tenant-local unit of account (for example "credit" or "token"). Units are part
// of every period/node key so periods never mix denominations.
inline constexpr std::size_t max_budget_unit_bytes = 64;
inline constexpr std::size_t max_budget_role_name_bytes = 64;
inline constexpr std::uint32_t max_budget_delegation_depth = 8;
inline constexpr std::int64_t max_budget_amount = std::numeric_limits<std::int64_t>::max();

struct TagBudgetUnit {};

inline bool ascii_lower(char c) noexcept { return c >= 'a' && c <= 'z'; }
inline bool ascii_digit(char c) noexcept { return c >= '0' && c <= '9'; }
inline bool budget_unit_char(char c) noexcept {
    return ascii_lower(c) || ascii_digit(c) || c == '_' || c == '.' || c == '-';
}

inline bool valid_budget_unit(std::string_view unit) noexcept {
    if (unit.empty() || unit.size() > max_budget_unit_bytes) return false;
    if (!ascii_lower(unit.front()) && !ascii_digit(unit.front())) return false;
    for (const char c : unit) {
        if (!budget_unit_char(c)) return false;
    }
    return true;
}

// Role names share the world-slice grammar but live in their own namespace; "owner"
// is reserved because ownership is implicit and cannot be granted as a role.
inline bool valid_budget_role_name(std::string_view role) noexcept {
    if (role.empty() || role.size() > max_budget_role_name_bytes) return false;
    if (!ascii_lower(role.front())) return false;
    for (const char c : role) {
        const bool ok = ascii_lower(c) || ascii_digit(c) || c == '_' || c == '.' || c == '-';
        if (!ok) return false;
    }
    return role != "owner";
}

// Map between SQL text and the C++ enum without relying on compiler-specific enums.
inline constexpr const char* budget_node_kind_tenant = "tenant";
inline constexpr const char* budget_node_kind_world = "world";
inline constexpr const char* budget_node_kind_principal = "principal";
inline constexpr const char* budget_node_kind_partition = "partition";

} // namespace oly::budget
