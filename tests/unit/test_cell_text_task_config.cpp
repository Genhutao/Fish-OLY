#include <oly/app/cell_text_task_config.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>

namespace {

namespace text_task = oly::app::cell_text_task;
using Env = std::map<std::string, std::string, std::less<>>;

struct Lookup {
    const Env& values;
    std::optional<std::string_view> operator()(const std::string_view name) const {
        const auto it = values.find(name);
        if (it == values.end()) return std::nullopt;
        return std::string_view{it->second};
    }
};

constexpr std::int64_t kRetentionDay = 24ll * 60 * 60 * 1000;

Env enabled_env() {
    return {
        {"OLY_TEXT_TASK_PROVIDER", "openai-http-text"},
        {"OLY_TEXT_TASK_MODEL", "gpt-4o-mini"},
        {"OLY_TEXT_TASK_CONFIG_VERSION", "cfg-v1"},
    };
}

oly::Result<text_task::Config> parse(const Env& env,
                                     const std::int64_t retention_ms = 7 * kRetentionDay) {
    return text_task::parse_config(Lookup{env}, retention_ms);
}

}  // namespace

TEST_CASE("cell text task config is disabled unless the complete supplier group is set",
          "[unit][app][cell_text_task]") {
    const Env empty;
    auto config = parse(empty);
    REQUIRE(config.has_value());
    CHECK_FALSE(config->enabled);
    CHECK(config->provider.empty());
    CHECK(config->model.empty());
    CHECK(config->config_version.empty());
    CHECK(config->max_output_bytes == text_task::default_max_output_bytes);
    CHECK_FALSE(config->partition.has_value());

    auto env = enabled_env();
    env["OLY_TEXT_TASK_MAX_OUTPUT_BYTES"] = "1024";
    env["OLY_TEXT_TASK_PARTITION"] = "7";
    config = parse(env);
    REQUIRE(config.has_value());
    CHECK(config->enabled);
    CHECK(config->provider == "openai-http-text");
    CHECK(config->model == "gpt-4o-mini");
    CHECK(config->config_version == "cfg-v1");
    CHECK(config->max_output_bytes == 1024u);
    REQUIRE(config->partition.has_value());
    CHECK(config->partition->value == 7u);

    // The output ceiling defaults to the full protocol bound and partition may be omitted.
    config = parse(enabled_env());
    REQUIRE(config.has_value());
    CHECK(config->max_output_bytes == 65536u);
    CHECK_FALSE(config->partition.has_value());
}

TEST_CASE("cell text task config rejects partial or invalid supplier groups",
          "[unit][app][cell_text_task]") {
    for (const auto* missing : {"OLY_TEXT_TASK_PROVIDER", "OLY_TEXT_TASK_MODEL",
                                "OLY_TEXT_TASK_CONFIG_VERSION"}) {
        auto env = enabled_env();
        env.erase(missing);
        auto result = parse(env);
        REQUIRE_FALSE(result.has_value());
        CHECK(result.error().code == "cell_text_task.incomplete");
        env = enabled_env();
        env[missing] = "";
        result = parse(env);
        REQUIRE_FALSE(result.has_value());
        CHECK(result.error().code == "cell_text_task.incomplete");
    }

    // Optional keys without the core supplier identity are never silently ignored.
    for (const auto* key : {"OLY_TEXT_TASK_MAX_OUTPUT_BYTES", "OLY_TEXT_TASK_PARTITION"}) {
        Env env{{key, "0"}};
        auto result = parse(env);
        REQUIRE_FALSE(result.has_value());
        CHECK(result.error().code == "cell_text_task.incomplete");
    }

    for (const auto* key : {"OLY_TEXT_TASK_PROVIDER", "OLY_TEXT_TASK_MODEL",
                            "OLY_TEXT_TASK_CONFIG_VERSION"}) {
        for (const auto* bad : {"has space", "slash/value", "unicode\xc3\xa9"}) {
            auto env = enabled_env();
            env[key] = bad;
            auto result = parse(env);
            REQUIRE_FALSE(result.has_value());
            CHECK(result.error().code == "cell_text_task.name_invalid");
        }
        auto env = enabled_env();
        env[key] = std::string(129, 'x');
        auto result = parse(env);
        REQUIRE_FALSE(result.has_value());
        CHECK(result.error().code == "cell_text_task.name_invalid");
        env[key] = std::string(128, 'x');
        REQUIRE(parse(env).has_value());
    }
}

TEST_CASE("cell text task config enforces bounded output, partition and retention",
          "[unit][app][cell_text_task]") {
    {
        auto env = enabled_env();
        env["OLY_TEXT_TASK_MAX_OUTPUT_BYTES"] = "1";
        REQUIRE(parse(env)->max_output_bytes == 1u);
        env["OLY_TEXT_TASK_MAX_OUTPUT_BYTES"] = "65536";
        REQUIRE(parse(env)->max_output_bytes == 65536u);
        for (const auto* bad : {"", "0", "65537", "-1", "+1", "1x", " 1", "1 "}) {
            env["OLY_TEXT_TASK_MAX_OUTPUT_BYTES"] = bad;
            auto result = parse(env);
            REQUIRE_FALSE(result.has_value());
            CHECK(result.error().code == "cell_text_task.max_output_bytes");
        }
    }
    {
        auto env = enabled_env();
        env["OLY_TEXT_TASK_PARTITION"] = "0";
        REQUIRE(parse(env)->partition->value == 0u);
        env["OLY_TEXT_TASK_PARTITION"] = "65535";
        REQUIRE(parse(env)->partition->value == 65535u);
        for (const auto* bad : {"", "65536", "-1", "+1", "7x", " 7"}) {
            env["OLY_TEXT_TASK_PARTITION"] = bad;
            auto result = parse(env);
            REQUIRE_FALSE(result.has_value());
            CHECK(result.error().code == "cell_text_task.partition");
        }
    }
    {
        REQUIRE(parse(enabled_env(), 30 * kRetentionDay).has_value());
        for (const std::int64_t bad : {std::int64_t{0}, std::int64_t{-1},
                                       30 * kRetentionDay + 1}) {
            auto result = parse(enabled_env(), bad);
            REQUIRE_FALSE(result.has_value());
            CHECK(result.error().code == "cell_text_task.retention");
        }
        // Disabled text tasks keep the longer legacy retention range valid.
        auto result = parse(Env{}, 365 * kRetentionDay);
        REQUIRE(result.has_value());
        CHECK_FALSE(result->enabled);
    }
}
