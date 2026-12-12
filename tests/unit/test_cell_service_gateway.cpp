#include <oly/app/cell_service_gateway.hpp>
#include <oly/app/cell_pricing.hpp>

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <variant>

namespace {

std::string pricing_json() {
    return R"({"schema":1,"schedule":[{"from_ms":0,"until_ms":2000,
        "append_message":{"version":"message.v1","unit":"credit","cost":3},
        "change_member":{"version":"member.v1","unit":"credit","cost":5}}]})";
}

oly::api::CellCreateRequest identified_create() {
    oly::api::CellCreateRequest request;
    request.stream = oly::cell::StreamId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FAV").value();
    request.command = oly::CommandId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FBW").value();
    return request;
}

} // namespace

TEST_CASE("Cell gateway requires a stream chosen before sending genesis", "[unit][cell_gateway]") {
    // No backend: invalid identity must be rejected before any service/database call.
    oly::app::CellServiceGateway gateway{nullptr};
    auto request = identified_create();
    SECTION("missing stream") { request.stream.reset(); }
    SECTION("nil stream") { request.stream = oly::cell::StreamId{}; }

    for (int retry = 0; retry < 2; ++retry) {
        const auto outcome = gateway.create_stream(request);
        REQUIRE(std::holds_alternative<oly::cell::NotCommitted>(outcome));
        const auto& reason = std::get<oly::cell::NotCommitted>(outcome).reason;
        CHECK(reason.code == "cell.invalid_genesis");
        CHECK(reason.message.find("stream must be an explicit non-nil ULID") != std::string::npos);
        CHECK(reason.message.find("reuse the same stream and command on retry") != std::string::npos);
    }
}

TEST_CASE("Cell gateway requires a command chosen before sending genesis", "[unit][cell_gateway]") {
    oly::app::CellServiceGateway gateway{nullptr};
    auto request = identified_create();
    request.command = oly::CommandId{};

    const auto outcome = gateway.create_stream(request);
    REQUIRE(std::holds_alternative<oly::cell::NotCommitted>(outcome));
    const auto& reason = std::get<oly::cell::NotCommitted>(outcome).reason;
    CHECK(reason.code == "cell.invalid_genesis");
    CHECK(reason.message.find("command must be an explicit non-nil ULID") != std::string::npos);
    CHECK(reason.message.find("reuse the same stream and command on retry") != std::string::npos);
}

TEST_CASE("Cell gateway keeps unavailable backend distinct from invalid creation identity",
          "[unit][cell_gateway]") {
    oly::app::CellServiceGateway gateway{nullptr};
    const auto outcome = gateway.create_stream(identified_create());
    REQUIRE(std::holds_alternative<oly::cell::NotCommitted>(outcome));
    CHECK(std::get<oly::cell::NotCommitted>(outcome).reason.code == "cell.unavailable");
}

TEST_CASE("Cell pricing configuration parses explicit fixed rule windows", "[unit][cell_pricing]") {
    const auto result = oly::app::parse_cell_pricing(pricing_json());
    REQUIRE(result);
    REQUIRE(result->schedule.size() == 1);
    const auto& window = result->schedule.front();
    REQUIRE(window.from.value == 0);
    REQUIRE(window.until.value == 2000);
    REQUIRE(window.append_message.version == "message.v1");
    REQUIRE(window.append_message.unit == "credit");
    REQUIRE(window.append_message.cost == 3);
    REQUIRE(window.change_member.cost == 5);
}

TEST_CASE("Cell pricing configuration rejects unknown shape and lossy numeric values",
          "[unit][cell_pricing]") {
    for (const auto text : {"", "null", "[]", "{}", "{", R"({"schema":1,"schedule":[]})",
                            R"({"schema":2,"schedule":[]})"}) {
        INFO(text);
        REQUIRE_FALSE(oly::app::parse_cell_pricing(text));
    }
    const auto replace = [](std::string text, const std::string& old, const std::string& value) {
        const auto position = text.find(old);
        REQUIRE(position != std::string::npos);
        text.replace(position, old.size(), value);
        return text;
    };
    for (const auto replacement : {"0", "-1", "3.0", "true", "\"3\"", "9223372036854775808"}) {
        INFO(replacement);
        REQUIRE_FALSE(oly::app::parse_cell_pricing(
            replace(pricing_json(), "\"cost\":3", std::string{"\"cost\":"} + replacement)));
    }
    REQUIRE_FALSE(oly::app::parse_cell_pricing(replace(pricing_json(), "\"from_ms\":0", "\"from_ms\":-1")));
    REQUIRE_FALSE(oly::app::parse_cell_pricing(replace(pricing_json(), "\"until_ms\":2000", "\"until_ms\":0")));
    REQUIRE_FALSE(oly::app::parse_cell_pricing(replace(pricing_json(), "\"schema\":1", "\"schema\":1,\"typo\":true")));
    REQUIRE_FALSE(oly::app::parse_cell_pricing(replace(pricing_json(), "\"cost\":3", "\"cost\":3,\"typo\":true")));
    REQUIRE_FALSE(oly::app::parse_cell_pricing(replace(pricing_json(), "\"from_ms\":0", "\"from_ms\":0,\"typo\":true")));
    REQUIRE_FALSE(oly::app::parse_cell_pricing(std::string(oly::app::max_cell_pricing_bytes + 1, ' ')));
    auto root = boost::json::parse(pricing_json()).as_object();
    const auto item = root.at("schedule").as_array().front();
    auto& schedule = root.at("schedule").as_array();
    schedule.clear();
    for (std::size_t i = 0; i <= oly::app::max_cell_pricing_windows; ++i) schedule.push_back(item);
    REQUIRE_FALSE(oly::app::parse_cell_pricing(boost::json::serialize(root)));
}
