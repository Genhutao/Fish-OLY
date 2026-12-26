// oly-server —— 显式 demo 入口：单世界（根用户 + 一角色 + 一会话）。
// 当前生产 bootstrap 尚未装配，默认启动拒绝；--demo / OLY_DEMO=1 才启用示例。
// Ctrl+C 先 quiesce 再停池，保留优雅停机的快照与在途批落盘。
#include <oly/api/server.hpp>
#include <oly/app/budget.hpp>
#include <oly/app/server_bootstrap_config.hpp>
#include <oly/app/startup_config.hpp>

#if defined(OLY_HAS_CELL_SVC)
#include <oly/api/cell_gateway.hpp>
#include <oly/app/cell_service_gateway.hpp>
#include <oly/app/cell_pricing.hpp>
#include <oly/app/cell_text_task_config.hpp>
#if defined(OLY_HAS_BUDGET_WORKER)
#include <oly/app/budget_expiry_worker.hpp>
#endif
#if defined(OLY_HAS_ENTITLEMENT_WORKER)
#include <oly/app/entitlement_reconcile_worker.hpp>
#endif
#if defined(OLY_HAS_DIRECTOR_MEMORY_WORKER)
#include <oly/app/director_memory_reconcile_worker.hpp>
#include <oly/app/memory_embedding_worker.hpp>
#endif
#if defined(OLY_HAS_AUTONOMY_WORKER)
#include <oly/app/autonomy_worker.hpp>
#endif
#include <oly/cell_svc/cell_service.hpp>
#include <oly/budget/budget_store.hpp>
#include <oly/entitlement/entitlement_store.hpp>
#include <oly/timeline/timeline_store.hpp>
#if defined(OLY_HAS_DIRECTOR_PG)
#include <oly/director_pg/postgres_director_store.hpp>
#endif
#if defined(OLY_HAS_ENTITLEMENT_PG)
#include <oly/entitlement_pg/postgres_entitlement_store.hpp>
#endif
#if defined(OLY_HAS_MEMORY_PG)
#include <oly/memory_pg/postgres_memory_store.hpp>
#endif
#if defined(OLY_HAS_BUDGET_PG)
#include <oly/budget_pg/postgres_budget_store.hpp>
#endif
#if defined(OLY_HAS_TIMELINE_PG)
#include <oly/timeline_pg/postgres_timeline_store.hpp>
#endif
#endif
#include <oly/core/id.hpp>
#include <oly/core/ulid.hpp>
#include <oly/domain/domain.hpp>
#include <oly/exec/compute_pool.hpp>
#include <oly/gateway/domain.hpp>
#include <oly/gateway/http_provider.hpp>
#include <oly/identity/shard.hpp>
#include <oly/log/log.hpp>
#include <oly/quota/quota.hpp>
#include <oly/session/deliberation.hpp>
#include <oly/skill/skill.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <vector>

#include <boost/json.hpp>

using namespace oly;

namespace {

log::Level level_from_env() {
    const char* v = std::getenv("OLY_LOG_LEVEL");
    if (v == nullptr) return log::Level::Info;
    const std::string s{v};
    if (s == "trace") return log::Level::Trace;
    if (s == "debug") return log::Level::Debug;
    if (s == "info") return log::Level::Info;
    if (s == "warn") return log::Level::Warn;
    if (s == "error") return log::Level::Error;
    app::startup::reject("OLY_LOG_LEVEL", "must be trace, debug, info, warn or error");
}

// 只有缺失才采用默认值；空值、溢出、越界和部分匹配一律启动失败。
std::size_t size_from_env(const char* name, const std::size_t def,
                          const std::size_t lo, const std::size_t hi) {
    return app::startup::unsigned_or_default<std::size_t>(name, std::getenv(name), def, lo, hi);
}

bool http_embedding_env_any() {
    for (const char* name : {
             "OLY_MEMORY_EMBEDDING_URL", "OLY_MEMORY_EMBEDDING_MODEL",
             "OLY_MEMORY_EMBEDDING_MODEL_VERSION", "OLY_MEMORY_EMBEDDING_DIMENSIONS",
             "OLY_MEMORY_EMBEDDING_API_KEY", "OLY_MEMORY_EMBEDDING_BATCH",
             "OLY_MEMORY_EMBEDDING_INTERVAL_MS", "OLY_MEMORY_EMBEDDING_TIMEOUT_MS",
             "OLY_MEMORY_EMBEDDING_CA_FILE", "OLY_MEMORY_EMBEDDING_POOL_SIZE"}) {
        if (std::getenv(name) != nullptr) return true;
    }
    return false;
}

std::shared_ptr<memory::HttpMemoryEmbeddingProvider> http_embedding_provider_from_env() {
    if (!http_embedding_env_any()) return nullptr;
    const char* url = std::getenv("OLY_MEMORY_EMBEDDING_URL");
    if (url == nullptr || *url == '\0') {
        app::startup::reject("OLY_MEMORY_EMBEDDING_URL",
                             "is required when OLY_MEMORY_EMBEDDING_* options are set");
    }
    const char* model = std::getenv("OLY_MEMORY_EMBEDDING_MODEL");
    if (model == nullptr || *model == '\0') {
        app::startup::reject("OLY_MEMORY_EMBEDDING_MODEL", "is required");
    }
    if (std::getenv("OLY_MEMORY_EMBEDDING_DIMENSIONS") == nullptr) {
        app::startup::reject("OLY_MEMORY_EMBEDDING_DIMENSIONS", "is required");
    }
    memory::HttpEmbeddingOptions opts;
    opts.url = url;
    opts.model_id = model;
    const char* mv = std::getenv("OLY_MEMORY_EMBEDDING_MODEL_VERSION");
    opts.model_version = mv != nullptr ? mv : "v1";
    opts.dimensions = static_cast<std::uint32_t>(
        size_from_env("OLY_MEMORY_EMBEDDING_DIMENSIONS", 0, 8, 4096));
    if (const char* key = std::getenv("OLY_MEMORY_EMBEDDING_API_KEY")) opts.api_key = key;
    if (const char* ca = std::getenv("OLY_MEMORY_EMBEDDING_CA_FILE")) {
        opts.ca_file = std::filesystem::path{ca};
    }
    opts.max_batch = static_cast<std::uint32_t>(
        size_from_env("OLY_MEMORY_EMBEDDING_BATCH",
                      memory::default_memory_embedding_batch, 1, 32));
    opts.timeout = std::chrono::milliseconds{
        size_from_env("OLY_MEMORY_EMBEDDING_TIMEOUT_MS", 5000, 100, 30000)};
    if (auto valid = memory::validate_http_embedding_options(opts); !valid) {
        app::startup::reject("OLY_MEMORY_EMBEDDING_URL", valid.error().code);
    }
    return std::make_shared<memory::HttpMemoryEmbeddingProvider>(std::move(opts));
}

const char* configured_cell_dsn() {
    const char* dsn = std::getenv("OLY_CELL_DSN");
    if (dsn != nullptr) {
        if (*dsn == '\0') app::startup::reject("OLY_CELL_DSN", "must not be empty");
        return dsn;
    }
    for (const char* name : {
             "OLY_CELL_TENANT", "OLY_CELL_OWNER_CELL", "OLY_CELL_OWNER_EPOCH",
             "OLY_CELL_SIGNING_KEY", "OLY_CELL_SIGNING_KEY_FILE", "OLY_CELL_SIGNING_GENERATION",
             "OLY_CELL_ISSUE_FROM_MS", "OLY_CELL_ISSUE_UNTIL_MS", "OLY_CELL_ISSUE_BEFORE_MS",
             "OLY_CELL_ISSUE_WINDOW_MS", "OLY_CELL_MAX_WINDOW_MS", "OLY_CELL_IDENTITY_WINDOW_MS",
             "OLY_CELL_CONNECT_TIMEOUT_S", "OLY_CELL_STATEMENT_TIMEOUT_MS", "OLY_CELL_LOCK_TIMEOUT_MS",
             "OLY_CELL_CLIENT_QUERY_TIMEOUT_MS", "OLY_CELL_POOL_SIZE", "OLY_CELL_POOL_ACQUIRE_TIMEOUT_MS",
             "OLY_CELL_MAX_APPEND_ATTEMPTS", "OLY_CELL_RECEIPT_RETENTION_MS", "OLY_CELL_BOOTSTRAP",
             "OLY_CELL_REQUIRE_ADMISSION_QUOTA", "OLY_CELL_KEY_REFERENCE", "OLY_CELL_IO_THREADS",
             "OLY_CELL_PRICING_FILE", "OLY_TEXT_TASK_PROVIDER", "OLY_TEXT_TASK_MODEL",
             "OLY_TEXT_TASK_CONFIG_VERSION", "OLY_TEXT_TASK_MAX_OUTPUT_BYTES",
             "OLY_TEXT_TASK_PARTITION",
             "OLY_MEMORY_DSN", "OLY_MEMORY_POOL_SIZE",
             "OLY_BUDGET_DSN", "OLY_BUDGET_POOL_SIZE",
             "OLY_TIMELINE_DSN", "OLY_TIMELINE_POOL_SIZE",
             "OLY_DIRECTOR_DSN", "OLY_DIRECTOR_POOL_SIZE",
             "OLY_ENTITLEMENT_DSN", "OLY_ENTITLEMENT_POOL_SIZE",
             "OLY_BUDGET_EXPIRY_ACTOR", "OLY_BUDGET_EXPIRY_UNIT",
             "OLY_BUDGET_EXPIRY_LIMIT", "OLY_BUDGET_EXPIRY_INTERVAL_MS",
             "OLY_ENTITLEMENT_RECONCILE_ACTOR", "OLY_ENTITLEMENT_RECONCILE_LIMIT",
             "OLY_ENTITLEMENT_RECONCILE_INTERVAL_MS",
             "OLY_ENTITLEMENT_RECONCILE_RETRY_BLOCKED",
             "OLY_DIRECTOR_MEMORY_RECONCILE_ACTOR", "OLY_DIRECTOR_MEMORY_RECONCILE_LIMIT",
             "OLY_DIRECTOR_MEMORY_RECONCILE_INTERVAL_MS",
             "OLY_DIRECTOR_MEMORY_RECONCILE_RETRY_BLOCKED",
             "OLY_AUTONOMY_ACTOR", "OLY_AUTONOMY_WORLD", "OLY_AUTONOMY_INTERVAL_MS",
             "OLY_AUTONOMY_TICKS", "OLY_AUTONOMY_SESSIONS", "OLY_AUTONOMY_PENDING_LIMIT",
             "OLY_AUTONOMY_MAX_OUTPUT_BYTES", "OLY_AUTONOMY_MAX_STEP_ATTEMPTS",
             "OLY_AUTONOMY_RECALL_LIMIT", "OLY_AUTONOMY_MEMORY_WRITEBACK",
             "OLY_AUTONOMY_MEMORY_VISIBILITY", "OLY_AUTONOMY_RECALL_MODE",
             "OLY_AUTONOMY_RECALL_VECTOR_CONSISTENCY", "OLY_AUTONOMY_MEMORY_CONTEXT",
             "OLY_AUTONOMY_MEMORY_CONTEXT_TTL_MS",
             "OLY_MEMORY_EMBEDDING_URL", "OLY_MEMORY_EMBEDDING_MODEL",
             "OLY_MEMORY_EMBEDDING_MODEL_VERSION", "OLY_MEMORY_EMBEDDING_DIMENSIONS",
             "OLY_MEMORY_EMBEDDING_API_KEY", "OLY_MEMORY_EMBEDDING_BATCH",
             "OLY_MEMORY_EMBEDDING_INTERVAL_MS", "OLY_MEMORY_EMBEDDING_TIMEOUT_MS",
             "OLY_MEMORY_EMBEDDING_CA_FILE", "OLY_MEMORY_EMBEDDING_POOL_SIZE"}) {
        if (std::getenv(name) != nullptr) {
            app::startup::reject("OLY_CELL_DSN", std::string{"is required when "} + name + " is set");
        }
    }
    return nullptr;
}

struct ProductionConfig {
    PrincipalId platform_owner;
    std::string bootstrap_token;
};

// Production prerequisites are checked before log threads, directory creation or
// Server construction. The bootstrap token value is never echoed in errors/logs.
ProductionConfig load_production_config() {
    const char* dsn = std::getenv("OLY_CELL_DSN");
    if (dsn == nullptr || *dsn == '\0') {
        app::startup::reject("OLY_CELL_DSN",
                             "is required in production mode (PostgreSQL cell backend)");
    }
    if (app::startup::bool_or_default("OLY_CELL_BOOTSTRAP",
                                      std::getenv("OLY_CELL_BOOTSTRAP"))) {
        app::startup::reject(
            "OLY_CELL_BOOTSTRAP",
            "must be 0 in production mode; provision partition owners explicitly");
    }
    const char* llm_host = std::getenv("OLY_LLM_HOST");
    if (llm_host == nullptr || *llm_host == '\0') {
        app::startup::reject(
            "OLY_LLM_HOST",
            "is required in production mode (FakeProvider is demo-only)");
    }
    const auto lookup = [](const std::string_view name) -> std::optional<std::string_view> {
        const std::string key{name};
        const char* const value = std::getenv(key.c_str());
        if (value == nullptr) return std::nullopt;
        return std::string_view{value};
    };
    const auto owner = app::server_bootstrap::parse_platform_owner(lookup);
    if (!owner) app::startup::reject(owner.error().code, owner.error().message);
    const char* token_file = std::getenv("OLY_API_BOOTSTRAP_TOKEN_FILE");
    if (token_file == nullptr || *token_file == '\0') {
        app::startup::reject("OLY_API_BOOTSTRAP_TOKEN_FILE",
                             "is required in production mode");
    }
    auto token = app::server_bootstrap::load_bootstrap_token_file(token_file);
    if (!token) app::startup::reject(token.error().code, token.error().message);
    return ProductionConfig{*owner, std::move(*token)};
}

#if defined(OLY_HAS_CELL_SVC)
std::int64_t required_cell_integer(const char* name, const std::int64_t lo) {
    const char* text = std::getenv(name);
    if (text == nullptr) app::startup::reject(name, "is required with OLY_CELL_DSN");
    return static_cast<std::int64_t>(app::startup::parse_unsigned<std::uint64_t>(
        name, text, static_cast<std::uint64_t>(lo),
        static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())));
}

std::array<std::byte, 32> parse_cell_secret(std::string_view text) {
    if (text.size() != 64) {
        app::startup::reject("OLY_CELL_SIGNING_KEY", "must be exactly 64 hex characters");
    }
    const auto nib = [](const char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::array<std::byte, 32> out{};
    for (std::size_t i = 0; i < out.size(); ++i) {
        const int hi = nib(text[i * 2]);
        const int lo = nib(text[i * 2 + 1]);
        if (hi < 0 || lo < 0) {
            app::startup::reject("OLY_CELL_SIGNING_KEY", "contains a non-hex character");
        }
        out[i] = static_cast<std::byte>((hi << 4) | lo);
    }
    return out;
}

std::optional<std::array<std::byte, 32>> read_cell_secret() {
    const char* inline_key = std::getenv("OLY_CELL_SIGNING_KEY");
    const char* key_file = std::getenv("OLY_CELL_SIGNING_KEY_FILE");
    if (inline_key != nullptr && key_file != nullptr) {
        app::startup::reject("OLY_CELL_SIGNING_KEY",
                             "must not be combined with OLY_CELL_SIGNING_KEY_FILE");
    }
    if (inline_key != nullptr) return parse_cell_secret(inline_key);
    if (key_file == nullptr) return std::nullopt;
    if (*key_file == '\0') {
        app::startup::reject("OLY_CELL_SIGNING_KEY_FILE", "must not be empty");
    }
    std::ifstream in(key_file, std::ios::binary);
    if (!in) app::startup::reject("OLY_CELL_SIGNING_KEY_FILE", "cannot be opened");
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
    return parse_cell_secret(text);
}

// Opens the CellService before the API server exists; a configured but unreachable cell
// backend must fail startup rather than serve a surface that silently refuses every write.
void configure_cell(api::ServerConfig& cfg, const std::uint16_t port,
                    std::shared_ptr<cell_svc::CellService>& service_out) {
    (void)port;
    const char* dsn = configured_cell_dsn();
    if (dsn == nullptr) return;
    const char* tenant_text = std::getenv("OLY_CELL_TENANT");
    const char* cell_text = std::getenv("OLY_CELL_OWNER_CELL");
    if (tenant_text == nullptr || *tenant_text == '\0') {
        app::startup::reject("OLY_CELL_TENANT", "is required with OLY_CELL_DSN");
    }
    if (cell_text == nullptr || *cell_text == '\0') {
        app::startup::reject("OLY_CELL_OWNER_CELL", "is required with OLY_CELL_DSN");
    }
    const auto tenant = cell::TenantId::from_string(tenant_text);
    const auto owner_cell = cell::CellId::from_string(cell_text);
    if (!tenant || tenant->is_nil()) {
        app::startup::reject("OLY_CELL_TENANT", "must be a non-nil ULID");
    }
    if (!owner_cell || owner_cell->is_nil()) {
        app::startup::reject("OLY_CELL_OWNER_CELL", "must be a non-nil ULID");
    }
    const auto epoch = size_from_env("OLY_CELL_OWNER_EPOCH", 1, 1,
                                     static_cast<std::size_t>(std::numeric_limits<std::int64_t>::max()));
    const auto secret = read_cell_secret();
    if (!secret) {
        app::startup::reject("OLY_CELL_SIGNING_KEY",
                             "or OLY_CELL_SIGNING_KEY_FILE is required with OLY_CELL_DSN");
    }

    // A generation has an immutable absolute issuance interval. Deriving it from startup
    // time breaks bootstrap on restart and prevents authenticating previously issued work.
    // Rotation is an explicit new generation/key/window; never extend an old nonce's lifetime.
    if (std::getenv("OLY_CELL_ISSUE_BEFORE_MS") != nullptr ||
        std::getenv("OLY_CELL_ISSUE_WINDOW_MS") != nullptr) {
        app::startup::reject("OLY_CELL_ISSUE_BEFORE_MS/OLY_CELL_ISSUE_WINDOW_MS",
                             "are no longer supported; configure fixed OLY_CELL_ISSUE_FROM_MS "
                             "and OLY_CELL_ISSUE_UNTIL_MS for OLY_CELL_SIGNING_GENERATION");
    }
    const auto generation = required_cell_integer("OLY_CELL_SIGNING_GENERATION", 1);
    const auto issue_from_ms = required_cell_integer("OLY_CELL_ISSUE_FROM_MS", 0);
    const auto issue_until_ms = required_cell_integer("OLY_CELL_ISSUE_UNTIL_MS", 1);
    constexpr std::int64_t max_issue_span_ms = 30ll * 24 * 3600 * 1000;
    if (issue_until_ms <= issue_from_ms || issue_until_ms - issue_from_ms > max_issue_span_ms) {
        app::startup::reject("OLY_CELL_ISSUE_UNTIL_MS",
                             "must exceed OLY_CELL_ISSUE_FROM_MS by at most 30 days");
    }
    const auto max_window_ms = size_from_env("OLY_CELL_MAX_WINDOW_MS", 25ull * 3600 * 1000,
                                             1000, 30ull * 24 * 3600 * 1000);
    cell_svc::CellServiceOptions options;
    options.store.connection_string = dsn;
    options.store.require_admission_quota = app::startup::bool_or_default(
        "OLY_CELL_REQUIRE_ADMISSION_QUOTA", std::getenv("OLY_CELL_REQUIRE_ADMISSION_QUOTA"));
    options.store.connect_timeout_seconds = static_cast<int>(
        size_from_env("OLY_CELL_CONNECT_TIMEOUT_S", 10, 1, 300));
    options.store.statement_timeout_ms = static_cast<int>(
        size_from_env("OLY_CELL_STATEMENT_TIMEOUT_MS", 30000, 0, 3600000));
    options.store.lock_timeout_ms = static_cast<int>(
        size_from_env("OLY_CELL_LOCK_TIMEOUT_MS", 5000, 0, 600000));
    options.store.client_query_timeout_ms = static_cast<int>(
        size_from_env("OLY_CELL_CLIENT_QUERY_TIMEOUT_MS", 30000, 1, 3600000));
    options.store.pool_size = static_cast<int>(
        size_from_env("OLY_CELL_POOL_SIZE", 1, 1, 64));
    options.store.pool_acquire_timeout_ms = static_cast<int>(
        size_from_env("OLY_CELL_POOL_ACQUIRE_TIMEOUT_MS", 5000, 1, 600000));
    options.signing_key.generation = cell::Generation{generation};
    options.signing_key.secret = *secret;
    options.signing_key.issue_from = cell::UnixMillis{issue_from_ms};
    options.signing_key.issue_until = cell::UnixMillis{issue_until_ms};
    options.signing_key.max_window_ms = static_cast<std::int64_t>(max_window_ms);
    options.identity_window_ms = static_cast<std::int64_t>(
        size_from_env("OLY_CELL_IDENTITY_WINDOW_MS", 60000, 1, max_window_ms));
    options.max_append_attempts = static_cast<std::uint32_t>(
        size_from_env("OLY_CELL_MAX_APPEND_ATTEMPTS", 3, 1, 32));
    options.receipt_retention_ms = static_cast<std::int64_t>(
        size_from_env("OLY_CELL_RECEIPT_RETENTION_MS", 7ull * 24 * 3600 * 1000,
                      1, 365ull * 24 * 3600 * 1000));
    const auto text_task = app::cell_text_task::parse_config(
        [](const std::string_view name) -> std::optional<std::string_view> {
            const std::string key{name};
            const char* const value = std::getenv(key.c_str());
            if (value == nullptr) return std::nullopt;
            return std::string_view{value};
        },
        options.receipt_retention_ms);
    if (!text_task) {
        app::startup::reject(text_task.error().code, text_task.error().message);
    }
    if (text_task->enabled) {
        options.text_task_provider = text_task->provider;
        options.text_task_model = text_task->model;
        options.text_task_config_version = text_task->config_version;
        options.max_output_bytes_limit = text_task->max_output_bytes;
        options.text_task_partition = text_task->partition;
    }
    // Provisioning is explicit: normal production composition must not let create-stream
    // invent partition ownership or issuer material.
    options.bootstrap_authority = app::startup::bool_or_default(
        "OLY_CELL_BOOTSTRAP", std::getenv("OLY_CELL_BOOTSTRAP"));
    const char* key_ref = std::getenv("OLY_CELL_KEY_REFERENCE");
    if (key_ref != nullptr) {
        if (*key_ref == '\0' || std::string_view{key_ref}.size() > 256) {
            app::startup::reject("OLY_CELL_KEY_REFERENCE", "must contain 1 to 256 characters");
        }
        options.issuer_key_reference = key_ref;
    } else {
        options.issuer_key_reference = std::getenv("OLY_CELL_SIGNING_KEY_FILE") != nullptr
                                            ? "file:OLY_CELL_SIGNING_KEY_FILE"
                                            : "env:OLY_CELL_SIGNING_KEY";
    }

    if (const char* pricing_file = std::getenv("OLY_CELL_PRICING_FILE")) {
        if (*pricing_file == '\0') app::startup::reject("OLY_CELL_PRICING_FILE", "must not be empty");
        std::ifstream pricing(pricing_file, std::ios::binary);
        if (!pricing) app::startup::reject("OLY_CELL_PRICING_FILE", "cannot be opened");
        std::array<char, app::max_cell_pricing_bytes + 1> buffer{};
        pricing.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const auto length = static_cast<std::size_t>(pricing.gcount());
        if (pricing.bad() || length > app::max_cell_pricing_bytes) {
            app::startup::reject("OLY_CELL_PRICING_FILE", "cannot read bounded pricing configuration");
        }
        auto policy = app::parse_cell_pricing(std::string_view{buffer.data(), length});
        if (!policy) app::startup::reject("OLY_CELL_PRICING_FILE", policy.error().code);
        options.fixed_pricing = std::move(*policy);
    }
#if defined(OLY_HAS_MEMORY_PG)
    if (const char* memory_dsn = std::getenv("OLY_MEMORY_DSN")) {
        if (*memory_dsn == '\0') app::startup::reject("OLY_MEMORY_DSN", "must not be empty");
        memory_pg::PostgresMemoryStoreOptions memory_options;
        memory_options.connection_string = memory_dsn;
        memory_options.connect_timeout_seconds = options.store.connect_timeout_seconds;
        memory_options.statement_timeout_ms = options.store.statement_timeout_ms;
        memory_options.lock_timeout_ms = options.store.lock_timeout_ms;
        memory_options.client_query_timeout_ms = options.store.client_query_timeout_ms;
        memory_options.pool_size = static_cast<int>(
            size_from_env("OLY_MEMORY_POOL_SIZE", 4, 1, 16));
        memory_options.pool_acquire_timeout_ms = options.store.pool_acquire_timeout_ms;
        memory_options.embedding_provider = http_embedding_provider_from_env();
        auto store = memory_pg::PostgresMemoryStore::open(std::move(memory_options));
        if (!store) {
            app::startup::reject("OLY_MEMORY_DSN",
                                 std::string{"cannot open memory store: "} +
                                     store.error().code);
        }
        options.memory_store =
            std::shared_ptr<memory::ScopedMemoryStore>(std::move(*store));
    }
#endif
#if defined(OLY_HAS_BUDGET_PG)
    if (const char* budget_dsn = std::getenv("OLY_BUDGET_DSN")) {
        if (*budget_dsn == '\0') app::startup::reject("OLY_BUDGET_DSN", "must not be empty");
        budget_pg::PostgresBudgetStoreOptions budget_options;
        budget_options.connection_string = budget_dsn;
        budget_options.connect_timeout_seconds = options.store.connect_timeout_seconds;
        budget_options.statement_timeout_ms = options.store.statement_timeout_ms;
        budget_options.lock_timeout_ms = options.store.lock_timeout_ms;
        budget_options.client_query_timeout_ms = options.store.client_query_timeout_ms;
        budget_options.pool_size = static_cast<int>(
            size_from_env("OLY_BUDGET_POOL_SIZE", 4, 1, 16));
        budget_options.pool_acquire_timeout_ms = options.store.pool_acquire_timeout_ms;
        auto store = budget_pg::PostgresBudgetStore::open(std::move(budget_options));
        if (!store) {
            app::startup::reject("OLY_BUDGET_DSN",
                                 std::string{"cannot open budget store: "} +
                                     store.error().code);
        }
        options.budget_store =
            std::shared_ptr<budget::BudgetStore>(std::move(*store));
    }
#endif
#if defined(OLY_HAS_TIMELINE_PG)
    if (const char* timeline_dsn = std::getenv("OLY_TIMELINE_DSN")) {
        if (*timeline_dsn == '\0') {
            app::startup::reject("OLY_TIMELINE_DSN", "must not be empty");
        }
        timeline_pg::PostgresTimelineStoreOptions timeline_options;
        timeline_options.connection_string = timeline_dsn;
        timeline_options.connect_timeout_seconds = options.store.connect_timeout_seconds;
        timeline_options.statement_timeout_ms = options.store.statement_timeout_ms;
        timeline_options.lock_timeout_ms = options.store.lock_timeout_ms;
        timeline_options.client_query_timeout_ms = options.store.client_query_timeout_ms;
        timeline_options.pool_size = static_cast<int>(
            size_from_env("OLY_TIMELINE_POOL_SIZE", 4, 1, 16));
        timeline_options.pool_acquire_timeout_ms = options.store.pool_acquire_timeout_ms;
        auto store = timeline_pg::PostgresTimelineStore::open(std::move(timeline_options));
        if (!store) {
            app::startup::reject("OLY_TIMELINE_DSN",
                                 std::string{"cannot open timeline store: "} +
                                     store.error().code);
        }
        options.timeline_store =
            std::shared_ptr<timeline::TimelineStore>(std::move(*store));
    }
#endif
#if defined(OLY_HAS_DIRECTOR_PG)
    if (const char* director_dsn = std::getenv("OLY_DIRECTOR_DSN")) {
        if (*director_dsn == '\0') {
            app::startup::reject("OLY_DIRECTOR_DSN", "must not be empty");
        }
        director_pg::PostgresDirectorStoreOptions director_options;
        director_options.connection_string = director_dsn;
        director_options.connect_timeout_seconds = options.store.connect_timeout_seconds;
        director_options.statement_timeout_ms = options.store.statement_timeout_ms;
        director_options.lock_timeout_ms = options.store.lock_timeout_ms;
        director_options.client_query_timeout_ms = options.store.client_query_timeout_ms;
        director_options.pool_size = static_cast<int>(
            size_from_env("OLY_DIRECTOR_POOL_SIZE", 4, 1, 16));
        director_options.pool_acquire_timeout_ms = options.store.pool_acquire_timeout_ms;
        auto store = director_pg::PostgresDirectorStore::open(std::move(director_options));
        if (!store) {
            app::startup::reject("OLY_DIRECTOR_DSN",
                                 std::string{"cannot open director store: "} +
                                     store.error().code);
        }
        options.director_store =
            std::shared_ptr<director::DirectorStore>(std::move(*store));
    }
#endif
#if defined(OLY_HAS_ENTITLEMENT_PG)
    if (const char* entitlement_dsn = std::getenv("OLY_ENTITLEMENT_DSN")) {
        if (*entitlement_dsn == '\0') {
            app::startup::reject("OLY_ENTITLEMENT_DSN", "must not be empty");
        }
        entitlement_pg::PostgresEntitlementStoreOptions entitlement_options;
        entitlement_options.connection_string = entitlement_dsn;
        entitlement_options.connect_timeout_seconds = options.store.connect_timeout_seconds;
        entitlement_options.statement_timeout_ms = options.store.statement_timeout_ms;
        entitlement_options.lock_timeout_ms = options.store.lock_timeout_ms;
        entitlement_options.client_query_timeout_ms = options.store.client_query_timeout_ms;
        entitlement_options.pool_size = static_cast<int>(
            size_from_env("OLY_ENTITLEMENT_POOL_SIZE", 4, 1, 16));
        entitlement_options.pool_acquire_timeout_ms = options.store.pool_acquire_timeout_ms;
        auto store =
            entitlement_pg::PostgresEntitlementStore::open(std::move(entitlement_options));
        if (!store) {
            app::startup::reject("OLY_ENTITLEMENT_DSN",
                                 std::string{"cannot open entitlement store: "} +
                                     store.error().code);
        }
        options.entitlement_store =
            std::shared_ptr<entitlement::EntitlementStore>(std::move(*store));
    }
#endif

    auto opened = cell_svc::CellService::open(std::move(options));
    if (!opened) {
        app::startup::reject("OLY_CELL_DSN",
                             std::string{"cannot open cell service: "} + opened.error().code + " " +
                                 opened.error().message);
    }
    auto service = std::shared_ptr<cell_svc::CellService>(std::move(opened).take());
    cfg.cell.gateway = std::make_shared<app::CellServiceGateway>(service);
    service_out = std::move(service);
    cfg.cell.tenant = tenant->str();
    cfg.cell.owner_cell = owner_cell->str();
    cfg.cell.owner_epoch = static_cast<std::int64_t>(epoch);
    cfg.cell.io_threads = static_cast<std::uint32_t>(
        size_from_env("OLY_CELL_IO_THREADS", 2, 1, 64));
    if (text_task->enabled) {
        const auto partition = text_task->partition
                                   ? std::to_string(text_task->partition->value)
                                   : std::string{"any"};
        OLY_LOG_INFO(app,
                     "cell text task acceptance enabled provider={} model={} "
                     "config_version={} partition={} max_output_bytes={}",
                     text_task->provider, text_task->model, text_task->config_version,
                     partition, text_task->max_output_bytes);
    }
}
#else
void configure_cell(api::ServerConfig& cfg, const std::uint16_t port) {
    (void)cfg;
    (void)port;
    if (configured_cell_dsn() != nullptr) {
        app::startup::reject("OLY_CELL_DSN",
                             "is set but this build has no PostgreSQL cell_svc target");
    }
}
#endif

// R4 运营下发通道：平台包络从文件注入（`OLY_ENVELOPE_FILE`，JSON 对象）。
// 纪律：**不认识的键 = 启动失败**。运营配置里写错一个键名，静默忽略就等于
// "以为收紧了实际没收紧"——这类错误在事故里最难查，宁可起不来。
// 缺文件/坏 JSON/坏值一律返回错误文本，由调用方退出非零。
std::optional<std::string> load_envelope(const std::filesystem::path& path,
                                        config::Envelope& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return "cannot open " + path.string();
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    boost::system::error_code ec;
    const auto jv = boost::json::parse(text, ec);
    if (ec) return std::string("bad json: ") + ec.message();
    if (!jv.is_object()) return "envelope must be a json object";
    for (const auto& [key, val] : jv.as_object()) {
        const std::string k{key};
        auto num = [&](const char* name, auto& dst) -> std::optional<std::string> {
            if (!val.is_number()) return std::string(name) + " must be a number";
            if constexpr (std::is_floating_point_v<std::decay_t<decltype(dst)>>) {
                dst = static_cast<std::decay_t<decltype(dst)>>(val.to_number<double>());
            } else {
                const auto d = val.to_number<double>();
                if (d < 0 || d != static_cast<double>(static_cast<std::uint64_t>(d))) {
                    return std::string(name) + " must be a non-negative integer";
                }
                dst = static_cast<std::decay_t<decltype(dst)>>(d);
            }
            return std::nullopt;
        };
        std::optional<std::string> e;
        if (k == "tau_floor") e = num("tau_floor", out.tau_floor);
        else if (k == "k_max") e = num("k_max", out.k_max);
        else if (k == "cooldown_max") e = num("cooldown_max", out.cooldown_max);
        else if (k == "sat_gain_max") e = num("sat_gain_max", out.sat_gain_max);
        else if (k == "recall_max") e = num("recall_max", out.recall_max);
        else if (k == "budget_floor_identity") e = num("budget_floor_identity", out.budget_floor_identity);
        else if (k == "budget_floor_output") e = num("budget_floor_output", out.budget_floor_output);
        else if (k == "budget_slot_max") e = num("budget_slot_max", out.budget_slot_max);
        else return "unknown envelope key: " + k;
        if (e) return e;
    }
    if (auto v = config::validate_envelope(out); !v.has_value()) {
        return v.error().message;
    }
    return std::nullopt;
}

// 技能清单（OLY_SKILLS_FILE）：JSON 数组，元素
// {name, description?, when_to_use?, model_invocable?, user_invocable?}。
// 与包络同纪律：**未知键 = 启动失败**（写错键名等于"以为声明了实际没有"）。
std::optional<std::string> load_skills(const std::filesystem::path& path,
                                      std::vector<skill::Skill>& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return "cannot open " + path.string();
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    boost::system::error_code ec;
    const auto jv = boost::json::parse(text, ec);
    if (ec) return std::string("bad json: ") + ec.message();
    if (!jv.is_array()) return "skills must be a json array";
    out.clear();
    for (const auto& item : jv.as_array()) {
        if (!item.is_object()) return "skill entry must be an object";
        skill::Skill k;
        for (const auto& [key, val] : item.as_object()) {
            const std::string f{key};
            auto str = [&](const char* name, std::string& dst) -> std::optional<std::string> {
                if (!val.is_string()) return std::string(name) + " must be a string";
                dst = std::string(val.as_string());
                return std::nullopt;
            };
            auto boolean = [&](const char* name, bool& dst) -> std::optional<std::string> {
                if (!val.is_bool()) return std::string(name) + " must be a boolean";
                dst = val.as_bool();
                return std::nullopt;
            };
            std::optional<std::string> e;
            if (f == "name") e = str("name", k.name);
            else if (f == "description") e = str("description", k.description);
            else if (f == "when_to_use") e = str("when_to_use", k.when_to_use);
            else if (f == "model_invocable") e = boolean("model_invocable", k.model_invocable);
            else if (f == "user_invocable") e = boolean("user_invocable", k.user_invocable);
            else return "unknown skill key: " + f;
            if (e) return e;
        }
        if (k.name.empty()) return "skill entry without name";
        k.layer = skill::Layer::Builtin;
        out.push_back(std::move(k));
    }
    return std::nullopt;
}

}   // namespace

namespace {

// 信号处理器里只能置位（不能分配/锁/日志）——真正的收尾在 main 的循环里做。
// `std::signal` 而非 sigaction：这个形态跨 Windows/Linux 一致，Ctrl+C 两边都能捕获。
std::atomic<bool> g_stop_requested{false};
void on_stop_signal(int) { g_stop_requested.store(true); }

}   // namespace

int run_server(const int argc, char** argv) {
    std::vector<std::string_view> args;
    for (int i = 1; i < argc; ++i) args.emplace_back(argv[i]);
    const auto options = app::startup::parse_options(args, std::getenv("OLY_DEMO"));
    if (options.help) {
        std::fputs(
            "usage: oly-server [--demo|--production] [port [root]]\n"
            "       OLY_DEMO=1 oly-server [port [root]]\n"
            "Production is the default: requires OLY_CELL_DSN, OLY_PLATFORM_OWNER,\n"
            "OLY_API_BOOTSTRAP_TOKEN_FILE and OLY_LLM_HOST; installs no sample world,\n"
            "fixed identities or development token.\n"
            "Demo enables fixed identities, token dev-root, a sample world and,\n"
            "unless OLY_LLM_HOST is set, FakeProvider. Never use demo for production.\n"
            "OLY_DEMO accepts only 0 or 1; --demo conflicts with OLY_DEMO=0 and\n"
            "--production; --production conflicts with --demo/OLY_DEMO=1.\n"
            "Defaults: port=8080 (0 selects an ephemeral port), root=data.\n"
            "Upgrade: oly-server 8080 data -> oly-server --demo 8080 data.\n", stdout);
        return 0;
    }
    std::optional<ProductionConfig> production;
    if (!options.demo) production = load_production_config();
    // Trusted external identity issuers (optional). Parsed before log threads and
    // directory creation so malformed secret/key configuration fails closed with
    // exit 2. The ring hot-reloads the config and any referenced JWKS files, and
    // refreshes remote OIDC discovery/JWKS on its fixed background thread.
    std::shared_ptr<api::ExternalIssuerRing> external_issuer_ring;
    {
        const char* issuers_file = std::getenv("OLY_AUTH_EXTERNAL_ISSUERS_FILE");
        const bool has_issuers_file = issuers_file != nullptr && *issuers_file != '\0';
        const bool oidc_env_present =
            std::getenv("OLY_AUTH_EXTERNAL_OIDC_REFRESH_MS") != nullptr ||
            std::getenv("OLY_AUTH_EXTERNAL_OIDC_RETRY_MS") != nullptr ||
            std::getenv("OLY_AUTH_EXTERNAL_OIDC_CA_FILE") != nullptr;
        if (oidc_env_present && !has_issuers_file) {
            app::startup::reject("OLY_AUTH_EXTERNAL_ISSUERS_FILE",
                                 "is required when OIDC settings are provided");
        }
        if (has_issuers_file) {
            api::ExternalIssuerRingOptions ring_options;
            ring_options.min_reload_interval = std::chrono::milliseconds{1000};
            if (const char* raw = std::getenv("OLY_AUTH_EXTERNAL_OIDC_REFRESH_MS");
                raw != nullptr) {
                ring_options.oidc_refresh_interval = std::chrono::milliseconds{
                    app::startup::parse_unsigned<std::uint64_t>(
                        "OLY_AUTH_EXTERNAL_OIDC_REFRESH_MS", raw, 1000, 86400000)};
            }
            if (const char* raw = std::getenv("OLY_AUTH_EXTERNAL_OIDC_RETRY_MS");
                raw != nullptr) {
                ring_options.oidc_retry_interval = std::chrono::milliseconds{
                    app::startup::parse_unsigned<std::uint64_t>(
                        "OLY_AUTH_EXTERNAL_OIDC_RETRY_MS", raw, 100, 3600000)};
            }
            if (const char* raw = std::getenv("OLY_AUTH_EXTERNAL_OIDC_CA_FILE");
                raw != nullptr && *raw != '\0') {
                std::error_code ec;
                const std::filesystem::path ca_path{raw};
                if (!std::filesystem::is_regular_file(ca_path, ec) || ec) {
                    app::startup::reject("OLY_AUTH_EXTERNAL_OIDC_CA_FILE",
                                         "must be a readable regular file");
                }
                const auto ca_size = std::filesystem::file_size(ca_path, ec);
                if (ec || ca_size == 0 || ca_size > (4u << 20)) {
                    app::startup::reject("OLY_AUTH_EXTERNAL_OIDC_CA_FILE",
                                         "must be a non-empty file up to 4 MiB");
                }
                ring_options.oidc_ca_file = ca_path;
            }
            auto opened = api::ExternalIssuerRing::open(issuers_file, ring_options);
            if (!opened.has_value()) {
                app::startup::reject(opened.error().code, opened.error().message);
            }
            external_issuer_ring = std::move(*opened);
        }
    }
    const auto port = options.port;
    const std::filesystem::path root_dir{options.root_dir};
    if (options.demo) {
        std::fputs("DEMO mode: fixed identities/token and sample world enabled; not for production.\n",
                   stderr);
    }

    // 观测面：日志级别随环境装载
    // 日志队列与限速窗（L4 剩余项）：默认值与 log.cpp 常量一致，部署期可调。
    // 队列满时丢**最旧**日志（有界内存优先），所以洪峰前调大才是正确用法。
    log::init(level_from_env(), std::getenv("OLY_LOG_FILE"),
              size_from_env("OLY_LOG_QUEUE_CAP", 8192, 256, 1u << 20),
              size_from_env("OLY_LOG_WINDOW_MS", 1000, 0, 600000));

    oly::api::ServerConfig cfg;
    cfg.port = port;
    cfg.store_root = root_dir / "seg";
    cfg.snapshot_root = root_dir / "snap";
    // 持久 API 凭据快照：只存 SHA-256 摘要与元数据，重启后已签发 token 仍可解析。
    cfg.credentials_file = root_dir / "credentials.v1.json";
    // 外部身份绑定快照（issuer/subject → principal）与可选受信任 issuer 配置。
    cfg.external_identities_file = root_dir / "external_identities.v1.json";
    cfg.external_issuer_ring = std::move(external_issuer_ring);
    if (const char* identity = std::getenv("OLY_IDENTITY_DIR");
        identity != nullptr && *identity != '\0') {
        cfg.identity_dir = identity;
    }
    cfg.durable_message_receipts = app::startup::bool_or_default(
        "OLY_DURABLE_MESSAGE_RECEIPTS", std::getenv("OLY_DURABLE_MESSAGE_RECEIPTS"));
    cfg.shared_session_journal = app::startup::bool_or_default(
        "OLY_SHARED_SESSION_JOURNAL", std::getenv("OLY_SHARED_SESSION_JOURNAL"));
    cfg.grouped_session_segments = app::startup::bool_or_default(
        "OLY_GROUPED_SESSION_SEGMENTS", std::getenv("OLY_GROUPED_SESSION_SEGMENTS"));
    // 共享日志滚段容量：单段上限只能下调（默认 512 MiB），段数上限即总容量倍数。
    cfg.shared_journal_max_file_bytes = size_from_env(
        "OLY_SHARED_JOURNAL_MAX_FILE_BYTES", 512ull << 20, 1u << 20, 512ull << 20);
    cfg.shared_journal_max_group_bytes = size_from_env(
        "OLY_SHARED_JOURNAL_MAX_GROUP_BYTES", 8u << 20, 64u << 10, 8u << 20);
    cfg.shared_journal_max_segments = static_cast<uint32_t>(
        size_from_env("OLY_SHARED_JOURNAL_MAX_SEGMENTS", 64, 1, 4096));
    if (const char* archive = std::getenv("OLY_SHARED_JOURNAL_ARCHIVE_ROOT");
        archive != nullptr && *archive != '\0') {
        cfg.shared_journal_archive_root = archive;
    }
    cfg.shared_journal_retain_segments = static_cast<uint32_t>(
        size_from_env("OLY_SHARED_JOURNAL_RETAIN_SEGMENTS", 2, 0, 4095));
    bool shared_reopen = false;
    bool grouped_reopen = false;
    if (cfg.shared_session_journal) {
        std::error_code ec;
        shared_reopen = std::filesystem::exists(cfg.store_root / "session.wal", ec);
        if (ec) {
            std::fprintf(stderr, "shared journal root check failed: %s\n", ec.message().c_str());
            return 1;
        }
    } else if (cfg.grouped_session_segments) {
        std::error_code ec;
        grouped_reopen = std::filesystem::exists(
            cfg.store_root / "sessions" / "shard-0" / "session.wal", ec);
        if (ec) {
            std::fprintf(stderr, "grouped journal root check failed: %s\n", ec.message().c_str());
            return 1;
        }
    }
    if (const char* dispatch = std::getenv("OLY_RECEIPT_DISPATCH")) {
        const std::string_view mode{dispatch};
        if (mode != "beat" && mode != "ready") {
            std::fprintf(stderr, "OLY_RECEIPT_DISPATCH must be beat or ready\n");
            return 2;
        }
        cfg.receipt_ready_dispatch = mode == "ready";
    }
    const bool receipt_timing = app::startup::bool_or_default(
        "OLY_RECEIPT_TIMING", std::getenv("OLY_RECEIPT_TIMING"));
    cfg.receipt_timing = cfg.durable_message_receipts && receipt_timing;
    // R19 平台配置 Owner：demo 固定引导 root；生产使用显式配置的 owner，并在
    // Server::start() 中作为人类主体持久引导（不存在的既有身份状态 fail closed）。
    if (options.demo) {
        cfg.platform_owner = PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FAV").value();
    } else {
        cfg.platform_owner = production->platform_owner;
        cfg.bootstrap_platform_owner = true;
        cfg.bootstrap_token = production->bootstrap_token;
    }
    // 部署期定容（docs/04-engineering.md L4）：默认仍为 2/2/100ms，可按 CPU 与负载调优。
    cfg.session_loops = size_from_env("OLY_SESSION_LOOPS", 2, 1, 256);
    cfg.api_io_threads = size_from_env("OLY_API_IO_THREADS", 2, 1, 256);
    // 每分片常驻 runtime 预算：默认 1024。回收只释放运行态与段句柄，
    // 会话仍可由日志恢复；不改变持久语义。必须为正——不限常驻会重新引入
    // 内存/stdio 句柄随总量线性增长的问题。
    cfg.max_resident_sessions =
        size_from_env("OLY_MAX_RESIDENT_SESSIONS", 1024, 1, 1000000);
    // 持久回执窗口（P1-4）：重试多久还算同一次请求。0 = 不回收（旧形态，
    // 索引只增不减，撞 max_entries 后 429）。缩短窗口会放大 409 概率。
    cfg.receipt_ttl_ms = size_from_env("OLY_RECEIPT_TTL_MS", cfg.receipt_ttl_ms, 0, 604800000);
    cfg.max_tombstones =
        size_from_env("OLY_MAX_TOMBSTONES", cfg.max_tombstones, 0, 100000000);
    cfg.max_receipt_entries =
        size_from_env("OLY_MAX_RECEIPT_ENTRIES", cfg.max_receipt_entries, 1, 100000000);
    cfg.max_receipts_per_session = size_from_env(
        "OLY_MAX_RECEIPTS_PER_SESSION", cfg.max_receipts_per_session, 1, 4096);
    // 开放 API 速率面（M2）：rate_per_s = 0 = 不限流（兼容既有部署）。
    // 指纹表槽数装配期定容，审计环定容——都不随请求增长。
    cfg.api_rate.rate_per_s =
        static_cast<double>(size_from_env("OLY_API_RATE_PER_S", 0, 0, 1000000));
    cfg.api_rate.burst = static_cast<double>(size_from_env("OLY_API_RATE_BURST", 0, 1, 1000000));
    cfg.api_rate.slots = size_from_env("OLY_API_RATE_SLOTS", 4096, 1, 1u << 20);
    cfg.api_audit_capacity = size_from_env("OLY_API_AUDIT_CAP", 512, 1, 1u << 16);
    // API 凭据生命周期：默认 24 小时过期（0 = 不过期），容量与凭据文件记录上限一致。
    cfg.api_token_ttl_ms = size_from_env(
        "OLY_API_TOKEN_TTL_MS", 24ull * 3600 * 1000, 0, 30ull * 24 * 3600 * 1000);
    cfg.api_credential_capacity =
        size_from_env("OLY_API_CREDENTIAL_CAPACITY", 4096, 1, 65536);
    if (!cfg.credentials_file.empty()) {
        OLY_LOG_INFO(app, "api credentials durable file={} token_ttl_ms={} capacity={}",
                     cfg.credentials_file.string(), cfg.api_token_ttl_ms,
                     cfg.api_credential_capacity);
    }
    if (!cfg.external_identities_file.empty() || cfg.external_issuer_ring != nullptr) {
        const std::size_t trusted_issuers =
            cfg.external_issuer_ring != nullptr ? cfg.external_issuer_ring->issuer_count() : 0;
        OLY_LOG_INFO(app, "external identity bindings file={} trusted_issuers={} exchange={}",
                     cfg.external_identities_file.string(), trusted_issuers,
                     trusted_issuers == 0 ? "disabled" : "enabled");
    }
    cfg.tick_period_ms = size_from_env("OLY_TICK_MS", 100, 1, 60000);
    // 写车道额度覆盖排队与在途，组大小另有上限。正值窗口仅用于兼容主动等待。
    cfg.writer_capacity = size_from_env("OLY_WRITER_CAPACITY", 128, 2, 8192);
    if (std::getenv("OLY_WRITER_COALESCE_MS") != nullptr) {
        cfg.writer_coalesce_ms = static_cast<uint32_t>(size_from_env(
            "OLY_WRITER_COALESCE_MS", cfg.effective_writer_coalesce_ms(), 0, 1000));
    }
    // L4 剩余项：单组批数上界（原编译期常量 64）。与 capacity 解耦——capacity 是
    // 背压面（在途批上界），group_max 是批面（一次搬多少 / 一次 fsync 摊多少）。
    cfg.writer_group_max = size_from_env("OLY_WRITER_GROUP_MAX", 64, 1, 8192);
    // 网关上限：部署期定容，可按 CPU 与负载调整。
    // 真正"运行期热调"需要运营下发通道 → 走 apply_compiled（R4）。
    cfg.gw_max_inflight = size_from_env("OLY_GW_MAX_INFLIGHT", 256, 1, 1u << 20);
    cfg.gw_max_switch = static_cast<uint32_t>(size_from_env("OLY_GW_MAX_SWITCH", 2, 0, 64));
    // 车道深度（L6）：P0/P1 满即拒、P2/P3 满即丢。逐条可调——不同部署的
    // 优先级构成不同（叙事型部署吃 P2，交互型部署吃 P0/P1）。
    cfg.gw_lane_depth = {size_from_env("OLY_GW_LANE_P0", 64, 1, 1u << 20),
                         size_from_env("OLY_GW_LANE_P1", 32, 1, 1u << 20),
                         size_from_env("OLY_GW_LANE_P2", 128, 1, 1u << 20),
                         size_from_env("OLY_GW_LANE_P3", 256, 1, 1u << 20)};
    // 熔断阈值（L6 剩余）：window / fail_ratio / cooldown。默认值与 BreakerConfig 一致。
    cfg.gw_breaker_window = size_from_env("OLY_GW_BREAKER_WINDOW", 16, 1, 4096);
    cfg.gw_breaker_fail_ratio =
        static_cast<double>(size_from_env("OLY_GW_BREAKER_FAIL_PCT", 50, 0, 100)) / 100.0;
    cfg.gw_breaker_cooldown_ms =
        size_from_env("OLY_GW_BREAKER_COOLDOWN_MS", 30000, 0, 600000);
    // R2 周期快照（0 = 关闭，只留停机快照）；keep = 每会话保留份数
    cfg.snapshot_period_ms =
        static_cast<uint32_t>(size_from_env("OLY_SNAPSHOT_MS", 30000, 0, 86400000));
    cfg.snapshot_keep = size_from_env("OLY_SNAPSHOT_KEEP", 3, 1, 64);
    // 记忆册条目上界（0 = 不限）：超出时丢最旧的失效条
    cfg.memory_max_entries = size_from_env("OLY_MEMORY_MAX_ENTRIES", 200000, 0, 10000000);
    // 配额（全 0 = 关闭，默认关）：配额模块必须显式实例化，否则准入与网关读不到水位，
    // ——网关/准入都有代码路径，但生产永远拿到 nullptr，等于配额面不存在。
    // 主体维 = volume（每主体窗口预算），世界维 = world（全局预算，第二维度），
    // burst = 突发桶（防瞬时挤兑）。网关是唯一写侧（预留-结算），Server 只读水位。
    const auto quota_num = [](const char* name, const double def) {
        return app::startup::nonnegative_or_default(name, std::getenv(name), def);
    };
    quota::Limits quota_limits;
    quota_limits.burst.rate_per_s = quota_num("OLY_QUOTA_RATE", 0.0);
    quota_limits.burst.burst = quota_num("OLY_QUOTA_BURST", 0.0);
    quota_limits.volume.cap = quota_num("OLY_QUOTA_CAP", 0.0);
    quota_limits.volume.window_ms = app::startup::unsigned_or_default<std::uint64_t>(
        "OLY_QUOTA_WINDOW_MS", std::getenv("OLY_QUOTA_WINDOW_MS"), 0, 0,
        std::numeric_limits<std::uint64_t>::max());
    quota_limits.world.cap = quota_num("OLY_QUOTA_WORLD_CAP", 0.0);
    quota_limits.world.window_ms = app::startup::unsigned_or_default<std::uint64_t>(
        "OLY_QUOTA_WORLD_WINDOW_MS", std::getenv("OLY_QUOTA_WORLD_WINDOW_MS"), 0, 0,
        std::numeric_limits<std::uint64_t>::max());
    std::unique_ptr<quota::Ledger> quota_ledger;
    if (quota_limits.volume.cap > 0.0 || quota_limits.world.cap > 0.0 ||
        quota_limits.burst.rate_per_s > 0.0) {
        quota_ledger = std::make_unique<quota::Ledger>(quota_limits);
        cfg.quota_ledger = quota_ledger.get();   // 生命周期覆盖 Server 与网关域
        std::fprintf(stderr, "quota enabled: burst=%.0f/%.0fs volume=%.0f/%llums world=%.0f/%llums\n",
                     quota_limits.burst.burst, quota_limits.burst.rate_per_s,
                     quota_limits.volume.cap,
                     static_cast<unsigned long long>(quota_limits.volume.window_ms),
                     quota_limits.world.cap,
                     static_cast<unsigned long long>(quota_limits.world.window_ms));
    }
    // 商业（M3）：订阅档位目录由部署下发，格式 `id:grant:period_ms[,...]`。
    // 解析失败整体退出——半份目录会让订阅授予与启动重放得出两套账。
    cfg.billing_capacity = size_from_env("OLY_BILLING_CAPACITY", 4096, 1, 1u << 20);
    cfg.billing_headroom_bps =
        static_cast<uint32_t>(size_from_env("OLY_BILLING_HEADROOM_BPS", 1000, 0, 10000));
    if (const char* tiers_env = std::getenv("OLY_BILLING_TIERS");
        tiers_env != nullptr && *tiers_env != '\0') {
        std::string_view rest(tiers_env);
        while (!rest.empty()) {
            const auto comma = rest.find(',');
            const auto item = rest.substr(0, comma);
            const auto colon1 = item.find(':');
            const auto colon2 = colon1 == std::string_view::npos
                                    ? std::string_view::npos
                                    : item.find(':', colon1 + 1);
            if (colon1 == std::string_view::npos || colon2 == std::string_view::npos) {
                std::fprintf(stderr, "bad OLY_BILLING_TIERS entry: %.*s\n",
                             static_cast<int>(item.size()), item.data());
                return 1;
            }
            const auto grant = app::startup::parse_unsigned<std::uint64_t>(
                "OLY_BILLING_TIERS grant", item.substr(colon1 + 1, colon2 - colon1 - 1),
                1, std::numeric_limits<std::uint64_t>::max());
            const auto period = app::startup::parse_unsigned<std::uint64_t>(
                "OLY_BILLING_TIERS period", item.substr(colon2 + 1),
                1, std::numeric_limits<std::uint64_t>::max());
            cfg.billing_tiers.push_back(billing::Tier{
                std::string(item.substr(0, colon1)), grant, period});
            if (comma == std::string_view::npos) break;
            rest.remove_prefix(comma + 1);
        }
    }
    // 归档（M2 开放·归档层）：默认 <root>/tier 启用文件 sink（PG sink 的换型实现）。
    // 目录空 = 关闭；`OLY_TIER_DIR` 显式给空串可关闭（测试/易失形态）。
    cfg.tier_interval_ms = static_cast<uint32_t>(
        size_from_env("OLY_TIER_INTERVAL_MS", 1000, 0, 3600000));
    cfg.tier_batch_rows = size_from_env("OLY_TIER_BATCH_ROWS", 512, 1, 65536);
    if (const char* tier_env = std::getenv("OLY_TIER_DIR");
        tier_env != nullptr && *tier_env != '\0') {
        cfg.tier_dir = tier_env;
    } else if (!cfg.shared_session_journal && !cfg.grouped_session_segments) {
        // Shared/grouped journal trials are single-node/local: leave archive off
        // unless explicitly requested, otherwise the preflight refuses it.
        cfg.tier_dir = root_dir / "tier";
    }
    // 主备复制（M2 多节点·数据面）：两个角色分别由环境变量开启。
    //   OLY_REPLICA_PEER=node:host:port → 本节点作为主，向该节点送持久前缀；
    //   OLY_REPLICA_LISTEN=port        → 本节点作为备，接受副本（落 <root>/replica）。
    // 缺省都不开（单节点形态零复制流量）。同步/异步语义见 replica.hpp：
    // 异步复制的 RPO = 一个 replica_interval_ms。
    cfg.replica_interval_ms =
        static_cast<uint32_t>(size_from_env("OLY_REPLICA_INTERVAL_MS", 1000, 0, 3600000));
    cfg.replica_batch_rows = size_from_env("OLY_REPLICA_BATCH_ROWS", 512, 1, 65536);
    if (const char* peer_env = std::getenv("OLY_REPLICA_PEER");
        peer_env != nullptr && *peer_env != '\0') {
        // 形如 "node@host:port"（node 是 rpc 节点名，host:port 是对方副本端口）。
        const std::string spec{peer_env};
        const auto at = spec.find('@');
        const auto colon = spec.rfind(':');
        if (at == std::string::npos || colon == std::string::npos || colon < at) {
            std::fprintf(stderr, "bad OLY_REPLICA_PEER (want node@host:port): %s\n",
                         spec.c_str());
            return 1;
        }
        cfg.replica_peer_node = spec.substr(0, at);
        cfg.replica_peer_host = spec.substr(at + 1, colon - at - 1);
        cfg.replica_peer_port = app::startup::parse_port(
            "OLY_REPLICA_PEER port", std::string_view{spec}.substr(colon + 1));
        if (cfg.replica_peer_node.empty() || cfg.replica_peer_host.empty() ||
            cfg.replica_peer_port == 0) {
            std::fprintf(stderr, "bad OLY_REPLICA_PEER (want node@host:port): %s\n",
                         spec.c_str());
            return 1;
        }
    }
    // OLY_REPLICA_LISTEN=port（0 = 临时端口）→ 本节点接受副本；未设置 = 不接受。
    if (const char* listen_env = std::getenv("OLY_REPLICA_LISTEN")) {
        cfg.replica_listen = true;
        cfg.replica_listen_port = app::startup::parse_port("OLY_REPLICA_LISTEN", listen_env, true);
    }
    cfg.replica_epoch = app::startup::unsigned_or_default<std::uint64_t>(
        "OLY_REPLICA_EPOCH", std::getenv("OLY_REPLICA_EPOCH"), 0, 0,
        std::numeric_limits<std::uint64_t>::max());
    // 租约窗口：0 = 关闭租约门（只依靠备份拒绝旧 epoch）。
    cfg.replica_lease_ms = app::startup::unsigned_or_default<std::uint64_t>(
        "OLY_REPLICA_LEASE_MS", std::getenv("OLY_REPLICA_LEASE_MS"), 0, 0,
        std::numeric_limits<std::uint64_t>::max());
    if (const char* rroot = std::getenv("OLY_REPLICA_DIR");
        rroot != nullptr && *rroot != '\0') {
        cfg.replica_root = rroot;
    } else {
        cfg.replica_root = root_dir / "replica";
    }

    // R4 运营下发通道：包络从文件注入（缺省 = 进程内常量包络）。
    // 与内部写死的 Envelope{} 相比，这条通道让"平台承诺边界"可以由运营侧下发，
    // 而不必改编译产物。坏配置直接启动失败（见 load_envelope 的纪律）。
    if (const char* env_file = std::getenv("OLY_ENVELOPE_FILE");
        env_file != nullptr && *env_file != '\0') {
        if (auto e = load_envelope(env_file, cfg.envelope); e.has_value()) {
            std::fprintf(stderr, "envelope rejected (%s): %s\n", env_file, e->c_str());
            return 1;
        }
        std::fprintf(stderr,
                     "envelope loaded: tau_floor=%.3f k_max=%u slot_max=%.3f floors=%.3f/%.3f\n",
                     static_cast<double>(cfg.envelope.tau_floor), cfg.envelope.k_max,
                     static_cast<double>(cfg.envelope.budget_slot_max),
                     static_cast<double>(cfg.envelope.budget_floor_identity),
                     static_cast<double>(cfg.envelope.budget_floor_output));
    }

    // 技能清单下发（P17）：把"模型能调用什么"从代码里挪到部署配置。
    // 与包络同纪律——坏配置启动失败，不静默降级成"没有技能"。
    if (const char* skills_file = std::getenv("OLY_SKILLS_FILE");
        skills_file != nullptr && *skills_file != '\0') {
        if (auto e = load_skills(skills_file, cfg.skills); e.has_value()) {
            std::fprintf(stderr, "skills rejected (%s): %s\n", skills_file, e->c_str());
            return 1;
        }
        std::fprintf(stderr, "skills loaded: %zu\n", cfg.skills.size());
    }

    // Demo 仍支持真实 HTTP provider；提供空 host 是误配，不降级为假模型。
    const char* const llm_host = std::getenv("OLY_LLM_HOST");
    if (llm_host != nullptr && *llm_host == '\0') {
        app::startup::reject("OLY_LLM_HOST", "must not be empty (unset it to use demo FakeProvider)");
    }
    const auto llm_threads = size_from_env("OLY_LLM_IO_THREADS", 1, 1, 8);
    const auto gateway_loops = size_from_env("OLY_GATEWAY_LOOPS", 1, 1, 64);
    const char* const llm_port = std::getenv("OLY_LLM_PORT");
    if (llm_port != nullptr) (void)app::startup::parse_port("OLY_LLM_PORT", llm_port);

    // Cell N1 后端：显式配置才启用；连接/验签材料失败即启动失败，不提供半可用写面。
#if defined(OLY_HAS_CELL_SVC)
    std::shared_ptr<cell_svc::CellService> cell_service;
    configure_cell(cfg, port, cell_service);
#else
    configure_cell(cfg, port);
#endif

    // Optional budget lease expiry convergence worker. It only sweeps explicit lease
    // reservations through the signed budget.expire command; without an explicit actor
    // and unit it stays off rather than guessing authority.
    std::size_t budget_worker_threads = 0;
#if defined(OLY_HAS_BUDGET_WORKER)
    std::optional<obs::Histogram> budget_tick_histogram_storage;
    std::shared_ptr<std::atomic<obs::Histogram*>> budget_tick_histogram_target;
    std::unique_ptr<app::BudgetExpiryWorker> budget_expiry_worker;
    if (cell_service != nullptr) {
        const char* actor_text = std::getenv("OLY_BUDGET_EXPIRY_ACTOR");
        const bool any_worker_env =
            actor_text != nullptr || std::getenv("OLY_BUDGET_EXPIRY_UNIT") != nullptr ||
            std::getenv("OLY_BUDGET_EXPIRY_LIMIT") != nullptr ||
            std::getenv("OLY_BUDGET_EXPIRY_INTERVAL_MS") != nullptr;
        if (any_worker_env) {
            if (std::getenv("OLY_BUDGET_DSN") == nullptr) {
                app::startup::reject("OLY_BUDGET_EXPIRY_ACTOR",
                                     "requires OLY_BUDGET_DSN");
            }
            if (actor_text == nullptr || *actor_text == '\0') {
                app::startup::reject("OLY_BUDGET_EXPIRY_ACTOR", "is required");
            }
            const auto actor = PrincipalId::from_string(actor_text);
            if (!actor || actor->is_nil()) {
                app::startup::reject("OLY_BUDGET_EXPIRY_ACTOR", "must be a non-nil ULID");
            }
            const char* unit = std::getenv("OLY_BUDGET_EXPIRY_UNIT");
            if (unit == nullptr || *unit == '\0' || !budget::valid_budget_unit(unit)) {
                app::startup::reject("OLY_BUDGET_EXPIRY_UNIT", "must be a valid budget unit");
            }
            const auto tenant = cell::TenantId::from_string(cfg.cell.tenant);
            if (!tenant || tenant->is_nil()) {
                app::startup::reject("OLY_CELL_TENANT", "must be a non-nil ULID");
            }
            app::BudgetExpiryWorkerOptions worker_options;
            worker_options.tenant = *tenant;
            worker_options.unit = unit;
            worker_options.actor = *actor;
            worker_options.batch_limit = static_cast<std::uint32_t>(
                size_from_env("OLY_BUDGET_EXPIRY_LIMIT", 32, 1, 256));
            worker_options.interval = std::chrono::milliseconds{
                size_from_env("OLY_BUDGET_EXPIRY_INTERVAL_MS", 1000, 1, 3600000)};
            budget_tick_histogram_target =
                std::make_shared<std::atomic<obs::Histogram*>>(nullptr);
            worker_options.on_tick =
                [target = budget_tick_histogram_target](std::chrono::microseconds elapsed) {
                    auto* histogram = target->load(std::memory_order_acquire);
                    if (histogram == nullptr) return;
                    const auto micros = elapsed.count();
                    histogram->observe_micros(micros > 0
                                                  ? static_cast<std::uint64_t>(micros)
                                                  : std::uint64_t{0});
                };
            const auto worker_unit = worker_options.unit;
            const auto worker_limit = worker_options.batch_limit;
            const auto worker_interval_ms = worker_options.interval.count();
            auto worker = std::make_unique<app::BudgetExpiryWorker>(
                cell_service, std::move(worker_options));
            auto started = worker->start();
            if (!started) {
                app::startup::reject("OLY_BUDGET_EXPIRY_ACTOR", started.error().code);
            }
            budget_expiry_worker = std::move(worker);
            budget_worker_threads = budget_expiry_worker ? 1 : 0;
            OLY_LOG_INFO(app, "budget expiry worker enabled unit={} limit={} interval_ms={}",
                         worker_unit, worker_limit, worker_interval_ms);
        }
    }
#else
    if (std::getenv("OLY_BUDGET_EXPIRY_ACTOR") != nullptr) {
        app::startup::reject("OLY_BUDGET_EXPIRY_ACTOR",
                             "is set but this build has no budget expiry worker");
    }
#endif

    // Optional subscription/entitlement reconciliation worker. It periodically runs a
    // bounded apply of pending budget and world-role translations; without an explicit
    // actor it stays off rather than guessing authority.
    std::size_t entitlement_worker_threads = 0;
#if defined(OLY_HAS_ENTITLEMENT_WORKER)
    std::optional<obs::Histogram> entitlement_tick_histogram_storage;
    std::shared_ptr<std::atomic<obs::Histogram*>> entitlement_tick_histogram_target;
    std::unique_ptr<app::EntitlementReconcileWorker> entitlement_reconcile_worker;
    if (cell_service != nullptr) {
        const char* actor_text = std::getenv("OLY_ENTITLEMENT_RECONCILE_ACTOR");
        const bool any_worker_env =
            actor_text != nullptr ||
            std::getenv("OLY_ENTITLEMENT_RECONCILE_LIMIT") != nullptr ||
            std::getenv("OLY_ENTITLEMENT_RECONCILE_INTERVAL_MS") != nullptr ||
            std::getenv("OLY_ENTITLEMENT_RECONCILE_RETRY_BLOCKED") != nullptr;
        if (any_worker_env) {
            if (std::getenv("OLY_ENTITLEMENT_DSN") == nullptr ||
                std::getenv("OLY_BUDGET_DSN") == nullptr) {
                app::startup::reject("OLY_ENTITLEMENT_RECONCILE_ACTOR",
                                     "requires OLY_ENTITLEMENT_DSN and OLY_BUDGET_DSN");
            }
            if (actor_text == nullptr || *actor_text == '\0') {
                app::startup::reject("OLY_ENTITLEMENT_RECONCILE_ACTOR", "is required");
            }
            const auto actor = PrincipalId::from_string(actor_text);
            if (!actor || actor->is_nil()) {
                app::startup::reject("OLY_ENTITLEMENT_RECONCILE_ACTOR",
                                     "must be a non-nil ULID");
            }
            const auto tenant = cell::TenantId::from_string(cfg.cell.tenant);
            if (!tenant || tenant->is_nil()) {
                app::startup::reject("OLY_CELL_TENANT", "must be a non-nil ULID");
            }
            app::EntitlementReconcileWorkerOptions worker_options;
            worker_options.tenant = *tenant;
            worker_options.actor = *actor;
            worker_options.batch_limit = static_cast<std::uint32_t>(size_from_env(
                "OLY_ENTITLEMENT_RECONCILE_LIMIT",
                entitlement::default_entitlement_translation_batch, 1,
                entitlement::max_entitlement_translation_batch));
            worker_options.interval = std::chrono::milliseconds{
                size_from_env("OLY_ENTITLEMENT_RECONCILE_INTERVAL_MS", 1000, 1, 3600000)};
            worker_options.retry_blocked = app::startup::bool_or_default(
                "OLY_ENTITLEMENT_RECONCILE_RETRY_BLOCKED",
                std::getenv("OLY_ENTITLEMENT_RECONCILE_RETRY_BLOCKED"), false);
            entitlement_tick_histogram_target =
                std::make_shared<std::atomic<obs::Histogram*>>(nullptr);
            worker_options.on_tick =
                [target = entitlement_tick_histogram_target](std::chrono::microseconds elapsed) {
                    auto* histogram = target->load(std::memory_order_acquire);
                    if (histogram == nullptr) return;
                    const auto micros = elapsed.count();
                    histogram->observe_micros(micros > 0
                                                  ? static_cast<std::uint64_t>(micros)
                                                  : std::uint64_t{0});
                };
            const auto worker_limit = worker_options.batch_limit;
            const auto worker_interval_ms = worker_options.interval.count();
            const bool worker_retry_blocked = worker_options.retry_blocked;
            auto worker = std::make_unique<app::EntitlementReconcileWorker>(
                cell_service, std::move(worker_options));
            auto started = worker->start();
            if (!started) {
                app::startup::reject("OLY_ENTITLEMENT_RECONCILE_ACTOR",
                                     started.error().code);
            }
            entitlement_reconcile_worker = std::move(worker);
            entitlement_worker_threads = entitlement_reconcile_worker ? 1 : 0;
            OLY_LOG_INFO(app,
                         "entitlement reconcile worker enabled limit={} interval_ms={} "
                         "retry_blocked={}",
                         worker_limit, worker_interval_ms, worker_retry_blocked ? 1 : 0);
        }
    }
#else
    if (std::getenv("OLY_ENTITLEMENT_RECONCILE_ACTOR") != nullptr ||
        std::getenv("OLY_ENTITLEMENT_RECONCILE_LIMIT") != nullptr ||
        std::getenv("OLY_ENTITLEMENT_RECONCILE_INTERVAL_MS") != nullptr ||
        std::getenv("OLY_ENTITLEMENT_RECONCILE_RETRY_BLOCKED") != nullptr) {
        app::startup::reject("OLY_ENTITLEMENT_RECONCILE_ACTOR",
                             "is set but this build has no entitlement reconcile worker");
    }
#endif

    // Optional director injection -> memory translation reconciliation worker. It
    // periodically runs a bounded apply of pending injection translations into scoped
    // F3 episode memories; without an explicit actor it stays off rather than guessing
    // authority.
    std::size_t director_memory_worker_threads = 0;
#if defined(OLY_HAS_DIRECTOR_MEMORY_WORKER)
    std::optional<obs::Histogram> director_memory_tick_histogram_storage;
    std::shared_ptr<std::atomic<obs::Histogram*>> director_memory_tick_histogram_target;
    std::unique_ptr<app::DirectorMemoryReconcileWorker> director_memory_reconcile_worker;
    if (cell_service != nullptr) {
        const char* actor_text = std::getenv("OLY_DIRECTOR_MEMORY_RECONCILE_ACTOR");
        const bool any_worker_env =
            actor_text != nullptr ||
            std::getenv("OLY_DIRECTOR_MEMORY_RECONCILE_LIMIT") != nullptr ||
            std::getenv("OLY_DIRECTOR_MEMORY_RECONCILE_INTERVAL_MS") != nullptr ||
            std::getenv("OLY_DIRECTOR_MEMORY_RECONCILE_RETRY_BLOCKED") != nullptr;
        if (any_worker_env) {
            if (std::getenv("OLY_DIRECTOR_DSN") == nullptr ||
                std::getenv("OLY_MEMORY_DSN") == nullptr) {
                app::startup::reject("OLY_DIRECTOR_MEMORY_RECONCILE_ACTOR",
                                     "requires OLY_DIRECTOR_DSN and OLY_MEMORY_DSN");
            }
            if (actor_text == nullptr || *actor_text == '\0') {
                app::startup::reject("OLY_DIRECTOR_MEMORY_RECONCILE_ACTOR", "is required");
            }
            const auto actor = PrincipalId::from_string(actor_text);
            if (!actor || actor->is_nil()) {
                app::startup::reject("OLY_DIRECTOR_MEMORY_RECONCILE_ACTOR",
                                     "must be a non-nil ULID");
            }
            const auto tenant = cell::TenantId::from_string(cfg.cell.tenant);
            if (!tenant || tenant->is_nil()) {
                app::startup::reject("OLY_CELL_TENANT", "must be a non-nil ULID");
            }
            app::DirectorMemoryReconcileWorkerOptions worker_options;
            worker_options.tenant = *tenant;
            worker_options.actor = *actor;
            worker_options.batch_limit = static_cast<std::uint32_t>(size_from_env(
                "OLY_DIRECTOR_MEMORY_RECONCILE_LIMIT",
                app::default_director_memory_reconcile_batch, 1,
                director::max_director_memory_translation_batch));
            worker_options.interval = std::chrono::milliseconds{size_from_env(
                "OLY_DIRECTOR_MEMORY_RECONCILE_INTERVAL_MS", 1000, 1, 3600000)};
            worker_options.retry_blocked = app::startup::bool_or_default(
                "OLY_DIRECTOR_MEMORY_RECONCILE_RETRY_BLOCKED",
                std::getenv("OLY_DIRECTOR_MEMORY_RECONCILE_RETRY_BLOCKED"), false);
            director_memory_tick_histogram_target =
                std::make_shared<std::atomic<obs::Histogram*>>(nullptr);
            worker_options.on_tick = [target = director_memory_tick_histogram_target](
                                         std::chrono::microseconds elapsed) {
                auto* histogram = target->load(std::memory_order_acquire);
                if (histogram == nullptr) return;
                const auto micros = elapsed.count();
                histogram->observe_micros(micros > 0
                                              ? static_cast<std::uint64_t>(micros)
                                              : std::uint64_t{0});
            };
            const auto worker_limit = worker_options.batch_limit;
            const auto worker_interval_ms = worker_options.interval.count();
            const bool worker_retry_blocked = worker_options.retry_blocked;
            auto worker = std::make_unique<app::DirectorMemoryReconcileWorker>(
                cell_service, std::move(worker_options));
            auto started = worker->start();
            if (!started) {
                app::startup::reject("OLY_DIRECTOR_MEMORY_RECONCILE_ACTOR",
                                     started.error().code);
            }
            director_memory_reconcile_worker = std::move(worker);
            director_memory_worker_threads =
                director_memory_reconcile_worker ? 1 : 0;
            OLY_LOG_INFO(app,
                         "director memory reconcile worker enabled limit={} "
                         "interval_ms={} retry_blocked={}",
                         worker_limit, worker_interval_ms,
                         worker_retry_blocked ? 1 : 0);
        }
    }
#else
    if (std::getenv("OLY_DIRECTOR_MEMORY_RECONCILE_ACTOR") != nullptr ||
        std::getenv("OLY_DIRECTOR_MEMORY_RECONCILE_LIMIT") != nullptr ||
        std::getenv("OLY_DIRECTOR_MEMORY_RECONCILE_INTERVAL_MS") != nullptr ||
        std::getenv("OLY_DIRECTOR_MEMORY_RECONCILE_RETRY_BLOCKED") != nullptr) {
        app::startup::reject(
            "OLY_DIRECTOR_MEMORY_RECONCILE_ACTOR",
            "is set but this build has no director memory reconcile worker");
    }
#endif

    std::size_t memory_embedding_worker_threads = 0;
    std::optional<obs::Histogram> memory_embedding_tick_histogram_storage;
    std::shared_ptr<std::atomic<obs::Histogram*>> memory_embedding_tick_histogram_target;
    std::unique_ptr<app::MemoryEmbeddingWorker> memory_embedding_worker;
#if defined(OLY_HAS_MEMORY_EMBEDDING_WORKER)
    if (http_embedding_env_any()) {
        if (std::getenv("OLY_MEMORY_DSN") == nullptr) {
            app::startup::reject("OLY_MEMORY_EMBEDDING_URL", "requires OLY_MEMORY_DSN");
        }
        auto provider = http_embedding_provider_from_env();
        const auto tenant = cell::TenantId::from_string(cfg.cell.tenant);
        if (!tenant || tenant->is_nil()) {
            app::startup::reject("OLY_CELL_TENANT", "must be a non-nil ULID");
        }
        memory_pg::PostgresMemoryStoreOptions mem_opts;
        mem_opts.connection_string = std::getenv("OLY_MEMORY_DSN");
        mem_opts.pool_size = static_cast<int>(
            size_from_env("OLY_MEMORY_EMBEDDING_POOL_SIZE", 2, 1, 16));
        auto emb_store = memory_pg::PostgresMemoryStore::open(std::move(mem_opts));
        if (!emb_store) {
            app::startup::reject("OLY_MEMORY_EMBEDDING_URL",
                                 "cannot open worker memory store: " +
                                     emb_store.error().code);
        }
        app::MemoryEmbeddingWorkerOptions worker_options;
        worker_options.tenant = *tenant;
        worker_options.profile = provider->profile();
        worker_options.batch_limit = static_cast<std::uint32_t>(
            size_from_env("OLY_MEMORY_EMBEDDING_BATCH",
                          memory::default_memory_embedding_batch, 1, 32));
        worker_options.interval = std::chrono::milliseconds{
            size_from_env("OLY_MEMORY_EMBEDDING_INTERVAL_MS", 1000, 10, 3600000)};
        memory_embedding_tick_histogram_target =
            std::make_shared<std::atomic<obs::Histogram*>>(nullptr);
        worker_options.on_tick = [target = memory_embedding_tick_histogram_target](
                                     std::chrono::microseconds elapsed) {
            auto* histogram = target->load(std::memory_order_acquire);
            if (histogram == nullptr) return;
            const auto micros = elapsed.count();
            histogram->observe_micros(micros > 0 ? static_cast<std::uint64_t>(micros)
                                                 : std::uint64_t{0});
        };
        const auto batch_log = worker_options.batch_limit;
        const auto interval_log = worker_options.interval.count();
        const std::string model_log = worker_options.profile.model_id;
        auto worker = std::make_unique<app::MemoryEmbeddingWorker>(
            std::shared_ptr<memory::ScopedMemoryStore>{std::move(*emb_store)},
            std::move(provider), std::move(worker_options));
        auto started = worker->start();
        if (!started) {
            app::startup::reject("OLY_MEMORY_EMBEDDING_URL", started.error().code);
        }
        memory_embedding_worker = std::move(worker);
        memory_embedding_worker_threads = memory_embedding_worker ? 1 : 0;
        OLY_LOG_INFO(app,
                     "memory embedding worker enabled model={} batch={} interval_ms={}",
                     model_log, batch_log, interval_log);
    }
#else
    if (http_embedding_env_any()) {
        app::startup::reject("OLY_MEMORY_EMBEDDING_URL",
                             "is set but this build has no memory embedding worker");
    }
#endif

    // Optional autonomy executor worker (F5++++++). It closes the loop from the
    // persisted director turn ledger through durable pure-text model tasks back into the
    // session timeline and cursor. Without an explicit actor and world it stays off
    // rather than guessing authority.
    std::size_t autonomy_worker_threads = 0;
#if defined(OLY_HAS_AUTONOMY_WORKER)
    std::optional<obs::Histogram> autonomy_tick_histogram_storage;
    std::shared_ptr<std::atomic<obs::Histogram*>> autonomy_tick_histogram_target;
    std::unique_ptr<app::AutonomyWorker> autonomy_worker;
    {
        const char* actor_text = std::getenv("OLY_AUTONOMY_ACTOR");
        const bool any_worker_env =
            actor_text != nullptr || std::getenv("OLY_AUTONOMY_WORLD") != nullptr ||
            std::getenv("OLY_AUTONOMY_INTERVAL_MS") != nullptr ||
            std::getenv("OLY_AUTONOMY_TICKS") != nullptr ||
            std::getenv("OLY_AUTONOMY_SESSIONS") != nullptr ||
            std::getenv("OLY_AUTONOMY_PENDING_LIMIT") != nullptr ||
            std::getenv("OLY_AUTONOMY_MAX_OUTPUT_BYTES") != nullptr ||
            std::getenv("OLY_AUTONOMY_MAX_STEP_ATTEMPTS") != nullptr ||
            std::getenv("OLY_AUTONOMY_RECALL_LIMIT") != nullptr ||
            std::getenv("OLY_AUTONOMY_MEMORY_WRITEBACK") != nullptr ||
            std::getenv("OLY_AUTONOMY_MEMORY_VISIBILITY") != nullptr ||
            std::getenv("OLY_AUTONOMY_RECALL_MODE") != nullptr ||
            std::getenv("OLY_AUTONOMY_RECALL_VECTOR_CONSISTENCY") != nullptr ||
            std::getenv("OLY_AUTONOMY_MEMORY_CONTEXT") != nullptr;
        if (any_worker_env) {
            if (cell_service == nullptr) {
                app::startup::reject("OLY_AUTONOMY_ACTOR", "requires a configured cell service");
            }
            if (std::getenv("OLY_DIRECTOR_DSN") == nullptr) {
                app::startup::reject("OLY_AUTONOMY_ACTOR", "requires OLY_DIRECTOR_DSN");
            }
            if (std::getenv("OLY_TIMELINE_DSN") == nullptr) {
                app::startup::reject("OLY_AUTONOMY_ACTOR", "requires OLY_TIMELINE_DSN");
            }
            if (!cell_service->text_tasks_enabled()) {
                app::startup::reject("OLY_AUTONOMY_ACTOR",
                                     "requires OLY_TEXT_TASK_PROVIDER/MODEL/CONFIG_VERSION");
            }
            if (actor_text == nullptr || *actor_text == '\0') {
                app::startup::reject("OLY_AUTONOMY_ACTOR", "is required");
            }
            const auto actor = PrincipalId::from_string(actor_text);
            if (!actor || actor->is_nil()) {
                app::startup::reject("OLY_AUTONOMY_ACTOR", "must be a non-nil ULID");
            }
            const char* world_text = std::getenv("OLY_AUTONOMY_WORLD");
            if (world_text == nullptr || *world_text == '\0') {
                app::startup::reject("OLY_AUTONOMY_WORLD", "is required");
            }
            const auto world_id = world::WorldId::from_string(world_text);
            if (!world_id || world_id->is_nil()) {
                app::startup::reject("OLY_AUTONOMY_WORLD", "must be a non-nil ULID");
            }
            const auto tenant = cell::TenantId::from_string(cfg.cell.tenant);
            if (!tenant || tenant->is_nil()) {
                app::startup::reject("OLY_CELL_TENANT", "must be a non-nil ULID");
            }
            app::AutonomyWorkerOptions worker_options;
            worker_options.tenant = *tenant;
            worker_options.world = *world_id;
            worker_options.actor = *actor;
            worker_options.interval = std::chrono::milliseconds{
                size_from_env("OLY_AUTONOMY_INTERVAL_MS", 5000, 1, 3600000)};
            worker_options.ticks_per_beat = static_cast<std::uint32_t>(
                size_from_env("OLY_AUTONOMY_TICKS", 4, 1, 16));
            worker_options.sessions_per_tick = static_cast<std::uint32_t>(
                size_from_env("OLY_AUTONOMY_SESSIONS", 8, 1, 64));
            worker_options.pending_limit = static_cast<std::uint32_t>(
                size_from_env("OLY_AUTONOMY_PENDING_LIMIT", 64, 1, 256));
            worker_options.max_output_bytes = static_cast<std::uint32_t>(
                size_from_env("OLY_AUTONOMY_MAX_OUTPUT_BYTES", 2048, 1, 65536));
            worker_options.max_step_attempts = static_cast<std::uint32_t>(
                size_from_env("OLY_AUTONOMY_MAX_STEP_ATTEMPTS", 3, 1, 8));
            worker_options.memory_recall_limit = static_cast<std::uint32_t>(
                size_from_env("OLY_AUTONOMY_RECALL_LIMIT", 4, 0, 8));
            worker_options.memory_writeback = app::startup::bool_or_default(
                "OLY_AUTONOMY_MEMORY_WRITEBACK",
                std::getenv("OLY_AUTONOMY_MEMORY_WRITEBACK"), true);
            const auto enum_env = [](const char* name, const char* def,
                                     std::initializer_list<const char*> allowed) {
                std::string value = def;
                if (const char* raw = std::getenv(name)) {
                    value = raw;
                    bool found = false;
                    for (const char* option : allowed) {
                        if (value == option) { found = true; break; }
                    }
                    if (!found) app::startup::reject(name, "has unsupported value");
                }
                return value;
            };
            const auto visibility_text = enum_env(
                "OLY_AUTONOMY_MEMORY_VISIBILITY", "exact_session",
                {"exact_session", "lineage_chain", "persona_sessions"});
            worker_options.memory_visibility =
                *app::autonomy_memory_visibility_from_name(visibility_text);
            const auto recall_mode_text = enum_env(
                "OLY_AUTONOMY_RECALL_MODE", "lexical", {"lexical", "hybrid", "vector"});
            worker_options.memory_recall_mode =
                *memory::memory_recall_mode_from_name(recall_mode_text);
            const auto vc_text = enum_env(
                "OLY_AUTONOMY_RECALL_VECTOR_CONSISTENCY", "best_effort",
                {"best_effort", "strict"});
            worker_options.memory_vector_consistency =
                *memory::memory_vector_consistency_from_name(vc_text);
            const auto context_text = enum_env(
                "OLY_AUTONOMY_MEMORY_CONTEXT", "ephemeral", {"ephemeral", "pinned_turn"});
            worker_options.memory_context_mode =
                *app::autonomy_memory_context_mode_from_name(context_text);
            worker_options.memory_context_ttl_ms = static_cast<std::int64_t>(
                size_from_env("OLY_AUTONOMY_MEMORY_CONTEXT_TTL_MS", 900000,
                              memory::min_memory_context_ttl_ms,
                              memory::max_memory_context_ttl_ms));
            autonomy_tick_histogram_target =
                std::make_shared<std::atomic<obs::Histogram*>>(nullptr);
            worker_options.on_tick =
                [target = autonomy_tick_histogram_target](std::chrono::microseconds elapsed) {
                    auto* histogram = target->load(std::memory_order_acquire);
                    if (histogram == nullptr) return;
                    const auto micros = elapsed.count();
                    histogram->observe_micros(micros > 0
                                                  ? static_cast<std::uint64_t>(micros)
                                                  : std::uint64_t{0});
                };
            const auto worker_world = worker_options.world;
            const auto worker_interval_ms = worker_options.interval.count();
            const auto worker_ticks = worker_options.ticks_per_beat;
            const auto worker_sessions = worker_options.sessions_per_tick;
            const auto worker_recall = worker_options.memory_recall_limit;
            const auto worker_writeback = worker_options.memory_writeback;
            auto worker = std::make_unique<app::AutonomyWorker>(cell_service,
                                                                std::move(worker_options));
            auto started = worker->start();
            if (!started) {
                app::startup::reject("OLY_AUTONOMY_ACTOR", started.error().code);
            }
            autonomy_worker = std::move(worker);
            autonomy_worker_threads = autonomy_worker ? 1 : 0;
            OLY_LOG_INFO(app,
                         "autonomy worker enabled world={} interval_ms={} ticks={} sessions={} "
                         "recall_limit={} memory_writeback={} visibility={} mode={} "
                         "vector_consistency={} context={}",
                         worker_world.str(), worker_interval_ms, worker_ticks,
                         worker_sessions, worker_recall, worker_writeback,
                         app::autonomy_memory_visibility_name(worker_options.memory_visibility),
                         memory::memory_recall_mode_name(worker_options.memory_recall_mode),
                         memory::memory_vector_consistency_name(
                             worker_options.memory_vector_consistency),
                         app::autonomy_memory_context_mode_name(
                             worker_options.memory_context_mode));
        }
    }
#else
    if (std::getenv("OLY_AUTONOMY_ACTOR") != nullptr ||
        std::getenv("OLY_AUTONOMY_WORLD") != nullptr ||
        std::getenv("OLY_AUTONOMY_INTERVAL_MS") != nullptr ||
        std::getenv("OLY_AUTONOMY_TICKS") != nullptr ||
        std::getenv("OLY_AUTONOMY_SESSIONS") != nullptr ||
        std::getenv("OLY_AUTONOMY_PENDING_LIMIT") != nullptr ||
        std::getenv("OLY_AUTONOMY_MAX_OUTPUT_BYTES") != nullptr ||
        std::getenv("OLY_AUTONOMY_MAX_STEP_ATTEMPTS") != nullptr ||
        std::getenv("OLY_AUTONOMY_RECALL_LIMIT") != nullptr ||
        std::getenv("OLY_AUTONOMY_MEMORY_WRITEBACK") != nullptr ||
        std::getenv("OLY_AUTONOMY_MEMORY_VISIBILITY") != nullptr ||
        std::getenv("OLY_AUTONOMY_RECALL_MODE") != nullptr ||
        std::getenv("OLY_AUTONOMY_RECALL_VECTOR_CONSISTENCY") != nullptr ||
        std::getenv("OLY_AUTONOMY_MEMORY_CONTEXT") != nullptr ||
        std::getenv("OLY_AUTONOMY_MEMORY_CONTEXT_TTL_MS") != nullptr) {
        app::startup::reject("OLY_AUTONOMY_ACTOR",
                             "is set but this build has no autonomy worker");
    }
#endif

    // Readiness assembly: configured convergence workers participate in
    // /v1/health/ready so a stopped lane or a failing sweep is visible as not-ready
    // instead of only in operator logs. Probes read bounded diagnostics snapshots and
    // never block on an in-flight sweep.
#if defined(OLY_HAS_BUDGET_WORKER)
    if (budget_expiry_worker) {
        auto* raw = budget_expiry_worker.get();
        cfg.readiness_probes.push_back(api::ReadinessProbe{
            "budget_expiry_worker", [raw]() -> api::ReadinessProbeResult {
                if (!raw->running()) return {false, "budget.worker_stopped"};
                const auto diagnostics = raw->diagnostics();
                if (diagnostics.degraded()) {
                    return {false, diagnostics.last.scan_failed
                                       ? "budget.expiry_scan_failed"
                                       : "budget.expiry_item_failed"};
                }
                return {};
            }});
    }
#endif
#if defined(OLY_HAS_ENTITLEMENT_WORKER)
    if (entitlement_reconcile_worker) {
        auto* raw = entitlement_reconcile_worker.get();
        cfg.readiness_probes.push_back(api::ReadinessProbe{
            "entitlement_reconcile_worker", [raw]() -> api::ReadinessProbeResult {
                if (!raw->running()) return {false, "entitlement.worker_stopped"};
                const auto diagnostics = raw->diagnostics();
                if (diagnostics.degraded()) return {false, "entitlement.reconcile_failed"};
                return {};
            }});
    }
#endif
#if defined(OLY_HAS_DIRECTOR_MEMORY_WORKER)
    if (director_memory_reconcile_worker) {
        auto* raw = director_memory_reconcile_worker.get();
        cfg.readiness_probes.push_back(api::ReadinessProbe{
            "director_memory_reconcile_worker", [raw]() -> api::ReadinessProbeResult {
                if (!raw->running()) return {false, "director.memory_worker_stopped"};
                const auto diagnostics = raw->diagnostics();
                if (diagnostics.degraded()) {
                    return {false, "director.memory_reconcile_failed"};
                }
                return {};
            }});
    }
#endif
#if defined(OLY_HAS_MEMORY_EMBEDDING_WORKER)
    if (memory_embedding_worker) {
        auto* raw = memory_embedding_worker.get();
        cfg.readiness_probes.push_back(api::ReadinessProbe{
            "memory_embedding_worker", [raw]() -> api::ReadinessProbeResult {
                if (!raw->running()) return {false, "memory.embedding_worker_stopped"};
                if (raw->diagnostics().degraded()) {
                    return {false, "memory.embedding_worker_failed"};
                }
                return {};
            }});
    }
#endif
#if defined(OLY_HAS_AUTONOMY_WORKER)
    if (autonomy_worker) {
        auto* raw = autonomy_worker.get();
        cfg.readiness_probes.push_back(api::ReadinessProbe{
            "autonomy_worker", [raw]() -> api::ReadinessProbeResult {
                if (!raw->running()) return {false, "autonomy.worker_stopped"};
                const auto diagnostics = raw->diagnostics();
                if (diagnostics.degraded()) {
                    return {false, diagnostics.last.scan_failed ? "autonomy.scan_failed"
                                                                 : "autonomy.action_failed"};
                }
                return {};
            }});
    }
#endif

    // CPU offload 池：召回等纯计算在会话 loop 之外执行；池满由调用方
    // 内联回退（有界降级，绝不排队等待）。线程数装配期定容（预算表 compute_pool）。
    // 生产必须注入该池，否则 offload 能力不生效。
    const auto compute_threads = size_from_env("OLY_COMPUTE_THREADS", 2, 1, 64);
    auto compute = exec::ComputePool::create(
        exec::ComputePool::Options{compute_threads, 1024});

    auto srv = oly::api::Server::create(cfg);
    if (!srv.has_value()) {
        std::fprintf(stderr, "server create failed: %s\n", srv.error().message.c_str());
        return 1;
    }
    auto& s = **srv;

    // Convergence worker metrics (GET /v1/metrics): cumulative counters plus a
    // degradation gauge; each observer takes only the worker's short diagnostics lock.
#if defined(OLY_HAS_BUDGET_WORKER)
    if (budget_expiry_worker) {
        auto* raw = budget_expiry_worker.get();
        const auto add = [&](const char* name, const char* help,
                             std::function<std::uint64_t()> observe) {
            if (auto r = s.metrics().add_observed_counter(name, help, observe); !r) {
                OLY_LOG_WARN(app, "metric registration failed name={} code={}", name,
                             r.error().code);
            }
        };
        const auto add_gauge = [&](const char* name, const char* help,
                                   std::function<std::uint64_t()> observe) {
            if (auto r = s.metrics().add_observed_gauge(name, help, observe); !r) {
                OLY_LOG_WARN(app, "metric registration failed name={} code={}", name,
                             r.error().code);
            }
        };
        add("oly_budget_expiry_worker_ticks_total", "Budget expiry sweeps attempted",
            [raw] { return raw->diagnostics().ticks; });
        add("oly_budget_expiry_worker_scanned_total", "Budget lease candidates scanned",
            [raw] { return raw->diagnostics().scanned; });
        add("oly_budget_expiry_worker_expired_total", "Lease reservations expired",
            [raw] { return raw->diagnostics().expired; });
        add("oly_budget_expiry_worker_replayed_total", "Lease expiries replayed idempotently",
            [raw] { return raw->diagnostics().replayed; });
        add("oly_budget_expiry_worker_skipped_total", "Lease candidates skipped",
            [raw] { return raw->diagnostics().skipped; });
        add("oly_budget_expiry_worker_unknown_total", "Lease expiries with unknown commit",
            [raw] { return raw->diagnostics().unknown; });
        add("oly_budget_expiry_worker_failed_total", "Lease expiries rejected or failed",
            [raw] { return raw->diagnostics().failed; });
        add("oly_budget_expiry_worker_scan_failures_total", "Lease sweeps that failed",
            [raw] { return raw->diagnostics().scan_failures; });
        add_gauge("oly_budget_expiry_worker_degraded",
                  "1 when the last budget expiry sweep failed",
                  [raw] { return raw->diagnostics().degraded() ? 1u : 0u; });
        if (auto registered = s.metrics().add_histogram(
                "oly_budget_expiry_worker_tick_duration_seconds",
                "Budget lease expiry sweep duration in seconds",
                obs::kDefaultLatencyBucketsMicros);
            registered) {
            budget_tick_histogram_storage.emplace(*registered);
            if (budget_tick_histogram_target) {
                budget_tick_histogram_target->store(&*budget_tick_histogram_storage,
                                                    std::memory_order_release);
            }
        } else {
            OLY_LOG_WARN(app, "metric registration failed name={} code={}",
                         "oly_budget_expiry_worker_tick_duration_seconds",
                         registered.error().code);
        }
    }
#endif
#if defined(OLY_HAS_ENTITLEMENT_WORKER)
    if (entitlement_reconcile_worker) {
        auto* raw = entitlement_reconcile_worker.get();
        const auto add = [&](const char* name, const char* help,
                             std::function<std::uint64_t()> observe) {
            if (auto r = s.metrics().add_observed_counter(name, help, observe); !r) {
                OLY_LOG_WARN(app, "metric registration failed name={} code={}", name,
                             r.error().code);
            }
        };
        const auto add_gauge = [&](const char* name, const char* help,
                                   std::function<std::uint64_t()> observe) {
            if (auto r = s.metrics().add_observed_gauge(name, help, observe); !r) {
                OLY_LOG_WARN(app, "metric registration failed name={} code={}", name,
                             r.error().code);
            }
        };
        add("oly_entitlement_reconcile_worker_ticks_total", "Reconcile batches attempted",
            [raw] { return raw->diagnostics().ticks; });
        add("oly_entitlement_reconcile_worker_budget_items_total",
            "Budget translations processed", [raw] { return raw->diagnostics().budget_items; });
        add("oly_entitlement_reconcile_worker_role_items_total", "Role translations processed",
            [raw] { return raw->diagnostics().role_items; });
        add("oly_entitlement_reconcile_worker_applied_total", "Translations applied",
            [raw] { return raw->diagnostics().applied; });
        add("oly_entitlement_reconcile_worker_blocked_total", "Translations blocked",
            [raw] { return raw->diagnostics().blocked; });
        add("oly_entitlement_reconcile_worker_unknown_total",
            "Translations with unknown commit", [raw] { return raw->diagnostics().unknown; });
        add("oly_entitlement_reconcile_worker_failed_total", "Reconcile failures",
            [raw] { return raw->diagnostics().failed; });
        add("oly_entitlement_reconcile_worker_truncated_ticks_total",
            "Reconcile batches that hit the batch limit",
            [raw] { return raw->diagnostics().truncated_ticks; });
        add_gauge("oly_entitlement_reconcile_worker_degraded",
                  "1 when the last reconcile batch failed",
                  [raw] { return raw->diagnostics().degraded() ? 1u : 0u; });
        if (auto registered = s.metrics().add_histogram(
                "oly_entitlement_reconcile_worker_tick_duration_seconds",
                "Entitlement reconciliation batch duration in seconds",
                obs::kDefaultLatencyBucketsMicros);
            registered) {
            entitlement_tick_histogram_storage.emplace(*registered);
            if (entitlement_tick_histogram_target) {
                entitlement_tick_histogram_target->store(
                    &*entitlement_tick_histogram_storage, std::memory_order_release);
            }
        } else {
            OLY_LOG_WARN(app, "metric registration failed name={} code={}",
                         "oly_entitlement_reconcile_worker_tick_duration_seconds",
                         registered.error().code);
        }
    }
#endif
#if defined(OLY_HAS_DIRECTOR_MEMORY_WORKER)
    if (director_memory_reconcile_worker) {
        auto* raw = director_memory_reconcile_worker.get();
        const auto add = [&](const char* name, const char* help,
                             std::function<std::uint64_t()> observe) {
            if (auto r = s.metrics().add_observed_counter(name, help, observe); !r) {
                OLY_LOG_WARN(app, "metric registration failed name={} code={}", name,
                             r.error().code);
            }
        };
        const auto add_gauge = [&](const char* name, const char* help,
                                   std::function<std::uint64_t()> observe) {
            if (auto r = s.metrics().add_observed_gauge(name, help, observe); !r) {
                OLY_LOG_WARN(app, "metric registration failed name={} code={}", name,
                             r.error().code);
            }
        };
        add("oly_director_memory_reconcile_worker_ticks_total",
            "Director memory reconcile batches attempted",
            [raw] { return raw->diagnostics().ticks; });
        add("oly_director_memory_reconcile_worker_items_total",
            "Director memory translations processed",
            [raw] { return raw->diagnostics().items; });
        add("oly_director_memory_reconcile_worker_applied_total",
            "Director memory translations applied",
            [raw] { return raw->diagnostics().applied; });
        add("oly_director_memory_reconcile_worker_blocked_total",
            "Director memory translations blocked",
            [raw] { return raw->diagnostics().blocked; });
        add("oly_director_memory_reconcile_worker_unknown_total",
            "Director memory translations with unknown commit",
            [raw] { return raw->diagnostics().unknown; });
        add("oly_director_memory_reconcile_worker_failed_total",
            "Director memory reconcile failures",
            [raw] { return raw->diagnostics().failed; });
        add("oly_director_memory_reconcile_worker_truncated_ticks_total",
            "Director memory reconcile batches that hit the batch limit",
            [raw] { return raw->diagnostics().truncated_ticks; });
        add_gauge("oly_director_memory_reconcile_worker_degraded",
                  "1 when the last director memory reconcile batch failed",
                  [raw] { return raw->diagnostics().degraded() ? 1u : 0u; });
        if (auto registered = s.metrics().add_histogram(
                "oly_director_memory_reconcile_worker_tick_duration_seconds",
                "Director memory reconciliation batch duration in seconds",
                obs::kDefaultLatencyBucketsMicros);
            registered) {
            director_memory_tick_histogram_storage.emplace(*registered);
            if (director_memory_tick_histogram_target) {
                director_memory_tick_histogram_target->store(
                    &*director_memory_tick_histogram_storage,
                    std::memory_order_release);
            }
        } else {
            OLY_LOG_WARN(app, "metric registration failed name={} code={}",
                         "oly_director_memory_reconcile_worker_tick_duration_seconds",
                         registered.error().code);
        }
    }
#endif
#if defined(OLY_HAS_MEMORY_EMBEDDING_WORKER)
    if (memory_embedding_worker) {
        auto* raw = memory_embedding_worker.get();
        const auto add = [&](const char* name, const char* help,
                             std::function<std::uint64_t()> observe) {
            if (auto r = s.metrics().add_observed_counter(name, help, observe); !r) {
                OLY_LOG_WARN(app, "metric registration failed name={} code={}", name,
                             r.error().code);
            }
        };
        const auto add_gauge = [&](const char* name, const char* help,
                                   std::function<std::uint64_t()> observe) {
            if (auto r = s.metrics().add_observed_gauge(name, help, observe); !r) {
                OLY_LOG_WARN(app, "metric registration failed name={} code={}", name,
                             r.error().code);
            }
        };
        add("oly_memory_embedding_worker_ticks_total",
            "Memory embedding worker batches attempted",
            [raw] { return raw->diagnostics().ticks; });
        add("oly_memory_embedding_worker_items_total",
            "Pending memory documents inspected by embedding worker",
            [raw] { return raw->diagnostics().items; });
        add("oly_memory_embedding_worker_embedded_total",
            "New embedding model output vectors recorded in journal",
            [raw] { return raw->diagnostics().embedded; });
        add("oly_memory_embedding_worker_deduplicated_total",
            "Embedding records deduplicated by journal primary key",
            [raw] { return raw->diagnostics().deduplicated; });
        add("oly_memory_embedding_worker_failed_total",
            "Memory embedding worker failed batches",
            [raw] { return raw->diagnostics().failed; });
        add("oly_memory_embedding_worker_provider_failures_total",
            "Embedding provider call failures in background worker",
            [raw] { return raw->diagnostics().provider_failures; });
        add_gauge("oly_memory_embedding_worker_degraded",
                  "1 when the last memory embedding batch failed",
                  [raw] { return raw->diagnostics().degraded() ? 1u : 0u; });
        if (auto registered = s.metrics().add_histogram(
                "oly_memory_embedding_worker_tick_duration_seconds",
                "Memory embedding derivation batch duration in seconds",
                obs::kDefaultLatencyBucketsMicros);
            registered) {
            memory_embedding_tick_histogram_storage.emplace(*registered);
            if (memory_embedding_tick_histogram_target) {
                memory_embedding_tick_histogram_target->store(
                    &*memory_embedding_tick_histogram_storage,
                    std::memory_order_release);
            }
        } else {
            OLY_LOG_WARN(app, "metric registration failed name={} code={}",
                         "oly_memory_embedding_worker_tick_duration_seconds",
                         registered.error().code);
        }
    }
#endif
#if defined(OLY_HAS_AUTONOMY_WORKER)
    if (autonomy_worker) {
        auto* raw = autonomy_worker.get();
        const auto add = [&](const char* name, const char* help,
                             std::function<std::uint64_t()> observe) {
            if (auto r = s.metrics().add_observed_counter(name, help, observe); !r) {
                OLY_LOG_WARN(app, "metric registration failed name={} code={}", name,
                             r.error().code);
            }
        };
        const auto add_gauge = [&](const char* name, const char* help,
                                   std::function<std::uint64_t()> observe) {
            if (auto r = s.metrics().add_observed_gauge(name, help, observe); !r) {
                OLY_LOG_WARN(app, "metric registration failed name={} code={}", name,
                             r.error().code);
            }
        };
        add("oly_autonomy_worker_ticks_total", "Autonomy executor sweeps attempted",
            [raw] { return raw->diagnostics().ticks; });
        add("oly_autonomy_worker_sessions_total", "Active sessions visited",
            [raw] { return raw->diagnostics().sessions_scanned; });
        add("oly_autonomy_worker_beats_total", "Director beats issued",
            [raw] { return raw->diagnostics().beats_issued; });
        add("oly_autonomy_worker_beats_replayed_total", "Director beats replayed",
            [raw] { return raw->diagnostics().beats_replayed; });
        add("oly_autonomy_worker_steps_submitted_total", "Model steps submitted",
            [raw] { return raw->diagnostics().steps_submitted; });
        add("oly_autonomy_worker_steps_with_memory_total",
            "Submitted model steps whose prompt carried recalled memories",
            [raw] { return raw->diagnostics().steps_with_memory; });
        add("oly_autonomy_worker_recall_failures_total",
            "Memory recall reads that failed while a model step continued without them",
            [raw] { return raw->diagnostics().recall_failures; });
        add("oly_autonomy_worker_steps_remembered_total",
            "Committed model step outputs written back as new scoped episode memories",
            [raw] { return raw->diagnostics().steps_remembered; });
        add("oly_autonomy_worker_memory_write_failures_total",
            "Step memory write-backs left pending for retry (step not acknowledged)",
            [raw] { return raw->diagnostics().memory_write_failures; });
        add("oly_autonomy_worker_memory_write_rejections_total",
            "Step memory write-backs deterministically rejected (step still completed)",
            [raw] { return raw->diagnostics().memory_write_rejections; });
        add("oly_autonomy_worker_steps_waiting_total", "Model steps awaiting a receipt",
            [raw] { return raw->diagnostics().steps_waiting; });
        add("oly_autonomy_worker_steps_committed_total", "Model steps committed",
            [raw] { return raw->diagnostics().steps_committed; });
        add("oly_autonomy_worker_steps_retried_total", "Model steps rotated after a failed attempt",
            [raw] { return raw->diagnostics().steps_retried; });
        add("oly_autonomy_worker_steps_failed_total", "Model steps parked as failed",
            [raw] { return raw->diagnostics().steps_failed; });
        add("oly_autonomy_worker_turns_acked_total", "Consumed turns acknowledged",
            [raw] { return raw->diagnostics().turns_acked; });
        add("oly_autonomy_worker_unknown_total", "Autonomy actions with unknown outcome",
            [raw] { return raw->diagnostics().unknown; });
        add("oly_autonomy_worker_failed_total", "Autonomy action failures",
            [raw] { return raw->diagnostics().failed; });
        add("oly_autonomy_worker_scan_failures_total", "Autonomy sweeps that failed to scan",
            [raw] { return raw->diagnostics().scan_failures; });
        add_gauge("oly_autonomy_worker_degraded",
                  "1 when the last autonomy sweep failed",
                  [raw] { return raw->diagnostics().degraded() ? 1u : 0u; });
        if (auto registered = s.metrics().add_histogram(
                "oly_autonomy_worker_tick_duration_seconds",
                "Autonomy executor sweep duration in seconds",
                obs::kDefaultLatencyBucketsMicros);
            registered) {
            autonomy_tick_histogram_storage.emplace(*registered);
            if (autonomy_tick_histogram_target) {
                autonomy_tick_histogram_target->store(&*autonomy_tick_histogram_storage,
                                                      std::memory_order_release);
            }
        } else {
            OLY_LOG_WARN(app, "metric registration failed name={} code={}",
                         "oly_autonomy_worker_tick_duration_seconds",
                         registered.error().code);
        }
    }
#endif

    // 供应商（07 §1）：`OLY_LLM_HOST` 存在 → 真实 HTTP（OpenAI 兼容）；
    // 否则确定性假供应商（开发种子 / 黄金场景同一座驾）。
    // HTTP 适配器只走异步 begin/take：往返在自有 IO 线程，网关 loop 零阻塞（§8）。
    // 明文 HTTP 是有意选择——TLS 由本机 sidecar 终结，见 http_provider.hpp。
    std::unique_ptr<gateway::LLMProvider> provider;
    std::size_t llm_io_threads = 0;
    if (llm_host != nullptr) {
        const auto io_threads = llm_threads;
        gateway::HttpLLMProvider::Config hc;
        hc.host = llm_host;
        hc.io_threads = io_threads;
        if (llm_port != nullptr) hc.port = llm_port;
        if (const char* v = std::getenv("OLY_LLM_TARGET"); v != nullptr && *v != '\0') {
            hc.target = v;
        }
        if (const char* v = std::getenv("OLY_LLM_MODEL"); v != nullptr && *v != '\0') hc.model = v;
        if (const char* v = std::getenv("OLY_LLM_KEY"); v != nullptr) hc.api_key = v;
        auto p = gateway::HttpLLMProvider::create(std::move(hc));
        if (!p.has_value()) {
            std::fprintf(stderr, "llm provider create failed: %s\n", p.error().message.c_str());
            return 1;
        }
        provider = std::move(*p);
        llm_io_threads = io_threads;
    } else if (!options.demo) {
        app::startup::reject("OLY_LLM_HOST",
                             "is required in production mode (FakeProvider is demo-only)");
    } else {
        provider = std::make_unique<gateway::FakeProvider>(
            std::vector<std::string>{"（千鹤抬眼，桂影落在她袖口）…你来了。",
                                     "……庭前的灯，我留着。"});
    }

    // 网关域（07 §1）：模型流量唯一入口，独立 loop 池 + 每 loop 一个 Gateway 实例。
    gateway::Domain::Deps gdeps;
    gdeps.loop_count = gateway_loops;
    gdeps.ledger = cfg.quota_ledger;   // C1：配额册的唯一写侧（预留-结算）
    // M3 商业：订阅授予与 Server 共用同一服务（无订阅 = Bypass，有订阅 = 第二道硬闸）。
    gdeps.grant_meter = s.billing_service();
    gateway::Gateway::Caps gw_caps;
    gw_caps.max_inflight = cfg.gw_max_inflight;
    gw_caps.max_switch = cfg.gw_max_switch;
    gw_caps.lane_depth = cfg.gw_lane_depth;
    gw_caps.breaker.window = cfg.gw_breaker_window;
    gw_caps.breaker.fail_ratio = cfg.gw_breaker_fail_ratio;
    gw_caps.breaker.cooldown_ms = cfg.gw_breaker_cooldown_ms;
    auto domain_r = gateway::Domain::create(*provider, gw_caps, gdeps);
    if (!domain_r.has_value()) {
        std::fprintf(stderr, "gateway domain create failed: %s\n",
                     domain_r.error().message.c_str());
        return 1;
    }
    auto& gw_domain = *domain_r;

    // 决策驱动工厂（02-runtime.md §06）：网关分片与 executor 必须同源——按会话
    // key 选 gateway，再配同一 loop 的 executor；否则 provider 跑在别的 loop 上，
    // "绑定"只是把执行器换了个地址。共享模式在会话激活时按 Persona 成员调用本
    // 工厂；段模式仍由下方引导入口显式挂载。
    auto make_driver = [&gw_domain, &s, compute = compute.get()](
                           const SessionId session_id, const PrincipalId persona)
        -> std::unique_ptr<session::AutonomyDriver> {
        const auto gi = session::SessionRuntime::key(session_id) % gw_domain.shards();
        // 记忆面接线：驱动按 config.memory 读召回；角色挂驱动时运行时会把它在本
        // 会话的历史折成一条 Summary 入册（记忆 = 事实流的确定性派生，不单独持久化）。
        session::DeliberationConfig dcfg;
        dcfg.memory = &s.memory();
        dcfg.skill_catalog = &s.skill_catalog();   // Skills 槽（P17 目录快照）
        dcfg.runtime_source = [&s] { return s.runtime_snapshot(); };   // R19 热调快照
        dcfg.relation_source = [&s] { return s.relation(); };   // 关系路召回（只读快照）
        auto driver = std::make_unique<session::DeliberationDriver>(
            persona, gw_domain.gateway_at(gi),
            std::vector<std::string>{"（千鹤沉默片刻）", "……夜风起了。"}, dcfg);
        driver->bind_gateway_executor(gw_domain.pool().at(gi).get_executor());
        driver->attach_compute_pool(compute);
        // 工具面（P17）：把服务器装配的声明集合挂到驱动上——不挂的话驱动侧
        // `tool_host_ == nullptr`，模型即使写出合法 ```tool 块也永远不会被裁决/执行。
        driver->attach_tool_host(&s.tool_host());
        return driver;
    };
    s.set_autonomy_factory(make_driver);

    SessionId sid{};
    if (options.demo) {
        // Demo bootstrap only: explicit opt-in installs fixed identities, sample world and dev token.
        const auto root_pid = PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FAV").value();
        const auto persona_pid = PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FBW").value();
        {
            domain::Principal r;
            r.id = r.owner = root_pid;
            (void)s.registry().add_principal(r);
            domain::Principal a;
            a.id = persona_pid;
            a.kind = domain::PrincipalKind::Persona;
            a.owner = root_pid;
            (void)s.registry().add_principal(a);
            (void)s.registry().add_persona(persona_pid, root_pid, domain::CardBody{"苍月千鹤", "锚", ""});

        }

        auto& host = s.bootstrap_host();

        // 世界标识（稳定 sid 是"能恢复"的前提）：每次启动都新生成 ULID，等于把上次的
        // 会话变成永远找不到的孤儿——段存储里躺着历史，注册表却没有这个 id。
        // 所以 sid 落到 <root>/world.txt：有则复用，无则生成。换世界才删这个文件。
        bool sid_known = false;
        {
            std::ifstream in(root_dir / "world.txt");
            std::string text;
            if (in && std::getline(in, text) && !text.empty()) {
                if (auto p = SessionId::from_string(text); p.has_value()) {
                    sid = *p;
                    sid_known = true;
                }
            }
        }
        if ((cfg.shared_session_journal || cfg.grouped_session_segments) &&
            (!sid_known || sid.is_nil())) {
            std::error_code ec;
            if (shared_reopen || grouped_reopen || std::filesystem::exists(root_dir / "world.txt", ec) ||
                ec) {
                std::fprintf(stderr, "session journal requires a valid world.txt to reopen\n");
                return 1;
            }
            sid = SessionId::from_bytes(UlidFactory{}.next().bytes());
            // Choose the world ID before writing its genesis. Never replace the ID of a prior journal.
            std::ofstream out(root_dir / "world.txt");
            out << sid.str() << '\n';
            out.close();
            if (!out) {
                std::fprintf(stderr, "cannot write session journal world.txt\n");
                return 1;
            }
            sid_known = true;
        }
        if (!sid_known) sid = SessionId::from_bytes(UlidFactory{}.next().bytes());

        // 注册表是域态唯一源：落 canon/成员必须在恢复**之前**（recover 只回放事实流，
        // 不写注册表里的世界设定）。
        {
            domain::Session sess;
            sess.id = sid;
            sess.owner = root_pid;
            sess.canon = "月下庭院：青石铺地，桂影婆娑。";
            sess.members.push_back(domain::Member{root_pid, domain::SessionRole::Owner, 0});
            sess.members.push_back(domain::Member{persona_pid, domain::SessionRole::Member, 0});
            (void)s.registry().create_session(sess);
        }
        // D0：分片持有权威注册表引用，镜像灌入已移除（镜像 = 第二真相源）。
        // 所有引导写入（主体/角色/会话）完成后发布一版快照——否则快照缺会话，
        // 权限裁决又会退回注册表兜底。冻结由 Server::start() 在引导之后执行。
        s.identity_shard().publish_now();

        // 有历史段 → 恢复（快照 + 补重放）；否则新建。二者只能选一个：对已有段再
        // create 会重复写 session.created，seq 与投影立刻错位。
        const bool resumable = cfg.shared_session_journal
                                   ? shared_reopen
                                   : cfg.grouped_session_segments
                                         ? grouped_reopen
                                         : std::filesystem::exists(cfg.store_root / sid.str());
        auto opened = cfg.grouped_session_segments
                          ? host.open_session(sid, 0)
                          : resumable ? host.recover_session(sid, 0)
                          : cfg.shared_session_journal ? host.open_session(sid, 0)
                                                       : host.create_session(sid, 0);
        if (!opened.has_value()) {
            std::fprintf(stderr, "session open failed (%s): %s / %s\n",
                         resumable ? "resume" : "fresh", opened.error().code.c_str(),
                         opened.error().message.c_str());
            return 1;
        }
        if (!sid_known) {
            std::error_code ec;
            std::filesystem::create_directories(root_dir, ec);
            std::ofstream out(root_dir / "world.txt", std::ios::trunc);
            out << sid.str() << "\n";
        }
        OLY_LOG_INFO(app, "world session={} mode={}", sid.str(),
                     resumable ? "resume" : "fresh");
        s.allow(sid, root_pid);
        s.auth().register_token("dev-root", root_pid);

        // 自治装配（02-runtime.md §06）：段模式在引导期显式挂载；共享模式由
        // Shard 在启动发现/在线建流激活时按 Persona 成员调用上面注入的工厂。
        if (!cfg.shared_session_journal && !cfg.grouped_session_segments) {
            if (!host.attach_autonomy(sid, persona_pid, make_driver(sid, persona_pid))) {
                OLY_LOG_WARN(app, "autonomy attach skipped sid={}", sid.str());
            }
        }
        // 跨节点交接（目标侧）：按源侧身份表重建同构驱动。装配物工厂捕获本节点的
        // gateway/工具宿主/计算池——这些在 Server::create 之后才可用，故装配期注入。
        // 工厂返回 nullptr = 无法重建 → import 显式拒绝，绝不静默接受"会话活着但没人说话"。
        s.set_handoff_rebuilder([sid, make_driver](const domain::PrincipalId persona)
                                    -> std::unique_ptr<session::AutonomyDriver> {
            return make_driver(sid, persona);
        });

    }

    // R19 热调：API 线程只投递编译快照，网关状态仍归各自 loop（单写者域不破）。
    s.set_gateway_config_sink([&gw_domain](auto cfg) {
        gw_domain.publish_compiled(std::move(cfg));
    });
    gw_domain.start();

    const auto actual = s.start();
    if (!actual.has_value()) {
        std::fprintf(stderr, "listen failed: %s\n", actual.error().message.c_str());
        return 1;
    }

    // 线程预算断言（P25/E4）：启动即核对，预算外线程 = 架构回归
    {
        const std::size_t archive_threads = cfg.tier_dir.empty() ? 0 : 1;
        // 复制线：任一角色启用即有 1 条（备份也需要它推进收口）。
        const std::size_t replica_threads =
            (cfg.replica_listen || !cfg.replica_peer_node.empty()) ? 1 : 0;
        // OIDC 授权码换 token 专线：装配了受信任外部 issuer 配置（静态列表或热重载环）时 1 条。
        const std::size_t oidc_io_threads =
            (cfg.external_issuer_ring != nullptr || !cfg.external_issuers.empty()) ? 1 : 0;
        const auto budget = app::ThreadBudget::standard(cfg.session_loops, cfg.api_io_threads,
                                                       gdeps.loop_count, llm_io_threads,
                                                       compute_threads, archive_threads,
                                                       replica_threads,
                                                       cfg.cell.enabled() ? cfg.cell.effective_io_threads() : 0,
                                                       cfg.durable_message_receipts ? 1 : 0,
                                                       0 /* task_storage runs in oly-task-worker */,
                                                       budget_worker_threads,
                                                       entitlement_worker_threads,
                                                       autonomy_worker_threads,
                                                       oidc_io_threads,
                                                       director_memory_worker_threads,
                                                       memory_embedding_worker_threads);
        const auto bad = budget.check(1, cfg.api_io_threads, cfg.session_loops, 1, 1, 1,
                                     gdeps.loop_count, llm_io_threads, compute_threads, 1,
                                     cfg.snapshot_period_ms != 0 ? 1 : 0, archive_threads,
                                     replica_threads,
                                     cfg.cell.enabled() ? cfg.cell.effective_io_threads() : 0,
                                     cfg.durable_message_receipts ? 1 : 0,
                                     0 /* task_storage */,
                                     budget_worker_threads,
                                     entitlement_worker_threads,
                                     autonomy_worker_threads,
                                     oidc_io_threads,
                                     director_memory_worker_threads,
                                     memory_embedding_worker_threads);
        for (const auto& r : budget.rows) {
            OLY_LOG_INFO(app, "budget thread={} n={} note={}", r.name, r.n, r.note);
        }
        if (!bad.empty()) {
            for (const auto& r : bad) {
                OLY_LOG_CRITICAL(app, "budget mismatch thread={} actual={}", r.name, r.n);
            }
        }
    }

    if (!cfg.tier_dir.empty()) {
        OLY_LOG_INFO(app, "tier archive enabled dir={} interval_ms={} batch={}",
                     cfg.tier_dir.string(), cfg.tier_interval_ms, cfg.tier_batch_rows);
    } else {
        OLY_LOG_WARN(app, "tier archive disabled（OLY_TIER_DIR 为空）");
    }
    if (cfg.replica_listen || !cfg.replica_peer_node.empty()) {
        OLY_LOG_INFO(app, "replica enabled peer={} listen={} root={} interval_ms={}",
                     cfg.replica_peer_node.empty() ? std::string{"-"} : cfg.replica_peer_node,
                     static_cast<unsigned>(cfg.replica_listen_port),
                     cfg.replica_root.string(), cfg.replica_interval_ms);
    }
    if (options.demo) {
        OLY_LOG_INFO(app, "app listening addr=127.0.0.1 port={} mode=demo session={} token=dev-root "
                           "receipt_dispatch={} timing={} tick_ms={} coalesce_ms={} session_store={}",
                     static_cast<unsigned>(*actual), sid.str(),
                     !cfg.durable_message_receipts ? "off" : (cfg.receipt_ready_dispatch ? "ready" : "beat"),
                     static_cast<int>(cfg.receipt_timing), cfg.tick_period_ms,
                     cfg.effective_writer_coalesce_ms(),
                     cfg.shared_session_journal ? "shared"
                     : cfg.grouped_session_segments ? "grouped"
                                                    : "segments");
    } else {
        OLY_LOG_INFO(app, "app listening addr=127.0.0.1 port={} mode=production platform_owner={} "
                           "auth=bootstrap-token receipt_dispatch={} timing={} tick_ms={} coalesce_ms={} "
                           "session_store={}",
                     static_cast<unsigned>(*actual), cfg.platform_owner->str(),
                     !cfg.durable_message_receipts ? "off" : (cfg.receipt_ready_dispatch ? "ready" : "beat"),
                     static_cast<int>(cfg.receipt_timing), cfg.tick_period_ms,
                     cfg.effective_writer_coalesce_ms(),
                     cfg.shared_session_journal ? "shared"
                     : cfg.grouped_session_segments ? "grouped"
                                                    : "segments");
    }

    std::signal(SIGINT, on_stop_signal);
    std::signal(SIGTERM, on_stop_signal);
#if defined(SIGBREAK)
    // Windows console CTRL_BREAK (sent by oly-supervisor to this process group).
    std::signal(SIGBREAK, on_stop_signal);
#endif
    for (;;) {
        if (g_stop_requested.load(std::memory_order_relaxed)) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    // 优雅停机序（与 Server::stop 的内部顺序对齐）：
    //   ① 先停接入面（不再进新请求）→ ② 会话/写者收尾（在途批落盘、停机快照、
    //   记忆册落盘）→ ③ 再停网关与计算池。网关在会话之后停：它还可能有在途往返，
    //   而会话收尾不依赖网关完成。
    OLY_LOG_INFO(app, "app stop requested -> graceful shutdown");
#if defined(OLY_HAS_BUDGET_WORKER)
    if (budget_expiry_worker) budget_expiry_worker->stop();
#endif
#if defined(OLY_HAS_ENTITLEMENT_WORKER)
    if (entitlement_reconcile_worker) entitlement_reconcile_worker->stop();
#endif
#if defined(OLY_HAS_DIRECTOR_MEMORY_WORKER)
    if (director_memory_reconcile_worker) director_memory_reconcile_worker->stop();
#endif
#if defined(OLY_HAS_MEMORY_EMBEDDING_WORKER)
    if (memory_embedding_worker) memory_embedding_worker->stop();
#endif
#if defined(OLY_HAS_AUTONOMY_WORKER)
    if (autonomy_worker) autonomy_worker->stop();
#endif
    s.stop();
    gw_domain.stop();
    compute->shutdown();
    OLY_LOG_INFO(app, "app stopped");
    return 0;
}

int main(const int argc, char** argv) {
    try {
        return run_server(argc, argv);
    } catch (const std::invalid_argument& error) {
        std::fprintf(stderr, "startup configuration rejected: %s\n", error.what());
        return 2;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "startup failed: %s\n", error.what());
        return 1;
    } catch (...) {
        std::fputs("startup failed: unknown exception\n", stderr);
        return 1;
    }
}
