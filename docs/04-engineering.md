# OLY 世界引擎 · 工程纪律与验收

本文是长期有效的工程约束与当前验收面：阻塞纪律、执行契约、门禁、性能基线、测试体系。不含改造过程记录。

## 16 · 工程约束

### 1. 单写者域与状态归属

每个可变状态只有一个写者 loop；跨线程只能通过有界通道投递命令或只读快照读。`Server::registry_` 是身份权威主表；分片通过命令通路写入；派生层（API 尾窗、记忆册、explain）从事件流重建，不做第二真相源。

### 2. 并发与线程预算

复制有两个锁，都只护"内存表"不护 I/O：`Receiver` 的注册表锁（流 → 段存储）与每流的
小锁（同一 `FILE*` 的 append / sync 两个入口必须串行，但一条流不该拖住其它流）；
`ReplicaService` 的 pass 锁与注册表锁（锁序 pass → 注册表，与 `TierService` 同法）。
发送侧**不持有游标状态**：每轮向备份要一遍持久游标，因此不存在"本地游标该不该前进"
这类需要两端协商的状态——这类状态正是漂移的来源。

线程数由装配期预算表定容（`OLY_WRITER_GROUP_MAX` 等），不随会话数 / QPS / 请求增长。默认单进程；仅在不可信外部代码（MCP、第三方插件、用户技能包）或需要硬 CPU / 内存钳制防 DoS 时才引入进程边界。当前 sandbox 进程后端**未接**，External 工具保持 fail-closed。性能 offload 走固定 M 线程的 `exec::ComputePool`，结果 post 回原 loop。

### 3. 允许的锁与 COW

领域数据不碰锁。允许的锁：路由表（仅创建期）· 进程生命周期 · 指标 atomics · API 派生尾窗 mutex · 配置 / 工具 / sandbox 的 COW 发布。热调一律复制当前快照再 CAS，禁止「拿空默认配置去换手」的静默重置。

**跨线程读只允许读"已发布的快照"，不允许读 loop 独占容器。** `Shard::sessions_`（会话表）、运行时内部字段、段存储的索引都只有一个写者线程；从 API / 其它 loop 直接查（哪怕是判 `!= nullptr`）都是 data race——Debug 下常常"看起来能跑"，因为读的是一个稳定指针或短时间窗口内没变。需要这类判定时必须建立**投影**：`exec::RcuKeySet`（有序 key 集合，COW + 原子快照，写侧 CAS）就是为此存在——驻留判定与实际投递走同一条路由纪律，两者不一致会立即表现为受理失败，而不是静默放行。

### 4. 阻塞纪律（硬规则）

- 跨节点线格式（`src/rpc/tcp.hpp`）：u32be 帧长 + 定长头（version/status/method_len/body_len）
  + method/body。超限/版本不符即刻断开（不为坏帧分配无界内存）；业务失败走 `status`，
  传输失败才是 Transport error——与 Local/Loop 契约逐字一致。
- TLS（`src/rpc/tls.cpp`）：用 OpenSSL + Boost.Asio `ssl::stream`（三方成熟实现），
  装配期建 ctx 一次、连接共享。主机名校验必须显式 `host_name_verification`——
  `verify_peer` 只验证书链、不验主机名。握手独立超时；失败即断开，不降级明文。
- 开放 API 速率/审计面（`src/api/api_guard.hpp`）：限流 = GCRA 单原子 CAS 状态（tat），
  按令牌指纹定容分桶；审计 = 定容环形 + 原子 `shared_ptr<const Entry>`（RCU 家族）。
  两者都无新锁/线程、内存装配期定容；审计剥 query 与凭据原文（安全面默认最小暴露）。
- 连接池（`src/rpc/tcp.hpp`）：每节点连接槽数由 `rpc_connections_per_node` 装配期定容，
  槽内 `timed_mutex` 只串行化"同一 io_context 的同步往返"（不跨 co_await、不自起线程）；
  优先复用已连接槽，全忙才有界等待 → `rpc:pool-busy`，不排队增长。出错即关 socket 并标断开，
  下次调用重连；传输层**不自动重放业务**（幂等性归业务）。
- 复制批量载荷（`src/replica`）：u32 count + (u32 len + `encode_envelope` 原文)*。每帧自带
  hash（`decode_envelope` 校验），截断/错位由长度与逐帧校验发现，不再叠 crc——链本身就是
  完整性证明。帧数上界 `kMaxBatchFrames` 在分配前挡住"4 字节 count 换巨量内存"的坏包。
- 串门凭据隔离（`src/visit/visit.hpp`）：访客令牌**不进 Auth 表**，只在独立定容 RCU 注册表
  里；`resolve` 同时校验指纹、会话绑定与到期（注入时钟）。公开场景切片只投影 canon +
  有界消息尾窗（E2.2 可见表同源），成员/角色/presence/内部事实一个都不外泄。回归摘要对
  seen_seqs 去重+升序后 sha256——"同一段历史同一指纹"，访问顺序不影响审计结论。
- 订阅账册（`src/billing/billing.hpp`）：订阅变更先落进程流事实再原子换手，启动从 seq=0
  逐条重放并核对 revision/整册指纹；计量槽装配期定容、单次 CAS 撑起 `quota.granted` 硬闸，
  读侧 RCU 无锁。父节点限额由子授予额求和 + headroom 推导，降档不得低于已消费+在途。
  无订阅主体 Bypass——商业面只管自己的账，不给陌生人加闸。
- 跨节点交接载荷（`src/session/handoff.cpp`）：状态字段序与 `digest_migratable` 同源，
  附可传输字段指纹（不含策略对象）+ 源侧完整指纹（含驱动身份）；事件流副本用段记录
  wire 附带，目标侧逐条验哈希 + `append_replicated` 验链。cutoff 必须指向流尾（out 事实
  自身 seq），漂移即拒。目标按身份表重建驱动后完整指纹必须与源侧逐字相同——这是
  "会话活着但没人说话"这道静默故障的唯一硬闸。
- 复制收包侧**验证而不重封链**（`SegmentStore::append_replicated`）：`write_batch` 是本存储
  作属主、按自己游标重封；复制路径必须验证（seq 显式连续、prev_hash 接上本地链头、hash
  与规范字节一致），否则两侧链一旦分叉，分歧会被"自愈"成两份各自合法、内容不同的副本。
  同类纪律：`fsync_tail=false` 只用于"回执不等于持久"的收包路径。
- reactor 线程零阻塞 IO：磁盘走 writer 车道，模型走网关异步通道，归档走归档线（预算表 `archive=1`，
  只在启用归档时存在；不借会话 loop（阻塞拍）、不借 api io（阻塞请求）、不借 compute 池（其契约是纯计算））；
  复制走复制线（预算表 `replica=1`，任一角色启用即有；发送追平与备份收口都在这一条线上）。
  收包的 rpc handler 跑在 api io 上，只做页缓存 append（不 fsync）——**io 线程上不做磁盘收口**，
  持久游标由复制线推进；这也是"回执 ≠ 持久"的代码形态。
- 限定等待完成后立即 cancel，无无界等待；
- 协程禁止捕获悬垂 lambda（Release 独有 SIGSEGV 的根因即捕获型协程 lambda 悬垂）；
- 派生层锁内只做内存操作，磁盘 IO 与 replay 一律在锁外；
- 可见性早于持久化：命令完成回执不得先于事实事件对外可见。

### 5. 可观测性与命名

事件名一律过去式，代码是唯一权威；新增事件须同步对外投影表（哪些下发、哪些脱敏、`target_seq` 之类载荷形态）。路由失配、被拒命令、降级原因都要有显式日志或指标，禁止静默 `continue`。

## 18 · 执行契约与验收

### 1. 三层隔离边界

1. **模型输出不可信** → ToolGate 三道闸（声明 / 策略 / 参数）；
2. **能力越权** → Gate 能力位 + 执行契约 `confine_path`；
3. **不可信外部代码 / 硬资源钳制** → 进程隔离（当前未接，触发条件见 §16.2）。

前两层在引擎内解决，不引入进程边界。

### 2. 执行契约

`Decision.policy` 必须随判定下传执行面；`confine_path` 做词法路径强制（区内 `..` 不误伤，越界拒绝），按 capability 位校验读写。若判定与执行脱节，安全闸就只是安全剧场——判定必须携带策略载荷。InProcess 工具显式允许但零能力；内置工具为微秒级纯函数，不做 offload。

### 3. 全链条阻塞审计

读路径只允许内存投影与段尾读；任何在 io 线程上的全链重放都必须改为 `read_tail` 或后台车道。命令 TTL 清扫按队首逐条摊平，禁止全表 `erase_if`。冷启动尾读在锁外完成，锁内只合并派生层。

### 4. 性能基线（CI 小规格，看相对变化）

| 负载 | p99 (µs) |
|---|---|
| logdb.append（批 64） | ~11,000 |
| codec.hash | ~204 |
| memory.recall（千册） | ~135 |
| wheel.advance（512 键） | ~3,300 |

Nightly 中规格：`memory.recall`（两万册）~1.9ms · `logdb.10k_events_s` ~8k events/s（Debug）· `trace.p99_delta` <5% · `trace.fired` ~240µs。

### 5. 测试体系

- **门禁**：模块三态（Wired / Dormant / Experimental）、线程与锁白名单、Values 字段台账、事件命名与对外投影；
- **黄金回放**：同输入事件流逐字节一致，重启不丢世界；
- **e2e**：API 全链（真 Beast 客户端）、1k 会话冒烟、D0 权威表、D1 建会话、D2 fork / discard / lineage；
- **反向验证**：门禁类改动必须配违规注入用例，断言「报错集合 == 预期集合」，不漏报、零误报。

当前全量：391 用例 / 22,297 断言全绿。
