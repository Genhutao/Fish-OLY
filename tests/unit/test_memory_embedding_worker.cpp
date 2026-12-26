// Tests for HttpMemoryEmbeddingProvider (real OpenAI-compatible HTTP protocol over
// loopback HttpTestServer) and app::MemoryEmbeddingWorker + PostgreSQL model-output
// journal + hybrid/vector recall fusion and consistency controls.
#include "support/world_pg_fixture.hpp"
#include "support/http_test_server.hpp"

#include <oly/app/memory_embedding_worker.hpp>
#include <oly/memory/embedding.hpp>
#include <oly/memory_pg/postgres_memory_store.hpp>

#include <boost/json.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace oly;
namespace bj = boost::json;
namespace mem = oly::memory;
namespace mp = oly::memory_pg;
namespace world_pg = oly::test::world_pg;
namespace cell_pg = oly::test::cell_pg;

namespace {

constexpr std::uint32_t kTestDims = 16;

std::vector<double> semantic_embed_for_text(std::string_view text) {
    std::vector<double> v(kTestDims, 0.0);
    // Deterministic small tail based on content hash so vectors in one cluster are
    // close but not byte-identical.
    std::uint32_t h = 2166136261u;
    for (const unsigned char c : text) {
        h = (h ^ c) * 16777619u;
    }
    if (text.find("rocket") != std::string_view::npos ||
        text.find("orbit") != std::string_view::npos ||
        text.find("telescope") != std::string_view::npos) {
        v[0] = 1.0;
        v[1] = static_cast<double>(h % 50) / 1000.0; // small tail in [0, 0.05]
    } else if (text.find("pasta") != std::string_view::npos ||
               text.find("recipe") != std::string_view::npos) {
        v[5] = 1.0;
        v[6] = static_cast<double>(h % 50) / 1000.0;
    } else {
        v[10] = 1.0;
        v[11] = static_cast<double>(h % 50) / 1000.0;
    }
    return v;
}

oly::test::HttpTestReply make_embedding_reply(std::string_view req_body,
                                              bool reverse_data_order,
                                              std::optional<int> override_dim = std::nullopt) {
    bj::value parsed = bj::parse(std::string{req_body});
    const auto& inputs = parsed.as_object().at("input").as_array();
    bj::array data;
    for (std::size_t i = 0; i < inputs.size(); ++i) {
        const auto idx = reverse_data_order ? (inputs.size() - 1 - i) : i;
        std::string_view text;
        if (inputs[idx].is_string()) {
            const auto& sv = inputs[idx].as_string();
            text = std::string_view{sv.data(), sv.size()};
        }
        auto vec = semantic_embed_for_text(text);
        if (override_dim.has_value()) {
            vec.resize(static_cast<std::size_t>(*override_dim), 0.0);
            vec[0] = 1.0;
        }
        bj::array emb;
        for (double x : vec) emb.push_back(x);
        bj::object item;
        item["index"] = static_cast<std::int64_t>(idx);
        item["embedding"] = std::move(emb);
        data.push_back(std::move(item));
    }
    bj::object root;
    root["object"] = "list";
    root["data"] = std::move(data);
    root["model"] = "test-embed";
    return oly::test::HttpTestReply{200, "application/json", {}, bj::serialize(root), {}};
}

mem::MemoryScope make_test_scope(cell::TenantId tenant, world::WorldId world,
                                 PrincipalId owner, PrincipalId persona,
                                 SessionId session) {
    return mem::MemoryScope{tenant, world, owner, persona, session};
}

cell::CommandIdentity test_identity(const mem::MemoryScope& scope, const char* action,
                                    CommandId command, std::int64_t issued_at = 1000) {
    cell::CommandIdentity id;
    id.format = cell::command_identity_version;
    id.key.resource =
        cell::StreamKey{scope.tenant, cell::StreamId::from_bytes(scope.session.bytes())};
    id.key.principal = scope.owner;
    id.key.action = action;
    id.key.command = command;
    id.issuer_generation = cell::Generation{1};
    id.issued_at = cell::UnixMillis{issued_at};
    id.admission_until = cell::UnixMillis{issued_at + 60000};
    id.authentication.bytes.fill(std::byte{0x5a});
    return id;
}

void put_doc(mem::ScopedMemoryStore& store, const mem::MemoryScope& scope, MemoryId memory,
             std::string content, std::uint64_t expected_rev = 0) {
    mem::MemoryPutRevisionRequest req;
    req.scope = scope;
    req.memory = memory;
    req.expected_revision = expected_rev;
    req.input.content = std::move(content);
    req.input.kind = mem::MemoryKind::fact;
    req.input.source_seq = 1;
    req.input.observed_at_ms = 1000;
    req.input.importance = 0.5;
    req.input.confidence = 1.0;
    // Derive deterministic unique command id from random memory id + revision + content.
    const auto mb = memory.bytes();
    std::vector<std::byte> bytes(mb.begin(), mb.end());
    const auto rev = req.expected_revision;
    for (int i = 0; i < 8; ++i) {
        bytes.push_back(static_cast<std::byte>((rev >> (i * 8)) & 0xffu));
    }
    for (const char c : content) bytes.push_back(static_cast<std::byte>(c));
    const auto h = sha256(bytes);
    Ulid::Bytes cb{};
    std::copy_n(h.bytes.begin(), 16, cb.begin());
    cb[0] = static_cast<std::byte>(static_cast<unsigned char>(cb[0]) & 0x7fu); // valid ULID top bits
    req.identity = test_identity(scope, mem::memory_revision_put_action,
                                 CommandId::from_bytes(cb));
    req.digest = mem::digest_memory_put_revision(req).value();
    auto res = store.put_revision(req);
    INFO("put doc: " << (res ? "ok" : res.error().code));
    REQUIRE(res.has_value());
}

std::shared_ptr<mp::PostgresMemoryStore> open_pg_store(const std::string& dsn,
                                                      std::size_t pool_size = 3) {
    mp::PostgresMemoryStoreOptions opts;
    opts.connection_string = dsn;
    opts.pool_size = static_cast<int>(pool_size);
    opts.connect_timeout_seconds = 10;
    opts.statement_timeout_ms = 30000;
    opts.client_query_timeout_ms = 30000;
    auto opened = mp::PostgresMemoryStore::open(std::move(opts));
    INFO("open pg memory store: " << (opened ? "ok" : opened.error().code));
    REQUIRE(opened);
    return std::shared_ptr<mp::PostgresMemoryStore>{std::move(*opened)};
}

} // namespace

TEST_CASE("Memory HTTP embedding provider speaks OpenAI protocol and validates outputs",
          "[memory_vector]") {
    using oly::test::HttpTestReply;
    using oly::test::HttpTestRequest;
    int mode = 0; // 0=ok reverse order, 1=500, 2=401, 3=bad json, 4=wrong dim, 5=zero vec, 6=count mismatch
    oly::test::HttpTestServer server{[&](const HttpTestRequest& req) -> HttpTestReply {
        if (req.method != "POST" || req.header("authorization") != "Bearer sk-secret") {
            return HttpTestReply{401, "application/json", {}, R"({"error":"bad auth"})", {}};
        }
        if (mode == 1) return HttpTestReply{503, "application/json", {}, R"({"error":"down"})", {}};
        if (mode == 2) return HttpTestReply{429, "application/json", {}, R"({"error":"rate"})", {}};
        if (mode == 3) return HttpTestReply{200, "application/json", {}, "not-json", {}};
        if (mode == 4) return make_embedding_reply(req.body, false, 5);
        if (mode == 5) {
            bj::object item{{"index", 0}, {"embedding", bj::array(kTestDims, 0.0)}};
            bj::object root{{"data", bj::array{item}}};
            return HttpTestReply{200, "application/json", {}, bj::serialize(root), {}};
        }
        if (mode == 6) {
            bj::object item{{"index", 0}, {"embedding", bj::array(kTestDims, 0.5)}};
            bj::object root{{"data", bj::array{item}}};
            return HttpTestReply{200, "application/json", {}, bj::serialize(root), {}};
        }
        return make_embedding_reply(req.body, true);
    }};
    REQUIRE(server.start());

    mem::HttpEmbeddingOptions opts;
    opts.url = "http://example.com/v1/embeddings"; // non-loopback plaintext forbidden
    opts.model_id = "test-embed";
    opts.dimensions = kTestDims;
    CHECK_FALSE(mem::validate_http_embedding_options(opts).has_value());

    opts.url = server.base_url() + "/v1/embeddings";
    opts.api_key = "sk-secret";
    auto valid = mem::validate_http_embedding_options(opts);
    REQUIRE(valid.has_value());
    auto provider = std::make_shared<mem::HttpMemoryEmbeddingProvider>(opts);

    std::vector<std::string_view> texts{"rocket launch", "pasta dinner"};
    auto res = provider->embed(texts);
    REQUIRE(res.has_value());
    REQUIRE(res->size() == 2);
    CHECK((*res)[0].size() == kTestDims);
    CHECK((*res)[0][0] > (*res)[0][5]); // first input is rocket despite reversed data order
    CHECK((*res)[1][5] > (*res)[1][0]); // second input is pasta

    const auto a = (*res)[0];
    CHECK(mem::memory_cosine_unit_q16(a, a).value() == 65536u);
    CHECK(mem::memory_rrf_score_q16(1, 1, 32768, 32768, 60) == 65536u);
    CHECK(mem::memory_rrf_score_q16(1, 0, 32768, 32768, 60) > 0u);
    CHECK(mem::pack_embedding_f32_le(a, kTestDims).has_value());
    auto roundtrip = mem::unpack_embedding_f32_le(mem::pack_embedding_f32_le(a, kTestDims).value());
    REQUIRE(roundtrip.has_value());
    CHECK(roundtrip->size() == a.size());

    mode = 1;
    CHECK(provider->embed(texts).error().code == "memory.embedding_unavailable");
    mode = 2;
    CHECK(provider->embed(texts).error().code == "memory.embedding_unavailable");
    mode = 3;
    CHECK(provider->embed(texts).error().code == "memory.embedding_invalid_response");
    mode = 4;
    CHECK(provider->embed(texts).error().code == "memory.embedding_invalid_response");
    mode = 5;
    CHECK(provider->embed(texts).error().code == "memory.embedding_invalid_response");
    mode = 6;
    CHECK(provider->embed(texts).error().code == "memory.embedding_invalid_response");
    mode = 0;
    // Missing Authorization header triggers 401 -> provider_rejected.
    opts.api_key.clear();
    auto no_key = mem::HttpMemoryEmbeddingProvider(opts);
    CHECK(no_key.embed(texts).error().code == "memory.embedding_provider_rejected");
    server.stop();
}

TEST_CASE("MemoryEmbeddingWorker journals model outputs for vector and hybrid recall",
          "[integration][cell_pg][memory][memory_embedding]") {
    if (!world_pg::prepare_world_database()) SKIP("OLY_PG_DSN not set");
    auto fixture = cell_pg::Fixture::open();
    REQUIRE(fixture != nullptr);
    const std::string dsn = fixture->dsn;

    oly::test::HttpTestServer server{[](const oly::test::HttpTestRequest& req) {
        return make_embedding_reply(req.body, false);
    }};
    REQUIRE(server.start());
    mem::HttpEmbeddingOptions opts;
    opts.url = server.base_url() + "/v1/embeddings";
    opts.model_id = "semantic-test-v1";
    opts.model_version = "v1";
    opts.dimensions = kTestDims;
    opts.max_batch = 16;
    auto provider = std::make_shared<mem::HttpMemoryEmbeddingProvider>(opts);

    const auto tenant = fixture->next_id<cell::TenantId>();
    const auto world = fixture->next_id<world::WorldId>();
    const auto owner = fixture->next_id<PrincipalId>();
    const auto persona = fixture->next_id<PrincipalId>();
    const auto session = fixture->next_id<SessionId>();
    const mem::MemoryScope scope{tenant, world, owner, persona, session};

    auto store_a = open_pg_store(dsn, 3); // worker store ("instance A")
    auto store_b = open_pg_store(dsn, 3); // API store ("instance B"), separate pool/instance

    put_doc(*store_a, scope, fixture->next_id<MemoryId>(), "rocket launch orbit");
    put_doc(*store_a, scope, fixture->next_id<MemoryId>(), "pasta dinner recipe");
    const MemoryId forget_me = fixture->next_id<MemoryId>();
    put_doc(*store_a, scope, forget_me, "rocket forgotten secret");

    // Permanently forget one rocket memory: it must NEVER be sent to the model or journal.
    mem::MemoryForgetRequest fq;
    fq.scope = scope;
    fq.memory = forget_me;
    fq.reason = "privacy";
    fq.identity = test_identity(scope, mem::memory_forget_action, fixture->next_id<CommandId>());
    fq.digest = mem::digest_memory_forget(fq).value();
    auto forgotten = store_a->forget(fq);
    INFO("forget: " << (forgotten ? "ok" : forgotten.error().code));
    REQUIRE(forgotten.has_value());

    app::MemoryEmbeddingWorkerOptions wopts;
    wopts.tenant = tenant;
    wopts.profile = provider->profile();
    wopts.batch_limit = 16;
    wopts.interval = std::chrono::milliseconds{50};
    app::MemoryEmbeddingWorker worker(store_a, provider, wopts);

    const auto first = worker.run_once();
    INFO("worker first tick: failed=" << first.failed << " code=" << first.error_code
                                      << " items=" << first.items);
    CHECK_FALSE(first.failed);
    CHECK(first.items == 2); // forgotten doc excluded!
    CHECK(first.embedded == 2);

    // Second tick finds no pending work and does NOT call the model again.
    const auto before_reqs = server.requests();
    const auto second = worker.run_once();
    CHECK(second.items == 0);
    CHECK(second.embedded == 0);
    CHECK(server.requests() == before_reqs);

    // API instance B shares the journal without running a local worker.
    store_b->set_embedding_provider(provider);
    mem::MemoryRecallRequest q;
    q.scope = scope;
    q.query = "telescope"; // zero lexical overlap with "rocket launch orbit"
    q.reference_time_ms = 100000;

    auto lex_only = store_b->recall(q); // default lexical mode unchanged
    REQUIRE(lex_only.has_value());
    CHECK(lex_only->hits.empty());

    q.mode = mem::MemoryRecallMode::vector;
    auto vec = store_b->recall(q);
    REQUIRE(vec.has_value());
    REQUIRE(!vec->hits.empty());
    CHECK(vec->hits[0].content.find("rocket") != std::string::npos);
    CHECK(vec->hits[0].score.vector_q16 > 65000u);
    CHECK(vec->hits[0].score.vector_rank >= 1);
    CHECK(vec->stats.vector_coverage_q16 == 65536u);

    q.mode = mem::MemoryRecallMode::hybrid;
    auto hyb = store_b->recall(q);
    REQUIRE(hyb.has_value());
    REQUIRE(!hyb->hits.empty());
    CHECK(hyb->hits[0].score.rrf_q16 > 0u);
    auto explained = store_b->explain(q);
    REQUIRE(explained.has_value());
    CHECK(explained->recall == *hyb);

    // rebuild_scope never calls the model provider and never drops journaled vectors.
    const auto reqs_pre_rebuild = server.requests();
    auto rebuilt = store_b->rebuild_scope(scope);
    REQUIRE(rebuilt.has_value());
    CHECK(server.requests() == reqs_pre_rebuild);
    CHECK(store_b->recall(q).has_value());

    // Add a 4th doc: strict consistency fails closed until worker embeds it; best_effort reports coverage.
    put_doc(*store_a, scope, fixture->next_id<MemoryId>(), "orbit station module");
    q.mode = mem::MemoryRecallMode::vector;
    q.vector_consistency = mem::MemoryVectorConsistency::strict;
    const auto strict_miss = store_b->recall(q);
    REQUIRE_FALSE(strict_miss.has_value());
    CHECK(strict_miss.error().code == "memory.vector_index_stale");

    q.vector_consistency = mem::MemoryVectorConsistency::best_effort;
    auto partial = store_b->recall(q);
    REQUIRE(partial.has_value());
    CHECK(partial->stats.vector_uncovered_docs == 1);
    CHECK(partial->stats.vector_coverage_q16 < 65536u);

    CHECK(worker.run_once().embedded == 1);
    q.vector_consistency = mem::MemoryVectorConsistency::strict;
    CHECK(store_b->recall(q).has_value());

    // Provider outage: worker fails tick with provider_failed without corrupting journal; recovers next tick.
    put_doc(*store_a, scope, fixture->next_id<MemoryId>(), "rocket outage probe");
    server.set_full_handler([](const oly::test::HttpTestRequest&) {
        return oly::test::HttpTestReply{502, "application/json", {}, "bad gateway", {}};
    });
    const auto outage = worker.run_once();
    CHECK(outage.failed);
    CHECK(outage.provider_failed);
    CHECK(outage.error_code == "memory.embedding_unavailable");
    CHECK(worker.diagnostics().degraded());
    server.set_full_handler([](const oly::test::HttpTestRequest& req) {
        return make_embedding_reply(req.body, false);
    });
    const auto recovered = worker.run_once();
    CHECK_FALSE(recovered.failed);
    CHECK(recovered.embedded == 1);
    CHECK_FALSE(worker.diagnostics().degraded());

    // Background thread lifecycle start/stop idempotency and double-start rejection.
    app::MemoryEmbeddingWorker bg_worker(store_a, provider, wopts);
    REQUIRE(bg_worker.start().has_value());
    CHECK_FALSE(bg_worker.start().has_value()); // already running
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    bg_worker.stop();
    bg_worker.stop();
    CHECK_FALSE(bg_worker.running());

    // SQL tamper on journal is rejected by triggers.
    world_pg::Args targs;
    targs.id(tenant);
    world_pg::expect_sql_error(fixture->conn,
        "UPDATE oly_cell.memory_embedding_records SET model_id = 'evil' "
        "WHERE tenant_id = $1",
        targs, "memory.embedding_immutable");
    world_pg::expect_sql_error(fixture->conn,
        "DELETE FROM oly_cell.memory_embedding_records WHERE tenant_id = $1",
        targs, "memory.embedding_immutable");
    world_pg::expect_sql_error(fixture->conn,
        std::string{"TRUNCATE oly_cell.memory_embedding_records"},
        "memory.truncate_denied");
    server.stop();
}
