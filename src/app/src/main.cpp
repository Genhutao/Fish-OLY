// OLY · app —— 引擎入口骨架：sanity 自检 + `oly dump-config`（P03 dump 视图）。
// 执行内核接入后此处变为 loop 池装配与信号处理（01 §1）。
#include <oly/config/config.hpp>
#include <oly/core/ulid.hpp>

#include <cstring>
#include <cstdio>

#ifndef OLY_VERSION_STRING
#define OLY_VERSION_STRING "0.0.0-dev"
#endif

int main(const int argc, char** argv) {
    if (argc > 1 && std::strcmp(argv[1], "dump-config") == 0) {
        // P03：平台包络 + 基线值 + ContentId。content_id 与 decision.recorded 的
        // 行为归因同源（config::finalize 同一通路）——同 id 同行为的一致性锚。
        const auto view = oly::config::dump(oly::config::Envelope{}, oly::config::Values{});
        std::fputs(view.text.c_str(), stdout);
        return 0;
    }

    oly::UlidFactory factory;
    std::printf("oly-engine %s\n", OLY_VERSION_STRING);
    std::printf("boot ulid: %s\n", factory.next().str().c_str());
    std::printf("usage: oly [dump-config]\n");
    return 0;
}
