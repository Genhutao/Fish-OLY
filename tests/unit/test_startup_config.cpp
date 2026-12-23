#include <oly/app/startup_config.hpp>

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>

using namespace oly::app::startup;

TEST_CASE("startup integer config distinguishes absent from invalid", "[unit][startup]") {
    REQUIRE(unsigned_or_default<std::size_t>("capacity", nullptr, 64, 1, 128) == 64);
    REQUIRE(unsigned_or_default<std::size_t>("capacity", "1", 64, 1, 128) == 1);
    REQUIRE(unsigned_or_default<std::size_t>("capacity", "128", 64, 1, 128) == 128);
    for (const auto value : {"", "0", "129", "-1", "+1", " 1", "1 ", "1x", "1.0",
                             "0x10", "18446744073709551616", "999999999999999999999999"}) {
        INFO(value);
        REQUIRE_THROWS_AS(unsigned_or_default<std::size_t>("capacity", value, 64, 1, 128),
                          std::invalid_argument);
    }
    REQUIRE(parse_unsigned<std::uint64_t>("epoch", "18446744073709551615", 0,
                                          std::numeric_limits<std::uint64_t>::max()) ==
            std::numeric_limits<std::uint64_t>::max());
    const std::string embedded_nul{"12\0x", 4};
    REQUIRE_THROWS_AS(parse_unsigned<std::uint64_t>("epoch", embedded_nul, 0, 100),
                      std::invalid_argument);
}

TEST_CASE("startup port config rejects truncation and atoi partial matches", "[unit][startup]") {
    REQUIRE(parse_port("port", "8080") == 8080);
    REQUIRE(parse_port("port", "65535") == 65535);
    REQUIRE(parse_port("listen", "0", true) == 0);
    REQUIRE_THROWS_AS(parse_port("peer", "0"), std::invalid_argument);
    for (const auto value : {"", "65536", "65537", "-1", "+80", "80junk", "80 ",
                             " 80", "18446744073709551616"}) {
        INFO(value);
        REQUIRE_THROWS_AS(parse_port("port", value, true), std::invalid_argument);
    }
}

TEST_CASE("startup boolean config accepts only explicit zero or one", "[unit][startup]") {
    REQUIRE_FALSE(bool_or_default("flag", nullptr));
    REQUIRE(bool_or_default("flag", nullptr, true));
    REQUIRE_FALSE(bool_or_default("flag", "0"));
    REQUIRE(bool_or_default("flag", "1"));
    for (const auto value : {"", "true", "false", "yes", "01", "2", " 1", "1 "}) {
        INFO(value);
        REQUIRE_THROWS_AS(bool_or_default("flag", value), std::invalid_argument);
    }
}

TEST_CASE("startup quota numbers reject partial values and nonfinite numbers", "[unit][startup]") {
    REQUIRE(nonnegative_or_default("quota", nullptr, 2.5) == 2.5);
    REQUIRE(nonnegative_or_default("quota", "0", 2.5) == 0.0);
    REQUIRE(nonnegative_or_default("quota", "1.25", 0.0) == 1.25);
    for (const auto value : {"", "-1", "-0", "+1", "1tail", " 1", "1 ", "nan", "inf",
                             "1e9999"}) {
        INFO(value);
        REQUIRE_THROWS_AS(nonnegative_or_default("quota", value, 0.0), std::invalid_argument);
    }
}

TEST_CASE("startup defaults to production mode without demo bootstrap",
          "[unit][startup]") {
    const auto options = parse_options({});
    REQUIRE_FALSE(options.demo);
    REQUIRE(options.port == 8080);
    REQUIRE(options.root_dir == "data");
    REQUIRE_FALSE(parse_options({}, "0").demo);
    const std::array explicit_production{std::string_view{"--production"}};
    REQUIRE_FALSE(parse_options(explicit_production).demo);
    REQUIRE_FALSE(parse_options(explicit_production, "0").demo);
    const std::array legacy{std::string_view{"8080"}, std::string_view{"old-data"}};
    const auto positional = parse_options(legacy);
    REQUIRE_FALSE(positional.demo);
    REQUIRE(positional.port == 8080);
    REQUIRE(positional.root_dir == "old-data");
}

TEST_CASE("startup demo opt in preserves legacy positional arguments",
          "[unit][startup]") {
    const std::array args{std::string_view{"--demo"}, std::string_view{"8081"},
                          std::string_view{"demo-data"}};
    const auto options = parse_options(args);
    REQUIRE(options.demo);
    REQUIRE(options.port == 8081);
    REQUIRE(options.root_dir == "demo-data");
    const std::array legacy{std::string_view{"0"}, std::string_view{"old-data"}};
    const auto from_env = parse_options(legacy, "1");
    REQUIRE(from_env.demo);
    REQUIRE(from_env.port == 0);
    REQUIRE(from_env.root_dir == "old-data");
    const std::array trailing{std::string_view{"8080"}, std::string_view{"data"},
                              std::string_view{"--demo"}};
    REQUIRE(parse_options(trailing).demo);
    REQUIRE(parse_options(args, "1").demo);
    REQUIRE_THROWS_AS(parse_options(args, "0"), std::invalid_argument);
}

TEST_CASE("startup rejects invalid mode selectors and arguments", "[unit][startup]") {
    for (const auto value : {"", "true", "01", "2", "-1", "1tail", " 1", "1 "}) {
        INFO(value);
        REQUIRE_THROWS_AS(parse_options({}, value), std::invalid_argument);
    }
    const std::array duplicate{std::string_view{"--demo"}, std::string_view{"--demo"}};
    REQUIRE_THROWS_AS(parse_options(duplicate), std::invalid_argument);
    const std::array duplicate_prod{std::string_view{"--production"},
                                    std::string_view{"--production"}};
    REQUIRE_THROWS_AS(parse_options(duplicate_prod), std::invalid_argument);
    const std::array both{std::string_view{"--demo"}, std::string_view{"--production"}};
    REQUIRE_THROWS_AS(parse_options(both), std::invalid_argument);
    const std::array production{std::string_view{"--production"}};
    REQUIRE_THROWS_AS(parse_options(production, "1"), std::invalid_argument);
    REQUIRE_THROWS_AS(parse_options(production, "true"), std::invalid_argument);
    const std::array unknown{std::string_view{"--production-mode"}};
    REQUIRE_THROWS_AS(parse_options(unknown), std::invalid_argument);
    const std::array extra{std::string_view{"80"}, std::string_view{"data"}, std::string_view{"extra"}};
    REQUIRE_THROWS_AS(parse_options(extra), std::invalid_argument);
    const std::array empty_root{std::string_view{"80"}, std::string_view{""}};
    REQUIRE_THROWS_AS(parse_options(empty_root), std::invalid_argument);
    const std::array help{std::string_view{"--help"}};
    REQUIRE(parse_options(help).help);
}
