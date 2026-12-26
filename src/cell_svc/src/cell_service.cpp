// OLY · cell_svc: N1 vertical slice over the real PostgreSQL CellStore candidate.
#include "oly/cell_svc/cell_service.hpp"

#include "budget_service_impl.hpp"
#include "director_service_impl.hpp"
#include "entitlement_service_impl.hpp"
#include "memory_service_impl.hpp"
#include "timeline_service_impl.hpp"
#include "world_service_impl.hpp"

#include "oly/cell_svc/text_task.hpp"
#include "oly/core/ulid.hpp"
#include "oly/core/hash.hpp"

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

enum class PricedOperation { append_message, change_member, text_task };

bool pricing_name(std::string_view name, std::size_t maximum) {
    return !name.empty() && name.size() <= maximum &&
           std::all_of(name.begin(), name.end(), [](unsigned char c) {
               return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                      (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-';
           });
}

Result<void> validate_pricing(const CellServiceOptions& options) {
    if (!options.fixed_pricing) return {};
    const auto& schedule = options.fixed_pricing->schedule;
    if (schedule.empty() || schedule.front().from > options.signing_key.issue_from ||
        schedule.back().until < options.signing_key.issue_until) {
        return unexpected(err("cell.invalid_pricing", "schedule must cover signing issue interval"));
    }
    std::vector<const FixedChargeRule*> rules;
    for (std::size_t i = 0; i < schedule.size(); ++i) {
        const auto& window = schedule[i];
        if (window.from.value < 0 || window.until <= window.from ||
            (i != 0 && schedule[i - 1].until != window.from)) {
            return unexpected(err("cell.invalid_pricing", "pricing windows must be ordered and contiguous"));
        }
        for (const auto* rule : {&window.append_message, &window.change_member,
                                 window.text_task ? &*window.text_task : nullptr}) {
            if (!rule) continue;
            if (!pricing_name(rule->version, 128) || !pricing_name(rule->unit, 64) || rule->cost <= 0) {
                return unexpected(err("cell.invalid_pricing", "invalid fixed charge rule"));
            }
            for (const auto* previous : rules) {
                if (previous->version == rule->version &&
                    (previous->unit != rule->unit || previous->cost != rule->cost)) {
                    return unexpected(err("cell.invalid_pricing", "immutable rule version was repriced"));
                }
            }
            rules.push_back(rule);
        }
    }
    return {};
}

// Length framing and a domain tag bind every CommandKey component and fee item. This
// explicitly includes command (canonical request digests intentionally omit it).
TicketId charge_ticket(const CommandKey& key, const CanonicalRequest& fee) {
    auto bytes = bytes_of("oly.cell-svc.fixed-charge-ticket.v1");
    const auto append = [&bytes](const std::vector<std::byte>& value) {
        const auto size = static_cast<std::uint64_t>(value.size());
        for (int shift = 56; shift >= 0; shift -= 8) {
            bytes.push_back(static_cast<std::byte>((size >> shift) & 0xffu));
        }
        bytes.insert(bytes.end(), value.begin(), value.end());
    };
    append(id_bytes(key.resource.tenant));
    append(id_bytes(key.resource.stream));
    append(id_bytes(key.principal));
    append(bytes_of(key.action));
    append(id_bytes(key.command));
    for (const auto& field : fee.fields) {
        append(bytes_of(field.name));
        append(field.value);
    }
    const auto hash = sha256(bytes);
    std::array<std::byte, 16> ticket{};
    std::copy_n(hash.bytes.begin(), ticket.size(), ticket.begin());
    return TicketId::from_bytes(ticket);
}

Result<std::optional<ChargeReservation>> price_command(
    const CellServiceOptions& options, const CommandKey& key, PricedOperation operation,
    std::int64_t issued_at, CanonicalRequest& canonical) {
    if (!options.fixed_pricing) return std::optional<ChargeReservation>{};
    for (const auto& window : options.fixed_pricing->schedule) {
        if (issued_at < window.from.value || issued_at >= window.until.value) continue;
        const FixedChargeRule* rule = nullptr;
        std::string_view operation_name;
        switch (operation) {
        case PricedOperation::append_message:
            rule = &window.append_message;
            operation_name = "append_message";
            break;
        case PricedOperation::change_member:
            rule = &window.change_member;
            operation_name = "change_member";
            break;
        case PricedOperation::text_task:
            if (!window.text_task) return std::optional<ChargeReservation>{};
            rule = &*window.text_task;
            operation_name = "text_task";
            break;
        }
        CanonicalRequest fee{1, {}};
        fee.fields.push_back({"fee.operation", bytes_of(operation_name)});
        fee.fields.push_back({"fee.version", bytes_of(rule->version)});
        fee.fields.push_back({"fee.unit", bytes_of(rule->unit)});
        fee.fields.push_back({"fee.amount", decimal_bytes(rule->cost)});
        fee.fields.push_back({"fee.payer", id_bytes(key.principal)});
        canonical.fields.insert(canonical.fields.end(), fee.fields.begin(), fee.fields.end());
        return std::optional<ChargeReservation>{ChargeReservation{
            charge_ticket(key, fee), key.principal, rule->unit, rule->cost}};
    }
    return unexpected(err("cell.pricing_unavailable", "no fixed price for command issue time"));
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
    if (options.max_output_bytes_limit == 0 ||
        options.max_output_bytes_limit > max_text_task_output_bytes) {
        return unexpected(err("cell.invalid_options", "invalid text task output limit"));
    }
    if (options.text_task_partition &&
        options.text_task_partition->value >= cell::virtual_partition_count) {
        return unexpected(err("cell.invalid_options", "text task partition out of range"));
    }
    for (const auto* name : {&options.text_task_provider, &options.text_task_model,
                             &options.text_task_config_version}) {
        if (!name->empty() && !pricing_name(*name, max_text_task_name_bytes)) {
            return unexpected(err("cell.invalid_options", "invalid text task configuration"));
        }
    }
    if (!options.text_task_provider.empty() && !options.text_task_model.empty() &&
        !options.text_task_config_version.empty() &&
        options.receipt_retention_ms > max_text_task_receipt_retention_ms) {
        return unexpected(err("cell.invalid_options",
                              "text task receipt retention exceeds 30 days"));
    }
    return validate_pricing(options);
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
                             CanonicalRequest canonical, PricedOperation operation,
                             const std::vector<AclChange>& acl = {}) {
    const CommandId command = request.command;
    const std::int64_t issued_at = command_issued_at(command);
    const CommandKey key{request.stream, request.sender, request.action, command};
    auto issued = issue_for(options, key, issued_at);
    if (!issued) return NotCommitted{issued.error()};

    auto charge = price_command(options, key, operation, issued_at, canonical);
    if (!charge) return NotCommitted{charge.error()};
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
        if (*charge) {
            // Admission can already be accepted when quota fails here. Only the business
            // transaction reserves quota; a successful synchronous command leaves none held.
            batch.reservations.push_back(**charge);
            batch.settlements.push_back({(**charge).ticket, ReservationState::settled,
                                         (**charge).amount});
        }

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
    if (impl_->options.fixed_pricing && request.action != message_send_action) {
        return NotCommitted{err("cell.invalid_action", "priced append requires message.send")};
    }
    auto effective = request;
    if (effective.command.is_nil()) effective.command = impl_->next_id<CommandId>();
    effective.required_permissions |= message_write_permission;
    CanonicalRequest canonical{1, {}};
    canonical.fields.push_back({"kind", bytes_of(request.kind)});
    canonical.fields.push_back({"payload", request.payload});
    return execute_append(impl_->options, *impl_->store, effective, canonical,
                          PricedOperation::append_message);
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
    return execute_append(impl_->options, *impl_->store, append, canonical,
                          PricedOperation::change_member, acl);
}

SubmitTaskOutcome CellService::submit_text_task(const SubmitTextTaskRequest& request) {
    if (request.stream.tenant.is_nil() || request.stream.stream.is_nil() ||
        request.principal.is_nil() || request.command.is_nil() ||
        request.prompt.empty() || request.prompt.size() > max_text_task_prompt_bytes ||
        request.max_output_bytes == 0 ||
        request.max_output_bytes > max_text_task_output_bytes) {
        return NotCommitted{err("cell.invalid_text_task", "invalid text task request")};
    }
    // Server-fixed supplier identity. A partially configured or unconfigured service
    // fails closed before issuing an identity or touching storage.
    const CellServiceOptions& options = impl_->options;
    if (options.text_task_provider.empty() || options.text_task_model.empty() ||
        options.text_task_config_version.empty()) {
        return NotCommitted{err("cell.text_task_unconfigured",
                                "text task provider/model/config_version is not configured")};
    }
    if (request.max_output_bytes > options.max_output_bytes_limit) {
        return NotCommitted{err("cell.invalid_text_task",
                                "max_output_bytes exceeds the configured server limit")};
    }
    if (options.text_task_partition &&
        partition_for(request.stream) != *options.text_task_partition) {
        return NotCommitted{err("cell.text_task_partition_mismatch",
                                "stream does not belong to the configured task partition")};
    }
    // The envelope carries a bounded executor retention horizon derived from this option.
    if (options.receipt_retention_ms <= 0 ||
        options.receipt_retention_ms > max_text_task_receipt_retention_ms) {
        return NotCommitted{err("cell.invalid_text_task",
                                "receipt retention exceeds the text task bound")};
    }

    // Identity/digest/IDs stay fixed across version retries; only the authority guard is
    // refreshed. Command issue time is the same trusted clock used by append admissions.
    const std::int64_t issued_at = command_issued_at(request.command);
    const CommandKey key{request.stream, request.principal, model_text_action, request.command};
    auto issued = issue_for(options, key, issued_at);
    if (!issued) return NotCommitted{issued.error()};

    CanonicalRequest canonical{1, {}};
    canonical.fields.push_back({"config_version", bytes_of(options.text_task_config_version)});
    canonical.fields.push_back({"max_output_bytes", decimal_bytes(request.max_output_bytes)});
    canonical.fields.push_back({"model", bytes_of(options.text_task_model)});
    canonical.fields.push_back({"prompt", bytes_of(request.prompt)});
    canonical.fields.push_back({"provider", bytes_of(options.text_task_provider)});
    // Like execute_append, appending the fee before digesting binds any configured fixed
    // text_task price into the persisted request digest. An unpriced window appends nothing.
    auto charge = price_command(options, key, PricedOperation::text_task, issued_at, canonical);
    if (!charge) return NotCommitted{charge.error()};
    auto digest = digest_request(key, canonical);
    if (!digest) return NotCommitted{digest.error()};

    const TaskId task_id = impl_->next_id<TaskId>();
    Error last_conflict;
    for (std::uint32_t attempt = 1; attempt <= options.max_append_attempts; ++attempt) {
        auto authority = impl_->store->authority(request.stream, request.principal,
                                                 message_write_permission);
        if (!authority) return NotCommitted{authority.error()};

        const CommitGuard guard{authority->snapshot.owner.partition,
                                authority->snapshot.owner.epoch, authority->snapshot.version,
                                message_write_permission};
        // Trusted server-side derivations (not client request fields, not in the digest):
        // the accepting guard and the bounded executor retention horizon.
        TextTaskEnvelope envelope;
        envelope.origin = issued->identity;
        envelope.digest = digest.value();
        envelope.prompt = request.prompt;
        envelope.max_output_bytes = request.max_output_bytes;
        envelope.provider = options.text_task_provider;
        envelope.model = options.text_task_model;
        envelope.config_version = options.text_task_config_version;
        envelope.required_permissions = message_write_permission;
        envelope.admission_guard = guard;
        envelope.receipt_retention_ms = options.receipt_retention_ms;
        auto encoded = encode_text_task_envelope(envelope);
        if (!encoded) return NotCommitted{encoded.error()};

        AdmissionRequest admission;
        admission.identity = issued->identity;
        admission.digest = digest.value();
        admission.guard = guard;
        admission.now = UnixMillis{issued_at};
        // The identity window limits new admission only. Accepted text tasks have no
        // business execution deadline and must remain claimable after that window.
        admission.execution_deadline = std::nullopt;
        // The inbox keeps the canonical request bytes; the task keeps the same versioned
        // envelope as its opaque input. They are independent persisted columns.
        admission.canonical_input = *encoded;
        AdmissionRequest::TaskAdmission task;
        task.task = task_id;
        task.ready_at = UnixMillis{issued_at};
        task.ticket = std::nullopt;
        task.input_schema = 1;
        task.input = *encoded;
        if (*charge) {
            task.ticket = (**charge).ticket;
            admission.charge = **charge;
        }
        admission.task = std::move(task);

        auto admitted = impl_->store->admit(admission);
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

        auto confirmed = std::get<ConfirmedReceipt>(std::move(admitted));
        if (!confirmed.task) {
            // A task-bearing admission must return its task on both fresh insert and replay.
            return NotCommitted{err("cell.storage_corrupt",
                                    "task admission returned no task record")};
        }
        SubmitTaskResult result;
        result.receipt = std::move(confirmed.receipt);
        result.evidence = std::move(confirmed.evidence);
        result.replayed = confirmed.replayed;
        result.task = std::move(confirmed.task);
        return result;
    }

    if (last_conflict.code.empty()) {
        return NotCommitted{err("cell.retry_budget_exhausted",
                                "task admission retry budget exhausted")};
    }
    last_conflict.message = "task admission retry budget exhausted after " +
                            std::to_string(options.max_append_attempts) + " attempts";
    return NotCommitted{std::move(last_conflict)};
}

CancelCommandOutcome CellService::cancel_submitted_command(
    const CancelSubmittedCommandRequest& request) {
    const PrincipalId actor = request.actor.is_nil() ? request.principal : request.actor;
    if (request.stream.tenant.is_nil() || request.stream.stream.is_nil() ||
        request.principal.is_nil() || actor.is_nil() || request.command.is_nil() ||
        request.action.empty() || request.action.size() > 128) {
        return NotCommitted{err("cell.invalid_cancel", "invalid command cancel request")};
    }
    const auto required = actor == request.principal ? message_write_permission
                                                      : member_manage_permission;
    auto authority = impl_->store->authority(request.stream, actor, required);
    if (!authority) return NotCommitted{authority.error()};

    cell::CancelCommandRequest cancel;
    cancel.key = {request.stream, request.principal, request.action, request.command};
    cancel.actor = actor;
    cancel.owner_epoch = authority->snapshot.owner.epoch;
    cancel.required_permissions = required;
    cancel.retention_ms = impl_->options.receipt_retention_ms;

    auto outcome = impl_->store->cancel_command(cancel);
    if (auto* confirmed = std::get_if<cell::ConfirmedReceipt>(&outcome)) {
        CancelTextTaskResult result;
        result.receipt = confirmed->receipt;
        result.evidence = confirmed->evidence;
        result.replayed = confirmed->replayed;
        return result;
    }
    if (auto* rejected = std::get_if<cell::NotCommitted>(&outcome)) return *rejected;
    return std::get<cell::UnknownCommit>(std::move(outcome));
}

CancelTextTaskOutcome CellService::cancel_text_task(const CancelTextTaskRequest& request) {
    CancelSubmittedCommandRequest cancel;
    cancel.stream = request.stream;
    cancel.principal = request.principal;
    cancel.action = model_text_action;
    cancel.command = request.command;
    cancel.actor = request.principal;
    return cancel_submitted_command(cancel);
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

Result<ReceiptLookup> CellService::lookup_text_task_receipt(const StreamKey& stream,
                                                            PrincipalId principal,
                                                            const CommandId& command,
                                                            PrincipalId reader) {
    if (stream.tenant.is_nil() || stream.stream.is_nil() || principal.is_nil() ||
        command.is_nil() || reader.is_nil()) {
        return unexpected(err("cell.invalid_command", "invalid text task receipt lookup"));
    }
    // The admitted identity is a deterministic function of the command key, the command
    // timestamp and the trusted signing key, so re-issuing from the same stored command
    // reproduces the exact identity the submit path admitted (no new randomness).
    const std::int64_t issued_at = command_issued_at(command);
    const CommandKey key{stream, principal, model_text_action, command};
    auto issued = issue_for(impl_->options, key, issued_at);
    if (!issued) return unexpected(issued.error());
    return impl_->store->lookup(issued->identity, reader);
}

std::uint32_t CellService::text_task_max_output_bytes() const noexcept {
    return impl_->options.max_output_bytes_limit;
}

bool CellService::text_tasks_enabled() const noexcept {
    const auto& options = impl_->options;
    return !options.text_task_provider.empty() && !options.text_task_model.empty() &&
           !options.text_task_config_version.empty();
}

WorldCreateOutcome CellService::create_world(const CreateWorldRequest& request) {
    return detail::execute_create_world(impl_->options, *impl_->store, impl_->ids,
                                        impl_->id_mutex, request);
}

WorldCommandOutcome CellService::publish_world_role(const PublishWorldRoleRequest& request) {
    return detail::execute_publish_world_role(impl_->options, *impl_->store, impl_->ids,
                                              impl_->id_mutex, request);
}

WorldCommandOutcome CellService::issue_world_grant(const IssueWorldGrantRequest& request) {
    return detail::execute_issue_world_grant(impl_->options, *impl_->store, impl_->ids,
                                             impl_->id_mutex, request);
}

WorldCommandOutcome CellService::revoke_world_grant(const RevokeWorldGrantRequest& request) {
    return detail::execute_revoke_world_grant(impl_->options, *impl_->store, impl_->ids,
                                              impl_->id_mutex, request);
}

WorldCommandOutcome CellService::add_world_owner(const AddWorldOwnerRequest& request) {
    return detail::execute_add_world_owner(impl_->options, *impl_->store, impl_->ids,
                                           impl_->id_mutex, request);
}

WorldCommandOutcome CellService::remove_world_owner(const RemoveWorldOwnerRequest& request) {
    return detail::execute_remove_world_owner(impl_->options, *impl_->store, impl_->ids,
                                              impl_->id_mutex, request);
}

WorldCommandOutcome CellService::set_world_lifecycle(const SetWorldLifecycleRequest& request) {
    return detail::execute_set_world_lifecycle(impl_->options, *impl_->store, impl_->ids,
                                               impl_->id_mutex, request);
}

Result<world::WorldView> CellService::get_world(const WorldReadRequest& request) {
    return detail::read_world(*impl_->store, request);
}

Result<world::WorldPage> CellService::list_worlds(const ListWorldsRequest& request) {
    return detail::list_worlds(*impl_->store, request);
}

Result<world::RolePage> CellService::list_world_roles(
    const ListWorldRolesRequest& request) {
    return detail::read_world_roles(*impl_->store, request);
}

Result<world::GrantPage> CellService::list_world_grants(
    const ListWorldGrantsRequest& request) {
    return detail::read_world_grants(*impl_->store, request);
}

Result<world::OwnerPage> CellService::list_world_owners(
    const ListWorldOwnersRequest& request) {
    return detail::read_world_owners(*impl_->store, request);
}

WorldCommandOutcome CellService::create_scene(const CreateSceneRequest& request) {
    return detail::execute_create_scene(impl_->options, *impl_->store, impl_->ids,
                                        impl_->id_mutex, request);
}

WorldCommandOutcome CellService::update_scene(const UpdateSceneRequest& request) {
    return detail::execute_update_scene(impl_->options, *impl_->store, impl_->ids,
                                        impl_->id_mutex, request);
}

WorldCommandOutcome CellService::set_scene_lifecycle(const SetSceneLifecycleRequest& request) {
    return detail::execute_set_scene_lifecycle(impl_->options, *impl_->store, impl_->ids,
                                               impl_->id_mutex, request);
}

WorldCommandOutcome CellService::grant_scene_visitor(const GrantSceneVisitorRequest& request) {
    return detail::execute_grant_scene_visitor(impl_->options, *impl_->store, impl_->ids,
                                               impl_->id_mutex, request);
}

WorldCommandOutcome CellService::revoke_scene_visitor(const RevokeSceneVisitorRequest& request) {
    return detail::execute_revoke_scene_visitor(impl_->options, *impl_->store, impl_->ids,
                                                impl_->id_mutex, request);
}

scene::ScenePresenceOutcome CellService::enter_scene(const EnterSceneRequest& request) {
    return detail::execute_enter_scene(*impl_->store, request);
}

scene::SceneLeaveOutcome CellService::leave_scene(const LeaveSceneRequest& request) {
    return detail::execute_leave_scene(*impl_->store, request);
}

scene::ScenePresenceOutcome CellService::heartbeat_scene(const HeartbeatSceneRequest& request) {
    return detail::execute_heartbeat_scene(*impl_->store, request);
}

scene::SceneMessageOutcome CellService::send_scene_message(const SendSceneMessageRequest& request) {
    return detail::execute_send_scene_message(*impl_->store, request);
}

scene::SceneModerationOutcome CellService::moderate_scene_message(
    const ModerateSceneMessageRequest& request) {
    return detail::execute_moderate_scene_message(*impl_->store, request);
}

scene::SceneRetentionOutcome CellService::set_scene_retention(
    const SetSceneRetentionRequest& request) {
    return detail::execute_set_scene_retention(*impl_->store, request);
}

Result<scene::SceneView> CellService::get_scene(const SceneReadRequest& request) {
    return detail::read_scene(*impl_->store, request);
}

Result<scene::ScenePage> CellService::list_scenes(const SceneListRequest& request) {
    return detail::read_scenes(*impl_->store, request);
}

Result<scene::SceneParticipantPage> CellService::list_scene_participants(
    const SceneParticipantListRequest& request) {
    return detail::read_scene_participants(*impl_->store, request);
}

Result<scene::ScenePresencePage> CellService::list_scene_presence(
    const ScenePresenceListRequest& request) {
    return detail::read_scene_presence(*impl_->store, request);
}

Result<scene::SceneVisitorPage> CellService::list_scene_visitors(
    const SceneVisitorListRequest& request) {
    return detail::read_scene_visitors(*impl_->store, request);
}

Result<scene::SceneMessagePage> CellService::list_scene_messages(
    const SceneMessageReadRequest& request) {
    return detail::read_scene_messages(*impl_->store, request);
}

Result<scene::SceneRetentionPolicyView> CellService::get_scene_retention(
    const SceneRetentionQuery& request) {
    return detail::read_scene_retention(*impl_->store, request);
}

Result<scene::SceneModerationPage> CellService::list_scene_message_moderation(
    const SceneModerationQuery& request) {
    return detail::read_scene_message_moderation(*impl_->store, request);
}

MemoryPutOutcome CellService::put_memory_revision(const PutMemoryRevisionRequest& request) {
    return detail::execute_put_memory(impl_->options, request);
}

MemoryReviewOutcome CellService::review_memory(const ReviewMemoryRequest& request) {
    return detail::execute_review_memory(impl_->options, request);
}

MemoryRetentionOutcome CellService::set_memory_retention(
    const SetMemoryRetentionRequest& request) {
    return detail::execute_set_memory_retention(impl_->options, request);
}

MemoryForgetOutcome CellService::forget_memory(const ForgetMemoryRequest& request) {
    return detail::execute_forget_memory(impl_->options, request);
}

Result<memory::MemoryRetentionPolicyView> CellService::get_memory_retention(
    const GetMemoryRetentionRequest& request) {
    return detail::read_memory_retention(impl_->options, request.scope);
}

Result<memory::MemoryForgetView> CellService::get_memory_forget(
    const GetMemoryForgetRequest& request) {
    return detail::read_memory_forget(impl_->options, request.scope, request.memory);
}

Result<memory::MemoryRecordView> CellService::get_memory(const GetMemoryRequest& request) {
    return detail::read_memory(impl_->options, request);
}

Result<memory::MemoryListPage> CellService::list_memories(
    const memory::MemoryListRequest& request) {
    return detail::list_memories(impl_->options, request);
}

Result<memory::MemoryRecallResult> CellService::recall_memory(
    const memory::MemoryRecallRequest& request) {
    return detail::recall_memory(impl_->options, request);
}

Result<memory::MemoryExplainResult> CellService::explain_memory(
    const memory::MemoryRecallRequest& request) {
    return detail::explain_memory(impl_->options, request);
}

Result<memory::MemoryContextView> CellService::pin_memory_context(
    const memory::MemoryContextPinRequest& request) {
    return detail::pin_memory_context(impl_->options, request);
}

Result<memory::MemoryContextView> CellService::get_memory_context(
    const memory::GetMemoryContextRequest& request) {
    return detail::get_memory_context(impl_->options, request);
}

MemoryShareOutcome CellService::issue_memory_share(const IssueMemoryShareRequest& request) {
    return detail::execute_issue_memory_share(impl_->options, request);
}

MemoryShareOutcome CellService::revoke_memory_share(const RevokeMemoryShareRequest& request) {
    return detail::execute_revoke_memory_share(impl_->options, request);
}

Result<memory::MemoryShareGrant> CellService::get_memory_share(
    const memory::MemoryShareGetRequest& request) {
    return detail::read_memory_share(impl_->options, request);
}

Result<memory::MemorySharePage> CellService::list_memory_shares(
    const memory::MemoryShareListRequest& request) {
    return detail::list_memory_shares(impl_->options, request);
}

Result<memory::MemoryRebuildResult> CellService::rebuild_memory_scope(
    const memory::MemoryScope& scope) {
    if (!impl_->options.memory_store) {
        return unexpected(err("memory.unavailable", "memory service is not configured"));
    }
    return impl_->options.memory_store->rebuild_scope(scope);
}

Result<memory::MemoryIndexStats> CellService::memory_index_stats(
    const memory::MemoryScope& scope) {
    if (!impl_->options.memory_store) {
        return unexpected(err("memory.unavailable", "memory service is not configured"));
    }
    return impl_->options.memory_store->index_stats(scope);
}

// ── F4 tenant budget ───────────────────────────────────────────────────────

BudgetPeriodOpenOutcome CellService::open_budget_period(
    const OpenBudgetPeriodRequest& request) {
    return detail::execute_open_budget_period(impl_->options, request);
}

BudgetPeriodStateOutcome CellService::begin_close_budget_period(
    const BeginCloseBudgetPeriodRequest& request) {
    return detail::execute_begin_close_budget_period(impl_->options, request);
}

BudgetPeriodStateOutcome CellService::close_budget_period(
    const CloseBudgetPeriodRequest& request) {
    return detail::execute_close_budget_period(impl_->options, request);
}

BudgetGrantOutcome CellService::grant_budget(const GrantBudgetRequest& request) {
    return detail::execute_grant_budget(impl_->options, request);
}

BudgetGrantOutcome CellService::downgrade_budget(const DowngradeBudgetRequest& request) {
    return detail::execute_downgrade_budget(impl_->options, request);
}

BudgetAllocationOutcome CellService::allocate_budget(const AllocateBudgetRequest& request) {
    return detail::execute_allocate_budget(impl_->options, request);
}

BudgetAllocationOutcome CellService::reclaim_budget(const ReclaimBudgetRequest& request) {
    return detail::execute_reclaim_budget(impl_->options, request);
}

BudgetTransferOutcome CellService::transfer_budget(const TransferBudgetRequest& request) {
    return detail::execute_transfer_budget(impl_->options, request);
}

BudgetReservationOutcome CellService::reserve_budget(const ReserveBudgetRequest& request) {
    return detail::execute_reserve_budget(impl_->options, request);
}

BudgetReservationOutcome CellService::settle_budget(const SettleBudgetRequest& request) {
    return detail::execute_settle_budget(impl_->options, request);
}

BudgetReservationOutcome CellService::release_budget(const ReleaseBudgetRequest& request) {
    return detail::execute_release_budget(impl_->options, request);
}

BudgetReservationOutcome CellService::expire_budget_reservation(
    const ExpireBudgetReservationRequest& request) {
    return detail::execute_expire_budget(impl_->options, request);
}

BudgetRoleOutcome CellService::publish_budget_role(const PublishBudgetRoleRequest& request) {
    return detail::execute_publish_budget_role(impl_->options, request);
}

BudgetGrantIssueOutcome CellService::issue_budget_grant(
    const IssueBudgetGrantRequest& request) {
    return detail::execute_issue_budget_grant(impl_->options, request);
}

BudgetGrantRevokeOutcome CellService::revoke_budget_grant(
    const RevokeBudgetGrantRequest& request) {
    return detail::execute_revoke_budget_grant(impl_->options, request);
}

BudgetOwnerOutcome CellService::add_budget_owner(const AddBudgetOwnerRequest& request) {
    return detail::execute_add_budget_owner(impl_->options, request);
}

BudgetOwnerOutcome CellService::remove_budget_owner(const RemoveBudgetOwnerRequest& request) {
    return detail::execute_remove_budget_owner(impl_->options, request);
}

Result<budget::BudgetPeriodView> CellService::get_budget_period(
    const GetBudgetPeriodQuery& query) {
    return detail::read_budget_period(impl_->options, query);
}

Result<budget::BudgetPeriodPage> CellService::list_budget_periods(
    const ListBudgetPeriodsQuery& query) {
    return detail::list_budget_periods(impl_->options, query);
}

Result<budget::BudgetNodeView> CellService::get_budget_node(
    const GetBudgetNodeQuery& query) {
    return detail::read_budget_node(impl_->options, query);
}

Result<budget::BudgetNodePage> CellService::list_budget_nodes(
    const ListBudgetNodesQuery& query) {
    return detail::list_budget_nodes(impl_->options, query);
}

Result<budget::BudgetEntryPage> CellService::list_budget_entries(
    const ListBudgetEntriesQuery& query) {
    return detail::list_budget_entries(impl_->options, query);
}

Result<budget::BudgetReservationPage> CellService::list_budget_reservations(
    const ListBudgetReservationsQuery& query) {
    return detail::list_budget_reservations(impl_->options, query);
}

Result<budget::BudgetReservationPage> CellService::list_due_budget_reservations(
    const ListDueBudgetReservationsQuery& query) {
    return detail::list_due_budget_reservations(impl_->options, query);
}

Result<budget::BudgetUsageView> CellService::budget_usage(const BudgetUsageQuery& query) {
    return detail::read_budget_usage(impl_->options, query);
}

Result<budget::BudgetPeriodReport> CellService::budget_period_report(
    const BudgetPeriodReportQuery& query) {
    return detail::read_budget_period_report(impl_->options, query);
}

Result<budget::BudgetRolePage> CellService::list_budget_roles(
    const ListBudgetRolesQuery& query) {
    return detail::list_budget_roles(impl_->options, query);
}

Result<budget::BudgetGrantPage> CellService::list_budget_grants(
    const ListBudgetGrantsQuery& query) {
    return detail::list_budget_grants(impl_->options, query);
}

Result<budget::BudgetOwnerPage> CellService::list_budget_owners(
    const ListBudgetOwnersQuery& query) {
    return detail::list_budget_owners(impl_->options, query);
}

Result<budget::BudgetEffectivePermissions> CellService::budget_effective_permissions(
    const BudgetEffectivePermissionsQuery& query) {
    return detail::read_budget_effective_permissions(impl_->options, query);
}

// ── F5 persistent timeline / lineage ───────────────────────────────────────

TimelineNodeOutcome CellService::register_timeline_root(
    const RegisterTimelineRootCommand& command) {
    return detail::execute_register_timeline_root(impl_->options, command);
}

TimelineNodeOutcome CellService::advance_timeline(const AdvanceTimelineCommand& command) {
    return detail::execute_advance_timeline(impl_->options, command);
}

TimelineNodeOutcome CellService::fork_timeline(const ForkTimelineCommand& command) {
    return detail::execute_fork_timeline(impl_->options, command);
}

TimelineDiscardOutcome CellService::discard_timeline(const DiscardTimelineCommand& command) {
    return detail::execute_discard_timeline(impl_->options, command);
}

TimelineNodeOutcome CellService::rollback_timeline(const RollbackTimelineCommand& command) {
    return detail::execute_rollback_timeline(impl_->options, command);
}

TimelineCutpointOutcome CellService::create_timeline_cutpoint(
    const CreateTimelineCutpointCommand& command) {
    return detail::execute_create_timeline_cutpoint(impl_->options, command);
}

TimelineCutpointOutcome CellService::pin_timeline_cutpoint(
    const PinTimelineCutpointCommand& command) {
    return detail::execute_pin_timeline_cutpoint(impl_->options, command);
}

TimelineCutpointOutcome CellService::release_timeline_cutpoint(
    const ReleaseTimelineCutpointCommand& command) {
    return detail::execute_release_timeline_cutpoint(impl_->options, command);
}

TimelineReapOutcome CellService::reap_timeline_cutpoints(
    const ReapTimelineCutpointsCommand& command) {
    return detail::execute_reap_timeline_cutpoints(impl_->options, command);
}

Result<timeline::TimelineNode> CellService::get_timeline_node(
    const TimelineGetNodeQuery& query) {
    return detail::read_timeline_node(impl_->options, query);
}

Result<timeline::TimelineNodePage> CellService::list_timeline_nodes(
    const TimelineListNodesQuery& query) {
    return detail::list_timeline_nodes(impl_->options, query);
}

Result<timeline::TimelineChain> CellService::get_timeline_chain(
    const TimelineChainQuery& query) {
    return detail::read_timeline_chain(impl_->options, query);
}

Result<timeline::TimelineCutpoint> CellService::get_timeline_cutpoint(
    const TimelineGetCutpointQuery& query) {
    return detail::read_timeline_cutpoint(impl_->options, query);
}

Result<timeline::TimelineCutpointPage> CellService::list_timeline_cutpoints(
    const TimelineListCutpointsQuery& query) {
    return detail::list_timeline_cutpoints(impl_->options, query);
}

Result<lineage::Lineage> CellService::timeline_lineage(const timeline::TimelineScope& scope,
                                                       SessionId viewer,
                                                       PrincipalId reader) {
    return detail::timeline_lineage(impl_->options, scope, viewer, reader);
}

// ── Persistent director control plane ──────────────────────────────────────

DirectorStateOutcome CellService::pause_director(const PauseDirectorCommand& command) {
    return detail::execute_pause_director(impl_->options, command);
}

DirectorStateOutcome CellService::resume_director(const ResumeDirectorCommand& command) {
    return detail::execute_resume_director(impl_->options, command);
}

DirectorStateOutcome CellService::step_director(const StepDirectorCommand& command) {
    return detail::execute_step_director(impl_->options, command);
}

DirectorStateOutcome CellService::set_director_rate(
    const SetDirectorRateCommand& command) {
    return detail::execute_set_director_rate(impl_->options, command);
}

DirectorInjectionOutcome CellService::inject_director(const InjectDirectorCommand& command) {
    return detail::execute_inject_director(impl_->options, command);
}

DirectorRecallOutcome CellService::recall_director(const RecallDirectorCommand& command) {
    return detail::execute_recall_director(impl_->options, command);
}

Result<director::DirectorState> CellService::get_director_state(
    const DirectorStateQuery& query) {
    return detail::read_director_state(impl_->options, query);
}

Result<director::DirectorInjectionPage> CellService::list_director_injections(
    const DirectorListInjectionsQuery& query) {
    return detail::list_director_injections(impl_->options, query);
}

Result<director::DirectorRecallPage> CellService::list_director_recalls(
    const DirectorListRecallsQuery& query) {
    return detail::list_director_recalls(impl_->options, query);
}

DirectorTurnOutcome CellService::tick_director(const TickDirectorCommand& command) {
    return detail::execute_tick_director(impl_->options, command);
}

Result<director::DirectorTurn> CellService::get_director_turn(
    const DirectorGetTurnQuery& query) {
    return detail::read_director_turn(impl_->options, query);
}

Result<director::DirectorTurnPage> CellService::list_director_turns(
    const DirectorListTurnsQuery& query) {
    return detail::list_director_turns(impl_->options, query);
}

// ── Consumption cursor (F5+++) ─────────────────────────────────────────────

DirectorAckOutcome CellService::ack_director_cursor(const AckDirectorCommand& command) {
    return detail::execute_ack_director(impl_->options, command);
}

Result<director::DirectorCursor> CellService::get_director_cursor(
    const DirectorCursorQuery& query) {
    return detail::read_director_cursor(impl_->options, query);
}

Result<director::DirectorPending> CellService::list_director_pending(
    const DirectorPendingQuery& query) {
    return detail::list_director_pending(impl_->options, query);
}

DirectorInjectionRecallOutcome CellService::recall_director_injection(
    const RecallDirectorInjectionCommand& command) {
    return detail::execute_recall_director_injection(impl_->options, command);
}

Result<DirectorMemoryApplyResult> CellService::apply_director_memory_translations(
    const ApplyDirectorMemoryTranslationsCommand& command) {
    return detail::apply_director_memory_translations(impl_->options, command);
}

Result<director::DirectorMemoryTranslationPage>
CellService::list_director_memory_translations(const DirectorMemoryTranslationsQuery& query) {
    return detail::list_director_memory_translations(impl_->options, query);
}

DirectorBatchOutcome CellService::batch_director(const BatchDirectorCommand& command) {
    return detail::execute_batch_director(impl_->options, command);
}

Result<director::DirectorBatchView> CellService::get_director_batch(
    const DirectorBatchQuery& query) {
    return detail::read_director_batch(impl_->options, query);
}

Result<director::DirectorBatchPage> CellService::list_director_batches(
    const DirectorListBatchesQuery& query) {
    return detail::list_director_batches(impl_->options, query);
}

// ── Autonomy executor run checkpoint (F5++++++) ─────────────────────────────

Result<director::DirectorAutonomyRun> CellService::get_director_autonomy_run(
    const DirectorAutonomyRunQuery& query) {
    return detail::read_director_autonomy_run(impl_->options, query);
}

Result<director::DirectorAutonomyRun> CellService::save_director_autonomy_run(
    const SaveDirectorAutonomyRunCommand& command) {
    return detail::save_director_autonomy_run(impl_->options, command);
}

Result<director::DirectorAutonomyRun> CellService::retry_director_autonomy_run(
    const RetryDirectorAutonomyRunCommand& command) {
    return detail::retry_director_autonomy_run(impl_->options, command);
}

// ── Subscription / entitlement ledger ──────────────────────────────────────

EntitlementSubscriptionOutcome CellService::subscribe_entitlement(
    const SubscribeEntitlementCommand& command) {
    return detail::execute_subscribe_entitlement(impl_->options, command);
}

EntitlementSubscriptionOutcome CellService::upgrade_entitlement(
    const UpgradeEntitlementCommand& command) {
    return detail::execute_upgrade_entitlement(impl_->options, command);
}

EntitlementSubscriptionOutcome CellService::downgrade_entitlement(
    const DowngradeEntitlementCommand& command) {
    return detail::execute_downgrade_entitlement(impl_->options, command);
}

EntitlementSubscriptionOutcome CellService::cancel_entitlement(
    const CancelEntitlementCommand& command) {
    return detail::execute_cancel_entitlement(impl_->options, command);
}

Result<EntitlementApplyResult> CellService::apply_entitlement_translations(
    const ApplyEntitlementTranslationsCommand& command) {
    return detail::apply_entitlement_translations(impl_->options, *impl_->store,
                                                   impl_->ids, impl_->id_mutex, command);
}

Result<entitlement::EntitlementSubscription> CellService::get_entitlement_subscription(
    const EntitlementSubscriptionQuery& query) {
    return detail::read_entitlement_subscription(impl_->options, query);
}

Result<entitlement::EntitlementSubscriptionPage> CellService::list_entitlement_subscriptions(
    const EntitlementListSubscriptionsQuery& query) {
    return detail::list_entitlement_subscriptions(impl_->options, query);
}

Result<entitlement::EntitlementTranslationPage>
CellService::list_entitlement_subscription_translations(
    const EntitlementSubscriptionTranslationsQuery& query) {
    return detail::list_entitlement_subscription_translations(impl_->options, query);
}

Result<entitlement::EntitlementTranslationPage> CellService::list_entitlement_translations(
    const EntitlementListTranslationsQuery& query) {
    return detail::list_entitlement_translations(impl_->options, query);
}

Result<entitlement::EntitlementRoleTranslationPage>
CellService::list_entitlement_subscription_role_translations(
    const EntitlementSubscriptionRoleTranslationsQuery& query) {
    return detail::list_entitlement_subscription_role_translations(impl_->options, query);
}

Result<entitlement::EntitlementRoleTranslationPage>
CellService::list_entitlement_role_translations(
    const EntitlementListRoleTranslationsQuery& query) {
    return detail::list_entitlement_role_translations(impl_->options, query);
}

} // namespace oly::cell_svc
