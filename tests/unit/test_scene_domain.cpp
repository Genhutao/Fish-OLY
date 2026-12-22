#include <oly/scene/id.hpp>
#include <oly/scene/scene.hpp>
#include <oly/scene/subscription.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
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

// ── F2+ 场景消息实时订阅：游标 / 有界缓冲 / resync 决策（纯逻辑，无 IO 无时钟）──────

namespace {

const SceneKey feed_key{make_id<cell::TenantId>(1), make_id<world::WorldId>(2),
                        make_id<SceneId>(7)};

SceneMessageView feed_message(std::uint64_t seq, std::size_t body_bytes) {
    SceneMessageView message;
    message.id = make_id<SceneMessageId>(static_cast<std::uint32_t>(seq));
    message.key = feed_key;
    message.seq = seq;
    message.sender = make_id<PrincipalId>(3);
    message.body.assign(body_bytes, std::byte{0x41});
    message.created_at = cell::UnixMillis{static_cast<std::int64_t>(1000 + seq)};
    return message;
}

// after = 读页时的游标；空页的 upper_seq 等于它（与存储读面一致）。
SceneMessagePage feed_page(std::uint64_t after, std::size_t count, std::size_t body_bytes,
                           bool more) {
    SceneMessagePage page;
    page.upper_seq = after;
    for (std::size_t i = 0; i < count; ++i) {
        page.messages.push_back(feed_message(after + 1 + i, body_bytes));
    }
    if (count != 0) page.upper_seq = after + count;
    page.more = more;
    return page;
}

// 把缓冲全部交给连接（帧号从 first_frame 起连续），返回下一帧号。
std::uint64_t release_all(SceneMessageFeed& feed, std::uint64_t first_frame) {
    while (feed.release(first_frame).has_value()) ++first_frame;
    return first_frame;
}

} // namespace

TEST_CASE("Scene subscription bounds mirror the REST message page and validate the cursor",
          "[scene][subscription]") {
    CHECK(max_scene_subscription_events == 256);
    CHECK(max_scene_subscription_events == max_scene_message_page_rows);
    CHECK(max_scene_subscription_bytes == 256 * 1024);
    CHECK(max_scene_subscription_bytes == max_scene_message_page_bytes);
    CHECK(max_scene_subscription_bytes >= max_scene_message_body_bytes);
    CHECK(max_scene_subscriptions_per_connection == 64);

    const auto int64_max =
        static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
    CHECK(valid_scene_since_seq(0));
    CHECK(valid_scene_since_seq(1));
    CHECK(valid_scene_since_seq(int64_max));
    CHECK_FALSE(valid_scene_since_seq(int64_max + 1));
    CHECK_FALSE(valid_scene_since_seq(std::numeric_limits<std::uint64_t>::max()));
}

TEST_CASE("Scene message feed tracks an authorized cursor across pages and write progress",
          "[scene][subscription]") {
    SceneMessageFeed feed(feed_key, 0);
    CHECK(feed.key() == feed_key);
    CHECK(feed.since_seq() == 0);
    CHECK(feed.cursor() == 0);
    CHECK(feed.released_seq() == 0);
    CHECK_FALSE(feed.terminal());
    CHECK_FALSE(feed.synced());
    CHECK_FALSE(feed.more());
    CHECK(feed.buffered_events() == 0);
    CHECK(feed.buffered_bytes() == 0);
    CHECK(feed.queued_events() == 0);
    CHECK(feed.queued_bytes() == 0);
    CHECK(feed.all_written());

    // Catch-up page: accepted wholesale; nothing is released to the connection yet.
    REQUIRE(feed.offer(feed_page(0, 3, 10, false)) == SceneFeedOffer::accepted);
    CHECK(feed.cursor() == 3);
    CHECK(feed.released_seq() == 0);
    CHECK(feed.buffered_events() == 3);
    CHECK(feed.buffered_bytes() == 30);
    CHECK(feed.queued_events() == 0);
    CHECK_FALSE(feed.more());
    CHECK(feed.all_written());
    CHECK_FALSE(feed.synced());   // sync stays an explicit caller step

    // Frames are released in seq order; other producers' frames interleave in the same
    // connection queue (frame numbers 1-4 and 6-8 below are theirs).
    std::vector<std::uint64_t> released;
    for (const std::uint64_t frame : {0ull, 5ull, 9ull}) {
        const auto message = feed.release(frame);
        REQUIRE(message.has_value());
        CHECK(message->key == feed_key);
        released.push_back(message->seq);
    }
    CHECK(released == std::vector<std::uint64_t>{1, 2, 3});
    CHECK(feed.buffered_events() == 0);
    CHECK(feed.buffered_bytes() == 0);
    CHECK(feed.queued_events() == 3);
    CHECK(feed.queued_bytes() == 30);
    CHECK_FALSE(feed.all_written());
    CHECK(feed.released_seq() == 3);
    CHECK(feed.cursor() == 3);
    CHECK_FALSE(feed.release(12).has_value());   // buffer empty
    CHECK(feed.queued_events() == 3);

    // `written` is a queue position: only frames strictly before it have left the queue.
    feed.observe_written(1);      // frame 0 (seq 1)
    CHECK(feed.queued_events() == 2);
    CHECK(feed.queued_bytes() == 20);
    CHECK(feed.released_seq() == 3);   // released watermark never regresses
    feed.observe_written(1);      // repeated progress is idempotent
    CHECK(feed.queued_events() == 2);
    feed.observe_written(9);      // frame 5 (seq 2); frame 9 still queued
    CHECK(feed.queued_events() == 1);
    CHECK(feed.queued_bytes() == 10);
    CHECK_FALSE(feed.all_written());
    feed.observe_written(10);
    CHECK(feed.queued_events() == 0);
    CHECK(feed.queued_bytes() == 0);
    CHECK(feed.all_written());
    feed.observe_written(1000);   // late progress on foreign frames changes nothing
    CHECK(feed.queued_events() == 0);
    CHECK(feed.all_written());

    feed.mark_synced();
    CHECK(feed.synced());
    CHECK_FALSE(feed.terminal());

    // An empty page (client already at the head) keeps the cursor and reports no backlog.
    REQUIRE(feed.offer(feed_page(3, 0, 0, false)) == SceneFeedOffer::accepted);
    CHECK(feed.cursor() == 3);
    CHECK(feed.buffered_events() == 0);
    CHECK_FALSE(feed.more());

    // more=true pages chain the catch-up; the cursor only ever moves forward.
    REQUIRE(feed.offer(feed_page(3, 2, 4, true)) == SceneFeedOffer::accepted);
    CHECK(feed.cursor() == 5);
    CHECK(feed.more());
    REQUIRE(feed.offer(feed_page(5, 1, 4, false)) == SceneFeedOffer::accepted);
    CHECK(feed.cursor() == 6);
    CHECK_FALSE(feed.more());
    CHECK(feed.synced());         // sync is latched: live pages never re-sync

    // Resume from a client cursor: only seq > since_seq is accepted.
    SceneMessageFeed resumed(feed_key, 7);
    CHECK(resumed.since_seq() == 7);
    CHECK(resumed.cursor() == 7);
    CHECK(resumed.released_seq() == 7);
    REQUIRE(resumed.offer(feed_page(7, 2, 1, false)) == SceneFeedOffer::accepted);
    CHECK(resumed.cursor() == 9);
    const auto first = resumed.release(40);
    REQUIRE(first.has_value());
    CHECK(first->seq == 8);
    CHECK(resumed.released_seq() == 8);

    // A cursor beyond the log head yields an empty catch-up and the next live seq.
    SceneMessageFeed ahead(feed_key, 900);
    REQUIRE(ahead.offer(feed_page(900, 0, 0, false)) == SceneFeedOffer::accepted);
    CHECK(ahead.cursor() == 900);
    REQUIRE(ahead.offer(feed_page(900, 1, 1, false)) == SceneFeedOffer::accepted);
    CHECK(ahead.cursor() == 901);
}

TEST_CASE("Scene message feed rejects pages that do not continue its cursor",
          "[scene][subscription]") {
    const auto fresh = [] { return SceneMessageFeed(feed_key, 4); };
    const auto invalid_page = [&](SceneMessagePage page) {
        auto feed = fresh();
        CHECK(feed.offer(page) == SceneFeedOffer::invalid);
        CHECK(feed.terminal());
        CHECK(feed.cursor() == 4);
        CHECK(feed.released_seq() == 4);
        CHECK(feed.buffered_events() == 0);
    };

    auto stale = feed_page(4, 1, 1, false);
    stale.messages[0].seq = 4;                  // seq must be strictly above the cursor
    invalid_page(stale);
    auto duplicate = feed_page(4, 2, 1, false);
    duplicate.messages[1].seq = duplicate.messages[0].seq;
    invalid_page(duplicate);
    auto backwards = feed_page(4, 2, 1, false);
    std::swap(backwards.messages[0], backwards.messages[1]);
    invalid_page(backwards);
    auto upper_mismatch = feed_page(4, 2, 1, false);
    upper_mismatch.upper_seq = 99;
    invalid_page(upper_mismatch);
    invalid_page(feed_page(4, 0, 1, true));     // an empty page cannot report a backlog
    auto other_scene = feed_page(4, 1, 1, false);
    other_scene.messages[0].key.scene = make_id<SceneId>(8);
    invalid_page(other_scene);
    auto other_world = feed_page(4, 1, 1, false);
    other_world.messages[0].key.world = make_id<world::WorldId>(9);
    invalid_page(other_world);
    auto other_tenant = feed_page(4, 1, 1, false);
    other_tenant.messages[0].key.tenant = make_id<cell::TenantId>(9);
    invalid_page(other_tenant);
    auto nil_id = feed_page(4, 1, 1, false);
    nil_id.messages[0].id = SceneMessageId{};
    invalid_page(nil_id);
    auto nil_sender = feed_page(4, 1, 1, false);
    nil_sender.messages[0].sender = PrincipalId{};
    invalid_page(nil_sender);
    auto negative_time = feed_page(4, 1, 1, false);
    negative_time.messages[0].created_at = cell::UnixMillis{-1};
    invalid_page(negative_time);
    auto oversized = feed_page(4, 1, 1, false);
    oversized.messages[0].body.assign(max_scene_message_body_bytes + 1, std::byte{0x00});
    invalid_page(oversized);

    // A gap above the cursor is left to the authorized read (same rule as the REST page):
    // the feed validates ordering, not log completeness.
    {
        auto feed = fresh();
        CHECK(feed.offer(feed_page(6, 1, 1, false)) == SceneFeedOffer::accepted);
        CHECK(feed.cursor() == 7);
    }

    // Terminal feeds accept nothing and release nothing further.
    {
        auto feed = fresh();
        REQUIRE(feed.offer(feed_page(4, 1, 1, false)) == SceneFeedOffer::accepted);
        REQUIRE(feed.release(0).has_value());
        REQUIRE(feed.offer(feed_page(4, 1, 1, false)) == SceneFeedOffer::invalid);
        CHECK(feed.terminal());
        CHECK(feed.offer(feed_page(5, 1, 1, false)) == SceneFeedOffer::invalid);
        CHECK(feed.release(1).has_value() == false);
        CHECK(feed.released_seq() == 5);
        CHECK(feed.queued_events() == 1);
        feed.observe_written(1);   // write progress still reconciles the queued frame
        CHECK(feed.all_written());
    }
}

TEST_CASE("Scene message feed bounds buffered plus queued frames to one REST page",
          "[scene][subscription]") {
    constexpr std::size_t bound_events = max_scene_subscription_events;
    constexpr std::size_t bound_bytes = max_scene_subscription_bytes;
    constexpr std::size_t big = max_scene_message_body_bytes;
    static_assert(bound_events == 256);
    static_assert(bound_bytes == 256 * 1024);

    // Event count: a full page fits exactly; one more event while it is queued overflows.
    {
        SceneMessageFeed feed(feed_key, 0);
        REQUIRE(feed.offer(feed_page(0, bound_events, 0, false)) == SceneFeedOffer::accepted);
        CHECK(feed.buffered_events() == bound_events);
        CHECK(release_all(feed, 0) == bound_events);
        CHECK(feed.queued_events() == bound_events);
        CHECK(feed.buffered_events() == 0);
        CHECK(feed.offer(feed_page(bound_events, 1, 0, false)) == SceneFeedOffer::overflow);
        CHECK(feed.terminal());
        CHECK(feed.released_seq() == bound_events);
        CHECK(feed.cursor() == bound_events);   // the overflowing page is not accepted
    }
    // The same page fits once the queued page has been written.
    {
        SceneMessageFeed feed(feed_key, 0);
        REQUIRE(feed.offer(feed_page(0, bound_events, 0, true)) == SceneFeedOffer::accepted);
        release_all(feed, 0);
        feed.observe_written(bound_events);
        CHECK(feed.all_written());
        CHECK(feed.offer(feed_page(bound_events, 1, 0, false)) == SceneFeedOffer::accepted);
        CHECK_FALSE(feed.terminal());
        CHECK(feed.cursor() == bound_events + 1);
    }
    // Queued + buffered + page: the count bound spans both halves of the buffer.
    {
        SceneMessageFeed feed(feed_key, 0);
        REQUIRE(feed.offer(feed_page(0, 200, 1, true)) == SceneFeedOffer::accepted);
        release_all(feed, 0);
        REQUIRE(feed.offer(feed_page(200, 40, 1, true)) == SceneFeedOffer::accepted);
        CHECK(feed.queued_events() == 200);
        CHECK(feed.buffered_events() == 40);
        // 200 queued + 40 buffered + 17 new = 257 > 256.
        CHECK(feed.offer(feed_page(240, 17, 1, false)) == SceneFeedOffer::overflow);
        CHECK(feed.terminal());
        CHECK(feed.buffered_events() == 40);    // overflow never keeps part of a page
        CHECK(feed.released_seq() == 200);
        CHECK(feed.cursor() == 240);
    }
    {
        SceneMessageFeed feed(feed_key, 0);
        REQUIRE(feed.offer(feed_page(0, 200, 1, true)) == SceneFeedOffer::accepted);
        release_all(feed, 0);
        REQUIRE(feed.offer(feed_page(200, 56, 1, false)) == SceneFeedOffer::accepted);
        CHECK(feed.queued_events() + feed.buffered_events() == bound_events);
        CHECK(feed.offer(feed_page(256, 1, 0, false)) == SceneFeedOffer::overflow);
    }
    // Write progress frees room for exactly as many events as left the queue.
    {
        SceneMessageFeed feed(feed_key, 0);
        REQUIRE(feed.offer(feed_page(0, bound_events, 0, true)) == SceneFeedOffer::accepted);
        release_all(feed, 0);
        CHECK(feed.offer(feed_page(bound_events, 1, 0, false)) == SceneFeedOffer::overflow);
        CHECK(feed.terminal());
    }
    {
        SceneMessageFeed feed(feed_key, 0);
        REQUIRE(feed.offer(feed_page(0, bound_events, 0, true)) == SceneFeedOffer::accepted);
        release_all(feed, 0);
        feed.observe_written(16);
        CHECK(feed.queued_events() == bound_events - 16);
        REQUIRE(feed.offer(feed_page(bound_events, 16, 0, false)) == SceneFeedOffer::accepted);
        CHECK(feed.queued_events() + feed.buffered_events() == bound_events);
        CHECK(feed.offer(feed_page(bound_events + 16, 1, 0, false)) == SceneFeedOffer::overflow);
    }

    // Bytes: sixteen maximal messages are exactly the bound.
    REQUIRE(bound_bytes / big == 16);
    {
        SceneMessageFeed feed(feed_key, 0);
        REQUIRE(feed.offer(feed_page(0, 16, big, false)) == SceneFeedOffer::accepted);
        CHECK(feed.buffered_bytes() == bound_bytes);
        CHECK(feed.buffered_events() == 16);
        for (std::uint64_t frame = 0; frame < 8; ++frame) {
            REQUIRE(feed.release(frame).has_value());
        }
        CHECK(feed.queued_bytes() == 8 * big);
        CHECK(feed.buffered_bytes() == 8 * big);
        CHECK_FALSE(feed.all_written());
    }
    // Queued 128 KiB + buffered 128 KiB leaves no room for even one more byte.
    {
        SceneMessageFeed feed(feed_key, 0);
        REQUIRE(feed.offer(feed_page(0, 16, big, true)) == SceneFeedOffer::accepted);
        for (std::uint64_t frame = 0; frame < 8; ++frame) feed.release(frame);
        CHECK(feed.offer(feed_page(16, 1, 1, false)) == SceneFeedOffer::overflow);
        CHECK(feed.terminal());
        CHECK(feed.released_seq() == 8);
        CHECK(feed.cursor() == 16);
    }
    // Queued 128 KiB + a 128 KiB page lands exactly on the bound.
    {
        SceneMessageFeed feed(feed_key, 0);
        REQUIRE(feed.offer(feed_page(0, 8, big, true)) == SceneFeedOffer::accepted);
        release_all(feed, 0);
        CHECK(feed.queued_bytes() == 8 * big);
        REQUIRE(feed.offer(feed_page(8, 8, big, false)) == SceneFeedOffer::accepted);
        CHECK(feed.queued_bytes() + feed.buffered_bytes() == bound_bytes);
        CHECK_FALSE(feed.terminal());
        CHECK(feed.offer(feed_page(16, 1, 1, false)) == SceneFeedOffer::overflow);
    }
    // One byte over the bound inside a single page (seventeen valid messages) overflows.
    {
        SceneMessageFeed feed(feed_key, 0);
        SceneMessagePage page = feed_page(0, 16, big, false);
        page.messages.push_back(feed_message(17, 1));
        page.upper_seq = 17;
        CHECK(feed.offer(page) == SceneFeedOffer::overflow);
        CHECK(feed.terminal());
        CHECK(feed.buffered_events() == 0);
        CHECK(feed.cursor() == 0);
    }
    // Row validity is checked before the bound: an oversized message is invalid, not overflow.
    {
        SceneMessageFeed feed(feed_key, 0);
        SceneMessagePage page = feed_page(0, 16, big, false);
        page.messages[15].body.push_back(std::byte{0x00});
        CHECK(feed.offer(page) == SceneFeedOffer::invalid);
        CHECK(feed.terminal());
    }
}

TEST_CASE("Scene message feed resync cursor is the last sequence handed to the connection",
          "[scene][subscription]") {
    SceneMessageFeed feed(feed_key, 10);
    REQUIRE(feed.offer(feed_page(10, 4, 8, true)) == SceneFeedOffer::accepted);
    CHECK(feed.cursor() == 14);
    CHECK(feed.released_seq() == 10);   // nothing handed off: resume point is since_seq
    REQUIRE(feed.release(0).has_value());
    REQUIRE(feed.release(1).has_value());
    CHECK(feed.released_seq() == 12);
    // The next page cannot be buffered while the first is still queued beyond the bound.
    CHECK(feed.offer(feed_page(14, 300, 8, false)) == SceneFeedOffer::overflow);
    CHECK(feed.terminal());
    // to_seq reported to the client: everything up to it was queued on the same ordered
    // connection, so re-subscribing with since_seq = released_seq() loses nothing.
    CHECK(feed.released_seq() == 12);
    CHECK(feed.cursor() == 14);
    CHECK(feed.queued_events() == 2);
    feed.observe_written(2);
    CHECK(feed.all_written());
}


TEST_CASE("Scene governance vocabulary validates states actions and retention bounds",
          "[scene][governance]") {
    CHECK(scene_message_state_name(SceneMessageState::visible) == std::string_view{"visible"});
    CHECK(scene_message_state_name(SceneMessageState::hidden) == std::string_view{"hidden"});
    CHECK(scene_message_state_name(SceneMessageState::expired) == std::string_view{"expired"});
    CHECK(scene_moderation_action_name(SceneModerationAction::hide) ==
          std::string_view{"hide"});
    CHECK(scene_moderation_action_name(SceneModerationAction::restore) ==
          std::string_view{"restore"});
    REQUIRE(scene_moderation_action_from_name("hide") == SceneModerationAction::hide);
    REQUIRE(scene_moderation_action_from_name("restore") == SceneModerationAction::restore);
    CHECK_FALSE(scene_moderation_action_from_name("").has_value());
    CHECK_FALSE(scene_moderation_action_from_name("delete").has_value());
    CHECK_FALSE(scene_moderation_action_from_name("HIDE").has_value());

    CHECK(min_scene_message_retention_ms == 100);
    CHECK(max_scene_message_retention_ms == 10LL * 365 * 24 * 60 * 60 * 1000);
    CHECK(max_scene_moderation_page_rows == 64);
    CHECK(default_scene_moderation_page_rows == 64);
    CHECK(valid_scene_message_retention_ms(0));
    CHECK_FALSE(valid_scene_message_retention_ms(-1));
    CHECK_FALSE(valid_scene_message_retention_ms(min_scene_message_retention_ms - 1));
    CHECK(valid_scene_message_retention_ms(min_scene_message_retention_ms));
    CHECK(valid_scene_message_retention_ms(max_scene_message_retention_ms));
    CHECK_FALSE(valid_scene_message_retention_ms(max_scene_message_retention_ms + 1));

    CHECK(valid_scene_moderation_reason(""));
    CHECK(valid_scene_moderation_reason("spam"));
    CHECK(valid_scene_moderation_reason("违规内容"));
    CHECK(valid_scene_moderation_reason(std::string(max_scene_title_bytes, 'r')));
    CHECK_FALSE(valid_scene_moderation_reason("line\nbreak"));
    CHECK_FALSE(valid_scene_moderation_reason(std::string("\x01", 1)));
    CHECK_FALSE(valid_scene_moderation_reason(std::string(max_scene_title_bytes + 1, 'r')));
    CHECK_FALSE(valid_scene_moderation_reason(std::string_view{"\xFF", 1}));

    SceneMessageView visible;
    visible.seq = 1;
    visible.state = SceneMessageState::visible;
    SceneMessageView hidden = visible;
    hidden.state = SceneMessageState::hidden;
    CHECK_FALSE(visible == hidden);

    SceneRetentionPolicyView default_policy;
    default_policy.key = SceneKey{make_id<cell::TenantId>(1), make_id<world::WorldId>(2),
                                  make_id<SceneId>(3)};
    CHECK(default_policy.retention_ms == 0);
    CHECK(default_policy.revision == 0);
    CHECK_FALSE(default_policy.updated_by.has_value());
    CHECK_FALSE(default_policy.command.has_value());
    CHECK_FALSE(default_policy.updated_at.has_value());
}
