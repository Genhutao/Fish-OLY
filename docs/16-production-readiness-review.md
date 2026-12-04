# 16 · 生产就绪审查（冗余 · 阻塞 · 上限 · 包袱）

> 状态：审查报告，2026-11-29。所有结论均带 file:line 取证。
> 本文同时承担 14 号文档中「审计结论」的历史归档——14 号文档后续只保留为实施记录，
> 其仍有效的设计语义修订已拆散入 docs/00/02/07/09/13。
>
> **执行顺序已迁出**：本文 §7 清单保留为遗留项档案；自 2026-12-01 起，
> 改造的权威计划是 `18-performance-concurrency-plan.md`（含并发/全链条视角与 Wave 0–5）。

## 0. 审查方法与判定口径

- 四个维度并行取证：冗余数据与格式、热路径阻塞/锁/资源、锁死上限、包袱与过期文档；
- 判定口径：**热路径** = 每请求/每拍/每事件经过的代码；停机、引导、测试直连不算热路径；
- 对 14 号文档的每条“现行缺陷”逐一回查代码，区分「已修复」「部分修复」「仍存在」。

## 0.1 当前真实剩余（2026-12-04 逐条核实，优先读这一节）

本文写于 2026-11-29，其后多轮改造已修掉大部分条目。**核实后仍成立的只有下表几项**；
其余 R/L/P 段落保留为「原始取证 + 修复结论」的存档。**不要照着标题直接开工**——
多个标题里的"仍存在"已是过期描述（正文已标已修），照它改会重复劳动甚至改错。

| 项 | 现状 | 性质 |
|---|---|---|
| R6 身份主表双源 | `IdentitySnapshot.sessions` 恒空，权限裁决常驻"注册表兜底"分支 | **需架构裁决**（会话主表归谁 = D0） |
| L1 会话迁移 | `SessionRouter` 生产零引用；分片数在部署期定容，改配置即错路由 | 大工程，需单独排期 |
| L3 身份域单片 | 固定 `create(1)`，身份变更吞吐单点 | 中工程（身份路由改造） |
| P7 ERROR 同步旁路 | err+ 在调用线程直写（文件 sink 内部锁），不变量违例必达的**有意取舍** | 洪峰下有热点 |
| P2 `fan_mu` / L7 防御上限 | 有意保留（低频锁、安全上界） | 不需要改 |

已核实**已修**、不必再看正文标题的：R1、R2（尾窗缓解）、R3、R7、R8（canon 历史）、
R9、R10、R11、P3、P5、P6、P8、P9（同步 IO）、L2、L5、L6。

**2026-12-05 本轮已清八项**（每项都有正向验收；详见 docs/18 §5.7 R13–R17）：

| 项 | 结论 | 形态 |
|---|---|---|
| P1 首次读在 io 线程 | ✅ `SegmentStore::read_tail`：按批次索引**倒着**走，首读只解码尾部若干批 | 记录预算与旧路径对齐（≤ kReplayLimit），消耗尽即回退全链 |
| P4 cmd 清扫 | ✅ 队首逐条常驻扫（每次 ≤ 64 条），不再全表 `erase_if` | 总成本不变，尖峰被摊平 |
| L4 剩余 | ✅ writer `group_max` 可配（`OLY_WRITER_GROUP_MAX`）；`credential_pool` 写时已是构造参数 | 参数化收尾 |
| R5 upcaster 淘汰窗口 | ✅ 头注写明判据与动作；load 命中旧版发 `session.snapshot.upcast` WARN | 淘汰从"永远留着"变成"有取证渠道" |
| R4 配置字段映射 | ✅ `apply_effective_values` 唯一映射点 + 字段台账用例（`test_values_mapping`） | 字段数变化会直接报错 |
| R9 零调用 `*_name()` | ✅ 6 个（artifact ×3 / schedule ×2 / seam ×1）已删 | 所属模块生产零消费者，接线时按需重建 |
| R10 记忆册落盘 | ✅ `memory::save/load_memory_dump` + `Store::export_entries/adopt/covered_seq` | 纯加速：缺失/损坏/旧版一律退回重放 |
| — 记忆写者成组发布 | ✅ `MemoryWriter` 一次排空所有在卷工作后只 publish 一次 | 启动期 N 会话的 O(N²) 整册重制 → O(1) 次 |

**同批次后续取证又挖出两个真缺陷**（都是"测试路径全绿、生产路径静默失效"型）：

1. **异步 tick 漏了记忆面三件事**（`session_runtime.cpp`）：生产分片走 `async_on_tick`，
   而 `maybe_reflect` / `flush_pending_reviews` / `now_ms_` 只挂在同步 `on_tick` 上。
   结果：运行期记忆增量在真实服务里**完全不触发**，R10 的落盘加速永远没有输入。
   同步测试（含 `test_reflection_runtime`）全绿，因为测试驱动的是另一条路径。
   已修：两路径逐字同构；新增 `test_async_tick_memory` 走 `co_await async_on_tick` 钉死。
2. **`Server::stop()` 非幂等**：`main` 显式 `stop()` 后析构还会再调一次，
   停机快照/记忆册各写两遍，`host_->quiesce()` 与池 `stop()` 也重入。
   已修：`std::atomic<bool> stopped_` 在 `stop()` 入口 exchange 早退。

运维面补了一条 `mem attach sid=... msgs=N full_windows=N` INFO：此前"记忆面静默不工作"
与"真的没有历史"在日志上完全一样，无法从外部区分。


## 1. 结论摘要

| 维度 | 结论 | 严重度 |
|---|---|---|
| 冗余数据源 | 身份主表双源、配置权重四份镜像、presence 五份、canon 四种形态；**会话元数据快路径已修（R1，O(1) 读 registry）** | 中 |
| 冗余格式 | **单事件规范编码已合并为一次（R11）**；三种 64 位键字节序相反；快照 upcaster 是必要冗余 | 中 |
| 热路径阻塞 | 网关同步 provider 已改造、publish 零订阅者跳过序列化（P3）；API io 线程仍同步扫段（R5/P5 部分）、ERROR 日志同步旁路、writer 组提交固定 2ms | 中 |
| 锁死上限 | 会话迁移未实现（SessionRouter 生产零引用）、网关域水平扩展是假的、Envelope 不可热调；**入口 loop/io 数已 env 参数化** | 高 |
| 包袱代码 | 源码 TODO 已清零；多数新模块生产消费者为零；14 号文档大量条目已过期 | 高 |
| 文档体系 | 14 号文档混杂计划/审计/设计修订；5 份专题文档缺失仍有效的语义修订 | 高 |

### 0.1 本轮已修的真 bug（审查过程中取证并修复）

| # | 问题 | 位置 | 修复 |
|---|---|---|---|
| FIX-1 | `Registry::bind` 的 CAS 重试循环内 `std::move(client_id/box)`，并发重试会插入空 key 与空 outbox | `src/remote/src/remote.cpp:29-53` | 改为每轮从原值复制 |
| FIX-2 | `recover_session` 未接 `d.writer` / `d.post_to_loop`，恢复会话退到默认 writer 车道且完成不回本 loop | `src/session/src/shard.cpp:89-96` | 与 `create_session` 同套装配 |
| FIX-3 | WS 重复 subscribe 无去重，`subs` 随请求线性增长并放大每帧扇出 | `src/api/src/server.cpp:840` | 按 sid 查重，重复则更新游标 |
| FIX-4 | `load_latest_snapshot` 对不存在的快照目录返回 IO 错误，导致**从未拍过快照的会话无法重启恢复** | `src/session/src/snapshot.cpp:146` | 目录不存在视为「无快照」→ 全量重放 |
| FIX-5 | REST 消息尾窗仅由启动后 `on_commit` 增量构建，老会话重启后首条新消息创建 key 即遮蔽历史消息 | `src/api/src/server.cpp` | 首次读从日志重建并按 seq 合并去重（`tail_rebuilt_` 标记一次） |

修复后全量（含 A-EX deadline、R9 尾窗回归）14902 断言 / 267 用例绿。

**构建效率修复**：`CMakePresets.json` 的三个 buildPreset 原未设 `jobs`，
`cmake --build` 默认 `-j1` 串行驱动 Ninja——16 核机器上 CPU 几乎空闲、单次编译约 6 分钟。
加 `"jobs": 0`（按硬件并发）后降至约 38 秒。`build/oly_fast.bat` 另加 `--parallel` 双保险
（该脚本在忽略目录内，并行化的入库保证来自预设）。

## 2. 冗余数据源与数据格式

### 2.1 已修复（14 号文档记录但现状不同）

- **D1 消息双源**：`PerceivedMessage` 已删除，感知窗口直接引用 `domain::Msg`
  （`src/domain/domain.hpp:94`）。14 号文档的 D1 已过期。
- **D4/D11 幂等双表无界**：`sweep_cmds_()` 已实现 TTL + FIFO 清扫
  （`src/api/src/server.cpp:398-413`），`seen_` 有 `kSeenCap=8192`
  （`src/session/src/session_runtime.cpp:208-210`）。已修复。
- **D5 配置双状态**：驱动每拍从 `Effective` 组装 `DeliberationConfig`，
  是**每拍栈上重建**（`deliberation.cpp` prepare），无持久双源。已可接受。
- **D2 全链解码**：`SegmentStore::read_range` 已有批次索引快路径
  （`src/logdb/src/store.cpp:370+`，`index_` + `upper_bound`），
  `build_index()` 与 `index_batches()` 已落地（`store.hpp:63`）。部分修复。

### 2.2 历史取证（逐条标注状态；当前真实剩余只看 §0.1）

**R1 `GET /sessions/{id}` 每次从创世全链扫描**（高）——**已修（本段为原始取证存档）**
- 原状：`replay(*sid, 0, kReplayLimit)` 只为取第一条 `session.created`。
- 现状：直接读 `registry.Session`（领域状态唯一持有者，canon/members/head_seq 实时
  维护），O(1)。语义也更准（返回 canon 切换/成员变更后的当前态，而非创世态）。
  代码注释即以 "R1：" 标注该修复。

**R2 `GET /messages` 尾部取末 N 条仍全链扫**（中）——**已缓解（尾窗），首次读仍重放一次**
- 原状：每次 `replay(sid, 0, kReplayLimit)` 再 `erase(begin())` 取末尾。
- 现状：R9 引入 `msg_tail_` 尾窗镜像，命中即 O(limit) 倒序取；只有**会话首次读**
  重建尾窗时重放一次（`tail_rebuilt_` 每会话只标记一次），之后不再扫。
  已修（R13）：段存储 `read_tail` 按批次索引倒走，首读不再全链解码；
  尾窗未命中时回退 `read_range`，成本上界与旧路径相同。

**R3 事件编码每事件重复计算三次**（中）——**已修（同 R11，本段为存档）**
- 原状：`canonical_bytes` 估尺寸 → `seal`/`chain_hash(canonical_bytes)` →
  `encode_envelope` 内部再算一次。
- 现状：见 R11（`encode_envelope(env, canonical)` 重载复用同一次规范编码）。

**R4 配置副本仍在每拍重建**（低，**已收口**：`apply_effective_values` 唯一映射点 + 字段台账用例）
- `DeliberationConfig` 每拍栈上组装是可接受的（无持久双源），
  但 `config::Values ↔ DeliberationConfig` 字段映射是手写逐字段拷贝，
  加字段时易漏。建议加 compile-time 字段清单或统一的 view 结构。

**R5 快照 upcaster 链冗余**（保留，**已补淘汰窗口**：头注判据 + `session.snapshot.upcast` WARN）
- `snapshot` v1/v2/v3 相邻 upcaster 是**必要的历史兼容冗余**，不建议合并；
  但需在文档中标注淘汰窗口（当前缺失）。

**R6 身份主表双源 + 快照缺会话**（高）
- `Server::registry_`（`api/server.hpp:66`）与 `identity::Shard::registry_`
  （`identity/shard.hpp:98`）在引导期分别灌入同一批主体/角色
  （`app/server_main.cpp:61-76`）；会话只写入前者，`CreateSessionCmd` 从未 post 给身份分片；
  `IdentitySnapshot.sessions` 因此恒空，权限裁决的「快照优先、注册表兜底」双路径
  （`session_runtime.cpp:731-736`）实际常驻兜底分支。
- 建议：唯一持有者 = 身份分片；Server 侧引导后冻结；补 `CreateSessionCmd` 或
  删掉快照里的 sessions 并加「snapshot 必须含本会话」断言。

**R7 配置权重四份镜像 + 预算两份且未接线**（高，**已修 R22**）
- 修复（R22）：`DeliberationConfig::budgets` 承接 `config::Values::budgets`，每拍随配置
  快照取用，并**真正传入** `assemble_board`（此前调用点连参数都没给，配置面预算对行为
  零影响，`content_id` 却会变——"同 id 同行为"是假话）。地板/上限仍由 `clamp_budgets`
  统一裁决，配置不得击穿 Identity/Output 地板。反向验证：撤掉传参 → Recent/Memory
  落位 18/15 不变 → 用例按预测红。
- 权重镜像此前已收敛（`AttentionWeights` 即 `config::Weights` 别名）。

- `config::Weights` → `config::Values::weights`/`Patch::weights` →
  `session::AttentionWeights` → `DeliberationConfig::weights`，每拍逐字段拷贝 8 个数
  （`deliberation.cpp:93-95`）。
- 上述两项均已收口（R22/R2）：预算随配置快照传入 `assemble_board`，
  `AttentionWeights` 改为 `config::Weights` 别名。保留本段原始取证只为解释
  「为什么 content_id 一度说谎」——同 id 不同行为的根因是配置未下传执行面。

**R8 canon 四种形态 + presence 五份**（高，**canon 指针历史已修 R23；其余取证后判定不需要改**）
- canon 指针历史（**已修 R23**）：`recover` 此前只从最终 canon 构造 `Pointer`，`history`
  为空 → `effective_at(旧 seq)` 对所有 seq 都返回最新 canon，**回看历史等于篡改叙事**；
  且 `apply_switch` 的位点递增校验形同虚设（可回写更早 at_seq）。修法：`replay` 折
  `session.created` 取初始 canon、折 `canon.switched` 累积完整历史（`Recovered::canon_initial`
  + `canon_history`），`Pointer::restore` 校验严格递增后整批复原；切换位点随载荷携带
  （尾字节追加 `u64`，旧事件退化为 `e.seq-1`）。
- `Replayed` 全流读（`replay.cpp` 的 `read_range(0, …)`）**不是缺陷**：幂等集与 config
  补丁必须折全流（04 §5 跨重启恰一次判定、回滚剔除），这是语义要求，不是遗漏；
  presence 折叠是**纯赋值**（`r.presence[key] = Presence{...}`），快照叠加 + 全量折叠
  幂等，重复只付 CPU 不产生错值。→ 改 `read_range(snap.seq+1, …)` 会让幂等集缺锚前
  命令，反而引入"重启后可重复提交"的真 bug。**不采纳该建议。**
- `world_ref` **已接线（R24）**：`DeliberationDriver::world_ref_of` 从 `ctx.session->canon`
  派生（`sha256(canon)`），缓存按 canon 字符串比较失效。语义由 `docs/09:31` 已定——
  「世界 = 同 canon 会话族」——故不存在"两选一"：切换 canon 即换世界、预算周期重置，
  这是定义而非副作用；显式注入 `cfg.world_ref` 仍优先（测试/直连可钉死）；空 canon = nil
  旁路（不把"没写世界观"的会话合并成一个假世界）。值同时进 `DecisionTrace::world_ref`
  （归因原料，不只是喂网关）。

**R9 REST 消息尾窗重启后静默截断**（高，**已修 FIX-5**）
- `msg_tail_`（`server.cpp:329`）由提交事件增量构建，重启后只含新事件；
  REST 只在 key 完全缺失时才回退日志（`server.cpp:617-643`），老会话重启后
  第一条新消息创建 key 即遮蔽历史——`GET /messages` 静默截断。
- 修复：首次读时从日志重建尾窗，与增量部分按 seq 合并去重（不能直接清空 tail，
  长会话事件数超过 `kReplayLimit` 时 replay 覆盖不到近期消息）；`tail_rebuilt_`
  标记每会话只重建一次。两段 Server e2e 回归（历史+增量同时可见）。
- 附带取证（**已订正**）：撤回事件 `message.recalled` 已实现——`session_runtime.cpp`
  产生、`replay.cpp` 记入 `recalled_seqs`、WS 对外帧带 `target_seq`（docs/10 §6）。
  本条原始取证"全仓无产生处"是当时的快照，现已过期。REST 历史端点是否要带
  recalled 标记仍属待定（docs/22）。

**R10 三种 64 位键字节序相反**（高）——**已收敛（§6.9）**
- 原状：`UlidId::key()` 小端前 8 字节（`id.hpp:31-37`），
  `domain::ulid_key` 大端左移（`domain.hpp:195-201`），
  `SessionRuntime::key` 又手写一遍大端（`session_runtime.cpp:33-39`）。
- 取证结论修正：逐处穷举消费者后确认**各体系内部自洽、无跨用**——配额台账
  `principal_key`/`world_key` 全程只喂小端 `.key()`；注册表/ACL/msg_tail/drift
  全程只喂大端 `ulid_key`；会话分片/轮式定时器全程只用 `SessionRuntime::key()`。
  故**不是活 bug**，而是"多份镜像必然漂移"的结构隐患（同 R2 类）。
- 处置：两种字节序**都保留**（各自语义正当——LE 用于不要求保序的散列键，
  BE 用于需键序==字节序的轮式遍历），但把实现收敛为 `core/id.hpp` 的唯一对
  `le64_key` / `be64_key`；`UlidId::key`、`ContentId::key`、`domain::ulid_key`
  （保留为转发别名）、`SessionRuntime::key` 四处全部转发。
- 钉死：`tests/unit/test_key_order.cpp` 六用例 20 断言——两序取值各自正确、
  互为字节反转、四派生键逐位一致、nil 恒 0、BE 保序/LE 反序反证。
  反向验证已做：把 `SessionRuntime::key` 改回手写小端 → `== kBe` 断言变红
  （实测 `0x0807060504030201`，预期 `0x0102030405060708`）。

**R11 单事件规范编码 4–5 次**（高）——**已修（本段为原始取证存档）**
- 原状：`emit_fact` seal → store 覆写 prev_hash 再 seal → `encode_envelope` 再算
  `canonical_bytes` → `decode_envelope` 校验再算 → tier 镜像又算。
- 现状：`store.cpp` 的 append 路径改为 `encode_envelope(env, canonical)` 重载，
  seal 与编码**共用同一次** `canonical_bytes`（代码注释即以 "R11：" 标注）。
  剩余：`decode_envelope` 的校验重算属读侧（无法省——校验就是要重算），
  tier 镜像复用同一批字节。

## 3. 热路径阻塞、锁与资源

### 3.1 已修复

- **B1/B5 logdb 同步写、snapshot 同步写**：writer 车道已落地
  （`src/exec/include/oly/exec/writer_lane.hpp`），`SessionRuntime::drain` 默认走
  异步提交 + `run_ready_completions()` 轮询；`block` 形态只在测试直连
  （`session_runtime.cpp:1314`），`quiesce` 只在停机（`:1371`）。**热路径无阻塞**。
- **B2 网关同步 provider**：本轮已改造，`LLMProvider::begin/take/abort` +
  `kMaxInflight=256` 在途表；`pump()` 先 `poll_inflight()` 非阻塞领取。
- **L4 日志同步 flush**：`src/log/src/log.cpp` 已用 spdlog async_logger +
  `RoutingSink` 分流（`log.cpp:22-60`）。已修复。
- **B3 单 io 线程**：`cfg.api_io_threads` 已参数化（`server.cpp:975`）。已修复。
- **B13 WS 重放自断连**：已分帧 yield + `kReplayCap=1024` 独立水位
  （`server.cpp:801-820`）。已修复。
- **B11 无界增长**：见 2.1，已加界。

### 3.2 历史取证（逐条标注状态；当前真实剩余只看 §0.1）

**P1 `GET /sessions/{id}` / `GET /messages` 全链扫描在 api io 线程**——**已收口（R13）**
- 元数据读已为 O(1)（R1，直读 registry）；消息首读改走
  `SegmentStore::read_tail`（按批次索引倒走，只解码尾部若干批），
  不再从创世解码到 `kReplayLimit`；之后的读走尾窗镜像 O(limit)。
- 14 号文档承诺的「api 侧按流环形索引（E2.5）」未单独建立，而是用了更短的路：
  尾读不需要完整循环索引，只需批次边界（已有，E2.5 落地于段存储）。
- 残留界限：`?before_seq=` 要求看很久以前的页时，仍在走尾窗/全量回退（深史分页
  属新读面，不是这条的范围）。

**P2 `fan_mu` 扇出索引锁**（低，保留）
- 证据：`server.cpp:266` `std::mutex fan_mu`，`fan_attach/detach` 在订阅/断连时加锁
  （`:274/:285/:297`），**不在每事件扇出路径**。
- 判定：订阅是低频操作，锁粒度可接受；不建议为它引入 RCU 复杂度。

**P3 事件 JSON 序列化在会话 loop**（中）
- `on_commit_` 由 writer 回投到会话 loop 执行（`complete_batch`），
  其中 `publish` 做 `event_to_json` + 扇出。若订阅者多，这是 O(事件×订阅者) 在会话 loop。
- 建议：序列化下沉到 api io 线程（只投 `EventEnvelope` 引用或拷贝），
  会话 loop 只做领域状态收口。

**P4 cmd 表清扫是 O(n) 的偶发尖峰**（低，**已修 R14**：队首逐条常驻扫，每次 ≤64 条）
- `sweep_cmds_()` 里 `std::erase_if(cmds, ...)` 是全表扫（`server.cpp:401`），
  虽然只在超容量时触发，但 4096 条 × 60 次/秒的写路径会造成周期性抖动。
- 建议：TTL 轮转分桶，避免全表 erase_if。

**P5 API io 线程同步扫段（A1，高）——open 已缓存，io 线程内执行仍在**
- 原状：`replay()` 每次调用都 `SegmentStore::open`（扫目录 + 逐条解码 + 建索引），
  `GET /sessions/{id}`、消息兜底、WS subscribe 都在 api io 线程上做。
- 已修部分：`replay_stores_`（`atomic<shared_ptr<const ReplayStores>>`，CAS COW）按
  sid 缓存已打开的 store；命中即 `read_range`，不再二次 open。
  **缓存安全性已核**：`read_range` 每次 `list_segments(dir_)` 重新列目录并顺序读到
  EOF，所以①新追加批次可见②轮转后的新段可见；陈旧索引只多付解码成本，不截断。
- 已修（R13）：首读取 `read_tail`，不再全链重放；后续读走尾窗镜像。
  `replay()` 保留给需要全流的语义（幂等集 / 配置补丁 / 回滚），它仍在 io 线程，
  但这是**语义要求**，不是性能遗漏（见 R8 的同类辨析）。

**P6 fsync 实际未启用（D1，高）——已修（§6 注册表；本段为原始取证存档）**
- 原状：`fsync_on_commit = false`，全仓无处置真；`sync()` 只 `fflush`。
- 现状：`StoreOptions::fsync_on_commit` 默认 **true**，`sync_file` 返回 fsync 错误而非
  `(void)` 丢弃；writer 组提交把 fsync 纳入聚合窗。断电演练契约已固化为用例
  （半写拒绝 / 截尾修复）。本段仅存档"曾经的声明与实际不符"这一事实。

**P7 ERROR 同步旁路日志（L1，中，有意取舍）**
- `log.cpp:36-40`：ERROR 及以上直接在调用线程 `s->log(msg)`，
  经 spdlog 的 mt sink 内部锁写文件。这在 io/loop 线程上是真同步 IO。
- 判定：这是「不变量违例必达」的**有意设计**，但生产环境 ERROR 若频繁
  （如坏 BYOM 客户端），会造成热点。建议：ERROR 旁路改独立有界队列 +
  单独 writer，仍保证不丢（队列满时降级为 stderr 直写）。

**P8 writer 车道固定 2ms 聚合 + 单槽背压（S1/S2，中高）——"永久被挡"原判有误**
- 聚合窗：`coalesce_ms` 默认 2ms，且**只在队列空闲时**才等（有积压立即成组），
  不是"每批固定挂起 2ms"。参数在 `WriterLane::Options` 里，可注入。
- 单槽背压：`in_flight_` 确为单槽；但"完成通知丢失 → 永久被挡"**不成立**——
  `drain_impl` 开头调 `run_ready_completions()`，轮询 `slot->done` 收束。
  只要会话还在收命令（tick 泵在跑），下一拍必然收束。
- **已补测试（R26）**：`test_drain_polling.cpp` 用"post 被丢弃"模拟通知丢失，
  钉住四条判据（镜像不推进 / 数据已落盘 / 下拍收束 / 单槽可再受理）。
  反向验证：删掉 `run_ready_completions()` → `0 == 1` 按预测红。
  仍在：`done` 依赖 writer 线程存活；writer 整体卡死时轮询也救不了（属进程健康，
  需独立看门狗，不在单会话层解决）。`coalesce_ms` / 容量 / `group_max` 已从
  `ServerConfig` 注入（L4 + R15），本句旧状态作废。

**P9 门禁盲区（高）——同步 IO 已覆盖（R25），其中一条原判有误**
- `gate_scan.hpp` 已覆盖 `std::jthread`（与 `std::thread` 同禁）。
- **纠正**：原建议把 `std::atomic<std::shared_ptr>` 纳入盲区是**误判**——它是本仓显式的
  RCU 读侧无锁快照模式（auth/gateway/memory/sandbox/quota 等 14 处），禁它等于禁掉
  无锁读，把正确设计当成违规。真正的盲区是「同步 IO 没人管」，不是「原子快照」。
- **已加令牌（R25）**：`std::fopen(` / `std::fwrite(` / `std::fread(` / `std::fflush(` /
  `fsync(` / `_commit(`——在 loop/io 线程直接落盘会绕过 writer 车道的组提交与背压。
  白名单只登记 `src/logdb/src/store.cpp`（段存储唯一 IO 属主）与
  `src/session/src/snapshot.cpp`（快照单写者线程调用）。反向用例：注入三连
  fopen/fwrite/fsync 必红（3 条命中）；反向验证：删一条白名单 → 自检报
  `stray fsync( at src/logdb/src/store.cpp:34`。
- 仍待办：`std::future::wait`（形态太泛，需先定可判据的写法）、spdlog sink 内部锁
  （第三方，只能人工登记）、tests 目录不在扫描范围（有意，避免测试夹具被误伤）。

## 4. 锁死上限的架构

| 常量 | 位置 | 性质 | 建议 |
|---|---|---|---|
| `kMailboxSlots=1024` | `remote.hpp:45` | BYOM 同时在途上限，**直接锁死吞吐** | 参数化，按客户端数配置 |
| `kOutboxCapacity=64` | `remote.hpp:49` | 每客户端待下发队列，慢客户端会被拒 | 参数化，与客户端协商 |
| `kMaxInflight=256` | `gateway.hpp:325` | 网关每分片异步在途上限 | 参数化（编译快照） |
| ~~`kShards=8`~~ | `credential_pool.hpp` | 已改为构造参数（§6.5） | 已完成 |
| `kReplayLimit=10000` | `server.cpp` | 全流读预算；首读已走 `read_tail`（R13） | 保留：幂等集/回滚语义仍需全流 |
| ~~`kGroupMax=64`~~ | `writer_lane.hpp` | 已改为 `Options::group_max`（R15） | 已完成 |
| `kSeenCap=8192` | `session_runtime.hpp:87` | 幂等窗口；超出后重投递视同新命令 | 有意为之，文档标注 |
| `kMaxDepth=8` | `lineage.hpp:39` | fork 链深上限（03 §4 默认） | 有意为之，配置可覆盖 |
| `kWriterThreads=1` | `log.cpp:26` | 日志 writer 线数，P25 预算表登记 | 有意为之 |

**L1 会话迁移协议未实现**（高）
- `shard.hpp:12` 注释称「会话迁移（01 §1）随 M1」，但代码中无迁移路径；
  `shard.hpp:181-183` `shard_for = key % shards_.size()` 硬路由；
  `shard.cpp:181` 对迁移中的竞态直接 `continue` 丢命令。
- `SessionRouter::bind/rebind/unbind/loop_of`（`exec/session_router.hpp:18-42`）
  造好了但**生产零引用**（仅 `tests/unit/test_session_router.cpp` 使用）。
- 影响：会话被永久绑定到取模分片，无法缩容/再平衡/故障转移；
  分片数必须在部署期定容，否则改配置即全量会话错路由。
- 建议：Host 接入 `SessionRouter`，用 `rebind` 原子改绑替代取模；
  或在文档中显式声明「分片数不可变」并移除 `SessionRouter` 包袱。

**L2 网关域水平扩展是假的（高）——已修（R19/C1；本段为原始取证存档）**
- 原状：`loop_count=1` 默认、单一 Gateway、`publish_compiled` 固定 post 到 `at(0)`。
- 现状：`Domain::create` 按 `loop_count` **每 loop 一个 Gateway**，`publish_compiled`
  广播到全部 loop；`gateway_at(key)`/`gateway_for(key)` 提供与 Shard 同纪律的取模路由；
  `OLY_GATEWAY_LOOPS` 从装配注入。C1 的配额册在各实例间共享（配额是全局资源）。

**L3 身份域固定单片**（中）
- `identity/shard.hpp:5`「M0 单片，多片路由属 M1」未兑现；
  `server.cpp:964` 固定 `create(1)`、`at(0)`。身份变更吞吐单点。

**L4 入口和 WriterLane 容量硬编码**（高）
- `src/app/src/server_main.cpp:46-48`：`session_loops=2 / api_io_threads=2 / tick=100ms`
  写死在入口，非 env/CLI 注入。
- `writer_lane.hpp:56-57,166`：`capacity=128 / coalesce_ms=2 / kGroupMax=64`，
  `server.cpp:967` 用默认构造——生产无法注入。全进程单一 store_writer 线。
- `gateway/credential_pool.hpp:85` `kShards=8` 编译期固定。
- `log.cpp:25-26` 日志队列 8192 / writer=1 固定。
- 建议：`ServerConfig` 暴露上述 Options，从 env/CLI 注入。

**L5 配置包络 Envelope 不可热调**（高）——**已参数化（§6.11）**
- 原状：`config.hpp:87-97` 的 `k_max=8 / cooldown_max=20 / recall_max=16 / 地板 0.12/0.60`
  是 `Envelope` 的成员默认值；`config.cpp:118,255-258` 的 `clamp/finalize/merge`
  内部一律写死 `Envelope{}`，`session_runtime.cpp:844` 预检同样写死——注入面为零。
- 处置：`merge`/`finalize` 增可选 `Envelope` 参数（默认 `Envelope{}`，既有调用点零改动）；
  `SessionRuntime::Deps` 与 `Shard::Deps`/`Host::Deps` 增 `envelope` 字段透传；
  `SessionRuntime` 存 `envelope_`，**预检与 finalize 共用同一份**。
- 剩余：运营下发通道（进程流 / platform blob 解析到 `Envelope`）仍属装配层，未做。

**L6 网关编译快照换型点存在但未接线**（中）——**已接线（R28）**
- 原状：`CompiledConfig` 换手已实现，但 `src/app`/`src/api` 不创建 `Domain`、
  不调 `publish_compiled`，`lane_depth` / `BreakerConfig` 生产不可调。
- 现状：`Domain` 由 `server_main` 创建，`set_gateway_config_sink` 注入广播口
  （注入时立即下发一次，保证网关与 `Server::gw_compiled_` 一致）；`lane_depth`
  已可配——`OLY_GW_LANE_P0..P3` 装配期注入，`PATCH /v1/config` 的
  `gw_lane_p0..p3` 热调，`GET /v1/config` 读面返回。
- **顺带修掉一个静默回滚缺陷**：`apply_gateway_caps` 旧实现每次
  `make_shared<CompiledConfig>()` 只填 `max_inflight`/`max_switch`，`lane_depth`
  与 `breaker` 回落默认值——"改了一个旋钮，另一个被改了"。现改为基于当前快照
  COW（`atomic<shared_ptr<const CompiledConfig>>` 为唯一真相源，取代原先三个
  各自漂移的原子成员）。反向验证：还原旧实现 → 车道被打回 `{64,32,128,256}`，
  用例按预测红（`test_gateway_caps.cpp`）。
- **熔断阈值也已接线（R29）**：`window` / `fail_ratio` / `cooldown_ms` 走同一 COW
  通道——`OLY_GW_BREAKER_WINDOW`、`OLY_GW_BREAKER_FAIL_PCT`（百分数，避免浮点 env 解析）、
  `OLY_GW_BREAKER_COOLDOWN_MS` 装配期注入；`PATCH /v1/config` 的
  `gw_breaker_window` / `gw_breaker_fail_ratio` / `gw_breaker_cooldown_ms` 热调；
  `GET /v1/config` 返回当前阈值。
- 补丁结构：`apply_gateway_caps` 改收 `GatewayCapsPatch`（optional 字段），
  保留两参/三参重载转发。理由：字段会继续长，位置参数超过 4 个就会出现
  "哪个是哪个"的调用错误。
- 校验细节：`fail_ratio` 用 `!(r >= 0 && r <= 1)` 而非 `r < 0 || r > 1`——后者对
  NaN 全为假，NaN 会静默穿过校验，之后失败率比较恒假 → 熔断永不触发。
  反向验证：注释掉 `next->breaker.window` 赋值 → 热调断言按预测红（24 ≠ 32）。
- **归因键已接（R30）**：`CompiledConfig::source` 此前是零读写的占位字段，注释写
  "= Effective.content_id"却从无人填。现改为 `sha256(规范化 Caps)`（`gateway_source`）：
  同配置同字节 → 同 ContentId，任一字段变 → 变（含热调）。
  **刻意不借用 `config::Effective::content_id`**：那是会话语义参数
  （tau/weights/budgets）的归因键，与网关资源上限不是同一组参数——用它标 Caps 会让
  "两份不同 `lane_depth` 得到同一个 source"，归因变成假的，比没有归因更糟。
  反向验证：指纹漏掉 lane/breaker → "改字段 source 必变"按预测红。
- 仍未做：`config::Values` 与网关 Caps 的**参数面统一**（当前 Caps 由 `ServerConfig`
  承接，Values 只管会话语义）。这不是漏接，是两者本属不同参数域；若将来要把网关
  资源上限也纳入运营下发，再引入一份 `GatewayValues` 并复用同一归因机制。

**L7 防御性上限（保留，不建议参数化）**
`kSeenCap=8192`（幂等窗）、`kPerceiveWindow=64`、`BeatRing kCap=1024`、
`kMaxDepth`（域 32 / 谱系 8）、`kMaxReplyBytes=256KB`（不可信输入）、
`trace kMaxSteps=16`、`sandbox` 退避 100ms–30s、`reflection kQueueCap=1024`、
`artifact kHistoryCap=64`、`clock kMaxRateMilli=64×`——均为防无界内存/防环/安全上界，
保留并在文档标注即可。

## 5. 包袱代码与过期测试/接口

### 5.1 生产消费者为零的模块

统计 `src/<m>/` 之外引用 `oly/<m>/` 的生产源文件数：

| 模块 | 外部生产者 | 判定 |
|---|---|---|
| seam | 0 | 仅测试；可逆注册 seam 未接宿主 |
| sandbox | 已接 | 工具执行强制点（18 §5.8/§5.14）；进程后端仍 fail-closed（有意） |
| lineage | 0 | 仅测试；fork/flatten 未接 api |
| reflection | 已接 | 语义并入会话反思（18 §5.6）；独立 `ReflectionHost` 仍零消费者 |
| tier | 0 | 仅测试；PG tierer 未接归档流 |
| rpc | 0 | 仅测试；通道复用未接 Transport |
| remote | 1 | 网关已接，api 面未接 |
| schedule | 0 | 仅测试；`*_name()` 枚举转字符串已删（R9） |
| artifact | 0 | 仅测试；`*_name()` 已删（R9） |
| skill | 1 | ToolHost 已接目录就绪性 |
| quota | 1 | 网关/准入已接 |

**判定**：这些不是“死代码”——它们是已落码但**未接线**的能力。包袱在于
“文档称已落码即完成”，实际生产路径不可用。处置：为每个模块列出接线点清单，
纳入后续批次；或将长期不接线的模块移入 `experimental/`。

### 5.2 过期测试与接口

- 源码 TODO/FIXME 实际为 **0**（唯一 grep 命中是 `seg-XXXXXXXX.log` 文件名占位符）。
- `test_archive.cpp → test_tier.cpp` 改名已完成（`42b1859`），无残留。
- 14 号文档列的多数“现行缺陷”已修复，但文档仍以现状口吻留存（见 2.1/3.1）。

### 5.3 文档体系问题（高）

- `docs/14-m2-engineering-plan.md` 混杂四类内容：
  ① 历史审计（§1）、② 实施计划（§2-3）、③ **仍有效的设计修订**（§4.1）、
  ④ 风险与索引（§5-6）。
- §4.1 的 5 条设计语义修订**已拆入** docs/00/02/07/09/13（各文档末尾
  「工程修订（原 14 号文档 §4.1 拆入）」段）：
  - 同种子逐字节一致限定为同版本（Gate A/B）→ 应入 docs/13
  - 线程预算表替代「线程数=核数」→ 应入 docs/00
  - 只读工具结果可缓存 → 应入 docs/07
  - 配额树不变量改为 `allocated + leased_inflight ≤ self` → 应入 docs/09
  - canon.switch 版本指针 → 应入 docs/02
- 历史后果（已消除）：拆分前读者看 docs/00–13 得到的是 v1.0 语义；
  拆分后以各专题文档的「工程修订」段为准，docs/14 §4.1 仅作历史源。

## 6. 改造优先级

> 下方 §6.1–§6.13 是**历史批次存档**（每批的原始取证与反向验证）。
> 当前状态以 §0.1 与 §7 为准；不要按这些小节的标题判断现存缺口。

1. **P0 性能**：R1/P1（会话元数据索引 + REST 读索引）；
2. **P0 正确性**：FIX-4（无快照目录无法恢复）与 FIX-5（尾窗重启截断）已修并有回归；
3. **P1 非阻塞**：P3（JSON 序列化下沉）、R3（事件编码三遍合一）；
4. **P1 上限参数化**：BYOM 三个常量、网关 kMaxInflight、凭据池分片；
5. **P2 文档**：拆散 14 号文档，把 §4.1 融入专题文档；
6. **P2 接线**：按 5.1 清单逐模块接线或归档。

### 6.1 第二批改造完成记录

| 项 | 处置 | 验证 |
|---|---|---|
| R1 会话元数据 O(链长) 读 | `GET /sessions/{id}` 改读 `registry.Session`（唯一持有者，`head_seq` 在 `emit_fact` 实时递增），O(1) 零读盘；返回当前态（canon 切换/成员变更后真实状态）比创建时快照更优；同时消除 created 事件与 registry 的冗余 | 全量绿 |
| P3 publish 零订阅者序列化 | 先取扇出目标，空则直接返回——此前无条件 `event_to_json` + `bj::serialize`（会话 loop 线程分配、与 io 争用），绝大多数事件无订阅者 | 全量绿 |
| R11 事件规范编码单次化 | `seal_with_canonical` + `encode_envelope(e, canonical)` 重载，store 批量写每条只算一次 canonical（此前 seal 与 encode 各算一遍） | 哈希链 golden 全绿、逐字节兼容 |
| S2 in_flight 超时回收 | **无需改造，原判过期**：`run_ready_completions()`（`session_runtime.cpp:1255/1356`）已在每拍 drain 入口轮询 `slot->done`（writer 置位），notify 的 post 丢失也能收束 | 取证确认 |
| 入口 loop/io 参数化 | `OLY_SESSION_LOOPS` / `OLY_API_IO_THREADS` / `OLY_TICK_MS` 环境注入（带范围校验），默认仍 2/2/100ms | 编译绿 |
| BYOM 上限参数化 | 主要项已参数化：`Broker(slots=kMailboxSlots)` 构造可配；`kOutboxCapacity`/`kMaxReplyBytes` 是防御性上界，保留编译期常量 | 取证确认 |

### 6.2 第三批改造完成记录（锁竞争消除专场）

| 项 | 处置 | 验证 |
|---|---|---|
| P5 replay 缓存只读 store | 此前每次 `replay` 都 `SegmentStore::open`（扫目录 + 全链解码 + 建索引）——messages 兜底/WS subscribe 在 api io 线程同步读盘。缓存实例（`read_range` 为 const 且每次读自开独立 FILE*，无共享可变状态），**RCU 表读侧零锁**，未命中才 CAS 换表插入 | 全量绿 |
| P6 fsync 生产启用 | `fsync_on_commit` 默认改 true（此前默认 false 且全仓无处置真——"先持久后可见"声明与实现不符）；`sync_file` 返回 fsync 错误而非 `(void)` 丢弃；writer 组提交 fsync 失败把该 store 上批判为失败 | 全量绿（15.5s） |
| fan 表 RCU | publish/signal 的 `fan_targets` 原每事件持 `fan_mu`；改为 RCU 原子快照，读侧无锁，写侧（订阅/断连，低频）CAS 换表 | 扇出隔离/E3.5 全绿 |
| 订阅游标原子化 | `Sub::next_seq` 改 `std::atomic<uint64_t>`，`subs` 改 `shared_ptr` 容器（指针稳定）；publish 锁内只取指针、锁外 CAS 推进游标——**消除每事件每订阅者的 `conn->mu` 持锁** | 全量绿 |
| 扇出零拷贝共享帧 | `post_shared_frame(shared_ptr<const string>)`：同一 frame 投给 N 个订阅者不再逐连接拷贝整串；publish 与 signal 两条扇出路径均改用 | 全量绿 |

**publish 热路径锁状态**：会话 loop 线程上 `fan_targets`（无锁 RCU）+ 游标 CAS（无锁）+ 共享帧（零拷贝），
`conn->mu` 仅用于 subs 增删（低频）。此前每事件每订阅者持锁 + 逐连接字符串拷贝的争用已消除。

### 6.3 第四批改造完成记录

| 项 | 处置 | 验证 |
|---|---|---|
| `WriterLane::Options` 注入 | `ServerConfig` 增 `writer_capacity` / `writer_coalesce_ms`（原硬编码 128/2ms），`Server::create` 注入车道 | 全量绿 |
| 日志队列容量参数化 | `log::init(level, file, queue_cap)`（0 = 默认 8192），洪峰可按日志量调大避免 overrun_oldest 丢日志 | 全量绿 |
| P6 断电演练用例 | 固化半写截断的显式契约：① 半写文件 `open` **拒绝**（写端不跨损坏续写，`store.cpp:120` 设计意图）；② 截尾修复到完整批边界后 `open` 成功、前缀可读、可续写；③ 读端 `read_range` 末段宽松与 open 严格的分工。断言可证伪：放宽 open 校验判据 1 即红 | 16 断言新增，全量绿 |

### 6.4 第五批改造完成记录

| 项 | 处置 | 验证 |
|---|---|---|
| 网关域多实例分片 | `gateway::Domain` 原为单 `unique_ptr<Gateway>`：`loop_count` 调大只是多起空 loop，编译快照只投 loop0，"水平扩展"是假的。改为 `vector<unique_ptr<Gateway>>`，每 loop 一实例，新增 `shards()` / `gateway_at(i)` / `gateway_for(key)`（与会话 Shard 同一取模纪律），`publish_compiled` 广播全部 loop（否则非 0 号分片继续用旧配置） | 2 用例 17 断言新增；可证伪：旧实现下 `&gateway_at(0) == &gateway_at(1)`、`g1.counters().submitted` 会被 g0 的提交污染 |
| 网关域分片测试 | ① `loop_count=2` → `shards()==2` 且两实例不同址，`gateway_for(0/2)` 同片、`gateway_for(1/3)` 同片；状态隔离（只投 g0，g1 计数器纹丝不动）；② 快照广播后两个分片都取到 `lane_depth==3` | 全量绿（14936 断言 / 270 用例） |

### 6.5 第六批改造完成记录（P1 剩余参数化）

| 项 | 处置 | 验证 |
|---|---|---|
| 凭据池分片数参数化 | `kShards=8` 编译期常量 → 构造参数 `shards`（默认 `kDefaultShards=8`，0 回落默认；`shard_of` 改成员函数，`acquire` 三处 `% kShards` 同步）。理由：分片数应随池规模线性增长——小池配 8 片会让多数分片恒空白扫，大池配 8 片会让片内比较退化为全表比较，固定值两头都错 | 新增 `[p1]` 用例 4 组断言（16 片轮转不重复 / 片数>池规模不崩且能选全 / 0 回落默认），全量绿 |
| 限速窗口长度参数化 | `kRateWindowMs=1000` 常量 → `log::init(..., window_ms)`（0 回落默认），存 `atomic<uint64_t>` 供 `allow()` 无锁读；`Stats` 暴露 `rate_window_ms`/`rate_slots`。**槽数 256 保持定长**：那是哈希表容量而非运维语义，热路径不许为此分配，撞槽合流只会让日志更少、对观测安全 | 新增 `[p1]` 用例（init 5000 生效 / 0 回落 1000 / 窗口内配额语义不变），全量绿（15025 断言 / 272 用例） |

### 6.6 第七批改造完成记录（S7 恢复装配回归 + 组提交观测）

| 项 | 处置 | 验证 |
|---|---|---|
| `WriterLane::Stats` | 新增 `groups` / `batches` / `syncs` 三项计数（组数、组内批总数、实际 fsync 次数）。摊销率 = `batches/syncs`，运维据此判断聚合窗是否偏小（≈1 = 每批各自 fsync，聚合没起作用）。此前车道只有 `queued()`/`overflows()`，组提交是否真的摊销完全不可观测 | 全量绿 |
| S7 恢复会话装配 e2e | `recover_session`（`shard.cpp:89`）与 `create_session`（`:57`）是两条独立装配路径。漏接 `writer`/`post_to_loop` 的后果不是崩溃而是**静默降级**：恢复会话退到进程级默认车道，且完成回调不回本 loop。新增 `tests/golden/test_s7_recover.cpp`：两阶段共用 `store_root`，第二阶段注入**全新** `WriterLane` 探针，断言恢复后写必须经该车道（`batches>0` 且 `syncs>0`） | 24 断言；**反向验证已做**：临时删掉 `d.writer = deps_writer_`，`batches==0` 断言按预测原因变红，恢复后转绿 |

> 组提交观测同时为 `kGroupMax=64` / `coalesce_ms=2` 的调参提供数据源——此前这两个值
> 是纯经验常量，没有任何生产读数能证明调大或调小是对的。

### 6.7 第八批改造完成记录（A-EX 项 1 + 项 3 取证订正）

| 项 | 处置 | 验证 |
|---|---|---|
| A-EX 项 1：受理+驱动合并为一次往返 | `DeliberationDriver::async_tick` 原为 `async_submit` 后紧跟 `async_pump`，两次 `drive` = 两个 channel + 两个协程帧 + 两份 `std::function` 分配，每拍每角色各来一遍。新增 `GatewayAsync::async_submit_pump`：同一网关 loop 上走一趟完成「受理 + 驱动」，语义等价于"提交后立刻驱动"（同步通路 `submit();pump();` 本就连着写）。返回 `RoundTrip{ec, rejected, result}`——`rejected` 与"超时"必须可区分 | 新增 `tests/unit/test_gateway_async_roundtrip.cpp`（21 断言）：① 一次往返成功受理并完成；② 能力闸拒绝时 `rejected=true` 且 `ec` 为空、不驱动。旧 API 保留（既有测试在用） |
| A-EX 项 3：**原判订正**——拍不重入已由自续登记位置保证 | 审查原判「每拍到点就 `co_spawn`，驱动等网关 8s 而周期 100ms → 同一会话堆叠在飞 tick 协程」。取证推翻：`async_on_tick` 的自续登记在**尾部**（全部 `co_await` 结束后才 `wheel_->insert`），在飞期间该 key 不在轮式索引里，`advance()` 不会返回它 → **物理上不可能 spawn 第二拍**。实测慢驱动 300ms + 周期 50ms：`ticks == due ≈ 11`，而非跟墙钟发散的 ~70。**曾实现的 `tick_in_flight` 跳拍分支经反向验证后删除**——停用它用例仍全绿，即那条分支永远走不到，留着是无覆盖死代码 | 新增 `tests/golden/test_beat_backpressure.cpp`（33 断言 / 4 用例组）：把不变量钉成断言 `due == ticks`（堆叠时两者会一起跟墙钟发散），并同时验证拍仍在推进、消息照常落盘 |

> **方法论记录**：本轮两次"先实现再反向验证"都改变了结论——
> ① 网关域分片（§6.4）：反向验证确认新断言确实能抓住旧缺陷，保留；
> ② A-EX 项 3：反向验证确认守卫无覆盖、原判过期，**删除实现并改为用断言钉不变量**。
> 若跳过反向验证，此处会留下约 20 行永不执行的防御代码，并在文档里留下一个错误的
> "已修复堆叠缺陷"记录。

### 6.8 第九批改造完成记录（身份快照空指针窗口修复）

| 项 | 处置 | 验证 |
|---|---|---|
| 身份快照恒非空 | `identity::Shard::create` 此前**不发布初始快照**（`snapshot_{}` 初值为空指针），只有第一条变更落地才发布。于是「`Server::create` 之后、身份分片 drain 之前」窗口内，API 侧 4 处直接解引用 `identity().snapshot()->xxx` 的路径（`POST /v1/auth/tokens`、`GET /v1/me`、`GET /v1/personas/{id}`、`POST /v1/sessions/{id}/messages` 的权限 decide）全部会空指针崩溃。修复：`create` 末尾发布 v1 空快照，把「快照从创建起恒非空」变成结构契约——读者永远拿到一份可用的一致视图（空表 + `version=1`），而非"存在但未初始化"的中间态 | 新增 `tests/golden/test_identity_snapshot_ready.cpp`（5 断言）：分片层断言 `snapshot() != nullptr && version >= 1`；API 层直接打 `GET /v1/me` 断言 200 + `identity_known:false`（令牌有效但主体未进快照 = 空视图的正确语义）。**反向验证已做**：撤掉 `publish()` 后该用例在 `REQUIRE(snap != nullptr)` 处按预测原因变红（`0000000000000000 != nullptr`） |

> 版本语义变更：快照版本现从 v1 起（v1 = 空视图），此前从 v0 起（首个变更为 v1）。
> 既有断言已同步更新为"v1 + N 次成功变更"。

### 6.9 第十批改造完成记录（R10 64 位桶键单一实现）

| 项 | 处置 | 验证 |
|---|---|---|
| R10 键字节序镜��� | 全库曾有**三份手写实现、两种字节序**：`UlidId::key()`/`ContentId::key()` 小端；`domain::ulid_key` 大端；`SessionRuntime::key()` 又手写一遍大端。逐处穷举消费者后确认**各体系内部自洽、无跨用**——配额台账只喂小端 `.key()`，注册表/ACL/msg_tail/drift/presence 只喂大端 `ulid_key`，会话分片与轮式定时器只用 `SessionRuntime::key()`。故**不是活 bug**，是"多份镜像必然漂移"的结构隐患（同 R2 类）。处置：两种字节序**都保留**（语义各自正当：LE 用于不要求保序的散列键、BE 用于要求键序==字节序的轮式遍历），但把组装收敛为 `core/id.hpp` 的唯一对 `le64_key`/`be64_key`；四处派生键全部转发，`domain::ulid_key` 降为转发别名（不破坏既有调用点）。附带收益：`ulid_key` 语义下沉到轻头文件，不再依赖重量级 `domain.hpp` | 新增 `tests/unit/test_key_order.cpp`（6 用例 / 20 断言）：① 两序样本取值各自正确且互异；② 互为字节反转；③ `UlidId`/`ContentId` 同约定、nil 恒 0；④ `ulid_key` 与 `SessionRuntime::key` 逐位相等且不等于 `.key()`；⑤ BE 保序 + LE 反序的双向反证（差异放 `byte[0]`：BE 保序、LE 反序）。**反向验证已做**：把 `SessionRuntime::key` 改回手写小端 → `== kBe` 断言按预测变红（实测 `0x0807060504030201`，预期 `0x0102030405060708`） |

> 反证样本的踩坑记录：初版反证用「全零 vs `byte[0]=1`」断言 `le64 > le64`，
> 实际 `0 > 1` 失败——因为全零侧键恒为 0，不可能大于任何键。正确的反证必须让
> 两侧键都非零，且**差异只在 `byte[0]`**：BE 下 `byte[0]` 落 bit56（主导，保序），
> LE 下 `byte[0]` 落 bit0（对手方 `byte[7]` 的增益在 bit56，故 LE 反序）。
> 「断言写'应当是什么'」在这里救了一次——错误的期望值当场暴露，而不是留到生产。

### 6.10 第十一批改造完成记录（网关在途/换号上限参数化 + 一个真实阻塞缺陷）

| 项 | 处置 | 验证 |
|---|---|---|
| 网关 `kMaxInflight`/`kMaxSwitch` 参数化 | 两个 `static constexpr` 常量移入 `CompiledConfig`（`max_inflight`/`max_switch`），`Caps` 增同名成员带默认值，`apply_compiled` 可热调。消费点三处改为读本次调用的快照（`pump` 新增一次 `compiled()`；`poll_inflight` 新增一次）。**附带修掉一个真实缺陷**：原代码在途打满时 `begin` 那段只是一个独立块，拦不住就往下面的同步 `complete()` 落——网关 loop 会阻塞在网络上，直接违反"`pump` 绝不等待网络"这条硬约束。修复为「打满则件放回队列头 + 返回 nullopt」，仅当 `begin()` 返回 false（provider 不支持异步）才允许下沉同步路径 | 新增 `AsyncProvider` 探针（`begin` 只登记、`take` 由测试显式放货）+ 2 用例：① `max_inflight=2` 时前两拍填满在途，第 3/4 拍 `begin` 次数不增且 `pump` 返回空（此前会同步完成、返回非空），队列件不丢不拒（`rejected_hi`/`dropped_p2`/`dropped_p3` 全 0），放行一件后 downtream 才继续 begin；热调到 4 后立即生效。② `max_switch=0` 时一次失败即终结（`retried==0`、无第二次 begin），热调到 2 后失败会重新 begin（`retried>=1`）。**反向验证已做**：撤掉 throttle 分支 → `REQUIRE_FALSE(gw.pump(1).has_value())` 按预测变红 |
| 覆盖缺口订正 | 该异步在途路径此前**全库零用例覆盖**（`FakeProvider` 是同步的，从不走 `begin/take`），所以这个阻塞缺陷在硬编码常量下就已存在却无人察觉。这次参数化顺带把它钉死 | — |

### 6.11 第十二批改造完成记录（平台包络 Envelope 可注入）

| 项 | 处置 | 验证 |
|---|---|---|
| L5 包络热调 | `Envelope` 结构本身早就有全部字段，问题只是**注入面为零**：`clamp` 收 `Envelope` 却无人传入，`merge`/`finalize` 内部一律写死 `Envelope{}`，会话层 `ConfigSet` 预检同样写死。处置：`merge`/`finalize` 增可选 `Envelope` 参数（默认 `Envelope{}`，既有调用点零改动）；`SessionRuntime::Deps`、`Shard::Deps`、`Host::Deps` 增 `envelope` 字段并逐层透传（均置于**末尾**以保持既有位置聚合初始化）；`SessionRuntime` 存 `envelope_`，**预检与 finalize 共用同一份**。剩余仅运营下发通道（进程流/blob → `Envelope`），属装配层 | ① `tests/unit/test_config.cpp` 新增用例：同一份越界输入在默认包络下钳到 `8/16/0.05`、在注入紧包络下钳到 `2/4/0.20`，且 `content_id` 不同；`merge` 同样接受注入；界内值原样通过（注入是"换承诺边界"不是"一律收紧"）。② `tests/golden/test_config_loop.cpp` 新增 e2e：注入 `tau_floor=0.20`/`k_max=4` 后，`τ=0.10` 与 `max_decisions=8` 两次**各留一条 `config:envelope` denial**（不静默），`τ=0.5` 在界内受理生效，重启恢复用同一包络重放出同 `content_id`。**反向验证已做**：把会话预检改回 `Envelope{}` → `REQUIRE(tau_base == 1.0f)` 变红（实测 `0.2f`），正是"越界被静默钳制、既不拒绝也不留 denial"这个缺陷的真实表现 |

### 6.12 第十三批改造完成记录（权重镜像收敛 R2 + 拍背压用例去抖）

| 项 | 处置 | 验证 |
|---|---|---|
| R2 权重镜像 | `session::AttentionWeights` 是 `config::Weights` 的 8 字段逐字段镜像（默认值全同），唯一作用是给打分内核一个同布局类型；每拍 `deliberation.cpp:93` 还手工展开拷一次。处置：`AttentionWeights` 改为 `using AttentionWeights = config::Weights;`，拷贝点降为 `face.weights = v.weights;`。`session` 模块本就依赖 `Oly::config`，无新增依赖；打分内核只读字段，无需自己的副本类型 | 新增 `tests/unit/test_scoring.cpp` 用例：`static_assert(is_same_v<AttentionWeights, config::Weights>)` + 8 个默认值逐一校验（数值仍是 06 §2.2 的标定结果）+ 与 `config::Weights{}` 逐字段恒等。全量断言数不变（15181），证明是纯等价收敛。**反向验证已做**：把别名改回独立结构 → 两层同时按预测失败：① `deliberation.cpp:93` C2679（类型不兼容）；② `test_scoring.cpp:141` C2338（`static_assert` 文案正是"必须是 config::Weights 的别名"） |
| 拍背压用例偶发红 | 全量连跑时偶现 `test_beat_backpressure` 的 `due == ticks` 失败一次。取证：`on_beat` 先 `advance()`（`due++`）再 `co_spawn`，而 `ticks_` 递增在协程内的 `open_turn`；`stop()` 恰好落在"已摘到到期键、协程未跑到 open_turn"这一瞬间时 `due == ticks + 1`。**这不是重入**——稳定态恒等，只在停机边界多一。处置：断言放宽为停机边界容差 1 并写明理由 | **反向验证已做**：把自续登记从 `async_on_tick` 尾部挪到拍首（真实制造堆叠）→ `probe ticks=62 due=62`，第 144 行的物理上界断言 `ticks <= kWindowMs/kDriveMs + 4`（16）按预测变红。注意此时 `due == ticks` 仍成立——印证"不重入"的判据是**上界**而非 `due==ticks`，故容差修正没有放松真正的检测力。连跑三次稳定（`ticks=11 due=11`） |

## 7. 改造项清单（按优先级）

> 纪律：不因「过往这么设计」而保留次优实现。每条都给出更优形态，
> 是否立即执行只依据取证与风险，不依据惯性。
> **已完成项见 §6.1 / §6.2，此处只列未完成项。**

### 已完成（备查）

见 §6.1–§6.13 十三批存档与 docs/21 Wave A–E。此处不再逐项复述。

### A-EX 执行器层（高，剩余 3 项）

已落地：deadline 竞速（`GatewayAsync::drive` + steady_timer，8s）、
**项 1 一次往返**（§6.7 `async_submit_pump`）、**项 3 取证订正**（§6.7——
原判过期，不重入已由自续登记位置保证，已用 `due == ticks` 断言钉住）。剩余：

1. ~~惰性 `Task<T>` + 对称转移（消除每 tick 每角色 2× channel + std::function 分配）~~
   **已由 §6.7 项 1 达成**：合并往返把两次分配降为一次，且是更彻底的解法
   （不改任务类型就有同样收益）。进一步的惰性 `Task<T>` 化留给真实压测数据驱动，
   不凭空重写协程类型；
2. 执行器绑定 `any_io_executor`，resume 只 `post`，回调线程绝不内联（现 drive 已遵守）；
3. ~~`CoroSemaphore` 式有界并发上限（替代无界 `co_spawn`）~~ **原判过期**
   （§6.7）：拍驱动的并发上界由自续登记位置天然给出，无需额外信号量；
4. `when_all` 批量收集用于多角色并行决策——**当前语义上不可做**：同会话多角色
   的 step 共享 `tick_cmd`/`turn_`/`step_` 序号，并行会打乱 step 编号与
   `decision.recorded` 顺序（场景语义是"依次反应"不是"同时反应"）。
   跨**会话**并行已由分片 × loop 提供。故本项降级为「不做」，理由入档。

### P1 剩余正确性与非阻塞

- ~~P6 断电演练~~ 已完成（§6.3）：半写拒绝 + 截尾修复契约已固化为用例；
- ~~**S7 恢复会话装配**~~ 已完成（§6.6）：`recover_session` 独立装配路径的
  writer/post_to_loop 归属已由 e2e 钉住，且做过反向验证；
- **P8 ERROR 日志同步旁路**：刻意取舍（不变量违例必达），保留；
  仅需在 nightly 观测 ERROR 频率，确认不成为生产热点。

### P1 剩余上限参数化

- ~~网关 `kMaxInflight`/`kMaxSwitch`~~ 已完成（§6.10，移入 `CompiledConfig` 可热调，
  并修掉一个"在途打满回落同步阻塞"的缺陷）；`lane_depth` / `BreakerConfig` 均在
  `CompiledConfig` 里可热调（R28/R29），归因键 `source` 也已真值化（R30）。
  **已不成立**：`gateway::Domain` 已在 `server_main` 实例化（按会话 key 选 gateway、同 loop
  executor、真实 HTTP 供应商或 FakeProvider，docs/18 §5.0/§5.1）。
  **仍缺**：`config::Values` → `Gateway::Caps` 的自动装配 —— 两者是**不同参数域**（Values =
  会话行为语义，Caps = 资源上限），强行合并会让归因失真；见 docs/18 §5.7 R30。
- ~~凭据池 `kShards=8`~~ 已完成（§6.5，构造参数 + 0 回落默认）；
- ~~`WriterLane::Options` 注入~~ 已完成（§6.3）；
- ~~日志队列容量~~ 已完成（§6.3）；~~限速窗口（1000ms）~~ 已完成（§6.5，
  槽数 256 保留定长——哈希容量非语义参数，热路径不许分配）；仍为常量的只剩
  `kRateSlots`（有意保留）；
- ~~`config::Envelope`~~ **已完成（§6.11）**：`merge`/`finalize` 可注入，
  `SessionRuntime::Deps` 至 `Host::Deps` 逐层透传，预检与 finalize 共用同一份。
  **仍缺**：运营下发通道（进程流 / platform blob → `Envelope`）。

### P2 架构接线（最大剩余项）

- **会话迁移**：`SessionRouter::rebind` 生产零引用；`Shard::shard_for = key % 分片数`
  硬路由，迁移中丢命令（`shard.cpp:181`）。分片数因此必须部署期定容。
- **网关域实例化**：~~有代码无生产实例 / 水平扩展是假的~~ **已完成**（§6.4 分片形态 +
  docs/18 §5.0/§5.1：`server_main` 按 `OLY_LLM_HOST` 建 `HttpLLMProvider`，否则 `FakeProvider`；
  `Domain::create` + 按会话选 gateway + 同 loop executor + `attach_autonomy`）。
- **身份多片**：`identity::Shard` 单分片绑 loop0；`CreateSessionCmd`/`AddMemberCmd`/
  `SetRoleCmd`/`PublishCardCmd` 定义但生产只 post `AddPrincipal`/`AddPersona`
  → 身份快照的 `sessions` 恒空，权限裁决常走注册表兜底。
  **取证补注（§6.8 之后）**：① 快照空指针窗口已修（§6.8），恒非空；
  ② 双轨兜底（快照无本会话 → 注册表直查）本身是**正确设计**而非缺陷——
  注册表是单写者域内权威态，快照只是跨 loop 的只读镜像。真正的缺口是
  ③ `identity::Shard` 内嵌**独立** `DomainRegistry`（`shard.hpp:98`），与会话域
  不是同一份——所以即便投递 `CreateSessionCmd`，快照 `sessions` 也只反映身份域
  自己那份表。要让快照与权威注册表一致，须把 Shard 改为持注册表引用（结构性改动，
  与"身份多片按 principal hash 路由"一并做）。
  ④ 多片路由未做：单片 + 单 loop 是 M0 形态，`01 §1` 的多片属 M1。
- **未接线模块**（seam/lineage/reflection/rpc/schedule/artifact/tier）：均有 CMake +
  测试，生产消费者为零。**已接**：`sandbox`（工具执行强制点，18 §5.8/§5.14）、
  `relation`（关系路召回，18 §5.12）、`reflection`（语义并入会话反思，
  18 §5.6——独立 `ReflectionHost` 仍是零消费者，见 §7 处置）。
  其余 7 个逐项决定见 18 §5.15。
- ~~**ToolHost 生产 attach 为 0**~~ **已接（18 §5.14）**：`Server` 持 registry/executor/host，
  内置工具（echo/clock/list）随装配启用；外部工具默认 fail-closed（沙箱后端待接）。

### 其余取证项（低优先，待评估）

- ~~三种 64 位键字节序相反（R10）~~ **已完成（§6.9）**：取证修正为非活 bug（各体系
  自洽），处置为保留两序但收敛到 `core/id.hpp` 的 `le64_key`/`be64_key` 唯一实现，
  四处派生键全转发，`test_key_order.cpp` 钉死。
- 配置权重四份镜像（R2）——**已收敛（§6.12）**：`session::AttentionWeights` 改为
  `config::Weights` 的别名，每拍的 8 字段手工展开拷贝降为一次整体赋值，
  `static_assert` 钉死类型同一性。剩余 `Values` → `DeliberationConfig` 两层
  仍按拍取值，但已无重复定义。
- 15 个零调用函数（`*_name()` 类枚举转字符串）：接诊断日志或删除。

### 保留但需说明理由的分离（非包袱）

- 快照 upcaster 链：历史兼容必要冗余，保留但补淘汰窗口说明；
- 段存储 / 快照双格式：生命周期不同（段不可变归档、快照可重建），保留；
- Shadow / Durable 分层：P23 明确取舍，保留；
- `fan_mu`：订阅低频，锁粒度可接受——**但需在 nightly 中测订阅风暴**，
  若成为热点则按 A-EX 的 post 纪律改 RCU，不预设结论。
