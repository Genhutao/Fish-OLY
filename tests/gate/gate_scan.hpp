// OLY · tests/gate —— E4 硬禁令扫描（P10/P25 + P21 反向测试，docs/04-engineering.md）。
//   令牌 → (文件, 令牌) 白名单登记制：扫描树内任何未登记命中即违规。
//   两类令牌：
//     ① 禁令（std::thread / std::async / sleep_for / block_on / use_future）——
//        运行时不得自起线程、不得阻塞等待；豁免形态见 kWhitelist 注释
//        （beat_loop 的 async_wait 取消不涉这些令牌，属结构性豁免）。
//     ② 锁（mutex 家族 / condition_variable / RAII 守卫）——新锁须先登记
//        （路径 + 类型），现有三项全部排入 M2-3 RCU 清除计划（B9）。
//   CI 形态 = 自身即测试：本扫描随 oly_tests 每次构建运行，违例即红。
#pragma once

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

namespace oly::gate {

struct WhitelistEntry {
    std::string path;   // 相对仓库根，'/' 分隔
    std::string token;
    std::string why;    // 登记理由（豁免/清除计划）
};

struct Hit {
    std::string path;
    int line = 0;
    std::string token;
};

inline const std::vector<std::string>& banned_tokens() {
    static const std::vector<std::string> v{
        // jthread 与 thread 同样是线程创建——只禁 thread 会留"换个类型绕过门禁"的洞
        // （参考项目 C1M_THREAD_GATE F2：热路径不得随请求增长线程，与类型无关）。
        "std::thread", "std::jthread", "std::async", "sleep_for", "block_on", "use_future",
        // 捕获型协程 lambda：临时 lambda 在 co_spawn 表达式后销毁，协程帧的 this
        // 悬垂 → O2 踩内存（Release 独有 SIGSEGV 的根因，docs/04-engineering.md/§8）。
        // 协程一律自由函数按值收参。令牌取"lambda 收尾 + 返回 awaitable"的相邻形态。
        "]() -> awaitable", "]() mutable -> awaitable",
        "]() -> boost::asio::awaitable", "]() mutable -> boost::asio::awaitable",
        // P9 同步 IO：在 loop/io 线程上 fopen/fwrite/fsync 是**真阻塞**，且绕过了
        // writer 车道的组提交与背压。段存储与快照落盘是仅有的合法属主（白名单登记）。
        // docs/04-engineering.md 曾把 atomic<shared_ptr> 也列为"门禁盲区"——**不加令牌**：那是本仓
        // 显式的 RCU 读侧无锁快照模式（auth/gateway/memory 等 14 处），禁它等于禁掉
        // 无锁读，是把正确设计当成违规。盲区是"同步 IO 没人管"，不是"原子快照"。
        "std::fopen(", "std::fwrite(", "std::fread(", "std::fflush(",
        "fsync(", "_commit(",
    };
    return v;
}

inline const std::vector<std::string>& lock_tokens() {
    static const std::vector<std::string> v{
        "std::mutex", "std::shared_mutex", "std::recursive_mutex", "std::timed_mutex",
        "std::condition_variable", "std::lock_guard", "std::unique_lock", "std::shared_lock",
        "std::scoped_lock",
    };
    return v;
}

// 白名单先行登记（E4：tests 全目录不在扫描范围；以下为 src/ 全部现存豁免）
inline const std::vector<WhitelistEntry>& whitelist() {
    static const std::vector<WhitelistEntry> v{
        // main 保活循环（无别处可达的进程驻留形态；M1 后随信号面收敛）
        {"src/app/src/server_main.cpp", "sleep_for", "main 保活循环"},
        // 独立任务 worker 的停机轮询：不在 reactor/API IO 车道，按固定间隔检查停止旗标。
        {"src/app/src/task_worker_main.cpp", "sleep_for", "worker 优雅停机轮询（非 reactor 热路径）"},
        // 固定线程预算角色：LoopPool N 个 reactor + API server 的 asio 线程。
        // 与"禁止随请求增长线程"不冲突——数量由装配期定容，不随并发增长。
        {"src/exec/include/oly/exec/loop_pool.hpp", "std::jthread", "LoopPool reactor 线程（预算表 N）"},
        {"src/api/src/server.cpp", "std::jthread", "API asio 线程（预算表定容）"},
        // Bounded metric registry: the mutex only serializes family registration and
        // scrape rendering; hot-path counter/gauge updates are lock-free atomics.
        {"src/obs/src/metrics.cpp", "std::mutex", "指标家族注册/抓取渲染短串行化（热路径无锁原子）"},
        {"src/obs/src/metrics.cpp", "std::lock_guard", "指标家族注册/渲染短临界区"},
        // Standalone task worker operations listener: one fixed io thread, bounded
        // connections and joined lifecycle; request handlers only read atomic snapshots.
        {"src/app/src/task_worker_ops.cpp", "std::thread", "任务 worker 运营监听固定单 io 线程"},
        // B9 现存锁（M2-3 RCU 家族清除计划内：server.cpp 两把为 acl/fan 快照锁，
        // 逐一把移除后逐条撤登记）
        // auth/router 已改 RCU（读侧原子快照无锁）；余下为写侧 COW 串行化
        {"src/visit/include/oly/visit/visit.hpp", "std::mutex", "访客注册表写侧 COW 串行化（读侧 RCU 无锁）"},
        {"src/billing/include/oly/billing/billing.hpp", "std::mutex", "订阅换档/重放写侧串行（计量走原子槽无锁）"},
        {"src/billing/src/billing.cpp", "std::lock_guard", "订阅换档/重放持锁；计量走原子槽无锁"},
        {"src/api/include/oly/api/auth.hpp", "std::mutex", "token 表写侧 COW 串行化（读侧 RCU 无锁）"},
        {"src/visit/src/visit.cpp", "std::scoped_lock", "访客注册表写侧 COW 串行化（issue/revoke）"},
        {"src/api/include/oly/api/auth.hpp", "std::scoped_lock", "token 表写侧 COW 串行化（读侧 RCU 无锁）"},
        {"src/api/src/server.cpp", "std::mutex", "B9 acl/fan 快照锁 → M2-3 RCU；Cell 精确键扇出索引短临界区"},
        {"src/api/src/server.cpp", "std::scoped_lock", "B9 acl/fan 快照锁 → M2-3 RCU；Cell 订阅游标/扇出短临界区"},
        {"src/api/src/server.cpp", "std::lock_guard", "Cell 精确键扇出索引增删/快照短临界区"},
        {"src/app/include/oly/app/cell_service_gateway.hpp", "std::mutex",
         "Cell 流 ULID 分配的单写者短串行化（不跨 await）"},
        {"src/app/src/cell_service_gateway.cpp", "std::scoped_lock",
         "Cell 流 ULID 分配短临界区"},
        {"src/api/include/oly/api/server.hpp", "std::mutex",
         "配置修订发布/服务生命周期写侧串行化（读侧原子快照无锁）"},
        // Dedicated task storage lane: fixed thread, bounded controls and joined lifecycle.
        {"src/app/src/task_storage_worker.cpp", "std::thread", "固定任务存储专线"},
        {"src/app/src/task_storage_worker.cpp", "std::mutex", "有界控制队列与生命周期状态"},
        {"src/app/src/task_storage_worker.cpp", "std::condition_variable", "合并唤醒与状态等待"},
        {"src/app/src/task_storage_worker.cpp", "std::lock_guard", "控制队列短临界区"},
        {"src/app/src/task_storage_worker.cpp", "std::unique_lock", "停机与周期等待"},
        // F4+ budget lease expiry convergence lane: fixed thread, bounded sweep and joined
        // lifecycle. The mutex only serializes the short tick command-ID factory / one
        // sweep; SQL runs through CellService and never holds this process lock.
        {"src/app/src/budget_expiry_worker.cpp", "std::thread", "固定预算租约收束专线"},
        {"src/app/src/budget_expiry_worker.cpp", "std::mutex", "单次收束与 ID 工厂短串行化"},
        {"src/app/src/budget_expiry_worker.cpp", "std::condition_variable", "周期唤醒与停机等待"},
        {"src/app/src/budget_expiry_worker.cpp", "std::lock_guard", "收束/生命周期短临界区"},
        {"src/app/src/budget_expiry_worker.cpp", "std::unique_lock", "停机与周期等待"},
        // F4++ entitlement translation reconciliation lane: fixed thread, bounded batch
        // and joined lifecycle. The mutex serializes only one tick at a time; SQL and
        // permission checks run inside CellService without holding this process lock.
        {"src/app/src/entitlement_reconcile_worker.cpp", "std::thread", "固定权益翻译后台对账专线"},
        {"src/app/src/entitlement_reconcile_worker.cpp", "std::mutex", "单次对账与生命周期短串行化"},
        {"src/app/src/entitlement_reconcile_worker.cpp", "std::condition_variable", "周期唤醒与停机等待"},
        {"src/app/src/entitlement_reconcile_worker.cpp", "std::lock_guard", "对账/生命周期短临界区"},
        {"src/app/src/entitlement_reconcile_worker.cpp", "std::unique_lock", "停机与周期等待"},
        // F5++++ director injection -> memory translation reconciliation lane: fixed
        // thread, bounded batch and joined lifecycle; SQL/permission checks stay inside
        // CellService without holding this process lock.
        {"src/app/src/director_memory_reconcile_worker.cpp", "std::thread", "固定导演注入转记忆后台对账专线"},
        {"src/app/src/director_memory_reconcile_worker.cpp", "std::mutex", "单次对账与生命周期短串行化"},
        {"src/app/src/director_memory_reconcile_worker.cpp", "std::condition_variable", "周期唤醒与停机等待"},
        {"src/app/src/director_memory_reconcile_worker.cpp", "std::lock_guard", "对账/生命周期短临界区"},
        {"src/app/src/director_memory_reconcile_worker.cpp", "std::unique_lock", "停机与周期等待"},
        // Dense memory embedding derivation lane: fixed thread, serialized bounded
        // batches, out-of-transaction model inference, separate short stats lock.
        {"src/app/src/memory_embedding_worker.cpp", "std::thread", "固定记忆向量编码后台专线"},
        {"src/app/src/memory_embedding_worker.cpp", "std::mutex", "单轮编码批次与生命周期/统计短锁"},
        {"src/app/src/memory_embedding_worker.cpp", "std::condition_variable", "周期唤醒与停机等待"},
        {"src/app/src/memory_embedding_worker.cpp", "std::lock_guard", "编码批次与统计/生命周期短临界区"},
        {"src/app/src/memory_embedding_worker.cpp", "std::unique_lock", "停机与周期条件变量等待"},
        // F5++++++ autonomy executor lane: fixed thread, serialized bounded sweeps and
        // a separate short stats lock so readiness probes never wait on SQL/HTTP calls.
        {"src/app/src/autonomy_worker.cpp", "std::thread", "固定自治执行器扫描专线"},
        {"src/app/src/autonomy_worker.cpp", "std::mutex", "单轮扫描/统计快照/生命周期短串行化"},
        {"src/app/src/autonomy_worker.cpp", "std::condition_variable", "周期唤醒与停机等待"},
        {"src/app/src/autonomy_worker.cpp", "std::lock_guard", "扫描/统计/生命周期短临界区"},
        {"src/app/src/autonomy_worker.cpp", "std::unique_lock", "停机与周期等待"},
        // Blocking host shutdown/recovery only; never a reactor/IO lane. The mutex
        // covers filesystem publication/capacity as one operation, not a short lock.
        {"src/app/src/task_handoff_spool.cpp", "std::mutex", "宿主本地交接文件发布与容量串行化"},
        {"src/app/src/task_handoff_spool.cpp", "std::lock_guard", "宿主交接/恢复同步文件操作串行化"},
        {"src/app/src/task_handoff_spool.cpp", "fsync(", "本地交接证据文件及目录持久发布（POSIX）"},
        // API credential snapshot: low-frequency mint/revoke writes persist before the
        // response so a token/revocation cannot be lost on restart; never on data hot paths.
        {"src/api/src/credential_store.cpp", "_commit(", "凭据快照签发/撤销低频持久写（Windows flush）"},
        {"src/api/src/credential_store.cpp", "fsync(", "凭据快照文件/目录低频持久发布（POSIX）"},
        // External identity binding snapshot: low-frequency Owner bind/revoke writes
        // persist before responding; assertion replay cache uses one short mutex.
        {"src/api/src/external_identity.cpp", "std::mutex", "断言 jti 重放台账短串行化（不跨 IO）"},
        {"src/api/src/external_identity.cpp", "std::lock_guard", "重放台账短临界区"},
        {"src/api/src/external_identity.cpp", "std::thread",
         "OIDC 远程 discovery/JWKS 后台刷新固定单线程（按配置含 OIDC issuer 时启动）"},
        {"src/api/src/external_identity.cpp", "std::condition_variable",
         "OIDC 刷新周期/停机/显式刷新唤醒"},
        {"src/api/src/external_identity.cpp", "std::unique_lock", "OIDC 刷新等待与状态锁"},
        {"src/api/src/external_identity.cpp", "_commit(", "外部身份绑定快照低频持久写（Windows flush）"},
        {"src/api/src/external_identity.cpp", "fsync(", "外部身份绑定快照文件/目录低频持久发布（POSIX）"},
        // OIDC authorization-code login ledger: one short mutex protects the bounded
        // pending state map only (never held across outbound HTTP or token exchange).
        {"src/api/src/external_login.cpp", "std::mutex", "待完成 OIDC 登录台账短串行化（不跨网络/IO）"},
        {"src/api/src/external_login.cpp", "std::lock_guard", "登录台账增删/过期清理短临界区"},
        // PostgreSQL 事务独占连接；池锁只保护槽位借还，网络等待不持池锁。
        // 共享 libpq 连接池为所有 *_pg 适配器提供同一槽位借还实现。
        {"src/pg/src/pool.cpp", "std::mutex", "libpq 共享连接池槽位所有权"},
        {"src/pg/src/pool.cpp", "std::condition_variable", "有界共享连接池借用唤醒"},
        {"src/pg/src/pool.cpp", "std::unique_lock", "共享连接槽位借用截止等待"},
        {"src/pg/src/pool.cpp", "std::lock_guard", "共享连接槽位归还短临界区"},
        {"src/pg/include/oly/pg/pool.hpp", "std::mutex", "libpq 共享连接池槽位互斥声明"},
        {"src/pg/include/oly/pg/pool.hpp", "std::condition_variable", "有界共享连接池借用唤醒声明"},
        {"src/cell_pg/src/postgres_store.cpp", "std::mutex", "libpq 连接池槽位所有权"},
        {"src/cell_pg/src/postgres_store.cpp", "std::condition_variable", "有界连接池借用唤醒"},
        {"src/cell_pg/src/postgres_store.cpp", "std::unique_lock", "连接槽位借用截止等待"},
        {"src/cell_pg/src/postgres_store.cpp", "std::lock_guard", "连接槽位归还短临界区"},
        {"src/cell_pg/src/postgres_store.cpp", "_commit(", "SQL transaction helper name, not CRT _commit"},
        // F3 scoped memory PostgreSQL adapter: bounded connection pool slots; lock protects
        // only slot borrow/return, never SQL/network work while held.
        {"src/memory_pg/src/postgres_memory_store.cpp", "std::mutex", "libpq 记忆连接池槽位所有权"},
        {"src/memory_pg/src/postgres_memory_store.cpp", "std::condition_variable", "有界记忆连接池借用唤醒"},
        {"src/memory_pg/src/postgres_memory_store.cpp", "std::unique_lock", "记忆连接槽位借用截止等待"},
        {"src/memory_pg/src/postgres_memory_store.cpp", "std::lock_guard", "记忆连接槽位归还短临界区"},
        {"src/memory_pg/src/postgres_memory_store.cpp", "std::scoped_lock", "记忆连接槽位短临界区"},
        // F4 budget PostgreSQL adapter: bounded connection pool slots; the lock only
        // protects slot borrow/return and never spans SQL/network work.
        {"src/budget_pg/src/postgres_budget_store.cpp", "std::mutex", "libpq 预算连接池槽位所有权"},
        {"src/budget_pg/src/postgres_budget_store.cpp", "std::condition_variable", "有界预算连接池借用唤醒"},
        {"src/budget_pg/src/postgres_budget_store.cpp", "std::unique_lock", "预算连接槽位借用截止等待"},
        {"src/budget_pg/src/postgres_budget_store.cpp", "std::lock_guard", "预算连接槽位归还短临界区"},
        {"src/budget_pg/src/postgres_budget_store.cpp", "std::scoped_lock", "预算连接槽位短临界区"},
        // F5 timeline PostgreSQL adapter: same bounded pool shape; the slot lock never
        // spans SQL/network work.
        {"src/timeline_pg/src/postgres_timeline_store.cpp", "std::mutex", "libpq 时间线连接池槽位所有权"},
        {"src/timeline_pg/src/postgres_timeline_store.cpp", "std::condition_variable", "有界时间线连接池借用唤醒"},
        {"src/timeline_pg/src/postgres_timeline_store.cpp", "std::unique_lock", "时间线连接槽位借用截止等待"},
        {"src/timeline_pg/src/postgres_timeline_store.cpp", "std::lock_guard", "时间线连接槽位归还短临界区"},
        {"src/timeline_pg/src/postgres_timeline_store.cpp", "std::scoped_lock", "时间线连接槽位短临界区"},
        // Persistent director PostgreSQL adapter: same bounded pool shape; the slot lock
        // never spans SQL/network work and permissions/state live under DB row locks.
        {"src/director_pg/src/postgres_director_store.cpp", "std::mutex", "libpq 导演连接池槽位所有权"},
        {"src/director_pg/src/postgres_director_store.cpp", "std::condition_variable", "有界导演连接池借用唤醒"},
        {"src/director_pg/src/postgres_director_store.cpp", "std::unique_lock", "导演连接槽位借用截止等待"},
        {"src/director_pg/src/postgres_director_store.cpp", "std::lock_guard", "导演连接槽位归还短临界区"},
        {"src/entitlement_pg/src/postgres_entitlement_store.cpp", "std::mutex", "libpq 权益连接池槽位所有权"},
        {"src/entitlement_pg/src/postgres_entitlement_store.cpp", "std::condition_variable", "有界权益连接池借用唤醒"},
        {"src/entitlement_pg/src/postgres_entitlement_store.cpp", "std::unique_lock", "权益连接槽位借用截止等待"},
        {"src/entitlement_pg/src/postgres_entitlement_store.cpp", "std::lock_guard", "权益连接槽位归还短临界区"},
        {"src/cell_svc/src/cell_service.cpp", "std::mutex", "命令/事件 ID 工厂的短串行化"},
        {"src/cell_svc/src/cell_service.cpp", "std::lock_guard", "ID 分配短临界区"},
        // F1/F2 世界/场景服务沿用同一 ID 工厂串行化模式：锁只包住命令身份分配，
        // 不持有 SQL/网络/事务；锁对象由调用方传入，不在服务内自建线程或全局表。
        {"src/cell_svc/src/world_service.cpp", "std::mutex", "世界命令 ID 工厂短串行化（参数传递）"},
        {"src/cell_svc/src/world_service.cpp", "std::lock_guard", "ID 分配短临界区"},
        {"src/cell_svc/src/world_service_impl.hpp", "std::mutex", "世界服务 ID 工厂参数声明"},
        {"src/cell_svc/src/scene_service.cpp", "std::mutex", "场景命令 ID 工厂短串行化（参数传递）"},
        // F4++ 权益对账沿用同一 ID 工厂串行化模式：apply 用调用方传入的 id_mutex
        // 为预算/世界翻译命令分配身份，锁只包住短分配，不持有 SQL/事务。
        {"src/cell_svc/src/entitlement_service.cpp", "std::mutex", "权益对账命令 ID 工厂短串行化（参数传递）"},
        {"src/cell_svc/src/entitlement_service_impl.hpp", "std::mutex", "权益服务 ID 工厂参数声明"},
        {"src/exec/include/oly/exec/session_router.hpp", "std::mutex", "路由表写侧 COW 串行化（读侧 RCU 无锁）"},
        {"src/exec/src/session_router.cpp", "std::scoped_lock", "路由表写侧 COW 串行化（读侧 RCU 无锁）"},
        // Wave 1 计算池：固定 M 线程（预算表 compute_pool_size），有界队列 + 内联回退。
        // 与"禁止随请求增长线程"不冲突——线程数装配期定容。
        {"src/exec/include/oly/exec/compute_pool.hpp", "std::thread", "计算池 worker（预算表 M）"},
        {"src/exec/include/oly/exec/compute_pool.hpp", "std::mutex", "计算池队列守卫"},
        {"src/exec/include/oly/exec/compute_pool.hpp", "std::condition_variable", "计算池唤醒"},
        {"src/exec/include/oly/exec/compute_pool.hpp", "std::lock_guard", "计算池队列守卫"},
        {"src/exec/include/oly/exec/compute_pool.hpp", "std::unique_lock", "计算池等待"},
        {"src/exec/src/compute_pool.cpp", "std::thread", "计算池 worker 启动/容量探测"},
        {"src/exec/src/compute_pool.cpp", "std::lock_guard", "计算池队列守卫"},
        {"src/exec/src/compute_pool.cpp", "std::unique_lock", "计算池等待"},
        // 真实 HTTP 供应商：自有 IO 线程做上游往返（网关 loop 零阻塞）。
        // 线程数由装配期定容（预算表 llm_io），不随请求增长。
        {"src/gateway/include/oly/gateway/http_provider.hpp", "std::thread", "HTTP 供应商 IO 线程（预算表 llm_io）"},
        {"src/gateway/src/http_provider.cpp", "std::thread", "HTTP 供应商 IO 线程启动"},
        {"src/gateway/src/http_provider.cpp", "std::mutex", "供应商结果槽守卫"},
        {"src/gateway/src/http_provider.cpp", "std::lock_guard", "供应商结果槽守卫"},
        // R19 sandbox：COW 不可变快照 + 原子换手；写锁只保护写写竞争，
        // check() 热路径 atomic_load + 哈希/位运算，零锁（扩展性/性能）。
        {"src/sandbox/include/oly/sandbox/sandbox.hpp", "std::mutex", "策略/后端表写侧 COW 守卫"},
        {"src/sandbox/src/sandbox.cpp", "std::lock_guard", "写侧短临界区"},
        // R19 工具缓存：ToolHost 跨会话 loop 共享，热调线程改写容量/TTL 与
        // 会话 loop 的 get/put 可能并发 → 单一短临界区；不跨 co_await、不自起线程。
        {"src/tool/include/oly/tool/tool_gate.hpp", "std::mutex", "工具缓存共享守卫"},
        {"src/tool/src/tool_gate.cpp", "std::lock_guard", "工具缓存短临界区"},
        // E3.1 writer 车道：同步段存储固定写池，不在会话 loop 阻塞。
        {"src/exec/include/oly/exec/writer_lane.hpp", "std::mutex", "writer 车道队列（专用线程）"},
        {"src/exec/include/oly/exec/writer_lane.hpp", "std::condition_variable", "writer 车道唤醒"},
        {"src/exec/include/oly/exec/writer_lane.hpp", "std::thread", "定容 writer 线程句柄"},
        {"src/exec/src/writer_lane.cpp", "std::thread", "写池装配时启动固定 worker"},
        {"src/exec/src/writer_lane.cpp", "std::lock_guard", "writer 车道队列守卫"},
        {"src/exec/src/writer_lane.cpp", "std::unique_lock", "writer 车道等待"},
        // P9 同步 IO 属主：物理日志读写在 logdb，运行期写入经固定 writer 车道。
        {"src/logdb/src/store.cpp", "std::fopen(", "段文件独占写域"},
        {"src/logdb/src/store.cpp", "std::fwrite(", "段存储写路径（组帧+CRC）"},
        {"src/logdb/src/store.cpp", "std::fread(", "段存储读路径（open/read_range）"},
        {"src/logdb/src/shared_journal.cpp", "std::fwrite(", "共享提交域独占追加整组"},
        {"src/logdb/src/shared_journal.cpp", "std::fread(", "共享提交域独占启动恢复"},
        {"src/logdb/src/shared_journal.cpp", "std::shared_mutex", "共享日志确认索引守卫"},
        {"src/logdb/src/shared_journal.cpp", "std::shared_lock", "复制已确认记录定位元数据"},
        {"src/logdb/src/shared_journal.cpp", "std::unique_lock", "确认索引发布与预留，不跨文件 I/O"},
        {"src/logdb/src/store.cpp", "std::fflush(", "段存储 page_flush（两段式第一段）"},
        {"src/logdb/src/store.cpp", "fsync(", "段存储持久化收口（sync）"},
        {"src/logdb/src/store.cpp", "_commit(", "Windows 持久化收口（_commit）"},
        // 索引读侧并发面（归档/历史读面跨线程读段存储）：读共享/写独占。
        // 只护批次索引（写者 append-only，读者只取锚点/窗口），不护文件 I/O；
        // 游标另有原子投影，读侧零锁。写者临界区 = 一次 push_back。
        {"src/logdb/include/oly/logdb/store.hpp", "std::shared_mutex", "批次索引读写面（读共享）"},
        {"src/logdb/src/store.cpp", "std::shared_lock", "索引读侧共享锁（read_range/read_tail）"},
        {"src/logdb/include/oly/logdb/store.hpp", "std::shared_lock", "index_batches 读面（共享锁）"},
        {"src/logdb/src/store.cpp", "std::unique_lock", "索引写侧独占（append/build_index）"},
        // 归档 sink（PG 的换型实现）：文件 sink 是归档面唯一落盘者，跑在归档线上
        // （archive=1，预算表登记），不在 loop/io 线程上；锁只护 staging 与游标表。
        {"src/tier/src/file_sink.cpp", "std::fopen(", "归档 sink 唯一落盘属主（归档线）"},
        {"src/tier/src/file_sink.cpp", "std::fwrite(", "归档 sink 批次追加"},
        {"src/tier/src/file_sink.cpp", "std::fread(", "归档 sink 打开时扫描游标"},
        {"src/tier/src/file_sink.cpp", "std::fflush(", "归档 sink 批次收口"},
        {"src/tier/include/oly/tier/file_sink.hpp", "std::mutex", "归档 sink staging/游标表"},
        {"src/tier/src/file_sink.cpp", "std::scoped_lock", "归档 sink staging/游标表"},
        // 归档线：固定 1（预算表 archive，启用时），与 memory_writer/snapshot_writer
        // 同形态——是 I/O 面，跑在 loop 上会阻塞拍，跑在 compute 池违反其"纯计算"契约。
        {"src/tier/include/oly/tier/service.hpp", "std::thread", "归档线（预算表 archive）"},
        {"src/tier/include/oly/tier/service.hpp", "std::mutex", "注册表/状态缓存 + pass 串行化"},
        {"src/tier/include/oly/tier/service.hpp", "std::condition_variable", "归档线等待间隔"},
        {"src/tier/src/service.cpp", "std::thread", "归档线启动"},
        {"src/tier/src/service.cpp", "std::scoped_lock", "注册表/状态短临界区"},
        {"src/tier/src/service.cpp", "std::unique_lock", "归档线按间隔等待（可中断）"},
        // 复制：收包/发送共用一条线（预算表 replica，启用时）。收包侧的流锁只护
        // "同一 FILE* 的两个入口"（append/sync），注册表锁只护 map，都不护文件 I/O。
        {"src/replica/include/oly/replica/replica.hpp", "std::mutex",
         "收包流锁 + 复制线 pass/注册/错误"},
        {"src/replica/include/oly/replica/replica.hpp", "std::condition_variable",
         "复制线等待间隔"},
        {"src/replica/include/oly/replica/replica.hpp", "std::thread", "复制线（预算表 replica）"},
        {"src/replica/src/receiver.cpp", "std::scoped_lock", "收包注册表/流收口"},
        // P1-6 fencing epoch 文件：只在收包线/晋升时写一次 8 字节，tmp+rename+fsync；
        // 不属于会话提交路径，也不在 loop/io 请求热路径。
        {"src/replica/src/receiver.cpp", "std::fopen(", "epoch 文件读写（启动/晋升一次）"},
        {"src/replica/src/receiver.cpp", "std::fread(", "epoch 文件读取（启动一次）"},
        {"src/replica/src/receiver.cpp", "std::fwrite(", "epoch 文件写入（tmp+rename）"},
        {"src/replica/src/receiver.cpp", "std::fflush(", "epoch 文件写入收口"},
        {"src/replica/src/receiver.cpp", "fsync(", "epoch 文件持久化（POSIX）"},
        {"src/replica/src/receiver.cpp", "_commit(", "epoch 文件持久化（Windows）"},
        {"src/replica/src/service.cpp", "std::thread", "复制线启动"},
        {"src/replica/src/service.cpp", "std::scoped_lock", "注册表/状态短临界区"},
        {"src/replica/src/service.cpp", "std::unique_lock", "复制线按间隔等待（可中断）"},
        // RPC 连接池：每槽 timed_mutex 只串行化"同一 io_context 的同步往返"，
        // 数量装配期定容（rpc_connections_per_node），不随请求增长；不跨 co_await。
        {"src/rpc/include/oly/rpc/tcp.hpp", "std::timed_mutex", "连接池槽串行（定容）"},
        {"src/rpc/src/tcp.cpp", "std::timed_mutex", "连接池槽 try_lock_for"},
        {"src/session/src/snapshot.cpp", "std::fopen(", "快照落盘/装载（tmp+rename）"},
        {"src/session/src/snapshot.cpp", "std::fwrite(", "快照落盘（单写者线程）"},
        {"src/session/src/snapshot.cpp", "std::fflush(", "快照落盘（单写者线程）"},
        {"src/session/src/snapshot.cpp", "std::fread(", "快照装载（恢复路径）"},
        // R10 记忆册落盘：写路径只在**停机**（quiesce 后、无写入），
        // 读路径只在**装配期**（任何会话起来之前）。都不在会话 loop / 请求路径上。
        {"src/memory/src/memory_persist.cpp", "std::fopen(", "记忆册落盘/装载（启停机各一次）"},
        {"src/memory/src/memory_persist.cpp", "std::fwrite(", "记忆册写入（tmp+rename）"},
        {"src/memory/src/memory_persist.cpp", "std::fflush(", "记忆册写入收尾"},
        {"src/memory/src/memory_persist.cpp", "std::fread(", "记忆册装载（装配期）"},
        // E3.1 批完成槽（writer 车道配套：提交方阻塞等待/就绪轮询）
        {"src/session/src/session_runtime.cpp", "std::unique_lock", "批完成槽等待（E3.1 阻塞形态）"},
        {"src/session/src/session_runtime.cpp", "std::lock_guard", "批完成槽轮询（E3.1）"},
        // M2 记忆册单写者（预算表 memory_writer=1）：submit+publish 整册重制
        // 挪出会话 loop；有界队列满即拒、提交方保留批下拍重试（不丢窗口）。
        // 固定 1 线程，不随请求/会话增长——与"禁止热路径自起线程"不冲突。
        {"src/memory/include/oly/memory/memory_writer.hpp", "std::mutex", "记忆册写者队列守卫"},
        {"src/memory/include/oly/memory/memory_writer.hpp", "std::condition_variable", "记忆册写者唤醒"},
        {"src/memory/include/oly/memory/memory_writer.hpp", "std::thread", "记忆册单写者（预算表 memory_writer）"},
        {"src/memory/include/oly/memory/memory_writer.hpp", "std::lock_guard", "记忆册队列守卫"},
        {"src/memory/include/oly/memory/memory_writer.hpp", "std::unique_lock", "记忆册写者等待"},
        {"src/memory/src/memory_writer.cpp", "std::thread", "记忆册单写者启动"},
        {"src/memory/src/memory_writer.cpp", "std::lock_guard", "记忆册队列守卫"},
        {"src/memory/src/memory_writer.cpp", "std::unique_lock", "记忆册写者等待"},
        // R2 周期快照单写者（预算表 snapshot_writer=1）：编码/SHA-256/落盘/保留策略
        // 全部挪出会话 loop（loop 只做值捕获）；有界队列丢最旧、绝不回压 loop。
        {"src/session/include/oly/session/snapshot_writer.hpp", "std::mutex", "快照写者队列守卫"},
        {"src/session/include/oly/session/snapshot_writer.hpp", "std::condition_variable", "快照写者唤醒/排空"},
        {"src/session/include/oly/session/snapshot_writer.hpp", "std::thread", "快照单写者（预算表 snapshot_writer）"},
        {"src/session/include/oly/session/snapshot_writer.hpp", "std::lock_guard", "快照队列守卫"},
        {"src/session/include/oly/session/snapshot_writer.hpp", "std::unique_lock", "快照写者等待"},
        {"src/session/src/snapshot_writer.cpp", "std::thread", "快照单写者启动"},
        {"src/session/src/snapshot_writer.cpp", "std::lock_guard", "快照队列守卫"},
        {"src/session/src/snapshot_writer.cpp", "std::unique_lock", "快照写者等待"},
        // 通道状态转移互斥（asio experimental::channel **非线程安全**，而这两个通道
        // 天生跨线程：生产者是其他 loop/API 线程，消费者是本 loop）。
        // 只保护"登记接收者 / 投递"这一瞬，绝不跨 co_await 持锁 —— 不加会丢唤醒
        // （实测 [compute] 标签约半数运行挂起、identity applied 落后）。
        {"src/identity/include/oly/identity/shard.hpp", "std::mutex", "身份受理通道状态转移互斥"},
        {"src/identity/src/shard.cpp", "std::lock_guard", "身份受理通道投递/接收登记"},
        {"src/session/include/oly/session/shard.hpp", "std::mutex", "会话受理通道状态转移互斥"},
        {"src/session/src/shard.cpp", "std::lock_guard", "会话受理通道投递/接收"},
        // P02 seam（仅取 std::thread::id 做 owner loop 身份判定，绝不自起线程）
        {"src/seam/include/oly/seam/seam.hpp", "std::thread", "P02 owner loop 身份（仅 thread::id）"},
        {"src/seam/src/seam.cpp", "std::thread", "P02 owner loop 身份（仅 thread::id）"},
        // 进程流：进程级低频写者短临界区（不建线程）
        {"src/process/include/oly/process/process.hpp", "std::mutex", "进程流 append 单写者短临界区"},
        {"src/process/include/oly/process/process.hpp", "std::lock_guard", "进程流 move 赋值守卫"},
        {"src/process/src/process.cpp", "std::mutex", "进程流 append 单写者锁类型"},
        {"src/process/src/process.cpp", "std::lock_guard", "进程流 append 短临界区"},
    };
    return v;
}

inline bool whitelisted(const Hit& h) {
    for (const auto& w : whitelist()) {
        if (w.token == h.token && w.path == h.path) return true;
    }
    return false;
}

// 令牌按标识符边界匹配：`_commit(` 不得匹配 `world_commit(`（F1 世界存储的普通
// 方法名），`sleep_for` 不得匹配 `busy_sleep_forever` 之类的相邻标识符。非标识符
// 边界的令牌（如协程 lambda 尾形态 `]() -> awaitable`）保持逐字匹配。
inline bool identifier_char(char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_';
}

inline std::size_t find_token(const std::string& line, const std::string& token) {
    for (std::size_t pos = line.find(token); pos != std::string::npos;
         pos = line.find(token, pos + 1)) {
        const bool left_ok =
            pos == 0 || !identifier_char(token.front()) || !identifier_char(line[pos - 1]);
        const std::size_t end = pos + token.size();
        const bool right_ok = end >= line.size() || !identifier_char(token.back()) ||
                              !identifier_char(line[end]);
        if (left_ok && right_ok) return pos;
    }
    return std::string::npos;
}

// 扫描目录树内全部 .hpp/.cpp；返回未豁免命中。path 前缀会从命中路径中剥离
// （用于把临时夹具目录映射为登记制路径）。
inline std::vector<Hit> scan_tree(const std::filesystem::path& root,
                                  const std::string& strip_prefix = {}) {
    std::vector<Hit> hits;
    for (const auto& e : std::filesystem::recursive_directory_iterator(root)) {
        if (!e.is_regular_file()) continue;
        const auto ext = e.path().extension().string();
        if (ext != ".hpp" && ext != ".cpp") continue;
        auto p = e.path().generic_string();
        if (!strip_prefix.empty() && p.rfind(strip_prefix, 0) == 0) p = p.substr(strip_prefix.size());
        if (p.starts_with('/')) p = p.substr(1);

        std::ifstream f(e.path());
        std::string line;
        int ln = 0;
        while (std::getline(f, line)) {
            ++ln;
            const auto check = [&](const std::string& tok) {
                if (find_token(line, tok) != std::string::npos) hits.push_back({p, ln, tok});
            };
            for (const auto& t : banned_tokens()) check(t);
            for (const auto& t : lock_tokens()) check(t);
        }
    }
    return hits;
}

}   // namespace oly::gate
