// Real PostgreSQL integration for task admission fee reservations: atomic reservation,
// settlement/release on result installation, cancellation and deadline expiry.
#include "support/cell_pg_fixture.hpp"
#include <oly/cell_pg/postgres_store.hpp>
#include <oly/core/hash.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

using namespace oly;
using namespace oly::cell;
using namespace oly::test::cell_pg;

namespace {

void apply_required_migrations(Fixture& f) {
    const char* root = std::getenv("OLY_SOURCE_ROOT");
    const std::string base = std::string(root && *root ? root : ".") + "/schema/";
    for (const char* name :
         {"0002_task_runner_dispatch_guard", "0003_dispatch_authorization",
          "0004_task_recovery_scan", "0005_authority_provision", "0006_task_result_journal",
          "0007_task_install_candidates", "0008_task_candidate_prevention",
          "0009_task_candidate_successor_proposals",
          "0010_task_candidate_successor_installation", "0011_task_successor_recovery_index",
          "0012_admission_quota", "0013_synchronous_genesis", "0014_admission_bytes",
          "0015_admission_account_lifecycle", "0016_command_deadline_expiry"}) {
        Args args;
        args.add(name);
        auto installed = sql(f.conn, "SELECT 1 FROM oly_cell.schema_migrations WHERE candidate = $1",
                             args);
        if (PQntuples(installed) == 1) continue;
        std::ifstream file(base + name + ".sql", std::ios::binary);
        REQUIRE(file.good());
        const std::string script{std::istreambuf_iterator<char>(file),
                                 std::istreambuf_iterator<char>()};
        PgResult applied{PQexec(f.conn, script.c_str())};
        REQUIRE(static_cast<PGresult*>(applied) != nullptr);
        INFO(PQresultErrorMessage(applied));
        REQUIRE(PQresultStatus(applied) == PGRES_COMMAND_OK);
    }
}

std::vector<std::byte> bytes_of(std::string_view text) {
    std::vector<std::byte> bytes;
    bytes.reserve(text.size());
    for (const char c : text) bytes.push_back(static_cast<std::byte>(c));
    return bytes;
}

std::string hex_of(const std::vector<std::byte>& bytes) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (const auto byte : bytes) {
        const auto value = std::to_integer<unsigned>(byte);
        out.push_back(digits[value >> 4]);
        out.push_back(digits[value & 0x0f]);
    }
    return out;
}

struct World {
    StreamKey stream;
    PartitionId partition;
    OwnerEpoch epoch;
    PrincipalId principal;
    CommandIdentity identity;
    RequestDigest digest;
    CommitGuard guard;
    AdmissionRequest admission;
};

World seed_world(Fixture& f, std::string_view action = "task.fee") {
    World world;
    world.stream = f.next_unassigned_stream();
    world.principal = f.next_id<PrincipalId>();
    const auto authority = f.seed(world.stream);
    world.epoch = authority.epoch;
    world.partition = partition_for(world.stream);

    Args head;
    head.id(world.stream.tenant);
    head.id(world.stream.stream);
    head.integer(world.partition.value);
    sql(f.conn,
        "INSERT INTO oly_cell.stream_heads (tenant_id,stream_id,partition_id,head_seq,"
        "state_revision,policy_revision,acl_revision,lifecycle,state_schema,current_state) "
        "VALUES ($1,$2,$3,0,0,0,1,'active',1,''::bytea)",
        head);
    Args acl;
    acl.id(world.stream.tenant);
    acl.id(world.stream.stream);
    acl.id(world.principal);
    sql(f.conn,
        "INSERT INTO oly_cell.acl (tenant_id,stream_id,principal_id,permissions,revision) "
        "VALUES ($1,$2,$3,7,1)",
        acl);

    world.identity.key = {world.stream, world.principal, std::string(action),
                          f.next_id<CommandId>()};
    world.identity.issuer_generation = Generation{1};
    world.identity.issued_at = UnixMillis{f.now - 1000};
    world.identity.admission_until = UnixMillis{f.now + 60000};
    world.identity.authentication = sha256(std::vector<std::byte>{std::byte{0x44}});
    world.digest = {1, sha256(std::vector<std::byte>{std::byte{0x45}})};

    world.guard = {world.partition, world.epoch,
                   {Sequence{0}, Revision{0}, Revision{0}, Revision{1}}, 7};
    world.admission.identity = world.identity;
    world.admission.digest = world.digest;
    world.admission.guard = world.guard;
    world.admission.now = UnixMillis{f.now};
    world.admission.execution_deadline = UnixMillis{f.now + 30000};
    world.admission.canonical_input = {std::byte{0x46}};
    return world;
}

std::unique_ptr<PostgresCellStore> open_store(const Fixture& f) {
    PostgresStoreOptions options;
    options.connection_string = f.dsn;
    auto opened = PostgresCellStore::open(std::move(options));
    REQUIRE(opened);
    return std::move(*opened);
}

AdmissionRequest::TaskAdmission task_admission(TaskId task, std::int64_t ready_at,
                                               std::optional<TicketId> ticket,
                                               std::uint32_t schema,
                                               std::vector<std::byte> input) {
    AdmissionRequest::TaskAdmission admission;
    admission.task = task;
    admission.ready_at = UnixMillis{ready_at};
    admission.ticket = ticket;
    admission.input_schema = schema;
    admission.input = std::move(input);
    return admission;
}

const ConfirmedReceipt* confirmed_receipt(const WriteOutcome& outcome) {
    const auto* confirmed = std::get_if<ConfirmedReceipt>(&outcome);
    if (confirmed != nullptr) return confirmed;
    if (const auto* failure = std::get_if<NotCommitted>(&outcome)) {
        INFO(failure->reason.code << ": " << failure->reason.message);
    }
    REQUIRE(confirmed != nullptr);
    return confirmed;
}

const NotCommitted* not_committed(const WriteOutcome& outcome) {
    return std::get_if<NotCommitted>(&outcome);
}

CommandExpiryReport require_expiry(const CommandExpiryOutcome& outcome) {
    if (const auto* failure = std::get_if<NotCommitted>(&outcome)) {
        INFO(failure->reason.code << ": " << failure->reason.message);
        FAIL("expire_due_commands returned NotCommitted");
    }
    const auto* report = std::get_if<CommandExpiryReport>(&outcome);
    REQUIRE(report != nullptr);
    return *report;
}

struct QuotaSnapshot {
    std::int64_t limit{};
    std::int64_t used{};
    std::int64_t reserved{};
};

void configure_quota(Fixture& f, const World& world, std::string_view unit,
                     std::int64_t limit, std::int64_t used = 0) {
    Args args;
    args.id(world.stream.tenant);
    args.integer(world.partition.value);
    args.id(world.principal);
    args.add(std::string(unit));
    args.integer(limit);
    args.integer(used);
    sql(f.conn,
        "INSERT INTO oly_cell.quota_accounts (tenant_id, partition_id, principal_id, unit, "
        "limit_amount, used_amount) VALUES ($1, $2, $3, $4, $5, $6)",
        args);
}

void set_quota_limit(Fixture& f, const World& world, std::string_view unit,
                     std::int64_t limit) {
    Args args;
    args.id(world.stream.tenant);
    args.integer(world.partition.value);
    args.id(world.principal);
    args.add(std::string(unit));
    args.integer(limit);
    sql(f.conn,
        "UPDATE oly_cell.quota_accounts SET limit_amount = $5 "
        "WHERE tenant_id = $1 AND partition_id = $2 AND principal_id = $3 AND unit = $4",
        args);
}

std::optional<QuotaSnapshot> read_quota(Fixture& f, const World& world,
                                        std::string_view unit) {
    Args args;
    args.id(world.stream.tenant);
    args.integer(world.partition.value);
    args.id(world.principal);
    args.add(std::string(unit));
    auto row = sql(f.conn,
                   "SELECT limit_amount, used_amount, reserved_amount FROM oly_cell.quota_accounts "
                   "WHERE tenant_id = $1 AND partition_id = $2 AND principal_id = $3 AND unit = $4",
                   args);
    REQUIRE(PQntuples(row) <= 1);
    if (PQntuples(row) == 0) return std::nullopt;
    QuotaSnapshot quota;
    quota.limit = integer(row, 0, 0);
    quota.used = integer(row, 0, 1);
    quota.reserved = integer(row, 0, 2);
    return quota;
}

struct ChargeSnapshot {
    std::string state;
    std::int64_t reserved{};
    std::optional<std::int64_t> actual;
    std::optional<std::int64_t> settled_at;
    bool matches{};
};

ChargeSnapshot read_charge(Fixture& f, const World& world, TicketId ticket,
                           std::string_view unit) {
    Args args;
    args.id(world.stream.tenant);
    args.id(ticket);
    args.integer(world.partition.value);
    args.id(world.principal);
    args.add(std::string(unit));
    args.id(world.principal);
    args.id(world.stream.stream);
    args.add(world.identity.key.action);
    args.id(world.identity.key.command);
    auto row = sql(f.conn,
                   "SELECT state::text, reserved_amount, actual_amount, settled_at_ms, "
                   "(partition_id = $3 AND principal_id = $4::bytea AND unit = $5 "
                   "AND origin_principal_id = $6::bytea AND stream_id = $7::bytea "
                   "AND origin_action = $8 AND origin_command_id = $9::bytea) "
                   "FROM oly_cell.charge_reservations WHERE tenant_id = $1 AND ticket_id = $2",
                   args);
    REQUIRE(PQntuples(row) == 1);
    ChargeSnapshot charge;
    charge.state = text(row, 0, 0);
    charge.reserved = integer(row, 0, 1);
    if (!PQgetisnull(row, 0, 2)) charge.actual = integer(row, 0, 2);
    if (!PQgetisnull(row, 0, 3)) charge.settled_at = integer(row, 0, 3);
    charge.matches = text(row, 0, 4) == "t";
    return charge;
}

std::int64_t charge_count_for_origin(Fixture& f, const World& world) {
    Args args;
    args.id(world.stream.tenant);
    args.id(world.principal);
    args.id(world.stream.stream);
    args.add(world.identity.key.action);
    args.id(world.identity.key.command);
    auto row = sql(f.conn,
                   "SELECT count(*) FROM oly_cell.charge_reservations WHERE tenant_id = $1 "
                   "AND origin_principal_id = $2 AND stream_id = $3 AND origin_action = $4 "
                   "AND origin_command_id = $5",
                   args);
    REQUIRE(PQntuples(row) == 1);
    return integer(row, 0, 0);
}

std::int64_t charge_count_for_ticket(Fixture& f, const World& world, TicketId ticket) {
    Args args;
    args.id(world.stream.tenant);
    args.id(ticket);
    auto row = sql(f.conn,
                   "SELECT count(*) FROM oly_cell.charge_reservations "
                   "WHERE tenant_id = $1 AND ticket_id = $2",
                   args);
    REQUIRE(PQntuples(row) == 1);
    return integer(row, 0, 0);
}

struct ReceiptSnapshot {
    std::string state;
    bool terminal{};
    bool has_retain_until{};
    bool reconciliation_pending{};
    bool result_null{};
    std::string result_hex;
    std::string result_code;
};

ReceiptSnapshot read_receipt(Fixture& f, const World& world) {
    Args args;
    args.id(world.stream.tenant);
    args.id(world.principal);
    args.id(world.stream.stream);
    args.add(world.identity.key.action);
    args.id(world.identity.key.command);
    auto row = sql(f.conn,
                   "SELECT state::text, terminal_at_ms IS NOT NULL, retain_until_ms IS NOT NULL, "
                   "reconciliation_pending, result IS NULL, coalesce(encode(result, 'hex'), ''), "
                   "result_code FROM oly_cell.receipts WHERE tenant_id = $1 AND principal_id = $2 "
                   "AND stream_id = $3 AND action = $4 AND command_id = $5",
                   args);
    REQUIRE(PQntuples(row) == 1);
    ReceiptSnapshot receipt;
    receipt.state = text(row, 0, 0);
    receipt.terminal = text(row, 0, 1) == "t";
    receipt.has_retain_until = text(row, 0, 2) == "t";
    receipt.reconciliation_pending = text(row, 0, 3) == "t";
    receipt.result_null = text(row, 0, 4) == "t";
    receipt.result_hex = text(row, 0, 5);
    receipt.result_code = text(row, 0, 6);
    return receipt;
}

std::string inbox_state(Fixture& f, const World& world) {
    Args args;
    args.id(world.stream.tenant);
    args.id(world.principal);
    args.id(world.stream.stream);
    args.add(world.identity.key.action);
    args.id(world.identity.key.command);
    auto row = sql(f.conn,
                   "SELECT state::text FROM oly_cell.inbox WHERE tenant_id = $1 "
                   "AND principal_id = $2 AND stream_id = $3 AND action = $4 AND command_id = $5",
                   args);
    REQUIRE(PQntuples(row) == 1);
    return text(row, 0, 0);
}

struct TaskSnapshot {
    std::string state;
    std::int64_t generation{};
    std::int64_t attempt{};
    bool ticket_null{};
    bool result_null{};
    std::string result_hex;
    std::int64_t partition{};
    std::optional<std::int64_t> claim_until;
};

TaskSnapshot read_task(Fixture& f, const World& world, TaskId task) {
    Args args;
    args.id(world.stream.tenant);
    args.id(task);
    auto row = sql(f.conn,
                   "SELECT state::text, generation, attempt, ticket_id IS NULL, result IS NULL, "
                   "coalesce(encode(result, 'hex'), ''), partition_id, claim_until_ms "
                   "FROM oly_cell.tasks WHERE tenant_id = $1 AND task_id = $2",
                   args);
    REQUIRE(PQntuples(row) == 1);
    TaskSnapshot snapshot;
    snapshot.state = text(row, 0, 0);
    snapshot.generation = integer(row, 0, 1);
    snapshot.attempt = integer(row, 0, 2);
    snapshot.ticket_null = text(row, 0, 3) == "t";
    snapshot.result_null = text(row, 0, 4) == "t";
    snapshot.result_hex = text(row, 0, 5);
    snapshot.partition = integer(row, 0, 6);
    if (!PQgetisnull(row, 0, 7)) snapshot.claim_until = integer(row, 0, 7);
    return snapshot;
}

bool task_ticket_equals(Fixture& f, const World& world, TaskId task, TicketId ticket) {
    Args args;
    args.id(world.stream.tenant);
    args.id(task);
    args.id(ticket);
    auto row = sql(f.conn,
                   "SELECT ticket_id IS NOT NULL AND ticket_id = $3::bytea FROM oly_cell.tasks "
                   "WHERE tenant_id = $1 AND task_id = $2",
                   args);
    REQUIRE(PQntuples(row) == 1);
    return text(row, 0, 0) == "t";
}

std::int64_t count_task_id(Fixture& f, const World& world, TaskId task) {
    Args args;
    args.id(world.stream.tenant);
    args.id(task);
    auto row = sql(f.conn,
                   "SELECT count(*) FROM oly_cell.tasks WHERE tenant_id = $1 AND task_id = $2",
                   args);
    REQUIRE(PQntuples(row) == 1);
    return integer(row, 0, 0);
}

std::int64_t attempt_count(Fixture& f, const World& world, TaskId task) {
    Args args;
    args.id(world.stream.tenant);
    args.id(task);
    auto row = sql(f.conn,
                   "SELECT count(*) FROM oly_cell.task_attempts "
                   "WHERE tenant_id = $1 AND task_id = $2",
                   args);
    REQUIRE(PQntuples(row) == 1);
    return integer(row, 0, 0);
}

struct StreamSnapshot {
    std::int64_t head_seq{};
    std::int64_t facts{};
};

StreamSnapshot read_stream(Fixture& f, const World& world) {
    Args args;
    args.id(world.stream.tenant);
    args.id(world.stream.stream);
    auto row = sql(f.conn,
                   "SELECT h.head_seq, (SELECT count(*) FROM oly_cell.facts x "
                   "WHERE x.tenant_id = $1 AND x.stream_id = $2) FROM oly_cell.stream_heads h "
                   "WHERE h.tenant_id = $1 AND h.stream_id = $2",
                   args);
    REQUIRE(PQntuples(row) == 1);
    StreamSnapshot snapshot;
    snapshot.head_seq = integer(row, 0, 0);
    snapshot.facts = integer(row, 0, 1);
    return snapshot;
}

void require_no_command_rows(Fixture& f, const World& world, TaskId task) {
    Args args;
    args.id(world.stream.tenant);
    args.id(world.principal);
    args.id(world.stream.stream);
    args.add(world.identity.key.action);
    args.id(world.identity.key.command);
    args.id(task);
    auto row = sql(f.conn,
                   "SELECT (SELECT count(*) FROM oly_cell.receipts WHERE tenant_id = $1 "
                   "AND principal_id = $2 AND stream_id = $3 AND action = $4 AND command_id = $5), "
                   "(SELECT count(*) FROM oly_cell.inbox WHERE tenant_id = $1 "
                   "AND principal_id = $2 AND stream_id = $3 AND action = $4 AND command_id = $5), "
                   "(SELECT count(*) FROM oly_cell.tasks WHERE tenant_id = $1 "
                   "AND origin_principal_id = $2 AND stream_id = $3 AND origin_action = $4 "
                   "AND origin_command_id = $5), "
                   "(SELECT count(*) FROM oly_cell.tasks WHERE tenant_id = $1 AND task_id = $6), "
                   "(SELECT count(*) FROM oly_cell.charge_reservations WHERE tenant_id = $1 "
                   "AND origin_principal_id = $2 AND stream_id = $3 AND origin_action = $4 "
                   "AND origin_command_id = $5)",
                   args);
    REQUIRE(PQntuples(row) == 1);
    REQUIRE(integer(row, 0, 0) == 0);
    REQUIRE(integer(row, 0, 1) == 0);
    REQUIRE(integer(row, 0, 2) == 0);
    REQUIRE(integer(row, 0, 3) == 0);
    REQUIRE(integer(row, 0, 4) == 0);
}

struct FeeAdmission {
    AdmissionRequest request;
    TaskId task;
    TicketId ticket;
    std::int64_t amount{};
    std::string unit;
};

FeeAdmission admit_fee_task(Fixture& f, PostgresCellStore& store, const World& world,
                            std::int64_t ready_at, std::int64_t amount = 25,
                            std::string unit = "credit", std::int64_t deadline_offset = 30000) {
    FeeAdmission fee;
    fee.task = f.next_id<TaskId>();
    fee.ticket = f.next_id<TicketId>();
    fee.amount = amount;
    fee.unit = std::move(unit);
    fee.request = world.admission;
    fee.request.execution_deadline = UnixMillis{f.now + deadline_offset};
    fee.request.task =
        task_admission(fee.task, ready_at, std::optional<TicketId>{fee.ticket}, 1,
                       bytes_of("fee-task-input"));
    fee.request.charge = ChargeReservation{fee.ticket, world.principal, fee.unit, amount};
    auto outcome = store.admit(fee.request);
    const auto* confirmed = confirmed_receipt(outcome);
    REQUIRE_FALSE(confirmed->replayed);
    REQUIRE(confirmed->receipt.state == CommandState::accepted);
    REQUIRE(confirmed->task.has_value());
    REQUIRE(confirmed->task->id == fee.task);
    REQUIRE(confirmed->task->state == TaskState::ready);
    REQUIRE(confirmed->task->ticket.has_value());
    REQUIRE(*confirmed->task->ticket == fee.ticket);
    return fee;
}

std::optional<TaskClaim> claim_task(Fixture& f, PostgresCellStore& store, const World& world,
                                    TaskId task) {
    auto claims = store.claim_due(world.partition, world.epoch, UnixMillis{f.now},
                                  UnixMillis{f.now + 60000}, 64);
    REQUIRE(claims);
    for (const auto& claim : *claims) {
        if (claim.task.id == task) return claim;
    }
    return std::nullopt;
}

TaskBoundaryOutcome dispatch_task(PostgresCellStore& store, const World& world,
                                  const TaskClaim& claim) {
    TaskDispatchIntent intent;
    intent.claim = {claim.task.id, claim.task.stream, world.epoch, claim.generation,
                    claim.task.attempt};
    intent.supplier = "task-fee-supplier";
    intent.effect_key = "task-fee-effect";
    intent.supplier_supports_idempotency = true;
    return store.begin_dispatch(intent);
}

CancelCommandRequest cancel_request(const World& world) {
    CancelCommandRequest cancel;
    cancel.key = world.identity.key;
    cancel.actor = world.principal;
    cancel.owner_epoch = world.epoch;
    cancel.required_permissions = 2;
    cancel.retention_ms = 86400000;
    return cancel;
}

CommandExpiryRequest expiry_request(const World& world) {
    return CommandExpiryRequest{world.partition, world.epoch, 3600000, 8};
}

} // namespace

TEST_CASE("PostgreSQL task admission reserves a matching ticket charge atomically",
          "[integration][cell_pg][task_fee]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    apply_required_migrations(*fixture);

    auto world = seed_world(*fixture, "task.admit.fee");
    configure_quota(*fixture, world, "credit", 100);
    auto store = open_store(*fixture);
    const TaskId task = fixture->next_id<TaskId>();
    const TicketId ticket = fixture->next_id<TicketId>();
    constexpr std::int64_t amount = 25;

    AdmissionRequest request = world.admission;
    request.task = task_admission(task, fixture->now - 500, ticket, 1, bytes_of("fee-input"));
    request.charge = ChargeReservation{ticket, world.principal, "credit", amount};

    auto outcome = store->admit(request);
    const auto* confirmed = confirmed_receipt(outcome);
    REQUIRE_FALSE(confirmed->replayed);
    REQUIRE(confirmed->receipt.state == CommandState::accepted);
    REQUIRE(confirmed->task.has_value());
    REQUIRE(confirmed->task->id == task);
    REQUIRE(confirmed->task->state == TaskState::ready);
    REQUIRE(confirmed->task->ticket.has_value());
    REQUIRE(*confirmed->task->ticket == ticket);

    auto task_row = read_task(*fixture, world, task);
    REQUIRE(task_row.state == "ready");
    REQUIRE(task_row.generation == 1);
    REQUIRE(task_row.attempt == 0);
    REQUIRE_FALSE(task_row.ticket_null);
    REQUIRE(task_ticket_equals(*fixture, world, task, ticket));
    REQUIRE(read_receipt(*fixture, world).state == "accepted");
    REQUIRE(inbox_state(*fixture, world) == "accepted");

    auto charge = read_charge(*fixture, world, ticket, "credit");
    REQUIRE(charge.state == "reserved");
    REQUIRE(charge.reserved == amount);
    REQUIRE_FALSE(charge.actual.has_value());
    REQUIRE_FALSE(charge.settled_at.has_value());
    REQUIRE(charge.matches);
    REQUIRE(charge_count_for_origin(*fixture, world) == 1);

    auto quota = read_quota(*fixture, world, "credit");
    REQUIRE(quota.has_value());
    REQUIRE(quota->limit == 100);
    REQUIRE(quota->used == 0);
    REQUIRE(quota->reserved == amount);

    // Exact replay returns the original receipt/task/ticket without reserving again.
    auto replayed = store->admit(request);
    const auto* confirmed_replay = confirmed_receipt(replayed);
    REQUIRE(confirmed_replay->replayed);
    REQUIRE(confirmed_replay->receipt.state == CommandState::accepted);
    REQUIRE(confirmed_replay->task.has_value());
    REQUIRE(confirmed_replay->task->id == task);
    REQUIRE(confirmed_replay->task->ticket.has_value());
    REQUIRE(*confirmed_replay->task->ticket == ticket);
    REQUIRE(charge_count_for_origin(*fixture, world) == 1);
    quota = read_quota(*fixture, world, "credit");
    REQUIRE(quota.has_value());
    REQUIRE(quota->reserved == amount);
    REQUIRE(quota->used == 0);

    // A retry carrying a different task id still resolves the original task and ticket.
    AdmissionRequest retry = request;
    const TaskId other_task = fixture->next_id<TaskId>();
    retry.task->task = other_task;
    auto retried = store->admit(retry);
    const auto* confirmed_retry = confirmed_receipt(retried);
    REQUIRE(confirmed_retry->replayed);
    REQUIRE(confirmed_retry->task.has_value());
    REQUIRE(confirmed_retry->task->id == task);
    REQUIRE(confirmed_retry->task->ticket.has_value());
    REQUIRE(*confirmed_retry->task->ticket == ticket);
    REQUIRE(count_task_id(*fixture, world, other_task) == 0);
    REQUIRE(charge_count_for_origin(*fixture, world) == 1);
    quota = read_quota(*fixture, world, "credit");
    REQUIRE(quota.has_value());
    REQUIRE(quota->reserved == amount);
    REQUIRE(quota->used == 0);
}

TEST_CASE("PostgreSQL task admission rolls back when charge quota is unavailable",
          "[integration][cell_pg][task_fee]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    apply_required_migrations(*fixture);

    auto world = seed_world(*fixture, "task.admit.fee.quota");
    const TaskId task = fixture->next_id<TaskId>();
    const TicketId ticket = fixture->next_id<TicketId>();
    constexpr std::int64_t amount = 25;
    bool has_account = false;
    SECTION("missing quota account") {}
    SECTION("insufficient quota capacity") {
        configure_quota(*fixture, world, "credit", amount - 1);
        has_account = true;
    }

    auto store = open_store(*fixture);
    AdmissionRequest request = world.admission;
    request.task = task_admission(task, fixture->now - 500, ticket, 1, bytes_of("fee-input"));
    request.charge = ChargeReservation{ticket, world.principal, "credit", amount};

    auto outcome = store->admit(request);
    const auto* failure = not_committed(outcome);
    REQUIRE(failure != nullptr);
    REQUIRE(failure->reason.code.rfind("cell.quota", 0) == 0);
    require_no_command_rows(*fixture, world, task);
    REQUIRE(charge_count_for_origin(*fixture, world) == 0);
    REQUIRE(charge_count_for_ticket(*fixture, world, ticket) == 0);
    auto quota = read_quota(*fixture, world, "credit");
    if (has_account) {
        REQUIRE(quota.has_value());
        REQUIRE(quota->used == 0);
        REQUIRE(quota->reserved == 0);
        set_quota_limit(*fixture, world, "credit", 100);
    } else {
        REQUIRE_FALSE(quota.has_value());
        configure_quota(*fixture, world, "credit", 100);
    }

    // The failed transaction left no receipt/task tombstone; the same command retries fresh.
    auto retried = store->admit(request);
    const auto* confirmed = confirmed_receipt(retried);
    REQUIRE_FALSE(confirmed->replayed);
    REQUIRE(confirmed->task.has_value());
    REQUIRE(confirmed->task->id == task);
    REQUIRE(confirmed->task->ticket.has_value());
    REQUIRE(*confirmed->task->ticket == ticket);
    auto reserved = read_charge(*fixture, world, ticket, "credit");
    REQUIRE(reserved.state == "reserved");
    REQUIRE(reserved.reserved == amount);
    REQUIRE(reserved.matches);
    quota = read_quota(*fixture, world, "credit");
    REQUIRE(quota.has_value());
    REQUIRE(quota->limit == 100);
    REQUIRE(quota->used == 0);
    REQUIRE(quota->reserved == amount);
}

TEST_CASE("PostgreSQL task admission rejects unmatched task ticket charges atomically",
          "[integration][cell_pg][task_fee]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    apply_required_migrations(*fixture);

    auto world = seed_world(*fixture, "task.admit.fee.invalid");
    configure_quota(*fixture, world, "credit", 100);
    auto store = open_store(*fixture);
    const TaskId task = fixture->next_id<TaskId>();
    const TicketId task_ticket = fixture->next_id<TicketId>();
    const TicketId charge_ticket = fixture->next_id<TicketId>();
    REQUIRE(task_ticket != charge_ticket);

    AdmissionRequest request = world.admission;
    request.task = task_admission(task, fixture->now - 500, task_ticket, 1, bytes_of("fee-input"));
    request.charge = ChargeReservation{charge_ticket, world.principal, "credit", 25};

    SECTION("task ticket and charge ticket differ") {}
    SECTION("task carries no ticket") { request.task->ticket.reset(); }
    SECTION("charge without task") { request.task.reset(); }

    auto outcome = store->admit(request);
    const auto* failure = not_committed(outcome);
    REQUIRE(failure != nullptr);
    REQUIRE_FALSE(failure->reason.code.empty());
    REQUIRE(failure->reason.code.rfind("cell.", 0) == 0);
    require_no_command_rows(*fixture, world, task);
    REQUIRE(charge_count_for_origin(*fixture, world) == 0);
    REQUIRE(charge_count_for_ticket(*fixture, world, task_ticket) == 0);
    REQUIRE(charge_count_for_ticket(*fixture, world, charge_ticket) == 0);
    auto quota = read_quota(*fixture, world, "credit");
    REQUIRE(quota.has_value());
    REQUIRE(quota->used == 0);
    REQUIRE(quota->reserved == 0);
}

TEST_CASE("PostgreSQL committed task result settles its reserved ticket exactly once",
          "[integration][cell_pg][task_fee]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    apply_required_migrations(*fixture);

    auto world = seed_world(*fixture, "task.fee.result.committed");
    configure_quota(*fixture, world, "credit", 100);
    auto store = open_store(*fixture);
    auto fee = admit_fee_task(*fixture, *store, world, fixture->now - 500, 25, "credit");
    auto claim = claim_task(*fixture, *store, world, fee.task);
    REQUIRE(claim.has_value());
    REQUIRE(claim->generation == Generation{2});
    REQUIRE(claim->task.attempt == Attempt{1});
    REQUIRE(claim->task.ticket.has_value());
    REQUIRE(*claim->task.ticket == fee.ticket);

    auto held = read_charge(*fixture, world, fee.ticket, fee.unit);
    REQUIRE(held.state == "reserved");
    REQUIRE(held.reserved == fee.amount);

    CommitBatch batch;
    batch.identity = world.identity;
    batch.digest = world.digest;
    batch.guard = world.guard;
    batch.now = UnixMillis{fixture->now};
    batch.terminal_state = CommandState::committed;
    batch.result_code = "task.completed";
    batch.result = bytes_of("committed-result");
    batch.retain_until = UnixMillis{fixture->now + 86400000};
    FactDraft fact;
    fact.event = fixture->next_id<EventId>();
    fact.schema_version = 1;
    fact.kind = "task.result.committed";
    fact.payload = bytes_of("committed-fact");
    batch.facts.push_back(fact);

    auto installed = store->install_result(batch, fee.task, claim->generation);
    const auto* confirmed = confirmed_receipt(installed);
    REQUIRE_FALSE(confirmed->replayed);
    REQUIRE(confirmed->receipt.state == CommandState::committed);
    REQUIRE(confirmed->receipt.result == batch.result);
    REQUIRE(confirmed->receipt.terminal_at.has_value());
    REQUIRE(confirmed->receipt.retain_until.has_value());

    auto receipt = read_receipt(*fixture, world);
    REQUIRE(receipt.state == "committed");
    REQUIRE(receipt.terminal);
    REQUIRE(receipt.has_retain_until);
    REQUIRE_FALSE(receipt.reconciliation_pending);
    REQUIRE(receipt.result_code == "task.completed");
    REQUIRE(receipt.result_hex == hex_of(batch.result));
    REQUIRE(inbox_state(*fixture, world) == "committed");

    auto task_row = read_task(*fixture, world, fee.task);
    REQUIRE(task_row.state == "terminal");
    REQUIRE_FALSE(task_row.ticket_null);
    REQUIRE(task_ticket_equals(*fixture, world, fee.task, fee.ticket));
    REQUIRE_FALSE(task_row.result_null);
    REQUIRE(task_row.result_hex == hex_of(batch.result));
    auto stream = read_stream(*fixture, world);
    REQUIRE(stream.head_seq == 1);
    REQUIRE(stream.facts == 1);

    auto charge = read_charge(*fixture, world, fee.ticket, fee.unit);
    REQUIRE(charge.state == "settled");
    REQUIRE(charge.reserved == fee.amount);
    REQUIRE(charge.actual.has_value());
    REQUIRE(*charge.actual == fee.amount);
    REQUIRE(charge.settled_at.has_value());
    REQUIRE(*charge.settled_at >= 0);
    REQUIRE(charge.matches);
    auto quota = read_quota(*fixture, world, fee.unit);
    REQUIRE(quota.has_value());
    REQUIRE(quota->limit == 100);
    REQUIRE(quota->used == fee.amount);
    REQUIRE(quota->reserved == 0);

    // Replaying the receipt installation never settles the ticket twice.
    auto replayed = store->install_result(batch, fee.task, claim->generation);
    const auto* replay_confirmed = confirmed_receipt(replayed);
    REQUIRE(replay_confirmed->replayed);
    REQUIRE(replay_confirmed->receipt.state == CommandState::committed);
    REQUIRE(replay_confirmed->receipt.result == batch.result);
    auto replay_charge = read_charge(*fixture, world, fee.ticket, fee.unit);
    REQUIRE(replay_charge.state == "settled");
    REQUIRE(replay_charge.reserved == fee.amount);
    REQUIRE(replay_charge.actual.has_value());
    REQUIRE(*replay_charge.actual == fee.amount);
    REQUIRE(replay_charge.settled_at == charge.settled_at);
    quota = read_quota(*fixture, world, fee.unit);
    REQUIRE(quota.has_value());
    REQUIRE(quota->used == fee.amount);
    REQUIRE(quota->reserved == 0);

    // Caller-reconstructed replay fields cannot alter the stored result or settlement.
    CommitBatch altered = batch;
    altered.result = bytes_of("different-result");
    auto altered_outcome = store->install_result(altered, fee.task, claim->generation);
    const auto* altered_confirmed = confirmed_receipt(altered_outcome);
    REQUIRE(altered_confirmed->replayed);
    REQUIRE(altered_confirmed->receipt.result == batch.result);
    auto altered_charge = read_charge(*fixture, world, fee.ticket, fee.unit);
    REQUIRE(altered_charge.state == "settled");
    REQUIRE(altered_charge.settled_at == charge.settled_at);
    quota = read_quota(*fixture, world, fee.unit);
    REQUIRE(quota.has_value());
    REQUIRE(quota->used == fee.amount);
    REQUIRE(quota->reserved == 0);
    stream = read_stream(*fixture, world);
    REQUIRE(stream.head_seq == 1);
    REQUIRE(stream.facts == 1);

    // Admission replay returns the original terminal receipt/ticket, never a new charge.
    auto admitted_again = store->admit(fee.request);
    const auto* replay_admit = confirmed_receipt(admitted_again);
    REQUIRE(replay_admit->replayed);
    REQUIRE(replay_admit->receipt.state == CommandState::committed);
    REQUIRE(replay_admit->task.has_value());
    REQUIRE(replay_admit->task->id == fee.task);
    REQUIRE(replay_admit->task->ticket.has_value());
    REQUIRE(*replay_admit->task->ticket == fee.ticket);
    auto final_charge = read_charge(*fixture, world, fee.ticket, fee.unit);
    REQUIRE(final_charge.state == "settled");
    REQUIRE(final_charge.settled_at == charge.settled_at);
    REQUIRE(charge_count_for_origin(*fixture, world) == 1);
    quota = read_quota(*fixture, world, fee.unit);
    REQUIRE(quota.has_value());
    REQUIRE(quota->used == fee.amount);
    REQUIRE(quota->reserved == 0);
}

TEST_CASE("PostgreSQL non-committed terminal task results release reserved tickets once",
          "[integration][cell_pg][task_fee]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    apply_required_migrations(*fixture);

    CommandState state = CommandState::denied;
    SECTION("denied") { state = CommandState::denied; }
    SECTION("failed") { state = CommandState::failed; }
    const std::string state_text = state == CommandState::denied ? "denied" : "failed";

    auto world = seed_world(*fixture, "task.fee.result.released");
    configure_quota(*fixture, world, "credit", 100);
    auto store = open_store(*fixture);
    auto fee = admit_fee_task(*fixture, *store, world, fixture->now - 500, 25, "credit");
    auto claim = claim_task(*fixture, *store, world, fee.task);
    REQUIRE(claim.has_value());

    CommitBatch batch;
    batch.identity = world.identity;
    batch.digest = world.digest;
    batch.guard = world.guard;
    batch.now = UnixMillis{fixture->now};
    batch.terminal_state = state;
    batch.result_code = "task.rejected";
    batch.result = bytes_of("rejected-result");
    batch.retain_until = UnixMillis{fixture->now + 86400000};

    auto installed = store->install_result(batch, fee.task, claim->generation);
    const auto* confirmed = confirmed_receipt(installed);
    REQUIRE_FALSE(confirmed->replayed);
    REQUIRE(confirmed->receipt.state == state);
    REQUIRE(confirmed->receipt.result == batch.result);

    auto receipt = read_receipt(*fixture, world);
    REQUIRE(receipt.state == state_text);
    REQUIRE(receipt.terminal);
    REQUIRE(receipt.has_retain_until);
    REQUIRE(receipt.result_hex == hex_of(batch.result));
    REQUIRE(inbox_state(*fixture, world) == state_text);
    auto task_row = read_task(*fixture, world, fee.task);
    REQUIRE(task_row.state == "terminal");
    REQUIRE(task_ticket_equals(*fixture, world, fee.task, fee.ticket));
    REQUIRE_FALSE(task_row.result_null);
    REQUIRE(task_row.result_hex == hex_of(batch.result));

    auto charge = read_charge(*fixture, world, fee.ticket, fee.unit);
    REQUIRE(charge.state == "released");
    REQUIRE(charge.reserved == fee.amount);
    REQUIRE_FALSE(charge.actual.has_value());
    REQUIRE(charge.settled_at.has_value());
    REQUIRE(charge.matches);
    auto quota = read_quota(*fixture, world, fee.unit);
    REQUIRE(quota.has_value());
    REQUIRE(quota->limit == 100);
    REQUIRE(quota->used == 0);
    REQUIRE(quota->reserved == 0);

    auto replayed = store->install_result(batch, fee.task, claim->generation);
    const auto* replay_confirmed = confirmed_receipt(replayed);
    REQUIRE(replay_confirmed->replayed);
    REQUIRE(replay_confirmed->receipt.state == state);
    REQUIRE(replay_confirmed->receipt.result == batch.result);
    auto replay_charge = read_charge(*fixture, world, fee.ticket, fee.unit);
    REQUIRE(replay_charge.state == "released");
    REQUIRE_FALSE(replay_charge.actual.has_value());
    REQUIRE(replay_charge.settled_at == charge.settled_at);
    quota = read_quota(*fixture, world, fee.unit);
    REQUIRE(quota.has_value());
    REQUIRE(quota->used == 0);
    REQUIRE(quota->reserved == 0);
    REQUIRE(charge_count_for_origin(*fixture, world) == 1);
}

TEST_CASE("PostgreSQL cancel_command releases pending task tickets and blocks dispatched work",
          "[integration][cell_pg][task_fee]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    apply_required_migrations(*fixture);

    SECTION("pending task releases its reserved ticket and replays idempotently") {
        auto world = seed_world(*fixture, "task.fee.cancel");
        configure_quota(*fixture, world, "credit", 100);
        auto store = open_store(*fixture);
        auto fee = admit_fee_task(*fixture, *store, world, fixture->now - 500, 25, "credit");
        auto held = read_charge(*fixture, world, fee.ticket, fee.unit);
        REQUIRE(held.state == "reserved");

        auto outcome = store->cancel_command(cancel_request(world));
        const auto* confirmed = confirmed_receipt(outcome);
        REQUIRE_FALSE(confirmed->replayed);
        REQUIRE(confirmed->receipt.state == CommandState::cancelled);
        REQUIRE(confirmed->receipt.terminal_at.has_value());
        REQUIRE(confirmed->receipt.retain_until.has_value());
        const auto terminal_at = confirmed->receipt.terminal_at;
        const auto retain_until = confirmed->receipt.retain_until;

        auto receipt = read_receipt(*fixture, world);
        REQUIRE(receipt.state == "cancelled");
        REQUIRE(receipt.terminal);
        REQUIRE(receipt.has_retain_until);
        REQUIRE_FALSE(receipt.reconciliation_pending);
        REQUIRE(inbox_state(*fixture, world) == "cancelled");
        auto task_row = read_task(*fixture, world, fee.task);
        REQUIRE(task_row.state == "terminal");
        REQUIRE_FALSE(task_row.ticket_null);
        REQUIRE(task_ticket_equals(*fixture, world, fee.task, fee.ticket));
        REQUIRE(task_row.result_null);

        auto charge = read_charge(*fixture, world, fee.ticket, fee.unit);
        REQUIRE(charge.state == "released");
        REQUIRE(charge.reserved == fee.amount);
        REQUIRE_FALSE(charge.actual.has_value());
        REQUIRE(charge.settled_at.has_value());
        REQUIRE(charge.matches);
        auto quota = read_quota(*fixture, world, fee.unit);
        REQUIRE(quota.has_value());
        REQUIRE(quota->limit == 100);
        REQUIRE(quota->used == 0);
        REQUIRE(quota->reserved == 0);

        auto replay = store->cancel_command(cancel_request(world));
        const auto* replay_confirmed = confirmed_receipt(replay);
        REQUIRE(replay_confirmed->replayed);
        REQUIRE(replay_confirmed->receipt.state == CommandState::cancelled);
        REQUIRE(replay_confirmed->receipt.terminal_at == terminal_at);
        REQUIRE(replay_confirmed->receipt.retain_until == retain_until);
        auto replay_charge = read_charge(*fixture, world, fee.ticket, fee.unit);
        REQUIRE(replay_charge.state == "released");
        REQUIRE_FALSE(replay_charge.actual.has_value());
        REQUIRE(replay_charge.settled_at == charge.settled_at);
        quota = read_quota(*fixture, world, fee.unit);
        REQUIRE(quota.has_value());
        REQUIRE(quota->used == 0);
        REQUIRE(quota->reserved == 0);
        REQUIRE(charge_count_for_origin(*fixture, world) == 1);
    }

    SECTION("dispatch evidence rejects cancellation and keeps the reservation") {
        auto world = seed_world(*fixture, "task.fee.cancel.dispatch");
        configure_quota(*fixture, world, "credit", 100);
        auto store = open_store(*fixture);
        auto fee = admit_fee_task(*fixture, *store, world, fixture->now - 500, 25, "credit");
        auto claim = claim_task(*fixture, *store, world, fee.task);
        REQUIRE(claim.has_value());
        auto dispatched = dispatch_task(*store, world, *claim);
        INFO(dispatched.error.code << ": " << dispatched.error.message);
        REQUIRE(dispatched.observation == TaskBoundaryObservation::confirmed);

        auto outcome = store->cancel_command(cancel_request(world));
        const auto* failure = not_committed(outcome);
        REQUIRE(failure != nullptr);
        REQUIRE(failure->reason.code == "cell.command_in_flight");

        REQUIRE(read_receipt(*fixture, world).state == "accepted");
        REQUIRE(inbox_state(*fixture, world) == "accepted");
        auto task_row = read_task(*fixture, world, fee.task);
        REQUIRE(task_row.state == "dispatching");
        REQUIRE(attempt_count(*fixture, world, fee.task) == 1);
        auto charge = read_charge(*fixture, world, fee.ticket, fee.unit);
        REQUIRE(charge.state == "reserved");
        REQUIRE(charge.reserved == fee.amount);
        REQUIRE_FALSE(charge.actual.has_value());
        REQUIRE_FALSE(charge.settled_at.has_value());
        REQUIRE(charge.matches);
        auto quota = read_quota(*fixture, world, fee.unit);
        REQUIRE(quota.has_value());
        REQUIRE(quota->used == 0);
        REQUIRE(quota->reserved == fee.amount);
    }
}

TEST_CASE("PostgreSQL deadline expiry releases pending task tickets and protects attempts",
          "[integration][cell_pg][task_fee]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    apply_required_migrations(*fixture);

    SECTION("undispatched pending task releases its ticket and quota") {
        auto world = seed_world(*fixture, "task.fee.expire");
        configure_quota(*fixture, world, "credit", 100);
        auto store = open_store(*fixture);
        auto fee =
            admit_fee_task(*fixture, *store, world, fixture->now - 1000, 25, "credit", -1000);
        auto held = read_charge(*fixture, world, fee.ticket, fee.unit);
        REQUIRE(held.state == "reserved");

        const auto report = require_expiry(store->expire_due_commands(expiry_request(world)));
        REQUIRE(report.expired == 1);
        REQUIRE(report.reconciliation_marked == 0);
        REQUIRE(report.skipped == 0);

        auto receipt = read_receipt(*fixture, world);
        REQUIRE(receipt.state == "failed");
        REQUIRE(receipt.result_code == "deadline_exceeded");
        REQUIRE(receipt.terminal);
        REQUIRE(receipt.has_retain_until);
        REQUIRE_FALSE(receipt.reconciliation_pending);
        REQUIRE(inbox_state(*fixture, world) == "failed");
        auto task_row = read_task(*fixture, world, fee.task);
        REQUIRE(task_row.state == "terminal");
        REQUIRE(task_ticket_equals(*fixture, world, fee.task, fee.ticket));

        auto charge = read_charge(*fixture, world, fee.ticket, fee.unit);
        REQUIRE(charge.state == "released");
        REQUIRE(charge.reserved == fee.amount);
        REQUIRE_FALSE(charge.actual.has_value());
        REQUIRE(charge.settled_at.has_value());
        REQUIRE(charge.matches);
        auto quota = read_quota(*fixture, world, fee.unit);
        REQUIRE(quota.has_value());
        REQUIRE(quota->limit == 100);
        REQUIRE(quota->used == 0);
        REQUIRE(quota->reserved == 0);

        const auto again = require_expiry(store->expire_due_commands(expiry_request(world)));
        REQUIRE(again.expired == 0);
        REQUIRE(again.reconciliation_marked == 0);
        auto replay_charge = read_charge(*fixture, world, fee.ticket, fee.unit);
        REQUIRE(replay_charge.state == "released");
        REQUIRE(replay_charge.settled_at == charge.settled_at);
        quota = read_quota(*fixture, world, fee.unit);
        REQUIRE(quota.has_value());
        REQUIRE(quota->used == 0);
        REQUIRE(quota->reserved == 0);
    }

    SECTION("attempt evidence marks reconciliation and keeps the reservation") {
        auto world = seed_world(*fixture, "task.fee.expire.attempt");
        configure_quota(*fixture, world, "credit", 100);
        auto store = open_store(*fixture);
        auto fee = admit_fee_task(*fixture, *store, world, fixture->now - 500, 25, "credit");
        auto claim = claim_task(*fixture, *store, world, fee.task);
        REQUIRE(claim.has_value());
        auto dispatched = dispatch_task(*store, world, *claim);
        INFO(dispatched.error.code << ": " << dispatched.error.message);
        REQUIRE(dispatched.observation == TaskBoundaryObservation::confirmed);

        Args update;
        update.id(world.stream.tenant);
        update.id(world.principal);
        update.id(world.stream.stream);
        update.add(world.identity.key.action);
        update.id(world.identity.key.command);
        sql(fixture->conn,
            "UPDATE oly_cell.receipts SET execution_deadline_ms = oly_cell.wall_ms() - 1 "
            "WHERE tenant_id = $1 AND principal_id = $2 AND stream_id = $3 "
            "AND action = $4 AND command_id = $5",
            update);

        const auto report = require_expiry(store->expire_due_commands(expiry_request(world)));
        REQUIRE(report.expired == 0);
        REQUIRE(report.reconciliation_marked == 1);
        REQUIRE(report.skipped == 0);

        auto receipt = read_receipt(*fixture, world);
        REQUIRE(receipt.state == "accepted");
        REQUIRE(receipt.reconciliation_pending);
        REQUIRE(inbox_state(*fixture, world) == "accepted");
        auto task_row = read_task(*fixture, world, fee.task);
        REQUIRE(task_row.state == "dispatching");
        REQUIRE(attempt_count(*fixture, world, fee.task) == 1);
        auto charge = read_charge(*fixture, world, fee.ticket, fee.unit);
        REQUIRE(charge.state == "reserved");
        REQUIRE(charge.reserved == fee.amount);
        REQUIRE_FALSE(charge.actual.has_value());
        REQUIRE_FALSE(charge.settled_at.has_value());
        REQUIRE(charge.matches);
        auto quota = read_quota(*fixture, world, fee.unit);
        REQUIRE(quota.has_value());
        REQUIRE(quota->limit == 100);
        REQUIRE(quota->used == 0);
        REQUIRE(quota->reserved == fee.amount);

        const auto again = require_expiry(store->expire_due_commands(expiry_request(world)));
        REQUIRE(again.expired == 0);
        REQUIRE(again.reconciliation_marked == 0);
        auto replay_charge = read_charge(*fixture, world, fee.ticket, fee.unit);
        REQUIRE(replay_charge.state == "reserved");
        REQUIRE(replay_charge.reserved == fee.amount);
        REQUIRE_FALSE(replay_charge.actual.has_value());
        REQUIRE_FALSE(replay_charge.settled_at.has_value());
        quota = read_quota(*fixture, world, fee.unit);
        REQUIRE(quota.has_value());
        REQUIRE(quota->used == 0);
        REQUIRE(quota->reserved == fee.amount);
    }
}
