// OLY · scene IDs and scene-scoped permission bits (header-only so world control
// mutations and codecs can reference them without a link-time dependency cycle).
#pragma once

#include <oly/core/id.hpp>

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace oly::scene {

struct TagScene {};
struct TagSceneVisitorGrant {};
struct TagSceneMessage {};
using SceneId = UlidId<TagScene>;
using SceneVisitorGrantId = UlidId<TagSceneVisitorGrant>;
using SceneMessageId = UlidId<TagSceneMessage>;

using ScenePermissionMask = std::uint64_t;
inline constexpr ScenePermissionMask scene_perm_view = 1ull << 0;
inline constexpr ScenePermissionMask scene_perm_enter = 1ull << 1;
inline constexpr ScenePermissionMask scene_perm_speak = 1ull << 2;
inline constexpr ScenePermissionMask scene_all_permissions =
    scene_perm_view | scene_perm_enter | scene_perm_speak;

inline constexpr std::size_t max_scene_title_bytes = 200;
inline constexpr std::uint32_t min_scene_capacity = 1;
inline constexpr std::uint32_t max_scene_capacity = 1024;
inline constexpr std::int64_t min_scene_lease_ttl_ms = 50;
inline constexpr std::int64_t max_scene_lease_ttl_ms = 300000;
inline constexpr std::size_t max_scene_message_body_bytes = 16 * 1024;
inline constexpr std::size_t max_scene_list_rows = 1024;
inline constexpr std::uint32_t default_scene_list_limit = 64;
inline constexpr std::uint32_t max_scene_list_limit = max_scene_list_rows;
// Bounded keyset pages for scene roster sub-resources (participants, presence,
// visitor grants), keyed by principal_id or grant_id.
inline constexpr std::uint32_t default_scene_member_list_limit = 64;
inline constexpr std::uint32_t max_scene_member_list_limit = max_scene_list_rows;
inline constexpr std::uint32_t max_scene_message_page_rows = 256;
inline constexpr std::uint32_t max_scene_message_page_bytes = 256 * 1024;
// Scene message governance: 0 disables retention expiry; explicit TTL leases
// (100 ms .. 10 years) hide aged messages from ordinary reads without deleting rows.
inline constexpr std::int64_t min_scene_message_retention_ms = 100;
inline constexpr std::int64_t max_scene_message_retention_ms =
    10LL * 365 * 24 * 60 * 60 * 1000;
inline constexpr std::uint32_t max_scene_moderation_page_rows = 64;
inline constexpr std::uint32_t default_scene_moderation_page_rows = 64;
inline constexpr bool valid_scene_message_retention_ms(std::int64_t retention_ms) noexcept {
    return retention_ms == 0 ||
           (retention_ms >= min_scene_message_retention_ms &&
            retention_ms <= max_scene_message_retention_ms);
}

inline constexpr bool is_known_scene_permission_mask(ScenePermissionMask mask) noexcept {
    return (mask & ~scene_all_permissions) == 0;
}
inline constexpr bool valid_scene_permission_mask(ScenePermissionMask mask) noexcept {
    return mask != 0 && is_known_scene_permission_mask(mask);
}

inline bool valid_scene_title(std::string_view title) noexcept {
    if (title.empty() || title.size() > max_scene_title_bytes) return false;
    std::size_t i = 0;
    while (i < title.size()) {
        const auto lead = static_cast<unsigned char>(title[i]);
        if (lead < 0x20u || lead == 0x7fu) return false;
        if (lead < 0x80u) {
            ++i;
            continue;
        }
        std::size_t width = 0;
        unsigned char low = 0x80u;
        unsigned char high = 0xbfu;
        if (lead >= 0xc2u && lead <= 0xdfu) {
            width = 2;
        } else if (lead >= 0xe0u && lead <= 0xefu) {
            width = 3;
            if (lead == 0xe0u) low = 0xa0u;
            if (lead == 0xedu) high = 0x9fu;
        } else if (lead >= 0xf0u && lead <= 0xf4u) {
            width = 4;
            if (lead == 0xf0u) low = 0x90u;
            if (lead == 0xf4u) high = 0x8fu;
        } else {
            return false;
        }
        if (i + width > title.size()) return false;
        const auto second = static_cast<unsigned char>(title[i + 1]);
        if (second < low || second > high) return false;
        for (std::size_t j = 2; j < width; ++j) {
            const auto cont = static_cast<unsigned char>(title[i + j]);
            if ((cont & 0xc0u) != 0x80u) return false;
        }
        i += width;
    }
    return true;
}

// Optional moderation reason: empty, or 1..200 valid UTF-8 bytes without controls.
inline bool valid_scene_moderation_reason(std::string_view reason) noexcept {
    return reason.empty() || valid_scene_title(reason);
}

} // namespace oly::scene
