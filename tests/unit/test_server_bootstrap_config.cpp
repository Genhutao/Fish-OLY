#include <oly/app/server_bootstrap_config.hpp>

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>

namespace {

namespace bootstrap = oly::app::server_bootstrap;
using Env = std::map<std::string, std::string, std::less<>>;

struct Lookup {
    const Env& values;
    std::optional<std::string_view> operator()(const std::string_view name) const {
        const auto it = values.find(name);
        if (it == values.end()) return std::nullopt;
        return std::string_view{it->second};
    }
};

}  // namespace

TEST_CASE("production bootstrap requires a non-nil platform owner ULID",
          "[unit][app][server_bootstrap]") {
    const Env empty;
    auto missing = bootstrap::parse_platform_owner(Lookup{empty});
    REQUIRE_FALSE(missing.has_value());
    CHECK(missing.error().code == "server_bootstrap.platform_owner_missing");

    for (const auto* bad : {"", "not-a-ulid", "01ARZ3NDEKTSV4RRFFQ69G5FA",
                            "01ARZ3NDEKTSV4RRFFQ69G5FAVV", "00000000000000000000000000"}) {
        Env env{{"OLY_PLATFORM_OWNER", bad}};
        auto result = bootstrap::parse_platform_owner(Lookup{env});
        REQUIRE_FALSE(result.has_value());
        CHECK(result.error().code == "server_bootstrap.platform_owner_invalid");
    }

    Env valid{{"OLY_PLATFORM_OWNER", "01ARZ3NDEKTSV4RRFFQ69G5FAV"}};
    auto owner = bootstrap::parse_platform_owner(Lookup{valid});
    REQUIRE(owner.has_value());
    CHECK(owner->str() == "01ARZ3NDEKTSV4RRFFQ69G5FAV");
}

TEST_CASE("bootstrap token validation enforces bounded visible ASCII",
          "[unit][app][server_bootstrap]") {
    const std::string minimum(31, 'a');
    const std::string valid(32, 'a');
    const std::string maximum(256, 'b');
    const std::string over(257, 'c');

    for (const auto& bad : {minimum, over, std::string{}, std::string(32, 'a') + "\n\n",
                            std::string(32, 'a') + " ", " " + std::string(32, 'a'),
                            std::string(32, 'a') + "\t", std::string(31, 'a') + "\r"}) {
        INFO(bad.size());
        const auto result = bootstrap::validate_bootstrap_token(bad);
        REQUIRE_FALSE(result.has_value());
        CHECK(result.error().code == "server_bootstrap.bootstrap_token_invalid");
    }
    for (const auto* bad_utf8 : {"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\xc3\xa9",
                                 "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\x01",
                                 "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\x7f"}) {
        const auto result = bootstrap::validate_bootstrap_token(bad_utf8);
        REQUIRE_FALSE(result.has_value());
        CHECK(result.error().code == "server_bootstrap.bootstrap_token_invalid");
    }

    auto exact = bootstrap::validate_bootstrap_token(valid);
    REQUIRE(exact.has_value());
    CHECK(*exact == valid);
    auto crlf = bootstrap::validate_bootstrap_token(valid + "\r\n");
    REQUIRE(crlf.has_value());
    CHECK(*crlf == valid);
    auto lf = bootstrap::validate_bootstrap_token(valid + "\n");
    REQUIRE(lf.has_value());
    CHECK(*lf == valid);
    auto longest = bootstrap::validate_bootstrap_token(maximum);
    REQUIRE(longest.has_value());
    CHECK(*longest == maximum);

    const auto missing = bootstrap::load_bootstrap_token_file({});
    REQUIRE_FALSE(missing.has_value());
    CHECK(missing.error().code == "server_bootstrap.bootstrap_token_file_missing");

    const auto unreadable = bootstrap::load_bootstrap_token_file(
        std::filesystem::temp_directory_path() /
        "oly-server-bootstrap-config-missing-file");
    REQUIRE_FALSE(unreadable.has_value());
    CHECK(unreadable.error().code == "server_bootstrap.bootstrap_token_file_unreadable");
}
