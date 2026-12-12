// OLY · cell_svc: N1 vertical slice over the real PostgreSQL CellStore candidate.
#include "oly/cell_svc/cell_service.hpp"

#include "oly/core/ulid.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace oly::cell_svc {
using namespace oly::cell; // Cell contracts are the vocabulary of this slice.
namespace {

constexpr std::size_t max_fact_payload = 4 * 1024 * 1024;
constexpr std::size_t max_canonical_input = 1024 * 1024;
constexpr std::uint64_t default_creator_permissions = 0x1ff;
constexpr std::uint64_t forbidden_permission_bit = 1ull << 63;

std::vector<std::byte> bytes_of(std::string_view text) {
    std::vector<std::byte> bytes;
    bytes.resize(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) bytes[i] = static_cast<std::byte>(text[i]);
    return bytes;
}

template <typename Id>
std::vector<std::byte> id_bytes(const Id& id) {
    const auto& bytes = id.bytes();
    return std::vector<std::byte>(bytes.begin(), bytes.end());
}

std::vector<std::byte> decimal_bytes(std::int64_t value) {
    return bytes_of(std::to_string(value));
}

Result<std::int64_t> add_ms(std::int64_t base, std::int64_t delta) {
    if (base < 0 || delta <= 0 || base > std::numeric_limits<std::int64_t>::max() - delta) {
        return unexpected(err("cell.invalid_options", "time window overflow"));
    }
    return base + delta;
}

std::int64_t command_issued_at(const CommandId& command) {
    return static_cast<std::int64_t>(Ulid::from_bytes(command.bytes()).timestamp_ms());
}

std::string acl_digest_value(const std::vector<AclChange>& acl) {
    std::vector<std::pair<PrincipalId, std::uint64_t>> sorted;
    sorted.reserve(acl.size());
    for (const auto& entry : acl) sorted.emplace_back(entry.principal, entry.permissions);
    std::sort(sorted.begin(), sorted.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    std::string text;
    for (const auto& [principal, permissions] : sorted) {
        text += principal.str();
        text.push_back(':');
        text += std::to_string(permissions);
        text.push_back(';');
    }
    return text;
}

Result<void> validate_options(const CellServiceOptions& options) {
    if (options.signing_key.generation.value <= 0 ||
        options.signing_key.secret == std::array<std::byte, 32>{} ||
        options.signing_key.issue_from.value < 0 ||
        options.signing_key.issue_until <= options.signing_key.issue_from ||
        options.signing_key.max_window_ms <= 0 || options.max_append_attempts == 0 ||
        options.identity_window_ms <= 0 ||
        options.identity_window_ms > options.signing_key.max_window_ms ||
        options.receipt_retention_ms <= 0 ||
        (options.bootstrap_authority &&
         (options.issuer_key_reference.empty() || options.issuer_key_reference.size() > 256))) {
        return unexpected(err("cell.invalid_options", "invalid CellService options"));
    }
    return {};
}

struct IssuedIdentity {
    CommandIdentity identity;
    UnixMillis admission_until;
};

Result<IssuedIdentity> issue_for(const CellServiceOptions& options, const CommandKey& key,
                                 std::int64_t issued_at) {
    auto admission_until = add_ms(issued_at, options.identity_window_ms);
    if (!admission_until) return unexpected(admission_until.error());
    auto identity = issue_identity(key, UnixMillis{issued_at}, UnixMillis{*admission_until},
                                   options.signing_key);
    if (!identity) return unexpected(identity.error());
    return IssuedIdentity{std::move(identity.value()), UnixMillis{*admission_until}};
}

Result<AppendResult> append_result_from(Receipt receipt, CommitEvidence evidence, bool replayed,
                                        std::uint32_t attempts) {
    if (receipt.state != CommandState::committed) {
        return unexpected(err("cell.command_not_committed", "terminal command is not committed"));
    }
    if (!receipt.result_version) {
        return unexpected(err("cell.storage_corrupt", "committed receipt lacks result version"));
    }
    const StreamVersion version = *receipt.result_version;
    AppendResult result;
    result.receipt = std::move(receipt);
    result.version = version;
    result.evidence = std::move(evidence);
    result.replayed = replayed;
    result.attempts = attempts;
    return result;
}

} // namespace

struct CellService::Impl {
    explicit Impl(CellServiceOptions options_in) : options(std::move(options_in)) {}

    template <typename Id>
    Id next_id() {
        std::lock_guard<std::mutex> lock(id_mutex);
        return Id::from_bytes(ids.next().bytes());
    }

    CellServiceOptions options;
    std::unique_ptr<PostgresCellStore> store;
    std::mutex id_mutex;
    UlidFactory ids;
};

CellService::CellService(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
CellService::~CellService() = default;

Result<std::unique_ptr<CellService>> CellService::open(CellServiceOptions options) {
    auto valid = validate_options(options);
    if (!valid) return unexpected(valid.error());
    auto impl = std::make_unique<Impl>(std::move(options));
    auto store = PostgresCellStore::open(impl->options.store);
    if (!store) return unexpected(store.error());
    impl->store = std::move(*store);
    return std::unique_ptr<CellService>(new CellService(std::move(impl)));
}

GenesisOutcome CellService::create_stream(const CreateStreamRequest& request) {
    if (request.stream.tenant.is_nil() || request.stream.stream.is_nil() ||
        request.creator.is_nil() || request.owner_cell.is_nil() ||
        request.owner_epoch.value <= 0 || request.genesis_kind.empty() ||
        request.genesis_kind.size() > 128 || request.state_schema == 0 ||
        request.genesis_payload.size() > max_fact_payload ||
        request.current_state.size() > max_fact_payload ||
        request.canonical_input.size() > max_canonical_input) {
        return NotCommitted{err("cell.invalid_genesis")};
    }
    if (impl_->options.bootstrap_authority) {
        auto ensured = impl_->store->ensure_authority(
            partition_for(request.stream), request.owner_cell, request.owner_epoch,
            request.stream.tenant, impl_->options.signing_key,
            impl_->options.issuer_key_reference);
        if (!ensured) return NotCommitted{std::move(ensured.error())};
    }

    std::vector<AclChange> acl = request.initial_acl;
    if (acl.empty()) acl.push_back({request.creator, default_creator_permissions});

    const CommandId command =
        request.command.is_nil() ? impl_->next_id<CommandId>() : request.command;
    const std::int64_t issued_at = command_issued_at(command);
    const CommandKey key{request.stream, request.creator, stream_genesis_action, command};
    auto issued = issue_for(impl_->options, key, issued_at);
    if (!issued) return NotCommitted{issued.error()};

    CanonicalRequest canonical{1, {}};
    canonical.fields.push_back({"acl", bytes_of(acl_digest_value(acl))});
    canonical.fields.push_back({"cell", id_bytes(request.owner_cell)});
    canonical.fields.push_back({"epoch", decimal_bytes(request.owner_epoch.value)});
    canonical.fields.push_back({"kind", bytes_of(request.genesis_kind)});
    canonical.fields.push_back({"payload", request.genesis_payload});
    canonical.fields.push_back({"state", request.current_state});
    canonical.fields.push_back({"state_schema", decimal_bytes(request.state_schema)});
    auto digest = digest_request(key, canonical);
    if (!digest) return NotCommitted{digest.error()};

    auto retain_until = add_ms(issued_at, impl_->options.receipt_retention_ms);
    if (!retain_until) return NotCommitted{retain_until.error()};

    GenesisRequest genesis;
    genesis.identity = std::move(issued->identity);
    genesis.digest = digest.value();
    genesis.stream = request.stream;
    genesis.owner_cell = request.owner_cell;
    genesis.owner_epoch = request.owner_epoch;
    genesis.initial_acl = std::move(acl);
    genesis.state_schema = request.state_schema;
    genesis.current_state = request.current_state;
    genesis.genesis_fact.event = impl_->next_id<EventId>();
    genesis.genesis_fact.schema_version = 1;
    genesis.genesis_fact.kind = request.genesis_kind;
    genesis.genesis_fact.payload = request.genesis_payload;
    genesis.canonical_input =
        request.canonical_input.empty() ? request.genesis_payload : request.canonical_input;
    genesis.retain_until = UnixMillis{*retain_until};
    return impl_->store->create_stream(genesis);
}

namespace {

// Both service commands keep identity/digest/event outside the version retry loop.
AppendOutcome execute_append(const CellServiceOptions& options, PostgresCellStore& store,
                             const AppendMessageRequest& request,
                             const CanonicalRequest& canonical,
                             const std::vector<AclChange>& acl = {}) {
    const CommandId command = request.command;
    const std::int64_t issued_at = command_issued_at(command);
    const CommandKey key{request.stream, request.sender, request.action, command};
    auto issued = issue_for(options, key, issued_at);
    if (!issued) return NotCommitted{issued.error()};

    auto digest = digest_request(key, canonical);
    if (!digest) return NotCommitted{digest.error()};

    auto retain_until = add_ms(issued_at, options.receipt_retention_ms);
    if (!retain_until) return NotCommitted{retain_until.error()};
    const EventId event_id = EventId::from_bytes(command.bytes());
    const std::vector<std::byte> canonical_input =
        request.canonical_input.empty() ? request.payload : request.canonical_input;

    Error last_conflict;
    for (std::uint32_t attempt = 1; attempt <= options.max_append_attempts; ++attempt) {
        auto authority = store.authority(request.stream, request.sender,
                                         request.required_permissions);
        if (!authority) return NotCommitted{authority.error()};

        AdmissionRequest admission;
        admission.identity = issued->identity;
        admission.digest = digest.value();
        admission.guard = {authority->snapshot.owner.partition, authority->snapshot.owner.epoch,
                           authority->snapshot.version, request.required_permissions};
        admission.now = UnixMillis{issued_at};
        admission.execution_deadline = issued->admission_until;
        admission.canonical_input = canonical_input;

        auto admitted = store.admit(admission);
        if (std::holds_alternative<UnknownCommit>(admitted)) {
            return std::get<UnknownCommit>(std::move(admitted));
        }
        if (std::holds_alternative<NotCommitted>(admitted)) {
            auto not_committed = std::get<NotCommitted>(std::move(admitted));
            if (not_committed.reason.code == "cell.version_conflict") {
                last_conflict = std::move(not_committed.reason);
                continue;
            }
            return not_committed;
        }

        auto admitted_receipt = std::get<ConfirmedReceipt>(std::move(admitted));
        if (is_terminal(admitted_receipt.receipt.state)) {
            auto result = append_result_from(std::move(admitted_receipt.receipt),
                                             std::move(admitted_receipt.evidence),
                                             admitted_receipt.replayed, attempt);
            if (!result) return NotCommitted{result.error()};
            return *result;
        }

        CommitBatch batch;
        batch.identity = issued->identity;
        batch.digest = digest.value();
        batch.guard = {authority->snapshot.owner.partition, authority->snapshot.owner.epoch,
                       authority->snapshot.version, request.required_permissions};
        batch.now = UnixMillis{issued_at};
        batch.terminal_state = CommandState::committed;
        batch.result_code = "ok";
        batch.result = request.payload;
        batch.retain_until = UnixMillis{*retain_until};
        batch.lifecycle = Lifecycle::active;
        batch.current_state = {};
        FactDraft fact;
        fact.event = event_id;
        fact.schema_version = 1;
        fact.kind = request.kind;
        fact.payload = request.payload;
        batch.facts.push_back(std::move(fact));
        batch.acl = acl;

        auto committed = store.commit(batch);
        if (std::holds_alternative<UnknownCommit>(committed)) {
            return std::get<UnknownCommit>(std::move(committed));
        }
        if (std::holds_alternative<NotCommitted>(committed)) {
            auto not_committed = std::get<NotCommitted>(std::move(committed));
            if (not_committed.reason.code == "cell.version_conflict") {
                last_conflict = std::move(not_committed.reason);
                continue;
            }
            return not_committed;
        }
        auto confirmed = std::get<ConfirmedReceipt>(std::move(committed));
        auto result = append_result_from(std::move(confirmed.receipt),
                                         std::move(confirmed.evidence),
                                         admitted_receipt.replayed || confirmed.replayed, attempt);
        if (!result) return NotCommitted{result.error()};
        return *result;
    }

    if (last_conflict.code.empty()) {
        return NotCommitted{err("cell.retry_budget_exhausted", "append version retry budget exhausted")};
    }
    last_conflict.message = "append retry budget exhausted after " +
                            std::to_string(options.max_append_attempts) + " attempts";
    return NotCommitted{std::move(last_conflict)};
}

} // namespace

AppendOutcome CellService::append_message(const AppendMessageRequest& request) {
    if (request.stream.tenant.is_nil() || request.stream.stream.is_nil() ||
        request.sender.is_nil() || request.action.empty() || request.action.size() > 128 ||
        request.kind.empty() || request.kind.size() > 128 ||
        request.payload.size() > max_fact_payload ||
        request.canonical_input.size() > max_canonical_input ||
        request.required_permissions == 0 ||
        (request.required_permissions & forbidden_permission_bit) != 0) {
        return NotCommitted{err("cell.invalid_command", "invalid append request")};
    }
    auto effective = request;
    if (effective.command.is_nil()) effective.command = impl_->next_id<CommandId>();
    effective.required_permissions |= message_write_permission;
    CanonicalRequest canonical{1, {}};
    canonical.fields.push_back({"kind", bytes_of(request.kind)});
    canonical.fields.push_back({"payload", request.payload});
    return execute_append(impl_->options, *impl_->store, effective, canonical);
}

AppendOutcome CellService::change_member(const ChangeMemberRequest& request) {
    if (request.stream.tenant.is_nil() || request.stream.stream.is_nil() ||
        request.actor.is_nil() || request.member.is_nil() || request.command.is_nil() ||
        (request.permissions & forbidden_permission_bit) != 0) {
        return NotCommitted{err("cell.invalid_command", "invalid member change request")};
    }
    const std::vector<AclChange> acl{{request.member, request.permissions}};
    // A stable, unambiguous representation is both the audit fact/result and inbox input.
    // Digest binds the actual ACL mutation rather than caller-supplied descriptive bytes.
    const auto payload = bytes_of(acl_digest_value(acl));
    AppendMessageRequest append;
    append.stream = request.stream;
    append.sender = request.actor;
    append.command = request.command;
    append.required_permissions = member_manage_permission;
    append.action = member_change_action;
    append.kind = default_member_changed_kind;
    append.payload = payload;
    CanonicalRequest canonical{1, {}};
    canonical.fields.push_back({"acl", payload});
    canonical.fields.push_back({"kind", bytes_of(append.kind)});
    return execute_append(impl_->options, *impl_->store, append, canonical, acl);
}

Result<AuthorityRead> CellService::authority(const StreamKey& stream, PrincipalId reader,
                                             std::uint64_t required_permissions) {
    return impl_->store->authority(stream, reader, required_permissions);
}

Result<HistoryPage> CellService::get_history(const HistoryPageRequest& request) {
    return impl_->store->history(request);
}

Result<ReceiptLookup> CellService::get_receipt(const CommandIdentity& identity,
                                               PrincipalId reader) {
    return impl_->store->lookup(identity, reader);
}

} // namespace oly::cell_svc
