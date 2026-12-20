// OLY · entitlement: strong identifiers, bounded vocabulary and encoding bounds for the
// persistent subscription/entitlement translation ledger (F4+). Header-only so services
// and adapters can name these types without a link-time dependency cycle.
#pragma once

#include "oly/core/id.hpp"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string_view>

namespace oly::entitlement {

struct TagEntitlementSubscription {};
struct TagEntitlementTranslation {};
struct TagEntitlementRoleTranslation {};

using EntitlementSubscriptionId = UlidId<TagEntitlementSubscription>;
using EntitlementTranslationId = UlidId<TagEntitlementTranslation>;
using EntitlementRoleTranslationId = UlidId<TagEntitlementRoleTranslation>;

// A subscription is a tenant-scoped commercial entitlement denominated in one budget
// ledger unit. Plans are descriptive lowercase slugs carried for audit and views; they
// grant no authority of their own. The ledger only records intent + translation state;
// budget root grants/downgrades remain the single authoritative credit entry point.
inline constexpr std::size_t max_entitlement_plan_bytes = 64;
inline constexpr std::size_t max_entitlement_error_code_bytes = 96;
inline constexpr std::int64_t max_entitlement_amount =
    std::numeric_limits<std::int64_t>::max();

// A single translation reconciler call is bounded; pending work is drained in ordered
// batches rather than unbounded loops.
inline constexpr std::uint32_t max_entitlement_translation_batch = 32;
inline constexpr std::uint32_t default_entitlement_translation_batch = 8;

inline constexpr std::uint32_t max_entitlement_subscription_page = 256;
inline constexpr std::uint32_t default_entitlement_subscription_page = 64;
inline constexpr std::uint32_t max_entitlement_translation_page = 256;
inline constexpr std::uint32_t default_entitlement_translation_page = 64;

inline constexpr std::uint32_t entitlement_request_schema_version = 1;

inline bool entitlement_plan_char(char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.' ||
           c == '-';
}

// Plan ids follow the role-name grammar: lowercase letter first, [a-z0-9_.-], 1..64.
inline bool valid_entitlement_plan(std::string_view plan_id) noexcept {
    if (plan_id.empty() || plan_id.size() > max_entitlement_plan_bytes) return false;
    if (!(plan_id.front() >= 'a' && plan_id.front() <= 'z')) return false;
    for (const char c : plan_id) {
        if (!entitlement_plan_char(c)) return false;
    }
    return true;
}

// Blocked translation codes are machine error codes such as budget.insufficient_available:
// 1..96 lowercase ASCII [a-z0-9_.]. Keep them bounded and free of whitespace so they can
// never smuggle log or heading bytes.
inline bool valid_entitlement_error_code(std::string_view code) noexcept {
    if (code.empty() || code.size() > max_entitlement_error_code_bytes) return false;
    for (const char c : code) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' ||
                        c == '.';
        if (!ok) return false;
    }
    return true;
}

inline constexpr bool valid_entitlement_batch_limit(std::uint32_t limit) noexcept {
    return limit >= 1 && limit <= max_entitlement_translation_batch;
}

} // namespace oly::entitlement
