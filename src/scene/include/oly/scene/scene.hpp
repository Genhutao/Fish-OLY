// OLY · scene —— 世界内 Scene、参与者、在场租约、访客能力与场景消息的纯领域类型。
// Scene 是所属世界的共置投影/聚合，不建立独立 Cell 流；控制面复用世界命令，
// 数据面直接操作场景行。本模块无存储/时钟/网络依赖。
#pragma once

#include "oly/scene/id.hpp"

#include "oly/cell/command_identity.hpp"
#include "oly/cell/types.hpp"
#include "oly/core/id.hpp"
#include "oly/core/result.hpp"
#include "oly/world/world.hpp"

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace oly::scene {

struct SceneKey {
    cell::TenantId tenant;
    world::WorldId world;
    SceneId scene;
    friend bool operator==(const SceneKey&, const SceneKey&) = default;
    friend auto operator<=>(const SceneKey&, const SceneKey&) = default;
};

// 1..200 UTF-8 bytes, valid UTF-8, no ASCII control characters (including NUL/newlines).
// valid_scene_title is defined inline in id.hpp so world codecs can validate without a link cycle.
inline constexpr bool valid_scene_capacity(std::uint32_t capacity) noexcept {
    return capacity >= min_scene_capacity && capacity <= max_scene_capacity;
}
inline constexpr bool valid_scene_lease_ttl_ms(std::int64_t ttl_ms) noexcept {
    return ttl_ms >= min_scene_lease_ttl_ms && ttl_ms <= max_scene_lease_ttl_ms;
}
inline constexpr bool valid_scene_message_body(std::span<const std::byte> body) noexcept {
    return body.size() <= max_scene_message_body_bytes;
}

// Domain-separated SHA-256 over the full CommandKey, first 16 bytes as a ULID; nil rejected.
Result<SceneVisitorGrantId> scene_visitor_grant_id_for(const cell::CommandKey& key);
Result<SceneMessageId> scene_message_id_for(const cell::CommandKey& key);

struct SceneView {
    SceneKey key;
    std::string title;
    std::uint32_t capacity{};
    cell::Lifecycle lifecycle{cell::Lifecycle::active};
    std::uint64_t revision{1};
    std::uint64_t next_message_seq{};
    cell::UnixMillis created_at;
    PrincipalId created_by;
    cell::UnixMillis updated_at;
    PrincipalId updated_by;
    friend bool operator==(const SceneView&, const SceneView&) = default;
};

struct ScenePresenceView {
    SceneKey key;
    PrincipalId principal;
    std::uint64_t generation{};
    cell::UnixMillis last_heartbeat_at;
    cell::UnixMillis expires_at;
    friend bool operator==(const ScenePresenceView&, const ScenePresenceView&) = default;
};

struct SceneParticipantView {
    SceneKey key;
    PrincipalId principal;
    bool present{};
    cell::UnixMillis joined_at;
    std::optional<cell::UnixMillis> left_at;
    std::optional<ScenePresenceView> presence;
    friend bool operator==(const SceneParticipantView&, const SceneParticipantView&) = default;
};

struct SceneVisitorGrantView {
    SceneVisitorGrantId id;
    SceneKey key;
    PrincipalId principal;
    ScenePermissionMask permissions{};
    PrincipalId issued_by;
    cell::UnixMillis issued_at;
    std::optional<cell::UnixMillis> expires_at;
    std::optional<cell::UnixMillis> revoked_at;
    friend bool operator==(const SceneVisitorGrantView&, const SceneVisitorGrantView&) = default;
};

struct SceneMessageView {
    SceneMessageId id;
    SceneKey key;
    std::uint64_t seq{};
    PrincipalId sender;
    std::vector<std::byte> body;
    cell::UnixMillis created_at;
    friend bool operator==(const SceneMessageView&, const SceneMessageView&) = default;
};

struct SceneMessagePage {
    std::vector<SceneMessageView> messages;
    bool more{};
    std::uint64_t upper_seq{};
    friend bool operator==(const SceneMessagePage&, const SceneMessagePage&) = default;
};

struct ScenePresenceResult {
    ScenePresenceView presence;
    bool replayed{};
    friend bool operator==(const ScenePresenceResult&, const ScenePresenceResult&) = default;
};

struct SceneLeaveResult {
    bool replayed{};
    friend bool operator==(const SceneLeaveResult&, const SceneLeaveResult&) = default;
};

struct SceneMessageResult {
    SceneMessageView message;
    bool replayed{};
    friend bool operator==(const SceneMessageResult&, const SceneMessageResult&) = default;
};

} // namespace oly::scene
