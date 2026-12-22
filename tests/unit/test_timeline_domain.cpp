// OLY · timeline: pure domain tests for the F5 persistent lineage/timeline slice.
//
// Everything here runs without a database, clock or network: vocabulary mapping, shape
// validation, canonical request digests, deterministic identities, the cutpoint payload
// digest, watermark algebra, ancestor-chain construction and conversion into the pure
// lineage graph. Tagged [timeline] so the regular CTest shards pick it up without
// OLY_PG_DSN.
#include <oly/timeline/timeline.hpp>

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace oly;
using namespace oly::timeline;

namespace {

// ── Fixtures ───────────────────────────────────────────────────────────────

template <typename Id>
Id make_id(std::uint32_t n) {
    Ulid::Bytes bytes{};
    for (std::size_t i = 0; i != 4; ++i) {
        bytes[15 - i] = static_cast<std::byte>(n & 0xffu);
        n >>= 8;
    }
    return Id::from_bytes(bytes);
}

ContentId content_fill(unsigned char fill) {
    std::array<std::byte, 32> bytes{};
    bytes.fill(static_cast<std::byte>(fill));
    return ContentId::from_bytes(bytes);
}

cell::TenantId tenant_a() { return make_id<cell::TenantId>(0x101); }
cell::TenantId tenant_b() { return make_id<cell::TenantId>(0x102); }
cell::StreamId timeline_stream() { return make_id<cell::StreamId>(0x201); }
cell::StreamId other_stream() { return make_id<cell::StreamId>(0x202); }
world::WorldId world_a() { return make_id<world::WorldId>(0x301); }
world::WorldId world_b() { return make_id<world::WorldId>(0x302); }
PrincipalId principal_a() { return make_id<PrincipalId>(0x401); }
PrincipalId principal_b() { return make_id<PrincipalId>(0x402); }
CommandId command_a() { return make_id<CommandId>(0x501); }
CommandId command_b() { return make_id<CommandId>(0x502); }
SessionId session_root() { return make_id<SessionId>(0x601); }
SessionId session_a() { return make_id<SessionId>(0x602); }
SessionId session_b() { return make_id<SessionId>(0x603); }
SessionId session_sibling() { return make_id<SessionId>(0x604); }
SessionId canon_a() { return make_id<SessionId>(0x701); }
SessionId canon_b() { return make_id<SessionId>(0x702); }
TimelineCutId cut_a() { return make_id<TimelineCutId>(0x801); }
TimelineCutId cut_b() { return make_id<TimelineCutId>(0x802); }
TimelinePinId pin_a() { return make_id<TimelinePinId>(0x901); }
TimelinePinId pin_b() { return make_id<TimelinePinId>(0x902); }

TimelineScope scope_a() { return TimelineScope{tenant_a(), world_a()}; }
TimelineScope scope_b() { return TimelineScope{tenant_b(), world_b()}; }

cell::CommandKey command_key(std::string_view action, cell::TenantId tenant = tenant_a(),
                             PrincipalId principal = principal_a(),
                             CommandId command = command_a(),
                             cell::StreamId stream = timeline_stream()) {
    return cell::CommandKey{cell::StreamKey{tenant, stream}, principal, std::string(action),
                            command};
}

cell::CommandIdentity identity_for(std::string_view action, cell::TenantId tenant = tenant_a(),
                                   PrincipalId principal = principal_a(),
                                   CommandId command = command_a()) {
    cell::CommandIdentity identity;
    identity.format = cell::command_identity_version;
    identity.key = command_key(action, tenant, principal, command);
    identity.issuer_generation = cell::Generation{3};
    identity.issued_at = cell::UnixMillis{1'000};
    identity.admission_until = cell::UnixMillis{2'000};
    identity.authentication = content_fill(0xa5u);
    return identity;
}

template <typename T>
void check_error(const Result<T>& result, const char* code) {
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().code == code);
}

cell::RequestDigest require_digest(Result<cell::RequestDigest> computed) {
    REQUIRE(computed.has_value());
    return *computed;
}

ContentId require_content(Result<ContentId> computed) {
    REQUIRE(computed.has_value());
    return *computed;
}

void check_chain_error(Result<lineage::Lineage> result) {
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().code == "timeline.chain_invalid");
    CHECK_FALSE(result.error().message.empty());
}

// ── Request fixtures (each one carries the digest its validator re-checks) ─

RegisterTimelineRootRequest register_request() {
    RegisterTimelineRootRequest request;
    request.scope = scope_a();
    request.session = session_root();
    request.canon = canon_a();
    request.identity = identity_for(timeline_action_register_root);
    request.digest = require_digest(digest_register_timeline_root(request));
    return request;
}

AdvanceTimelineRequest advance_request() {
    AdvanceTimelineRequest request;
    request.scope = scope_a();
    request.session = session_root();
    request.committed_seq = 7;
    request.identity = identity_for(timeline_action_advance);
    request.digest = require_digest(digest_advance_timeline(request));
    return request;
}

ForkTimelineRequest fork_request() {
    ForkTimelineRequest request;
    request.scope = scope_a();
    request.parent = session_root();
    request.fork_offset = 3;
    request.new_session = session_a();
    request.canon = canon_b();
    request.sandbox = false;
    request.identity = identity_for(timeline_action_fork);
    request.digest = require_digest(digest_fork_timeline(request));
    return request;
}

DiscardTimelineRequest discard_request() {
    DiscardTimelineRequest request;
    request.scope = scope_a();
    request.branch = session_a();
    request.identity = identity_for(timeline_action_discard);
    request.digest = require_digest(digest_discard_timeline(request));
    return request;
}

RollbackTimelineRequest rollback_request() {
    RollbackTimelineRequest request;
    request.scope = scope_a();
    request.source = session_root();
    request.to_seq = 2;
    request.new_session = session_b();
    request.canon = std::nullopt;
    request.identity = identity_for(timeline_action_rollback);
    request.digest = require_digest(digest_rollback_timeline(request));
    return request;
}

CreateTimelineCutpointRequest create_cutpoint_request() {
    CreateTimelineCutpointRequest request;
    request.scope = scope_a();
    request.session = session_root();
    request.cut_seq = 4;
    request.canon = canon_a();
    request.schema_version = timeline_cut_digest_version;
    request.reason = "checkpoint";
    request.identity = identity_for(timeline_action_checkpoint);
    request.digest = require_digest(digest_create_timeline_cutpoint(request));
    return request;
}

PinTimelineCutpointRequest pin_request() {
    PinTimelineCutpointRequest request;
    request.scope = scope_a();
    request.cut = cut_a();
    request.reason = "retain";
    request.identity = identity_for(timeline_action_pin);
    request.digest = require_digest(digest_pin_timeline_cutpoint(request));
    return request;
}

ReleaseTimelineCutpointRequest release_request() {
    ReleaseTimelineCutpointRequest request;
    request.scope = scope_a();
    request.cut = cut_a();
    request.pin = pin_a();
    request.identity = identity_for(timeline_action_release);
    request.digest = require_digest(digest_release_timeline_cutpoint(request));
    return request;
}

// ── Persisted node fixtures ────────────────────────────────────────────────

TimelineNode root_node(std::uint64_t committed = 5) {
    TimelineNode node;
    node.session = session_root();
    node.tenant = tenant_a();
    node.world = world_a();
    node.canon = canon_a();
    node.committed_seq = committed;
    node.created_at_ms = 10;
    node.updated_at_ms = 20;
    return node;
}

TimelineNode child_node(const TimelineNode& parent, SessionId session, std::uint64_t offset,
                        std::uint64_t committed) {
    TimelineNode node;
    node.session = session;
    node.tenant = parent.tenant;
    node.world = parent.world;
    node.parent = parent.session;
    node.fork_offset = offset;
    node.canon = parent.canon;
    node.committed_seq = committed;
    node.depth = parent.depth + 1;
    node.created_at_ms = 10;
    node.updated_at_ms = 20;
    return node;
}

std::vector<TimelineNode> two_level_nodes() {
    const TimelineNode root = root_node(4);
    return {root, child_node(root, session_a(), 2, 6)};
}

std::vector<TimelineNode> three_level_nodes() {
    const TimelineNode root = root_node(5);
    const TimelineNode middle = child_node(root, session_a(), 2, 6);
    return {root, middle, child_node(middle, session_b(), 4, 7)};
}

// Root plus `levels - 1` forks: one node per depth level, offsets strictly increasing and
// never beyond the parent watermark.
std::vector<TimelineNode> deep_chain_nodes(std::uint32_t levels) {
    std::vector<TimelineNode> nodes;
    nodes.push_back(root_node(100));
    for (std::uint32_t depth = 1; depth < levels; ++depth) {
        const SessionId session = make_id<SessionId>(0x800u + depth);
        nodes.push_back(child_node(nodes.back(), session, depth, 100 + depth));
    }
    return nodes;
}

TimelineChain require_chain(const TimelineScope& scope, SessionId viewer,
                            std::vector<TimelineNode> nodes) {
    auto chain = build_timeline_chain(scope, viewer, std::move(nodes));
    REQUIRE(chain.has_value());
    return std::move(*chain);
}

} // namespace

// ── Vocabulary ─────────────────────────────────────────────────────────────

TEST_CASE("timeline node state vocabulary round-trips", "[timeline]") {
    CHECK(std::string_view(timeline_node_state_name(TimelineNodeState::active)) == "active");
    CHECK(std::string_view(timeline_node_state_name(TimelineNodeState::sandbox)) == "sandbox");
    CHECK(std::string_view(timeline_node_state_name(TimelineNodeState::sealed)) == "sealed");
    CHECK(timeline_node_state_from_name("active") == TimelineNodeState::active);
    CHECK(timeline_node_state_from_name("sandbox") == TimelineNodeState::sandbox);
    CHECK(timeline_node_state_from_name("sealed") == TimelineNodeState::sealed);
    CHECK_FALSE(timeline_node_state_from_name("").has_value());
    CHECK_FALSE(timeline_node_state_from_name("active ").has_value());
    CHECK_FALSE(timeline_node_state_from_name("SEALED").has_value());
    CHECK_FALSE(timeline_node_state_from_name("unknown").has_value());
}

TEST_CASE("timeline node state prefers sealed over sandbox", "[timeline]") {
    TimelineNode node;
    CHECK(timeline_node_state(node) == TimelineNodeState::active);
    node.sandbox = true;
    CHECK(timeline_node_state(node) == TimelineNodeState::sandbox);
    node.sealed = true;
    CHECK(timeline_node_state(node) == TimelineNodeState::sealed);
    node.sandbox = false;
    CHECK(timeline_node_state(node) == TimelineNodeState::sealed);
}

// ── Scope, session and retention reason validation ────────────────────────

TEST_CASE("timeline scope and session validation", "[timeline]") {
    CHECK(validate_timeline_scope(scope_a()).has_value());
    check_error(validate_timeline_scope(TimelineScope{cell::TenantId{}, world_a()}),
                "timeline.invalid_scope");
    check_error(validate_timeline_scope(TimelineScope{tenant_a(), world::WorldId{}}),
                "timeline.invalid_scope");
    CHECK(validate_timeline_session(session_root()).has_value());
    check_error(validate_timeline_session(SessionId{}), "timeline.invalid_session");
}

TEST_CASE("timeline retention reason bounds", "[timeline]") {
    CHECK(validate_timeline_retention_reason("").has_value());
    CHECK(validate_timeline_retention_reason("checkpoint").has_value());
    CHECK(validate_timeline_retention_reason("weekly checkpoint").has_value());
    CHECK(validate_timeline_retention_reason("retain-v1.2:weekly").has_value());
    CHECK(validate_timeline_retention_reason(std::string(128, 'a')).has_value());
    check_error(validate_timeline_retention_reason(std::string(129, 'a')),
                "timeline.invalid_reason");
    check_error(validate_timeline_retention_reason("with\ttab"), "timeline.invalid_reason");
    check_error(validate_timeline_retention_reason(std::string("line\nbreak")),
                "timeline.invalid_reason");
    check_error(validate_timeline_retention_reason("\xc3\xa9"), "timeline.invalid_reason");
    check_error(validate_timeline_retention_reason(std::string("\0hidden", 7)),
                "timeline.invalid_reason");
    check_error(validate_timeline_retention_reason(std::string(1, '\x7f')),
                "timeline.invalid_reason");
}

// ── Command identity shape ────────────────────────────────────────────────

TEST_CASE("timeline command identity must match tenant action and actor", "[timeline]") {
    const cell::CommandIdentity good = identity_for(timeline_action_advance);
    CHECK(validate_timeline_command_identity(good, timeline_action_advance, tenant_a(),
                                             principal_a())
              .has_value());
    auto wrong_action = good;
    wrong_action.key.action = timeline_action_fork;
    check_error(validate_timeline_command_identity(wrong_action, timeline_action_advance,
                                                   tenant_a(), principal_a()),
                "timeline.invalid_identity");
    auto wrong_tenant = good;
    wrong_tenant.key.resource.tenant = tenant_b();
    check_error(validate_timeline_command_identity(wrong_tenant, timeline_action_advance,
                                                   tenant_a(), principal_a()),
                "timeline.invalid_identity");
    check_error(validate_timeline_command_identity(good, timeline_action_advance, tenant_b(),
                                                   principal_a()),
                "timeline.invalid_identity");
    check_error(validate_timeline_command_identity(good, timeline_action_advance, tenant_a(),
                                                   principal_b()),
                "timeline.invalid_identity");
    auto nil_command = good;
    nil_command.key.command = CommandId{};
    check_error(validate_timeline_command_identity(nil_command, timeline_action_advance,
                                                   tenant_a(), principal_a()),
                "timeline.invalid_identity");
    auto nil_stream = good;
    nil_stream.key.resource.stream = cell::StreamId{};
    check_error(validate_timeline_command_identity(nil_stream, timeline_action_advance,
                                                   tenant_a(), principal_a()),
                "timeline.invalid_identity");
    auto bad_format = good;
    bad_format.format = 2;
    check_error(validate_timeline_command_identity(bad_format, timeline_action_advance,
                                                   tenant_a(), principal_a()),
                "timeline.invalid_identity");
    auto stale_generation = good;
    stale_generation.issuer_generation = cell::Generation{0};
    check_error(validate_timeline_command_identity(stale_generation, timeline_action_advance,
                                                   tenant_a(), principal_a()),
                "timeline.invalid_identity");
    auto negative_issue = good;
    negative_issue.issued_at = cell::UnixMillis{-1};
    check_error(validate_timeline_command_identity(negative_issue, timeline_action_advance,
                                                   tenant_a(), principal_a()),
                "timeline.invalid_identity");
    auto collapsed_window = good;
    collapsed_window.admission_until = collapsed_window.issued_at;
    check_error(validate_timeline_command_identity(collapsed_window, timeline_action_advance,
                                                   tenant_a(), principal_a()),
                "timeline.invalid_identity");
    auto no_authentication = good;
    no_authentication.authentication = ContentId{};
    check_error(validate_timeline_command_identity(no_authentication, timeline_action_advance,
                                                   tenant_a(), principal_a()),
                "timeline.invalid_identity");
}

// ── Persisted node shape ─────────────────────────────────────────────────

TEST_CASE("timeline node shape validation", "[timeline]") {
    CHECK(validate_timeline_node(root_node()).has_value());
    CHECK(validate_timeline_node(child_node(root_node(), session_a(), 2, 5)).has_value());

    TimelineNode node = root_node();
    node.session = SessionId{};
    check_error(validate_timeline_node(node), "timeline.invalid_node");
    node = root_node();
    node.tenant = cell::TenantId{};
    check_error(validate_timeline_node(node), "timeline.invalid_node");
    node = root_node();
    node.world = world::WorldId{};
    check_error(validate_timeline_node(node), "timeline.invalid_node");
    node = root_node();
    node.canon = SessionId{};
    check_error(validate_timeline_node(node), "timeline.invalid_node");
    node = root_node();
    node.parent = SessionId{};
    check_error(validate_timeline_node(node), "timeline.invalid_node");
    node = root_node();
    node.parent = session_root();
    node.depth = 0;
    check_error(validate_timeline_node(node), "timeline.invalid_node");
    node = root_node();
    node.fork_offset = 3;
    check_error(validate_timeline_node(node), "timeline.invalid_node");
    node = root_node();
    node.depth = 1;
    check_error(validate_timeline_node(node), "timeline.invalid_node");
    node = root_node();
    node.depth = max_timeline_depth + 1;
    check_error(validate_timeline_node(node), "timeline.invalid_node");

    TimelineNode child = child_node(root_node(100), session_a(), 2, 8);
    CHECK(validate_timeline_node(child).has_value());
    child.depth = 0;
    check_error(validate_timeline_node(child), "timeline.invalid_node");
    child = child_node(root_node(100), session_a(), 2, 8);
    child.depth = max_timeline_depth + 1;
    check_error(validate_timeline_node(child), "timeline.invalid_node");
    child = child_node(root_node(100), session_a(), 2, 8);
    child.parent = session_a();
    check_error(validate_timeline_node(child), "timeline.invalid_node");

    node = root_node();
    node.created_at_ms = -1;
    check_error(validate_timeline_node(node), "timeline.invalid_node");
    node = root_node();
    node.updated_at_ms = -1;
    check_error(validate_timeline_node(node), "timeline.invalid_node");

    // A sealed root keeps a valid *shape* (sealing rules are a storage invariant).
    node = root_node();
    node.sealed = true;
    CHECK(validate_timeline_node(node).has_value());
    node.sandbox = true;
    CHECK(validate_timeline_node(node).has_value());
}

// ── Watermark algebra ───────────────────────────────────────────────────

TEST_CASE("timeline watermark and cutpoint bounds", "[timeline]") {
    CHECK_FALSE(timeline_advance_allowed(0, 0));
    CHECK(timeline_advance_allowed(0, 1));
    CHECK_FALSE(timeline_advance_allowed(5, 5));
    CHECK(timeline_advance_allowed(5, 6));
    CHECK(timeline_advance_allowed(0, std::uint64_t{1} << 63));
    CHECK_FALSE(timeline_advance_allowed(1, 0));
    CHECK_FALSE(timeline_advance_allowed(6, 5));
    CHECK(timeline_cut_seq_allowed(0, 0));
    CHECK(timeline_cut_seq_allowed(5, 0));
    CHECK(timeline_cut_seq_allowed(5, 5));
    CHECK_FALSE(timeline_cut_seq_allowed(5, 6));
    CHECK_FALSE(timeline_cut_seq_allowed(0, 1));
}

// ── Canonical request digests ───────────────────────────────────────────

TEST_CASE("timeline register root digest binds semantic fields", "[timeline]") {
    const RegisterTimelineRootRequest base = register_request();
    const cell::RequestDigest digest = require_digest(digest_register_timeline_root(base));
    CHECK(require_digest(digest_register_timeline_root(base)) == digest);

    auto other_command = base;
    other_command.identity.key.command = command_b();
    CHECK(require_digest(digest_register_timeline_root(other_command)) == digest);

    auto other_session = base;
    other_session.session = session_a();
    CHECK(require_digest(digest_register_timeline_root(other_session)) != digest);
    auto other_canon = base;
    other_canon.canon = canon_b();
    CHECK(require_digest(digest_register_timeline_root(other_canon)) != digest);
    auto other_tenant = base;
    other_tenant.scope.tenant = tenant_b();
    CHECK(require_digest(digest_register_timeline_root(other_tenant)) != digest);
    auto other_world = base;
    other_world.scope.world = world_b();
    CHECK(require_digest(digest_register_timeline_root(other_world)) != digest);
}

TEST_CASE("timeline advance digest binds the watermark", "[timeline]") {
    const AdvanceTimelineRequest base = advance_request();
    const cell::RequestDigest digest = require_digest(digest_advance_timeline(base));
    CHECK(require_digest(digest_advance_timeline(base)) == digest);
    auto other_command = base;
    other_command.identity.key.command = command_b();
    CHECK(require_digest(digest_advance_timeline(other_command)) == digest);
    auto other_seq = base;
    other_seq.committed_seq = 8;
    CHECK(require_digest(digest_advance_timeline(other_seq)) != digest);
    auto other_session = base;
    other_session.session = session_b();
    CHECK(require_digest(digest_advance_timeline(other_session)) != digest);
    auto other_tenant = base;
    other_tenant.scope.tenant = tenant_b();
    CHECK(require_digest(digest_advance_timeline(other_tenant)) != digest);
    auto other_world = base;
    other_world.scope.world = world_b();
    CHECK(require_digest(digest_advance_timeline(other_world)) != digest);
}

TEST_CASE("timeline fork digest binds the origin and canon", "[timeline]") {
    const ForkTimelineRequest base = fork_request();
    const cell::RequestDigest digest = require_digest(digest_fork_timeline(base));
    CHECK(require_digest(digest_fork_timeline(base)) == digest);
    auto other_command = base;
    other_command.identity.key.command = command_b();
    CHECK(require_digest(digest_fork_timeline(other_command)) == digest);

    auto other_parent = base;
    other_parent.parent = session_b();
    CHECK(require_digest(digest_fork_timeline(other_parent)) != digest);
    auto other_offset = base;
    other_offset.fork_offset = 4;
    CHECK(require_digest(digest_fork_timeline(other_offset)) != digest);
    auto other_session = base;
    other_session.new_session = session_b();
    CHECK(require_digest(digest_fork_timeline(other_session)) != digest);
    auto other_canon = base;
    other_canon.canon = canon_a();
    CHECK(require_digest(digest_fork_timeline(other_canon)) != digest);
    auto absent_canon = base;
    absent_canon.canon.reset();
    CHECK(require_digest(digest_fork_timeline(absent_canon)) != digest);
    auto absent_canon_again = base;
    absent_canon_again.canon.reset();
    CHECK(require_digest(digest_fork_timeline(absent_canon_again)) ==
          require_digest(digest_fork_timeline(absent_canon)));
    auto sandbox = base;
    sandbox.sandbox = true;
    CHECK(require_digest(digest_fork_timeline(sandbox)) != digest);
}

TEST_CASE("timeline discard digest binds the branch", "[timeline]") {
    const DiscardTimelineRequest base = discard_request();
    const cell::RequestDigest digest = require_digest(digest_discard_timeline(base));
    CHECK(require_digest(digest_discard_timeline(base)) == digest);
    auto other_command = base;
    other_command.identity.key.command = command_b();
    CHECK(require_digest(digest_discard_timeline(other_command)) == digest);
    auto other_branch = base;
    other_branch.branch = session_b();
    CHECK(require_digest(digest_discard_timeline(other_branch)) != digest);
    auto other_tenant = base;
    other_tenant.scope.tenant = tenant_b();
    CHECK(require_digest(digest_discard_timeline(other_tenant)) != digest);
    auto other_world = base;
    other_world.scope.world = world_b();
    CHECK(require_digest(digest_discard_timeline(other_world)) != digest);
}

TEST_CASE("timeline rollback digest binds the corrective fork", "[timeline]") {
    const RollbackTimelineRequest base = rollback_request();
    const cell::RequestDigest digest = require_digest(digest_rollback_timeline(base));
    CHECK(require_digest(digest_rollback_timeline(base)) == digest);
    auto other_command = base;
    other_command.identity.key.command = command_b();
    CHECK(require_digest(digest_rollback_timeline(other_command)) == digest);

    auto other_source = base;
    other_source.source = session_a();
    CHECK(require_digest(digest_rollback_timeline(other_source)) != digest);
    auto other_seq = base;
    other_seq.to_seq = 3;
    CHECK(require_digest(digest_rollback_timeline(other_seq)) != digest);
    auto other_session = base;
    other_session.new_session = session_sibling();
    CHECK(require_digest(digest_rollback_timeline(other_session)) != digest);
    auto present_canon = base;
    present_canon.canon = canon_a();
    CHECK(require_digest(digest_rollback_timeline(present_canon)) != digest);
    auto present_canon_again = base;
    present_canon_again.canon = canon_a();
    CHECK(require_digest(digest_rollback_timeline(present_canon_again)) ==
          require_digest(digest_rollback_timeline(present_canon)));
    auto other_world = base;
    other_world.scope.world = world_b();
    CHECK(require_digest(digest_rollback_timeline(other_world)) != digest);
}

TEST_CASE("timeline create cutpoint digest binds the cutpoint tuple", "[timeline]") {
    const CreateTimelineCutpointRequest base = create_cutpoint_request();
    const cell::RequestDigest digest = require_digest(digest_create_timeline_cutpoint(base));
    CHECK(require_digest(digest_create_timeline_cutpoint(base)) == digest);
    auto other_command = base;
    other_command.identity.key.command = command_b();
    CHECK(require_digest(digest_create_timeline_cutpoint(other_command)) == digest);

    auto other_seq = base;
    other_seq.cut_seq = 5;
    CHECK(require_digest(digest_create_timeline_cutpoint(other_seq)) != digest);
    auto other_session = base;
    other_session.session = session_a();
    CHECK(require_digest(digest_create_timeline_cutpoint(other_session)) != digest);
    auto other_canon = base;
    other_canon.canon = canon_b();
    CHECK(require_digest(digest_create_timeline_cutpoint(other_canon)) != digest);
    auto other_schema = base;
    other_schema.schema_version = 2;
    CHECK(require_digest(digest_create_timeline_cutpoint(other_schema)) != digest);
    auto other_reason = base;
    other_reason.reason = "weekly";
    CHECK(require_digest(digest_create_timeline_cutpoint(other_reason)) != digest);
    auto empty_reason = base;
    empty_reason.reason.clear();
    CHECK(require_digest(digest_create_timeline_cutpoint(empty_reason)) != digest);
    auto other_tenant = base;
    other_tenant.scope.tenant = tenant_b();
    CHECK(require_digest(digest_create_timeline_cutpoint(other_tenant)) != digest);
    auto other_world = base;
    other_world.scope.world = world_b();
    CHECK(require_digest(digest_create_timeline_cutpoint(other_world)) != digest);
}

TEST_CASE("timeline pin digest binds the retained cutpoint", "[timeline]") {
    const PinTimelineCutpointRequest base = pin_request();
    const cell::RequestDigest digest = require_digest(digest_pin_timeline_cutpoint(base));
    CHECK(require_digest(digest_pin_timeline_cutpoint(base)) == digest);
    auto other_command = base;
    other_command.identity.key.command = command_b();
    CHECK(require_digest(digest_pin_timeline_cutpoint(other_command)) == digest);
    auto other_cut = base;
    other_cut.cut = cut_b();
    CHECK(require_digest(digest_pin_timeline_cutpoint(other_cut)) != digest);
    auto other_reason = base;
    other_reason.reason = "archive";
    CHECK(require_digest(digest_pin_timeline_cutpoint(other_reason)) != digest);
    auto other_tenant = base;
    other_tenant.scope.tenant = tenant_b();
    CHECK(require_digest(digest_pin_timeline_cutpoint(other_tenant)) != digest);
    auto other_world = base;
    other_world.scope.world = world_b();
    CHECK(require_digest(digest_pin_timeline_cutpoint(other_world)) != digest);
}

TEST_CASE("timeline release digest binds both pin identities", "[timeline]") {
    const ReleaseTimelineCutpointRequest base = release_request();
    const cell::RequestDigest digest = require_digest(digest_release_timeline_cutpoint(base));
    CHECK(require_digest(digest_release_timeline_cutpoint(base)) == digest);
    auto other_command = base;
    other_command.identity.key.command = command_b();
    CHECK(require_digest(digest_release_timeline_cutpoint(other_command)) == digest);
    auto other_cut = base;
    other_cut.cut = cut_b();
    CHECK(require_digest(digest_release_timeline_cutpoint(other_cut)) != digest);
    auto other_pin = base;
    other_pin.pin = pin_b();
    CHECK(require_digest(digest_release_timeline_cutpoint(other_pin)) != digest);
    auto other_tenant = base;
    other_tenant.scope.tenant = tenant_b();
    CHECK(require_digest(digest_release_timeline_cutpoint(other_tenant)) != digest);
    auto other_world = base;
    other_world.scope.world = world_b();
    CHECK(require_digest(digest_release_timeline_cutpoint(other_world)) != digest);
}

// ── Deterministic identities ────────────────────────────────────────────

TEST_CASE("timeline cutpoint and pin identities are deterministic and separated", "[timeline]") {
    const cell::CommandKey key = command_key(timeline_action_checkpoint);
    const TimelineCutId cut = timeline_cut_id_for(key);
    const TimelinePinId pin = timeline_pin_id_for(key);
    CHECK_FALSE(cut.is_nil());
    CHECK_FALSE(pin.is_nil());
    CHECK(cut == timeline_cut_id_for(command_key(timeline_action_checkpoint)));
    CHECK(pin == timeline_pin_id_for(command_key(timeline_action_checkpoint)));
    // The two entity kinds use different domain tags, so equal keys never collide.
    CHECK(pin.bytes() != cut.bytes());
    CHECK(cut != timeline_cut_id_for(command_key(timeline_action_pin)));
    CHECK(cut != timeline_cut_id_for(command_key(timeline_action_checkpoint, tenant_b())));
    CHECK(cut !=
          timeline_cut_id_for(command_key(timeline_action_checkpoint, tenant_a(),
                                          principal_b())));
    CHECK(cut != timeline_cut_id_for(command_key(timeline_action_checkpoint, tenant_a(),
                                                 principal_a(), command_b())));
    CHECK(cut != timeline_cut_id_for(command_key(timeline_action_checkpoint, tenant_a(),
                                                 principal_a(), command_a(), other_stream())));
    CHECK(pin != timeline_pin_id_for(command_key(timeline_action_checkpoint, tenant_a(),
                                                 principal_a(), command_b())));
}

// ── Canonical cutpoint digest ───────────────────────────────────────────

TEST_CASE("timeline cutpoint digest binds the complete tuple", "[timeline]") {
    const ContentId base =
        require_content(timeline_cut_digest(scope_a(), session_root(), 4, canon_a(), 1));
    CHECK_FALSE(base.is_nil());
    CHECK(require_content(timeline_cut_digest(scope_a(), session_root(), 4, canon_a(), 1)) ==
          base);
    CHECK(require_content(timeline_cut_digest(scope_b(), session_root(), 4, canon_a(), 1)) !=
          base);
    CHECK(require_content(timeline_cut_digest(TimelineScope{tenant_a(), world_b()},
                                              session_root(), 4, canon_a(), 1)) != base);
    CHECK(require_content(timeline_cut_digest(scope_a(), session_a(), 4, canon_a(), 1)) !=
          base);
    CHECK(require_content(timeline_cut_digest(scope_a(), session_root(), 5, canon_a(), 1)) !=
          base);
    CHECK(require_content(timeline_cut_digest(scope_a(), session_root(), 4, canon_b(), 1)) !=
          base);
    CHECK(require_content(timeline_cut_digest(scope_a(), session_root(), 4, canon_a(), 2)) !=
          base);
    check_error(timeline_cut_digest(TimelineScope{cell::TenantId{}, world_a()}, session_root(),
                                    4, canon_a(), 1),
                "timeline.invalid_scope");
    check_error(timeline_cut_digest(scope_a(), SessionId{}, 4, canon_a(), 1),
                "timeline.invalid_session");
    check_error(timeline_cut_digest(scope_a(), session_root(), 4, SessionId{}, 1),
                "timeline.invalid_cutpoint");
    check_error(timeline_cut_digest(scope_a(), session_root(), 4, canon_a(), 0),
                "timeline.invalid_cutpoint");
}

// ── Ancestor chain construction ─────────────────────────────────────────

TEST_CASE("timeline chain builds root to viewer links", "[timeline]") {
    const TimelineChain two = require_chain(scope_a(), session_a(), two_level_nodes());
    CHECK(two.tenant == tenant_a());
    CHECK(two.world == world_a());
    CHECK(two.viewer == session_a());
    REQUIRE(two.nodes.size() == 2u);
    CHECK(two.nodes[0].session == session_root());
    CHECK(two.nodes[0].depth == 0u);
    CHECK_FALSE(two.nodes[0].parent.has_value());
    CHECK(two.nodes[1].session == session_a());
    CHECK(two.nodes[1].parent == session_root());
    CHECK(two.nodes[1].fork_offset == 2u);
    CHECK(two.nodes[1].depth == 1u);

    const TimelineChain three = require_chain(scope_a(), session_b(), three_level_nodes());
    REQUIRE(three.nodes.size() == 3u);
    CHECK(three.nodes[0].depth == 0u);
    CHECK(three.nodes[1].depth == 1u);
    CHECK(three.nodes[2].depth == 2u);
    CHECK(three.nodes[2].parent == session_a());
    CHECK(three.nodes[2].fork_offset == 4u);

    // A fork offset equal to the parent watermark is still a committed prefix.
    std::vector<TimelineNode> boundary = two_level_nodes();
    boundary[1].fork_offset = boundary[0].committed_seq;
    const TimelineChain boundary_chain = require_chain(scope_a(), session_a(), boundary);
    REQUIRE(boundary_chain.nodes.size() == 2u);
    CHECK(boundary_chain.nodes[1].fork_offset == 4u);

    // Root plus one fork per depth level reaches the maximum of max_timeline_depth + 1.
    const std::vector<TimelineNode> deep = deep_chain_nodes(max_timeline_depth + 1);
    const TimelineChain deep_chain =
        require_chain(scope_a(), deep.back().session, deep);
    REQUIRE(deep_chain.nodes.size() == 9u);
    CHECK(deep_chain.nodes.back().depth == max_timeline_depth);
}

TEST_CASE("timeline chain rejects malformed links", "[timeline]") {
    check_error(build_timeline_chain(scope_a(), session_root(), {}), "timeline.chain_invalid");

    std::vector<TimelineNode> nodes = two_level_nodes();
    nodes[1].fork_offset = 9;
    check_error(build_timeline_chain(scope_a(), session_a(), nodes), "timeline.chain_invalid");

    nodes = two_level_nodes();
    nodes[1].depth = 2;
    check_error(build_timeline_chain(scope_a(), session_a(), nodes), "timeline.chain_invalid");

    nodes = two_level_nodes();
    nodes[1].parent = session_b();
    check_error(build_timeline_chain(scope_a(), session_a(), nodes), "timeline.chain_invalid");

    nodes = two_level_nodes();
    nodes[1].tenant = tenant_b();
    check_error(build_timeline_chain(scope_a(), session_a(), nodes), "timeline.chain_invalid");

    nodes = two_level_nodes();
    nodes[1].world = world_b();
    check_error(build_timeline_chain(scope_a(), session_a(), nodes), "timeline.chain_invalid");

    nodes = two_level_nodes();
    nodes[1].depth = 0;
    check_error(build_timeline_chain(scope_a(), session_a(), nodes), "timeline.chain_invalid");

    nodes = two_level_nodes();
    nodes[0].parent = session_b();
    nodes[0].fork_offset = 1;
    nodes[0].depth = 1;
    check_error(build_timeline_chain(scope_a(), session_a(), nodes), "timeline.chain_invalid");

    nodes = two_level_nodes();
    nodes[0].fork_offset = 1;
    check_error(build_timeline_chain(scope_a(), session_a(), nodes), "timeline.chain_invalid");

    nodes = deep_chain_nodes(max_timeline_depth + 2);
    check_error(build_timeline_chain(scope_a(), nodes.back().session, nodes),
                "timeline.chain_invalid");

    check_error(build_timeline_chain(scope_a(), session_root(), three_level_nodes()),
                "timeline.chain_invalid");
}

TEST_CASE("timeline chain checks scope and viewer inputs", "[timeline]") {
    check_error(build_timeline_chain(TimelineScope{cell::TenantId{}, world_a()}, session_a(),
                                     two_level_nodes()),
                "timeline.invalid_scope");
    check_error(build_timeline_chain(scope_a(), SessionId{}, two_level_nodes()),
                "timeline.invalid_session");
}

// ── Conversion into the pure lineage graph ──────────────────────────────

TEST_CASE("timeline lineage conversion replays ancestor segments", "[timeline]") {
    std::vector<TimelineNode> nodes = three_level_nodes();
    nodes[2].canon = canon_b();
    const TimelineChain chain = require_chain(scope_a(), session_b(), std::move(nodes));
    auto converted = build_lineage_from_chain(chain);
    REQUIRE(converted.has_value());
    lineage::Lineage graph = std::move(*converted);
    CHECK(graph.size() == 3u);
    CHECK(graph.sealed_count() == 0u);

    REQUIRE(graph.node(session_root()).has_value());
    CHECK(graph.node(session_root())->depth == 0u);
    REQUIRE(graph.node(session_a()).has_value());
    CHECK(graph.node(session_a())->depth == 1u);
    CHECK(graph.node(session_a())->canon == canon_a());
    CHECK(graph.node(session_a())->sandbox == false);
    REQUIRE(graph.node(session_b()).has_value());
    CHECK(graph.node(session_b())->depth == 2u);
    CHECK(graph.node(session_b())->canon == canon_b());
    CHECK(graph.node(session_b())->origin.parent == session_a());
    CHECK(graph.node(session_b())->origin.offset_seq == 4u);

    const auto leaf_segments = graph.replay_chain(session_b());
    REQUIRE(leaf_segments.size() == 3u);
    CHECK(leaf_segments[0].session == session_root());
    CHECK(leaf_segments[0].from_seq == 1u);
    CHECK(leaf_segments[0].to_seq == 2u);
    CHECK(leaf_segments[1].session == session_a());
    CHECK(leaf_segments[1].from_seq == 3u);
    CHECK(leaf_segments[1].to_seq == 4u);
    CHECK(leaf_segments[2].session == session_b());
    CHECK(leaf_segments[2].from_seq == 5u);
    CHECK(leaf_segments[2].to_seq == 7u);

    const auto middle_segments = graph.replay_chain(session_a());
    REQUIRE(middle_segments.size() == 2u);
    CHECK(middle_segments[0].session == session_root());
    CHECK(middle_segments[0].to_seq == 2u);
    CHECK(middle_segments[1].session == session_a());
    CHECK(middle_segments[1].from_seq == 3u);
    CHECK(middle_segments[1].to_seq == 6u);

    const auto root_segments = graph.replay_chain(session_root());
    REQUIRE(root_segments.size() == 1u);
    CHECK(root_segments[0].session == session_root());
    CHECK(root_segments[0].from_seq == 1u);
    CHECK(root_segments[0].to_seq == 5u);

    CHECK(graph.memory_visible(session_b(), session_root()));
    CHECK(graph.memory_visible(session_b(), session_a()));
    CHECK(graph.memory_visible(session_b(), session_b()));
    CHECK(graph.memory_visible(session_a(), session_root()));
    CHECK_FALSE(graph.memory_visible(session_a(), session_b()));
    CHECK_FALSE(graph.memory_visible(session_root(), session_a()));
    CHECK_FALSE(graph.memory_visible(session_root(), session_b()));
    CHECK_FALSE(graph.memory_visible(session_b(), canon_a()));
}

TEST_CASE("timeline lineage conversion reaches maximum depth", "[timeline]") {
    const std::vector<TimelineNode> nodes = deep_chain_nodes(max_timeline_depth + 1);
    const TimelineChain chain = require_chain(scope_a(), nodes.back().session, nodes);
    auto converted = build_lineage_from_chain(chain);
    REQUIRE(converted.has_value());
    lineage::Lineage graph = std::move(*converted);
    CHECK(graph.size() == 9u);
    const SessionId leaf = chain.nodes.back().session;
    REQUIRE(graph.node(leaf).has_value());
    CHECK(graph.node(leaf)->depth == max_timeline_depth);
    const auto segments = graph.replay_chain(leaf);
    REQUIRE(segments.size() == 9u);
    CHECK(segments.front().session == session_root());
    CHECK(segments.back().session == leaf);
    for (const TimelineNode& node : chain.nodes) {
        CHECK(graph.memory_visible(leaf, node.session));
    }
}

TEST_CASE("timeline lineage conversion marks sandbox branches", "[timeline]") {
    std::vector<TimelineNode> nodes = two_level_nodes();
    nodes[1].sandbox = true;
    const TimelineChain chain = require_chain(scope_a(), session_a(), std::move(nodes));
    auto converted = build_lineage_from_chain(chain);
    REQUIRE(converted.has_value());
    lineage::Lineage graph = std::move(*converted);
    REQUIRE(graph.node(session_a()).has_value());
    CHECK(graph.node(session_a())->sandbox);
    CHECK_FALSE(graph.node(session_root())->sandbox);
}

TEST_CASE("timeline lineage conversion keeps branch isolation", "[timeline]") {
    const TimelineChain chain = require_chain(scope_a(), session_a(), two_level_nodes());
    auto converted = build_lineage_from_chain(chain);
    REQUIRE(converted.has_value());
    lineage::Lineage graph = std::move(*converted);

    // Reconstruct a sibling branch from the same fork point in the derived graph: it must
    // never be visible from, or see, the converted branch.
    auto sibling = graph.fork(session_root(), 2, session_sibling());
    REQUIRE(sibling.has_value());
    CHECK(sibling->depth == 1u);
    const auto sibling_before = graph.replay_chain(session_sibling());
    REQUIRE(sibling_before.size() == 1u);
    CHECK(sibling_before[0].session == session_root());
    CHECK(sibling_before[0].to_seq == 2u);
    CHECK(graph.memory_visible(session_sibling(), session_root()));
    CHECK_FALSE(graph.memory_visible(session_a(), session_sibling()));
    CHECK_FALSE(graph.memory_visible(session_sibling(), session_a()));
    CHECK_FALSE(graph.is_ancestor(session_a(), session_sibling()));
    CHECK(graph.is_ancestor(session_root(), session_sibling()));
    CHECK(graph.is_ancestor(session_root(), session_a()));

    // Discarding the sibling seals only that branch; the original branch is untouched.
    REQUIRE(graph.advance(session_sibling(), 5).has_value());
    auto discarded = graph.discard(session_sibling());
    REQUIRE(discarded.has_value());
    CHECK(*discarded == 1u);
    CHECK(graph.sealed_count() == 1u);
    REQUIRE(graph.node(session_sibling()).has_value());
    CHECK(graph.node(session_sibling())->sealed);
    CHECK_FALSE(graph.node(session_a())->sealed);
    // A sealed segment is still readable for audit: replay keeps ancestor semantics.
    const auto sibling_after = graph.replay_chain(session_sibling());
    REQUIRE(sibling_after.size() == 2u);
    CHECK(sibling_after[0].session == session_root());
    CHECK(sibling_after[0].to_seq == 2u);
    CHECK(sibling_after[1].session == session_sibling());
    CHECK(sibling_after[1].from_seq == 3u);
    CHECK(sibling_after[1].to_seq == 5u);
    CHECK(graph.replay_chain(session_a()).size() == 2u);
}

TEST_CASE("timeline lineage conversion accepts sealed chain nodes", "[timeline]") {
    std::vector<TimelineNode> nodes = two_level_nodes();
    nodes[1].sealed = true;
    const TimelineChain chain = require_chain(scope_a(), session_a(), std::move(nodes));
    auto converted = build_lineage_from_chain(chain);
    REQUIRE(converted.has_value());
    lineage::Lineage graph = std::move(*converted);
    const auto before = graph.replay_chain(session_a());
    REQUIRE(before.size() == 2u);
    CHECK(before[0].session == session_root());
    CHECK(before[1].session == session_a());
    // Sealing is a caller-side discard on the pure graph; the audit chain survives it.
    auto discarded = graph.discard(session_a());
    REQUIRE(discarded.has_value());
    CHECK(*discarded == 1u);
    REQUIRE(graph.node(session_a()).has_value());
    CHECK(graph.node(session_a())->sealed);
    const auto after = graph.replay_chain(session_a());
    REQUIRE(after.size() == before.size());
    CHECK(after[0].session == before[0].session);
    CHECK(after[1].session == before[1].session);
}

TEST_CASE("timeline lineage conversion surfaces chain errors", "[timeline]") {
    TimelineChain empty;
    empty.tenant = tenant_a();
    empty.world = world_a();
    empty.viewer = session_root();
    check_chain_error(build_lineage_from_chain(empty));

    TimelineChain nil_scope;
    nil_scope.tenant = cell::TenantId{};
    nil_scope.world = world_a();
    nil_scope.viewer = session_root();
    nil_scope.nodes = two_level_nodes();
    check_chain_error(build_lineage_from_chain(nil_scope));

    TimelineChain nil_viewer;
    nil_viewer.tenant = tenant_a();
    nil_viewer.world = world_a();
    nil_viewer.nodes = two_level_nodes();
    check_chain_error(build_lineage_from_chain(nil_viewer));

    TimelineChain viewer_mismatch;
    viewer_mismatch.tenant = tenant_a();
    viewer_mismatch.world = world_a();
    viewer_mismatch.viewer = session_root();
    viewer_mismatch.nodes = two_level_nodes();
    check_chain_error(build_lineage_from_chain(viewer_mismatch));

    TimelineChain depth_gap;
    depth_gap.tenant = tenant_a();
    depth_gap.world = world_a();
    depth_gap.viewer = session_a();
    depth_gap.nodes = two_level_nodes();
    depth_gap.nodes[1].depth = 2;
    check_chain_error(build_lineage_from_chain(depth_gap));

    // Structurally sound links that the pure lineage graph rejects: forking inside the
    // parent's inherited prefix must fail instead of fabricating history.
    TimelineChain prefix_fork;
    prefix_fork.tenant = tenant_a();
    prefix_fork.world = world_a();
    prefix_fork.viewer = session_b();
    const TimelineNode prefix_root = root_node(8);
    const TimelineNode prefix_middle = child_node(prefix_root, session_a(), 2, 8);
    const TimelineNode prefix_leaf = child_node(prefix_middle, session_b(), 2, 8);
    prefix_fork.nodes = {prefix_root, prefix_middle, prefix_leaf};
    check_chain_error(build_lineage_from_chain(prefix_fork));

    // A child watermark below its own fork offset regresses the pure graph.
    TimelineChain regressed;
    regressed.tenant = tenant_a();
    regressed.world = world_a();
    regressed.viewer = session_a();
    const TimelineNode regression_root = root_node(5);
    const TimelineNode regression_child = child_node(regression_root, session_a(), 3, 2);
    regressed.nodes = {regression_root, regression_child};
    check_chain_error(build_lineage_from_chain(regressed));
}

// ── Mutation request validation ─────────────────────────────────────────

TEST_CASE("timeline register root request validation", "[timeline]") {
    const RegisterTimelineRootRequest request = register_request();
    CHECK(validate_register_timeline_root_request(request).has_value());

    auto wrong_action = request;
    wrong_action.identity = identity_for(timeline_action_fork);
    check_error(validate_register_timeline_root_request(wrong_action),
                "timeline.invalid_identity");

    auto stale_digest = request;
    stale_digest.session = session_a();
    check_error(validate_register_timeline_root_request(stale_digest),
                "timeline.identity_conflict");

    auto nil_session = request;
    nil_session.session = SessionId{};
    check_error(validate_register_timeline_root_request(nil_session),
                "timeline.invalid_session");

    auto nil_canon = request;
    nil_canon.canon = SessionId{};
    check_error(validate_register_timeline_root_request(nil_canon), "timeline.invalid_canon");

    auto nil_tenant = request;
    nil_tenant.scope.tenant = cell::TenantId{};
    check_error(validate_register_timeline_root_request(nil_tenant), "timeline.invalid_scope");

    auto nil_world = request;
    nil_world.scope.world = world::WorldId{};
    check_error(validate_register_timeline_root_request(nil_world), "timeline.invalid_scope");
}

TEST_CASE("timeline advance request validation", "[timeline]") {
    const AdvanceTimelineRequest request = advance_request();
    CHECK(validate_advance_timeline_request(request).has_value());

    auto wrong_action = request;
    wrong_action.identity = identity_for(timeline_action_fork);
    check_error(validate_advance_timeline_request(wrong_action), "timeline.invalid_identity");

    auto stale_digest = request;
    stale_digest.committed_seq = 8;
    check_error(validate_advance_timeline_request(stale_digest), "timeline.identity_conflict");

    auto nil_session = request;
    nil_session.session = SessionId{};
    check_error(validate_advance_timeline_request(nil_session), "timeline.invalid_session");

    auto nil_tenant = request;
    nil_tenant.scope.tenant = cell::TenantId{};
    check_error(validate_advance_timeline_request(nil_tenant), "timeline.invalid_scope");

    auto nil_principal = request;
    nil_principal.identity.key.principal = PrincipalId{};
    check_error(validate_advance_timeline_request(nil_principal), "timeline.invalid_identity");

    auto wrong_tenant = request;
    wrong_tenant.identity.key.resource.tenant = tenant_b();
    check_error(validate_advance_timeline_request(wrong_tenant), "timeline.invalid_identity");
}

TEST_CASE("timeline fork request validation", "[timeline]") {
    const ForkTimelineRequest request = fork_request();
    CHECK(validate_fork_timeline_request(request).has_value());

    auto wrong_action = request;
    wrong_action.identity = identity_for(timeline_action_advance);
    check_error(validate_fork_timeline_request(wrong_action), "timeline.invalid_identity");

    auto stale_digest = request;
    stale_digest.sandbox = true;
    check_error(validate_fork_timeline_request(stale_digest), "timeline.identity_conflict");

    auto nil_parent = request;
    nil_parent.parent = SessionId{};
    check_error(validate_fork_timeline_request(nil_parent), "timeline.invalid_session");

    auto nil_session = request;
    nil_session.new_session = SessionId{};
    check_error(validate_fork_timeline_request(nil_session), "timeline.invalid_session");

    auto self_fork = request;
    self_fork.new_session = self_fork.parent;
    check_error(validate_fork_timeline_request(self_fork), "timeline.invalid_fork");

    auto nil_canon = request;
    nil_canon.canon = SessionId{};
    check_error(validate_fork_timeline_request(nil_canon), "timeline.invalid_canon");

    auto nil_tenant = request;
    nil_tenant.scope.tenant = cell::TenantId{};
    check_error(validate_fork_timeline_request(nil_tenant), "timeline.invalid_scope");
}

TEST_CASE("timeline discard request validation", "[timeline]") {
    const DiscardTimelineRequest request = discard_request();
    CHECK(validate_discard_timeline_request(request).has_value());

    auto wrong_action = request;
    wrong_action.identity = identity_for(timeline_action_fork);
    check_error(validate_discard_timeline_request(wrong_action), "timeline.invalid_identity");

    auto stale_digest = request;
    stale_digest.branch = session_b();
    check_error(validate_discard_timeline_request(stale_digest), "timeline.identity_conflict");

    auto nil_branch = request;
    nil_branch.branch = SessionId{};
    check_error(validate_discard_timeline_request(nil_branch), "timeline.invalid_session");

    auto nil_tenant = request;
    nil_tenant.scope.tenant = cell::TenantId{};
    check_error(validate_discard_timeline_request(nil_tenant), "timeline.invalid_scope");
}

TEST_CASE("timeline rollback request validation", "[timeline]") {
    const RollbackTimelineRequest request = rollback_request();
    CHECK(validate_rollback_timeline_request(request).has_value());

    auto wrong_action = request;
    wrong_action.identity = identity_for(timeline_action_fork);
    check_error(validate_rollback_timeline_request(wrong_action), "timeline.invalid_identity");

    auto stale_digest = request;
    stale_digest.to_seq = 3;
    check_error(validate_rollback_timeline_request(stale_digest), "timeline.identity_conflict");

    auto nil_source = request;
    nil_source.source = SessionId{};
    check_error(validate_rollback_timeline_request(nil_source), "timeline.invalid_session");

    auto nil_session = request;
    nil_session.new_session = SessionId{};
    check_error(validate_rollback_timeline_request(nil_session), "timeline.invalid_session");

    auto self_rollback = request;
    self_rollback.new_session = self_rollback.source;
    check_error(validate_rollback_timeline_request(self_rollback), "timeline.invalid_fork");

    auto nil_canon = request;
    nil_canon.canon = SessionId{};
    check_error(validate_rollback_timeline_request(nil_canon), "timeline.invalid_canon");

    auto nil_tenant = request;
    nil_tenant.scope.tenant = cell::TenantId{};
    check_error(validate_rollback_timeline_request(nil_tenant), "timeline.invalid_scope");
}

TEST_CASE("timeline create cutpoint request validation", "[timeline]") {
    const CreateTimelineCutpointRequest request = create_cutpoint_request();
    CHECK(validate_create_timeline_cutpoint_request(request).has_value());

    auto wrong_action = request;
    wrong_action.identity = identity_for(timeline_action_pin);
    check_error(validate_create_timeline_cutpoint_request(wrong_action),
                "timeline.invalid_identity");

    auto stale_digest = request;
    stale_digest.cut_seq = 5;
    check_error(validate_create_timeline_cutpoint_request(stale_digest),
                "timeline.identity_conflict");

    auto nil_session = request;
    nil_session.session = SessionId{};
    check_error(validate_create_timeline_cutpoint_request(nil_session),
                "timeline.invalid_session");

    auto nil_canon = request;
    nil_canon.canon = SessionId{};
    check_error(validate_create_timeline_cutpoint_request(nil_canon),
                "timeline.invalid_canon");

    auto zero_schema = request;
    zero_schema.schema_version = 0;
    check_error(validate_create_timeline_cutpoint_request(zero_schema),
                "timeline.invalid_cutpoint");

    auto future_schema = request;
    future_schema.schema_version = max_timeline_cut_schema_version + 1;
    check_error(validate_create_timeline_cutpoint_request(future_schema),
                "timeline.invalid_cutpoint");

    auto long_reason = request;
    long_reason.reason = std::string(129, 'a');
    check_error(validate_create_timeline_cutpoint_request(long_reason),
                "timeline.invalid_reason");

    auto empty_reason = request;
    empty_reason.reason.clear();
    empty_reason.digest = require_digest(digest_create_timeline_cutpoint(empty_reason));
    CHECK(validate_create_timeline_cutpoint_request(empty_reason).has_value());

    auto spaced_reason = request;
    spaced_reason.reason = "weekly checkpoint";
    spaced_reason.digest = require_digest(digest_create_timeline_cutpoint(spaced_reason));
    CHECK(validate_create_timeline_cutpoint_request(spaced_reason).has_value());

    auto nil_tenant = request;
    nil_tenant.scope.tenant = cell::TenantId{};
    check_error(validate_create_timeline_cutpoint_request(nil_tenant),
                "timeline.invalid_scope");
}

TEST_CASE("timeline pin request validation", "[timeline]") {
    const PinTimelineCutpointRequest request = pin_request();
    CHECK(validate_pin_timeline_cutpoint_request(request).has_value());

    auto wrong_action = request;
    wrong_action.identity = identity_for(timeline_action_release);
    check_error(validate_pin_timeline_cutpoint_request(wrong_action),
                "timeline.invalid_identity");

    auto stale_digest = request;
    stale_digest.reason = "archive";
    check_error(validate_pin_timeline_cutpoint_request(stale_digest),
                "timeline.identity_conflict");

    auto nil_cut = request;
    nil_cut.cut = TimelineCutId{};
    check_error(validate_pin_timeline_cutpoint_request(nil_cut), "timeline.invalid_cutpoint");

    auto bad_reason = request;
    bad_reason.reason = "retain\tnow";
    check_error(validate_pin_timeline_cutpoint_request(bad_reason), "timeline.invalid_reason");

    auto nil_tenant = request;
    nil_tenant.scope.tenant = cell::TenantId{};
    check_error(validate_pin_timeline_cutpoint_request(nil_tenant), "timeline.invalid_scope");
}

TEST_CASE("timeline release request validation", "[timeline]") {
    const ReleaseTimelineCutpointRequest request = release_request();
    CHECK(validate_release_timeline_cutpoint_request(request).has_value());

    auto wrong_action = request;
    wrong_action.identity = identity_for(timeline_action_pin);
    check_error(validate_release_timeline_cutpoint_request(wrong_action),
                "timeline.invalid_identity");

    auto stale_digest = request;
    stale_digest.pin = pin_b();
    check_error(validate_release_timeline_cutpoint_request(stale_digest),
                "timeline.identity_conflict");

    auto nil_cut = request;
    nil_cut.cut = TimelineCutId{};
    check_error(validate_release_timeline_cutpoint_request(nil_cut),
                "timeline.invalid_cutpoint");

    auto nil_pin = request;
    nil_pin.pin = TimelinePinId{};
    check_error(validate_release_timeline_cutpoint_request(nil_pin), "timeline.invalid_pin");

    auto nil_tenant = request;
    nil_tenant.scope.tenant = cell::TenantId{};
    check_error(validate_release_timeline_cutpoint_request(nil_tenant),
                "timeline.invalid_scope");
}

// ── Read request validation ─────────────────────────────────────────────

TEST_CASE("timeline list node request validation", "[timeline]") {
    ListTimelineNodesRequest request;
    request.scope = scope_a();
    request.reader = principal_a();
    CHECK(validate_list_timeline_nodes_request(request).has_value());

    request.limit = 0;
    check_error(validate_list_timeline_nodes_request(request), "timeline.invalid_page");
    request.limit = max_timeline_node_page;
    CHECK(validate_list_timeline_nodes_request(request).has_value());
    request.limit = max_timeline_node_page + 1;
    check_error(validate_list_timeline_nodes_request(request), "timeline.invalid_page");

    request.limit = 10;
    request.reader = PrincipalId{};
    check_error(validate_list_timeline_nodes_request(request), "timeline.invalid_reader");

    request.reader = principal_a();
    request.scope.tenant = cell::TenantId{};
    check_error(validate_list_timeline_nodes_request(request), "timeline.invalid_scope");

    request.scope = scope_a();
    request.parent = SessionId{};
    check_error(validate_list_timeline_nodes_request(request), "timeline.invalid_filter");

    request.parent.reset();
    request.after_session = SessionId{};
    check_error(validate_list_timeline_nodes_request(request), "timeline.invalid_cursor");

    request.after_session.reset();
    request.state = static_cast<TimelineNodeState>(9);
    check_error(validate_list_timeline_nodes_request(request), "timeline.invalid_filter");

    request.state = TimelineNodeState::active;
    CHECK(validate_list_timeline_nodes_request(request).has_value());
    request.state = TimelineNodeState::sandbox;
    CHECK(validate_list_timeline_nodes_request(request).has_value());
    request.state = TimelineNodeState::sealed;
    CHECK(validate_list_timeline_nodes_request(request).has_value());

    request.state.reset();
    request.after_session = session_a();
    request.parent = session_root();
    CHECK(validate_list_timeline_nodes_request(request).has_value());
}

TEST_CASE("timeline list cutpoint request validation", "[timeline]") {
    ListTimelineCutpointsRequest request;
    request.scope = scope_a();
    request.reader = principal_a();
    CHECK(validate_list_timeline_cutpoints_request(request).has_value());

    request.limit = 0;
    check_error(validate_list_timeline_cutpoints_request(request), "timeline.invalid_page");
    request.limit = max_timeline_cutpoint_page;
    CHECK(validate_list_timeline_cutpoints_request(request).has_value());
    request.limit = max_timeline_cutpoint_page + 1;
    check_error(validate_list_timeline_cutpoints_request(request), "timeline.invalid_page");

    request.limit = 10;
    request.reader = PrincipalId{};
    check_error(validate_list_timeline_cutpoints_request(request), "timeline.invalid_reader");

    request.reader = principal_a();
    request.scope.world = world::WorldId{};
    check_error(validate_list_timeline_cutpoints_request(request), "timeline.invalid_scope");

    request.scope = scope_a();
    request.session = SessionId{};
    check_error(validate_list_timeline_cutpoints_request(request), "timeline.invalid_filter");

    request.session.reset();
    request.after_cut = TimelineCutId{};
    check_error(validate_list_timeline_cutpoints_request(request), "timeline.invalid_cursor");

    request.after_cut = cut_a();
    request.session = session_root();
    CHECK(validate_list_timeline_cutpoints_request(request).has_value());
    request.include_expired = true;
    CHECK(validate_list_timeline_cutpoints_request(request).has_value());
}

TEST_CASE("timeline retention vocabulary windows digests and reap validation",
          "[timeline]") {
    CHECK(std::string{timeline_cutpoint_state_name(TimelineCutpointState::active)} ==
          "active");
    CHECK(std::string{timeline_cutpoint_state_name(TimelineCutpointState::pinned)} ==
          "pinned");
    CHECK(std::string{timeline_cutpoint_state_name(TimelineCutpointState::expired)} ==
          "expired");
    CHECK(timeline_cutpoint_state_from_name("active") == TimelineCutpointState::active);
    CHECK(timeline_cutpoint_state_from_name("pinned") == TimelineCutpointState::pinned);
    CHECK(timeline_cutpoint_state_from_name("expired") == TimelineCutpointState::expired);
    CHECK_FALSE(timeline_cutpoint_state_from_name("gone").has_value());

    CHECK(timeline_cutpoint_state_for(1, std::optional<std::int64_t>{10}, 100) ==
          TimelineCutpointState::pinned);
    CHECK(timeline_cutpoint_state_for(0, std::nullopt, 100) ==
          TimelineCutpointState::active);
    CHECK(timeline_cutpoint_state_for(0, std::optional<std::int64_t>{100}, 100) ==
          TimelineCutpointState::expired);
    CHECK(timeline_cutpoint_state_for(0, std::optional<std::int64_t>{101}, 100) ==
          TimelineCutpointState::active);

    CHECK(validate_timeline_retention_window(0).has_value());
    CHECK(validate_timeline_retention_window(min_timeline_retention_ms).has_value());
    CHECK(validate_timeline_retention_window(max_timeline_retention_ms).has_value());
    check_error(validate_timeline_retention_window(min_timeline_retention_ms - 1),
                "timeline.invalid_retention");
    check_error(validate_timeline_retention_window(max_timeline_retention_ms + 1),
                "timeline.invalid_retention");

    const CreateTimelineCutpointRequest base_create = create_cutpoint_request();
    const cell::RequestDigest create_digest =
        require_digest(digest_create_timeline_cutpoint(base_create));
    auto zero_create = base_create;
    zero_create.retention_ms = 0;
    CHECK(require_digest(digest_create_timeline_cutpoint(zero_create)) == create_digest);
    auto retained_create = base_create;
    retained_create.retention_ms = 5000;
    CHECK(require_digest(digest_create_timeline_cutpoint(retained_create)) != create_digest);
    retained_create.digest = require_digest(digest_create_timeline_cutpoint(retained_create));
    CHECK(validate_create_timeline_cutpoint_request(retained_create).has_value());
    auto bad_create = retained_create;
    bad_create.retention_ms = 1;
    bad_create.digest = require_digest(digest_create_timeline_cutpoint(bad_create));
    check_error(validate_create_timeline_cutpoint_request(bad_create),
                "timeline.invalid_retention");

    const PinTimelineCutpointRequest base_pin = pin_request();
    const cell::RequestDigest pin_digest = require_digest(digest_pin_timeline_cutpoint(base_pin));
    auto zero_pin = base_pin;
    zero_pin.retention_ms = 0;
    CHECK(require_digest(digest_pin_timeline_cutpoint(zero_pin)) == pin_digest);
    auto retained_pin = base_pin;
    retained_pin.retention_ms = 5000;
    CHECK(require_digest(digest_pin_timeline_cutpoint(retained_pin)) != pin_digest);
    retained_pin.digest = require_digest(digest_pin_timeline_cutpoint(retained_pin));
    CHECK(validate_pin_timeline_cutpoint_request(retained_pin).has_value());
    auto bad_pin = retained_pin;
    bad_pin.retention_ms = max_timeline_retention_ms + 1;
    bad_pin.digest = require_digest(digest_pin_timeline_cutpoint(bad_pin));
    check_error(validate_pin_timeline_cutpoint_request(bad_pin),
                "timeline.invalid_retention");

    ReapTimelineCutpointsRequest reap;
    reap.scope = scope_a();
    reap.limit = default_timeline_reap_limit;
    reap.identity = identity_for(timeline_action_reap);
    reap.digest = require_digest(digest_reap_timeline_cutpoints(reap));
    CHECK(validate_reap_timeline_cutpoints_request(reap).has_value());
    auto other_limit = reap;
    other_limit.limit = default_timeline_reap_limit + 1;
    CHECK(require_digest(digest_reap_timeline_cutpoints(other_limit)) != reap.digest);
    auto zero_limit = reap;
    zero_limit.limit = 0;
    zero_limit.digest = require_digest(digest_reap_timeline_cutpoints(zero_limit));
    check_error(validate_reap_timeline_cutpoints_request(zero_limit),
                "timeline.invalid_page");
    auto too_many = reap;
    too_many.limit = max_timeline_reap_limit + 1;
    too_many.digest = require_digest(digest_reap_timeline_cutpoints(too_many));
    check_error(validate_reap_timeline_cutpoints_request(too_many),
                "timeline.invalid_page");
    auto bad_scope = reap;
    bad_scope.scope.world = world::WorldId{};
    bad_scope.digest = require_digest(digest_reap_timeline_cutpoints(bad_scope));
    check_error(validate_reap_timeline_cutpoints_request(bad_scope),
                "timeline.invalid_scope");
}
