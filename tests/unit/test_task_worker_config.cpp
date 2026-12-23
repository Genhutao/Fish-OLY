#include <oly/app/task_worker_config.hpp>
#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <initializer_list>
#include <limits>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

namespace tw = oly::app::task_worker;
using Env = std::map<std::string, std::string, std::less<>>;

struct Lookup {
    const Env& values;
    std::optional<std::string_view> operator()(const std::string_view name) const {
        const auto it = values.find(name);
        if (it == values.end()) return std::nullopt;
        return std::string_view{it->second};
    }
};

Env base_env() {
    return {
        {"OLY_CELL_DSN", "postgresql://user:secret@localhost/oly"},
        {"OLY_CELL_PARTITION", "7"},
        {"OLY_CELL_OWNER_EPOCH", "3"},
        {"OLY_TEXT_TASK_PROVIDER", "openai-http-text"},
        {"OLY_TEXT_TASK_MODEL", "gpt-4o-mini"},
        {"OLY_TEXT_TASK_CONFIG_VERSION", "cfg-v1"},
        {"OLY_LLM_HOST", "127.0.0.1"},
    };
}

tw::Config parse(const Env& env) { return tw::parse_config(Lookup{env}); }

void reject_values(const char* const name,
                   const std::initializer_list<const char*> values) {
    for (const char* const value : values) {
        auto env = base_env();
        env[name] = value;
        INFO(name << "=" << value);
        REQUIRE_THROWS_AS(parse(env), tw::ConfigError);
    }
}

} // namespace

TEST_CASE("task worker configuration defaults are strict and production-safe",
          "[unit][app][task_worker]") {
    const auto config = parse(base_env());
    REQUIRE(config.cell_dsn == "postgresql://user:secret@localhost/oly");
    REQUIRE(config.cell_partition == std::uint32_t{7});
    REQUIRE(config.cell_owner_epoch == std::int64_t{3});
    REQUIRE(config.text_task_provider == "openai-http-text");
    REQUIRE(config.text_task_model == "gpt-4o-mini");
    REQUIRE(config.text_task_config_version == "cfg-v1");
    REQUIRE(config.llm_host == "127.0.0.1");
    REQUIRE(config.llm_port == std::uint16_t{8080});
    REQUIRE(config.llm_target == "/v1/chat/completions");
    REQUIRE(config.llm_model == "gpt-4o-mini");
    REQUIRE_FALSE(config.llm_key.has_value());
    REQUIRE(config.llm_io_threads == std::size_t{1});
    REQUIRE(config.max_in_flight == std::uint32_t{4});
    REQUIRE(config.pump_interval_ms == std::uint32_t{10});
    REQUIRE(config.require_install_candidates);
    REQUIRE(config.require_successor_recovery);
    REQUIRE(config.expire_due_commands);
    REQUIRE(config.receipt_retention_ms == std::int64_t{7ll * 24 * 60 * 60 * 1000});
    REQUIRE(config.expiry_interval_ms == std::uint32_t{1000});
    REQUIRE(config.max_expiries_per_pump == std::uint32_t{8});
    REQUIRE_FALSE(config.ops_enabled());
    REQUIRE_FALSE(config.ops_port.has_value());
    REQUIRE(config.ops_host == "127.0.0.1");
    REQUIRE_FALSE(config.ops_plaintext_allowed);
}

TEST_CASE("task worker configuration rejects missing or empty required keys",
          "[unit][app][task_worker]") {
    for (const char* const name : {"OLY_CELL_DSN", "OLY_CELL_PARTITION",
                                   "OLY_CELL_OWNER_EPOCH", "OLY_TEXT_TASK_PROVIDER",
                                   "OLY_TEXT_TASK_MODEL", "OLY_TEXT_TASK_CONFIG_VERSION",
                                   "OLY_LLM_HOST"}) {
        auto env = base_env();
        env.erase(name);
        INFO(name << " missing");
        REQUIRE_THROWS_AS(parse(env), tw::ConfigError);
        env[name] = "";
        INFO(name << " empty");
        REQUIRE_THROWS_AS(parse(env), tw::ConfigError);
    }
    auto env = base_env();
    env.erase("OLY_CELL_DSN");
    try {
        (void)parse(env);
        FAIL("missing DSN must fail");
    } catch (const tw::ConfigError& error) {
        REQUIRE(error.code() == "task_worker.cell_dsn");
    }
}

TEST_CASE("task worker configuration enforces partition, epoch, and optional bounds",
          "[unit][app][task_worker]") {
    {
        auto env = base_env();
        env["OLY_CELL_PARTITION"] = "0";
        REQUIRE(parse(env).cell_partition == std::uint32_t{0});
        env["OLY_CELL_PARTITION"] = "65535";
        REQUIRE(parse(env).cell_partition == std::uint32_t{65535});
    }
    reject_values("OLY_CELL_PARTITION",
                  {"", "-1", "65536", "+1", "1x", " 1", "1 ", "4294967296"});

    {
        auto env = base_env();
        env["OLY_CELL_OWNER_EPOCH"] = "1";
        REQUIRE(parse(env).cell_owner_epoch == std::int64_t{1});
        env["OLY_CELL_OWNER_EPOCH"] = std::to_string(std::numeric_limits<std::int64_t>::max());
        REQUIRE(parse(env).cell_owner_epoch == std::numeric_limits<std::int64_t>::max());
    }
    reject_values("OLY_CELL_OWNER_EPOCH",
                  {"", "0", "-1", "+1", "9223372036854775808", " 1", "1x"});

    reject_values("OLY_LLM_PORT", {"", "0", "65536", "-1", "80x"});
    reject_values("OLY_LLM_TARGET", {""});
    reject_values("OLY_LLM_MODEL", {""});
    reject_values("OLY_LLM_KEY", {""});
    reject_values("OLY_LLM_IO_THREADS", {"", "0", "9", "-1", "2x"});
    reject_values("OLY_TASK_MAX_IN_FLIGHT", {"", "0", "33", "-1"});
    reject_values("OLY_TASK_PUMP_INTERVAL_MS", {"", "0", "60001", "-1"});
    reject_values("OLY_CELL_RECEIPT_RETENTION_MS", {"", "0", "31536000001", "-1"});
    reject_values("OLY_TASK_EXPIRY_INTERVAL_MS", {"", "0", "3600001", "-1"});
    reject_values("OLY_TASK_MAX_EXPIRIES_PER_PUMP", {"", "0", "65", "-1"});
}

TEST_CASE("task worker configuration accepts documented optional extremes",
          "[unit][app][task_worker]") {
    auto env = base_env();
    env["OLY_LLM_PORT"] = "1";
    env["OLY_LLM_TARGET"] = "/custom";
    env["OLY_LLM_MODEL"] = "other-model";
    env["OLY_LLM_KEY"] = "sk-test-key";
    env["OLY_LLM_IO_THREADS"] = "1";
    env["OLY_TASK_MAX_IN_FLIGHT"] = "1";
    env["OLY_TASK_PUMP_INTERVAL_MS"] = "1";
    env["OLY_CELL_RECEIPT_RETENTION_MS"] = "1";
    env["OLY_TASK_EXPIRY_INTERVAL_MS"] = "1";
    env["OLY_TASK_MAX_EXPIRIES_PER_PUMP"] = "1";
    const auto low = parse(env);
    REQUIRE(low.llm_port == std::uint16_t{1});
    REQUIRE(low.llm_target == "/custom");
    REQUIRE(low.llm_model == "other-model");
    REQUIRE(low.llm_key.has_value());
    REQUIRE(*low.llm_key == "sk-test-key");
    REQUIRE(low.llm_io_threads == std::size_t{1});
    REQUIRE(low.max_in_flight == std::uint32_t{1});
    REQUIRE(low.pump_interval_ms == std::uint32_t{1});
    REQUIRE(low.receipt_retention_ms == std::int64_t{1});
    REQUIRE(low.expiry_interval_ms == std::uint32_t{1});
    REQUIRE(low.max_expiries_per_pump == std::uint32_t{1});

    env["OLY_LLM_PORT"] = "65535";
    env["OLY_LLM_IO_THREADS"] = "8";
    env["OLY_TASK_MAX_IN_FLIGHT"] = "32";
    env["OLY_TASK_PUMP_INTERVAL_MS"] = "60000";
    env["OLY_CELL_RECEIPT_RETENTION_MS"] = "31536000000";
    env["OLY_TASK_EXPIRY_INTERVAL_MS"] = "3600000";
    env["OLY_TASK_MAX_EXPIRIES_PER_PUMP"] = "64";
    env["OLY_TASK_REQUIRE_INSTALL_CANDIDATES"] = "0";
    env["OLY_TASK_REQUIRE_SUCCESSOR_RECOVERY"] = "0";
    env["OLY_TASK_EXPIRE_DUE_COMMANDS"] = "0";
    const auto high = parse(env);
    REQUIRE(high.llm_port == std::uint16_t{65535});
    REQUIRE(high.llm_io_threads == std::size_t{8});
    REQUIRE(high.max_in_flight == std::uint32_t{32});
    REQUIRE(high.pump_interval_ms == std::uint32_t{60000});
    REQUIRE(high.receipt_retention_ms == std::int64_t{31536000000ll});
    REQUIRE(high.expiry_interval_ms == std::uint32_t{3600000});
    REQUIRE(high.max_expiries_per_pump == std::uint32_t{64});
    REQUIRE_FALSE(high.require_install_candidates);
    REQUIRE_FALSE(high.require_successor_recovery);
    REQUIRE_FALSE(high.expire_due_commands);
}

TEST_CASE("task worker configuration binds text task names to codec bounds",
          "[unit][app][task_worker]") {
    for (const char* const name : {"OLY_TEXT_TASK_PROVIDER", "OLY_TEXT_TASK_MODEL",
                                   "OLY_TEXT_TASK_CONFIG_VERSION"}) {
        auto env = base_env();
        env[name] = std::string(128, 'a');
        REQUIRE_NOTHROW(parse(env));
        env[name] = std::string(129, 'a');
        INFO(name << " length");
        REQUIRE_THROWS_AS(parse(env), tw::ConfigError);
        for (const char* const bad : {"has space", "bad\tname", "bad\nname",
                                      "\x7f", "\xc3\xa9"}) {
            auto bad_env = base_env();
            bad_env[name] = bad;
            INFO(name << " invalid char");
            REQUIRE_THROWS_AS(parse(bad_env), tw::ConfigError);
        }
        auto nul_env = base_env();
        nul_env[name] = std::string{"a\0b", 3};
        REQUIRE_THROWS_AS(parse(nul_env), tw::ConfigError);
    }
}

TEST_CASE("task worker configuration booleans accept only strict zero or one",
          "[unit][app][task_worker]") {
    for (const char* const name : {"OLY_TASK_REQUIRE_INSTALL_CANDIDATES",
                                   "OLY_TASK_REQUIRE_SUCCESSOR_RECOVERY",
                                   "OLY_TASK_EXPIRE_DUE_COMMANDS"}) {
        for (const char* const bad : {"", "true", "false", "yes", "no", "01", "2", " 1",
                                      "1 ", "-1"}) {
            auto env = base_env();
            env[name] = bad;
            INFO(name << "=" << bad);
            REQUIRE_THROWS_AS(parse(env), tw::ConfigError);
        }
    }
    auto env = base_env();
    env["OLY_TASK_REQUIRE_INSTALL_CANDIDATES"] = "1";
    env["OLY_TASK_REQUIRE_SUCCESSOR_RECOVERY"] = "1";
    env["OLY_TASK_EXPIRE_DUE_COMMANDS"] = "1";
    const auto on = parse(env);
    REQUIRE(on.require_install_candidates);
    REQUIRE(on.require_successor_recovery);
    REQUIRE(on.expire_due_commands);
}

TEST_CASE("task worker configuration diagnostics never echo secrets",
          "[unit][app][task_worker]") {
    auto env = base_env();
    env["OLY_CELL_DSN"] = "postgresql://user:supersecret@db/oly?sslmode=require";
    env["OLY_LLM_KEY"] = "sk-supersecret";
    env["OLY_CELL_PARTITION"] = "65536";
    try {
        (void)parse(env);
        FAIL("invalid partition must fail");
    } catch (const tw::ConfigError& error) {
        const std::string_view message{error.what()};
        REQUIRE(message == "Invalid task worker configuration.");
        REQUIRE(message.find("supersecret") == std::string_view::npos);
        REQUIRE(error.code() == "task_worker.cell_partition");
        REQUIRE(error.code().find("supersecret") == std::string_view::npos);
        REQUIRE(error.code().find("postgresql") == std::string_view::npos);
    }
}

TEST_CASE("task worker spool group is optional but strictly validated as a whole",
          "[unit][app][task_worker]") {
    auto env = base_env();
    const auto plain = parse(env);
    REQUIRE_FALSE(plain.spool_enabled());
    REQUIRE_FALSE(plain.store_namespace.has_value());
    REQUIRE_FALSE(plain.handoff_id.has_value());

    env["OLY_TASK_SPOOL_DIR"] = "C:/preprovisioned/oly-spool";
    const std::string test_namespace(64, 'a');
    env["OLY_TASK_STORE_NAMESPACE"] = test_namespace;
    env["OLY_TASK_HANDOFF_ID"] = "00000000000000000000000001";
    const auto grouped = parse(env);
    REQUIRE(grouped.spool_enabled());
    REQUIRE(grouped.spool_directory == std::filesystem::path("C:/preprovisioned/oly-spool"));
    REQUIRE(grouped.store_namespace.has_value());
    REQUIRE(grouped.store_namespace->str() == test_namespace);
    REQUIRE(grouped.handoff_id.has_value());
    REQUIRE(grouped.handoff_id->str() ==
            oly::CommandId::from_string("00000000000000000000000001")->str());

    auto uppercase_env = env;
    uppercase_env["OLY_TASK_STORE_NAMESPACE"] = std::string(63, 'A') + "F";
    REQUIRE(parse(uppercase_env).store_namespace->str() == std::string(63, 'a') + "f");

    {
        auto only_dir = base_env();
        only_dir["OLY_TASK_SPOOL_DIR"] = "C:/spool";
        REQUIRE_THROWS_AS(parse(only_dir), tw::ConfigError);
    }
    {
        auto only_namespace = base_env();
        only_namespace["OLY_TASK_STORE_NAMESPACE"] = std::string(64, 'a');
        REQUIRE_THROWS_AS(parse(only_namespace), tw::ConfigError);
    }
    {
        auto only_handoff = base_env();
        only_handoff["OLY_TASK_HANDOFF_ID"] = "00000000000000000000000001";
        REQUIRE_THROWS_AS(parse(only_handoff), tw::ConfigError);
    }
    for (const auto& dir : {std::string{}, std::string{"a\0b", 3}}) {
        auto bad = env;
        bad["OLY_TASK_SPOOL_DIR"] = dir;
        REQUIRE_THROWS_AS(parse(bad), tw::ConfigError);
    }
    const std::vector<std::string> bad_namespaces{
        "", std::string(63, 'a'), std::string(64, '0'),
        std::string(64, 'a') + "b", std::string(63, 'a') + "g"};
    for (const auto& bad : bad_namespaces) {
        auto bad_env = env;
        bad_env["OLY_TASK_STORE_NAMESPACE"] = bad;
        INFO("namespace length=" << bad.size());
        REQUIRE_THROWS_AS(parse(bad_env), tw::ConfigError);
    }
    const std::vector<std::string> bad_handoffs{
        "", "bad", "0000000000000000000000000", "000000000000000000000000000",
        std::string(26, '0')};
    for (const auto& bad : bad_handoffs) {
        auto bad_env = env;
        bad_env["OLY_TASK_HANDOFF_ID"] = bad;
        INFO("handoff length=" << bad.size());
        REQUIRE_THROWS_AS(parse(bad_env), tw::ConfigError);
    }
}

TEST_CASE("task worker operations listener configuration is strict and loopback-safe",
          "[unit][app][task_worker]") {
    {
        auto env = base_env();
        env["OLY_TASK_OPS_PORT"] = "9101";
        const auto config = parse(env);
        REQUIRE(config.ops_enabled());
        REQUIRE(config.ops_port == std::uint16_t{9101});
        REQUIRE(config.ops_host == "127.0.0.1");
        REQUIRE_FALSE(config.ops_plaintext_allowed);
    }
    {
        auto env = base_env();
        env["OLY_TASK_OPS_PORT"] = "1";
        env["OLY_TASK_OPS_HOST"] = "::1";
        const auto config = parse(env);
        REQUIRE(config.ops_host == "::1");
    }
    {
        auto env = base_env();
        env["OLY_TASK_OPS_PORT"] = "9101";
        env["OLY_TASK_OPS_HOST"] = "0.0.0.0";
        try {
            (void)parse(env);
            FAIL("non-loopback bind must require explicit plaintext opt-in");
        } catch (const tw::ConfigError& error) {
            REQUIRE(error.code() == "task_worker.ops_plaintext_denied");
        }
        env["OLY_TASK_OPS_PLAINTEXT_ALLOWED"] = "1";
        const auto allowed = parse(env);
        REQUIRE(allowed.ops_plaintext_allowed);
        REQUIRE(allowed.ops_host == "0.0.0.0");
        env["OLY_TASK_OPS_PLAINTEXT_ALLOWED"] = "0";
        REQUIRE_THROWS_AS(parse(env), tw::ConfigError);
        env["OLY_TASK_OPS_PLAINTEXT_ALLOWED"] = "yes";
        REQUIRE_THROWS_AS(parse(env), tw::ConfigError);
    }
    for (const char* const key : {"OLY_TASK_OPS_HOST", "OLY_TASK_OPS_PLAINTEXT_ALLOWED"}) {
        auto env = base_env();
        env[key] = key == std::string_view{"OLY_TASK_OPS_HOST"} ? "127.0.0.1" : "0";
        try {
            (void)parse(env);
            FAIL("ops group without port must fail");
        } catch (const tw::ConfigError& error) {
            REQUIRE(error.code() == "task_worker.ops_incomplete");
        }
    }
    for (const char* const bad_port : {"", "0", "65536", "-1", "+1", "1x", " 1"}) {
        auto env = base_env();
        env["OLY_TASK_OPS_PORT"] = bad_port;
        INFO(bad_port);
        REQUIRE_THROWS_AS(parse(env), tw::ConfigError);
    }
    for (const char* const bad_host :
         {"", "localhost", "127.0.0.1 ", "0.0.0.0/0", "[::1]", "127.0.0.1:9", "fe80::1%lo"}) {
        auto env = base_env();
        env["OLY_TASK_OPS_PORT"] = "9101";
        env["OLY_TASK_OPS_PLAINTEXT_ALLOWED"] = "1";
        env["OLY_TASK_OPS_HOST"] = bad_host;
        INFO(bad_host);
        REQUIRE_THROWS_AS(parse(env), tw::ConfigError);
    }
}

TEST_CASE("task worker arguments accept only --help or no arguments",
          "[unit][app][task_worker]") {
    const std::span<const std::string_view> none{};
    REQUIRE_FALSE(tw::parse_arguments(none).help);
    const std::array<std::string_view, 1> help{"--help"};
    REQUIRE(tw::parse_arguments(help).help);
    const auto reject_args = [](const std::span<const std::string_view> args) {
        REQUIRE_THROWS_AS(tw::parse_arguments(args), tw::ConfigError);
    };
    const std::array<std::string_view, 1> short_help{"-h"};
    const std::array<std::string_view, 1> empty_arg{""};
    const std::array<std::string_view, 1> assignment{"--help=1"};
    const std::array<std::string_view, 1> positional{"8080"};
    const std::array<std::string_view, 2> extra{"--help", "extra"};
    const std::array<std::string_view, 2> repeated{"--help", "--help"};
    reject_args(short_help);
    reject_args(empty_arg);
    reject_args(assignment);
    reject_args(positional);
    reject_args(extra);
    reject_args(repeated);
}
