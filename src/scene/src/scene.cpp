#include "oly/scene/scene.hpp"

#include "oly/core/hash.hpp"

#include <algorithm>
#include <array>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace oly::scene {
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

template <typename Id>
Result<Id> derive_scene_id(const cell::CommandKey& key, std::string_view domain) {
    Bytes bytes;
    append_text(bytes, domain);
    append_bytes(bytes, key.resource.tenant.bytes());
    append_bytes(bytes, key.resource.stream.bytes());
    append_bytes(bytes, key.principal.bytes());
    append_text(bytes, key.action);
    append_bytes(bytes, key.command.bytes());
    const auto digest = sha256(bytes);
    Ulid::Bytes id{};
    std::copy_n(digest.bytes.begin(), id.size(), id.begin());
    if (id == Ulid::Bytes{}) return unexpected(err("scene.id_nil"));
    return Id::from_bytes(id);
}

Result<SceneVisitorGrantId> scene_visitor_grant_id_for(const cell::CommandKey& key) {
    return derive_scene_id<SceneVisitorGrantId>(key, "oly.scene.visitor-grant-id.v1");
}

Result<SceneMessageId> scene_message_id_for(const cell::CommandKey& key) {
    return derive_scene_id<SceneMessageId>(key, "oly.scene.message-id.v1");
}

const char* scene_message_state_name(SceneMessageState state) noexcept {
    switch (state) {
    case SceneMessageState::visible: return "visible";
    case SceneMessageState::hidden: return "hidden";
    case SceneMessageState::expired: return "expired";
    }
    return "";
}

const char* scene_moderation_action_name(SceneModerationAction action) noexcept {
    switch (action) {
    case SceneModerationAction::hide: return "hide";
    case SceneModerationAction::restore: return "restore";
    }
    return "";
}

std::optional<SceneModerationAction> scene_moderation_action_from_name(
    std::string_view name) noexcept {
    if (name == "hide") return SceneModerationAction::hide;
    if (name == "restore") return SceneModerationAction::restore;
    return std::nullopt;
}

const char* scene_visitor_state_name(SceneVisitorState state) noexcept {
    switch (state) {
    case SceneVisitorState::active: return "active";
    case SceneVisitorState::expired: return "expired";
    case SceneVisitorState::revoked: return "revoked";
    case SceneVisitorState::all: return "all";
    }
    return "";
}

std::optional<SceneVisitorState> scene_visitor_state_from_name(
    std::string_view name) noexcept {
    if (name == "active") return SceneVisitorState::active;
    if (name == "expired") return SceneVisitorState::expired;
    if (name == "revoked") return SceneVisitorState::revoked;
    if (name == "all") return SceneVisitorState::all;
    return std::nullopt;
}

} // namespace oly::scene
