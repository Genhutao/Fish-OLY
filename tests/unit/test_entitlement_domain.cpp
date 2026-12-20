// OLY · entitlement: pure-domain tests for the F4+ subscription/entitlement ledger.
//
// Everything here runs without a database, clock or network: vocabulary, bounds,
// deterministic identities, canonical digests, request/row validation and the pure
// lifecycle transition table. Tagged [entitlement] so regular CTest shards pick it up
// without OLY_PG_DSN.
#include <oly/entitlement/entitlement.hpp>

#include <oly/budget/budget.hpp>

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

using namespace oly;
using namespace oly::entitlement;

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

CommandId make_command(std::uint32_t n, std::uint64_t timestamp_ms = 1'700'000'000'000ull) {
    Ulid::Bytes bytes{};
    for (int i = 0; i != 6; ++i) {
        bytes[static_cast<std::size_t>(i)] =
            static_cast<std::byte>((timestamp_ms >> (40 - i * 8)) & 0xffu);
    }
    for (std::size_t i = 0; i != 4; ++i) {
        bytes[15 - i] = static_cast<std::byte>(n & 0xffu);
        n >>= 8;
    }
    return CommandId::from_bytes(bytes);
}

ContentId content_fill(unsigned char fill) {
    std::array<std::byte, 32> bytes{};
    bytes.fill(static_cast<std::byte>(fill));
    return ContentId::from_bytes(bytes);
}

cell::TenantId tenant_a() { return make_id<cell::TenantId>(0x101); }
cell::TenantId tenant_b() { return make_id<cell::TenantId>(0x102); }
cell::StreamId control_stream() { return make_id<cell::StreamId>(0x201); }
cell::StreamId other_stream() { return make_id<cell::StreamId>(0x202); }
PrincipalId principal_a() { return make_id<PrincipalId>(0x401); }
PrincipalId principal_b() { return make_id<PrincipalId>(0x402); }
CommandId command_a() { return make_command(0x501); }
CommandId command_b() { return make_command(0x502); }
EntitlementSubscriptionId subscription_a() { return make_id<EntitlementSubscriptionId>(0x601); }
EntitlementSubscriptionId subscription_b() { return make_id<EntitlementSubscriptionId>(0x602); }
EntitlementTranslationId translation_a() { return make_id<EntitlementTranslationId>(0x701); }
EntitlementTranslationId translation_b() { return make_id<EntitlementTranslationId>(0x702); }
budget::BudgetEntryId budget_entry_a() { return make_id<budget::BudgetEntryId>(0x801); }

cell::CommandKey command_key(std::string_view action, cell::TenantId tenant = tenant_a(),
                             PrincipalId principal = principal_a(),
                             CommandId command = command_a(),
                             cell::StreamId stream = control_stream()) {
    return cell::CommandKey{cell::StreamKey{tenant, stream}, principal,
                            std::string(action), command};
}

cell::CommandIdentity identity_for(std::string_view action,
                                   cell::TenantId tenant = tenant_a(),
                                   PrincipalId principal = principal_a(),
                                   CommandId command = command_a(),
                                   cell::StreamId stream = control_stream()) {
    cell::CommandIdentity identity;
    identity.format = cell::command_identity_version;
    identity.key = command_key(action, tenant, principal, command, stream);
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
    if (!computed.has_value()) {
        INFO("digest error: " << computed.error().code << " / " << computed.error().message);
    }
    REQUIRE(computed.has_value());
    return *computed;
}

SubscribeEntitlementRequest subscribe_request() {
    SubscribeEntitlementRequest request;
    request.tenant = tenant_a();
    request.unit = "credit";
    request.subscriber = principal_a();
    request.plan_id = "pro";
    request.grant_amount = 1000;
    request.period_no = 7;
    request.identity = identity_for(entitlement_action_subscribe);
    request.digest = require_digest(digest_subscribe_entitlement(request));
    return request;
}

UpgradeEntitlementRequest upgrade_request() {
    UpgradeEntitlementRequest request;
    request.tenant = tenant_a();
    request.subscription = subscription_a();
    request.plan_id = "scale";
    request.new_grant_amount = 2000;
    request.identity = identity_for(entitlement_action_upgrade, tenant_a(), principal_a(),
                                    command_b());
    request.digest = require_digest(digest_upgrade_entitlement(request));
    return request;
}

DowngradeEntitlementRequest downgrade_request() {
    DowngradeEntitlementRequest request;
    request.tenant = tenant_a();
    request.subscription = subscription_a();
    request.plan_id = "starter";
    request.new_grant_amount = 400;
    request.identity = identity_for(entitlement_action_downgrade, tenant_a(), principal_a(),
                                    command_b());
    request.digest = require_digest(digest_downgrade_entitlement(request));
    return request;
}

CancelEntitlementRequest cancel_request() {
    CancelEntitlementRequest request;
    request.tenant = tenant_a();
    request.subscription = subscription_a();
    request.identity =
        identity_for(entitlement_action_cancel, tenant_a(), principal_a(), command_b());
    request.digest = require_digest(digest_cancel_entitlement(request));
    return request;
}

EntitlementSubscription valid_subscription() {
    EntitlementSubscription sub;
    sub.subscription_id = subscription_a();
    sub.tenant = tenant_a();
    sub.unit = "credit";
    sub.subscriber = principal_a();
    sub.plan_id = "pro";
    sub.grant_amount = 1000;
    sub.period_no = 7;
    sub.state = EntitlementState::active;
    sub.revision = 3;
    sub.applied_revision = 2;
    sub.created_at_ms = 1000;
    sub.updated_at_ms = 2000;
    return sub;
}

EntitlementTranslation valid_translation() {
    EntitlementTranslation tr;
    tr.translation_id = translation_a();
    tr.tenant = tenant_a();
    tr.unit = "credit";
    tr.subscription = subscription_a();
    tr.revision = 3;
    tr.action = EntitlementTranslationAction::grant;
    tr.amount = 500;
    tr.period_no = 7;
    tr.actor = principal_a();
    tr.command = command_b();
    tr.request_digest = cell::RequestDigest{cell::request_digest_version, content_fill(0x44u)};
    tr.budget_command = entitlement_budget_command_id_for(
        translation_a(), EntitlementTranslationAction::grant, command_b());
    tr.status = EntitlementTranslationStatus::pending;
    tr.created_at_ms = 1500;
    tr.updated_at_ms = 1500;
    return tr;
}

} // namespace

TEST_CASE("entitlement vocabulary and bounds", "[entitlement]") {
    CHECK(std::string_view{entitlement_state_name(EntitlementState::active)} == "active");
    CHECK(std::string_view{entitlement_state_name(EntitlementState::cancelled)} ==
          "cancelled");
    CHECK(entitlement_state_from_name("active") == EntitlementState::active);
    CHECK(entitlement_state_from_name("cancelled") == EntitlementState::cancelled);
    CHECK_FALSE(entitlement_state_from_name("other").has_value());

    CHECK(std::string_view{entitlement_translation_action_name(
              EntitlementTranslationAction::grant)} == "grant");
    CHECK(std::string_view{entitlement_translation_action_name(
              EntitlementTranslationAction::downgrade)} == "downgrade");
    CHECK(entitlement_translation_action_from_name("grant") ==
          EntitlementTranslationAction::grant);
    CHECK(entitlement_translation_action_from_name("downgrade") ==
          EntitlementTranslationAction::downgrade);
    CHECK_FALSE(entitlement_translation_action_from_name("credit").has_value());

    CHECK(std::string_view{entitlement_translation_status_name(
              EntitlementTranslationStatus::pending)} == "pending");
    CHECK(std::string_view{entitlement_translation_status_name(
              EntitlementTranslationStatus::applied)} == "applied");
    CHECK(std::string_view{entitlement_translation_status_name(
              EntitlementTranslationStatus::blocked)} == "blocked");
    CHECK(entitlement_translation_status_from_name("applied") ==
          EntitlementTranslationStatus::applied);
    CHECK_FALSE(entitlement_translation_status_from_name("unknown").has_value());

    CHECK(valid_entitlement_plan("a"));
    CHECK(valid_entitlement_plan("pro"));
    CHECK(valid_entitlement_plan("scale_2.x-y"));
    CHECK(valid_entitlement_plan(std::string(64, 'a')));
    CHECK_FALSE(valid_entitlement_plan(""));
    CHECK_FALSE(valid_entitlement_plan("Pro"));
    CHECK_FALSE(valid_entitlement_plan("1pro"));
    CHECK_FALSE(valid_entitlement_plan("-pro"));
    CHECK_FALSE(valid_entitlement_plan("pro plan"));
    CHECK_FALSE(valid_entitlement_plan("pro:plan"));
    CHECK_FALSE(valid_entitlement_plan(std::string(65, 'a')));

    CHECK(valid_entitlement_error_code("budget.insufficient_available"));
    CHECK(valid_entitlement_error_code("a"));
    CHECK(valid_entitlement_error_code(std::string(96, 'a')));
    CHECK_FALSE(valid_entitlement_error_code(""));
    CHECK_FALSE(valid_entitlement_error_code("Budget.Error"));
    CHECK_FALSE(valid_entitlement_error_code("budget-error"));
    CHECK_FALSE(valid_entitlement_error_code("bad code"));
    CHECK_FALSE(valid_entitlement_error_code(std::string(97, 'a')));

    CHECK(valid_entitlement_batch_limit(1));
    CHECK(valid_entitlement_batch_limit(max_entitlement_translation_batch));
    CHECK_FALSE(valid_entitlement_batch_limit(0));
    CHECK_FALSE(valid_entitlement_batch_limit(max_entitlement_translation_batch + 1));
}

TEST_CASE("entitlement deterministic identities and budget commands", "[entitlement]") {
    const auto key = command_key(entitlement_action_subscribe);
    CHECK(entitlement_subscription_id_for(key) == entitlement_subscription_id_for(key));
    CHECK(entitlement_translation_id_for(key) == entitlement_translation_id_for(key));
    CHECK(entitlement_subscription_id_for(key).bytes() !=
          entitlement_translation_id_for(key).bytes());

    const auto base_sub = entitlement_subscription_id_for(key);
    CHECK(entitlement_subscription_id_for(command_key(
              entitlement_action_upgrade)).bytes() != base_sub.bytes());
    CHECK(entitlement_subscription_id_for(command_key(
              entitlement_action_subscribe, tenant_b())).bytes() != base_sub.bytes());
    CHECK(entitlement_subscription_id_for(command_key(
              entitlement_action_subscribe, tenant_a(), principal_b())).bytes() !=
          base_sub.bytes());
    CHECK(entitlement_subscription_id_for(command_key(
              entitlement_action_subscribe, tenant_a(), principal_a(),
              command_b())).bytes() != base_sub.bytes());
    CHECK(entitlement_subscription_id_for(command_key(
              entitlement_action_subscribe, tenant_a(), principal_a(), command_a(),
              other_stream())).bytes() != base_sub.bytes());

    const auto first = entitlement_budget_command_id_for(
        translation_a(), EntitlementTranslationAction::grant, command_b());
    CHECK(first == entitlement_budget_command_id_for(
                       translation_a(), EntitlementTranslationAction::grant, command_b()));
    CHECK(first.bytes().size() == 16);
    for (std::size_t i = 0; i != 6; ++i) {
        CHECK(first.bytes()[i] == command_b().bytes()[i]);
    }
    CHECK(first.bytes() != command_b().bytes());
    CHECK(first.bytes() != entitlement_budget_command_id_for(
                                translation_a(), EntitlementTranslationAction::downgrade,
                                command_b())
                            .bytes());
    CHECK(first.bytes() != entitlement_budget_command_id_for(
                                translation_b(), EntitlementTranslationAction::grant,
                                command_b())
                            .bytes());
    CHECK(first.bytes() != entitlement_budget_command_id_for(
                                translation_a(), EntitlementTranslationAction::grant,
                                command_a())
                            .bytes());

    const auto ref = entitlement_source_ref(subscription_a(), 42);
    CHECK(ref.rfind("entitlement:", 0) == 0);
    CHECK(ref.find(subscription_a().str()) != std::string::npos);
    CHECK(ref.size() <= 58);
    CHECK(budget::validate_budget_source_ref(ref).has_value());
}

TEST_CASE("entitlement canonical digest sensitivity", "[entitlement]") {
    const auto subscribe = subscribe_request();
    const auto base = subscribe.digest;
    {
        auto changed = subscribe;
        changed.unit = "token";
        changed.digest = require_digest(digest_subscribe_entitlement(changed));
        CHECK(changed.digest != base);
    }
    {
        auto changed = subscribe;
        changed.subscriber = principal_b();
        changed.digest = require_digest(digest_subscribe_entitlement(changed));
        CHECK(changed.digest != base);
    }
    {
        auto changed = subscribe;
        changed.plan_id = "scale";
        changed.digest = require_digest(digest_subscribe_entitlement(changed));
        CHECK(changed.digest != base);
    }
    {
        auto changed = subscribe;
        changed.grant_amount = 1001;
        changed.digest = require_digest(digest_subscribe_entitlement(changed));
        CHECK(changed.digest != base);
    }
    {
        auto changed = subscribe;
        changed.period_no = 8;
        changed.digest = require_digest(digest_subscribe_entitlement(changed));
        CHECK(changed.digest != base);
    }
    {
        auto changed = subscribe;
        changed.identity = identity_for(entitlement_action_subscribe, tenant_a(),
                                        principal_b());
        changed.digest = require_digest(digest_subscribe_entitlement(changed));
        CHECK(changed.digest != base);
    }
    {
        auto changed = subscribe;
        changed.identity = identity_for(entitlement_action_subscribe, tenant_a(),
                                        principal_b());
        changed.digest = require_digest(digest_subscribe_entitlement(changed));
        CHECK(changed.digest != base);
    }
    {
        auto changed = subscribe;
        changed.identity = identity_for(entitlement_action_subscribe, tenant_b(),
                                        principal_a(), command_a(), control_stream());
        changed.tenant = tenant_b();
        changed.digest = require_digest(digest_subscribe_entitlement(changed));
        CHECK(changed.digest != base);
    }
    {
        auto changed = subscribe;
        changed.identity = identity_for("entitlement.other");
        changed.digest = require_digest(digest_subscribe_entitlement(changed));
        CHECK(changed.digest != base);
    }

    const auto upgrade = upgrade_request();
    const auto downgrade = downgrade_request();
    CHECK(upgrade.digest != downgrade.digest);
    {
        auto changed = upgrade;
        changed.subscription = subscription_b();
        changed.digest = require_digest(digest_upgrade_entitlement(changed));
        CHECK(changed.digest != upgrade.digest);
    }
    {
        auto changed = upgrade;
        changed.plan_id = "enterprise";
        changed.digest = require_digest(digest_upgrade_entitlement(changed));
        CHECK(changed.digest != upgrade.digest);
    }
    {
        auto changed = upgrade;
        changed.new_grant_amount = 2001;
        changed.digest = require_digest(digest_upgrade_entitlement(changed));
        CHECK(changed.digest != upgrade.digest);
    }
    {
        auto changed = downgrade;
        changed.new_grant_amount = 401;
        changed.digest = require_digest(digest_downgrade_entitlement(changed));
        CHECK(changed.digest != downgrade.digest);
    }
    const auto cancel = cancel_request();
    {
        auto changed = cancel;
        changed.subscription = subscription_b();
        changed.digest = require_digest(digest_cancel_entitlement(changed));
        CHECK(changed.digest != cancel.digest);
    }
    {
        auto changed = cancel;
        changed.identity =
            identity_for(entitlement_action_cancel, tenant_a(), principal_b(), command_b());
        changed.digest = require_digest(digest_cancel_entitlement(changed));
        CHECK(changed.digest != cancel.digest);
    }
}

TEST_CASE("entitlement subscribe request validation", "[entitlement]") {
    CHECK(validate_subscribe_entitlement_request(subscribe_request()).has_value());

    {
        auto request = subscribe_request();
        request.tenant = cell::TenantId{};
        request.identity.key.resource.tenant = cell::TenantId{};
        check_error(validate_subscribe_entitlement_request(request),
                    "entitlement.invalid_tenant");
    }
    {
        auto request = subscribe_request();
        request.unit = "Bad Unit";
        request.digest = require_digest(digest_subscribe_entitlement(request));
        check_error(validate_subscribe_entitlement_request(request),
                    "entitlement.invalid_unit");
    }
    {
        auto request = subscribe_request();
        request.subscriber = PrincipalId{};
        request.digest = require_digest(digest_subscribe_entitlement(request));
        check_error(validate_subscribe_entitlement_request(request),
                    "entitlement.invalid_subscriber");
    }
    {
        auto request = subscribe_request();
        request.plan_id = "Upper";
        request.digest = require_digest(digest_subscribe_entitlement(request));
        check_error(validate_subscribe_entitlement_request(request),
                    "entitlement.invalid_plan");
    }
    {
        auto request = subscribe_request();
        request.grant_amount = 0;
        request.digest = require_digest(digest_subscribe_entitlement(request));
        check_error(validate_subscribe_entitlement_request(request),
                    "entitlement.invalid_amount");
    }
    {
        auto request = subscribe_request();
        request.grant_amount = -5;
        request.digest = require_digest(digest_subscribe_entitlement(request));
        check_error(validate_subscribe_entitlement_request(request),
                    "entitlement.invalid_amount");
    }
    {
        auto request = subscribe_request();
        request.period_no = 0;
        request.digest = require_digest(digest_subscribe_entitlement(request));
        check_error(validate_subscribe_entitlement_request(request),
                    "entitlement.invalid_period");
    }
    {
        auto request = subscribe_request();
        request.identity = identity_for(entitlement_action_upgrade);
        request.digest = require_digest(digest_subscribe_entitlement(request));
        check_error(validate_subscribe_entitlement_request(request),
                    "entitlement.invalid_identity");
    }
    {
        auto request = subscribe_request();
        request.identity.key.command = CommandId{};
        check_error(validate_subscribe_entitlement_request(request),
                    "entitlement.invalid_identity");
    }
    {
        auto request = subscribe_request();
        request.identity.issuer_generation = cell::Generation{0};
        request.digest = require_digest(digest_subscribe_entitlement(request));
        check_error(validate_subscribe_entitlement_request(request),
                    "entitlement.invalid_identity");
    }
    {
        auto request = subscribe_request();
        request.identity.admission_until = request.identity.issued_at;
        request.digest = require_digest(digest_subscribe_entitlement(request));
        check_error(validate_subscribe_entitlement_request(request),
                    "entitlement.invalid_identity");
    }
    {
        auto request = subscribe_request();
        request.identity.authentication = ContentId{};
        request.digest = require_digest(digest_subscribe_entitlement(request));
        check_error(validate_subscribe_entitlement_request(request),
                    "entitlement.invalid_identity");
    }
    {
        auto request = subscribe_request();
        request.grant_amount = 1001;
        check_error(validate_subscribe_entitlement_request(request),
                    "entitlement.identity_conflict");
    }
}

TEST_CASE("entitlement upgrade downgrade cancel validation", "[entitlement]") {
    CHECK(validate_upgrade_entitlement_request(upgrade_request()).has_value());
    CHECK(validate_downgrade_entitlement_request(downgrade_request()).has_value());
    CHECK(validate_cancel_entitlement_request(cancel_request()).has_value());

    {
        auto request = upgrade_request();
        request.tenant = cell::TenantId{};
        request.identity.key.resource.tenant = cell::TenantId{};
        check_error(validate_upgrade_entitlement_request(request),
                    "entitlement.invalid_tenant");
    }
    {
        auto request = upgrade_request();
        request.subscription = EntitlementSubscriptionId{};
        request.digest = require_digest(digest_upgrade_entitlement(request));
        check_error(validate_upgrade_entitlement_request(request),
                    "entitlement.invalid_subscription");
    }
    {
        auto request = upgrade_request();
        request.plan_id = "";
        request.digest = require_digest(digest_upgrade_entitlement(request));
        check_error(validate_upgrade_entitlement_request(request),
                    "entitlement.invalid_plan");
    }
    {
        auto request = upgrade_request();
        request.new_grant_amount = 0;
        request.digest = require_digest(digest_upgrade_entitlement(request));
        check_error(validate_upgrade_entitlement_request(request),
                    "entitlement.invalid_amount");
    }
    {
        auto request = upgrade_request();
        request.identity = identity_for(entitlement_action_downgrade, tenant_a(),
                                        principal_a(), command_b());
        request.digest = require_digest(digest_upgrade_entitlement(request));
        check_error(validate_upgrade_entitlement_request(request),
                    "entitlement.invalid_identity");
    }
    {
        auto request = upgrade_request();
        request.new_grant_amount = 2001;
        check_error(validate_upgrade_entitlement_request(request),
                    "entitlement.identity_conflict");
    }
    {
        auto request = downgrade_request();
        request.subscription = EntitlementSubscriptionId{};
        request.digest = require_digest(digest_downgrade_entitlement(request));
        check_error(validate_downgrade_entitlement_request(request),
                    "entitlement.invalid_subscription");
    }
    {
        auto request = downgrade_request();
        request.new_grant_amount = -1;
        request.digest = require_digest(digest_downgrade_entitlement(request));
        check_error(validate_downgrade_entitlement_request(request),
                    "entitlement.invalid_amount");
    }
    {
        auto request = downgrade_request();
        request.identity = identity_for(entitlement_action_upgrade, tenant_a(),
                                        principal_a(), command_b());
        request.digest = require_digest(digest_downgrade_entitlement(request));
        check_error(validate_downgrade_entitlement_request(request),
                    "entitlement.invalid_identity");
    }
    {
        auto request = downgrade_request();
        request.plan_id = "other";
        check_error(validate_downgrade_entitlement_request(request),
                    "entitlement.identity_conflict");
    }
    {
        auto request = cancel_request();
        request.subscription = EntitlementSubscriptionId{};
        request.digest = require_digest(digest_cancel_entitlement(request));
        check_error(validate_cancel_entitlement_request(request),
                    "entitlement.invalid_subscription");
    }
    {
        auto request = cancel_request();
        request.identity = identity_for(entitlement_action_subscribe);
        request.digest = require_digest(digest_cancel_entitlement(request));
        check_error(validate_cancel_entitlement_request(request),
                    "entitlement.invalid_identity");
    }
    {
        auto request = cancel_request();
        request.subscription = subscription_b();
        check_error(validate_cancel_entitlement_request(request),
                    "entitlement.identity_conflict");
    }
}

TEST_CASE("entitlement row shape validation", "[entitlement]") {
    CHECK(validate_entitlement_subscription_row(valid_subscription()).has_value());
    {
        auto sub = valid_subscription();
        sub.subscription_id = EntitlementSubscriptionId{};
        check_error(validate_entitlement_subscription_row(sub), "entitlement.invalid_row");
    }
    {
        auto sub = valid_subscription();
        sub.tenant = cell::TenantId{};
        check_error(validate_entitlement_subscription_row(sub), "entitlement.invalid_row");
    }
    {
        auto sub = valid_subscription();
        sub.subscriber = PrincipalId{};
        check_error(validate_entitlement_subscription_row(sub), "entitlement.invalid_row");
    }
    {
        auto sub = valid_subscription();
        sub.unit = "bad unit";
        check_error(validate_entitlement_subscription_row(sub), "entitlement.invalid_row");
    }
    {
        auto sub = valid_subscription();
        sub.plan_id = "Bad";
        check_error(validate_entitlement_subscription_row(sub), "entitlement.invalid_row");
    }
    {
        auto sub = valid_subscription();
        sub.grant_amount = 0;
        check_error(validate_entitlement_subscription_row(sub), "entitlement.invalid_row");
    }
    {
        auto sub = valid_subscription();
        sub.period_no = 0;
        check_error(validate_entitlement_subscription_row(sub), "entitlement.invalid_row");
    }
    {
        auto sub = valid_subscription();
        sub.state = static_cast<EntitlementState>(9);
        check_error(validate_entitlement_subscription_row(sub), "entitlement.invalid_row");
    }
    {
        auto sub = valid_subscription();
        sub.revision = 0;
        check_error(validate_entitlement_subscription_row(sub), "entitlement.invalid_row");
    }
    {
        auto sub = valid_subscription();
        sub.applied_revision = sub.revision + 1;
        check_error(validate_entitlement_subscription_row(sub), "entitlement.invalid_row");
    }
    {
        auto sub = valid_subscription();
        sub.created_at_ms = -1;
        check_error(validate_entitlement_subscription_row(sub), "entitlement.invalid_row");
    }
    {
        auto sub = valid_subscription();
        sub.updated_at_ms = sub.created_at_ms - 1;
        check_error(validate_entitlement_subscription_row(sub), "entitlement.invalid_row");
    }

    CHECK(validate_entitlement_translation_row(valid_translation()).has_value());
    {
        auto tr = valid_translation();
        tr.status = EntitlementTranslationStatus::applied;
        tr.budget_entry = budget_entry_a();
        tr.applied_at_ms = 1600;
        tr.updated_at_ms = 1600;
        CHECK(validate_entitlement_translation_row(tr).has_value());
    }
    {
        auto tr = valid_translation();
        tr.status = EntitlementTranslationStatus::blocked;
        tr.error_code = "budget.insufficient_available";
        CHECK(validate_entitlement_translation_row(tr).has_value());
    }
    {
        auto tr = valid_translation();
        tr.translation_id = EntitlementTranslationId{};
        check_error(validate_entitlement_translation_row(tr), "entitlement.invalid_row");
    }
    {
        auto tr = valid_translation();
        tr.actor = PrincipalId{};
        check_error(validate_entitlement_translation_row(tr), "entitlement.invalid_row");
    }
    {
        auto tr = valid_translation();
        tr.command = CommandId{};
        check_error(validate_entitlement_translation_row(tr), "entitlement.invalid_row");
    }
    {
        auto tr = valid_translation();
        tr.budget_command = CommandId{};
        check_error(validate_entitlement_translation_row(tr), "entitlement.invalid_row");
    }
    {
        auto tr = valid_translation();
        tr.unit = "bad unit";
        check_error(validate_entitlement_translation_row(tr), "entitlement.invalid_row");
    }
    {
        auto tr = valid_translation();
        tr.revision = 0;
        check_error(validate_entitlement_translation_row(tr), "entitlement.invalid_row");
    }
    {
        auto tr = valid_translation();
        tr.action = static_cast<EntitlementTranslationAction>(9);
        check_error(validate_entitlement_translation_row(tr), "entitlement.invalid_row");
    }
    {
        auto tr = valid_translation();
        tr.amount = 0;
        check_error(validate_entitlement_translation_row(tr), "entitlement.invalid_row");
    }
    {
        auto tr = valid_translation();
        tr.period_no = 0;
        check_error(validate_entitlement_translation_row(tr), "entitlement.invalid_row");
    }
    {
        auto tr = valid_translation();
        tr.request_digest = cell::RequestDigest{};
        check_error(validate_entitlement_translation_row(tr), "entitlement.invalid_row");
    }
    {
        auto tr = valid_translation();
        tr.created_at_ms = -1;
        check_error(validate_entitlement_translation_row(tr), "entitlement.invalid_row");
    }
    {
        auto tr = valid_translation();
        tr.status = EntitlementTranslationStatus::applied;
        tr.budget_entry = budget_entry_a();
        tr.applied_at_ms = 1600;
        tr.updated_at_ms = 1600;
        tr.budget_entry.reset();
        check_error(validate_entitlement_translation_row(tr), "entitlement.invalid_row");
    }
    {
        auto tr = valid_translation();
        tr.status = EntitlementTranslationStatus::applied;
        tr.budget_entry = budget_entry_a();
        tr.applied_at_ms = 1600;
        tr.updated_at_ms = 1600;
        tr.error_code = "budget.permission_denied";
        check_error(validate_entitlement_translation_row(tr), "entitlement.invalid_row");
    }
    {
        auto tr = valid_translation();
        tr.status = EntitlementTranslationStatus::applied;
        tr.budget_entry = budget_entry_a();
        tr.applied_at_ms = 1400;
        tr.updated_at_ms = 1600;
        check_error(validate_entitlement_translation_row(tr), "entitlement.invalid_row");
    }
    {
        auto tr = valid_translation();
        tr.status = EntitlementTranslationStatus::blocked;
        tr.error_code = "Bad Code";
        check_error(validate_entitlement_translation_row(tr), "entitlement.invalid_row");
    }
    {
        auto tr = valid_translation();
        tr.budget_entry = budget_entry_a();
        check_error(validate_entitlement_translation_row(tr), "entitlement.invalid_row");
    }
    {
        auto tr = valid_translation();
        tr.error_code = "budget.permission_denied";
        check_error(validate_entitlement_translation_row(tr), "entitlement.invalid_row");
    }
    {
        auto tr = valid_translation();
        tr.applied_at_ms = 1600;
        check_error(validate_entitlement_translation_row(tr), "entitlement.invalid_row");
    }
    {
        auto tr = valid_translation();
        tr.status = static_cast<EntitlementTranslationStatus>(9);
        check_error(validate_entitlement_translation_row(tr), "entitlement.invalid_row");
    }
}

TEST_CASE("entitlement read and reconciliation request validation", "[entitlement]") {
    {
        GetEntitlementSubscriptionRequest request{tenant_a(), subscription_a(), principal_a()};
        CHECK(validate_get_entitlement_subscription_request(request).has_value());
        request.subscription = EntitlementSubscriptionId{};
        check_error(validate_get_entitlement_subscription_request(request),
                    "entitlement.invalid_subscription");
        request.subscription = subscription_a();
        request.actor = PrincipalId{};
        check_error(validate_get_entitlement_subscription_request(request),
                    "entitlement.invalid_actor");
    }
    {
        ListEntitlementSubscriptionsRequest request;
        request.tenant = tenant_a();
        request.unit = "credit";
        request.actor = principal_a();
        CHECK(validate_list_entitlement_subscriptions_request(request).has_value());
        request.unit = "Bad Unit";
        check_error(validate_list_entitlement_subscriptions_request(request),
                    "entitlement.invalid_unit");
        request.unit.reset();
        request.limit = 0;
        check_error(validate_list_entitlement_subscriptions_request(request),
                    "entitlement.invalid_page");
        request.limit = max_entitlement_subscription_page + 1;
        check_error(validate_list_entitlement_subscriptions_request(request),
                    "entitlement.invalid_page");
        request.limit = 10;
        request.after_subscription = EntitlementSubscriptionId{};
        check_error(validate_list_entitlement_subscriptions_request(request),
                    "entitlement.invalid_cursor");
        request.after_subscription.reset();
        request.actor = PrincipalId{};
        check_error(validate_list_entitlement_subscriptions_request(request),
                    "entitlement.invalid_actor");
    }
    {
        ListEntitlementSubscriptionTranslationsRequest request;
        request.tenant = tenant_a();
        request.subscription = subscription_a();
        request.after_revision = 1;
        request.actor = principal_a();
        CHECK(validate_list_entitlement_subscription_translations_request(request)
                  .has_value());
        request.subscription = EntitlementSubscriptionId{};
        check_error(validate_list_entitlement_subscription_translations_request(request),
                    "entitlement.invalid_subscription");
        request.subscription = subscription_a();
        request.limit = 0;
        check_error(validate_list_entitlement_subscription_translations_request(request),
                    "entitlement.invalid_page");
        request.limit = 10;
        request.after_revision = 0;
        check_error(validate_list_entitlement_subscription_translations_request(request),
                    "entitlement.invalid_cursor");
        request.after_revision.reset();
        request.actor = PrincipalId{};
        check_error(validate_list_entitlement_subscription_translations_request(request),
                    "entitlement.invalid_actor");
    }
    {
        ListEntitlementTranslationsRequest request;
        request.tenant = tenant_a();
        request.status = EntitlementTranslationStatus::blocked;
        request.actor = principal_a();
        CHECK(validate_list_entitlement_translations_request(request).has_value());
        request.status = static_cast<EntitlementTranslationStatus>(9);
        check_error(validate_list_entitlement_translations_request(request),
                    "entitlement.invalid_status");
        request.status.reset();
        request.limit = 0;
        check_error(validate_list_entitlement_translations_request(request),
                    "entitlement.invalid_page");
        request.limit = 10;
        request.after_translation = EntitlementTranslationId{};
        check_error(validate_list_entitlement_translations_request(request),
                    "entitlement.invalid_cursor");
        request.after_translation.reset();
        request.actor = PrincipalId{};
        check_error(validate_list_entitlement_translations_request(request),
                    "entitlement.invalid_actor");
    }
    {
        PrepareEntitlementTranslationsRequest request;
        request.tenant = tenant_a();
        request.actor = principal_a();
        CHECK(validate_prepare_entitlement_translations_request(request).has_value());
        request.limit = 0;
        check_error(validate_prepare_entitlement_translations_request(request),
                    "entitlement.invalid_page");
        request.limit = max_entitlement_translation_batch + 1;
        check_error(validate_prepare_entitlement_translations_request(request),
                    "entitlement.invalid_page");
        request.limit = 4;
        request.actor = PrincipalId{};
        check_error(validate_prepare_entitlement_translations_request(request),
                    "entitlement.invalid_actor");
    }
    {
        CompleteEntitlementTranslationRequest request;
        request.tenant = tenant_a();
        request.translation = translation_a();
        request.applied = true;
        request.budget_entry = budget_entry_a();
        CHECK(validate_complete_entitlement_translation_request(request).has_value());
        request.budget_entry.reset();
        check_error(validate_complete_entitlement_translation_request(request),
                    "entitlement.invalid_completion");
        request.budget_entry = budget::BudgetEntryId{};
        check_error(validate_complete_entitlement_translation_request(request),
                    "entitlement.invalid_completion");
        request.budget_entry = budget_entry_a();
        request.error_code = "budget.permission_denied";
        check_error(validate_complete_entitlement_translation_request(request),
                    "entitlement.invalid_completion");
        request.applied = false;
        request.error_code = "budget.insufficient_available";
        request.budget_entry.reset();
        CHECK(validate_complete_entitlement_translation_request(request).has_value());
        request.budget_entry = budget_entry_a();
        check_error(validate_complete_entitlement_translation_request(request),
                    "entitlement.invalid_completion");
        request.budget_entry.reset();
        request.error_code.clear();
        check_error(validate_complete_entitlement_translation_request(request),
                    "entitlement.invalid_completion");
        request.error_code = "Bad Code";
        check_error(validate_complete_entitlement_translation_request(request),
                    "entitlement.invalid_completion");
        request.error_code = "budget.permission_denied";
        request.translation = EntitlementTranslationId{};
        check_error(validate_complete_entitlement_translation_request(request),
                    "entitlement.invalid_translation");
    }
}

TEST_CASE("entitlement lifecycle transition table", "[entitlement]") {
    CHECK(entitlement_subscription_transition_allowed(EntitlementState::active,
                                                      EntitlementState::active));
    CHECK(entitlement_subscription_transition_allowed(EntitlementState::active,
                                                      EntitlementState::cancelled));
    CHECK(entitlement_subscription_transition_allowed(EntitlementState::cancelled,
                                                      EntitlementState::active));
    CHECK_FALSE(entitlement_subscription_transition_allowed(EntitlementState::cancelled,
                                                            EntitlementState::cancelled));
}

namespace {

world::WorldId world_a() { return make_id<world::WorldId>(0x901); }
world::WorldId world_b() { return make_id<world::WorldId>(0x902); }
world::GrantId grant_a() { return make_id<world::GrantId>(0x9a1); }
world::GrantId grant_b() { return make_id<world::GrantId>(0x9a2); }
EntitlementRoleTranslationId role_translation_a() {
    return make_id<EntitlementRoleTranslationId>(0x9b1);
}
EntitlementRoleTranslationId role_translation_b() {
    return make_id<EntitlementRoleTranslationId>(0x9b2);
}

EntitlementRoleBinding binding_a() {
    return EntitlementRoleBinding{world_a(), "pro_member"};
}

EntitlementRoleTranslation valid_role_translation() {
    EntitlementRoleTranslation tr;
    tr.role_translation_id = role_translation_a();
    tr.tenant = tenant_a();
    tr.unit = "credit";
    tr.subscription = subscription_a();
    tr.revision = 1;
    tr.action = EntitlementRoleTranslationAction::grant_role;
    tr.world = world_a();
    tr.role_name = "pro_member";
    tr.principal = principal_a();
    tr.grant_id = grant_a();
    tr.actor = principal_b();
    tr.command = command_a();
    tr.request_digest = cell::RequestDigest{cell::request_digest_version, content_fill(0x44u)};
    tr.status = EntitlementTranslationStatus::pending;
    tr.created_at_ms = 1000;
    tr.updated_at_ms = 1000;
    return tr;
}

} // namespace

TEST_CASE("entitlement role bindings and deterministic role identities", "[entitlement]") {
    CHECK(std::string_view{entitlement_role_translation_action_name(
              EntitlementRoleTranslationAction::grant_role)} == "grant_role");
    CHECK(std::string_view{entitlement_role_translation_action_name(
              EntitlementRoleTranslationAction::revoke_role)} == "revoke_role");
    CHECK(entitlement_role_translation_action_from_name("grant_role") ==
          EntitlementRoleTranslationAction::grant_role);
    CHECK(entitlement_role_translation_action_from_name("revoke_role") ==
          EntitlementRoleTranslationAction::revoke_role);
    CHECK_FALSE(entitlement_role_translation_action_from_name("grant").has_value());
    CHECK_FALSE(entitlement_role_translation_action_from_name("").has_value());

    // Role binding vocabulary: non-nil world; valid world role name, never reserved owner.
    CHECK(validate_entitlement_role_binding(binding_a()).has_value());
    CHECK(validate_entitlement_role_binding(
              EntitlementRoleBinding{world_a(), "team-lead.v2"}).has_value());
    check_error(validate_entitlement_role_binding(
                    EntitlementRoleBinding{world::WorldId{}, "pro_member"}),
                "entitlement.invalid_world");
    check_error(validate_entitlement_role_binding(EntitlementRoleBinding{world_a(), "owner"}),
                "entitlement.invalid_role");
    check_error(validate_entitlement_role_binding(EntitlementRoleBinding{world_a(), ""}),
                "entitlement.invalid_role");
    check_error(validate_entitlement_role_binding(EntitlementRoleBinding{world_a(), "Pro"}),
                "entitlement.invalid_role");
    check_error(validate_entitlement_role_binding(EntitlementRoleBinding{world_a(), "1role"}),
                "entitlement.invalid_role");
    check_error(validate_entitlement_role_binding(
                    EntitlementRoleBinding{world_a(), std::string(65, 'a')}),
                "entitlement.invalid_role");
    check_error(validate_entitlement_role_binding(EntitlementRoleBinding{world_a(), "has space"}),
                "entitlement.invalid_role");

    // Deterministic role translation / grant ids: stable, domain-separated and sensitive
    // to subscription, revision and action.
    const auto id_a = entitlement_role_translation_id_for(
        subscription_a(), 1, EntitlementRoleTranslationAction::grant_role);
    CHECK_FALSE(id_a.is_nil());
    CHECK(id_a == entitlement_role_translation_id_for(
                       subscription_a(), 1, EntitlementRoleTranslationAction::grant_role));
    CHECK(id_a != entitlement_role_translation_id_for(
                       subscription_b(), 1, EntitlementRoleTranslationAction::grant_role));
    CHECK(id_a != entitlement_role_translation_id_for(
                       subscription_a(), 2, EntitlementRoleTranslationAction::grant_role));
    CHECK(id_a != entitlement_role_translation_id_for(
                       subscription_a(), 1, EntitlementRoleTranslationAction::revoke_role));
    const auto grant = entitlement_role_grant_id_for(id_a);
    CHECK_FALSE(grant.is_nil());
    CHECK(grant == entitlement_role_grant_id_for(id_a));
    CHECK(grant != entitlement_role_grant_id_for(entitlement_role_translation_id_for(
                         subscription_a(), 2, EntitlementRoleTranslationAction::grant_role)));
    CHECK(grant != entitlement_role_grant_id_for(entitlement_role_translation_id_for(
                         subscription_a(), 1, EntitlementRoleTranslationAction::revoke_role)));
    CHECK(grant != grant_a());
    CHECK(grant != grant_b());

    // Subscribe digest binds the optional role binding; absent binding keeps the legacy
    // canonical fields (round-tripping to the same digest).
    const auto plain = subscribe_request();
    {
        auto bound = plain;
        bound.role_binding = binding_a();
        const auto bound_digest = require_digest(digest_subscribe_entitlement(bound));
        CHECK(bound_digest != plain.digest);
        bound.digest = bound_digest;
        CHECK(validate_subscribe_entitlement_request(bound).has_value());

        auto other_world = bound;
        other_world.role_binding = EntitlementRoleBinding{world_b(), "pro_member"};
        const auto other_world_digest =
            require_digest(digest_subscribe_entitlement(other_world));
        CHECK(other_world_digest != bound_digest);

        auto other_role = bound;
        other_role.role_binding = EntitlementRoleBinding{world_a(), "scale_member"};
        const auto other_role_digest =
            require_digest(digest_subscribe_entitlement(other_role));
        CHECK(other_role_digest != bound_digest);
        CHECK(other_role_digest != other_world_digest);

        auto cleared = bound;
        cleared.role_binding.reset();
        cleared.digest = require_digest(digest_subscribe_entitlement(cleared));
        CHECK(cleared.digest == plain.digest);

        auto stale = bound;
        stale.digest = plain.digest;
        check_error(validate_subscribe_entitlement_request(stale),
                    "entitlement.identity_conflict");

        auto bad_role = bound;
        bad_role.role_binding = EntitlementRoleBinding{world_a(), "owner"};
        bad_role.digest = require_digest(digest_subscribe_entitlement(bad_role));
        check_error(validate_subscribe_entitlement_request(bad_role),
                    "entitlement.invalid_role");

        auto nil_world = bound;
        nil_world.role_binding = EntitlementRoleBinding{world::WorldId{}, "pro_member"};
        nil_world.digest = require_digest(digest_subscribe_entitlement(nil_world));
        check_error(validate_subscribe_entitlement_request(nil_world),
                    "entitlement.invalid_world");
    }
}

TEST_CASE("entitlement role translation row and request validation", "[entitlement]") {
    const auto valid = valid_role_translation();
    CHECK(validate_entitlement_role_translation_row(valid).has_value());

    // Pending shape.
    {
        auto tr = valid;
        tr.status = EntitlementTranslationStatus::pending;
        CHECK(validate_entitlement_role_translation_row(tr).has_value());
        tr.error_code = "world.permission_denied";
        check_error(validate_entitlement_role_translation_row(tr), "entitlement.invalid_row");
        tr.error_code.clear();
        tr.applied_at_ms = 1000;
        check_error(validate_entitlement_role_translation_row(tr), "entitlement.invalid_row");
    }
    // Applied shape: evidence required, error code absent, timestamps within row bounds.
    {
        auto tr = valid;
        tr.status = EntitlementTranslationStatus::applied;
        tr.applied_at_ms = 1000;
        CHECK(validate_entitlement_role_translation_row(tr).has_value());
        tr.applied_at_ms.reset();
        check_error(validate_entitlement_role_translation_row(tr), "entitlement.invalid_row");
        tr.applied_at_ms = 1000;
        tr.error_code = "world.role_not_found";
        check_error(validate_entitlement_role_translation_row(tr), "entitlement.invalid_row");
        tr.error_code.clear();
        tr.applied_at_ms = 999;
        check_error(validate_entitlement_role_translation_row(tr), "entitlement.invalid_row");
        tr.applied_at_ms = 1001;
        tr.updated_at_ms = 1000;
        check_error(validate_entitlement_role_translation_row(tr), "entitlement.invalid_row");
    }
    // Blocked shape.
    {
        auto tr = valid;
        tr.status = EntitlementTranslationStatus::blocked;
        tr.error_code = "world.role_not_found";
        CHECK(validate_entitlement_role_translation_row(tr).has_value());
        tr.error_code.clear();
        check_error(validate_entitlement_role_translation_row(tr), "entitlement.invalid_row");
        tr.error_code = "Bad Code";
        check_error(validate_entitlement_role_translation_row(tr), "entitlement.invalid_row");
        tr.error_code = "world.role_not_found";
        tr.applied_at_ms = 1000;
        check_error(validate_entitlement_role_translation_row(tr), "entitlement.invalid_row");
        tr.applied_at_ms.reset();
        tr.updated_at_ms = 999;
        check_error(validate_entitlement_role_translation_row(tr), "entitlement.invalid_row");
    }
    // Identity, vocabulary and bounded fields.
    {
        auto tr = valid;
        tr.role_translation_id = EntitlementRoleTranslationId{};
        check_error(validate_entitlement_role_translation_row(tr), "entitlement.invalid_row");
        tr = valid;
        tr.world = world::WorldId{};
        check_error(validate_entitlement_role_translation_row(tr), "entitlement.invalid_row");
        tr = valid;
        tr.grant_id = world::GrantId{};
        check_error(validate_entitlement_role_translation_row(tr), "entitlement.invalid_row");
        tr = valid;
        tr.principal = PrincipalId{};
        check_error(validate_entitlement_role_translation_row(tr), "entitlement.invalid_row");
        tr = valid;
        tr.role_name = "owner";
        check_error(validate_entitlement_role_translation_row(tr), "entitlement.invalid_row");
        tr = valid;
        tr.action = static_cast<EntitlementRoleTranslationAction>(9);
        check_error(validate_entitlement_role_translation_row(tr), "entitlement.invalid_row");
        tr = valid;
        tr.unit.clear();
        check_error(validate_entitlement_role_translation_row(tr), "entitlement.invalid_row");
        tr = valid;
        tr.revision = 0;
        check_error(validate_entitlement_role_translation_row(tr), "entitlement.invalid_row");
        tr = valid;
        tr.request_digest = cell::RequestDigest{};
        check_error(validate_entitlement_role_translation_row(tr), "entitlement.invalid_row");
        tr = valid;
        tr.status = static_cast<EntitlementTranslationStatus>(9);
        check_error(validate_entitlement_role_translation_row(tr), "entitlement.invalid_row");
    }
    // A subscription row carrying a role binding validates like its components.
    {
        auto sub = valid_subscription();
        CHECK(validate_entitlement_subscription_row(sub).has_value());
        sub.role = binding_a();
        CHECK(validate_entitlement_subscription_row(sub).has_value());
        sub.role = EntitlementRoleBinding{world_a(), "owner"};
        check_error(validate_entitlement_subscription_row(sub), "entitlement.invalid_role");
        sub.role = EntitlementRoleBinding{world::WorldId{}, "pro_member"};
        check_error(validate_entitlement_subscription_row(sub), "entitlement.invalid_world");
    }

    // Role read requests.
    {
        ListEntitlementSubscriptionRoleTranslationsRequest request;
        request.tenant = tenant_a();
        request.subscription = subscription_a();
        request.actor = principal_a();
        CHECK(validate_list_entitlement_subscription_role_translations_request(request)
                  .has_value());
        request.subscription = EntitlementSubscriptionId{};
        check_error(validate_list_entitlement_subscription_role_translations_request(request),
                    "entitlement.invalid_subscription");
        request.subscription = subscription_a();
        request.limit = 0;
        check_error(validate_list_entitlement_subscription_role_translations_request(request),
                    "entitlement.invalid_page");
        request.limit = max_entitlement_translation_page + 1;
        check_error(validate_list_entitlement_subscription_role_translations_request(request),
                    "entitlement.invalid_page");
        request.limit = 10;
        request.after_revision = 0;
        check_error(validate_list_entitlement_subscription_role_translations_request(request),
                    "entitlement.invalid_cursor");
        request.after_revision = 3;
        request.actor = PrincipalId{};
        check_error(validate_list_entitlement_subscription_role_translations_request(request),
                    "entitlement.invalid_actor");
        request.actor = principal_a();
        request.tenant = cell::TenantId{};
        check_error(validate_list_entitlement_subscription_role_translations_request(request),
                    "entitlement.invalid_tenant");
    }
    {
        ListEntitlementRoleTranslationsRequest request;
        request.tenant = tenant_a();
        request.status = EntitlementTranslationStatus::blocked;
        request.actor = principal_a();
        CHECK(validate_list_entitlement_role_translations_request(request).has_value());
        request.status = static_cast<EntitlementTranslationStatus>(9);
        check_error(validate_list_entitlement_role_translations_request(request),
                    "entitlement.invalid_status");
        request.status.reset();
        request.limit = 0;
        check_error(validate_list_entitlement_role_translations_request(request),
                    "entitlement.invalid_page");
        request.limit = max_entitlement_translation_page + 1;
        check_error(validate_list_entitlement_role_translations_request(request),
                    "entitlement.invalid_page");
        request.limit = 10;
        request.after_translation = EntitlementRoleTranslationId{};
        check_error(validate_list_entitlement_role_translations_request(request),
                    "entitlement.invalid_cursor");
        request.after_translation.reset();
        request.actor = PrincipalId{};
        check_error(validate_list_entitlement_role_translations_request(request),
                    "entitlement.invalid_actor");
    }
    // Role prepare / complete requests.
    {
        PrepareEntitlementRoleTranslationsRequest request;
        request.tenant = tenant_a();
        request.actor = principal_a();
        CHECK(validate_prepare_entitlement_role_translations_request(request).has_value());
        request.limit = 0;
        check_error(validate_prepare_entitlement_role_translations_request(request),
                    "entitlement.invalid_page");
        request.limit = max_entitlement_translation_batch + 1;
        check_error(validate_prepare_entitlement_role_translations_request(request),
                    "entitlement.invalid_page");
        request.limit = 4;
        request.actor = PrincipalId{};
        check_error(validate_prepare_entitlement_role_translations_request(request),
                    "entitlement.invalid_actor");
    }
    {
        CompleteEntitlementRoleTranslationRequest request;
        request.tenant = tenant_a();
        request.translation = role_translation_a();
        request.applied = true;
        CHECK(validate_complete_entitlement_role_translation_request(request).has_value());
        request.error_code = "world.permission_denied";
        check_error(validate_complete_entitlement_role_translation_request(request),
                    "entitlement.invalid_completion");
        request.applied = false;
        request.error_code = "world.permission_denied";
        CHECK(validate_complete_entitlement_role_translation_request(request).has_value());
        request.error_code.clear();
        check_error(validate_complete_entitlement_role_translation_request(request),
                    "entitlement.invalid_completion");
        request.error_code = "Bad Code";
        check_error(validate_complete_entitlement_role_translation_request(request),
                    "entitlement.invalid_completion");
        request.error_code = "world.role_not_found";
        request.translation = EntitlementRoleTranslationId{};
        check_error(validate_complete_entitlement_role_translation_request(request),
                    "entitlement.invalid_translation");
    }
}
