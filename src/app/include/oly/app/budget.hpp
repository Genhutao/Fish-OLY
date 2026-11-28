// OLY · app —— 线程预算表（P25，docs/14 §2 E4/E3.3）：进程线程构成唯一声明处。
//   新增常驻线程须先登记此表并在 Server::start 后通过启动断言——预算外线程
//   一律视为架构回归（线程数不随会话数增长，是 1k→100k 曲线平坦的前提）。
//   表值随 E3.3/E3.1 演进（api io 池 A 列、writer 线列已在位）。
#pragma once

#include <cstdint>
#include <string_view>
#include <vector>

namespace oly::app {

struct ThreadBudget {
    struct Row {
        std::string_view name;
        std::size_t n = 0;
        std::string_view note;
    };

    std::vector<Row> rows;

    [[nodiscard]] std::size_t total() const noexcept {
        std::size_t t = 0;
        for (const auto& r : rows) t += r.n;
        return t;
    }

    // 当前形态（M2-0）：main 保活 + api io ×1 + 会话 loop ×N + 身份 loop ×1 +
    // 日志 writer ×1（spdlog 异步池）。E3.1 落地后 +writer 线，E3.3 后 api 列改 A。
    [[nodiscard]] static ThreadBudget standard(const std::size_t session_loops) {
        ThreadBudget b;
        b.rows = {
            {"main", 1, "入口保活"},
            {"api_io", 1, "REST/WS io_context（E3.3 后扩为 A 列）"},
            {"session_loop", session_loops, "LoopPool 会话 loop"},
            {"identity_loop", 1, "身份分片 loop"},
            {"log_writer", 1, "spdlog 异步池 writer"},
        };
        return b;
    }

    // 启动断言：actuals 与表逐行核对。返回失配行清单（空 = 通过）；
    // 调用方负责打印表 + 失配告警（CRITICAL）。
    [[nodiscard]] std::vector<Row> check(
        const std::size_t main_threads, const std::size_t api_threads,
        const std::size_t session_loop_threads, const std::size_t identity_threads,
        const std::size_t log_writer_threads) const {
        const std::vector<std::pair<std::string_view, std::size_t>> actuals{
            {"main", main_threads},           {"api_io", api_threads},
            {"session_loop", session_loop_threads},
            {"identity_loop", identity_threads}, {"log_writer", log_writer_threads},
        };
        std::vector<Row> mismatch;
        for (const auto& r : rows) {
            for (const auto& [n, v] : actuals) {
                if (n == r.name && v != r.n) mismatch.push_back({r.name, v, "actual"});
            }
        }
        return mismatch;
    }
};

}   // namespace oly::app
