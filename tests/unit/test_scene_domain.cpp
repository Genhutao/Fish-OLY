#include <oly/scene/id.hpp>
#include <oly/scene/scene.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

using namespace oly;
using namespace oly::scene;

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
            make_id<PrincipalId>(3), "scene.message.send", make_id<CommandId>(4)};
}

} // namespace

TEST_CASE("Scene permissions define distinct bits and reject unknown bits",
          "[scene][permissions]") {
    CHECK(scene_perm_view == (1ull << 0));
    CHECK(scene_perm_enter == (1ull << 1));
    CHECK(scene_perm_speak == (1ull << 2));
    CHECK(scene_all_permissions ==
          (scene_perm_view | scene_perm_enter | scene_perm_speak));
    CHECK(scene_all_permissions == 7ull);

    REQUIRE(is_known_scene_permission_mask(0));
    REQUIRE_FALSE(valid_scene_permission_mask(0));
    REQUIRE(is_known_scene_permission_mask(scene_all_permissions));
    REQUIRE(valid_scene_permission_mask(scene_all_permissions));
    for (ScenePermissionMask mask = 1; mask <= scene_all_permissions; ++mask) {
        CHECK(is_known_scene_permission_mask(mask));
        CHECK(valid_scene_permission_mask(mask));
    }
    for (unsigned bit = 0; bit < 64; ++bit) {
        const ScenePermissionMask mask = 1ull << bit;
        const bool known = bit <= 2;
        CHECK(is_known_scene_permission_mask(mask) == known);
        CHECK(valid_scene_permission_mask(mask) == known);
    }
    REQUIRE_FALSE(is_known_scene_permission_mask(1ull << 3));
    REQUIRE_FALSE(is_known_scene_permission_mask(1ull << 8));
    REQUIRE_FALSE(is_known_scene_permission_mask(1ull << 62));
    REQUIRE_FALSE(is_known_scene_permission_mask(1ull << 63));
    REQUIRE_FALSE(valid_scene_permission_mask(scene_all_permissions | (1ull << 63)));
    REQUIRE_FALSE(valid_scene_permission_mask(0));

    CHECK(max_scene_title_bytes == 200);
    CHECK(min_scene_capacity == 1);
    CHECK(max_scene_capacity == 1024);
    CHECK(min_scene_lease_ttl_ms == 50);
    CHECK(max_scene_lease_ttl_ms == 300000);
    CHECK(max_scene_message_body_bytes == 16 * 1024);
    CHECK(max_scene_list_rows == 1024);
    CHECK(max_scene_message_page_rows == 256);
    CHECK(max_scene_message_page_bytes == 256 * 1024);

    CHECK(SceneId{}.is_nil());
    CHECK(SceneVisitorGrantId{}.is_nil());
    CHECK(SceneMessageId{}.is_nil());
    const auto scene = make_id<SceneId>(7);
    CHECK_FALSE(scene.is_nil());
    CHECK(SceneId::from_bytes(scene.bytes()) == scene);
    const SceneKey key{make_id<cell::TenantId>(1), make_id<world::WorldId>(2), scene};
    CHECK(key.scene == scene);
}

TEST_CASE("Scene title validator accepts bounded UTF-8 and rejects controls and malformed bytes",
          "[scene][validation]") {
    REQUIRE(valid_scene_title("a"));
    REQUIRE(valid_scene_title("Main Hall"));
    REQUIRE(valid_scene_title("Hall 1 - lobby"));
    REQUIRE(valid_scene_title("a b c"));
    REQUIRE(valid_scene_title(std::string(max_scene_title_bytes, 'a')));
    CHECK_FALSE(valid_scene_title(std::string(max_scene_title_bytes + 1, 'a')));
    REQUIRE_FALSE(valid_scene_title(""));
    REQUIRE_FALSE(valid_scene_title(std::string_view{}));

    // Valid multi-byte UTF-8: 2-byte, 3-byte, 4-byte and boundary code points.
    const std::initializer_list<std::string_view> valid_multibyte{
        "\xC3\xA9",             // U+00E9 (2 bytes)
        "\xC2\x80",             // U+0080
        "\xDF\xBF",             // U+07FF
        "\xE4\xB8\xAD",         // U+4E2D (3 bytes)
        "\xE5\xA4\xA7\xE5\x8E\x85", // 大厅 (6 bytes)
        "\xE0\xA0\x80",         // U+0800
        "\xED\x9F\xBF",         // U+D7FF
        "\xEE\x80\x80",         // U+E000
        "\xEF\xBF\xBF",         // U+FFFF
        "\xF0\x9F\x8E\xAD",     // U+1F3AD (4 bytes)
        "\xF0\x90\x80\x80",     // U+10000
        "\xF4\x8F\xBF\xBF",     // U+10FFFF
    };
    for (const auto title : valid_multibyte) {
        INFO("valid UTF-8 title bytes: " << title.size());
        CHECK(valid_scene_title(title));
        CHECK(valid_scene_title(std::string{title}));
    }

    // Multi-byte boundary is byte-bounded, not code-point-bounded: 197 + 3 == 200.
    REQUIRE(valid_scene_title(std::string(197, 'a') + "\xE4\xB8\xAD"));
    CHECK_FALSE(valid_scene_title(std::string(198, 'a') + "\xE4\xB8\xAD"));

    // ASCII control characters including NUL, newline, tab and DEL are rejected.
    for (unsigned c = 0; c <= 0x1f; ++c) {
        std::string title = "ab";
        title[1] = static_cast<char>(c);
        INFO("control byte: " << c);
        CHECK_FALSE(valid_scene_title(title));
    }
    {
        std::string title = "ab";
        title[1] = static_cast<char>(0x7f);
        CHECK_FALSE(valid_scene_title(title));
        CHECK_FALSE(valid_scene_title(std::string{"title\0name", 10}));
        CHECK_FALSE(valid_scene_title("line\nbreak"));
        CHECK_FALSE(valid_scene_title("tab\there"));
    }

    // Malformed UTF-8: lone continuations, bad leads, truncation, overlongs,
    // surrogates and code points beyond U+10FFFF.
    const std::initializer_list<std::string_view> invalid_multibyte{
        "\x80",
        "\xBF",
        "\xC0\x80",
        "\xC1\xBF",
        "\xC2",
        "\xC2\x20",
        "\xC2\x7F",
        "\xC3",
        "\xE0\x80\x80",
        "\xE0\x9F\xBF",
        "\xE4\xB8",
        "\xE4\x28\xAD",
        "\xED\xA0\x80",
        "\xED\xBF\xBF",
        "\xEF\xBF",
        "\xF0\x80\x80\x80",
        "\xF0\x8F\xBF\xBF",
        "\xF0\x9F\x8E",
        "\xF0\x9F\x28\xAD",
        "\xF4\x90\x80\x80",
        "\xF5\x80\x80\x80",
        "\xF8\x88\x80\x80\x80",
        "\xFE",
        "\xFF",
    };
    for (const auto title : invalid_multibyte) {
        INFO("invalid UTF-8 title bytes: " << title.size());
        CHECK_FALSE(valid_scene_title(title));
        CHECK_FALSE(valid_scene_title(std::string{title}));
    }

    // A valid multi-byte title with a trailing truncated sequence is rejected.
    CHECK_FALSE(valid_scene_title(std::string{"\xE5\xA4\xA7\xE5\x8E\x85\xE4", 7}));
}

TEST_CASE("Scene capacity TTL and message body validators enforce bounds", "[scene][validation]") {
    REQUIRE_FALSE(valid_scene_capacity(0));
    REQUIRE(valid_scene_capacity(min_scene_capacity));
    REQUIRE(valid_scene_capacity(2));
    REQUIRE(valid_scene_capacity(max_scene_capacity));
    REQUIRE_FALSE(valid_scene_capacity(max_scene_capacity + 1));
    REQUIRE_FALSE(valid_scene_capacity(0xffffffffu));

    REQUIRE_FALSE(valid_scene_lease_ttl_ms(-1));
    REQUIRE_FALSE(valid_scene_lease_ttl_ms(0));
    REQUIRE_FALSE(valid_scene_lease_ttl_ms(min_scene_lease_ttl_ms - 1));
    REQUIRE(valid_scene_lease_ttl_ms(min_scene_lease_ttl_ms));
    REQUIRE(valid_scene_lease_ttl_ms(1000));
    REQUIRE(valid_scene_lease_ttl_ms(max_scene_lease_ttl_ms));
    REQUIRE_FALSE(valid_scene_lease_ttl_ms(max_scene_lease_ttl_ms + 1));

    const std::vector<std::byte> empty;
    const std::vector<std::byte> at_limit(max_scene_message_body_bytes, std::byte{0x41});
    const std::vector<std::byte> over_limit(max_scene_message_body_bytes + 1,
                                            std::byte{0x41});
    REQUIRE(valid_scene_message_body(empty));
    REQUIRE(valid_scene_message_body(at_limit));
    REQUIRE_FALSE(valid_scene_message_body(over_limit));
}

TEST_CASE("Scene visitor grant and message ids are deterministic and field-sensitive",
          "[scene][ids]") {
    const auto base = command_key();

    auto base_grant = scene_visitor_grant_id_for(base);
    REQUIRE(base_grant.has_value());
    REQUIRE_FALSE(base_grant->is_nil());
    const auto repeated_grant = scene_visitor_grant_id_for(base);
    REQUIRE(repeated_grant.has_value());
    CHECK(*repeated_grant == *base_grant);

    auto base_message = scene_message_id_for(base);
    REQUIRE(base_message.has_value());
    REQUIRE_FALSE(base_message->is_nil());
    const auto repeated_message = scene_message_id_for(base);
    REQUIRE(repeated_message.has_value());
    CHECK(*repeated_message == *base_message);
    // Domain separation: same CommandKey yields distinct ids for the two kinds.
    CHECK(base_grant->bytes() != base_message->bytes());

    const auto check_sensitive = [&](auto id_fn) {
        const auto reference = id_fn(base);
        REQUIRE(reference.has_value());
        REQUIRE_FALSE(reference->is_nil());

        auto changed = base;
        changed.resource.tenant = make_id<cell::TenantId>(9);
        auto other = id_fn(changed);
        REQUIRE(other.has_value());
        CHECK(*other != *reference);

        changed = base;
        changed.resource.stream = make_id<cell::StreamId>(9);
        other = id_fn(changed);
        REQUIRE(other.has_value());
        CHECK(*other != *reference);

        changed = base;
        changed.principal = make_id<PrincipalId>(9);
        other = id_fn(changed);
        REQUIRE(other.has_value());
        CHECK(*other != *reference);

        changed = base;
        changed.action = "scene.message.send2";
        other = id_fn(changed);
        REQUIRE(other.has_value());
        CHECK(*other != *reference);

        changed = base;
        changed.command = make_id<CommandId>(9);
        other = id_fn(changed);
        REQUIRE(other.has_value());
        CHECK(*other != *reference);
    };
    check_sensitive(scene_visitor_grant_id_for);
    check_sensitive(scene_message_id_for);

    // Length framing prevents boundary ambiguity between variable action fields.
    auto first = base;
    first.action = "ab";
    auto second = base;
    second.action = "a";
    const auto first_grant = scene_visitor_grant_id_for(first);
    const auto second_grant = scene_visitor_grant_id_for(second);
    REQUIRE(first_grant.has_value());
    REQUIRE(second_grant.has_value());
    CHECK(*first_grant != *second_grant);
    const auto first_message = scene_message_id_for(first);
    const auto second_message = scene_message_id_for(second);
    REQUIRE(first_message.has_value());
    REQUIRE(second_message.has_value());
    CHECK(*first_message != *second_message);

    // A distinct tenant/resource/principal/command never collides with the baseline.
    auto changed = base;
    changed.command = make_id<CommandId>(10);
    changed.principal = make_id<PrincipalId>(11);
    const auto grant_other = scene_visitor_grant_id_for(changed);
    const auto message_other = scene_message_id_for(changed);
    REQUIRE(grant_other.has_value());
    REQUIRE(message_other.has_value());
    CHECK(*grant_other != *base_grant);
    CHECK(*message_other != *base_message);
    CHECK(grant_other->bytes() != message_other->bytes());
}
