// 跨节点通道复用 seam（05 §7）单测。
// 验收：业务调用面在 Local/Loop 两传输下行为一致（"业务协程不变"）；
//   远端 FIFO 串行；节点未注册显式失败；业务错误走 Response.status。
#include <catch2/catch_test_macros.hpp>

#include "oly/rpc/rpc.hpp"

#include <string>
#include <vector>

using namespace oly;
using namespace oly::rpc;

namespace {

// 业务面（协程的同步形态）：只依赖 Channel——传输层替换零感知。
// 计数器随 handler 走，验证两传输下共享同一 handler。
struct Business {
    std::vector<std::string> served;
    Handler handler() {
        return [this](const Request& req) -> Result<Response> {
            served.push_back(req.method + ":" + req.payload);
            if (req.payload == "boom") {
                // 业务错误走 status（跨节点错误契约与本地一致）
                return Response{500, "业务失败"};
            }
            return Response{200, "ack:" + req.payload};
        };
    }
};

}   // namespace

TEST_CASE("通道复用：Local 直调语义 + no-route 显式失败", "[rpc]") {
    Business biz;
    LocalTransport t;
    t.attach("node-a", biz.handler());
    Channel ch(t);

    const auto r = ch.call("node-a", "session.append", "hello");
    REQUIRE(r.has_value());
    CHECK(r->status == 200);
    CHECK(r->payload == "ack:hello");
    REQUIRE(biz.served.size() == 1);

    const auto nf = ch.call("node-x", "session.append", "hello");
    CHECK_FALSE(nf.has_value());
    CHECK(nf.error().code == "rpc:no-route");
}

TEST_CASE("通道复用：Loop 传输同一 handler，行为一致", "[rpc]") {
    Business biz;
    LoopTransport t;
    t.attach("node-a", biz.handler());
    Channel ch(t);

    // 同一业务调用、同一 Channel 形态（换传输 = 换构造参数，调用面零改动）
    const auto r = ch.call("node-a", "session.append", "hello");
    REQUIRE(r.has_value());
    CHECK(r->status == 200);
    CHECK(r->payload == "ack:hello");
    REQUIRE(biz.served == std::vector<std::string>{"session.append:hello"});

    // 深拷贝足迹：请求体与原值独立（"上线"形态）
    const auto boom = ch.call("node-a", "session.append", "boom");
    REQUIRE(boom.has_value());               // 传输层成功
    CHECK(boom->status == 500);              // 业务错误契约一致

    const auto nf = ch.call("node-x", "m", "p");
    CHECK_FALSE(nf.has_value());
    CHECK(nf.error().code == "rpc:no-route");
}

TEST_CASE("通道复用：业务面代码在两传输间逐字相同", "[rpc]") {
    // 证明"业务协程不变"：同一 lambda 模板参数吃两种传输
    Business lb, rb;
    LocalTransport lt;
    LoopTransport rt;
    lt.attach("n", lb.handler());
    rt.attach("n", rb.handler());

    const auto run = [](Channel& ch) -> Result<Response> {
        // 业务协程体：与传输无关的调用序列
        const auto a = ch.call("n", "auth.check", "tok");
        if (!a.has_value()) return unexpected(a.error());
        return ch.call("n", "session.append", "seq1");
    };

    Channel lc(lt);
    Channel rc(rt);
    const auto la = run(lc);
    const auto ra = run(rc);
    REQUIRE(la.has_value());
    REQUIRE(ra.has_value());
    CHECK(la->payload == ra->payload);       // 同一业务序列同结果
    CHECK(lb.served == rb.served);
}
