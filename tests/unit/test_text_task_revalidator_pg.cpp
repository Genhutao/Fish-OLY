// Real PostgreSQL integration for pure-text task result revalidation.
// Recovered evidence is never installed directly: the revalidator decodes the admitted
// envelope/result, binds it to the known claim/intent/completion, reads CURRENT authority
// and builds a fresh guard. The journal payload itself is never rewritten.
#include "support/cell_pg_fixture.hpp"
#include <oly/cell_pg/postgres_store.hpp>
#include <oly/cell_svc/task_result_codec.hpp>
#include <oly/cell_svc/text_task.hpp>
#include <oly/cell_svc/text_task_revalidator.hpp>
#include <oly/core/hash.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

using namespace oly;
using namespace oly::cell;
using namespace oly::cell_svc;
using namespace oly::test::cell_pg;

namespace {
void apply_revalidator_migrations(PGconn* conn) {
    const char* root = std::getenv("OLY_SOURCE_ROOT");
    for (const auto* name : {"0002_task_runner_dispatch_guard", "0003_dispatch_authorization",
                             "0006_task_result_journal"}) {
        Args args;
        args.add(name);
        auto installed = sql(conn, "SELECT 1 FROM oly_cell.schema_migrations WHERE candidate=$1",
                             args);
        if (PQntuples(installed) == 1) continue;
        std::ifstream file(std::string(root && *root ? root : ".") + "/schema/" + name + ".sql",
                           std::ios::binary);
        REQUIRE(file.good());
        const std::string script{std::istreambuf_iterator<char>(file),
                                 std::istreambuf_iterator<char>()};
        PgResult result{PQexec(conn, script.c_str())};
        REQUIRE(static_cast<PGresult*>(result) != nullptr);
        INFO(PQresultErrorMessage(result));
        REQUIRE(PQresultStatus(result) == PGRES_COMMAND_OK);
    }
}

std::vector<std::byte> unhex(std::string_view hex) {
    const auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    REQUIRE(hex.size() % 2 == 0);
    std::vector<std::byte> bytes;
    bytes.reserve(hex.size() / 2);
    for (std::size_t i = 0; i < hex.size(); i += 2) {
        const int hi = nibble(hex[i]);
        const int lo = nibble(hex[i + 1]);
        REQUIRE(hi >= 0);
        REQUIRE(lo >= 0);
        bytes.push_back(static_cast<std::byte>(hi << 4 | lo));
    }
    return bytes;
}

struct World {
    std::string dsn;
    StreamKey stream;
    PrincipalId principal;
    PartitionId partition;
    OwnerEpoch epoch;
    std::uint64_t permissions{7};
    std::uint64_t required_permissions{2};
    CommandIdentity identity;
    RequestDigest digest;
    TextTaskEnvelope envelope;
    TextTaskResult payload;
    TaskClaim claim;
    TaskDispatchIntent intent;
    CommitBatch original_batch;
};

World seed(Fixture& f, PostgresCellStore& store, bool with_usage = true) {
    World w;
    w.dsn = f.dsn;
    w.stream = f.next_unassigned_stream();
    w.principal = f.next_id<PrincipalId>();
    const auto authority = f.seed(w.stream);
    w.epoch = authority.epoch;
    w.partition = partition_for(w.stream);

    Args head;
    head.id(w.stream.tenant);
    head.id(w.stream.stream);
    head.integer(w.partition.value);
    sql(f.conn, "INSERT INTO oly_cell.stream_heads (tenant_id,stream_id,partition_id,head_seq,"
        "state_revision,policy_revision,acl_revision,lifecycle,state_schema,current_state) "
        "VALUES ($1,$2,$3,0,0,0,1,'active',1,''::bytea)", head);
    Args acl;
    acl.id(w.stream.tenant);
    acl.id(w.stream.stream);
    acl.id(w.principal);
    sql(f.conn, "INSERT INTO oly_cell.acl (tenant_id,stream_id,principal_id,permissions,revision) "
        "VALUES ($1,$2,$3,7,1)", acl);

    w.identity.key = {w.stream, w.principal, "text.task.result", f.next_id<CommandId>()};
    w.identity.issuer_generation = Generation{1};
    w.identity.issued_at = UnixMillis{f.now - 1000};
    w.identity.admission_until = UnixMillis{f.now + 60000};
    w.identity.authentication = sha256(std::vector<std::byte>{std::byte{0x44}});
    w.digest = {1, sha256(std::vector<std::byte>{std::byte{0x45}})};

    w.envelope.origin = w.identity;
    w.envelope.digest = w.digest;
    w.envelope.prompt = "summarize this bounded text";
    w.envelope.max_output_bytes = 64;
    w.envelope.provider = "test-provider";
    w.envelope.model = "test-model";
    w.envelope.config_version = "v1";
    w.envelope.required_permissions = w.required_permissions;
    w.envelope.admission_guard = {w.partition, w.epoch,
                                  {Sequence{0}, Revision{0}, Revision{0}, Revision{1}},
                                  w.required_permissions};
    w.envelope.receipt_retention_ms = 3600000;
    auto encoded_envelope = encode_text_task_envelope(w.envelope);
    REQUIRE(encoded_envelope);

    w.payload.output = "bounded answer";
    w.payload.provider = w.envelope.provider;
    w.payload.model = w.envelope.model;
    if (with_usage) {
        w.payload.input_tokens = 7;
        w.payload.output_tokens = 3;
    }
    auto encoded_result = encode_text_task_result(w.payload);
    REQUIRE(encoded_result);

    AdmissionRequest admission;
    admission.identity = w.identity;
    admission.digest = w.digest;
    admission.guard = w.envelope.admission_guard;
    admission.now = UnixMillis{f.now};
    admission.execution_deadline = UnixMillis{f.now + 30000};
    admission.canonical_input = *encoded_envelope;
    const TaskId task = f.next_id<TaskId>();
    AdmissionRequest::TaskAdmission task_admission;
    task_admission.task = task;
    task_admission.ready_at = UnixMillis{f.now};
    task_admission.ticket = std::nullopt;
    task_admission.input_schema = 1;
    task_admission.input = *encoded_envelope;
    admission.task = std::move(task_admission);
    auto admitted = store.admit(admission);
    auto confirmed = std::get_if<ConfirmedReceipt>(&admitted);
    REQUIRE(confirmed != nullptr);
    REQUIRE(confirmed->task.has_value());
    REQUIRE(confirmed->task->id == task);
    REQUIRE(confirmed->task->input == *encoded_envelope);

    Args claimed;
    claimed.id(w.stream.tenant);
    claimed.id(task);
    sql(f.conn, "UPDATE oly_cell.tasks SET state='claimed',generation=2,attempt=1,"
        "claim_until_ms=oly_cell.wall_ms()+60000 WHERE tenant_id=$1 AND task_id=$2", claimed);

    w.claim.task.id = task;
    w.claim.task.stream = w.stream;
    w.claim.task.origin = w.identity.key.command;
    w.claim.task.state = TaskState::claimed;
    w.claim.task.generation = Generation{2};
    w.claim.task.attempt = Attempt{1};
    w.claim.task.ready_at = UnixMillis{f.now};
    w.claim.task.execution_deadline = admission.execution_deadline;
    w.claim.task.ticket = std::nullopt;
    w.claim.task.input = *encoded_envelope;
    w.claim.generation = Generation{2};
    w.claim.claim_until = UnixMillis{f.now + 60000};
    w.intent = {{task, w.stream, w.epoch, Generation{2}, Attempt{1}},
                "text-test-supplier", "text-test-effect", true};

    auto& batch = w.original_batch;
    batch.identity = w.identity;
    batch.digest = w.digest;
    batch.guard = w.envelope.admission_guard;
    batch.now = UnixMillis{f.now};
    batch.terminal_state = CommandState::committed;
    batch.result_code = "model-text-ok";
    batch.result = *encoded_result;
    batch.retain_until = UnixMillis{f.now + 86400000};
    batch.lifecycle = Lifecycle::active;
    batch.facts = {{f.next_id<EventId>(), 1, "model.text.completed", batch.result,
                    std::nullopt}};
    return w;
}

TaskKnownResult known_result(const World& w) {
    TaskKnownResult known;
    known.claim = w.claim;
    known.intent = w.intent;
    known.completion.kind = TaskCompletion::Kind::delivered;
    known.completion.task = w.claim.task.id;
    known.completion.stream = w.stream;
    known.completion.generation = w.claim.generation;
    known.completion.result = w.original_batch;
    return known;
}

void retain_known(PostgresCellStore& store, const TaskKnownResult& known) {
    auto payload = encode_task_known_result(known);
    REQUIRE(payload);
    TaskResultRecord record{known.intent.claim, task_result_codec_version, *payload,
                            sha256(*payload)};
    auto retained = store.retain_result(record);
    REQUIRE(retained.observation == TaskBoundaryObservation::confirmed);
}

struct TaskRow {
    std::string state;
    std::int64_t generation{};
    std::int64_t attempt{};
};

TaskRow task_row(Fixture& f, const World& w) {
    Args args;
    args.id(w.stream.tenant);
    args.id(w.claim.task.id);
    auto row = sql(f.conn, "SELECT state::text,generation,attempt FROM oly_cell.tasks "
        "WHERE tenant_id=$1 AND task_id=$2", args);
    REQUIRE(PQntuples(row) == 1);
    TaskRow out;
    out.state = text(row, 0, 0);
    out.generation = integer(row, 0, 1);
    out.attempt = integer(row, 0, 2);
    return out;
}

std::string receipt_state(Fixture& f, const World& w) {
    Args args;
    args.id(w.stream.tenant);
    args.id(w.principal);
    args.id(w.stream.stream);
    args.add(w.identity.key.action);
    args.id(w.identity.key.command);
    auto row = sql(f.conn, "SELECT state::text FROM oly_cell.receipts "
        "WHERE tenant_id=$1 AND principal_id=$2 AND stream_id=$3 AND action=$4 "
        "AND command_id=$5", args);
    REQUIRE(PQntuples(row) == 1);
    return text(row, 0, 0);
}

std::int64_t receipt_count(Fixture& f, const World& w) {
    Args args;
    args.id(w.stream.tenant);
    args.id(w.principal);
    args.id(w.stream.stream);
    args.add(w.identity.key.action);
    args.id(w.identity.key.command);
    auto row = sql(f.conn, "SELECT count(*) FROM oly_cell.receipts "
        "WHERE tenant_id=$1 AND principal_id=$2 AND stream_id=$3 AND action=$4 "
        "AND command_id=$5", args);
    REQUIRE(PQntuples(row) == 1);
    return integer(row, 0, 0);
}

std::vector<std::byte> receipt_result(Fixture& f, const World& w) {
    Args args;
    args.id(w.stream.tenant);
    args.id(w.principal);
    args.id(w.stream.stream);
    args.add(w.identity.key.action);
    args.id(w.identity.key.command);
    auto row = sql(f.conn, "SELECT encode(result,'hex') FROM oly_cell.receipts "
        "WHERE tenant_id=$1 AND principal_id=$2 AND stream_id=$3 AND action=$4 "
        "AND command_id=$5", args);
    REQUIRE(PQntuples(row) == 1);
    return unhex(text(row, 0, 0));
}

StreamVersion head_version(Fixture& f, const StreamKey& stream) {
    Args args;
    args.id(stream.tenant);
    args.id(stream.stream);
    auto row = sql(f.conn, "SELECT head_seq,state_revision,policy_revision,acl_revision "
        "FROM oly_cell.stream_heads WHERE tenant_id=$1 AND stream_id=$2", args);
    REQUIRE(PQntuples(row) == 1);
    return {Sequence{integer(row, 0, 0)}, Revision{integer(row, 0, 1)},
            Revision{integer(row, 0, 2)}, Revision{integer(row, 0, 3)}};
}

std::int64_t fact_count(Fixture& f, const StreamKey& stream) {
    Args args;
    args.id(stream.tenant);
    args.id(stream.stream);
    auto row = sql(f.conn, "SELECT count(*) FROM oly_cell.facts "
        "WHERE tenant_id=$1 AND stream_id=$2", args);
    REQUIRE(PQntuples(row) == 1);
    return integer(row, 0, 0);
}

bool journal_outstanding(Fixture& f, const World& w) {
    Args args;
    args.id(w.stream.tenant);
    args.id(w.claim.task.id);
    auto row = sql(f.conn, "SELECT installed_at_ms IS NULL FROM oly_cell.task_result_journal "
        "WHERE tenant_id=$1 AND task_id=$2", args);
    REQUIRE(PQntuples(row) == 1);
    return text(row, 0, 0) == "t";
}

bool journal_installed_for_origin(Fixture& f, const World& w) {
    Args args;
    args.id(w.stream.tenant);
    args.id(w.claim.task.id);
    args.id(w.identity.key.command);
    auto row = sql(f.conn, "SELECT installed_at_ms IS NOT NULL, "
        "installed_command_id=$3::bytea FROM oly_cell.task_result_journal "
        "WHERE tenant_id=$1 AND task_id=$2", args);
    REQUIRE(PQntuples(row) == 1);
    return text(row, 0, 0) == "t" && text(row, 0, 1) == "t";
}

void require_untouched(Fixture& f, const World& w) {
    const auto task = task_row(f, w);
    REQUIRE(task.state == "claimed");
    REQUIRE(task.generation == w.claim.generation.value);
    REQUIRE(task.attempt == w.claim.task.attempt.value);
    REQUIRE(receipt_state(f, w) == "accepted");
    REQUIRE(journal_outstanding(f, w));
    REQUIRE(fact_count(f, w.stream) == 0);
}

void require_task_terminal(Fixture& f, const World& w) {
    const auto task = task_row(f, w);
    REQUIRE(task.state == "terminal");
    REQUIRE(task.generation == w.claim.generation.value);
    REQUIRE(task.attempt == w.claim.task.attempt.value);
    Args receipt;
    receipt.id(w.stream.tenant);
    receipt.id(w.principal);
    receipt.id(w.stream.stream);
    receipt.add(w.identity.key.action);
    receipt.id(w.identity.key.command);
    auto result = sql(f.conn, "SELECT state::text,result_code FROM oly_cell.receipts "
        "WHERE tenant_id=$1 AND principal_id=$2 AND stream_id=$3 AND action=$4 "
        "AND command_id=$5", receipt);
    REQUIRE(PQntuples(result) == 1);
    REQUIRE(text(result, 0, 0) == "committed");
    REQUIRE(text(result, 0, 1) == "model-text-ok");
    REQUIRE(journal_installed_for_origin(f, w));
}

CommitBatch require_revalidated(TextTaskRevalidator& revalidator, const TaskKnownResult& known) {
    auto outcome = revalidator.revalidate(known);
    REQUIRE(outcome);
    REQUIRE(outcome->has_value());
    return **outcome;
}

void require_error(TextTaskRevalidator& revalidator, const TaskKnownResult& known,
                   const char* code) {
    auto outcome = revalidator.revalidate(known);
    REQUIRE_FALSE(outcome);
    CHECK(outcome.error().code == code);
}

// Migrations are applied BEFORE opening the adapter: the adapter probes schema
// capabilities at open, and retained-result authorization needs migration 0003.
std::unique_ptr<PostgresCellStore> open_store(Fixture& f) {
    apply_revalidator_migrations(f.conn);
    PostgresStoreOptions options;
    options.connection_string = f.dsn;
    auto opened = PostgresCellStore::open(std::move(options));
    REQUIRE(opened);
    return std::move(*opened);
}

void install_new_owner(Fixture& f, const StreamKey& stream, OwnerEpoch& epoch) {
    Args partition;
    partition.integer(partition_for(stream).value);
    auto owner = sql(f.conn, "SELECT owner_epoch FROM oly_cell.partitions WHERE partition_id=$1",
                     partition);
    REQUIRE(PQntuples(owner) == 1);
    epoch = OwnerEpoch{integer(owner, 0, 0) + 1};
    Args update;
    update.integer(partition_for(stream).value);
    update.id(f.next_id<CellId>());
    update.integer(epoch.value);
    sql(f.conn, "UPDATE oly_cell.partitions SET cell_id=$2,owner_epoch=$3 WHERE partition_id=$1",
        update);
}

// An unrelated committed append advances the head version while the task result is
// still only retained evidence.
void append_one_fact(Fixture& f, PostgresCellStore& store, const World& w) {
    CommandIdentity identity = w.identity;
    identity.key.action = "text.task.append";
    identity.key.command = f.next_id<CommandId>();
    RequestDigest digest{1, sha256(std::vector<std::byte>{std::byte{0x71}})};
    AdmissionRequest admission;
    admission.identity = identity;
    admission.digest = digest;
    admission.guard = {w.partition, w.epoch,
                       {Sequence{0}, Revision{0}, Revision{0}, Revision{1}},
                       w.required_permissions};
    admission.now = UnixMillis{f.now};
    admission.execution_deadline = UnixMillis{f.now + 30000};
    admission.canonical_input = {std::byte{0x72}};
    auto admitted = store.admit(admission);
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(admitted));

    CommitBatch batch;
    batch.identity = identity;
    batch.digest = digest;
    batch.guard = admission.guard;
    batch.now = UnixMillis{f.now};
    batch.terminal_state = CommandState::committed;
    batch.result_code = "append-ok";
    batch.result = {std::byte{0x73}};
    batch.retain_until = UnixMillis{f.now + 86400000};
    batch.lifecycle = Lifecycle::active;
    batch.facts = {{f.next_id<EventId>(), 1, "text.task.append", {std::byte{0x74}},
                    std::nullopt}};
    auto committed = store.commit(batch);
    auto confirmed = std::get_if<ConfirmedReceipt>(&committed);
    REQUIRE(confirmed != nullptr);
    REQUIRE_FALSE(confirmed->replayed);
}
} // namespace

TEST_CASE("PostgreSQL text task revalidation preserves the result and refreshes the guard",
          "[integration][cell_pg][task_result_revalidator]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set");
    auto store = open_store(*fixture);
    auto world = seed(*fixture, *store);
    auto known = known_result(world);
    retain_known(*store, known);
    auto clock = [now = fixture->now] { return UnixMillis{now}; };
    TextTaskRevalidator revalidator(*store, world.partition, world.epoch, std::nullopt, clock);

    SECTION("a fresh guard is built from the current authority snapshot") {
        const auto fresh = require_revalidated(revalidator, known);
        REQUIRE(fresh.guard.partition == world.partition);
        REQUIRE(fresh.guard.epoch == world.epoch);
        REQUIRE(fresh.guard.expected == head_version(*fixture, world.stream));
        REQUIRE(fresh.guard.expected ==
                (StreamVersion{Sequence{0}, Revision{0}, Revision{0}, Revision{1}}));
        REQUIRE(fresh.guard.required_permissions == world.required_permissions);
        REQUIRE(fresh.now == UnixMillis{fixture->now});
        REQUIRE(fresh.retain_until ==
                UnixMillis{fixture->now + world.envelope.receipt_retention_ms});
        REQUIRE(fresh.retain_until >= fresh.now);

        // The recovered business payload is untouched, including every identity field.
        const auto& original = world.original_batch;
        REQUIRE(fresh.identity.format == original.identity.format);
        REQUIRE(fresh.identity.key == original.identity.key);
        REQUIRE(fresh.identity.issuer_generation == original.identity.issuer_generation);
        REQUIRE(fresh.identity.issued_at == original.identity.issued_at);
        REQUIRE(fresh.identity.admission_until == original.identity.admission_until);
        REQUIRE(fresh.identity.authentication == original.identity.authentication);
        REQUIRE(fresh.digest == original.digest);
        REQUIRE(fresh.result == original.result);
        REQUIRE(fresh.result_code == original.result_code);
        REQUIRE(fresh.facts.size() == original.facts.size());
        REQUIRE(fresh.facts[0].event == original.facts[0].event);
        REQUIRE(fresh.facts[0].schema_version == original.facts[0].schema_version);
        REQUIRE(fresh.facts[0].kind == original.facts[0].kind);
        REQUIRE(fresh.facts[0].payload == original.facts[0].payload);
        REQUIRE(fresh.facts[0].caused_by == original.facts[0].caused_by);

        // Revalidation is read-only: task, receipt, journal and stream are untouched.
        REQUIRE(task_row(*fixture, world).state == "claimed");
        REQUIRE(receipt_state(*fixture, world) == "accepted");
        REQUIRE(journal_outstanding(*fixture, world));
        REQUIRE(fact_count(*fixture, world.stream) == 0);
    }

    SECTION("install terminalizes once and a replay produces no second result") {
        const auto fresh = require_revalidated(revalidator, known);
        auto installed = store->install_result(fresh, world.claim.task.id,
                                               world.claim.generation);
        auto confirmed = std::get_if<ConfirmedReceipt>(&installed);
        REQUIRE(confirmed != nullptr);
        REQUIRE_FALSE(confirmed->replayed);
        REQUIRE(confirmed->receipt.result == fresh.result);
        require_task_terminal(*fixture, world);
        const auto version_after_install = head_version(*fixture, world.stream);
        const auto facts_after_install = fact_count(*fixture, world.stream);
        REQUIRE(version_after_install ==
                (StreamVersion{Sequence{1}, Revision{0}, Revision{0}, Revision{1}}));
        REQUIRE(facts_after_install == 1);
        REQUIRE(receipt_count(*fixture, world) == 1);

        // A second revalidation only reads; the terminal receipt rejects a second result.
        const auto again = require_revalidated(revalidator, known);
        REQUIRE(head_version(*fixture, world.stream) == version_after_install);
        REQUIRE(fact_count(*fixture, world.stream) == facts_after_install);
        REQUIRE(journal_installed_for_origin(*fixture, world));

        auto replayed = store->install_result(again, world.claim.task.id,
                                              world.claim.generation);
        auto replayed_receipt = std::get_if<ConfirmedReceipt>(&replayed);
        REQUIRE(replayed_receipt != nullptr);
        REQUIRE(replayed_receipt->replayed);
        REQUIRE(head_version(*fixture, world.stream) == version_after_install);
        REQUIRE(fact_count(*fixture, world.stream) == facts_after_install);
        REQUIRE(receipt_count(*fixture, world) == 1);
        require_task_terminal(*fixture, world);
    }
}

TEST_CASE("PostgreSQL text task revalidation follows a concurrently advanced head version",
          "[integration][cell_pg][task_result_revalidator]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set");
    auto store = open_store(*fixture);
    auto world = seed(*fixture, *store);
    auto known = known_result(world);
    retain_known(*store, known);

    append_one_fact(*fixture, *store, world);
    REQUIRE(head_version(*fixture, world.stream) ==
            (StreamVersion{Sequence{1}, Revision{0}, Revision{0}, Revision{1}}));
    REQUIRE(fact_count(*fixture, world.stream) == 1);
    REQUIRE(task_row(*fixture, world).state == "claimed");

    auto clock = [now = fixture->now] { return UnixMillis{now}; };
    TextTaskRevalidator revalidator(*store, world.partition, world.epoch, std::nullopt, clock);
    const auto fresh = require_revalidated(revalidator, known);
    REQUIRE(fresh.guard.expected ==
            (StreamVersion{Sequence{1}, Revision{0}, Revision{0}, Revision{1}}));

    // Revalidation itself did not write or dispatch anything.
    REQUIRE(head_version(*fixture, world.stream) ==
            (StreamVersion{Sequence{1}, Revision{0}, Revision{0}, Revision{1}}));
    REQUIRE(fact_count(*fixture, world.stream) == 1);
    REQUIRE(task_row(*fixture, world).state == "claimed");
    REQUIRE(receipt_state(*fixture, world) == "accepted");
    REQUIRE(journal_outstanding(*fixture, world));

    auto installed = store->install_result(fresh, world.claim.task.id,
                                           world.claim.generation);
    auto confirmed = std::get_if<ConfirmedReceipt>(&installed);
    REQUIRE(confirmed != nullptr);
    REQUIRE_FALSE(confirmed->replayed);
    require_task_terminal(*fixture, world);
    // One concurrent fact plus the task's own preserved fact; no hidden extra effects.
    REQUIRE(head_version(*fixture, world.stream) ==
            (StreamVersion{Sequence{2}, Revision{0}, Revision{0}, Revision{1}}));
    REQUIRE(fact_count(*fixture, world.stream) == 2);
}

TEST_CASE("PostgreSQL text task revalidation denies revoked, frozen and stale evidence",
          "[integration][cell_pg][task_result_revalidator]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set");
    auto store = open_store(*fixture);
    auto world = seed(*fixture, *store);
    auto known = known_result(world);
    retain_known(*store, known);
    auto clock = [now = fixture->now] { return UnixMillis{now}; };

    SECTION("ACL revocation denies installation and keeps the journal evidence") {
        fixture->set_acl(world.stream, world.principal, 0, 2);
        TextTaskRevalidator revalidator(*store, world.partition, world.epoch,
                                        std::nullopt, clock);
        require_error(revalidator, known, "cell.text_task_revalidation_denied");
        require_untouched(*fixture, world);
    }

    SECTION("frozen lifecycle denies installation and keeps the journal evidence") {
        Args freeze;
        freeze.id(world.stream.tenant);
        freeze.id(world.stream.stream);
        sql(fixture->conn, "UPDATE oly_cell.stream_heads SET lifecycle='frozen',"
            "state_revision=state_revision+1,policy_revision=policy_revision+1 "
            "WHERE tenant_id=$1 AND stream_id=$2", freeze);
        TextTaskRevalidator revalidator(*store, world.partition, world.epoch,
                                        std::nullopt, clock);
        require_error(revalidator, known, "cell.text_task_revalidation_denied");
        require_untouched(*fixture, world);
    }

    SECTION("a previous owner epoch cannot install for the current owner") {
        OwnerEpoch current;
        install_new_owner(*fixture, world.stream, current);
        REQUIRE(current.value > world.epoch.value);
        TextTaskRevalidator revalidator(*store, world.partition, world.epoch,
                                        std::nullopt, clock);
        require_error(revalidator, known, "cell.stale_owner");
        require_untouched(*fixture, world);
    }
}

TEST_CASE("PostgreSQL text task revalidation rejects untrusted evidence",
          "[integration][cell_pg][task_result_revalidator]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set");
    auto store = open_store(*fixture);
    auto world = seed(*fixture, *store);
    auto known = known_result(world);
    retain_known(*store, known);
    auto clock = [now = fixture->now] { return UnixMillis{now}; };
    TextTaskRevalidator revalidator(*store, world.partition, world.epoch, std::nullopt, clock);

    SECTION("an undecodable envelope is invalid evidence") {
        auto mutated = known;
        mutated.claim.task.input = {std::byte{0x00}};
        require_error(revalidator, mutated, "cell.text_task_evidence_invalid");
        require_untouched(*fixture, world);
    }

    SECTION("a mismatched claim/intent scope is refused") {
        auto mutated = known;
        mutated.intent.claim.attempt = Attempt{9};
        require_error(revalidator, mutated, "cell.text_task_scope_mismatch");
        require_untouched(*fixture, world);
    }

    SECTION("a result identity from another command is refused") {
        auto mutated = known;
        mutated.completion.result.identity.key.command = fixture->next_id<CommandId>();
        require_error(revalidator, mutated, "cell.text_task_scope_mismatch");
        require_untouched(*fixture, world);
    }

    SECTION("a result digest from another request is refused") {
        auto mutated = known;
        mutated.completion.result.digest = {1, sha256(std::vector<std::byte>{std::byte{0x99}})};
        require_error(revalidator, mutated, "cell.text_task_scope_mismatch");
        require_untouched(*fixture, world);
    }

    SECTION("an undecodable result frame is refused") {
        auto mutated = known;
        mutated.completion.result.result = {std::byte{0x7e}};
        mutated.completion.result.facts[0].payload = mutated.completion.result.result;
        require_error(revalidator, mutated, "cell.text_task_result_invalid");
        require_untouched(*fixture, world);
    }

    SECTION("output above the admitted bound is refused") {
        TextTaskResult oversized;
        oversized.output.assign(world.envelope.max_output_bytes + 1, 'x');
        oversized.provider = world.envelope.provider;
        oversized.model = world.envelope.model;
        auto encoded = encode_text_task_result(oversized);
        REQUIRE(encoded);
        auto mutated = known;
        mutated.completion.result.result = *encoded;
        mutated.completion.result.facts[0].payload = *encoded;
        require_error(revalidator, mutated, "cell.text_task_output_too_large");
        require_untouched(*fixture, world);
    }

    SECTION("a provider/model not bound by the task is refused") {
        auto wrong = world.payload;
        wrong.model = "other-model";
        auto encoded = encode_text_task_result(wrong);
        REQUIRE(encoded);
        auto mutated = known;
        mutated.completion.result.result = *encoded;
        mutated.completion.result.facts[0].payload = *encoded;
        require_error(revalidator, mutated, "cell.text_task_provider_mismatch");
        require_untouched(*fixture, world);
    }

    SECTION("retention above the configured cap is refused") {
        TextTaskRevalidator capped(*store, world.partition, world.epoch,
            std::optional<std::int64_t>{world.envelope.receipt_retention_ms - 1}, clock);
        auto outcome = capped.revalidate(known);
        REQUIRE_FALSE(outcome);
        CHECK(outcome.error().code == "cell.text_task_retention_invalid");
        require_untouched(*fixture, world);
    }

    SECTION("retention timestamp overflow is refused") {
        auto overflowing_clock = [] {
            return UnixMillis{std::numeric_limits<std::int64_t>::max() - 100};
        };
        TextTaskRevalidator overflowing(*store, world.partition, world.epoch,
                                        std::nullopt, overflowing_clock);
        auto outcome = overflowing.revalidate(known);
        REQUIRE_FALSE(outcome);
        CHECK(outcome.error().code == "cell.text_task_retention_invalid");
        require_untouched(*fixture, world);
    }
}

TEST_CASE("PostgreSQL text task revalidation refuses unrelated business mutations",
          "[integration][cell_pg][task_result_revalidator]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set");
    auto store = open_store(*fixture);
    auto world = seed(*fixture, *store);
    const auto known = known_result(world);
    retain_known(*store, known);
    const auto original_evidence = encode_task_known_result(known);
    REQUIRE(original_evidence);
    auto clock = [now = fixture->now] { return UnixMillis{now}; };
    TextTaskRevalidator revalidator(*store, world.partition, world.epoch, std::nullopt, clock);

    for (unsigned mutation = 0; mutation < 16; ++mutation) {
        CAPTURE(mutation);
        auto mutated = known;
        auto& batch = mutated.completion.result;
        switch (mutation) {
        case 0:
            mutated.completion.kind = TaskCompletion::Kind::rejected;
            break;
        case 1:
            batch.terminal_state = CommandState::denied;
            break;
        case 2:
            batch.result_code = "unrelated-result";
            break;
        case 3:
            batch.lifecycle = Lifecycle::frozen;
            break;
        case 4:
            batch.current_state = {std::byte{0x52}};
            break;
        case 5:
            batch.acl = {{world.principal, 0}};
            break;
        case 6: {
            auto child = world.claim.task;
            child.id = fixture->next_id<TaskId>();
            child.state = TaskState::ready;
            child.generation = Generation{1};
            child.attempt = Attempt{0};
            batch.tasks.push_back(std::move(child));
            break;
        }
        case 7:
            batch.outbox = {{fixture->next_id<OutboxId>(), world.stream,
                world.identity.key.command, OutboxState::pending, world.claim.task.id,
                Generation{1}, "unrelated-effect", {std::byte{0x53}}}};
            break;
        case 8:
            batch.reservations = {{fixture->next_id<TicketId>(), world.principal,
                                   "tokens", 7}};
            break;
        case 9:
            batch.settlements = {{fixture->next_id<TicketId>(), ReservationState::settled, 7}};
            break;
        case 10:
            batch.facts.clear();
            break;
        case 11: {
            auto extra = batch.facts[0];
            extra.event = fixture->next_id<EventId>();
            batch.facts.push_back(std::move(extra));
            break;
        }
        case 12:
            batch.facts[0].kind = "unrelated.fact";
            break;
        case 13:
            batch.facts[0].schema_version = 2;
            break;
        case 14:
            batch.facts[0].payload.push_back(std::byte{0x54});
            break;
        case 15:
            batch.facts[0].event = EventId{};
            break;
        }
        require_error(revalidator, mutated, "cell.text_task_evidence_invalid");
        require_untouched(*fixture, world);
    }

    // Failed revalidation never rewrites the original known result or durable evidence.
    const auto unchanged = encode_task_known_result(known);
    REQUIRE(unchanged);
    REQUIRE(*unchanged == *original_evidence);
    Args journal;
    journal.id(world.stream.tenant);
    journal.id(world.claim.task.id);
    auto row = sql(fixture->conn,
        "SELECT encode(payload,'hex') FROM oly_cell.task_result_journal "
        "WHERE tenant_id=$1 AND task_id=$2", journal);
    REQUIRE(PQntuples(row) == 1);
    REQUIRE(unhex(text(row, 0, 0)) == *original_evidence);
}

TEST_CASE("PostgreSQL text task revalidation installs absent usage without zeroing it",
          "[integration][cell_pg][task_result_revalidator]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set");
    auto store = open_store(*fixture);
    auto world = seed(*fixture, *store, false);
    REQUIRE_FALSE(world.payload.input_tokens.has_value());
    REQUIRE_FALSE(world.payload.output_tokens.has_value());
    auto known = known_result(world);
    retain_known(*store, known);
    auto clock = [now = fixture->now] { return UnixMillis{now}; };
    TextTaskRevalidator revalidator(*store, world.partition, world.epoch, std::nullopt, clock);

    const auto fresh = require_revalidated(revalidator, known);
    auto installed = store->install_result(fresh, world.claim.task.id,
                                           world.claim.generation);
    auto confirmed = std::get_if<ConfirmedReceipt>(&installed);
    REQUIRE(confirmed != nullptr);
    REQUIRE_FALSE(confirmed->replayed);
    require_task_terminal(*fixture, world);

    const auto stored = receipt_result(*fixture, world);
    REQUIRE(stored == fresh.result);
    auto decoded = decode_text_task_result(stored);
    REQUIRE(decoded);
    REQUIRE(decoded->output == world.payload.output);
    REQUIRE_FALSE(decoded->input_tokens.has_value());
    REQUIRE_FALSE(decoded->output_tokens.has_value());
}
