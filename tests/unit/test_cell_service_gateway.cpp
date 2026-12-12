#include <oly/app/cell_service_gateway.hpp>

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <variant>

namespace {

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
