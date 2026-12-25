// OLY · api —— 服务器装配（10）：REST（命令与查询）+ WS（事件流）的唯一入口。
// M0 最小面（13 §1"API 最小集"）：
//   REST: auth/tokens · me · personas 查询/创建 · sessions 查询 · messages 读写 ·
//         read 游标推进 · commands 状态（幂等键同源）
//   WS:   /v1/stream —— subscribe(since 重放→sync) / event 实时 / signal 瞬态信令 /
//         ping-pong。slow_consumer 断开 + last_seq（01 §4 背压）。
// 会话创建：共享日志形态已开放 POST /v1/sessions（身份 mutation + 会话 genesis
// 经 writer 车道真实同步）；段模式仍走引导装配。WS 心跳与订阅 ACL 以当前实现为准。
#pragma once

#include "oly/api/auth.hpp"
#include "oly/api/api_guard.hpp"
#include "oly/api/external_identity.hpp"
#include "oly/billing/billing.hpp"
#include "oly/config/config.hpp"
#include "oly/domain/domain.hpp"
#include "oly/events/envelope.hpp"
#include "oly/exec/loop_pool.hpp"
#include "oly/gateway/gateway.hpp"
#include "oly/memory/memory.hpp"
#include "oly/memory/memory_writer.hpp"
#include "oly/obs/metrics.hpp"
#include "oly/quota/quota.hpp"
#include "oly/relation/relation.hpp"
#include "oly/replica/replica.hpp"
#include "oly/rpc/tcp.hpp"
#include "oly/sandbox/sandbox.hpp"
#include "oly/exec/writer_lane.hpp"
#include "oly/identity/shard.hpp"
#include "oly/session/shard.hpp"
#include "oly/session/snapshot_writer.hpp"
#include "oly/session/toolhost.hpp"
#include "oly/tier/file_sink.hpp"
#include "oly/tier/service.hpp"
#include "oly/visit/visit.hpp"
#include "oly/tool/builtin_tools.hpp"
#include "oly/tool/tool_executor.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <boost/json/object.hpp>

#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace oly::logdb {
class JournalDomain;
}   // namespace oly::logdb

namespace oly::rpc {
class TcpTransport;
class TcpServer;
}   // namespace oly::rpc

namespace oly::api {

class CellGateway;

// Cell HTTP/WS assembly. A null gateway keeps the legacy session-only surface and is the
// default; a configured gateway must carry explicit tenant/owner identity (no demo defaults).
struct CellApiConfig {
    std::shared_ptr<CellGateway> gateway;
    std::string tenant;      // ULID text; required when gateway is set
    std::string owner_cell;  // ULID text; required for stream genesis
    std::int64_t owner_epoch = 0;
    // Bounded blocking-store executor threads. Zero selects a conservative default (2).
    std::uint32_t io_threads = 0;
    std::uint32_t effective_io_threads() const noexcept { return io_threads == 0 ? 2u : io_threads; }
    bool enabled() const noexcept { return gateway != nullptr; }
};

// 对外投影策略（docs/02-runtime.md）：publish 与 WS 重放共用同一判定 + 同一帧形态。
// 暴露为自由函数是为了让"哪些事件下发、帧里带什么"可被单元测试钉住——
// 撤回事件曾因漏进可见表而出现"写了、重放了、客户端永远收不到"的静默缺陷。
bool stream_visible(const events::EventEnvelope& e);
boost::json::object event_to_json(const events::EventEnvelope& e, std::string_view sid_str);

// 运行就绪探针（运维装配）：ok=false 时给出稳定、低基数的原因码，禁止放入凭据
// 或高基数实体 ID。探针在健康路由调用时同步执行，必须非阻塞（原子/短锁快照），
// 不得发起阻塞 IO；抛出异常按 `api.readiness_probe_threw` 判为未就绪。
struct ReadinessProbeResult {
    bool ok{true};
    std::string reason; // ok=true 时为空
};
struct ReadinessProbe {
    std::string name; // 组件名（低基数，如 budget_expiry_worker）
    std::function<ReadinessProbeResult()> check;
};
struct ReadinessComponent {
    std::string name;
    bool ok{true};
    std::string reason;
};
// 就绪诊断读数：本地生命周期、写入租约与已装配探针统一求值；与 liveness 分开，
// 停机/写租约阻塞/后台收敛降级都表现为未就绪并附带原因码。
struct ReadinessReport {
    bool ready{false};
    bool live{false};
    std::string write_block_reason;
    std::vector<ReadinessComponent> components;
};

struct ServerConfig {
    std::string bind = "127.0.0.1";
    uint16_t port = 0;   // 0 = 临时端口（测试）
    // 公网暴露纪律（第二档收口）：非 loopback 绑定必须显式声明 plaintext_allowed，
    // 否则 start() fail-fast——"TLS 由 sidecar 终结"是部署契约，不能靠注释口头承诺。
    // loopback 永远允许（本地 sidecar 终结 / 开发形态）。
    bool plaintext_allowed = false;
    // M0 公开签发口收口：非空 = 引导期预共享令牌，POST /v1/auth/tokens 必须带它
    // 或已签发的平台 Owner 人类令牌；空 = M0 开发兼容（文档标注为已知缺口）。
    std::string bootstrap_token;
    // M2 跨节点交接：非空 = 目标节点标识（本节点在 REST 受理 handoff 后用 RPC
    // 把 self-contained 交接单送过去）。目标侧需装配 handoff_listen=true 收包。
    std::string handoff_peer_node;
    std::string handoff_peer_host = "127.0.0.1";
    uint16_t handoff_peer_port = 0;
    bool handoff_listen = false;
    uint16_t handoff_listen_port = 0;
    // 目标侧重建驱动（空 = 只接受无装配物的会话；有驱动则显式拒绝）
    std::function<std::unique_ptr<session::AutonomyDriver>(domain::PrincipalId)> rebuild_driver;
    std::function<session::PreStepHook()> rebuild_pre_step;
    // 串门（M3）：访客令牌注册表容量（装配期定容，满即拒）与单次场景切片上限。
    std::size_t visit_capacity = 256;
    std::uint32_t visit_scene_limit = 64;
    // 商业（M3）：订阅档位目录（空 = 商业面关闭，所有主体 Bypass）。
    // 席位表容量与父节点 headroom 装配期定容/定比；不随订阅数增长线程。
    std::vector<billing::Tier> billing_tiers{};
    std::size_t billing_capacity = 4096;
    std::uint32_t billing_headroom_bps = 1000;
    std::filesystem::path store_root = "data/seg";
    std::filesystem::path snapshot_root = "data/snap";
    // P1-7: node-level Identity segment stream. Empty = store_root.parent/identity.
    // Shared-journal mode keeps identity in the shared WAL instead.
    std::filesystem::path identity_dir;
    // Local, opt-in message receipts and verified-prefix history/stream reads.
    bool durable_message_receipts = false;
    // Local strict session storage at store_root/session.wal (no segment fallback).
    bool shared_session_journal = false;
    // P0-4: one grouped SharedJournal per shard at
    // store_root/sessions/shard-<i>/session.wal. Opt-in; incompatible with
    // shared_session_journal, durable receipts, tier, replica and handoff in phase 1.
    bool grouped_session_segments = false;
    // Shared journal rollover bounds (only when shared_session_journal is true).
    // Total capacity is max_file_bytes * max_segments; a full segment rolls to
    // session.wal.NNNNNN and capacity exhaustion rejects new commits.
    std::uint64_t shared_journal_max_file_bytes = 512ull << 20;
    std::size_t shared_journal_max_group_bytes = 8u << 20;
    std::uint32_t shared_journal_max_segments = 64;
    std::filesystem::path shared_journal_archive_root;   // empty = archive disabled
    std::uint32_t shared_journal_retain_segments = 2;
    bool receipt_ready_dispatch = true;   // 仅持久回执模式；beat 用于同条件对照
    bool receipt_timing = false;          // 同步边界诊断，不写入回执或日志事实
    // 持久回执窗口（P1-4）：受理超过 receipt_ttl_ms 的回执被回收进墓碑，之后同一
    // Idempotency-Key 的重放得到 409 idempotent-expired —— 窗口内幂等照旧，窗口外
    // 明确拒绝，绝不静默重放成第二次执行。窗口越长越安全、内存越久；0 = 不回收。
    std::uint64_t receipt_ttl_ms = 3'600'000;
    // 持久回执全局索引上限（committed + pending）。TTL 未到期就撞上限（突发）时
    // 新的 durable POST 仍显式 429 receipt_capacity —— 拒绝可重试的请求，
    // 好过把仍可确认的回执逐出成"永久失败"。
    std::size_t max_receipt_entries = 4'000'000;
    // 每会话回执上限 [1,4096]。默认 4096；调低用于运维/测试，不能高于恢复侧
    // 的跟踪上限（session::kDurableReceiptsPerSession）。达到后回收该会话最老的
    // 回执（进墓碑），而不是静默停止记录（那样重放会重复执行）。
    std::size_t max_receipts_per_session = 4096;
    // 墓碑表上限：每个被回收回执占一条，只存 CommandId。超出后最老的墓碑被挤出，
    // 其重放退回"按新命令执行"（与没有墓碑时同义）。0 = 不保留墓碑（重放即新命令）。
    std::size_t max_tombstones = 262'144;
    std::size_t session_loops = 2;
    // 每分片常驻 runtime 上限（必须为正值）。超出后按 LRU 回收空闲 runtime；
    // 回收只释放运行态与段句柄，会话仍由注册表/日志保有，下一次命令按需恢复。
    // 这是"总量"与"活跃数"分离的边界：内存/句柄不随休眠会话总数增长。
    // 段模式每会话持有一个 stdio 流，进程总量受 CRT 上限约束；Server::create
    // 会拒绝 loops × cap 超过安全水位的配置，而不是在运行中撞 EMFILE。
    std::size_t max_resident_sessions = 1024;
    std::size_t api_io_threads = 2;   // E3.3 api io 池（acceptor 独占 io0 + 连接散列分片）
    // 开放 API 速率面（M2）：rate_per_s = 0 = 不限流（既有形态不变）；
    // slots 装配期定容、审计环容量定容——都不随请求增长。
    RateConfig api_rate{};
    std::size_t api_audit_capacity = 512;
    // Durable API credential snapshot (SHA-256 token digests + metadata; never
    // plaintext). Empty = in-memory credentials only (legacy/tests).
    std::filesystem::path credentials_file;
    // TTL for newly minted user/service tokens (milliseconds; 0 = no expiry).
    // Per-request `ttl_ms` may override it within the same absolute bound.
    std::uint64_t api_token_ttl_ms = 0;
    // Maximum retained credential records (active + expired/revoked audit rows).
    std::size_t api_credential_capacity = 4096;
    // Injectable wall clock (Unix epoch milliseconds) for credential issuance,
    // expiry and revocation. Empty = system_clock.
    std::function<std::uint64_t()> wall_clock_ms{};
    // Durable `(issuer, subject) -> principal` binding snapshot. Empty = in-memory
    // bindings only (tests/legacy). Never stores issuer secrets or assertions.
    std::filesystem::path external_identities_file;
    // Trusted external issuers for POST /v1/auth/external/exchange (HS256, or
    // RS256/ES256 via JWKS). Empty disables the exchange route; bindings remain
    // manageable by the Owner. `external_issuer_ring` (optional) takes precedence
    // and hot-reloads the configured file plus any referenced JWKS files.
    std::vector<api::ExternalIssuer> external_issuers{};
    std::shared_ptr<api::ExternalIssuerRing> external_issuer_ring{};
    uint64_t tick_period_ms = 100;
    std::size_t ws_outbound_capacity = 256;   // 每订阅者有界缓冲（01 §4 背压）
    // 每车道额度包含排队和正在收口的批。持久回执默认只合并已就绪工作；
    // 显式的正值窗口及非回执默认值保留兼容等待。
    std::size_t writer_capacity = 128;
    std::optional<uint32_t> writer_coalesce_ms{};
    std::size_t writer_group_max = 64;   // 单次取走的批数上限，独立于准入额度

    [[nodiscard]] uint32_t effective_writer_coalesce_ms() const noexcept {
        return writer_coalesce_ms.value_or(durable_message_receipts ? 0u : 2u);
    }
    // 网关上限（部署期定容）。
    // 在途上限无界 = 队列搬进内存；重试/换号是放大故障的手段，必须封顶。
    std::size_t gw_max_inflight = 256;
    uint32_t gw_max_switch = 2;
    // 车道深度（L6）：P0/P1 满即拒（背压可见），P2/P3 满即丢（计数上浮）。
    // 只从 CompiledConfig 读、不预分配队列 → 可热调（PATCH /v1/config）。
    std::array<std::size_t, 4> gw_lane_depth{64, 32, 128, 256};
    // 熔断阈值（L6 剩余）：window = 滑窗样本数，fail_ratio = 触发失败率，
    // cooldown_ms = 半开前静默。默认值与 gateway::BreakerConfig 一致。
    std::size_t gw_breaker_window = 16;
    double gw_breaker_fail_ratio = 0.5;
    uint64_t gw_breaker_cooldown_ms = 30000;
    // R2 周期快照：period = 0 关闭（只留停机快照）。keep = 每会话保留份数
    // （最新一份损坏时仍可回退，同时避免磁盘随拍数单调增长）。
    uint32_t snapshot_period_ms = 30000;
    std::size_t snapshot_keep = 3;
    // 记忆册条目上界（0 = 不限）：超界时丢最旧的失效条（残窗链的考古层），
    // 活跃条与保留窗内的时间旅行不受影响。
    std::size_t memory_max_entries = 200000;
    // R10 记忆册落盘（启动加速）：盘上文件的路径。空 = 不落盘（测试/直连形态）。
    // 装配置时留空会由 `store_root` 的父目录派生（<root>/memory/mem.bin）。
    // 册仍是**事实流的确定性派生**，这份文件只是重算结果的缓存：缺失/损坏/版本
    // 超窗一律退回重放，绝不改变语义。
    std::filesystem::path memory_dump_path;
    // R4 运营下发：平台包络（启动期从 OLY_ENVELOPE_FILE 读入，缺省 = 进程内常量）。
    // **同一份**包络贯穿会话预检与 finalize——两处取不同源会让"承诺边界"与
    // "实际钳制"分歧（§6.11 的教训）。
    config::Envelope envelope{};
    // 运行期旋钮（R19）：原子快照热调，不进 ContentId（资源参数 ≠ 行为语义）。
    config::Runtime runtime{};
    // 平台配置Owner：热调是平台级动作，不挂在任何会话上。在正式世界级授权面
    // 落地前，显式指定引导 root 为唯一持有者（不靠"随便哪个会话的 Owner"兜底）。
    std::optional<domain::PrincipalId> platform_owner{};
    // Production bootstrap: ensure the configured platform owner exists as a human
    // principal before the identity table freezes. Fresh storage gets one durable
    // AddPrincipal mutation; non-empty storage must already contain that principal
    // (mismatched owner material fails closed instead of acquiring prior state).
    bool bootstrap_platform_owner = false;
    // 归档（M2 开放·归档层）：目录空 = 关闭。启用时装配文件 sink + 归档线
    // （预算表 archive=1），只镜像**已持久收口**的前缀（durable 游标），
    // 不在写/恢复关键路径上。PG sink 是同一接口的换型实现。
    std::filesystem::path tier_dir;
    uint32_t tier_interval_ms = 1000;    // 归档线轮询间隔（0 = 只手动 run_tier_once）
    std::size_t tier_batch_rows = 512;   // 单批镜像行数（批次摊销）
    // 主备复制（M2 多节点·数据面）：**两个角色独立配置**——"往哪送"与"从哪接"是
    // 两件不同的事，用一个"主/备"开关表达会强迫运维二选一（而双向/多副本拓扑合法）。
    //   发送（primary）：peer_node 非空 → 逐流把**已持久前缀**送到该节点；
    //   收包（backup） ：listen = true → 接受副本；落盘布局 = 段存储原样，
    //                    接管 = 把 replica_root 当 store_root 起一次恢复。
    //                    listen_port = 0 表示临时端口（测试/同机多实例）。
    // 发送侧不存本地游标（每轮向备份要 durable 游标），收包侧验证而不重封链。
    std::string replica_peer_node;                        // 空 = 不发送
    std::string replica_peer_host = "127.0.0.1";
    uint16_t replica_peer_port = 0;
    bool replica_listen = false;                          // true = 接受副本
    uint16_t replica_listen_port = 0;                     // 0 = 临时端口
    std::filesystem::path replica_root;                   // 空 = <store_root>/../replica
    uint32_t replica_interval_ms = 1000;                  // 复制线周期（0 = 只手动追平）
    // P1-6 fencing generation. A promoted backup must use a strictly higher value;
    // the receiver persists the highest accepted epoch and rejects stale appends.
    std::uint64_t replica_epoch = 0;
    // P1-6 quorum：投票成员（**不含本节点**；可以包含 replica_peer_node 同一对端）。
    // 空 = 单 peer 租约形态（多数派恒为 1，等价于"备份在就能写"）。
    // 非空 = 续租与提升都要凑够 floor((n+1)/2)+1：任意两个多数派必有交集，
    // 所以旧主的续租必然被至少一个已承诺新代次的节点拒绝。
    // **数据面仍只推 replica_peer_node**——quorum 决定"谁能写"，不决定"复制到几处"。
    struct ReplicaVoter {
        std::string node;
        std::string host = "127.0.0.1";
        std::uint16_t port = 0;
    };
    std::vector<ReplicaVoter> replica_voters;
    // P1-6 租约窗口（毫秒，0 = 关闭租约门）。两侧取同值：备份按它授予，
    // 主按它倒计时。它是"活分区旧主还能写多久"的唯一上界——promotion 必须等
    // 这个窗口耗尽，因此**它同时是接管时延的下界**，不是纯粹的容错参数。
    std::uint64_t replica_lease_ms = 3000;
    std::size_t replica_batch_rows = 512;                 // 单批记录数
    // 复制传输连接池（装配期定容；每节点连接槽数上限，不随并发增长）。
    std::size_t rpc_connections_per_node = 4;
    uint32_t rpc_connect_timeout_ms = 1000;
    uint32_t rpc_io_timeout_ms = 10000;
    uint32_t rpc_connection_wait_ms = 100;

    // 技能清单（部署下发，OLY_SKILLS_FILE；空 = Skills 槽缺席）。
    // 只描述"模型能调用什么"，不伪造实现：清单里的技能必须有对应工具声明，
    // 否则模型会按清单去调用不存在的工具。
    std::vector<skill::Skill> skills{};

    // C1 配额册（外部持有，生命周期须覆盖 Server）：nullptr = 旁路（默认，
    // 既有行为不变）。配额是**跨会话共享**的资源域，故由装配方（server_main）持有，
    // Server 只借用它做两件事：准入早退（读水位，不写）+ `GET /v1/quota` 读面。
    // 真正的强制执行在网关（预留-结算），那是配额册的**唯一写侧**（单写者）。
    quota::Ledger* quota_ledger = nullptr;

    // Optional Cell N1 surface (create/append/history/receipts). Off by default so the
    // legacy session assembly and its tests remain byte-for-byte unaffected.
    CellApiConfig cell{};

    // 运维装配的就绪探针：每个探针代表一个外部依赖/后台收敛组件。空 = 只按本地
    // 生命周期与写租约判定（默认，既有行为不变）。探针回调由装配方保证生命周期
    // 覆盖 Server，并必须非阻塞、不抛异常（异常会被兜底判未就绪）。
    std::vector<ReadinessProbe> readiness_probes{};
};

// 持久回执窗口的运行读数（GET /v1/receipts/status）。运维要看的是"窗口还剩多少、
// 有多少键已被回收、有多少重放因过期被拒"，而不是只有一条 429/409 的事后日志。
struct ReceiptStats {
    std::size_t committed = 0;              // 当前可重放的回执数
    std::size_t pending = 0;                // 已受理未提交
    std::size_t tombstones = 0;             // 可识别为"已过期"的键数
    std::uint64_t evicted = 0;              // 累计回收（TTL/会话窗口）
    std::uint64_t tombstones_dropped = 0;   // 墓碑被挤出（此后不可识别）
    std::uint64_t expired_hits = 0;         // 过期重放被拒次数
    std::uint64_t ttl_ms = 0;
    std::size_t max_entries = 0;
    std::size_t max_per_session = 0;
    std::size_t max_tombstones = 0;
};

class Server {
public:
    // 堆式装配（io 线程/锁成员不可移动；协程与 sink 捕获要求地址稳定）
    static Result<std::unique_ptr<Server>> create(ServerConfig cfg = {});
    ~Server();

    // ── 引导期（start 前调用；单线程）─────────────────────────────
    domain::DomainRegistry& registry() noexcept { return registry_; }
    Auth& auth() noexcept { return *auth_; }
    const Auth& auth() const noexcept { return *auth_; }
    identity::Shard& identity_shard() noexcept { return *identity_; }
    // 长期记忆册（跨会话共享；记忆是事实流的确定性派生，不单独持久化）
    memory::Store& memory() noexcept { return memory_; }
    // 工具面：声明集合 + 执行器（生产 attach 的入口；空声明集 = 工具面关闭）
    session::ToolHost& tool_host() noexcept { return tool_host_; }
    tool::ToolRegistry& tool_registry() noexcept { return tool_registry_; }
    // 技能目录（只读；生产挂着 StaticProvider 时快照恒完整）
    const skill::Catalog& skill_catalog() const noexcept { return skill_catalog_; }

    // ── 热重载面（R19）────────────────────────────────────────────────
    // 一个 API 配置快照同时拥有 runtime、gateway 与 revision。
    // 单次 load 是本进程发布边界；工具缓存重配及网关域异步广播不是跨域事务。
    struct ConfigState {
        uint64_t revision = 0;
        config::Runtime runtime{};
        std::shared_ptr<const gateway::CompiledConfig> gateway =
            std::make_shared<const gateway::CompiledConfig>();
    };
    std::shared_ptr<const ConfigState> config_snapshot() const noexcept {
        return config_state_.load(std::memory_order_acquire);
    }
    config::Runtime runtime_snapshot() const {
        return config_snapshot()->runtime;
    }
    uint64_t config_revision() const noexcept {
        return config_snapshot()->revision;
    }
    // 生效的平台包络 + 其代数（同一份不可变快照：分开存会出现"内容已换、代数未换"
    // 的撕裂，运维看到的 revision 与钳制边界就不是一对）。
    struct EnvelopeState {
        uint64_t revision = 0;
        config::Envelope env{};
    };
    config::Envelope envelope() const noexcept {
        return envelope_.load(std::memory_order_acquire)->env;
    }
    // 包络发表代数与"全量生效"判据：下发是异步广播，"202 已排入"不等于生效。
    // applied_revision 存放**已全量应用到的代数**——用代数而非计数，天然无撕裂。
    uint64_t envelope_revision() const noexcept {
        return envelope_.load(std::memory_order_acquire)->revision;
    }
    uint64_t envelope_applied_revision() const noexcept {
        return envelope_applied_revision_.load(std::memory_order_acquire);
    }
    // 运行期发表新包络（引擎层职责：校验 + 原子换手 + 代数递增）。
    // 广播到各分片由运维接线负责（引擎不持有 Host），全部分片完成后调
    // note_envelope_applied。失败不改变当前包络——"校验不过就保持原状"比
    // "钳制到能接受"诚实（后者会让运营以为改成功了）。
    Result<uint64_t> publish_envelope(const config::Envelope& env);
    // 全量生效记账：参数是该次发表的代数（= 读到的那份快照的 revision）。
    void note_envelope_applied(uint64_t revision) noexcept {
        envelope_applied_revision_.store(revision, std::memory_order_release);
    }
    // 网关广播口由 server_main 在 Domain 装配后注入；API 线程只投递，
    // 绝不触碰网关状态机（07 §1 单写者域纪律）。
    void set_gateway_config_sink(
        std::function<void(std::shared_ptr<const gateway::CompiledConfig>)> sink) {
        gateway_sink_ = std::move(sink);
        // 装配后立即同步一次：网关用 Caps 构造的初始快照与本对象持有的
        // config_state_->gateway 必须一致，否则第一次 PATCH 会覆盖装配期车道值。
        if (gateway_sink_) gateway_sink_(config_snapshot()->gateway);
    }
    // 坏补丁整体拒绝，revision 不动；成功发布 API 快照，再同步缓存/广播网关。
    Result<void> apply_runtime_patch(const config::RuntimePatch& patch);
    // 网关能力热调补丁：只改出现的字段，其余保持当前值。
    // 用结构而非长参数表：字段会继续长（lane/breaker/inflight/switch…），
    // 位置参数一旦超过 4 个就会出现"哪个是哪个"的调用错误。
    struct GatewayCapsPatch {
        std::optional<std::size_t> max_inflight;
        std::optional<uint32_t> max_switch;
        std::optional<std::array<std::size_t, 4>> lane_depth;
        std::optional<std::size_t> breaker_window;
        std::optional<double> breaker_fail_ratio;
        std::optional<uint64_t> breaker_cooldown_ms;
        // REST 的逐车道补丁在写锁内合并，避免并发 PATCH 覆盖未触及车道。
        std::array<std::optional<std::size_t>, 4> lanes{};
        bool empty() const noexcept {
            return !max_inflight && !max_switch && !lane_depth && !breaker_window &&
                   !breaker_fail_ratio && !breaker_cooldown_ms &&
                   !lanes[0] && !lanes[1] && !lanes[2] && !lanes[3];
        }
    };
    // 全量校验后一次发布、一次 revision；空补丁不递增。
    Result<std::shared_ptr<const ConfigState>> apply_config_patch(
        const config::RuntimePatch& runtime, const GatewayCapsPatch& gateway);
    // **基于当前快照 COW**：只改传入的字段，其它原样保留——旧实现每次新建
    // CompiledConfig 只填两字段，其余被静默重置成默认值。
    Result<void> apply_gateway_caps(const GatewayCapsPatch& patch);
    Result<void> apply_gateway_caps(std::size_t max_inflight, uint32_t max_switch) {
        GatewayCapsPatch p;
        p.max_inflight = max_inflight;
        p.max_switch = max_switch;
        return apply_gateway_caps(p);
    }
    Result<void> apply_gateway_caps(std::size_t max_inflight, uint32_t max_switch,
                                    const std::array<std::size_t, 4>& lane_depth) {
        GatewayCapsPatch p;
        p.max_inflight = max_inflight;
        p.max_switch = max_switch;
        p.lane_depth = lane_depth;
        return apply_gateway_caps(p);
    }
    std::size_t gw_max_inflight() const noexcept {
        return config_snapshot()->gateway->max_inflight;
    }
    uint32_t gw_max_switch() const noexcept {
        return config_snapshot()->gateway->max_switch;
    }
    std::array<std::size_t, 4> gw_lane_depth() const noexcept {
        return config_snapshot()->gateway->lane_depth;
    }
    gateway::BreakerConfig gw_breaker() const noexcept {
        return config_snapshot()->gateway->breaker;
    }
    // 网关配置归因指纹（08 §1：同 id 同行为）。
    ContentId gw_source() const noexcept {
        return config_snapshot()->gateway->source;
    }
    bool is_platform_owner(const domain::PrincipalId who) const noexcept {
        return platform_owner_.has_value() && *platform_owner_ == who;
    }
    sandbox::Gate& sandbox_gate() noexcept { return sandbox_gate_; }
    sandbox::BackendRegistry& sandbox_backends() noexcept { return sandbox_backends_; }
    // 关系路派生索引快照（随 View 换手在写者线程重建；无锁读）。
    std::shared_ptr<const relation::RelationIndex> relation() const noexcept {
        return relation_index_.load(std::memory_order_acquire);
    }
    session::Host& bootstrap_host();   // 装配多 loop 会话宿主（幂等）
    void allow(domain::SessionId sid, domain::PrincipalId who);   // 订阅 ACL 登记
    // ACL 批量登记：一次加锁、逐条 insert；结果与逐条 allow 完全相同（重复为无操作）。
    void allow_many(std::span<const domain::SessionId> sids, domain::PrincipalId who);
    // ACL 外层表容量预留（纯内存提示）：建场前调用，避免逐条插入时反复 rehash。
    void reserve_acl(std::size_t n);

    // ── 运行期 ─────────────────────────────────────────────────────
    // start/stop 串行；失败的监听装配可重试，stop 后对象终结不可重启。
    Result<uint16_t> start();
    void stop() noexcept;
    bool live() const noexcept { return !stopped_.load(std::memory_order_acquire); }
    // 本地服务装配和写入租约均可用；不代表已装配探针、外部模型或异步配置广播就绪。
    bool ready() const noexcept {
        return ready_.load(std::memory_order_acquire) && !replica_writes_blocked();
    }
    // 完整就绪读数：本地生命周期 + 写租约 + 已装配探针（组件级 ok/原因码）。
    // 探针异常被捕获并折算为未就绪；不抛异常、不输出凭据或高基数 ID。
    ReadinessReport readiness() const;

    const ServerConfig& config() const noexcept { return cfg_; }
    // 限流/审计读面（运维与测试）：限流器恒在（rate=0 时 Disabled 放行），
    // 审计环恒在（每次请求一条，含被拒与匿名）。
    RateLimiter& rate_limiter() noexcept { return *rate_limiter_; }
    ApiAudit& api_audit() noexcept { return *api_audit_; }
    // 有界运营指标登记表（Prometheus 文本经 GET /v1/metrics 导出，owner+admin）。
    // 装配方可在 start 前追加自己的低基数读数（如后台 worker 诊断）；服务器自身
    // 已登记请求/响应计数、生命周期/写租约、回执窗口、限流与归档等基础读数。
    obs::MetricRegistry& metrics() noexcept { return metrics_; }
    const obs::MetricRegistry& metrics() const noexcept { return metrics_; }
    uint64_t api_now_us() const noexcept;
    // Wall clock (Unix epoch milliseconds) used for persistent credential
    // timestamps; defaults to system_clock unless ServerConfig::wall_clock_ms is set.
    uint64_t api_epoch_ms() const noexcept;
    // Credential table counts for metrics/diagnostics (no token plaintext).
    CredentialStats credential_stats() const;
    // External identity bindings and exchange outcome counts (no secret material).
    std::size_t external_identity_count() const noexcept;
    std::uint64_t exchange_succeeded() const noexcept;
    std::uint64_t exchange_rejected() const noexcept;
    std::uint64_t external_login_started() const noexcept;
    std::uint64_t external_login_succeeded() const noexcept;
    std::uint64_t external_login_rejected() const noexcept;
    std::uint64_t external_issuer_reload_generation() const noexcept;
    std::uint64_t external_issuer_reload_failures() const noexcept;
    std::uint64_t external_oidc_refresh_successes() const noexcept;
    std::uint64_t external_oidc_refresh_failures() const noexcept;

    // ── 归档读面 / 手动追平（运维与测试）────────────────────────────
    // 未启用的部署：enabled=false、run_tier_once()==0、status 空表——
    // 与"启用了但还没东西可镜像"区分得开。
    bool tier_enabled() const noexcept { return tier_ != nullptr; }
    std::size_t run_tier_once();                     // 一轮镜像（与归档线同一 pass 路径）
    std::vector<tier::StreamStatus> tier_status() const;
    std::uint64_t tier_rows() const noexcept;
    std::string tier_last_error() const;
    std::filesystem::path tier_path() const;

    // ── 复制读面 / 手动追平（运维与测试）────────────────────────────────
    // 发送面是否存在（备份角色没有它：连 shipper 都不建）
    bool replica_ship_enabled() const noexcept { return replica_shipper_ != nullptr; }
    bool replica_fenced() const noexcept;   // P1-6: backup rejected this node's epoch
    // P1-6 写门：fenced（终局）或租约窗口耗尽（分区中的旧主）。读面不受影响。
    bool replica_writes_blocked() const noexcept;
    std::string_view replica_write_block_reason() const noexcept;
    std::uint64_t replica_lease_remaining_ms() const noexcept;
    // quorum 多数派门槛（0 = 未启用 quorum，单 peer 形态）。
    std::size_t replica_quorum_need() const noexcept;

    // ── 持久回执窗口（P1-4）──────────────────────────────────────────────
    // 读面：当前窗口规模、回收计数、过期拒绝次数。只读 cmd 锁内的整数快照。
    ReceiptStats receipt_stats() const;
    bool replica_receive_enabled() const noexcept { return replica_receiver_ != nullptr; }
    uint16_t replica_port() const noexcept { return replica_port_; }
    std::size_t run_replica_once();                  // 一轮（与复制线同一 pass 路径）
    std::vector<replica::StreamStatus> replica_status() const;
    std::string replica_last_error() const;
    std::string replica_peer() const noexcept { return cfg_.replica_peer_node; }
    // RPC 传输观测（空 = 未装配发送面）：连接复用是否真的发生可量化。
    std::optional<rpc::TcpStats> rpc_stats() const noexcept;
    std::size_t rpc_pool_size() const noexcept { return cfg_.rpc_connections_per_node; }

    // ── 跨节点会话交接（M2）────────────────────────────────────────────
    // 装配期注入（start 前）：目标侧重建策略对象的工厂捕获 gateway/工具宿主等
    // 运行期依赖——这些对象在 Server::create 之后才可用，故提供 setter。
    void set_handoff_rebuilder(
        std::function<std::unique_ptr<session::AutonomyDriver>(domain::PrincipalId)> f,
        std::function<session::PreStepHook()> p = {}) {
        cfg_.rebuild_driver = std::move(f);
        cfg_.rebuild_pre_step = std::move(p);
    }
    bool handoff_send_enabled() const noexcept { return handoff_transport_ != nullptr; }
    uint16_t handoff_port() const noexcept { return handoff_port_; }

    // 共享模式自治装配（必须在 bootstrap_host() 之前注入）：启动发现或在线建流
    // 的会话激活后，由归属 loop 按 Persona 成员调用工厂。空 = 不装配。
    void set_autonomy_factory(
        std::function<std::unique_ptr<session::AutonomyDriver>(domain::SessionId,
                                                               domain::PrincipalId)> f) {
        autonomy_factory_ = std::move(f);
    }

    // 串门读面（owner-only）：访客授予台账状态。
    visit::VisitRegistry::Status visit_status() const;
    std::optional<visit::Grant> visit_resolve(uint64_t fingerprint, domain::SessionId sid,
                                              uint64_t now_ms) const;
    bool visit_revoke(uint64_t fingerprint);
    Result<void> record_visit_returned(domain::SessionId sid, domain::PrincipalId visitor,
                                       uint64_t digest, uint64_t rows);
    // 测试注入：按已知 token 授予访客（生产走 REST；避免测试依赖 token 指纹细节）。
    Result<std::string> issue_visit(domain::SessionId sid, domain::PrincipalId visitor,
                                    domain::PrincipalId host, uint64_t now_ms, uint64_t ttl_ms,
                                    std::uint32_t scene_limit);
    // 供测试/运维直接驱动一次端到端交接（源导出 → RPC → 目标导入）。
    Result<void> run_handoff(domain::SessionId id, domain::PrincipalId actor);
    // 交接 RPC handler（挂在 handoff TcpServer 上）。
    rpc::Handler make_handoff_handler();
    // 收包侧观测：已建流 + 各自持久游标（备份节点"我收到了什么"）。
    std::vector<std::pair<std::string, std::optional<std::uint64_t>>> replica_received() const;
    std::filesystem::path replica_root() const;

    // 商业面（M3）：订阅授予服务（非空；供网关域共用同一 GrantMeter）。
    billing::Service* billing_service() const noexcept { return billing_.get(); }
    // C1 配额读面（运维用）：nullptr = 未装配（读面返回 enabled=false）。
    quota::Ledger* quota_ledger() const noexcept { return quota_; }
    // 配额时钟位点（ms）：与会话拍域同一基准（会话以启动为 0 建立拍轮）。
    // 读面与准入早退都从这里取时间，绝不各自取时钟——两处不同源会让
    // "窗口重置时刻"与"实际窗口起点"分叉，读面立刻开始撒谎。
    uint64_t quota_now_ms() const noexcept;

    struct Impl;   // http/ws 状态（public 仅为自由函数具名；成员全私有）
    std::unique_ptr<Impl> impl_;

private:
    Server() = default;
    void stop_locked() noexcept;

    ServerConfig cfg_;
    std::shared_ptr<logdb::JournalDomain> shared_session_journal_;
    std::vector<std::shared_ptr<logdb::GroupSegmentLog>> group_session_journals_;
    std::shared_ptr<logdb::StreamLog> identity_store_;   // shared WAL or node Identity segment
    uint64_t identity_seq_ = 0;                          // identity-loop owned after start
    bool identity_recovered_ = false;
    Result<void> recover_identity_store();
    std::vector<std::pair<domain::SessionId, bool>> identity_canon_locks_;
    // 逐条 mutation 事件 + 周期全量检查点：事件保证单条 O(1) 持久化，
    // 检查点只做压缩，避免顺序建场 O(N²)。计数只在身份 loop 上推进。
    std::size_t identity_mutations_since_checkpoint_ = 0;
    bool identity_checkpoint_due_ = false;
    bool persist_identity_event(std::vector<std::byte> payload);
    bool persist_identity_snapshot();
    std::unique_ptr<exec::LoopPool> session_pool_;
    std::unique_ptr<exec::LoopPool> identity_pool_;
    std::unique_ptr<exec::WriterPool> writer_lane_;   // 按 store 分片的写池
    // 共享模式驱动工厂（bootstrap_host 时传入 Host::Deps；段模式不使用）。
    std::function<std::unique_ptr<session::AutonomyDriver>(domain::SessionId,
                                                           domain::PrincipalId)>
        autonomy_factory_;
    domain::DomainRegistry registry_;
    std::unique_ptr<identity::Shard> identity_;
    std::optional<session::Host> host_;
    // R2 周期快照写者：声明在 host_ 之后 → 析构先于 host_（分片析构不再触达它）。
    // 停机序里 Server::stop 会先 wait_idle 排空队列（含 quiesce 拍的那批）。
    std::unique_ptr<session::SnapshotWriter> snapshot_writer_;
    memory::Store memory_;
    // 声明先于 writer：析构逆序保证 writer 先 join，索引后消亡。
    std::atomic<std::shared_ptr<const relation::RelationIndex>> relation_index_{
        std::make_shared<const relation::RelationIndex>()};
    // 声明在 memory_ 之后 → 析构先于 store（writer 停机 join 时 store 仍存活）。
    // 工具面（P15/P17）：生产默认启用。内置工具是**代码注册的纯函数**
    // （Isolation::InProcess），部署清单进来的工具默认 External——没有沙箱后端时
    // 一律 fail-closed，不会因为"忘了接后端"就裸跑。
    tool::ToolRegistry tool_registry_;
    // 唯一沙箱强制点：工具执行与 REST 热调共用同一 Gate（策略/后端换手可见）
    sandbox::BackendRegistry sandbox_backends_;
    sandbox::Gate sandbox_gate_;
    tool::ToolExecutor tool_executor_{tool_registry_, sandbox_gate_};
    session::ToolHost tool_host_;
    skill::Catalog skill_catalog_;   // 部署清单来源；空表 = 目录可用但无技能
    // 写锁同时排序工具缓存重配与网关广播，避免旧 revision 的副作用后到。
    std::mutex config_write_mu_;
    std::atomic<std::shared_ptr<const ConfigState>> config_state_{
        std::make_shared<const ConfigState>()};
    // 平台包络的原子快照（R4 运行期下发）：读侧（预检/finalize/读面）无锁；
    // 写侧仅 publish_envelope 一处 COW 换手。启动期初值 = cfg_.envelope
    // （OLY_ENVELOPE_FILE 注入或默认值），此后只经运维面变更。
    std::atomic<std::shared_ptr<const EnvelopeState>> envelope_{
        std::make_shared<const EnvelopeState>()};
    std::atomic<uint64_t> envelope_applied_revision_{0};
    // 网关不可变配置由 config_state_ 持有，与 runtime 共用发布边界。
    std::function<void(std::shared_ptr<const gateway::CompiledConfig>)> gateway_sink_;
    std::optional<domain::PrincipalId> platform_owner_;
    memory::MemoryWriter memory_writer_{memory_};
    std::unique_ptr<Auth> auth_;
    std::unique_ptr<ExternalIdentityDirectory> external_identities_;
    std::unique_ptr<ExternalReplayCache> external_replay_;
    std::unique_ptr<RateLimiter> rate_limiter_;
    std::unique_ptr<ApiAudit> api_audit_;
    // 归档（声明序：sink 先于服务 → 析构时服务先停，sink 后走）。
    // 两者都声明在 impl_ 之后 → 先于 impl_（进程流）析构，服务不会读已亡的流。
    std::unique_ptr<tier::FileSink> tier_sink_;
    std::unique_ptr<tier::TierService> tier_;
    // 复制（声明序 = 依赖序）：传输/收包 → 发送适配 → 服务。析构逆序先停服务，
    // 传输与收包仍在，在途 call 不会打到已亡对象。Shipper 走基类 unique_ptr
    // （虚析构）：具体实现是 server.cpp 的本地类型，头文件不必认识它。
    std::unique_ptr<rpc::TcpTransport> replica_transport_;
    std::unique_ptr<replica::Shipper> replica_shipper_;
    // quorum 投票成员（每成员一个 seam，共享同一 transport）。不拥有传输。
    std::vector<std::unique_ptr<replica::Shipper>> replica_voters_;
    std::unique_ptr<replica::Receiver> replica_receiver_;
    std::unique_ptr<rpc::TcpServer> replica_server_;
    std::unique_ptr<replica::ReplicaService> replica_;
    uint16_t replica_port_ = 0;
    // 跨节点交接：发送 transport + 收包 server（各绑自身 endpoint，不借 replica）。
    std::unique_ptr<rpc::TcpTransport> handoff_transport_;
    std::unique_ptr<rpc::TcpServer> handoff_server_;
    uint16_t handoff_port_ = 0;
    std::unique_ptr<visit::VisitRegistry> visits_;
    std::unique_ptr<billing::Service> billing_;   // 订阅授予（网关经 GrantMeter 共用）
    quota::Ledger* quota_ = nullptr;   // 外部持有（ServerConfig::quota_ledger）
    uint64_t boot_ms_ = 0;             // 配额时钟锚（steady 域，仅用于相对时间）
    // 停机幂等：main 显式 stop() 后析构还会再调一次。第二次不只是重复落盘——
    // host_->quiesce() / pool->stop() 会被重入，记忆册写两遍、快照写两遍。
    // 生产者也可能只靠析构停机（测试/嵌入形态），两种形态都必须只收尾一次。
    std::mutex lifecycle_mu_;
    std::atomic<bool> ready_{false};
    std::atomic<bool> stopped_{false};
    obs::MetricRegistry metrics_{};
};

}   // namespace oly::api
