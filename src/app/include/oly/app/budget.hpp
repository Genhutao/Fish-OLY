// OLY · app —— 线程预算表（P25，docs/04-engineering.md E4/E3.3）：进程线程构成唯一声明处。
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

    // 线程构成：main 保活 + api io ×A + 会话 loop ×N + 身份 loop ×1 +
    // 日志 writer ×1（spdlog 异步池）+ store writer ×1（E3.1 组提交车道）。
    // gateway_loop / llm_io 默认 0：网关域已在 server_main 装配；供应商与批量
    // 调用按部署传入实际值（HTTP 供应商往返在自有 IO 线程，网关 loop 零阻塞）。
    [[nodiscard]] static ThreadBudget standard(const std::size_t session_loops,
                                               const std::size_t api_io_threads,
                                               const std::size_t gateway_loops = 0,
                                               const std::size_t llm_io_threads = 0,
                                               const std::size_t compute_threads = 0,
                                               const std::size_t archive_threads = 0,
                                               const std::size_t replica_threads = 0,
                                               const std::size_t cell_io_threads = 0,
                                               const std::size_t strict_read_threads = 0,
                                               const std::size_t task_storage_threads = 0,
                                               const std::size_t budget_worker_threads = 0,
                                               const std::size_t entitlement_worker_threads = 0,
                                               const std::size_t autonomy_worker_threads = 0,
                                               const std::size_t oidc_io_threads = 0,
                                               const std::size_t director_memory_worker_threads = 0,
                                               const std::size_t memory_embedding_worker_threads = 0) {
        ThreadBudget b;
        b.rows = {
            {"main", 1, "入口保活"},
            {"api_io", api_io_threads, "REST/WS io 池（acceptor 独占 io0）"},
            {"session_loop", session_loops, "LoopPool 会话 loop"},
            {"identity_loop", 1, "身份分片 loop"},
            {"log_writer", 1, "spdlog 异步池 writer"},
            {"store_writer", 1, "E3.1 组提交 writer 车道"},
            {"gateway_loop", gateway_loops, "网关分片 loop（模型流量唯一入口）"},
            {"llm_io", llm_io_threads, "HTTP 供应商往返 IO（网关 loop 零阻塞）"},
            {"compute_pool", compute_threads, "CPU offload（召回等纯计算，满即内联回退）"},
            {"memory_writer", 1, "M2 记忆册单写者（submit+publish 不占会话 loop）"},
            {"snapshot_writer", 1, "R2 周期快照单写者（编码+哈希+落盘不占会话 loop）"},
            {"archive", archive_threads, "归档线（tier 启用时 1；I/O 面，不借 loop/io/compute）"},
            {"cell_io", cell_io_threads, "有界 Cell 阻塞存储执行域"},
            {"strict_read", strict_read_threads, "持久回执历史读取专线"},
            {"task_storage", task_storage_threads, "持久任务串行存储专线"},
            {"budget_worker", budget_worker_threads,
             "预算租约到期收束线（显式配置 actor+unit 时 1）"},
            {"entitlement_worker", entitlement_worker_threads,
             "权益翻译后台对账线（显式配置 actor 时 1）"},
            {"director_memory_worker", director_memory_worker_threads,
             "导演注入转记忆后台对账线（显式配置 actor 时 1）"},
            {"memory_embedding_worker", memory_embedding_worker_threads,
             "记忆向量编码派生线（显式配置 OLY_MEMORY_EMBEDDING_* 时 1）"},
            {"autonomy_worker", autonomy_worker_threads,
             "自治执行器线（显式配置 actor+world 时 1）"},
            {"oidc_io", oidc_io_threads,
             "OIDC 授权码换 token 出站往返专线（受信任 issuer 配置存在时 1）"},
            {"replica", replica_threads,
             "复制线（主备启用时 1；发送追平 + 备份收口，不借 loop/io/compute）"},
        };
        return b;
    }

    // 启动断言：actuals 与表逐行核对。返回失配行清单（空 = 通过）；
    // 调用方负责打印表 + 失配告警（CRITICAL）。
    [[nodiscard]] std::vector<Row> check(
        const std::size_t main_threads, const std::size_t api_threads,
        const std::size_t session_loop_threads, const std::size_t identity_threads,
        const std::size_t log_writer_threads, const std::size_t store_writer_threads,
        const std::size_t gateway_threads = 0, const std::size_t llm_io_threads = 0,
        const std::size_t compute_threads = 0, const std::size_t memory_writer_threads = 1,
        const std::size_t snapshot_writer_threads = 1,
        const std::size_t archive_threads = 0,
        const std::size_t replica_threads = 0,
        const std::size_t cell_io_threads = 0,
        const std::size_t strict_read_threads = 0,
        const std::size_t task_storage_threads = 0,
        const std::size_t budget_worker_threads = 0,
        const std::size_t entitlement_worker_threads = 0,
        const std::size_t autonomy_worker_threads = 0,
        const std::size_t oidc_io_threads = 0,
        const std::size_t director_memory_worker_threads = 0,
        const std::size_t memory_embedding_worker_threads = 0) const {
        const std::vector<std::pair<std::string_view, std::size_t>> actuals{
            {"main", main_threads},           {"api_io", api_threads},
            {"session_loop", session_loop_threads},
            {"identity_loop", identity_threads}, {"log_writer", log_writer_threads},
            {"store_writer", store_writer_threads}, {"gateway_loop", gateway_threads},
            {"llm_io", llm_io_threads}, {"compute_pool", compute_threads},
            {"memory_writer", memory_writer_threads},
            {"snapshot_writer", snapshot_writer_threads},
            {"archive", archive_threads},
            {"cell_io", cell_io_threads},
            {"strict_read", strict_read_threads},
            {"task_storage", task_storage_threads},
            {"budget_worker", budget_worker_threads},
            {"entitlement_worker", entitlement_worker_threads},
            {"director_memory_worker", director_memory_worker_threads},
            {"memory_embedding_worker", memory_embedding_worker_threads},
            {"autonomy_worker", autonomy_worker_threads},
            {"oidc_io", oidc_io_threads},
            {"replica", replica_threads},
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
