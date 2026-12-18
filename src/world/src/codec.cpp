#include "oly/world/codec.hpp"

#include <algorithm>
#include <array>
#include <limits>
#include <optional>
#include <string_view>

namespace oly::world {
namespace {

using Bytes = std::vector<std::byte>;

constexpr std::array<std::byte, 4> frame_magic{
    std::byte{'O'}, std::byte{'L'}, std::byte{'Y'}, std::byte{'W'}};
constexpr std::uint8_t record_event = 1;
constexpr std::uint8_t record_effect = 2;

Error invalid_frame() { return err("world.codec_invalid"); }

void append_u8(Bytes& out, std::uint8_t value) {
    out.push_back(static_cast<std::byte>(value));
}

void append_u16(Bytes& out, std::uint16_t value) {
    out.push_back(static_cast<std::byte>((value >> 8) & 0xffu));
    out.push_back(static_cast<std::byte>(value & 0xffu));
}

void append_u32(Bytes& out, std::uint32_t value) {
    for (int shift = 24; shift >= 0; shift -= 8) {
        out.push_back(static_cast<std::byte>((value >> shift) & 0xffu));
    }
}

void append_u64(Bytes& out, std::uint64_t value) {
    for (int shift = 56; shift >= 0; shift -= 8) {
        out.push_back(static_cast<std::byte>((value >> shift) & 0xffu));
    }
}

void append_raw(Bytes& out, std::span<const std::byte> bytes) {
    out.insert(out.end(), bytes.begin(), bytes.end());
}

template <std::size_t N>
void append_array(Bytes& out, const std::array<std::byte, N>& bytes) {
    append_raw(out, bytes);
}

template <typename Tag>
void append_id(Bytes& out, const UlidId<Tag>& id) {
    append_array(out, id.bytes());
}

void append_text(Bytes& out, std::string_view text) {
    append_u16(out, static_cast<std::uint16_t>(text.size()));
    append_raw(out, std::as_bytes(std::span{text.data(), text.size()}));
}

void append_optional_time(Bytes& out, std::optional<cell::UnixMillis> value) {
    if (!value) {
        append_u8(out, 0);
        return;
    }
    append_u8(out, 1);
    append_u64(out, static_cast<std::uint64_t>(value->value));
}

template <typename Tag>
void append_optional_id(Bytes& out, const std::optional<UlidId<Tag>>& value) {
    if (!value) {
        append_u8(out, 0);
        return;
    }
    append_u8(out, 1);
    append_id(out, *value);
}

void append_role_policy(Bytes& out, const RolePolicy& role) {
    append_text(out, role.name);
    append_u32(out, role.revision);
    append_u64(out, role.permissions);
    append_u8(out, role.max_delegation_depth);
}

void append_grant(Bytes& out, const Grant& grant) {
    append_id(out, grant.id);
    append_id(out, grant.principal);
    append_text(out, grant.role_name);
    append_u32(out, grant.role_revision);
    append_u64(out, grant.extra_permissions);
    append_optional_id(out, grant.parent_grant_id);
    append_u8(out, grant.delegation_depth);
    append_u8(out, grant.remaining_delegation);
    append_id(out, grant.granted_by);
    append_u64(out, static_cast<std::uint64_t>(grant.issued_at.value));
    append_optional_time(out, grant.expires_at);
    append_optional_time(out, grant.revoked_at);
}

struct Reader {
    std::span<const std::byte> data;
    std::size_t pos{};

    std::size_t remaining() const noexcept { return data.size() - pos; }
    bool need(std::size_t count) const noexcept { return count <= remaining(); }

    bool read_u8(std::uint8_t& out) noexcept {
        if (!need(1)) return false;
        out = std::to_integer<std::uint8_t>(data[pos]);
        ++pos;
        return true;
    }

    bool read_u16(std::uint16_t& out) noexcept {
        if (!need(2)) return false;
        out = static_cast<std::uint16_t>(
            (static_cast<unsigned>(std::to_integer<std::uint8_t>(data[pos])) << 8) |
            static_cast<unsigned>(std::to_integer<std::uint8_t>(data[pos + 1])));
        pos += 2;
        return true;
    }

    bool read_u32(std::uint32_t& out) noexcept {
        if (!need(4)) return false;
        std::uint32_t value = 0;
        for (std::size_t i = 0; i < 4; ++i) {
            value = (value << 8) | std::to_integer<std::uint8_t>(data[pos + i]);
        }
        pos += 4;
        out = value;
        return true;
    }

    bool read_u64(std::uint64_t& out) noexcept {
        if (!need(8)) return false;
        std::uint64_t value = 0;
        for (std::size_t i = 0; i < 8; ++i) {
            value = (value << 8) | std::to_integer<std::uint64_t>(data[pos + i]);
        }
        pos += 8;
        out = value;
        return true;
    }

    bool read_bytes(std::span<std::byte> out) noexcept {
        if (!need(out.size())) return false;
        std::copy_n(data.begin() + static_cast<std::ptrdiff_t>(pos), out.size(), out.begin());
        pos += out.size();
        return true;
    }

    bool read_digest(ContentId& out) noexcept { return read_bytes(out.bytes); }

    template <typename Tag>
    bool read_id(UlidId<Tag>& out) noexcept {
        Ulid::Bytes bytes{};
        if (!read_bytes(bytes)) return false;
        out = UlidId<Tag>::from_bytes(bytes);
        return true;
    }

    bool read_text(std::string& out, std::size_t max_length) {
        std::uint16_t length = 0;
        if (!read_u16(length)) return false;
        if (length > max_length || !need(length)) return false;
        out.assign(reinterpret_cast<const char*>(data.data() + pos), length);
        pos += length;
        return true;
    }

    bool read_time(cell::UnixMillis& out) noexcept {
        std::uint64_t raw = 0;
        if (!read_u64(raw)) return false;
        // Event timestamps are non-negative; values above INT64_MAX are out of bounds.
        if (raw > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
            return false;
        }
        out = cell::UnixMillis{static_cast<std::int64_t>(raw)};
        return true;
    }

    bool read_optional_time(std::optional<cell::UnixMillis>& out) noexcept {
        std::uint8_t present = 0;
        if (!read_u8(present)) return false;
        if (present > 1) return false;
        if (present == 0) {
            out.reset();
            return true;
        }
        cell::UnixMillis value;
        if (!read_time(value)) return false;
        out = value;
        return true;
    }

    template <typename Tag>
    bool read_optional_id(std::optional<UlidId<Tag>>& out) noexcept {
        std::uint8_t present = 0;
        if (!read_u8(present)) return false;
        if (present > 1) return false;
        if (present == 0) {
            out.reset();
            return true;
        }
        UlidId<Tag> id;
        if (!read_id(id) || id.is_nil()) return false;
        out = id;
        return true;
    }
};

bool valid_lifecycle(cell::Lifecycle lifecycle, std::uint8_t& tag) noexcept {
    switch (lifecycle) {
    case cell::Lifecycle::active: tag = 0; return true;
    case cell::Lifecycle::frozen: tag = 1; return true;
    case cell::Lifecycle::archived: tag = 2; return true;
    }
    return false;
}

std::optional<cell::Lifecycle> lifecycle_from_tag(std::uint8_t tag) noexcept {
    switch (tag) {
    case 0: return cell::Lifecycle::active;
    case 1: return cell::Lifecycle::frozen;
    case 2: return cell::Lifecycle::archived;
    default: return std::nullopt;
    }
}

bool valid_scene_capacity_value(std::uint32_t capacity) noexcept {
    return capacity >= scene::min_scene_capacity && capacity <= scene::max_scene_capacity;
}

bool is_scene_event_kind(WorldEventKind kind) noexcept {
    switch (kind) {
    case WorldEventKind::scene_created:
    case WorldEventKind::scene_updated:
    case WorldEventKind::scene_lifecycle_changed:
    case WorldEventKind::scene_visitor_granted:
    case WorldEventKind::scene_visitor_revoked:
        return true;
    default:
        return false;
    }
}

bool is_scene_effect_kind(WorldEffectKind kind) noexcept {
    switch (kind) {
    case WorldEffectKind::scene_created:
    case WorldEffectKind::scene_updated:
    case WorldEffectKind::scene_lifecycle_changed:
    case WorldEffectKind::scene_visitor_granted:
    case WorldEffectKind::scene_visitor_revoked:
        return true;
    default:
        return false;
    }
}

bool valid_event_kind(WorldEventKind kind) noexcept {
    switch (kind) {
    case WorldEventKind::world_created:
    case WorldEventKind::lifecycle_changed:
    case WorldEventKind::role_published:
    case WorldEventKind::grant_issued:
    case WorldEventKind::grant_revoked:
    case WorldEventKind::owner_added:
    case WorldEventKind::owner_removed:
    case WorldEventKind::scene_created:
    case WorldEventKind::scene_updated:
    case WorldEventKind::scene_lifecycle_changed:
    case WorldEventKind::scene_visitor_granted:
    case WorldEventKind::scene_visitor_revoked:
        return true;
    }
    return false;
}

bool valid_effect_kind(WorldEffectKind kind) noexcept {
    switch (kind) {
    case WorldEffectKind::none:
    case WorldEffectKind::role_published:
    case WorldEffectKind::grant_issued:
    case WorldEffectKind::grant_revoked:
    case WorldEffectKind::owner_added:
    case WorldEffectKind::owner_removed:
    case WorldEffectKind::lifecycle_changed:
    case WorldEffectKind::scene_created:
    case WorldEffectKind::scene_updated:
    case WorldEffectKind::scene_lifecycle_changed:
    case WorldEffectKind::scene_visitor_granted:
    case WorldEffectKind::scene_visitor_revoked:
        return true;
    }
    return false;
}

bool valid_scene_event_fields(const WorldEvent& event) {
    if (event.actor.is_nil() || event.at.value < 0) return false;
    switch (event.kind) {
    case WorldEventKind::scene_created:
    case WorldEventKind::scene_updated:
        return !event.scene_id.is_nil() && scene::valid_scene_title(event.scene_title) &&
               valid_scene_capacity_value(event.scene_capacity) && event.scene_revision >= 1;
    case WorldEventKind::scene_lifecycle_changed: {
        std::uint8_t from = 0;
        std::uint8_t to = 0;
        return !event.scene_id.is_nil() &&
               valid_lifecycle(event.from_lifecycle, from) &&
               valid_lifecycle(event.to_lifecycle, to) &&
               legal_world_lifecycle_transition(event.from_lifecycle, event.to_lifecycle);
    }
    case WorldEventKind::scene_visitor_granted:
        return !event.scene_grant_id.is_nil() && !event.scene_id.is_nil() &&
               !event.principal.is_nil() &&
               scene::valid_scene_permission_mask(event.scene_permissions) &&
               (!event.scene_expires_at || event.scene_expires_at->value >= 0);
    case WorldEventKind::scene_visitor_revoked:
        return !event.scene_grant_id.is_nil() && !event.scene_id.is_nil();
    default:
        return false;
    }
}

bool valid_scene_effect_fields(const WorldCommandEffect& effect) {
    if (effect.scene_id.is_nil()) return false;
    if (effect.scene_title.size() > scene::max_scene_title_bytes) return false;
    if (!effect.scene_title.empty() && !scene::valid_scene_title(effect.scene_title)) {
        return false;
    }
    if (effect.scene_capacity != 0 && !valid_scene_capacity_value(effect.scene_capacity)) {
        return false;
    }
    if (!scene::is_known_scene_permission_mask(effect.scene_permissions)) return false;
    if (effect.scene_expires_at && effect.scene_expires_at->value < 0) return false;
    switch (effect.kind) {
    case WorldEffectKind::scene_created:
    case WorldEffectKind::scene_updated:
        return scene::valid_scene_title(effect.scene_title) &&
               valid_scene_capacity_value(effect.scene_capacity) &&
               effect.scene_revision >= 1;
    case WorldEffectKind::scene_lifecycle_changed:
        return true;
    case WorldEffectKind::scene_visitor_granted:
        return !effect.scene_grant_id.is_nil() &&
               scene::valid_scene_permission_mask(effect.scene_permissions);
    case WorldEffectKind::scene_visitor_revoked:
        return !effect.scene_grant_id.is_nil();
    default:
        return false;
    }
}

bool valid_grant(const Grant& grant) {
    if (grant.id.is_nil() || grant.principal.is_nil() || grant.granted_by.is_nil()) return false;
    if (!valid_role_name(grant.role_name)) return false;
    if (grant.role_revision == 0) return false;
    if (!is_known_world_permission_mask(grant.extra_permissions)) return false;
    if (grant.delegation_depth > max_world_delegation_depth ||
        grant.remaining_delegation > max_world_delegation_depth) {
        return false;
    }
    if (grant.parent_grant_id) {
        if (grant.parent_grant_id->is_nil() || grant.delegation_depth == 0) return false;
    } else if (grant.delegation_depth != 0) {
        return false;
    }
    if (grant.issued_at.value < 0) return false;
    if (grant.expires_at &&
        (grant.expires_at->value <= grant.issued_at.value)) return false;
    if (grant.revoked_at && grant.revoked_at->value < grant.issued_at.value) return false;
    return true;
}

bool read_role_policy(Reader& reader, RolePolicy& role) {
    if (!reader.read_text(role.name, max_role_name_length)) return false;
    if (!reader.read_u32(role.revision)) return false;
    if (!reader.read_u64(role.permissions)) return false;
    if (!reader.read_u8(role.max_delegation_depth)) return false;
    return true;
}

bool read_grant(Reader& reader, Grant& grant) {
    if (!reader.read_id(grant.id)) return false;
    if (!reader.read_id(grant.principal)) return false;
    if (!reader.read_text(grant.role_name, max_role_name_length)) return false;
    if (!reader.read_u32(grant.role_revision)) return false;
    if (!reader.read_u64(grant.extra_permissions)) return false;
    if (!reader.read_optional_id(grant.parent_grant_id)) return false;
    if (!reader.read_u8(grant.delegation_depth)) return false;
    if (!reader.read_u8(grant.remaining_delegation)) return false;
    if (!reader.read_id(grant.granted_by)) return false;
    if (!reader.read_time(grant.issued_at)) return false;
    if (!reader.read_optional_time(grant.expires_at)) return false;
    if (!reader.read_optional_time(grant.revoked_at)) return false;
    return true;
}

Result<std::vector<std::byte>> wrap_frame(std::uint32_t version, std::uint8_t record,
                                          const Bytes& body, std::size_t max_bytes) {
    Bytes out;
    out.reserve(4 + 4 + 1 + body.size());
    append_raw(out, frame_magic);
    append_u32(out, version);
    append_u8(out, record);
    append_raw(out, body);
    if (out.size() > max_bytes) return unexpected(invalid_frame());
    return out;
}

bool read_frame_header(Reader& reader, std::uint32_t& version, std::uint8_t& record) {
    std::array<std::byte, 4> magic{};
    if (!reader.read_bytes(magic) || magic != frame_magic) return false;
    if (!reader.read_u32(version)) return false;
    if (!reader.read_u8(record)) return false;
    return true;
}

} // namespace

Result<std::vector<std::byte>> encode_world_event(const WorldEvent& event) {
    if (!valid_event_kind(event.kind)) return unexpected(invalid_frame());

    Bytes body;
    body.push_back(static_cast<std::byte>(static_cast<std::uint8_t>(event.kind)));
    switch (event.kind) {
    case WorldEventKind::world_created: {
        if (event.canon_schema == 0 || event.canon_digest.is_nil() ||
            event.actor.is_nil() || event.at.value < 0) {
            return unexpected(invalid_frame());
        }
        append_u32(body, event.canon_schema);
        append_array(body, event.canon_digest.bytes);
        append_id(body, event.actor);
        append_u64(body, static_cast<std::uint64_t>(event.at.value));
        break;
    }
    case WorldEventKind::lifecycle_changed: {
        std::uint8_t from = 0;
        std::uint8_t to = 0;
        if (!valid_lifecycle(event.from_lifecycle, from) ||
            !valid_lifecycle(event.to_lifecycle, to) ||
            !legal_world_lifecycle_transition(event.from_lifecycle, event.to_lifecycle)) {
            return unexpected(invalid_frame());
        }
        append_u8(body, from);
        append_u8(body, to);
        break;
    }
    case WorldEventKind::role_published: {
        if (auto valid = validate_role_policy(event.role); !valid) {
            return unexpected(invalid_frame());
        }
        if (event.actor.is_nil() || event.at.value < 0) return unexpected(invalid_frame());
        append_role_policy(body, event.role);
        append_id(body, event.actor);
        append_u64(body, static_cast<std::uint64_t>(event.at.value));
        break;
    }
    case WorldEventKind::grant_issued: {
        if (!valid_grant(event.grant)) return unexpected(invalid_frame());
        if (event.actor.is_nil() || event.at.value < 0) return unexpected(invalid_frame());
        append_grant(body, event.grant);
        append_id(body, event.actor);
        append_u64(body, static_cast<std::uint64_t>(event.at.value));
        break;
    }
    case WorldEventKind::grant_revoked: {
        if (event.grant_id.is_nil() || event.actor.is_nil() || event.at.value < 0) {
            return unexpected(invalid_frame());
        }
        append_id(body, event.grant_id);
        append_id(body, event.actor);
        append_u64(body, static_cast<std::uint64_t>(event.at.value));
        append_u32(body, event.cascaded_revocations);
        break;
    }
    case WorldEventKind::owner_added:
    case WorldEventKind::owner_removed: {
        if (event.principal.is_nil() || event.actor.is_nil() || event.at.value < 0) {
            return unexpected(invalid_frame());
        }
        append_id(body, event.principal);
        append_id(body, event.actor);
        append_u64(body, static_cast<std::uint64_t>(event.at.value));
        break;
    }
    case WorldEventKind::scene_created:
    case WorldEventKind::scene_updated: {
        if (!valid_scene_event_fields(event)) return unexpected(invalid_frame());
        append_id(body, event.scene_id);
        append_text(body, event.scene_title);
        append_u32(body, event.scene_capacity);
        append_u64(body, event.scene_revision);
        append_id(body, event.actor);
        append_u64(body, static_cast<std::uint64_t>(event.at.value));
        break;
    }
    case WorldEventKind::scene_lifecycle_changed: {
        std::uint8_t from = 0;
        std::uint8_t to = 0;
        if (!valid_lifecycle(event.from_lifecycle, from) ||
            !valid_lifecycle(event.to_lifecycle, to) ||
            !valid_scene_event_fields(event)) {
            return unexpected(invalid_frame());
        }
        append_id(body, event.scene_id);
        append_u8(body, from);
        append_u8(body, to);
        append_id(body, event.actor);
        append_u64(body, static_cast<std::uint64_t>(event.at.value));
        break;
    }
    case WorldEventKind::scene_visitor_granted: {
        if (!valid_scene_event_fields(event)) return unexpected(invalid_frame());
        append_id(body, event.scene_grant_id);
        append_id(body, event.scene_id);
        append_id(body, event.principal);
        append_u64(body, event.scene_permissions);
        append_optional_time(body, event.scene_expires_at);
        append_id(body, event.actor);
        append_u64(body, static_cast<std::uint64_t>(event.at.value));
        break;
    }
    case WorldEventKind::scene_visitor_revoked: {
        if (!valid_scene_event_fields(event)) return unexpected(invalid_frame());
        append_id(body, event.scene_grant_id);
        append_id(body, event.scene_id);
        append_id(body, event.actor);
        append_u64(body, static_cast<std::uint64_t>(event.at.value));
        break;
    }
    }
    const auto version = is_scene_event_kind(event.kind)
                             ? world_scene_event_codec_version
                             : world_event_codec_version;
    return wrap_frame(version, record_event, body, max_world_event_payload_bytes);
}

Result<WorldEvent> decode_world_event(std::span<const std::byte> payload) {
    if (payload.size() > max_world_event_payload_bytes) return unexpected(invalid_frame());
    Reader reader{payload};
    std::uint32_t version = 0;
    std::uint8_t record = 0;
    if (!read_frame_header(reader, version, record) || record != record_event) {
        return unexpected(invalid_frame());
    }
    std::uint8_t raw_kind = 0;
    if (!reader.read_u8(raw_kind)) return unexpected(invalid_frame());
    const auto kind = static_cast<WorldEventKind>(raw_kind);
    if (!valid_event_kind(kind)) return unexpected(invalid_frame());
    if (version != (is_scene_event_kind(kind) ? world_scene_event_codec_version
                                              : world_event_codec_version)) {
        return unexpected(invalid_frame());
    }

    WorldEvent event;
    event.kind = kind;
    switch (kind) {
    case WorldEventKind::world_created: {
        if (!reader.read_u32(event.canon_schema) || !reader.read_digest(event.canon_digest) ||
            !reader.read_id(event.actor) || !reader.read_time(event.at)) {
            return unexpected(invalid_frame());
        }
        if (event.canon_schema == 0 || event.canon_digest.is_nil() || event.actor.is_nil()) {
            return unexpected(invalid_frame());
        }
        break;
    }
    case WorldEventKind::lifecycle_changed: {
        std::uint8_t from = 0;
        std::uint8_t to = 0;
        if (!reader.read_u8(from) || !reader.read_u8(to)) return unexpected(invalid_frame());
        const auto from_lifecycle = lifecycle_from_tag(from);
        const auto to_lifecycle = lifecycle_from_tag(to);
        if (!from_lifecycle || !to_lifecycle ||
            !legal_world_lifecycle_transition(*from_lifecycle, *to_lifecycle)) {
            return unexpected(invalid_frame());
        }
        event.from_lifecycle = *from_lifecycle;
        event.to_lifecycle = *to_lifecycle;
        break;
    }
    case WorldEventKind::role_published: {
        if (!read_role_policy(reader, event.role) || !reader.read_id(event.actor) ||
            !reader.read_time(event.at)) {
            return unexpected(invalid_frame());
        }
        if (!validate_role_policy(event.role) || event.actor.is_nil()) {
            return unexpected(invalid_frame());
        }
        break;
    }
    case WorldEventKind::grant_issued: {
        if (!read_grant(reader, event.grant) || !reader.read_id(event.actor) ||
            !reader.read_time(event.at)) {
            return unexpected(invalid_frame());
        }
        if (!valid_grant(event.grant) || event.actor.is_nil()) {
            return unexpected(invalid_frame());
        }
        break;
    }
    case WorldEventKind::grant_revoked: {
        if (!reader.read_id(event.grant_id) || !reader.read_id(event.actor) ||
            !reader.read_time(event.at) || !reader.read_u32(event.cascaded_revocations)) {
            return unexpected(invalid_frame());
        }
        if (event.grant_id.is_nil() || event.actor.is_nil()) return unexpected(invalid_frame());
        break;
    }
    case WorldEventKind::owner_added:
    case WorldEventKind::owner_removed: {
        if (!reader.read_id(event.principal) || !reader.read_id(event.actor) ||
            !reader.read_time(event.at)) {
            return unexpected(invalid_frame());
        }
        if (event.principal.is_nil() || event.actor.is_nil()) {
            return unexpected(invalid_frame());
        }
        break;
    }
    case WorldEventKind::scene_created:
    case WorldEventKind::scene_updated: {
        if (!reader.read_id(event.scene_id) ||
            !reader.read_text(event.scene_title, scene::max_scene_title_bytes) ||
            !reader.read_u32(event.scene_capacity) ||
            !reader.read_u64(event.scene_revision) || !reader.read_id(event.actor) ||
            !reader.read_time(event.at)) {
            return unexpected(invalid_frame());
        }
        if (!valid_scene_event_fields(event)) return unexpected(invalid_frame());
        break;
    }
    case WorldEventKind::scene_lifecycle_changed: {
        std::uint8_t from = 0;
        std::uint8_t to = 0;
        if (!reader.read_id(event.scene_id) || !reader.read_u8(from) ||
            !reader.read_u8(to) || !reader.read_id(event.actor) ||
            !reader.read_time(event.at)) {
            return unexpected(invalid_frame());
        }
        const auto from_lifecycle = lifecycle_from_tag(from);
        const auto to_lifecycle = lifecycle_from_tag(to);
        if (!from_lifecycle || !to_lifecycle) return unexpected(invalid_frame());
        event.from_lifecycle = *from_lifecycle;
        event.to_lifecycle = *to_lifecycle;
        if (!valid_scene_event_fields(event)) return unexpected(invalid_frame());
        break;
    }
    case WorldEventKind::scene_visitor_granted: {
        if (!reader.read_id(event.scene_grant_id) || !reader.read_id(event.scene_id) ||
            !reader.read_id(event.principal) || !reader.read_u64(event.scene_permissions) ||
            !reader.read_optional_time(event.scene_expires_at) ||
            !reader.read_id(event.actor) || !reader.read_time(event.at)) {
            return unexpected(invalid_frame());
        }
        if (!valid_scene_event_fields(event)) return unexpected(invalid_frame());
        break;
    }
    case WorldEventKind::scene_visitor_revoked: {
        if (!reader.read_id(event.scene_grant_id) || !reader.read_id(event.scene_id) ||
            !reader.read_id(event.actor) || !reader.read_time(event.at)) {
            return unexpected(invalid_frame());
        }
        if (!valid_scene_event_fields(event)) return unexpected(invalid_frame());
        break;
    }
    }
    if (reader.remaining() != 0) return unexpected(invalid_frame());
    return event;
}

Result<std::vector<std::byte>> encode_world_command_effect(const WorldCommandEffect& effect) {
    if (!valid_effect_kind(effect.kind)) return unexpected(invalid_frame());
    if (effect.role_name.size() > max_role_name_length) return unexpected(invalid_frame());
    if (!effect.role_name.empty() && !valid_role_name(effect.role_name)) {
        return unexpected(invalid_frame());
    }
    if (effect.delegation_depth > max_world_delegation_depth ||
        effect.remaining_delegation > max_world_delegation_depth) {
        return unexpected(invalid_frame());
    }
    std::uint8_t lifecycle = 0;
    if (!valid_lifecycle(effect.lifecycle, lifecycle)) return unexpected(invalid_frame());
    if (effect.parent_grant_id && effect.parent_grant_id->is_nil()) {
        return unexpected(invalid_frame());
    }
    const bool scene_kind = is_scene_effect_kind(effect.kind);
    if (scene_kind && !valid_scene_effect_fields(effect)) {
        return unexpected(invalid_frame());
    }
    switch (effect.kind) {
    case WorldEffectKind::role_published:
        if (effect.role_revision == 0 || effect.role_name.empty()) {
            return unexpected(invalid_frame());
        }
        break;
    case WorldEffectKind::grant_issued:
    case WorldEffectKind::grant_revoked:
        if (effect.grant_id.is_nil()) return unexpected(invalid_frame());
        break;
    case WorldEffectKind::none:
    case WorldEffectKind::owner_added:
    case WorldEffectKind::owner_removed:
    case WorldEffectKind::lifecycle_changed:
    case WorldEffectKind::scene_created:
    case WorldEffectKind::scene_updated:
    case WorldEffectKind::scene_lifecycle_changed:
    case WorldEffectKind::scene_visitor_granted:
    case WorldEffectKind::scene_visitor_revoked:
        break;
    }

    Bytes body;
    body.push_back(static_cast<std::byte>(static_cast<std::uint8_t>(effect.kind)));
    append_u32(body, effect.role_revision);
    append_text(body, effect.role_name);
    append_id(body, effect.grant_id);
    append_optional_id(body, effect.parent_grant_id);
    append_u8(body, effect.delegation_depth);
    append_u8(body, effect.remaining_delegation);
    append_u32(body, effect.cascaded_revocations);
    append_u8(body, lifecycle);
    if (scene_kind) {
        append_id(body, effect.scene_id);
        append_id(body, effect.scene_grant_id);
        append_text(body, effect.scene_title);
        append_u32(body, effect.scene_capacity);
        append_u64(body, effect.scene_revision);
        append_u64(body, effect.scene_permissions);
        append_optional_time(body, effect.scene_expires_at);
    }
    const auto version = scene_kind ? world_scene_effect_codec_version
                                    : world_effect_codec_version;
    return wrap_frame(version, record_effect, body, max_world_effect_payload_bytes);
}

Result<WorldCommandEffect> decode_world_command_effect(std::span<const std::byte> payload) {
    if (payload.size() > max_world_effect_payload_bytes) return unexpected(invalid_frame());
    Reader reader{payload};
    std::uint32_t version = 0;
    std::uint8_t record = 0;
    if (!read_frame_header(reader, version, record) || record != record_effect) {
        return unexpected(invalid_frame());
    }
    std::uint8_t raw_kind = 0;
    if (!reader.read_u8(raw_kind)) return unexpected(invalid_frame());
    const auto kind = static_cast<WorldEffectKind>(raw_kind);
    if (!valid_effect_kind(kind)) return unexpected(invalid_frame());
    const bool scene_kind = is_scene_effect_kind(kind);
    if (version != (scene_kind ? world_scene_effect_codec_version
                               : world_effect_codec_version)) {
        return unexpected(invalid_frame());
    }

    WorldCommandEffect effect;
    effect.kind = kind;
    std::uint8_t lifecycle_raw = 0;
    if (!reader.read_u32(effect.role_revision) ||
        !reader.read_text(effect.role_name, max_role_name_length) ||
        !reader.read_id(effect.grant_id) ||
        !reader.read_optional_id(effect.parent_grant_id) ||
        !reader.read_u8(effect.delegation_depth) ||
        !reader.read_u8(effect.remaining_delegation) ||
        !reader.read_u32(effect.cascaded_revocations) ||
        !reader.read_u8(lifecycle_raw)) {
        return unexpected(invalid_frame());
    }
    if (scene_kind) {
        if (!reader.read_id(effect.scene_id) ||
            !reader.read_id(effect.scene_grant_id) ||
            !reader.read_text(effect.scene_title, scene::max_scene_title_bytes) ||
            !reader.read_u32(effect.scene_capacity) ||
            !reader.read_u64(effect.scene_revision) ||
            !reader.read_u64(effect.scene_permissions) ||
            !reader.read_optional_time(effect.scene_expires_at)) {
            return unexpected(invalid_frame());
        }
    }
    if (reader.remaining() != 0) return unexpected(invalid_frame());
    const auto lifecycle = lifecycle_from_tag(lifecycle_raw);
    if (!lifecycle) return unexpected(invalid_frame());
    effect.lifecycle = *lifecycle;
    if (!effect.role_name.empty() && !valid_role_name(effect.role_name)) {
        return unexpected(invalid_frame());
    }
    if (effect.delegation_depth > max_world_delegation_depth ||
        effect.remaining_delegation > max_world_delegation_depth) {
        return unexpected(invalid_frame());
    }
    switch (kind) {
    case WorldEffectKind::role_published:
        if (effect.role_revision == 0 || !valid_role_name(effect.role_name)) {
            return unexpected(invalid_frame());
        }
        break;
    case WorldEffectKind::grant_issued:
    case WorldEffectKind::grant_revoked:
        if (effect.grant_id.is_nil()) return unexpected(invalid_frame());
        break;
    case WorldEffectKind::none:
    case WorldEffectKind::owner_added:
    case WorldEffectKind::owner_removed:
    case WorldEffectKind::lifecycle_changed:
    case WorldEffectKind::scene_created:
    case WorldEffectKind::scene_updated:
    case WorldEffectKind::scene_lifecycle_changed:
    case WorldEffectKind::scene_visitor_granted:
    case WorldEffectKind::scene_visitor_revoked:
        break;
    }
    if (scene_kind && !valid_scene_effect_fields(effect)) {
        return unexpected(invalid_frame());
    }
    return effect;
}

} // namespace oly::world
