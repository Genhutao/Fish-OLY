#include <oly/world/codec.hpp>
#include <oly/world/world.hpp>

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

using namespace oly;
using namespace oly::world;

namespace {

template <typename Id>
Id make_id(std::uint32_t n) {
    Ulid::Bytes bytes{};
    for (std::size_t i = 0; i != 4; ++i) {
        bytes[15 - i] = static_cast<std::byte>(n & 0xffu);
        n >>= 8;
    }
    return Id::from_bytes(bytes);
}

cell::CommandKey command_key() {
    return {{make_id<cell::TenantId>(1), make_id<cell::StreamId>(2)},
            make_id<PrincipalId>(3), "world.role.publish", make_id<CommandId>(4)};
}

RolePolicy sample_role() {
    RolePolicy role;
    role.name = "member";
    role.revision = 2;
    role.permissions = perm_read_world | perm_manage_members;
    role.max_delegation_depth = 3;
    return role;
}

Grant sample_grant() {
    Grant grant;
    grant.id = make_id<GrantId>(20);
    grant.principal = make_id<PrincipalId>(21);
    grant.role_name = "member";
    grant.role_revision = 2;
    grant.extra_permissions = perm_create_scene;
    grant.parent_grant_id = make_id<GrantId>(19);
    grant.delegation_depth = 1;
    grant.remaining_delegation = 2;
    grant.granted_by = make_id<PrincipalId>(22);
    grant.issued_at = cell::UnixMillis{1000};
    grant.expires_at = cell::UnixMillis{5000};
    return grant;
}

ContentId sample_digest(unsigned char fill) {
    std::array<std::byte, 32> bytes{};
    bytes.fill(static_cast<std::byte>(fill));
    return ContentId::from_bytes(bytes);
}

WorldEvent created_event() {
    WorldEvent event;
    event.kind = WorldEventKind::world_created;
    event.canon_schema = 3;
    event.canon_digest = sample_digest(0x11);
    event.actor = make_id<PrincipalId>(29);
    event.at = cell::UnixMillis{999};
    return event;
}

WorldEvent lifecycle_event() {
    WorldEvent event;
    event.kind = WorldEventKind::lifecycle_changed;
    event.from_lifecycle = cell::Lifecycle::active;
    event.to_lifecycle = cell::Lifecycle::frozen;
    return event;
}

WorldEvent role_published_event() {
    WorldEvent event;
    event.kind = WorldEventKind::role_published;
    event.role = sample_role();
    event.actor = make_id<PrincipalId>(30);
    event.at = cell::UnixMillis{1000};
    return event;
}

WorldEvent grant_issued_event() {
    WorldEvent event;
    event.kind = WorldEventKind::grant_issued;
    event.grant = sample_grant();
    event.actor = make_id<PrincipalId>(31);
    event.at = cell::UnixMillis{1001};
    return event;
}

WorldEvent grant_revoked_event() {
    WorldEvent event;
    event.kind = WorldEventKind::grant_revoked;
    event.grant_id = make_id<GrantId>(40);
    event.actor = make_id<PrincipalId>(32);
    event.at = cell::UnixMillis{1002};
    event.cascaded_revocations = 4;
    return event;
}

WorldEvent owner_added_event() {
    WorldEvent event;
    event.kind = WorldEventKind::owner_added;
    event.principal = make_id<PrincipalId>(50);
    event.actor = make_id<PrincipalId>(33);
    event.at = cell::UnixMillis{1003};
    return event;
}

WorldEvent owner_removed_event() {
    WorldEvent event;
    event.kind = WorldEventKind::owner_removed;
    event.principal = make_id<PrincipalId>(51);
    event.actor = make_id<PrincipalId>(34);
    event.at = cell::UnixMillis{1004};
    return event;
}

std::vector<std::byte> encoded_event(const WorldEvent& event) {
    const auto encoded = encode_world_event(event);
    REQUIRE(encoded.has_value());
    return *encoded;
}

std::vector<std::byte> encoded_effect(const WorldCommandEffect& effect) {
    const auto encoded = encode_world_command_effect(effect);
    REQUIRE(encoded.has_value());
    return *encoded;
}

void expect_invalid_event(const std::vector<std::byte>& frame) {
    const auto result = decode_world_event(std::span<const std::byte>(frame));
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().code == "world.codec_invalid");
}

void expect_invalid_effect(const std::vector<std::byte>& frame) {
    const auto result = decode_world_command_effect(std::span<const std::byte>(frame));
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().code == "world.codec_invalid");
}

void set_byte(std::vector<std::byte>& frame, std::size_t index, unsigned value) {
    REQUIRE(index < frame.size());
    frame[index] = static_cast<std::byte>(value & 0xffu);
}

void zero_bytes(std::vector<std::byte>& frame, std::size_t index, std::size_t count) {
    REQUIRE(index + count <= frame.size());
    for (std::size_t i = 0; i < count; ++i) frame[index + i] = std::byte{0};
}

void check_event_roundtrip(const WorldEvent& event) {
    const auto frame = encoded_event(event);
    const auto decoded = decode_world_event(std::span<const std::byte>(frame));
    REQUIRE(decoded.has_value());
    CHECK(*decoded == event);
    CHECK(encoded_event(*decoded) == frame);
    for (std::size_t length = 0; length < frame.size(); ++length) {
        const auto truncated = decode_world_event(
            std::span<const std::byte>(frame.data(), length));
        REQUIRE_FALSE(truncated.has_value());
        CHECK(truncated.error().code == "world.codec_invalid");
    }
    auto trailing = frame;
    trailing.push_back(std::byte{0});
    expect_invalid_event(trailing);
}

void check_effect_roundtrip(const WorldCommandEffect& effect) {
    const auto frame = encoded_effect(effect);
    const auto decoded = decode_world_command_effect(std::span<const std::byte>(frame));
    REQUIRE(decoded.has_value());
    CHECK(*decoded == effect);
    CHECK(encoded_effect(*decoded) == frame);
    for (std::size_t length = 0; length < frame.size(); ++length) {
        const auto truncated = decode_world_command_effect(
            std::span<const std::byte>(frame.data(), length));
        REQUIRE_FALSE(truncated.has_value());
        CHECK(truncated.error().code == "world.codec_invalid");
    }
    auto trailing = frame;
    trailing.push_back(std::byte{0});
    expect_invalid_effect(trailing);
}

} // namespace

TEST_CASE("World permissions define independent bits and reject unknown bits",
          "[world][permissions]") {
    CHECK(perm_read_world == (1ull << 0));
    CHECK(perm_manage_members == (1ull << 8));
    CHECK(perm_manage_roles == (1ull << 9));
    CHECK(perm_manage_lifecycle == (1ull << 10));
    CHECK(perm_manage_owners == (1ull << 11));
    CHECK(perm_create_scene == (1ull << 12));
    CHECK(perm_enter_scene == (1ull << 13));
    CHECK(perm_director == (1ull << 14));
    CHECK(perm_moderate_scenes == (1ull << 15));
    CHECK(all_world_permissions == known_world_permissions);
    CHECK(all_world_permissions ==
          (perm_read_world | perm_manage_members | perm_manage_roles |
           perm_manage_lifecycle | perm_manage_owners | perm_create_scene |
           perm_enter_scene | perm_director | perm_moderate_scenes));
    CHECK(max_role_name_length == 64);
    CHECK(max_world_delegation_depth == 8);
    CHECK(max_world_canon_bytes == 4 * 1024 * 1024);

    REQUIRE(is_known_world_permission_mask(0));
    REQUIRE_FALSE(valid_world_permission_mask(0));
    REQUIRE(is_known_world_permission_mask(all_world_permissions));
    REQUIRE(valid_world_permission_mask(all_world_permissions));
    REQUIRE(valid_world_permission_mask(perm_manage_members));
    for (unsigned bit = 0; bit < 64; ++bit) {
        const PermissionMask mask = 1ull << bit;
        const bool known = bit == 0 || (bit >= 8 && bit <= 15);
        CHECK(is_known_world_permission_mask(mask) == known);
        CHECK(valid_world_permission_mask(mask) == known);
    }
    REQUIRE_FALSE(is_known_world_permission_mask(1ull << 1));
    REQUIRE_FALSE(is_known_world_permission_mask(1ull << 7));
    REQUIRE_FALSE(is_known_world_permission_mask(1ull << 16));
    REQUIRE_FALSE(is_known_world_permission_mask(1ull << 62));
    REQUIRE_FALSE(is_known_world_permission_mask(1ull << 63));
    REQUIRE_FALSE(is_known_world_permission_mask(all_world_permissions | (1ull << 63)));

    REQUIRE(has_world_permission(all_world_permissions, perm_manage_members));
    REQUIRE(has_world_permission(perm_read_world | perm_manage_members, perm_manage_members));
    REQUIRE_FALSE(has_world_permission(perm_read_world, perm_manage_members));
    REQUIRE_FALSE(has_world_permission(perm_read_world, perm_read_world | perm_enter_scene));
    REQUIRE(has_world_permission(perm_read_world, 0));
    CHECK(combine_grant_permissions(perm_read_world, perm_enter_scene) ==
          (perm_read_world | perm_enter_scene));
}

TEST_CASE("World role names and policies are bounded and reserve owner", "[world][role]") {
    REQUIRE(valid_role_name("a"));
    REQUIRE(valid_role_name("member"));
    REQUIRE(valid_role_name("role_1"));
    REQUIRE(valid_role_name("a.b-c_d9"));
    const std::string max_name(max_role_name_length, 'a');
    REQUIRE(valid_role_name(max_name));
    REQUIRE_FALSE(valid_role_name(""));
    REQUIRE_FALSE(valid_role_name("owner"));
    REQUIRE_FALSE(valid_role_name("Owner"));
    REQUIRE_FALSE(valid_role_name("OWNER"));
    REQUIRE_FALSE(valid_role_name("role owner"));
    REQUIRE_FALSE(valid_role_name("role/name"));
    REQUIRE_FALSE(valid_role_name("1role"));
    REQUIRE_FALSE(valid_role_name("_role"));
    REQUIRE_FALSE(valid_role_name("-role"));
    REQUIRE_FALSE(valid_role_name(".role"));
    REQUIRE_FALSE(valid_role_name("role name"));
    REQUIRE(valid_role_name_prefix("o"));
    REQUIRE(valid_role_name_prefix("own"));
    REQUIRE(valid_role_name_prefix("owner"));
    REQUIRE(valid_role_name_prefix("a.b-c_"));
    REQUIRE(valid_role_name_prefix(max_name));
    REQUIRE_FALSE(valid_role_name_prefix(""));
    REQUIRE_FALSE(valid_role_name_prefix("1a"));
    REQUIRE_FALSE(valid_role_name_prefix("_a"));
    REQUIRE_FALSE(valid_role_name_prefix("A"));
    REQUIRE_FALSE(valid_role_name_prefix("a b"));
    REQUIRE_FALSE(valid_role_name_prefix(std::string(max_role_name_length + 1, 'a')));
    REQUIRE_FALSE(valid_role_name("role\n"));
    REQUIRE_FALSE(valid_role_name(std::string{"role\0name", 9}));
    REQUIRE_FALSE(valid_role_name(std::string(max_role_name_length + 1, 'a')));

    auto role = sample_role();
    REQUIRE(validate_role_policy(role));
    role.name = "owner";
    auto result = validate_role_policy(role);
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().code == "world.invalid_role_name");
    role = sample_role();
    role.revision = 0;
    result = validate_role_policy(role);
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().code == "world.invalid_role_revision");
    role = sample_role();
    role.permissions = 0;
    result = validate_role_policy(role);
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().code == "world.invalid_role_permissions");
    role = sample_role();
    role.permissions = all_world_permissions | (1ull << 20);
    result = validate_role_policy(role);
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().code == "world.invalid_role_permissions");
    role = sample_role();
    role.permissions = 1ull << 63;
    result = validate_role_policy(role);
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().code == "world.invalid_role_permissions");
    role = sample_role();
    role.max_delegation_depth = static_cast<std::uint8_t>(max_world_delegation_depth + 1);
    result = validate_role_policy(role);
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().code == "world.invalid_role_delegation_depth");
    role = sample_role();
    role.max_delegation_depth = 0;
    REQUIRE(validate_role_policy(role));
    role.max_delegation_depth = max_world_delegation_depth;
    REQUIRE(validate_role_policy(role));
}

TEST_CASE("World lifecycle transition matrix matches active/frozen/archived rules",
          "[world][lifecycle]") {
    using cell::Lifecycle;
    REQUIRE(legal_world_lifecycle_transition(Lifecycle::active, Lifecycle::active));
    REQUIRE(legal_world_lifecycle_transition(Lifecycle::active, Lifecycle::frozen));
    REQUIRE(legal_world_lifecycle_transition(Lifecycle::active, Lifecycle::archived));
    REQUIRE(legal_world_lifecycle_transition(Lifecycle::frozen, Lifecycle::active));
    REQUIRE(legal_world_lifecycle_transition(Lifecycle::frozen, Lifecycle::frozen));
    REQUIRE(legal_world_lifecycle_transition(Lifecycle::frozen, Lifecycle::archived));
    REQUIRE_FALSE(legal_world_lifecycle_transition(Lifecycle::archived, Lifecycle::active));
    REQUIRE_FALSE(legal_world_lifecycle_transition(Lifecycle::archived, Lifecycle::frozen));
    REQUIRE(legal_world_lifecycle_transition(Lifecycle::archived, Lifecycle::archived));
}

TEST_CASE("World grant ids are deterministic and scope-sensitive", "[world][grant]") {
    const auto base_key = command_key();
    auto base = grant_id_for(base_key);
    REQUIRE(base.has_value());
    REQUIRE_FALSE(base->is_nil());
    const auto repeated = grant_id_for(base_key);
    REQUIRE(repeated.has_value());
    CHECK(*repeated == *base);

    auto changed = base_key;
    changed.principal = make_id<PrincipalId>(9);
    auto other = grant_id_for(changed);
    REQUIRE(other.has_value());
    CHECK(*other != *base);

    changed = base_key;
    changed.action = "world.role.publish2";
    other = grant_id_for(changed);
    REQUIRE(other.has_value());
    CHECK(*other != *base);

    changed = base_key;
    changed.command = make_id<CommandId>(9);
    other = grant_id_for(changed);
    REQUIRE(other.has_value());
    CHECK(*other != *base);

    changed = base_key;
    changed.resource.tenant = make_id<cell::TenantId>(9);
    other = grant_id_for(changed);
    REQUIRE(other.has_value());
    CHECK(*other != *base);

    changed = base_key;
    changed.resource.stream = make_id<cell::StreamId>(9);
    other = grant_id_for(changed);
    REQUIRE(other.has_value());
    CHECK(*other != *base);

    // Length framing prevents boundary ambiguity between variable fields.
    auto first_key = base_key;
    first_key.action = "ab";
    auto second_key = base_key;
    second_key.action = "a";
    const auto first_id = grant_id_for(first_key);
    const auto second_id = grant_id_for(second_key);
    REQUIRE(first_id.has_value());
    REQUIRE(second_id.has_value());
    CHECK(*first_id != *second_id);

    const auto world = make_id<WorldId>(7);
    const auto stream = world_stream_id(world);
    CHECK(stream.bytes() == world.bytes());
    CHECK(world_id_from_stream(stream) == world);
}

TEST_CASE("World authorizing grant selection is deterministic and bounded",
          "[world][grant][selection]") {
    const auto now = cell::UnixMillis{1000};
    const PermissionMask need = perm_manage_members | perm_enter_scene;

    const auto candidate = [](std::uint32_t n, PermissionMask permissions,
                              std::uint8_t remaining,
                              std::optional<cell::UnixMillis> expires) {
        GrantCandidate grant;
        grant.id = make_id<GrantId>(n);
        grant.effective_permissions = permissions;
        grant.delegation_depth = 1;
        grant.remaining_delegation = remaining;
        grant.expires_at = expires;
        return grant;
    };

    const std::vector<GrantCandidate> candidates{
        candidate(30, need, 2, cell::UnixMillis{2000}),
        candidate(10, need, 2, cell::UnixMillis{2000}),
        candidate(40, all_world_permissions, 5, std::nullopt),
        candidate(5, all_world_permissions, 9, cell::UnixMillis{1000}), // expires == now
        candidate(6, all_world_permissions, 0, std::nullopt),          // no remaining depth
        candidate(7, perm_manage_members, 9, std::nullopt),            // subset check fails
    };
    auto chosen = choose_authorizing_grant(candidates, need, now);
    REQUIRE(chosen.has_value());
    CHECK(chosen->id == make_id<GrantId>(40));
    CHECK(chosen->remaining_delegation == 5);
    CHECK(chosen->delegation_depth == 1);
    CHECK_FALSE(chosen->expires_at.has_value());

    // Input order does not affect the selected parent.
    std::vector<GrantCandidate> reversed(candidates.rbegin(), candidates.rend());
    auto same = choose_authorizing_grant(reversed, need, now);
    REQUIRE(same.has_value());
    CHECK(*same == *chosen);

    // Tie on remaining depth selects the smallest grant id bytes.
    auto larger_id = candidate(30, need, 2, cell::UnixMillis{2000});
    larger_id.delegation_depth = 2;
    auto smaller_id = candidate(10, need, 2, cell::UnixMillis{2000});
    smaller_id.delegation_depth = 1;
    const std::vector<GrantCandidate> tied{larger_id, smaller_id};
    auto tie = choose_authorizing_grant(tied, need, now);
    REQUIRE(tie.has_value());
    CHECK(tie->id == make_id<GrantId>(10));
    CHECK(tie->delegation_depth == 1);
    CHECK(tie->remaining_delegation == 2);
    REQUIRE(tie->expires_at.has_value());
    CHECK(tie->expires_at->value == 2000);

    // Expiry is exclusive at now; one millisecond later is still valid.
    const std::vector<GrantCandidate> expires_now{candidate(1, need, 3, now)};
    auto expired = choose_authorizing_grant(expires_now, need, now);
    REQUIRE_FALSE(expired.has_value());
    CHECK(expired.error().code == "world.no_delegation_authority");
    const std::vector<GrantCandidate> expires_next{
        candidate(1, need, 3, cell::UnixMillis{now.value + 1})};
    auto active = choose_authorizing_grant(expires_next, need, now);
    REQUIRE(active.has_value());
    CHECK(active->id == make_id<GrantId>(1));

    // Exact coverage accepted; missing any requested bit rejected.
    const std::vector<GrantCandidate> exact{candidate(2, need, 1, std::nullopt)};
    REQUIRE(choose_authorizing_grant(exact, need, now).has_value());
    const std::vector<GrantCandidate> missing{
        candidate(3, perm_manage_members, 4, std::nullopt)};
    auto denied = choose_authorizing_grant(missing, need, now);
    REQUIRE_FALSE(denied.has_value());
    CHECK(denied.error().code == "world.no_delegation_authority");

    const std::vector<GrantCandidate> empty;
    auto none = choose_authorizing_grant(empty, need, now);
    REQUIRE_FALSE(none.has_value());
    CHECK(none.error().code == "world.no_delegation_authority");
}

TEST_CASE("World delegated grant bounds enforce depth and expiry", "[world][grant][delegation]") {
    const AuthorizingGrant root{make_id<GrantId>(1), 0, 3, std::nullopt};
    auto bounds = delegated_grant_bounds(root, 2);
    REQUIRE(bounds.has_value());
    CHECK(bounds->delegation_depth == 1);
    CHECK(bounds->remaining_delegation == 2); // min(2, 3 - 1)
    bounds = delegated_grant_bounds(root, 8);
    REQUIRE(bounds.has_value());
    CHECK(bounds->delegation_depth == 1);
    CHECK(bounds->remaining_delegation == 2); // role cap cannot exceed parent remaining - 1

    const AuthorizingGrant one_left{make_id<GrantId>(2), 4, 1, std::nullopt};
    bounds = delegated_grant_bounds(one_left, 8);
    REQUIRE(bounds.has_value());
    CHECK(bounds->delegation_depth == 5);
    CHECK(bounds->remaining_delegation == 0); // grant exists but cannot delegate further

    const AuthorizingGrant zero_left{make_id<GrantId>(3), 2, 0, std::nullopt};
    auto exhausted = delegated_grant_bounds(zero_left, 8);
    REQUIRE_FALSE(exhausted.has_value());
    CHECK(exhausted.error().code == "world.delegation_depth_exhausted");

    const AuthorizingGrant max_depth{make_id<GrantId>(4), 8, 1, std::nullopt};
    auto too_deep = delegated_grant_bounds(max_depth, 8);
    REQUIRE_FALSE(too_deep.has_value());
    CHECK(too_deep.error().code == "world.delegation_depth_exhausted");

    const AuthorizingGrant depth_seven{make_id<GrantId>(5), 7, 1, std::nullopt};
    auto edge = delegated_grant_bounds(depth_seven, 1);
    REQUIRE(edge.has_value());
    CHECK(edge->delegation_depth == 8);
    CHECK(edge->remaining_delegation == 0);

    auto bad_role_depth = delegated_grant_bounds(root, 9);
    REQUIRE_FALSE(bad_role_depth.has_value());
    CHECK(bad_role_depth.error().code == "world.invalid_role_delegation_depth");

    const AuthorizingGrant bad_parent_depth{make_id<GrantId>(6), 9, 2, std::nullopt};
    auto bad_parent = delegated_grant_bounds(bad_parent_depth, 8);
    REQUIRE_FALSE(bad_parent.has_value());
    CHECK(bad_parent.error().code == "world.delegation_depth_exhausted");

    const AuthorizingGrant parent{make_id<GrantId>(7), 1, 3, cell::UnixMillis{5000}};
    auto missing_expiry = validate_child_grant_terms(parent, std::nullopt, 4);
    REQUIRE_FALSE(missing_expiry.has_value());
    CHECK(missing_expiry.error().code == "world.invalid_grant_expiry");
    REQUIRE(validate_child_grant_terms(parent, cell::UnixMillis{4000}, 4));
    REQUIRE(validate_child_grant_terms(parent, cell::UnixMillis{5000}, 4));
    auto late = validate_child_grant_terms(parent, cell::UnixMillis{5001}, 4);
    REQUIRE_FALSE(late.has_value());
    CHECK(late.error().code == "world.invalid_grant_expiry");

    const AuthorizingGrant open_parent{make_id<GrantId>(8), 1, 3, std::nullopt};
    REQUIRE(validate_child_grant_terms(open_parent, cell::UnixMillis{999999}, 4));

    const AuthorizingGrant exhausted_parent{make_id<GrantId>(9), 1, 0, std::nullopt};
    auto child_exhausted = validate_child_grant_terms(exhausted_parent, std::nullopt, 4);
    REQUIRE_FALSE(child_exhausted.has_value());
    CHECK(child_exhausted.error().code == "world.delegation_depth_exhausted");

    auto bad_terms = validate_child_grant_terms(parent, cell::UnixMillis{5001}, 9);
    REQUIRE_FALSE(bad_terms.has_value());
    CHECK(bad_terms.error().code == "world.invalid_role_delegation_depth");
}

TEST_CASE("World event codec roundtrips every kind and rejects malformed frames",
          "[world][codec]") {
    check_event_roundtrip(created_event());
    check_event_roundtrip(lifecycle_event());
    check_event_roundtrip(role_published_event());
    check_event_roundtrip(grant_issued_event());
    check_event_roundtrip(grant_revoked_event());
    check_event_roundtrip(owner_added_event());
    check_event_roundtrip(owner_removed_event());

    auto missing_actor = created_event();
    missing_actor.actor = {};
    auto invalid_created = encode_world_event(missing_actor);
    REQUIRE_FALSE(invalid_created.has_value());
    CHECK(invalid_created.error().code == "world.codec_invalid");
    auto negative_time = created_event();
    negative_time.at = cell::UnixMillis{-1};
    invalid_created = encode_world_event(negative_time);
    REQUIRE_FALSE(invalid_created.has_value());
    CHECK(invalid_created.error().code == "world.codec_invalid");

    // All lifecycle transitions encode iff the domain helper allows them.
    for (const auto from : {cell::Lifecycle::active, cell::Lifecycle::frozen,
                            cell::Lifecycle::archived}) {
        for (const auto to : {cell::Lifecycle::active, cell::Lifecycle::frozen,
                              cell::Lifecycle::archived}) {
            WorldEvent event;
            event.kind = WorldEventKind::lifecycle_changed;
            event.from_lifecycle = from;
            event.to_lifecycle = to;
            CHECK(encode_world_event(event).has_value() ==
                  legal_world_lifecycle_transition(from, to));
        }
    }

    // Encode rejects events missing kind-specific required fields.
    {
        WorldEvent bad;
        const auto result = encode_world_event(bad);
        REQUIRE_FALSE(result.has_value());
        CHECK(result.error().code == "world.codec_invalid");
    }
    {
        auto bad = created_event();
        bad.canon_digest = ContentId{};
        CHECK_FALSE(encode_world_event(bad).has_value());
        bad = created_event();
        bad.canon_schema = 0;
        CHECK_FALSE(encode_world_event(bad).has_value());
        bad = created_event();
        bad.kind = static_cast<WorldEventKind>(99);
        CHECK_FALSE(encode_world_event(bad).has_value());
    }
    {
        auto bad = role_published_event();
        bad.role.name = "owner";
        CHECK_FALSE(encode_world_event(bad).has_value());
        bad = role_published_event();
        bad.role.permissions = 0;
        CHECK_FALSE(encode_world_event(bad).has_value());
        bad = role_published_event();
        bad.actor = PrincipalId{};
        CHECK_FALSE(encode_world_event(bad).has_value());
        bad = role_published_event();
        bad.at = cell::UnixMillis{-1};
        CHECK_FALSE(encode_world_event(bad).has_value());
    }
    {
        auto bad = grant_issued_event();
        bad.grant.id = GrantId{};
        CHECK_FALSE(encode_world_event(bad).has_value());
        bad = grant_issued_event();
        bad.grant.role_revision = 0;
        CHECK_FALSE(encode_world_event(bad).has_value());
        bad = grant_issued_event();
        bad.grant.extra_permissions = 1ull << 63;
        CHECK_FALSE(encode_world_event(bad).has_value());
        bad = grant_issued_event();
        bad.grant.delegation_depth = 9;
        CHECK_FALSE(encode_world_event(bad).has_value());
        bad = grant_issued_event();
        bad.grant.granted_by = PrincipalId{};
        CHECK_FALSE(encode_world_event(bad).has_value());
    }
    {
        auto bad = grant_revoked_event();
        bad.grant_id = GrantId{};
        CHECK_FALSE(encode_world_event(bad).has_value());
        bad = grant_revoked_event();
        bad.actor = PrincipalId{};
        CHECK_FALSE(encode_world_event(bad).has_value());
    }
    {
        auto bad = owner_added_event();
        bad.principal = PrincipalId{};
        CHECK_FALSE(encode_world_event(bad).has_value());
        bad = owner_removed_event();
        bad.actor = PrincipalId{};
        CHECK_FALSE(encode_world_event(bad).has_value());
    }

    const auto created_frame = encoded_event(created_event());
    const auto lifecycle_frame = encoded_event(lifecycle_event());
    const auto role_frame = encoded_event(role_published_event());
    const auto grant_frame = encoded_event(grant_issued_event());
    const auto revoked_frame = encoded_event(grant_revoked_event());
    const auto added_frame = encoded_event(owner_added_event());
    const auto removed_frame = encoded_event(owner_removed_event());

    // Wrong frame identity/version/tag/kind.
    {
        auto frame = created_frame;
        set_byte(frame, 0, 'X');
        expect_invalid_event(frame);
    }
    {
        auto frame = created_frame;
        set_byte(frame, 7, 2);
        expect_invalid_event(frame);
    }
    {
        auto frame = created_frame;
        set_byte(frame, 8, 2);
        expect_invalid_event(frame);
    }
    {
        auto frame = created_frame;
        set_byte(frame, 9, 0);
        expect_invalid_event(frame);
        set_byte(frame, 9, 8);
        expect_invalid_event(frame);
    }
    {
        auto frame = created_frame;
        zero_bytes(frame, 10, 4); // canon_schema == 0
        expect_invalid_event(frame);
        frame = created_frame;
        zero_bytes(frame, 14, 32); // nil digest
        expect_invalid_event(frame);
    }
    {
        auto frame = lifecycle_frame;
        set_byte(frame, 10, 3);
        expect_invalid_event(frame);
        frame = lifecycle_frame;
        set_byte(frame, 10, 2); // archived -> active
        set_byte(frame, 11, 0);
        expect_invalid_event(frame);
        frame = lifecycle_frame;
        set_byte(frame, 11, 2); // active -> archived is legal
        CHECK(decode_world_event(std::span<const std::byte>(frame)).has_value());
    }
    {
        auto frame = role_frame;
        set_byte(frame, 12, 'M'); // uppercase role name
        expect_invalid_event(frame);
        frame = role_frame;
        zero_bytes(frame, 18, 4); // revision == 0
        expect_invalid_event(frame);
        frame = role_frame;
        set_byte(frame, 29, 0x02); // unknown permission bit
        expect_invalid_event(frame);
        frame = role_frame;
        set_byte(frame, 30, 9); // max depth > 8
        expect_invalid_event(frame);
        frame = role_frame;
        zero_bytes(frame, 31, 16); // nil actor
        expect_invalid_event(frame);
        frame = role_frame;
        set_byte(frame, 47, 0x80); // high-bit timestamp
        expect_invalid_event(frame);
    }
    {
        auto frame = grant_frame;
        zero_bytes(frame, 10, 16); // nil grant id
        expect_invalid_event(frame);
        frame = grant_frame;
        set_byte(frame, 44, 'M'); // uppercase role name
        expect_invalid_event(frame);
        frame = grant_frame;
        zero_bytes(frame, 50, 4); // role_revision == 0
        expect_invalid_event(frame);
        frame = grant_frame;
        set_byte(frame, 61, 0x02); // unknown extra permission bit
        expect_invalid_event(frame);
        frame = grant_frame;
        set_byte(frame, 62, 2); // invalid optional tag
        expect_invalid_event(frame);
        frame = grant_frame;
        zero_bytes(frame, 63, 16); // present parent is nil
        expect_invalid_event(frame);
        frame = grant_frame;
        set_byte(frame, 79, 9); // depth > 8
        expect_invalid_event(frame);
        frame = grant_frame;
        set_byte(frame, 80, 9); // remaining > 8
        expect_invalid_event(frame);
        frame = grant_frame;
        zero_bytes(frame, 81, 16); // nil granted_by
        expect_invalid_event(frame);
        frame = grant_frame;
        set_byte(frame, 97, 0x80); // negative issued_at
        expect_invalid_event(frame);
        frame = grant_frame;
        set_byte(frame, 105, 2); // invalid expires optional tag
        expect_invalid_event(frame);
        frame = grant_frame;
        set_byte(frame, 106, 0x80); // negative expires_at
        expect_invalid_event(frame);
        frame = grant_frame;
        zero_bytes(frame, 115, 16); // nil actor
        expect_invalid_event(frame);
        frame = grant_frame;
        set_byte(frame, 131, 0x80); // negative event timestamp
        expect_invalid_event(frame);
    }
    {
        auto frame = revoked_frame;
        zero_bytes(frame, 10, 16); // nil grant id
        expect_invalid_event(frame);
        frame = revoked_frame;
        zero_bytes(frame, 26, 16); // nil actor
        expect_invalid_event(frame);
        frame = revoked_frame;
        set_byte(frame, 42, 0x80); // negative timestamp
        expect_invalid_event(frame);
    }
    {
        auto frame = added_frame;
        zero_bytes(frame, 10, 16); // nil principal
        expect_invalid_event(frame);
        frame = added_frame;
        zero_bytes(frame, 26, 16); // nil actor
        expect_invalid_event(frame);
        frame = removed_frame;
        zero_bytes(frame, 10, 16); // nil principal
        expect_invalid_event(frame);
        frame = removed_frame;
        set_byte(frame, 42, 0x80); // negative timestamp
        expect_invalid_event(frame);
    }
    {
        auto empty = std::vector<std::byte>{};
        expect_invalid_event(empty);
        std::vector<std::byte> oversized(max_world_event_payload_bytes + 1, std::byte{0});
        expect_invalid_event(oversized);
    }
}

TEST_CASE("World command effect codec roundtrips and rejects malformed frames",
          "[world][codec]") {
    WorldCommandEffect none;
    none.kind = WorldEffectKind::none;
    check_effect_roundtrip(none);

    WorldCommandEffect role;
    role.kind = WorldEffectKind::role_published;
    role.role_revision = 2;
    role.role_name = "member";
    check_effect_roundtrip(role);

    WorldCommandEffect issued;
    issued.kind = WorldEffectKind::grant_issued;
    issued.grant_id = make_id<GrantId>(60);
    issued.parent_grant_id = make_id<GrantId>(59);
    issued.delegation_depth = 1;
    issued.remaining_delegation = 2;
    check_effect_roundtrip(issued);

    WorldCommandEffect revoked;
    revoked.kind = WorldEffectKind::grant_revoked;
    revoked.grant_id = make_id<GrantId>(61);
    revoked.cascaded_revocations = 4;
    check_effect_roundtrip(revoked);

    WorldCommandEffect added;
    added.kind = WorldEffectKind::owner_added;
    check_effect_roundtrip(added);

    WorldCommandEffect removed;
    removed.kind = WorldEffectKind::owner_removed;
    check_effect_roundtrip(removed);

    WorldCommandEffect lifecycle;
    lifecycle.kind = WorldEffectKind::lifecycle_changed;
    lifecycle.lifecycle = cell::Lifecycle::archived;
    check_effect_roundtrip(lifecycle);

    // Encode rejects malformed effects.
    {
        WorldCommandEffect bad;
        bad.kind = static_cast<WorldEffectKind>(7);
        CHECK_FALSE(encode_world_command_effect(bad).has_value());
    }
    {
        WorldCommandEffect bad;
        bad.kind = WorldEffectKind::role_published;
        bad.role_revision = 2;
        CHECK_FALSE(encode_world_command_effect(bad).has_value()); // empty name
        bad.role_name = "owner";
        CHECK_FALSE(encode_world_command_effect(bad).has_value());
        bad.role_name = "member";
        bad.role_revision = 0;
        CHECK_FALSE(encode_world_command_effect(bad).has_value());
    }
    {
        WorldCommandEffect bad;
        bad.kind = WorldEffectKind::grant_issued;
        CHECK_FALSE(encode_world_command_effect(bad).has_value()); // nil grant id
        bad.grant_id = make_id<GrantId>(1);
        bad.parent_grant_id = GrantId{};
        CHECK_FALSE(encode_world_command_effect(bad).has_value()); // present nil parent
        bad.parent_grant_id.reset();
        bad.delegation_depth = 9;
        CHECK_FALSE(encode_world_command_effect(bad).has_value());
    }
    {
        WorldCommandEffect bad;
        bad.kind = WorldEffectKind::grant_revoked;
        CHECK_FALSE(encode_world_command_effect(bad).has_value());
    }
    {
        WorldCommandEffect bad;
        bad.kind = WorldEffectKind::owner_added;
        bad.role_name = "Bad";
        CHECK_FALSE(encode_world_command_effect(bad).has_value());
        bad.role_name.clear();
        bad.lifecycle = static_cast<cell::Lifecycle>(9);
        CHECK_FALSE(encode_world_command_effect(bad).has_value());
    }

    const auto issued_frame = encoded_effect(issued);
    const auto role_frame = encoded_effect(role);

    // Wrong frame identity/version/tag/kind.
    {
        auto frame = issued_frame;
        set_byte(frame, 0, 'X');
        expect_invalid_effect(frame);
        frame = issued_frame;
        set_byte(frame, 7, 2);
        expect_invalid_effect(frame);
        frame = issued_frame;
        set_byte(frame, 8, 1);
        expect_invalid_effect(frame);
        frame = issued_frame;
        set_byte(frame, 9, 7);
        expect_invalid_effect(frame);
    }
    {
        auto frame = issued_frame;
        zero_bytes(frame, 16, 16); // nil grant id
        expect_invalid_effect(frame);
        frame = issued_frame;
        set_byte(frame, 32, 2); // invalid optional tag
        expect_invalid_effect(frame);
        frame = issued_frame;
        zero_bytes(frame, 33, 16); // present parent id is nil
        expect_invalid_effect(frame);
        frame = issued_frame;
        set_byte(frame, 49, 9); // delegation depth > 8
        expect_invalid_effect(frame);
        frame = issued_frame;
        set_byte(frame, 50, 9); // remaining depth > 8
        expect_invalid_effect(frame);
        frame = issued_frame;
        set_byte(frame, 55, 3); // invalid lifecycle tag
        expect_invalid_effect(frame);
    }
    {
        auto frame = role_frame;
        set_byte(frame, 16, 'M'); // uppercase role name
        expect_invalid_effect(frame);
        frame = role_frame;
        zero_bytes(frame, 10, 4); // role revision 0
        expect_invalid_effect(frame);
    }
    {
        auto frame = issued_frame;
        set_byte(frame, 14, 0);
        set_byte(frame, 15, 65); // role_name length exceeds bound
        expect_invalid_effect(frame);
    }
    {
        auto empty = std::vector<std::byte>{};
        expect_invalid_effect(empty);
        std::vector<std::byte> oversized(max_world_effect_payload_bytes + 1, std::byte{0});
        expect_invalid_effect(oversized);
    }

    // Frame record tags are disjoint: event and effect frames do not cross-decode.
    const auto event_frame = encoded_event(created_event());
    expect_invalid_effect(event_frame);
    const auto effect_frame = encoded_effect(none);
    expect_invalid_event(effect_frame);
}
