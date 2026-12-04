# 14 · M2 工程规划（历史实施记录）

> **状态：已归档（2026-11-29）**。本文是 M2 实施期的批次计划与当时的审计快照，
> **不代表当前代码现状**。其中大量「现行缺陷」已在后续批次修复，
> 生产风险以 docs/16 为准；仍有效的设计语义修订已拆散至：
> - docs/00 §7（线程预算）
> - docs/02（canon 版本指针）
> - docs/07 §9（只读工具缓存）
> - docs/09（配额不变量）
> - docs/13（Gate A/B 确定性）
> 后续新增设计见 docs/15（BYOM 与非阻塞纪律）。

> **版本**：v2 · 2026-11-28 · 基于 HEAD `3de6eb7`（M1 收官，84 用例 / 9756 断言绿）
> **v2 变更**：合入两轮独立审查（代码核对 + 提案一致性）——修正 3 处审计错误、补 8 处遗漏
> 热点、暴露 1 个现行 bug（WS 重放自断连）与 1 个现行竞态（identity 线程 rehash）、
> P23 拆分前移、批次内容/验收/附录三方对齐、E 轨可行性细节（asio 1.38 / Beast 360 /
> spdlog 1.17 约束）全部落字。
> **输入**：《全提案整合版 v4》（P01–P36、C1–C13、N1–N6）+ 四项工程要求（spdlog 全量化、
> 单一数据源、少阻塞少锁且均摊 ≪ O(n)、不受 demo 约束的深度架构）。
> **立场**：四项要求按"超集"实现——不逐字迁就，全部落进统一工程轨道；与提案 §5 不采纳
> 清单合并执行。docs/00–13 仍为冻结设计 v1.0，本文是其上的工程演进计划，设计语义变更处
> 见 §4.1 标注表。

---

## 1. 现状审计（病灶清单，file:line 为证；v2 已逐条对码）

### 1.1 轴一：日志

| # | 现状 | 问题 |
|---|---|---|
| L1 | `src/log` 门面（OLY_LOG_* → spdlog），仅 4/63 个源文件使用（≈6%）：api/server、shard、session_runtime、log 头 | 黑盒清单：**identity、gateway、quota、memory、config、logdb、replay、app** + domain/exec/codec/events/core + session 内部（deliberation/prompt_board/scoring/replay/snapshot）【G】 |
| L2 | api 仅 3 条：`ws read end`（DEBUG，**每断连一条**）/`parse failed`/`subscribe denied`（WARN） | REST 零请求行；无延迟观测 |
| L3 | session_runtime：seq 回退 CRITICAL（:243）、on_commit 抛错 ERROR（:498）；shard：drain 失败 ERROR（:112） | 无拍延迟分布/批大小/队列水位观测 |
| L4 | log.cpp 同步 sink + `flush_on(warn)` | 磁盘 IO 在 loop 线程；**WARN 及以上同步 flush 文件恰好压在 api WARN 热路径上**（异步化须一并处理） |
| L5 | 无速率限制；调试期逐帧 JSON dump 类噪音已删但无纪律约束 | 回归风险在 |
| L6 | gateway：submit/pump/熔断开断/配额裁决零日志【G】；quota/memory/config/logdb/identity/replay/app 同【G】 | 07 §5"熔断状态运维可见"现为盲区 |

### 1.2 轴二：单一数据源 / 拷贝 / 格式

| # | 病灶 | 证据 | 后果 |
|---|---|---|---|
| D1 | 消息双源：`messages` 为 `(seq,text)`（domain.hpp:69），感知缓冲 `PerceivedMessage{seq,actor,text}`（autonomy.hpp:19） | 同一事实两份结构 | 恢复/回滚双份折叠；快照缺 actor → 锚前消息不回感知窗口（M0 已知简化） |
| D2 | **每次 replay = 2× O(链长) 全链解码 + 读路径写副作用**：`SegmentStore::open` → `scan_existing` 全链逐条解码校验（store.cpp:117-156，含段头 CRC 与 `create_directories` 副作用），`read_range` 再从创世段全链解码（store.cpp:335-371，`from_seq` 只跳收集不跳段） | server.cpp:404/427/549 三处调用 | GET /messages **与 GET /sessions/{id} 元数据**均 O(链长)/请求；且有 `erase(begin())` 的 O(limit²) 尾窗（server.cpp:426） |
| D3 | 事件→JSON 两处独立构造，**且已有实锤语义漂移**：publish 帧带 `kind` 字段、转发**全部**事件类型（server.cpp:211）；订阅重放不带 `kind`、只收 `message.appended/session.created`（server.cpp:555-559）——续传前后事件种类突变 | server.cpp | 字段+过滤双重漂移；单一投影必须同时统一 kind 过滤策略 |
| D4 | 幂等索引双表：`idem` + `cmds` + 每命令 `cmd_mu`（server.cpp:192-194，5 处加锁） | 双源 + 热路径锁 | 且**两表无淘汰、无界增长**（见 B13） |
| D5 | 配置双状态：驱动每拍从 `Effective` 同步 6 组字段到 `DeliberationConfig` 副本（deliberation.cpp:83-96） | 同步代码即多余拷贝 | 两份状态可漂移 |
| D6 | WS 订阅每次重开只读 store 全链重放 O(链长)/订阅者（叠 D2 的 2× 系数） | server.cpp:549 | 新订阅成本随世界历史线性涨 |
| D7 | memory 召回：每查询每条目重算码点 bigram + 全册线性扫（memory.cpp:211） | O(册)×P 角色×每拍 | 预计算缺失；**预计算必须取 overlay 后的 content**（Edit/Merge 换文本，memory.cpp:202-205），否则与打分不一致 |
| D8 | `quota::Ledger` 桶值跨线程裸读写——**现状为潜伏竞态而非现行 bug**（Gateway 尚未接线独立线程：`gateway::Domain` 全仓零实例化、oly-server 不建网关；reserve/settle/world_pressure 全在会话 loop 同步触发）。但 **E3.2 网关协程化接线瞬间即成真** | gateway.cpp:152/183/203 | 修复合入须与 E3.2 同批（见 E3.4 前置） |

### 1.3 轴三：阻塞 / 锁 / 均摊复杂度

| # | 病灶 | 现状 | 与目标差距 |
|---|---|---|---|
| B1 | logdb append 在会话 loop：fwrite+fflush（fsync 默认关，生产必开；Win = `_commit`）（store.cpp:323-327） | 组提交窗口无独立执行者 | 极大 IO 下整 loop 卡写盘 |
| B2 | gateway provider 同步调用在会话 loop（deliberation.cpp:196-197 同步 submit+pump；gateway.hpp:51 注释自证未协程化） | 真实 HTTP 供应商将阻塞拍 | M1 遗留 |
| B3 | **api 全部连接共享一个 io 线程**（server.cpp:735 单 jthread） | **与 D2 组合 = 全局队头阻塞：一次 REST 重放冻结全部 WS 连接** | 吞吐瓶颈 + 队头阻塞 |
| B4 | publish 在会话 loop 上做 JSON 序列化 + 双锁扇出（impl.mu + 每连接 conn->mu，server.cpp:203-239） | 热路径背负展示层 | 锁在每事件×每订阅者路径 |
| B5 | snapshot_now 同步写盘（snapshot.cpp:61-85 fopen/fwrite/fflush） | 拍上卡文件 IO | — |
| B6 | cmd_mu 每命令互斥（会话 loop record 经 sink 写、REST 读） | 跨线程锁在命令状态路径 | 见 E2.3 语义取舍 |
| B7 | **现行竞态（非潜伏）**：identity 分片协程跑在独立 identity_pool_ 线程（api server.cpp:686 绑定），`add_principal/add_persona/create_session` 为 `emplace`——**会 rehash**（domain.cpp:74/84/85）；`AddMember/SetRole` 为节点内变异（不 rehash 但仍竞态）；会话 loop 直读 `registry_->session/persona/principal`（session_runtime.cpp:187/241/263、deliberation.cpp:101） | 结构性数据竞争 | bootstrap 后的运行时身份变更即触发 |
| B8 | `snapshot_now` 之外的命令触发阻塞读：**rollback 在 admit_and_apply 内同步 `read_range(0, target+1)` 全链读**（session_runtime.cpp:420） | B1/B5 未覆盖此形态 | 回滚命令卡拍 O(链长) |
| B9 | 锁清单补遗：`Auth::resolve` 每请求 `scoped_lock`（auth.hpp:28-40）；`SessionRouter::loop_of` 每次跨 loop post `shared_lock`（session_router.cpp:18-24） | 每请求热路径锁 | E3.4 RCU 家族补位 |
| B10 | Gateway 内部状态（lanes_/breaker_/counters）跨线程裸读：`saturation()` 每 patch 从会话 loop 读（deliberation.cpp:91；gateway.cpp:214-227 无同步） | **与 D8 同性质：E3.2 接线瞬间成真** | 须与 E3.2 同批修 |
| B11 | **无界增长三处**：`seen_` 幂等集只增不减（session_runtime.cpp:127/136，recover 全量回灌）；api `idem/cmds` 无淘汰；`Shard::beat_ms_` 每拍 push 永不裁剪（≈7MB/天/分片 @100ms 拍） | 资源随运行时长线性涨 | 违反"资源不随规模过涨" |
| B12 | append 路径每事件重复编码 3 次：`canonical_bytes` 估尺寸 → `seal`→`chain_hash(canonical_bytes)` → `encode_envelope` 内部再算（store.cpp:294/307-308、envelope.cpp:29-33） | 会话 loop CPU 浪费 | writer-lane 改造时合并 |
| B13 | 均摊复杂度现状：publish O(事件×订阅者) 在热 loop；subscribe O(链长)×2；recall O(册)；GET O(链长)；**另有现行 bug**：订阅重放 kReplayLimit=10000 ≫ ws_outbound_capacity=256，无节奏 post——**历史 >255 帧的流，新订阅必然被当慢消费者断开**（server.cpp:40/151-158/549-563） | 见 §1.5 | 全面冲突 |

### 1.4 现行缺陷清单（非优化项，随最近批修复）

| # | 缺陷 | 修复归属 |
|---|---|---|
| F1 | WS 订阅重放自断连（B13）：重放帧无节奏、触发慢消费者断开 | **M2-3**（E2.5 前置：重放分帧 yield、重放帧独立水位不触发断开）——缓存优化前先修 |
| F2 | identity 线程 rehash 竞态（B7） | **M2-3**（registry 冻结/RCU）；过渡期 M2-2 起约束"运行时身份变更只经身份分片受理、registry 直写路径废弃" |
| F3 | identity 快照消费链断裂：`bootstrap_host` 取一次 `snapshot()` → Shard move → Runtime 再拷（server.cpp:698、shard.cpp:28、session_runtime.cpp:50/104）——**运行期 publish 的新快照永远到不了已运行会话**（权限检查只用固定副本，session_runtime.cpp:267-280） | **M2-3**：会话侧改持原子快照源 + 黄金用例"运行时 POST /v1/personas 后既有会话权限可见"（并入 E3.4 前置，与 §5 风险 4 的回放场景合并验收） |

### 1.5 轴四：深度架构（提案 v4 缺口）

提案 §1.3 七缺口未动；**P10/P21/P25/P30 四条纪律先行项未落地——它们是后续所有工程批的验收工具，必须最先**。P23（分层持久性）与 P20（版本治理）是单源改造的前置：P20 随快照 v2 进 M2-1；P23 核心接口随 M2-2 writer-lane、完整层随 M2-4（见 §3，v2 修正原"两者都是 M2-1 前置"的粗表述）。

---

## 2. 工程轨道（四轴 → 五条轨道）

### E1 观测轨道（轴一）

- **E1.1 异步日志**：spdlog 1.17 async——**手动构造 thread_pool**（默认 `async_factory` 共享单例池，不满足"全局一池 + 多模块 logger"；队列有界 + `async_overflow_policy::overrun_oldest` + 溢出计数，**不阻塞 loop**）；**ERROR 级同步旁路**无开箱件——按级别分流自定义 sink（ERROR 直接同步 sink，其余走异步池）；`flush_on(warn)` 随异步化移除（flush 责任移交 writer 线）；运行时级别热调：**M2-0 仅支持随配置装载设定，M2-1 P03 落地后开热调**。
- **E1.2 模块化 logger**：`oly.{api,session,gateway,identity,quota,memory,config,logdb,replay,app}`；`OLY_LOG_*` 宏改为绑定 logger 对象（现为直通 spdlog 自由函数）；pattern 无自定义上下文槽位——**tick/sid/seq 一律走宏参数逐条携带**（不指望 pattern 注入）。
- **E1.3 黑盒填装**（每模块 3–8 条，全 `key=value` 字段）：identity 变更受理/publish 版本；gateway submit 裁决/pump 完成/熔断转移/换号冷却；quota reserve 拒绝（每 key 1/N 采样）/settle-release 汇总；memory submit/review/publish/recall 零命中原因（TRACE）；config admit verdict/ContentId；logdb 段滚动；replay recover 各阶段耗时；api 请求行（DEBUG）/WS 订阅断开（DEBUG）/扇出丢弃（WARN 限速）；session 拍耗时（TRACE 逐拍，**数据源 = beat_ms_ 改有界环形**，DEBUG 周期 p99 汇报）/批大小/背景道丢弃。
- **E1.4 纪律**（进 E4 门禁）：热路径 = TRACE；生命周期 = DEBUG；denial/降级 = WARN（带 code）；不变量违例 = ERROR（同步旁路，不丢）；**禁止逐帧/逐事件正文 dump**；高频日志过 token-bucket 限速器。
- **验收**：黑盒清单归零；nightly L3 基准开/关 TRACE 的 p99 差 < 5%；异步队列溢出计数可观测；ERROR 旁路在队列满时仍落盘。

### E2 单源轨道（轴二）

- **E2.1 消息单源**：`messages` 升格 `Msg{seq, actor, text}`；感知缓冲退化为索引区间；快照 v2（含 actor）+ **P20 版本治理同批**（相邻 upcaster，v1 快照可读）；`recover` 回灌路径同步改（session_runtime.cpp:104-109）；v1 夹具在 test_snapshot_replay.cpp，兼容窗成立。
- **E2.2 事件→外投影唯一函数**：`event_to_json(envelope)`——**同时统一 kind 字段与类型过滤策略**（修 D3 的双重漂移），publish 与订阅重放共用；REST GET /messages 与 GET /sessions/{id} 改读内存投影（O(limit)，倒序收集替代 `erase(begin())` 的 O(limit²)）；段存储仅服务恢复/审计/订阅补齐。
- **E2.3 命令状态单索引**：`idem`+`cmds` 合一（key → shared CmdStatus）；**语义取舍显式化**：REST 受理的 provisional 登记（"受理即 accepted"）在 api 线程——若移入会话 loop，POST→commit 之间 GET /commands 返回 unknown。选型：保留 api 侧 provisional 写（双写者）+ 状态推进单写者，**或** 引入 `unknown=pending` API 契约。读路径 RCU 快照（E3.4）。验收可检形态：静态检查 `cmd_mu` 引用清零。
- **E2.4 配置单源**：驱动删除每拍同步，直读 `Effective`；`DeliberationConfig` 只留私有动态态与注入指针。**与 P11 的关系落字**：`CompiledGatewayConfig`（ContentId 键）= `config::Effective` 的**派生缓存**（N2 可重建），`atomic_store` 按网关 loop 发布——不是第二配置源。
- **E2.5 订阅重放缓存**：**前置 = F1 重放节奏化修复**（分帧 co_await yield、重放帧独立水位）；api 侧按流维护有界 seq 索引（环形，容量 = kReplayLimit）——派生层（N2 可删可重建），**字节预算须入 P25 资源表**（O(会话数 × 10000 × payload) 不是免费的）；只读 SegmentStore 缓存兜底旧段；SegmentStore 补段索引/随机读（跳过 `from_seq` 前的全链解码）。
- **E2.6 召回预计算**：View 发布时按 (persona, owner) 分册索引 + **overlay 后 content** 的 bigram 预计算 + importance 预排序；recall = 分册内 O(命中窗)。
- **验收**：全仓唯一 event_to_json；`PerceivedMessage` 独立存储删除；`cmd_mu` 静态清零；快照 v1 经 upcaster 读入等价（P24 Gate B 形态首验）；无界状态治理：`seen_`（窗口化/容量上限）、`idem/cmds`（TTL+容量）、`beat_ms_`（环形）全部落 M2-1 验收。

### E3 并发轨道（轴三）

- **E3.1 writer-lane（组提交 + fsync 摊销）**：writer 线 ×1（P25 预算表项）；会话 loop 把批 move 进有界 experimental channel（`async_send` + `use_awaitable`，满即协作挂起——asio 1.38 支持，已核对 basic_channel.hpp:382）；writer 组提交 + `fsync_on_commit=true` 真实开；**完成回调回 loop 才 on_commit（先持久后可见语义不变，05 §3）**。语义面变化清单（验收逐条）：① `drain()` 与 `Shard::on_beat`（plain std::function 回调，beat_loop 不可挂起）改协程化形态——中等工作量，显式列支；② `committed_seq()` 与快照 seq 锚读取时序后移；③ 黄金回放"提交即断言"的断言点后移到完成回调；④ append 编码合并（canonical_bytes 一次生成复用，修 B12）；⑤ **rollback 全链读异步化**（读车道或以快照/投影兜底，修 B8）。
- **E3.2 gateway 协程化**（M1 遗留清偿 + 两项同批前置）：① **quota 分片原子桶（修 D8）与 Gateway 状态跨线程发布（修 B10）必须与本项同批**——网关接线独立 loop 的瞬间，裸读竞态即成真；② gateway 域 loop 从零接线（`gateway::Domain` 已备零调用）；③ P12 取消矩阵（**cancellation_slot 全仓零使用，从零起步**；超时矩阵：WS 空闲/队列等待/deadline/TTFB/流内空闲/总预算；统一取消链：断连/pause → cancel → 退预留 → `decision.attempt{cancelled}`；**已推 chunk 后失败不伪造完成**）——"流内空闲"需第一个流式 provider 适配器（FakeProvider 无流），工作量显式列支；④ submit/pump → awaitable + reply channel；会话 loop 只 `co_await`；⑤ P33 cheap 判定挂 P2 车道。
- **E3.3 api io 池**：单 jthread → io_context 池（acceptor 独占 + 连接按序散列分片）。**Beast 360 约束**：ws 流执行器 = 底层 socket 执行器，**重绑必须发生在握手前**（accept → 原生句柄重挂目标 io → 目标 io 上 async_accept），握手后不可迁移——连接分片键 = 连接序号，不做连接迁移；stop 顺序按池逆序（现 server.cpp:736-746 顺序重排）。线程预算表（P25）：`N 会话 + G 网关 + 1 writer + A api + 1 bg(日志) `，compute/sandbox/admin 预留行（P16 启用沙箱时演进）；总数固定、启动断言打印。
- **E3.4 RCU 家族**（每项前置已核对）：
  - conns 注册表：`atomic<shared_ptr<const vector<…>>>`，读 O(1)；重建 O(n) 低频（连接增删），基准盯重建延迟分布；
  - 命令状态 index：同法（E2.3 语义选型先行）；
  - **auth token 表与 SessionRouter 表**（B9）补进 RCU 家族；
  - registry 冻结/RCU（修 F2）：**前置 = F3 快照消费链修复**（会话持原子快照源），registry 主表 bootstrap 后只读（节点稳定存储或 COW）；运行时成员/角色变更一律经身份分片 → 原子快照落权限；
  - **quota 原子桶（修 D8）**：**选型决策先写明**——reserve 是"世界桶成功 + 主体桶失败需回滚"的两桶事务（quota.cpp:73-95），两个独立原子计数表达不了预扣-回滚一致性；二选一：per-key 小结构 CAS，或**保留单写者 + 原子快照读**（读侧 O(1)、写侧仍在网关 loop 单写者）。倾向后者（简单且写侧天然串行），M2-2 落码前定稿。
- **E3.5 扇出出站**：会话 loop 只 move Envelope 进出站通道（O(1)，满即丢计数）；序列化与派发移 api 侧消费协程。**分工落字**：subs 归 api 侧（`stream → 连接集` 二级索引，扇出按索引不广播）；`Sub.next_seq` 游标推进随 subs 迁移；per-conn channel `try_send` 满即丢语义现成。
- **均摊复杂度验收表**（写死；P30 分层归属见批纪律）：

| 路径 | 现状 | 目标（均摊） |
|---|---|---|
| 事件提交（会话 loop） | O(批) + 写盘阻塞 + 每事件 3 次编码 | O(批) 入队 1 次编码，无阻塞；fsync 组提交摊销 |
| publish（会话 loop） | O(订阅者)×双锁 + JSON | O(1) move 入站 |
| 扇出（api 侧） | — | O(订阅者)，有界可丢弃，与 p99 解耦 |
| WS 订阅 | O(链长)×2 + 自断连 bug | O(增量窗口)，修复 F1 |
| REST GET | O(链长)×2 + O(limit²) 尾窗 | O(limit) |
| memory recall | O(全册)×每查询重算 bigram | O(分册命中窗)，预计算 |
| quota / 驱动配置读 | 裸读（潜伏竞态）/每拍同步 | O(1) 原子 / 直读指针 |
| 线程数 | api 单线程裸奔 | 常数预算表，1k→100k 曲线平坦（P30 L1） |

### E4 纪律轨道（P10/P21/P25 + 反向测试）

- 硬禁令 CI：`src/` 禁 `std::thread/std::async/block_on/sleep_for`（**白名单先行登记：tests 全目录、server_main.cpp:82 main 保活循环**）；新锁须登记白名单（路径+类型）；外部 `co_await` 必带超时与 cancellation_slot；启动断言线程预算。**豁免形态**：beat_loop 依赖 io 停止触发的 async_wait 取消（beat_pump.hpp:26-30），门禁措辞豁免该形态。
- 反向测试框架（P21）：每门禁"违规注入必红 + 合规形态零误报"；黄金回放反向测试（旧产物跑新断言按预测原因红）。
- 门禁先行：E4 是 E1–E3/E5 各批的验收工具，最先落地。

### E5 深度架构轨道（轴四 = 提案 v4 采纳执行）

- 采纳序见 §3；不采纳遵循提案 §5（solo 会话、per-user 时钟 loop、VSA 替换内核、Zep 重图进热路径、Letta 自改 core 等维持原裁决）。
- "不完全迁就"的显式裁决：
  - **不做**一次性全仓协程化——按 E3 分批；无 IO 纯函数保持同步（打分内核 <1µs 纪律不动）；
  - **保留** bootstrap 期互斥（配置装载、ACL 预写）——只清零运行时热路径锁；
  - **均摊 ≪ O(n) 的边界写明**：每事件 O(1)（会话侧）、扇出 O(订阅者)（api 侧，有界可丢弃）、每查询 O(窗口)——扇出与查询的 O(订阅者/窗口) 是语义必需，不强行归零；
  - **不引第三方 tracing 框架**——P19 带界追踪自研 span + spdlog 字段惯例，M3 视需要换型。

---

## 3. 重排后的路线图（M2 系列 8 批）

原则不变：每批黄金全绿 + 可回放断言验收；快迭代纪律（oly_fast，只建受影响 target，批末全量一次）；M2 分段里程碑（M2-3 后、M2-7 后）合并推送。**P30 基准分层归属**：CI 小规格（每批必跑）/ nightly 中规格（L3 在飞决策、L4 10k events/s、TRACE 开关 p99 差）/ 发布门禁全规格（L1 100k WS、L4 200k events/s、L5 多凭据）。

| 批 | 内容（提案映射） | 轨道 | 关键验收 |
|---|---|---|---|
| **M2-0 工程地基** | E4 门禁（P10/P21/P25，含白名单登记与豁免形态）+ E1 全部（异步 spdlog 手动池 + ERROR 旁路 + 黑盒填装 L1–L6 清零）+ P30 五层基准骨架 + P19 带界追踪骨架（span 有界 + truncated 标记） | E1、E4 | 黑盒清零；违规注入必红、合规零误报；线程预算断言；基线曲线落盘；TRACE 开/关 p99 差 < 5%（nightly L3） |
| **M2-1 单源化** | E2.1–E2.4 + 快照 v2 + P20 格式版本治理（writer/finalized/released 三记录 + 相邻 upcaster）+ P03 配置白名单/dump 视图（供 E1.1 级别热调）+ B11 无界状态治理（seen_ 窗口化、idem/cmds TTL+容量、beat_ms_ 环形化） | E2 | E2 验收全项；v1 快照 upcaster 等价（Gate B 形态首验）；`cmd_mu` 静态清零；`oly dump-config` 与 board_manifest ContentId 一致；越界/非法类型/None 清除三用例 |
| **M2-2 异步 IO** | E3.1 writer-lane（含 B8 rollback 读异步化、B12 编码合并、"drain ≠ 已提交"语义清单）+ **P23 核心**（tier 分类 + writer `append(tier)` + durable/shadow 判定表）+ E3.2 gateway 协程化 + P12 取消矩阵 + **D8/B10 同批前置（quota 单写者+原子快照读选型落码、Gateway 状态发布）** + E3.3 api io 池 + P33 cheap 判定 | E3 | fsync 开启下 nightly L4（10k events/s 起步）拍耗时 p99 增幅 < 10%（fsync 关 vs 开）；writer 通道挂起时长有上界断言；P12 故障注入矩阵逐项断言（含取消退预留）；P0 永不丢；cheap 判定失败回退纯数值且回放绿；被 @ 必过 cheap（风险 13 旁路） |
| **M2-3 无锁读** | **F1 修复（重放节奏化）** + **F2/F3 修复（registry 冻结 + identity 原子快照消费链）** + E3.4 RCU 家族（conns/命令状态/auth/router）+ E3.5 扇出出站（stream→连接集二级索引）+ E2.5 订阅缓存（含段索引/随机读）+ E2.6 召回预计算 + P11 编译不可变网关快照 | E3、E2 | 均摊验收表全项；TSan 过；F1 回归：>255 帧历史流订阅不断连；F3 黄金：运行时加成员后既有会话权限可见；重建延迟分布入 nightly L1/L3 |
| **M2-4 记忆目标态** | **P23 完整层**（shadow TTL/GC + explain `shadow_pruned` + 事件预算断言）+ P35 双时态字段（confidence/observed_seq/supersedes/superseded_by）+ ADD-only 失效链 + P04 轮级装配 + 工具配对修复 + P06 定点化融合（0.3/0.4/0.1/0.1/0.1，Q16.16）+ P34 pre_turn 注入 + 衰减三细节 + P36 数值闸门 + P08 模型可见即已记录（prepared 默认 shadow）+ P05 压缩/surface replace + P07 能力净化 | E5 | P04 三不变量（地板槽 token 不降/工具成对/当前轮保留）；P08 kill-9 重放同一 seq 板字节一致 + 关闭态旧回放绿；P05 kill-9 遗留锁恢复 + 回滚后 effective_view 一致；P07 三档 Provider stats 一致；P06/P35 打乱顺序 TopK 不变 + 二级判据关闭时回放逐字节一致；N4 作用域硬过滤先于融合 + 零泄露；N2 派生索引删库重建逐位一致；P34 回滚按同一 manifest 重建；P24 Gate A/B 双层门禁（**P22 落地前 artifact_set_hash 取常量空占位，P22 后种子扩全重基线**）；Q16.16 后 τ_base/沉默采样率重校准；记忆四指标不降；自建黄金集 recall@5/MRR/clean 进 CI |
| **M2-5 准入与网关资源** | P01 准入管线对象化（固定顺序 + 每请求配置快照）+ P09 分片 RCU 凭据池 + 重试决策矩阵 + P15 工具三道闸口 + P27 只读缓存（受控开关）+ P28 配额租约再平衡 + P19 五态错误观测 | E5 | P01 每阶段 denial 恰一次；P09 429/5xx/auth/**network** 各 100 次注入矩阵 + **p99 与 key 数无关（nightly L5）**；P15 A–F 六场景 + 散文引用回归 + 坏调用零入队；P27 100 次同调用命中一致 + 任一失效事件后不命中；P28 父 100/两子各 50、A 借 30 → B 仍 ≥50 + 租约过期自动归还 |
| **M2-6 生命周期** | P13 turn/step 生命周期 + inbox 边界 + P31 presence.mode（**结构性排除，不开一人会话，成员恒 ≥2**）+ P32 用户时钟三层解耦 + P14 宿主级排程 + **P22 制品热重载（flag 控制、回放期禁用；批内 P22 先于 P02）** + P02 可逆注册 seam | E5 | P13 pause/step/inject/rollback 四场景全链 + 取消后 recorded 无半截结果；P22 重载 50 次**零断连零丢失** + 旧 artifact_set_hash 逐字节重放 + 坏制品自动回滚 **< 1s**；P31 四断言（成员恒 ≥2 / solo 不在 attention 候选集 / 漂移可重放 / 被 @ 切换入 explain）——**24h 黄金用注入时钟虚拟加速回放进 CI**；P32 `set_rate(4)→pause→step(3)→resume→fast_forward(2d)` 全序列 + 时钟冲突 Admin 拒绝 + **快进零模型调用** + 线程数不随变速增长；P14 时钟跳跃/重启投递一致 + 读任务不唤醒会话 |
| **M2-7 开放面** | fork/flatten + 沙盒试演（祖先链记忆过滤接 P35）+ P17 技能目录 + P16 逐调用沙箱 fail-closed + P18 严格 API 契约 + P29 契约分层（冻结 stable）+ P26 canon.switch（默认关闭）+ PG tierer + 多节点通道复用 + **提案 §6 M2 三无编号项**（关系路派生索引 = P35 可选路、LLM 批化抽取进 P3、Reflection 层） | E5 | 分叉推演可撤回 + flatten 校验 + 祖先链过滤；P16 full/partial/unavailable 三后端 fail-closed + 崩溃指数退避熔断（**Windows partial 策略默认拒绝**，风险 3）；P17 provider 超时恢复/同名按层胜出/无路径泄露；P26 切换前后 30 轮 provenance 不变 + 两模式回放绿 + 24h 漂移断言（风险 9）；P18 非 owner Peer 零会话激活；P29 stable 契约测试 100%；**MCP 往返限 background/P3 车道**（风险 5） |

M3 生态按 docs/13 原序 + 提案 §6 M3 行执行（市场/审核流复用 P17/P20/P22；Visit 复用 P18 先 decide；P30 全规格作发布闸门）。

**批次纪律**：每批交付 = 代码 + 黄金/单测 + 门禁更新 + 基准曲线对比一行入 README；批末本地提交，M2 分段里程碑合并推送。

---

## 4. 与提案 v4 的差异说明（重排理由）

### 4.1 设计语义变更标注表（对 docs/00–13 的显式修订）

> 本表是**历史源**。五条修订均已拆入对应专题文档（docs/00 §7、02、07 §9、09、13），
> 以各专题文档为准；本文保留原表只为说明修订来由。

| 冻结文本 | 变更 | 依据 |
|---|---|---|
| docs/13 §2"同种子同输入 → 事件流逐字节一致" | 限定为**同版本**逐字节一致（Gate A）；跨版本走语义等价（Gate B：相同 durable 关键字段集 + 相同消息投影序列 + 相同终态，允许 shadow 差异） | 提案 C3 / P24 |
| docs/00 §5"线程数 = 核数" | 固定**分层预算表**（E3.3/P25），禁随会话数/QPS 增长 | 提案 C4 / P25 |
| docs/07 §7"不做语义回复缓存" | 收窄：只读工具结果可缓存（pure_readonly + provenance + 失效联动） | 提案 C6 / P27 |
| docs/09 §2"Σ children ≤ self_limit 硬不变量" | 改 `allocated + leased_inflight ≤ self`；borrow 带过期归还 | 提案 C7 / P28 |
| docs/02 §4"改世界观只能 fork" | 新增 canon.switch 版本指针（默认关闭） | 提案 C5 / P26 |

### 4.2 重排理由（v2 补全）

1. **E4 纪律轨道最前**：四轴工程要求本质是并发与资源纪律改造，无门禁与基准则后续批无法验收"不阻塞、不异常占用"。
2. **E2 单源化（M2-1）在记忆目标态（M2-4）之前**：P35 双时态字段直接落在 `Msg` 单源与快照 v2 之上（`observed_seq` 同 seq 域）。
3. **P23 拆分前移**（v2 修正）：核心接口（tier 判定 + `append(tier)`）是 E3.1 writer-lane 的直接依赖，随 M2-2；完整层（shadow GC/explain 边界）随 M2-4 与 P08 同批（提案 §6"先于 P08"满足）。
4. **P33 随 M2-2**（P2 车道协程化是其执行前提），比提案 §6 晚一位——功能让位于轨道。
5. **P01→M2-5、P27→M2-5**：准入管线重构与凭据池/工具闸口同批避免双改；P27 依赖工具 manifest（P15）与失效联动（canon/卡片/回滚）先就位。
6. **P03→M2-1**：E1.1 级别热调的管理面依赖。
7. **P13/P31/P32 生命周期批（M2-6）**：产品语义批不阻塞工程轨道；"与 24h 无人值守黄金同步"约束保留在该批验收。
8. **提案 §6 M2 行三个无编号项**（关系路派生索引 / LLM 批化抽取进 P3 / Reflection 层）：排入 **M2-7**（依赖 P35 双时态与 P3 车道就位）；若 M2-7 体量超限则 Reflection 移 M3 首批，理由随批注记。
9. 原提案"M1 里程碑"标注已失效（M1 已收官于 `3de6eb7`）；提案基于 `2b53434` 快照，本文基线更新——条目语义以提案 §4 为准、批次以本表为准。

---

## 5. 风险与开放问题

### 5.1 工程风险（本轮新增）

1. **writer-lane 语义面**："drain 返回 ≠ 已提交"波及 `committed_seq()`/快照锚/黄金断言时序——验收清单已列 E3.1④；API"写后立即读"在持久前不可见，契约文档写明。
2. **RCU 重建成本**：conns/命令状态重建 O(n) 低频（连接增删/命令落定），nightly 盯重建延迟分布。
3. **E2.5 索引字节预算**：O(会话数 × 10000 × payload)——容量参数化 + 入 P25 资源表，超预算降容量优先于降功能。
4. **quota 两桶事务选型**（E3.4）：倾向"单写者 + 原子快照读"，M2-2 落码前定稿并记录否决项。
5. **E3.2 工作量 underestimated 风险**：cancellation_slot 与流式 provider 均从零起步——M2-2 允许 P12 矩阵的"流内空闲"项随首个流式适配器顺延至 M2-5，其余项不延。
6. **api io 池握手后不可迁移**：连接分片键 = 序号；迁移协议（多节点）前不做连接漂移。

### 5.2 提案 §7 风险吸收对照

| 提案风险 | 吸收位置 |
|---|---|
| 1 事件膨胀 | §5.3/E5（prepared 默认 shadow，L4 基准断言） |
| 2 跨 Provider 稳定性 | M2-4 验收（P07 三档 stats；黄金回放钉死确定性 FakeProvider） |
| 3 Windows partial enforcement | M2-7 P16 验收旁注（默认拒绝） |
| 4 client_aborted 记账 | 开放问题：断连后仍记账但标 `client_aborted`，产品确认项 |
| 5 MCP 击穿 p99 | M2-7 批注（限 background/P3） |
| 6 配置热更须经命令事件 | E1.1/E2.4 互证：P22 activation 是唯一合法内存替换路径 |
| 7 热重载复杂度 | M2-6 验收（flag + 单 scope 串行 + 回放期禁用 + 回滚 < 1s） |
| 8 shadow GC 审计预期 | M2-4 P23 完整层（explain `shadow_pruned:true`，窗口外不编造） |
| 9 canon.switch 漂移 | M2-7 验收（默认关闭 + 24h 漂移断言） |
| 10 定点化重校准 | M2-4 验收（Q16.16 后 τ_base/沉默采样率在黄金回放内重校） |
| 11 独处 ≠ 少说话 | M2-6 P31 验收（结构性排除候选集，非降权） |
| 12 时钟权限 escalation | M2-6 P32 验收（Admin 门禁 + 快进零模型调用） |
| 13 cheap 假阴性 | M2-2 验收（被 @ 必过 cheap 旁路） |
| 14 注入位置 × 回滚 | M2-4 P34 验收（回滚按同一 board_manifest 重建） |
| 15 基准可比性 | M2-4 P36（自建黄金集，外部分数只作相对回归） |

---

## 6. 附录：提案 → 批次总映射（反向索引 v2）

P01→M2-5；P02→M2-6；P03→M2-1；P04→M2-4；P05→M2-4；P06→M2-4；P07→M2-4；P08→M2-4；P09→M2-5；P10→M2-0；P11→M2-3；P12→M2-2；P13→M2-6；P14→M2-6；P15→M2-5；P16→M2-7；P17→M2-7；P18→M2-7；P19→M2-0（骨架）/M2-5（五态错误）；P20→M2-1；P21→M2-0；P22→M2-6（**批内先于 P02**）；P23→**M2-2（核心）/ M2-4（完整，先于 P08）**；P24→M2-4（Gate B 形态首验在 M2-1；`artifact_set_hash` 占位语义至 P22 落地）；P25→M2-0；P26→M2-7；P27→M2-5；P28→M2-5（依赖 P11 四层变量池的世界预算层于 M2-3 就位——提案"与 P11 同步"按依赖前置序满足）；P29→M2-7；P30→M2-0；P31→M2-6；P32→M2-6；P33→M2-2；P34→M2-4；P35→M2-4；P36→M2-4。

**依赖注记**：① P23↔P08 批内顺序（M2-4 内容行序）；② P22 先于 P02/P16/P17（P16/P17 在 M2-7，晚于 M2-6 ✓）；③ P28↔P11 见上；④ P24 噪声种子的 `artifact_set_hash` 依赖 P22（M2-6）——M2-4 执法期取常量空占位，P22 落地后种子扩全、Gate A 重基线；⑤ M2-1 "Gate B 形态首验"（upcaster 等价）与 M2-4 起全面执法的分工。
