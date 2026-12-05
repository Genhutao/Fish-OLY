// 对外投影协议（docs/02-runtime.md）的可证伪钉子。
//
// 缺陷背景：`message.recalled` 在会话层产生、在 replay 层记录，但 API 的
// `stream_visible` 漏了它——"写了、重放了、客户端永远收不到"。这类跨层
// 协议漂移无法靠单层测试发现，故把投影判定与帧形态暴露为可单测的纯函数。
#include <oly/api/server.hpp>
#include <oly/codec/codec.hpp>
#include <oly/core/ulid.hpp>
#include <oly/events/envelope.hpp>

#include <boost/json/value_to.hpp>
#include <catch2/catch_test_macros.hpp>

#include <string>
#include <utility>

using namespace oly;

namespace {

events::EventEnvelope make(const std::string& type) {
    events::EventEnvelope e;
    e.type = type;
    e.actor = PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FAV").value();
    return e;
}

}   // namespace

TEST_CASE("WS 投影：撤回事件可见且帧带 target_seq", "[unit][api][projection]") {
    namespace bj = boost::json;

    // docs/02-runtime.md 列明的叙事面四类都必须下发。
    for (const char* t : {"session.created", "message.appended", "director.injected",
                          "message.recalled"}) {
        REQUIRE(api::stream_visible(make(t)));
    }
    // 决策/审阅/状态类是内部审计面，不能进 WS。
    for (const char* t : {"decision.recorded", "memory.reviewed", "step.start", "cmd.denied"}) {
        REQUIRE_FALSE(api::stream_visible(make(t)));
    }

    auto e = make("message.recalled");
    codec::Encoder p;
    p.u64(uint64_t{42});
    e.payload_bin = std::move(p).take();
    const auto frame = api::event_to_json(e, "01ARZ3NDEKTSV4RRFFQ69G5FDY");

    REQUIRE(bj::value_to<std::string>(frame.at("op")) == "event");
    REQUIRE(bj::value_to<std::string>(frame.at("type")) == "message.recalled");
    REQUIRE(bj::value_to<std::string>(frame.at("stream")) ==
            "session:01ARZ3NDEKTSV4RRFFQ69G5FDY");
    REQUIRE(bj::value_to<std::uint64_t>(frame.at("target_seq")) == 42);

    // 其他事件不得凭空多出 target_seq 字段（帧形态不漂移）。
    const auto app = api::event_to_json(make("message.appended"),
                                        "01ARZ3NDEKTSV4RRFFQ69G5FDY");
    REQUIRE_FALSE(app.contains("target_seq"));
}
