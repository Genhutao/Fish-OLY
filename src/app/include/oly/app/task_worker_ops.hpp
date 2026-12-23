// OLY · app —— 独立任务 worker 的运营 HTTP 面（liveness / readiness / metrics）。
//   用于进程编排：/health/live 反映本地进程存活，/health/ready 反映存储车道已运行、
//   有界结果日志可用且未进入停机；/metrics 以 Prometheus 文本导出有界计数器/读数。
//   仅监听装配期给定的数值地址；非回环绑定必须由配置显式允许明文（与 oly-server 同纪律）。
//   请求处理不访问数据库、不发起阻塞 IO，只读取 worker 快照与指标登记表。
#pragma once

#include "oly/app/task_storage_worker.hpp"
#include "oly/core/result.hpp"
#include "oly/obs/metrics.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace oly::app {

struct OpsHttpRequest {
    std::string method;
    std::string target; // 原始 request-target（可带 query；路由只看路径部分）
};

struct OpsHttpResponse {
    unsigned status{200};
    std::string content_type{"application/json"};
    std::string body;
};

struct TaskWorkerOpsOptions {
    std::string host{"127.0.0.1"};
    std::uint16_t port{}; // 0 = 临时端口（测试/装配探测）
    bool allow_non_loopback_plaintext{false};
    std::size_t max_header_bytes{8192};
    std::chrono::milliseconds io_timeout{2000};
};

// 就绪判定（与 /health/ready 共用）：只在存储车道运行且结果日志可用、未停机时为真。
struct TaskWorkerReadiness {
    bool ready{false};
    bool lane_ok{false};
    std::string lane_reason;
    bool journal_ok{false};
    std::string journal_reason;
};

[[nodiscard]] TaskWorkerReadiness task_worker_readiness(const TaskStorageSnapshot& snapshot,
                                                         bool stop_requested);

// 把任务 worker 的读数登记到共享指标表（每项抓取时读取一次线程安全快照）。
Result<void> register_task_worker_metrics(obs::MetricRegistry& registry,
                                          std::function<TaskStorageSnapshot()> snapshot,
                                          std::function<bool()> stop_requested);

// 纯路由：GET /health/live、/health/ready、/metrics；其它方法 405、其它路径 404。
[[nodiscard]] OpsHttpResponse route_task_worker_ops(const OpsHttpRequest& request,
                                                    const TaskStorageSnapshot& snapshot,
                                                    bool stop_requested,
                                                    const obs::MetricRegistry& metrics);

// 有界异步 HTTP/1.1 运营监听器：单 io 线程（固定 1，不随请求增长），每连接独立
// 超时与 8 KiB 头上限，响应后立即关闭（无 keep-alive）。Handler 在 io 线程同步执行，
// 装配方必须保证其非阻塞（读取原子快照即可）。start/stop 由同一控制线程调用。
class TaskWorkerOpsServer final {
public:
    using Handler = std::function<OpsHttpResponse(const OpsHttpRequest&)>;

    TaskWorkerOpsServer(Handler handler, TaskWorkerOpsOptions options);
    ~TaskWorkerOpsServer();
    TaskWorkerOpsServer(const TaskWorkerOpsServer&) = delete;
    TaskWorkerOpsServer& operator=(const TaskWorkerOpsServer&) = delete;

    // 绑定并启动后台线程；返回实际监听端口（port=0 时为临时端口）。
    Result<std::uint16_t> start();
    void stop() noexcept;
    [[nodiscard]] bool running() const noexcept;
    [[nodiscard]] std::uint16_t port() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace oly::app
