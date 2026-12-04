# 18 · 全链条性能与并发改造计划

> 本文是**性能与并发改造的实施档案**（Wave 0–5 的取证、做法、判据、反向验证）。
> 当前执行顺序与剩余项以 `21-dev-schedule.md` 为准；本文的"计划"部分是历史记录，
> 不要按小节标题判断现存缺口（已完成项正文已逐条标注）。
>
> 触发：用户要求面向「相当规模的用户并发」打磨性能——不只召回，而是全链条；
> 减少串行、阻塞与锁竞争，采用更高性能但不损害功能性的算法，
> 适当引入计算线程池与异步，参考 `multichannel-gateway-cpp` 的性能设计。
>
> 纪律（沿用 17 §0.0 的血泪）：**先量后改；测量用例必须覆盖被测对象；
> 实施受阻是设计判断有误的信号；生产消费者为零的代码不构成现行缺陷。**

---

## 0. 一句话结论

读侧热点（召回）经两轮根本改造实测 10.7×（91.7ms → 8.6ms，Release 0.31ms）；
Wave 0–5 的主体已落地：ComputePool 召回 offload、WriterLane 按 store 分片、
同步 IO 纳入门禁、尾读与记忆册落盘。当前剩余项见 `21-dev-schedule.md`，
本文保留各 Wave 的原始判据与反向验证作为防回退档案。

---

## 1. 参考项目取证：`multichannel-gateway-cpp`

来源：`docs/C1M_THREAD_GATE.md`、`docs/C1M_PRODUCTION_GATEWAY_ARCH.md`、
`include/core/async/compute_pool.hpp`、`include/core/pool/fixed_pool_work.hpp`。

### 1.1 可直接采纳的设计

| 设计 | 参考项目形态 | 我方映射 |
|---|---|---|
| **线程门禁** | `c1m_thread_gate.py`：数据面禁止随请求增长 `std::thread`；常驻线程登记角色与预算 | 我方目前无门禁；`LoopPool` N + `WriterLane` 1 是固定预算，但无脚本防回归 |
| **reactor 禁止阻塞** | Asio reactor 只做 I/O、短临界区、dispatch；禁阻塞 syscall、长锁、大 JSON、sleep | 我方会话 loop 跑召回、SHA、提示板装配、replay fold、`publish()` 全册重制 |
| **CPU offload** | `ComputePool` 固定 M 线程、有界队列、`try_submit` 满即拒 + 调用方内联回退；`co_await await_compute` 完事后 `post` 回原 strand | 我方无计算池；CPU 工作侵占 reactor |
| **少锁状态** | RCU（`atomic<shared_ptr<const T>>`）、atomic 计数、分片锁 + 极短临界区；禁持锁 I/O/扫全表 | 我方已有 fan 表/配置/凭据池 RCU、计数 atomic；方向一致，缺全局纪律 |
| **有界队列背压** | 队列满 → 快速拒绝，不阻塞、不无限排队 | 我方 `WriterLane`/`LaneQueue` 已有；方向一致 |
| **缓冲池化** | 固定大小 read buffer 池，禁每连接无限 `string` 膨胀 | 我方每拍栈上组装 `TickContext`、提示板字符串，尚未池化 |
| **基准分层** | B0 功能 / B1 连接 / B2 在飞 / B3 真上游 / B4 过载 / B5 混沌 / B6 回归；关键指标＋延迟预算 | 我方只有单点规模用例，缺全链条分层基准与指标 |

### 1.2 不采纳（附理由）

- **per-connection strand**：我方领域状态按会话绑 loop，已由分片提供同等串行性，
  再叠 strand 是多余层。
- **CurlMulti 单线程上游**：我方网关 provider 是接口，真实 HTTP 接线尚未做（16 §7 P2）；
  届时按 provider 实现选 IO 模型，不预先绑定 curl。
- **把 TLS/连接管理搬进引擎**：职责边界不同，我方接入层在 `api` 模块。

---

## 2. 我方全链条审计（当前事实）

| 环节 | 线程归属 | 串行/阻塞/锁 | 证据 | 评级 |
|---|---|---|---|---|
| `LoopPool` | N × io_context | thread-per-core，会话绑分片；无跨片锁 | `loop_pool.hpp`、`shard.hpp` | ✅ 健康 |
| 会话状态 | 单片单写者 | 每会话状态只被属主 loop 改 | `session_runtime.cpp:811` 等投影直写 | ✅ 健康 |
| `DomainRegistry` | 引导期写、运行期读 + 属主 loop 改本会话 | 结构不重建；各 loop 改不同 `Session` | `domain.hpp:135` | ✅ 健康 |
| 记忆 `Store` | 单写者 + RCU 读 | `view()` 原子读、View 不可变；`publish()` 全册 O(N) 重制 | `memory.hpp:211-224`、`memory.cpp:240` | ⚠️ 写侧重 |
| 召回 | 会话 loop（reactor） | 曾 O(N) 全册扫描 → **已改倒排**；仍占 reactor | 本轮实测 §3 | ⚠️ CPU 在 reactor |
| 网关 | 会话 loop + 可选网关 loop | 同步/异步双路；`pump` 纯轮询不等待 | `gateway.cpp:311` | ✅ 健康（生产未接线） |
| `WriterLane` | **全局单线程** | 队列 mutex（短）；每 store 一次 fsync 串在这一线程；`coalesce_ms=2` 固定 sleep | `writer_lane.hpp:53-208` | 🔴 全局串行点 |
| 日志 | spdlog 异步 | `null_mutex` routing sink | `src/log` | ✅ 健康 |
| 计算线程池 | **不存在** | SHA/二元组/提示板/replay/publish 全在 reactor | 全库 `std::thread` 仅 3 处 | 🔴 结构性缺口 |
| 内存/缓冲 | 每拍栈上组装 | 无对象池；高频小串分配 | `deliberation.cpp:160-199` | ⚠️ 次要 |

**判断**：读侧算法已根本改善；剩余瓶颈是**线程归属与写侧并发**，不是再调某个哈希函数。

---

## 3. 已完成（实施记录，均已提交）

### 3.1 指纹发布期预计算
- 热点：每候选一次 SHA-256（`fingerprint(e)`）。
- 改造：发布期算 `fps_`，召回只读；与 `grams_` 同构。
- 实测（1 万条 / 50 轮，Debug）：**91.7ms → 34.9ms（2.63×）**；反向验证 94.8ms。

### 3.2 发布期倒排索引
- 热点：即便去掉 SHA，召回仍遍历全册，4 线程并发只是 4 倍排队、无锁竞争。
- 改造：发布期建 `bigram → 候选下标` 倒排（内容＋标签共用），召回只枚举命中候选；
  改写/钉定/关系提案三路兜底并入。**判定逻辑一行未改**，输出逐位一致。
- 实测（同一用例，Debug）：
  - 单次：**34.2ms → 8.6ms（4×）**
  - 4 线程 × 40 轮：**5.44s → 1.27s（4.3×）**
  - 全量 16019 断言 / 291 用例绿（起点 15090 / 277）。
- 累计读侧：**91.7ms → 8.6ms（10.7×）**。

> 这两项证明：测量用例覆盖被测对象后，改造收益可复现、可反向证伪。

### 3.3 Wave 1 已落地：ComputePool + 召回 offload

- 新增 `exec::ComputePool`：固定线程、有界队列、`try_submit` 满即拒 +
  调用方内联回退；`await_compute` 完成回发起方 executor（协程恢复仍在原 loop）。
  线程门禁登记为常驻预算角色。
- `DeliberationDriver` 拆为 `evaluate`（闸门，会话 loop）→ `assemble`（装配），
  召回经 `recall_inputs` 取只读快照后在 `async_tick` 里投池；池满内联回退。
  同步路径 `on_tick` 保持内联——既有黄金流逐字节不变。
- 判据用例：`[compute]` 5 例、`[offload]` 1 例。后者断言 `pool->submitted() > 0`
  （证明真走池）+ 与内联路径 `cited_seqs` 完全一致。

### 3.4 Release 实测（RelWithDebInfo，2026-12-01）

| 指标 | Debug | Release |
|---|---|---|
| 召回单次（1 万条） | 8.6 ms | **0.31 ms** |
| 召回 4 线程 × 40 轮 | 1.27 s | **0.03 s** |
| 计算池 2000 任务 / 4 线程 | 5.4 ms | **4.1 ms** |
| 全量用例 | 18085 断言 / 298 例绿 | 297/298 绿（`test_api_e2e` 已知时序抖动） |

> Release 0.31ms/次意味着：单分片 1000 会话、每拍 10% 触发召回时，
> 每拍召回总耗时约 31ms，远低于 1s 拍周期——读侧不再是瓶颈。

### 3.5 Wave 2 已落地：WriterLane 按 store 分片

- 新增 `WriterSink` 抽象 + `WriterPool`：按 store 指针恒定路由，
  **同一 store 恒落同一 lane**（单 store 事件序与单 lane 逐位一致），跨 store fsync 并行。
  `SessionRuntime`/`Shard`/`Server` 只依赖 `WriterSink*`，换实现不改上层。
- lane 选择用 `((ptr>>4) 混合黄金比) % N`，避免对齐导致低位恒 0 把 store 全压到一条 lane。
- 组提交窗改为**仅当队列已空才等待**：burst 已在队列里就立即成组，
  低负载才付 `coalesce_ms` 摊销（消除每次提交固定 2ms 延迟地板）。
- 背压语义不变：lane 满即拒，调用方保留批重试（测试用重试循环镜像生产形态）。

实测（8 store × 80 批，Debug / Release）：

| lanes | Debug | Release |
|---|---|---|
| 1 | 58.6 ms | 24.2 ms |
| 2 | 43.8 ms | 17.7 ms（1.37×） |
| 4 | 45.6 ms | **14.7 ms（1.65×）** |

默认 4 条 lane（Release 收益最大；磁盘弱的部署可调小）。单 store 顺序用例
（`[writer][pool]`）逐位断言 type/seq 顺序不变。

---

## 4. 遗留与撤销清单（一次整理清楚）

### 4.1 已撤销（判断有误，勿再拾起）
| 项 | 撤销理由 |
|---|---|
| C1 压缩 tool-pair 可切性 | 装配层 `prompt_board` 已有配对约束；压缩窗口是纯文本 `Msg`，物理上切裂不了 |
| C2 压缩缩水闸 | 纯截断摘要下是伪命题；落地要改两个黄金用例才过 → 判断有误的信号 |
| P2 驱动态进事件流 | 生产零 `attach_autonomy`；实施时事件数 8→16 破坏逐字节基线。改为「生产接线契约」 |
| M0 失效链 map → vector | 实测无收益（91.7→95.3ms）；测量用例无失效链，改的东西没被调用 |

### 4.2 保留契约（不是当前缺陷，接线前必须处理）
- **P2 驱动态**：`energy = f(ticks, decision.recorded)` 派生重算，零新增事件。
- **C3 KV cache 前缀稳定**：摘要输入构造为对话真前缀（接线 LLM 时落地）。
- **C4 摘要事实覆盖**：`shadowed_seqs` 已保可追溯；补齐"尾部事实不丢"的语义校验。

### 4.3 原计划未完成（逐条标注现状）
- ~~`gateway::Domain` 实例化~~ **已完成**（§5.0/§5.1）：`server_main` 按 `OLY_LLM_HOST`
  建 HTTP/Fake provider，`Domain::create` + 按会话选 gateway + 同 loop executor。
- ~~`ToolHost` 生产 attach~~ **已完成**（§5.14）：内置工具随装配启用，外部工具 fail-closed。
- ~~15 个零调用 `*_name()`~~ **已完成（R9）**：artifact ×3 / schedule ×2 / seam ×1 已删。
- **仍缺**：`SessionRouter::rebind` 会话迁移、身份多片 + `Shard` 持注册表引用、
  其余未接线模块（见 16 §7 / 21 Wave D，均需架构裁决）。
- **仍缺**：`config::Values` → `Gateway::Caps` 自动装配（两者是不同参数域，见 R30）、
  运营下发通道（Envelope 已可注入，入口未注入）。
- `17 §4` 的 P1/P3/M2/M3 与向量检索均属提案，保持推迟；当前以 21 Wave A–E 为准。

---

## 5. 改造记录（Wave 0–5）

> 每一波都有：**目标 / 做法 / 判据 / 反向验证**。不设拍脑袋阈值；阈值来自 Release 实测基线。
> 这是**实施档案**：已完成的小节标题仍保留当时的编号与措辞，正文逐条标注了最终状态。
> 当前剩余项只看 `21-dev-schedule.md`。

### Wave 0 — 固化测量与门禁（先做，成本低、防回退）

1. **全链条分层基准**（扩展 `tests/unit/test_memory_scale.cpp` + 新建
   `tests/golden/test_fullchain_scale.cpp`）：
   - B0 功能：全量用例绿；
   - B1 读侧：召回单线程/并发吞吐与命中语义；
   - B2 写侧：`WriterLane` 组提交摊销率（batches/syncs）、队列溢出率、fsync 耗时；
   - B3 全链条：多会话 × 多分片 × 真实召回 × 提交落地，记录 p50/p99 拍延迟。
   - 输出统一 `WARN` 行，供改造前后对比；**不设阈值直到有基线**。
2. **线程门禁（已有，扩展之）**：项目已有 `tests/gate/gate_scan.hpp` +
   `test_gate_scan.cpp`（令牌白名单 + 内嵌测试 + 反向测试），形态等价于
   参考项目的 `c1m_thread_gate.py`，**不另造脚本**。本轮已补一个真实缺口：
   `std::jthread` 原先未被禁（换个类型即可绕过），现与 `std::thread` 一并禁止，
   仅 `LoopPool` N 个 reactor 与 API asio 线程按路径登记。
   - 后续：ComputePool 线程加入预算白名单；`detach()` 纳入禁令；
   - 反向测试已覆盖 thread / jthread / async / sleep_for / 新锁五类。
3. **关键指标**：召回耗时、postings 命中比、publish 耗时、writer 摊销率、
   每拍 CPU 占比、线程数按角色。先落到 DEBUG 周期日志，后续接 `/metrics`。

**判据**：基准可重复运行、门禁自检通过；任何后续 Wave 的收益必须在这套基准上复现。

### Wave 1 — CPU offload（结构性缺口，最高价值）

1. 新增 `exec::ComputePool`：固定 M 线程、有界队列、`try_submit` 满即拒 +
   调用方内联回退（照参考项目形态，不引入新依赖）。
2. 新增 `co_await` 适配器：工作完成 `post` 回发起方 loop，保证单写者域不被破坏。
3. 首批 offload（按实测 CPU 占比排序）：
   - `View::recall`（纯函数 + 不可变 View，天然可并行）；
   - `Store::publish()` 的重制阶段（发布期 O(N)，写侧低频但会阻塞 loop）；
   - 提示板渲染 / SHA 摘要（若 profiling 显示占比显著）。
4. **不 offload**：任何会写会话状态的工作（保持单写者域）。

**判据**：全链条 p99 下降且语义逐字节不变；反向验证——强制内联执行时收益消失。

### Wave 2 — 写侧并发：WriterLane 分片（✅ 已完成，见 §3.5）

1. 现状：`WriterLane` 全局 1 线程；每 store 一次 fsync 串在该线程；
   `coalesce_ms=2` 固定 sleep 给每批加 2ms 延迟地板。
2. 改造：按 store 归属分 N 条 lane，每 store 固定一条 → **per-store 顺序不变**；
   跨 store 并行 fsync。容量与背压语义逐条保持。
3. `coalesce_ms` 改为「队列已有存货立即成组，空闲才等待」的自适应策略。

**结果**：Release 1→4 lane 24.2ms → 14.7ms（1.65×）；单 store 顺序逐位不变；
Debug 全量 301 用例绿、Release 两轮无 SIGSEGV。

### Wave 3 — 发布与内存（**暂缓：前置未接线**）

> 2026-12-02 决定：本波三项的前置消费者（反射管线 `run_pending`、快照 `snapshot_now`）
> 在生产仍是零调用（§8.2 审计）。在无人调用时做增量 publish 是**无实测收益的改造**，
> 违背「先量后改」。改为：接线时（Wave 5 附带）同步做，并用真实负载取数再定。

1. `Store::publish()` 增量 COW：候选批只追加增量 postings / fps，结构共享未变部分；
   保持"删库重建逐位一致"（N2）与确定性。**触发条件**：单次 publish > 5ms 或
   反射批频率 > 1/s 的实测出现。
2. 缓冲池化：`assemble_board`/`render_prompt` 实测占每拍 > 10% 时再做。
3. 分层存储（17 §1.4 M3）：仅当内存曲线证明需要时做。

> 替代推进：Wave 5 的接线优先于本波——没有真实调用，优化无判据。

### Wave 4 — 语义与角色连贯性

- C3 KV cache 前缀稳定、C4 摘要事实覆盖（随 LLM 接线落地）；
- P1 角色一致性可测（用真实 bad case 建集，不用偏袒词法的测试集）；
- P3 关系事件化（真实感核心资产）。

### Wave 5 — 架构接线（16 §7 P2，最大剩余项）

**5.0 自治装配面（✅ 已完成）**

此前 `attach_autonomy` 全库**只有测试直连 SessionRuntime 调用**：`Host`/`Shard`/`Server`
没有任何入口，于是生产进程里会话只落用户消息、角色从不发言——整条决策链在部署形态下
等于不存在（这不是"性能问题"，是"功能不存在"）。

- `Shard::attach_autonomy` / `Host::attach_autonomy`：按会话 key 路由到归属分片，
  成员校验在分片侧做（给非成员挂驱动会产出无权限发言，宁可拒）；引导期调用。
- `server_main`：装配 `gateway::Domain`（独立 loop 池 + 每 loop 一 Gateway），
  按会话 key 选 gateway 并绑定**同一 loop** 的 executor（不同源＝绑定无效），
  再挂 `DeliberationDriver`。开发种子用 `FakeProvider`（确定性座驾）。
- 线程预算表新增 `gateway_loop` 行（默认 0 = 未装配，接线后传实际分片数）。

**顺带查出两个真缺陷（均为"没接线就没人发现"）**

1. **感知游标差一**（`session_runtime.cpp`，同步 + 异步两处）
   `perceived_seq_` 语义是"已消费到哪条消息"，却直接赋 `s->head_seq`（= 下一个 seq）。
   后果：赶在拍前落地的那条消息 seq 恰等于游标，`seq > 游标` 恒假 → **它永远进不了
   感知窗口**，角色对用户刚说的话无反应（且只在"消息晚于上一次拍"时复现，黄金用例
   因总在首拍前排空而躲过）。修法：游标取**本拍窗口尾消息的 seq**（顺带消除
   "跨度快照 vs 头部新读"的竞态）。回归闸见 `test_autonomy_assembly`（断言 mention=1）。

2. **拍泵时钟域**（装配文档化）：`beat_pump` 的 `now_ms` 是"相对泵启动的毫秒"，
   不是 epoch。`create_session` 传 epoch 会把首拍登记到轮式窗口外的遥远未来——
   现象是轮里有键（`wheel=1`）却一拍都不到期（`due_seen=0`）。已写入用例注释与
   `attach` 装配说明。

**5.1 真实 HTTP 供应商（✅ 已完成）**

`gateway::HttpLLMProvider`（OpenAI 兼容 `chat/completions`）：

- **异步契约**：`begin()` 登记在途 + `post` 启动，立刻返回；往返在自有 IO 线程
  （预算表 `llm_io`）完成，结果写结果槽；`take()` 只做加锁取出，**绝不等待**。
  同步 `complete()` 明确返回 `async_only` 错误——绝不自旋，否则等于把 reactor 停住。
- **失败不静默**：状态码 → 五态分桶（401/403→Auth，402→Quota，429→Rate，
  5xx→Upstream）；空正文、坏 JSON、看门狗超时各落独立 `error_type`。
  空文本按失败处理（否则会落一条空消息污染投影）。
- **传输纪律**：仅明文 HTTP，TLS 由本机 sidecar 终结（vcpkg 无 OpenSSL）；
  `api_key` 只发回环/可信内网。看门狗按整条往返计时（连接/写/读统一上界）。
- **装配**：`OLY_LLM_HOST` 存在即启用，`OLY_LLM_PORT/TARGET/MODEL/KEY/IO_THREADS`
  可选；未设置则用 `FakeProvider`（开发种子）。`abort` 后结果不复活（不伪造完成）。

用例 `test_http_provider`：本机回环 beast 服务器做被测上游——成功路径（文本 + token
用量 + 取走即删）、503 分桶、abort 不复活、同步面拒绝对话。

**5.2 会话恢复生产接线（✅ 已完成）**

`server_main` 原先每次启动都 `create_session` + 新 ULID：段存储里躺着历史，注册表
却没有那个 id —— 重启等于把上次的会话变成永久孤儿。

- 稳定世界标识：sid 落到 `<root>/world.txt`，有则复用、无则生成（换世界才删）。
- 有历史段 → `recover_session`（快照 + 补重放），否则 `create_session`。
  **二者互斥**：对已有段再 create 会重复写 `session.created`，seq 与投影立刻错位。
- 恢复前必须先把 canon/成员装配进注册表（recover 只回放事实流，不写世界设定）。
- 启动日志给出 `world session=<id> mode=fresh|resume`，运维一眼能看出这次是续还是新开。

用例 `test_session_recover_host`：三段式——建会话写一条 → 新 Host 同目录恢复
（消息回来、committed_seq 对齐）→ 续写第二条（序号连续，写路径没退到默认车道）
→ 事实流里 `session.created` 恰好一条。

**5.3 P2 驱动态跨重启一致（✅ 已完成：快照 v4 承载）**

驱动态（`energy/streak/cooldown/activity_ema`）是**累加量**：每拍 `+0.05`（钳 1.0）、
发言 `-0.2`。而事实流里只有"engaged 决策"与"沉默事件"，**纯静默拍不落事实**，
presence 非 Social 的拍也不推进能量 → 缺"每拍"这一维，**无法从事实流精确重算**。
（先前"每拍判档写 `persona.state`"的实现已撤销：事件 8→16、基线整体平移。）

落地形态：**驱动态进快照（v4）**，不新增任何事件。

- `ScoringState` 独立成头（快照与驱动都引用，互不拉对方依赖）；
- 驱动接口加 `export_scoring/import_scoring`（默认 false = 脚本座无驱动态，
  快照不为它写条目，恢复也不给它编状态）；
- 快照 v4 在 presence 段后追加 `(key, energy, streak, cooldown, activity_ema)`，
  浮点按 IEEE754 位型直写（字节稳定、恢复即原值，不是"接近"）；
- 恢复期装载到运行时的 `restored_scoring_`，`attach_autonomy` 时按 persona 回灌
  （顺序原因：驱动是装配方在恢复**之后**才挂上来的）。

触发点：**停机拍快照**（`Shard::quiesce` 逐会话 `snapshot_now`）。这是唯一
"没有流量、可以安心写文件"的时刻——热路径写盘才是要禁的。快照失败只告警：
它是恢复加速，缺了退回全量重放，不能因拍快照失败让停机卡住。

用例 `test_scoring_snapshot`：跑几拍到 energy<1 → 停机 → 新 Host 恢复后挂**新**驱动
→ 断言 `after == before`（逐位相等）且 <1.0；同时断言快照文件确实产出。

**5.4 CPU offload 生产装配（✅ 已完成）**

Wave 1 建了 `ComputePool`，但**生产零实例**——召回仍在会话 loop 上内联执行，
等于"能力建好没插电"。现在 `server_main` 按 `OLY_COMPUTE_THREADS`（默认 2）建池，
驱动 `attach_compute_pool`，池满由 `await_compute` 内联回退（有界降级，不排队）；
预算表增 `compute_pool` 行，线程数装配期定容。

**5.5 其余接线项：逐项决定（不接线也要说清为什么）**

| 项 | 决定 | 依据 / 触发条件 |
|---|---|---|
| `SessionRouter::rebind` | **experimental（暂不接）** | 全库零消费者（`grep` 无引用）。接线需配套"分片过载检测 + 冻结/切换协议"；触发条件 = 实测分片负载偏斜且迁移收益 > 冻结成本 |
| 身份多片 | **暂不接** | 当前单进程世界规模（<1k 主体）下单分片不是瓶颈。触发条件 = 身份写吞吐或快照体积成为瓶颈；届时按 principal 路由 + snapshot 合并 |
| `ToolHost` 生产 attach | **experimental（暂不接）** | 缺执行器（M3 换型点）。现在接线只会把模型文本转成**没人执行的命令**，比不接更糟。触发条件 = 工具执行器落地 |
| `reflection` + `memory` | **已接线（M1 形态，见 §5.5）** | 生产原无 `Store` 实例、无 extractor → 召回永远空。现按"记忆 = 事实流的确定性派生"落地：角色挂驱动时折叠历史入册，召回立即可见 |
| 15 个零调用 `*_name()` | 低优先 | 接诊断日志或删除，收尾项 |

**5.6 记忆面接线（✅ M1 + M2 运行期增量反思）**

病根：`memory::Store` 生产零实例、`DeliberationConfig::memory` 永远为空 —— 召回
永远返回空，"检索优化"没有对象。

设计原则：**记忆是事实流的确定性派生，不单独持久化**（否则又是"两套真相"）。
落地：

- `Server` 持有 `memory::Store`（跨会话共享），经 `Host::Deps → Shard::Deps →
  SessionRuntime::Deps` 透传；驱动 `config.memory` 接同一实例（召回读发布后的 View）；
- **入册时机 = 角色挂驱动**：把本会话历史按确定性规则折成一条 `Summary`
  （`kind=Summary`、`source_seqs` 全量溯源、`observed_seq`=尾 seq、importance 0.3），
  `submit_candidates` + `publish`。装配期单线程，无并发；同历史折叠得同指纹 → 幂等；
- 同时修掉恢复路径漏接 `envelope` 的老问题（恢复会话此前用默认包络做钳制，
  运营下发的包络对"重启后的会话"失效）。

**M2 运行期增量反思（✅ 已完成）**

M1 的边界是"只在挂驱动时折一次"——之后所有新对话都不入册，记忆面在运行期
等于关闭。补法不是"每 N 拍折一次"：那样同一段历史因**何时执行**而产生不同的册，
重启即漂移（N2 删库重建逐位一致被破坏）。切分点钉在**消息条数**上：

- `memory_reflection.hpp` 纯函数：每满 `window_msgs` 条 = 一个完整窗口（独立场景，
  互不取代），尾部不足一窗 = 残窗（当前场景的逐步细化，ADD-only `supersedes`
  指向上一残窗）。**短历史也产出残窗条目**——不足一窗就不入册是功能回退。
- 运行时只做 O(1) 消息数比较；跨窗才折增量，游标 `full`/`tail` 记录进度。
  `rebuild_reflection` 按同样的确定性触发点重放整段历史（传区间端点，零前缀拷贝），
  与逐步增量**逐位同构**（含失效链）。
- `memory::MemoryWriter`：专用单写者线程承接 `submit_candidates + publish`——
  publish 是整册重制（逐条 SHA-256 + bigram/倒排 + 失效链派生），留在会话 loop
  就是 §8 禁止的主线程阻塞。有界队列**满即拒**，提交方保留批下拍重试
  （游标不动 → 不丢窗口），绝不等待、绝不无界占内存。不能投 `ComputePool`：
  写 Store 有副作用，多 worker 会破坏单写者纪律。
- 顺带修：空历史挂驱动时提前 return 导致 cursor 未建立 → "先挂驱动、后对话"
  的生产形态下运行期永不入册（M1 埋下的坑）。

**M3 关系路补全（✅ 已完成）**

`relation::RelationIndex` 此前已实现但册里**一条 Fact 都没有** → 倒排恒空 →
召回第三路永远不工作（docs/16 §5.1 的"零消费者模块"之一）。补法拒绝 LLM 逐条
抽取（不可确定性重放，docs/17 §5）：

- `extract_relation_facts`：逐条消息做**成员名最长匹配扫描**（persona 用卡片名，
  其余用 ULID，无分词依赖），命中产 `A|mentions|B` 的 `EntryKind::Fact`，溯源钉在
  该消息 seq。同输入逐位同输出；"谁在何时提过谁"是可审计的叙事事实。
- 与 Summary 同批投 `MemoryWriter`：挂驱动时抽全量历史，运行期只扫新增消息
  （`subspan` 零拷贝游标），指纹幂等去重。
- `DeliberationConfig::relation_source` 返回 `shared_ptr<const RelationIndex>`：
  写者线程在每次 publish 后整册重建并原子换手（proposer 捕获 this，必须活过
  整次召回）；读侧无锁取快照，经 `View::recall` 的 CandidateProposer 接入——
  只豁免相关性闸，不改五信号融合，黄金路径零影响。

**已知边界（下一批）**：① 无 LLM 事实抽取（只有规则命名提及——情感/affinity
属模型推断，不重放）；② 记忆册不落盘，重启靠"重放 + 重建反思序列"恢复；
③ 残窗每次消息追加都换指纹并入册，高频对话下册增长率 = 消息数，GC 尚未做。

**5.7 剩余工作总表（整合计划）**

> 排序依据 = 影响面 × 紧迫度 × 风险。每项写明**触发条件**（功能/架构类）——
> 不到条件不做，避免"接了但没人用"的伪完成。
> **例外：性能与稳定性项不等阈值**。它们是能力不是包袱——"包袱"专指旧版本为
> 兼容而留下的有损功能/性能/扩展性代码。优化提前做只会让后续每一步都更便宜；
> 而等到阈值再做，阈值本身就成了事故。故 R2（崩溃恢复）、R8（慢往返证据面）
> 本轮无条件推进。已完成项见 §3 / §5.6 / §5.7 内联标注。

| # | 项 | 类型 | 触发条件 / 判据 | 形态 |
|---|---|---|---|---|
| ~~R1~~ | ~~记忆册有效视图~~ | 性能（自引入） | **✅ 已完成（§5.9）** | publish 成本 ∝ 有效数 |
| ~~R2~~ | ~~周期快照~~ | 功能（崩溃恢复） | **✅ 已完成（§5.10）**：不等阈值——崩溃恢复能力不该等到"重放慢了"才建 | 值捕获 + 单写者 + 保留策略 |
| ~~R3~~ | ~~Gateway `Caps` 装配~~ | 配置功能 | **✅ 已完成**：`ServerConfig::gw_max_*` + `OLY_GW_MAX_*` 环境变量 → `Domain::create`；运行期热调仍待 R4 | 部署期定容 |
| ~~R4~~ | ~~运营下发通道（`Envelope` 注入）~~ | 配置功能 | **✅ 已完成（§5.13）**：`OLY_ENVELOPE_FILE` → `ServerConfig::envelope` → `Host::Deps`；未知键/坏值启动失败（不静默）；顺带修掉预算缩回不收敛 | 启动期读 blob |
| R5 | 身份多片 + 会话迁移 | 架构 | **实测分片偏斜**且迁移收益 > 冻结成本；当前世界 <1k 主体 | 结构性改造（Shard 持注册表引用） |
| R6 | 角色一致性可测（真实 bad case 建集） | 质量 | 有真实 bad case（不造偏袒词法集） | 记录而非阻断（P1 投影） |
| R7 | C3 KV 前缀稳定 / C4 摘要事实覆盖 | 质量 | 接真实 LLM 后（当前 FakeProvider 无 KV cache） | 装配契约 + 语义校验 |
| R8 | `[gateway-async]` 高负载偶发 5s | 稳定性 | **已加埋点（§5.10.1）**：`drive` 慢往返计数 + WARN 归因；另已定位并修掉一次真实的偶发挂起（测试侧双线程驱动同一运行时） | 先取证后改 |
| R9 | 零调用 `*_name()` 收尾 | 收尾 | **部分完成**：`drop_reason_name` / `enforcement_name` / `policy_source_name` 已接工具拒绝与丢弃日志；`kind_name`/`state_name`/`reload_error_name`（artifact）、`time_type_name`/`task_kind_name`（schedule）、`hook_kind_name`（seam）属**未接线模块的 API**，随 R2/R5 接线启用——删了会让这些模块的诊断面残缺 | 接日志或保留（注明） |
| R10 | 记忆册落盘（当前重启全量重建） | 性能（启动） | **降级为纯加速项**：覆盖层已由 `memory.reviewed` 事实承载（§5.12），重启不丢人工劳动；剩余价值仅是省掉重算 | 候选册快照 + 覆盖层 |
| ~~R12~~ | ~~记忆审阅闭环（命令/事实/重放/REST）~~ | 功能（不存在 → 有） | **✅ 已完成（§5.12）** | Owner 权限 + 事实重放 |
| ~~R11~~ | ~~记忆册容量治理（GC）~~ | 性能/稳定（自引入） | **✅ 已完成（§5.11）**：不等阈值——册随消息线性增长是资源上界问题 | 丢最旧失效条（成段、不复活） |
| ~~R13~~ | ~~首读在 api io 线程全链重放（P1）~~ | 性能（首读延迟） | **✅ 已完成（§5.20）**：`read_tail` 按批次索引倒走，首读只解码尾部 | 记录预算封顶 + 耗尽回退全链 |
| ~~R14~~ | ~~cmd 清扫全表 `erase_if` 尖峰（P4）~~ | 性能（偶发尖峰） | **✅ 已完成（§5.20）**：队首逐条常驻扫（≤64 条/次） | 总成本不变，尖峰摊平 |
| ~~R15~~ | ~~writer `kGroupMax` 编译期常量（L4）~~ | 配置面 | **✅ 已完成**：`Options::group_max` + `OLY_WRITER_GROUP_MAX` | 与 capacity 解耦（背压面 vs 批面） |
| ~~R16~~ | ~~记忆册启动全量重折（R10）~~ | 性能（启动） | **✅ 已完成（§5.21）**：落盘 + `covered_seq` 判定，只补残窗 | 纯加速；缺失/损坏一律退回重放 |
| ~~R17~~ | ~~记忆写者逐条 publish（O(N²)）~~ | 性能（启动期） | **✅ 已完成（§5.21）**：一次排空再发布一次 | publish 是纯函数，合并与逐条语义等价 |

**执行顺序**：R1（本批）→ R2/R3 → R4 → R8（取证优先）→ R5/R6/R7（条件触发）
→ R9/R10（收尾）。R5 明确**不在条件未到时动刀**——硬路由在单分片下不是缺陷。

> **2026-12-03 更新（用户纪律：性能与稳定项可不到阈值先做）**：
> R1/R2/R3/R4/R8/R9/R11 全部落地；R5/R6/R7/R10 的触发条件与理由见上表。
> 计划表之外的功能缺口按影响面排序推进，已完成：工具面生产启用（§5.14）、
> 未接线模块三态裁决（§5.15）、压缩截断语义（§5.16）。
> **下一步优先级**（按"功能不存在 > 质量 > 启动加速"）：
> ① 沙箱后端（External 工具才能真正可用，当前全部 fail-closed）；
> ② 压缩轮级切分 + 真模型摘要（随 P3 LLM 批化）；
> ~~③ `lineage` fork（REST + 父链重放，多分支会话的前置）~~ **已完成（D2）**：
> `POST /v1/sessions/{id}/fork` `/discard` + `GET /lineage`，父链历史只读继承；
> ~~④ `skill` 目录 provider~~ **已完成（§5.17）**：`OLY_SKILLS_FILE` + StaticProvider 进 Skills 槽；
> ⑤ R10 记忆册落盘（纯启动加速）；⑥ R5/R6/R7（条件触发）。

**5.20 R13/R14 首读尾读 + 清扫摊平（✅ 已完成）**

`GET /v1/sessions/{id}/messages` 的首次读原本要 `replay(0, kReplayLimit)`——
从创世解码到第 10000 条，只为取最后 512 条消息。而这一次
重放跑在 **api io 线程**上：启动后密集读多个老会话时直接卡住连接。

- `SegmentStore::read_tail(before_seq, limit, type_filter, record_budget)`：按**批次索引**
  从尾部倒着走，逐批一次 seek（同段复用 `FILE*`），湴够即停；
  批内逐条校验 seq 递增与 `prev_hash` 相接，批首锚点取自索引（建索引时
  已全链校验）。`record_budget` 封顶防"几乎没有消息事件的会话"退化成全量扫；
  耗尽置 `truncated`，调用方退回全链（"截断的尾窗"不能冒充完整历史）。
- 为什么不用 `read_range(from, limit)`：它的 limit 是"从 from 起的**前** N 条"，
  要"最后 N 条"就得先知道头 seq——那正是要避免的全链扫。
- 索引可能滞后于写端（只读实例 open 后不再增长）：滞后只意味着**少读到
  最新几批**，绝不是读到错的——调用方本就以内存尾窗并集补齐（R9）。
- P4：`sweep_cmds_` 改为队首逐条常驻扫。`cmd_order_` 是插入序且
  `inserted_ms` 单调不减 ⇒ 队首即 TTL 顺序，碰到未过期即停；每次 ≤ 64 条，
  总成本不变但不再在用户请求路径上扫全表。

验收：`test_logdb` 的"尾读"用例（不限类型/类型过滤/`before_seq` 排他上界/
记录预算耗尽/重开后一致，全部与 `read_range` 全量切片逐位比对）。

**5.21 R16/R17 记忆册落盘与成组发布（✅ 已完成）**

**R17 先说**：`MemoryWriter` 原来**逐条 publish**。启动期 N 个会话逐个挂驱动
各提交一批 → N 次整册重制（每次对全册做 SHA/gram/倒排），而册随会话数增长
→ O(N²)。publish 是 `entries_` 的纯函数，中间态对读端不可见（View 只在
publish 末尾原子换手），所以"一次排空再发布一次"与逐条发布**语义等价**。

**R16 落盘**：册是事实流的确定性派生，所以落盘只能是"重算结果的缓存"。三条纪律：

1. **只存候选册，不存覆盖层**：覆盖层来自 `memory.reviewed` 事实（可重放），
   落盘会让人工劳动出现两份真相。
2. **覆盖判定不另存水位表**：用册里同 (session, persona) 条目的**最大
   `observed_seq`**。会话末条消息的 seq ≤ 它 ⇒ 已折到位，可跳过重放。
   多一份水位就多一份可能与册不一致的状态。
3. **只补残窗**：即使已覆盖，也要把残窗重折一次取回 `tail_id`——它是
   下一个残窗 `supersedes` 的目标。忘了这一步，新残窗不取代旧残窗，
   两条同时活着，召回会拿到两份"当前场景"。

文件 = `[magic "OLYMEM01"][u16 ver][u32 body_len][32B sha256][body]`（`body` = 条目序列，
每条带自己的指纹——加载时不再重算 SHA-256）。写路径 tmp→rename，
仅在**停机**（quiesce 后）；读路径仅在**装配期**。两者都不在 loop/请求路径上（门禁
白名单已登记）。缺失/损坏/版本超窗 → 一律退回重放，只 WARN。

验收：`test_memory_persist`（往返逐字段相等、导出指纹 == 重算指纹、
采用后召回名次一致、改字节后视同无快照）；`test_memory_dump_recover`
（启动两段式：重启后册不变 + 挂驱动**只提交 ≤ 1 条**（用 `Store::submitted()`
区分快路径与全量重建）+ 续写后新残窗取代旧残窗、召回只一条）。

**5.9 R1 记忆册有效视图（✅ 已完成）**

病根是 M2 引入的：残窗每追加一条消息就换指纹入册，旧残窗靠失效链隐藏但仍参与
`publish` 的整册重制（逐条 SHA-256 + bigram + 倒排 + 失效链派生）——册随消息线性
增长，publish 成本单调上升，成为写者线程的热点。

做法：`publish` 先建 `id_index_/succ_`，再按**当前观测点**标出已被有效后继取代的
条目（`dormant_`），只对**有效条目**建 `grams_/tag_grams_/fps_/postings_`。
失效条留空指纹、不进倒排 → publish 成本 ∝ 有效条目数（≈ N/w），而非全册。

时间旅行未被牺牲：`entries_` 仍全量；查询位点早于最大观测点时，`recall` 把
`dormant_` 补进候选并现算指纹/bigram（rare 慢路径）。语义由
`test_memory_view` 钉死：当前位点只召回最新条，回看 3/6 位点分别召回 a/b。

边界：内存仍持有全量条目（条目结构 ~百字节级，10 万消息约数十 MB）；
条目级归档（写冷存 + 时间旅行重算）留作 R10 的延伸。

**5.10 R2 周期快照（✅ 已完成）**

此前只有**停机**快照（`quiesce`）。崩溃没有 quiesce —— 进程被 kill 后只能从流首
重放。这条能力缺口不需要等"重放变慢"才补：它是崩溃恢复的上界，越早建越省事。

职责切两半（与 M2 记忆写者同一纪律）：

- **loop 侧只做值捕获**：`SessionRuntime::capture_snapshot()` 拷投影/在场/驱动态，
  无编码、无 SHA-256、无 IO（这些才是 O(N) 的重活）；
- **写盘走专用单写者**：`session::SnapshotWriter`（`snapshot_writer` 线程，预算表登记）
  承接编码+哈希+`tmp→rename` 原子发布+保留策略。有界队列满时**丢最旧**——快照是
  加速器，旧的那份本就被新的取代，绝不回压会话 loop、绝不等待。
- **分片轮转控成本**：`Shard::sweep_snapshots` 每 `snapshot_period_ms` 起一轮，
  每拍只提交 1 份（`kSnapshotsPerSweep`）。单拍成本 = 预算 × 单会话投影，
  **与会话总数无关**（1k→100k 曲线保持平坦）；无新提交的会话跳过（不写空快照）。
- **保留策略**：每会话目录只留最近 `keep`（默认 3）份，最新损坏仍可回退，磁盘不随
  拍数单调增长。

配置面：`ServerConfig::snapshot_period_ms`（0 = 关闭）/ `snapshot_keep`，
环境变量 `OLY_SNAPSHOT_MS` / `OLY_SNAPSHOT_KEEP`；`Server::stop` 在停池前
`wait_idle()` 排空队列（含 quiesce 拍的那批）。

验证（`test_snapshot_periodic` + `test_snapshot_writer`）：
① 运行期确实落盘（不依赖停机）；② 崩溃（直接 `pool->stop()`、不 quiesce）后仅凭
周期快照恢复出全部消息；③ 文件数 ≤ keep；④ 队列满时账要平（`written+dropped==投递数`）
且最新一份必在盘上；⑤ 反证"恢复真的消费快照"——快照里放一条日志中不存在的消息，
它以 `events=0` 出现在投影里，只有真读快照才可能。

**5.10.1 R8 异步网关慢往返埋点（✅ 已加）**

`[gateway-async]` 偶发"5 秒才回"此前只有体感。`GatewayAsync::drive` 现在记录每次
往返的等待时长：超过 1s 记 `gw async trip slow ms=… timeout_ms=… how=…`（WARN，
含收口原因），并累计 `slow_trips()` 计数（诊断读面/断言用）。正常路径零开销。
`test_gateway_async` 的 `[slow]` 用例断言"网关 loop 被占 1.2s 时计数必然增长"，
把埋点本身钉住（否则埋点失效无人知）。

**已定位的一次真实偶发**：全量跑出现过一次"挂起 15 分钟 + 近零 CPU"，另一次是
`SIGSEGV`。两者根因同一处——`test_reflection_runtime` 的运行期用例既 `host->start()`
（拍泵线程驱动 `on_tick`）又手动 `on_tick()`，**两个线程驱动同一个 SessionRuntime**。
单写者域被破坏后，或撞上 push_back 重分配（段错误），或卡在等待（挂起）。
已改为不启拍泵、测试线程单线程 `advance_clock` 驱动；连跑 3 次全量全绿。
生产 8s deadline 未改动——本轮只补证据面，不猜改。

**仍未收口（有证据、待查）**：随后又观察到两类独立偶发，均在**全量上下文**里出现、
单独跑 40 轮不复现，判断为负载/线程泄漏放大而非逻辑错误：

1. ~~全量偶发挂起（`timeout` 命中退出码 124）~~ **已定位并修复**：根因是
   `await_compute` 在 worker 线程直接 `ch->try_send`，而 asio `experimental::channel`
   **不是线程安全的**——与调用方 loop 上 `async_receive` 的登记竞态，后果不是崩溃而是
   **丢唤醒**：协程永等不到结果，`io_context::run()` 不返回。用线程泄漏探针
   （`OLY_TEST_THREAD_PROBE=1`）把挂起钉到用例名后，`[compute]` 单跑复现率约 **50%**。
   修法：计算仍在 worker，**发送 post 回 channel 自己的 executor**（同一 executor 上
   串行）。同类隐患一并修掉：`GatewayAsync::drive`（同样的跨线程 try_send，正是
   "5s 才回"的来源）与 session/identity 的受理通道（加锁只保护"登记/投递"这一瞬，
   绝不跨 `co_await` 持锁）。修后 `[compute]`/`[identity]`/`[gateway-async]` 各 30 轮、
   全量 4 轮零挂起。
2. `test_identity_shard` 真线程用例偶发 `applied()==1`（预期 2）：同上——受理通道丢
   唤醒，消息躺在队列里泵协程却停在等待上。已随通道序列化修复。
3. `test_scoring_snapshot` 偶发 `after != before`：测试线程在拍泵仍在推进时导出
   `before`，与 quiesce 写进快照的那一份不是同一时刻。已改为**停机后**再导出。

**教训**（已写入纪律）：`asio::experimental::channel` 的线程安全边界是"同一 executor"，
不是"内部有锁"。凡"跨线程生产者 + 协程消费者"的通道，发送必须回投到 channel 的
executor；这一步多一次 post，换掉的是一类不可复现的挂起。

**5.11 R11 记忆册容量治理（✅ 已完成）**

R1 让 publish 不再为失效条付成本，但**内存**仍是 O(消息数)：残窗每追加一条消息就
换指纹入册一条新条，旧条靠失效链隐藏。长会话下这是纯增长，没有任何回收路径。

做法：`Store::collect(max_entries)` —— 只从**失效条**里按 `observed_seq` 由旧到新
丢弃，活跃条一条不丢；`publish` 在超容量时自动治理到 3/4 容量（滞回，不逐条触发）。
配置 `ServerConfig::memory_max_entries`（默认 20 万，`OLY_MEMORY_MAX_ENTRIES`，0 = 不限）。

**唯一的正确性陷阱**（也是这条改动的全部难点）：丢掉"取代者"而留下被取代的旧条，
旧条就失去取代者，下一次 publish 会把它当"无后继"重新算成活跃 → **旧事复活成当前
记忆**。所以丢弃必须沿失效链**从最旧端成段**进行：候选自身 `supersedes` 指向的条
必须已在丢弃集里，否则跳过。`test_memory_gc` 用三段链钉死：`collect(1)` 只能丢
a、b 两条（不是"丢最旧 2 条"），且 GC 后当前召回只有 c、回看 3 位点为空。

边界（有意）：GC 后时间旅行只保证**保留窗内**——窗外回看少召回，绝不错召回。
`entries_` 仍按指纹序稳定排列，活跃条的内容/指纹/失效链一律不改（ADD-only 不受影响）。
覆盖层不随条目删除（待挂语义保留：候选若被重新归纳出来，人工修订仍自动复效）。

**5.12 记忆审阅闭环（✅ 已完成）**

此前 `Store::review` 实现完整但**生产零调用**：没有 REST、没有事件、没有权限项——
"人工覆盖 = 人工劳动永不丢失"这条设计承诺，实际上不存在。补成闭环：

- **命令**：`CmdAction::ReviewMemory`（载荷 = 目标内容指纹 32B + op + 修订文本 +
  Merge 对端 16B + 重要度）。不用 text/read_seq 复用——32 字节定宽 id 挤进文本字段
  会让事实载荷变成隐式编码，重放端无法自证。
- **事实**：落 `memory.reviewed`（完整载荷）。审阅必须可重放；效果由记忆单写者
  （`MemoryWriter::try_review`，与候选同队列 = 同一单写者）应用到覆盖层并 publish，
  队列满则留待下拍重试（`pending_reviews_`）——事实已落，效果只晚一拍，绝不丢。
- **重放**：`replay` 折出 `Recovered::reviews`，恢复时以**待挂覆盖**入册——候选要等
  attach 时的反思重算才产出，覆盖按内容指纹自动挂接（02 §5.4 重建协议，与产出顺序无关）。
- **权限**：`Action::ReviewMemory` = Owner（记忆跨会话长期生效，与压缩/回滚同级；
  Admin 管当下会话，不管角色的长期记忆）。
- **REST**：`POST /v1/sessions/{sid}/memory/reviews`
  `{target: 64-hex, op: accept|edit|merge|delete|pin, content?, merge_with?: 32-hex, importance?}`
  → 202 + command_id；非法载荷 400、非 Owner 403、入口繁忙 429。

验证（`test_memory_review`）：① 编辑覆盖立刻改变召回文本且 `reviewed=true`；
② 重启（新 Store + 同目录恢复）后覆盖只可能来自事实重放，重新入册同一条候选即自动
复效；③ 成员（非 Owner）审阅被拒，`cmd.denied` 落事实、覆盖层不产生。
冒烟：`POST …/memory/reviews` 合法载荷 202 带 command_id，坏 target 400；`GET
…/memory` 200 返回候选（含 target/id/content/reviewed/source_seqs），无 token 401。

**读面（同批补齐）**：`GET /v1/sessions/{sid}/memory?persona=&limit=` —— 审阅要
target（内容指纹），而指纹是发布期内部量；没有读面，人工修正就无法落地。只列
**当前有效**条目（被取代的属时间旅行考古层，不进人工面，避免把历史残影当现状审阅）。
`View::fingerprint_at / active_at / reviewed_at` 三个只读访问器即为此面，不改召回语义。

**仍未做（明确边界）**：没有"列出候选/召回 explain"的读面——审阅面的 target 目前
要由调用方自己持有内容指纹（浏览器侧应配合后续的 memory read API）。候选条目本身
仍不落盘（重启靠事实重放 + 反思重算，确定性成立）；`entries_` 的持久化（R10 的原始
目标）降级为纯启动加速项，不再是"人工劳动丢失"风险——风险已由事实施加覆盖解除。

**5.13 R4 运营下发通道：包络从文件注入（✅ 已完成）**

`Envelope` 结构早就有全部字段、也能逐层透传（§6.11），但**运营侧没有任何入口**：
`server_main` 从不设置 `Host::Deps.envelope`，所以平台承诺边界只能靠改代码。

现在：`OLY_ENVELOPE_FILE=<path>` 读 JSON 对象 → `ServerConfig::envelope` →
`Host::Deps.envelope`（会话预检与 finalize 共用同一份，这是 §6.11 的教训）。

两条纪律写进实现：

1. **不认识的键 = 启动失败**。运营把 `tau_floor` 写成 `tau_flor`，静默忽略等于
   "以为收紧了实际没收紧"——这类事故最难查，宁可起不来。
2. **坏值 = 启动失败**，不靠 `clamp` 兜底。`config::validate_envelope` 只拦自相矛盾：
   `tau_floor ∈ (0,1]`、`k_max ≥ 1`、`recall_max ≥ 1`、`budget_slot_max ∈ (0,1]`、
   地板 ∈ `[0,slot_max]` 且**地板之和 ≤ 1**。

顺带修出一个真缺陷：`clamp` 的预算缩回是"整体除以 sum 再抬地板"，两槽都被抬到
地板时**和会回到 > 1**，破坏 `Σbudgets ≤ 1` 这条不变量——而包络自身就能触发它。
改为按"可让出余量"精确压缩（地板是**下限**不是固定值：高于地板的槽才让出）。
`test_config` 用 `floors=0.49/0.49 + 全槽 1.0` 钉死：压缩后和 ≤ 1、每槽不低于地板。

验证：`[config]` 127 断言绿；全量 21963 断言 / 330 用例绿；冒烟三条路径
（合法加载 → listening、键名手误 → `unknown envelope key`、地板越界 → 拒绝）全部符合预期。

**5.14 工具面生产启用（✅ 已完成）**

§5.8 让执行闭环"能跑"，但**生产进程一个工具都没注册**：`server_main` 没有
`attach_tool_host`，`Server` 没有 registry/executor/host 实例，`skill::Catalog`
零消费者。现象是模型即使写出合法 ```tool 块，也没有声明集、没有执行器——工具能力
在部署形态下等于不存在（docs/16 §7 记的"ToolHost 生产 attach 为 0"）。

三块补齐：

1. **隔离形态进声明**：`ToolDecl::isolation ∈ {External, InProcess}`，**默认 External**。
   清单/技能包/MCP 进来的工具一律要求沙箱；`InProcess` 只能由**代码注册点**声明
   （内置纯函数，无文件/网络/进程系统调用面）。这样"清单里写错一个字段就关掉沙箱"
   在类型上不可能发生。执行器按声明分流：External 先过 `sandbox::Gate`（后端缺席
   即 fail-closed），InProcess 跳过策略点但仍在名字+版本约束下。
2. **内置工具集**（`tool/builtin_tools.cpp`）：`text.echo` / `world.clock` /
   `tool.list`。全部 `pure_readonly + InProcess`，结果只依赖 `(args, 拍位点)`，
   可重放、可 offload。值不是"有个工具能用"，而是把装配链在生产接通。
3. **装配**：`Server` 持 `tool_registry_ / tool_gate_ / tool_executor_ / tool_host_`，
   `create()` 里注册并声明内置工具；`Host::Deps.tool_executor` 指向它；
   `server_main` 把 `tool_host()` 挂到每个驱动上。

顺带修掉一个我自己引入的真 bug：`entries_[key_of(decl)] = Entry{std::move(decl), …}`
里**赋值右侧先求值**，等轮到 `key_of` 时 `decl` 已被移空——三个工具全塌到 `"@1"`
同一个键上（表现为"注册成功但调用全 unknown"）。`test_builtin_tools` 用
`entries().size() == 3` + 逐个 `find` 钉死。

验证：
- `test_builtin_tools`：清单稳定、无后端可执行、坏参数显式失败、外部工具同表仍 fail-closed；
- `test_tool_execution` 新增生产形态用例：内置工具 + **无沙箱后端** → `tool.result`
  真的回填了回显内容（这条是"生产工具面是否真的活着"的守门人）；
- `test_tool_wiring`：`Server::create` 后声明非空、`tools_ready()`、每个声明都能找到实现；
- 全量 21997 断言 / 335 用例绿；`oly-server` 冒烟正常。

边界（有意）：External 工具**仍然一个都没有**——沙箱后端（Windows Job Object /
Linux namespaces）尚未实现，所以清单工具会 fail-closed。这是正确形态：宁可拒绝，
不裸跑；接后端是独立批次，不影响内置面。

**5.15 未接线模块的逐项裁决（✅ 已成表并上门禁）**

docs/16 §7 要求对这 9 个模块"逐项决定：接线或标 experimental"。本轮把它变成
**机器化裁决**，而不是文档里的一句口头结论——`tests/gate/test_module_status.cpp`
扫描 `src/`（排除模块自身目录）统计生产 include，并对三态各设一条硬判据：

| 模块 | 状态 | 依据 |
|---|---|---|
| `sandbox` | **Wired** | 工具执行强制点：`ToolExecutor` 先过 `Gate`，后端缺席 fail-closed |
| `relation` | **Wired** | 关系路召回：`View::recall` 第三路 + 写者线程重建倒排 |
| `skill` | **Wired** | 目录 → 提示板 Skills 槽（`OLY_SKILLS_FILE` + StaticProvider，§5.17） |
| `seam` | Experimental | 注册生命周期/撤销序：无热更入口 |
| `lineage` | **Wired** | D2 fork/discard/lineage REST + 父链只读重放投影（记忆召回过滤仍无消费者） |
| `rpc` | Experimental | 跨节点通道：单节点部署 |
| `schedule` | Experimental | 宿主级排程：缺 caller-driven 后台车道调用方 |
| `artifact` | Experimental | 版本化制品：内置工具是纯函数，无热重载需求 |
| `tier` | Experimental | PG 归档分层：部署无 PG |
| `reflection` | Experimental | LLM 批化抽取框架；确定性抽取已并入会话反思（§5.6） |

判据（三态各一条，反向测试覆盖）：

- **Experimental 必须零生产引用**——有人引用却没改状态，门禁红（防"文档说没接线，
  实际生产已经在依赖"）；
- **Wired/Dormant 必须有生产引用**——防"接了没插电"（代码在、生产不用）；
- **必须有理由**——空理由等于没裁决。

反向测试构造迷你仓库注入两类违规 + 一类合规形态，断言"报错集合 == 预期"。
现仓自扫通过，说明这张表与代码事实一致（不是抄文档）。

`reflection` 特别说明：它的 `ReflectionHost`（FactExtraction/RelationUpdate 框架）
仍是零消费者，而实际在跑的是 `session::memory_reflection` 的确定性抽取。**不删**
——LLM 批化抽取（P3 车道）接线时它是现成的落点；但必须承认当前是"两套形状、
一套在用"，所以标 Experimental 而不是 Wired。

**5.16 压缩摘要的截断语义修正（✅ 已完成）**

`board.compact` 的摘要是窗口文本确定性折叠后**字节级硬切 240 字节**。问题不是长度，
是切点：从句子中间劈开会产出"……她说今晚不必点"这样的残句，摘要读起来像损坏，
也丢了语义单元（docs/17 把它列为 C4 的核心差距之一）。

改为**只在整条消息边界截断**：拼接时记录每条消息结束偏移，超限时取 ≤ 上限的
最大边界；只有首条自身就超限才退化为 UTF-8 安全字节切。语义是"宁可少留一句，
不劈半句"。

`test_compact_surface` 新增反证用例：三句各 90 字节（合计 276）→ 摘要必须恰好等于
前两句 + 分隔符（183 字节），且不含第三句任何片段。

**仍未做**（docs/17 §4 的原始目标）：按**轮**切分并强制保留"最新一整轮"。
现在的边界是消息级，比轮级弱；等真模型摘要（P3 批化）接线时一并做——纯截断下
"保留最后一轮"只是换截断方向，真正需要轮级结构的是 LLM 摘要的输入构造。

**5.17 技能目录接线：Dormant → Wired（✅ 已完成）**

`skill` 此前是 Dormant：目录门（`ToolHost::attach_catalog`）代码就位，但生产既没有
provider 也没有 refresh，`Catalog` 全库零实例——Skills 槽恒空，模型不知道有什么能力。

三块补齐：

1. **`skill::StaticProvider`**：部署清单/内置表这类"已知全集"的来源。与包目录/MCP
   的区别是**没有发现动作**——`list()` 恒成功，因此目录快照必然 `complete`，
   不会因为一次抖动让整个工具面退避。空表也是合法输入（没配技能 ≠ 目录损坏）。
2. **`OLY_SKILLS_FILE`** 下发（JSON 数组）：`{name, description?, when_to_use?,
   model_invocable?, user_invocable?}`。与包络同纪律——**未知键 = 启动失败**
   （`nmae` 这类手误会让模型看到一份空清单却不报错）。
3. **接进提示板**：`DeliberationConfig::skill_catalog` → `assemble()` 只读**完整快照**
   的 `model_view`（过滤 `model_invocable=false`），渲染为 `name：description（when）`
   进 Skills 槽；不完整则整槽缺席。

验证：
- `test_skill_prompt`：① 空表 refresh 仍 `complete` 且 `visible` 为空（不假装有）；
  ② **课程级闭环**——清单里放一条可见技能 + 一条 `model_invocable=false`，跑一拍后
  从捕获型 provider 拿到模型**真实收到的 prompt**：可见技能名与描述在，运维专用那条
  不在（证明目录→驱动→提示板这段胶水真的通了，而不是"目录里有东西"）。
- 冒烟：`OLY_SKILLS_FILE` 合法 → `skills loaded: 1` + listening；键名手误 → 拒绝启动。
- 全量 22044 断言 / 341 用例绿。

**5.18 工具/技能运维读面（✅ 已完成）**

装配是否真的把工具挂上了，此前只能读代码或翻日志——"模型能拿到什么"在外部不可核验，
装配错了（声明为空、目录不完整）也看不出来。

- `GET /v1/tools`：`{ready, tools:[{name, version, pure_readonly, isolation}]}`；
  `ready` 直接暴露目录门结论（目录不完整 → 工具面整体退避，这里一眼看到）。
- `GET /v1/skills`：`{complete, skills:[{name, description, when_to_use}]}`，
  只列 `model_view`（模型面），`user_invocable`/`layer` 不混进来——否则运维会误判
  模型视野。
- 两个读面都要 token（401 分支已在 e2e 钉住）。

`test_api_e2e` 新增断言：`ready:true` + `text.echo` + `in_process`、`complete:true`、
无 token 401。冒烟实测输出：

```
{"ready":true,"tools":[{"name":"text.echo",...}]}
{"complete":true,"skills":[{"name":"courtyard.sweep",...}]}
```

**5.19 R19 可配置项扩展与热重载接口（✅ 已完成）**

**配置面**：新增 `config::Runtime`（`deadline_ms / max_tokens / tool_cache_capacity /
tool_cache_ttl_ms`）。它**刻意不进 `Values`/ContentId**——Values 是行为语义（写进
`decision.recorded` 的归因锚），Runtime 是资源/超时参数，热调不该改写行为归因。

- `GET /v1/config`：revision + runtime + gateway 上限，一次 load 得到一致视图；
- `PATCH /v1/config`：平台 Owner 专用；**未知键/坏值 400 且 revision 不动**
  （"写错键名静默忽略"等于没配）；成功则 CAS 原子换手 + 同步工具缓存容量/TTL；
- 网关改动经 `Domain::publish_compiled` **广播到每个 loop**，API 线程只投递，
  不触碰网关状态机（07 §1 单写者纪律）。实测 PATCH 后 `revision=2`、
  `deadline_ms=4000`、`gw_max_switch=3` 立即生效。
- 消费点：`DeliberationDriver::assemble` 每轮从 `runtime_source` 取**一份**值快照
  （同一拍的 deadline/max_tokens 不会前后不一致）。
- 顺带修掉一个潜伏竞态：`ToolHost` 跨会话 loop 共享，`ToolCache` 此前零锁；
  热调线程改容量/TTL 与会话 loop 的 get/put 会并发 → 单一短临界区（门禁登记）。

**sandbox 按三原则重做**：

| 原则 | 落地 |
|---|---|
| 通用性 | `Capability` 位（fs_read/fs_write/net/process/env）取代 Full/Partial 二分；工具声明最小必要能力，门按位裁决，缺能力 `sandbox:capability-denied` 显式拒绝 |
| 扩展性 | `BackendRegistry` 宿主按名字注册实现；REST 只能**选择**已注册后端，不能凭空声明能力（否则是安全剧场）。Gate 持 current binding，`check()` 零锁读，蓝绿换手在途仍持旧引用 |
| 性能 | 策略与后端各一份 `atomic<shared_ptr<const T>>`；写侧 COW 整份换手、读侧 `atomic_load` + `unordered_map` + 位与；熔断计数全原子。4 线程 × 2000 次 check 同时 400 次策略换手，拒绝数 0 |

`GET /v1/sandbox` 暴露 `{backend, available, enforcement, capabilities, partial_action,
policy_revision, registered}`；`POST /v1/sandbox/backend {"name":...}` 选宿主后端；
`PATCH /v1/sandbox` 热调部署策略与 Partial 处置。生产默认**零注册后端**——
External 工具继续 fail-closed，不做"口头 Full"的假后端。

验证：全量 22093 断言 / 344 用例绿；e2e 覆盖 PATCH→GET、坏补丁/未知键 400、
sandbox 404（未注册名字）、401；门禁登记新增 3 处锁；server 冒烟三条路径符合预期。

**5.8 工具执行闭环（✅ 已完成）**

`ToolInvoke` 此前只落 `tool_call.invoked` 事实、没有执行器，`sandbox::Gate`
生产零消费者——工具能力在生产等于不存在。补齐：

- `tool::ToolRegistry`：按 (name, version) 注册确定性 `ExecFn`（纯值语义，
  无 IO 阻塞——IO 型工具由实现方异步化后喂结果，是换型点）；
- `tool::ToolExecutor::run`：先过 sandbox 强制点（无后端 / Partial+Reject /
  熔断 → fail-closed，**绝不裸跑**），再查注册实现，失败显式 `code`；
- `SessionRuntime::Deps` 注入执行器 + 后端；`ToolInvoke` 落 invoked 事实后
  连发 `tool.result`（成功带结果文本，失败带归因码）——不留孤儿调用，
  与提示板 P04 的 tool_call/tool_result 配对契约对齐。事实只在 loop 上 emit，
  单写者域不变；执行是同步纯函数，零新线程、零锁竞争。
- 生产未装配执行器时退化为旧形态（只落 invoked），既有黄金流逐字节不变。

---

## 5.1 已解决：Release 独有 SIGSEGV（根因：捕获型协程 lambda 悬垂）

> **2026-12-01 已定位并修复**。根因不是 io_context 或 promise 的生命周期，而是
> `co_spawn(ctx, [&]() -> awaitable<void>{...}(), detached)` 这个模式本身：
> **临时 lambda 在 `co_spawn` 表达式结束后立即销毁，而协程帧保存的是指向它的
> `this`**。协程恢复时通过悬垂 `this` 访问捕获变量 → O2 下踩内存（Debug 侥幸不崩）。
>
> 修复：
> - 生产 `Shard` 的每拍协程改为自由函数 `tick_session(SessionRuntime*, uint64_t)`
>   （按值参数被拷进协程帧，生命周期与帧一致）；
> - 测试中全部协程改为自由函数按值收参；
> - `GatewayAsync::drive` 的 deadline 由「协程 lambda 捕获 timer」改为
>   `shared_ptr<steady_timer>` + 普通 handler，并在应答到达时 **cancel**。
>
> 附带修掉一个真实缺陷：deadline 定时器此前从不取消，**每次网关调用都让
> io_context 多持有 8 秒工作**（实测同一 loop 连续两次决策被硬拉开 8s；
> 修复后 0.071s）。
>
> 验证：Release（RelWithDebInfo）`[gateway-async]` 连跑 3 次全绿；全量 298 用例
> 仅剩已知的 `test_api_e2e` 时序抖动（单独重跑 3 次全绿），无 SIGSEGV。

### 历史取证（保留作方法论档案）

**症状**：`win-release` 全量在第 52 个用例左右 SIGSEGV；Debug 全绿。

**症状**：`win-release` 全量在第 52 个用例左右 SIGSEGV；Debug 全绿。
稳定复现于 `[gateway-async]` 组（`test_gateway_async.cpp` / `test_gateway_async_roundtrip.cpp`），
而非单一用例。

**取证**（RelWithDebInfo + cdb `!analyze -v`，符号栈）：
- `FAULTING_SOURCE_FILE` = `boost/asio/impl/io_context.hpp:241`
- 栈：`drive$_ResumeCoro$1` → `initiate_post_with_executor` →
  `io_context::basic_executor_type::execute` → 崩
- 失败桶：`INVALID_POINTER_READ_ONE_BIT_c0000005`
- 即：`GatewayAsync::drive()` 恢复时向 `gw_exec` post，executor 指向的 io_context 已不可用。

**已逐个反向验证排除**（每项单独构造后仍崩）：
| 假设 | 验证方式 | 结果 |
|---|---|---|
| timer 协程悬垂 | 整个超时分支禁用 | 仍崩 |
| 250ms 阻塞 post | 删除阻塞件 | 仍崩 |
| 跨用例协程泄漏 | 单跑该组 | 仍崩 |
| promise 栈悬垂 | 改 shared_ptr 按值捕获 | 崩溃点转移，仍崩 |
| io_context executor 悬垂 | io_context 改 shared_ptr 持有 | 仍崩 |
| 超时分支本身 | deadline 改 500ms（不超时） | 仍崩 |

**当时的误判链**（保留）：先猜 timer 协程、再猜 promise、再猜 executor，全部排除。
真正的信号是 cdb 符号栈里的 `$_ResumeCoro$`——它说明崩溃发生在**协程恢复**，
而不是资源析构；顺着这个信号才定位到 lambda 的 `this` 悬垂。

**制度改进（必须落地）**：CI 增加 Release 构建与全量运行。当前只跑 Debug，
这是该缺陷长期未被发现的根因。另把「协程不得用捕获型 lambda」写进本文 §8 纪律。

---

## 6. 验收标准

- **功能**：全量用例绿，逐字节基线不破（历史黄金流是回归探针）。
- **语义**：任何索引/池化改造都不得改变排序、分数、事件序；以既有用例＋新语义护栏证明。
- **性能**：每 Wave 在同一基准上有可复现收益，且反向验证按预测退化。
- **并发**：线程数不随会话/请求增长；无热路径临时线程；无锁内 I/O、锁内扫全表。

---

## 7. 与其他文档的关系

- `16-production-readiness-review.md`：架构债取证档案；当前剩余项以 `21-dev-schedule.md` 与 `22-decisions.md` 为准。
- `17-memory-persona-proposal.md`：记忆/角色提案档案；本文 §3 固化其已落地部分，
  §4.2 继承其契约项。
- 执行顺序的权威已迁至 `21-dev-schedule.md`；本文是性能判据与反向验证的档案。

---

## 8. 全链条阻塞纪律与审计（硬规则，长期有效）

> 触发：用户要求「后续确保全链条上没有可能占有主线程的阻塞操作」。
> 本节是**常设纪律**，新增代码与每次 Wave 都必须过这一关。

### 8.1 四条硬规则

1. **reactor 上零阻塞**：会话 loop / 网关 loop / API loop 上禁止
   `sleep`、`future.get`、`cv.wait`、`join`、同步文件 I/O、同步网络 I/O、
   以及任何无上界的锁等待。CPU 长任务走 `ComputePool`，I/O 长任务走专用线程/车道。
2. **限定等待必须可撤销**：任何带超时的等待，在结果到达后**立即 cancel 定时器**。
   （反例：`drive()` 的 deadline timer 从不取消，每次网关调用白占 8 秒——
   已修，见 §5.1。）
3. **协程不得用捕获型 lambda**：`co_spawn(ctx, [&]() -> awaitable<...>{...}(), detached)`
   的临时 lambda 在表达式后销毁，协程帧的 `this` 悬垂。一律用自由函数按值收参。
   （这是 Release 独有 SIGSEGV 的根因，见 §5.1。）
4. **测试夹具不得"占住 worker 等外部信号"**：断言失败会跳过释放，池析构 join 死锁。
   用 RAII guard，或改用"已停机池 → 内联回退"这类无阻塞形态。

### 8.2 现状审计（2026-12-01）

| 位置 | 行为 | 结论 |
|---|---|---|
| `src/app/src/server_main.cpp:132` | `sleep_for(1h)` 保活 | ✅ 非热路径（进程驻留） |
| `src/exec/include/oly/exec/writer_lane.hpp:125,134` | cv 等待 + `coalesce_ms` sleep | ✅ 专用写线程，有界；不占 reactor |
| `src/exec/src/compute_pool.cpp:67` | worker cv 等待 | ✅ 计算池自有线程 |
| `src/exec/src/loop_pool.cpp:63` / `compute_pool.cpp:56` | `join()` | ✅ 仅停机 |
| `src/logdb/src/store.cpp:74,143,278,351` | `fread/fwrite` | ✅ writer 线程或引导期；不在 reactor |
| `src/session/src/session_runtime.cpp:1312,1369` | `BatchSlot` cv 等待 | ⚠️ 仅阻塞形态 `drain()`（测试/直连）；生产走 `drain_async`。保留但需在文档标注 |
| `GatewayAsync::drive` deadline timer | 应答后不 cancel | ✅ **已修**（§5.1）：完成即撤销 |
| `DeliberationDriver` 召回 | 曾在会话 loop 内联 O(N) | ✅ **已修**（Wave 1）：`ComputePool` offload，池满内联回退 |
| ~~`Store::publish()` 全册重制~~ | 反射批触发，O(N) | ✅ **已修（R17）**：MemoryWriter 一次排空后只 publish 一次；且异步 tick 已接 `maybe_reflect`（生产路径） |
| `SessionRuntime::snapshot_now()` | 同步写快照文件 | ⏳ 未接线（仅测试调用）；接线时必须走 writer 线程/后台，禁止在 reactor 写盘 |
| `ReflectionHost::run_pending()` | 归纳批 + `publish` | ⏳ 未接线；接线时作为后台任务，不占会话/网关 loop |
| `assemble_board` / `render_prompt` | 每拍每角色，CPU + 分配 | ⏳ 评估：量大时纳入 Wave 3 缓冲池化 |

**门禁覆盖**：`tests/gate` 已把「捕获型协程 lambda」加入禁令（反向测试必红），
与 `std::thread`/`std::jthread`/`sleep_for`/`block_on` 同级；新增代码若犯规则构建红。

### 8.4 已解决：`test_api_e2e` 偶发 256 vs 300（**可见性早于持久化**）

**取证明链**：
1. 服务端探针（Release）：失败时 `replay n=256`，成功时 `n=300`——不是传输丢帧，
   是**日志读取本身只拿到 256 条**。
2. 256 = 4×64，正好是测试「4 批已落盘、最后一批未落盘」的边界。
3. 测试的追平判据是 REST `head_seq`；该值来自 `registry.Session::head_seq`，
   在 `emit_fact` 时即前进——**投影可见早于 fsync**（05 §3 的「先持久后可见」
   只约束了外部订阅，REST 读的是内部投影）。
4. 订阅重放从段存储读**已持久**日志 → 少最后一批 → 256。

**这不是测试写错，而是外部可观测性缺一个"持久边界"**。修复两处：
- `GET /v1/sessions/{id}` 新增 `committed_seq`：由 `on_commit` 后的 sink
  （`record_on_api_`）推进，是真正的持久化边界；与 `head_seq` 之差 = 在途批。
  客户端要「读到的历史一定能重放」时用 `committed_seq`。
- F1 用例的追平判据从 `head_seq` 改为 `committed_seq`。

**验证**：Release 单跑 F1 连跑 6 次绿；Release 全量 2 次、Debug 全量 1 次全绿。

**附带修复**：同用例另一处 `REQUIRE(got)` 失败——300 条历史时只读一帧就发 signal，
此时订阅尚在重放、未登记，signal 必然丢失。改为等到 `sync` 再发。
（该断言失败还会跳过 `s.stop()` 泄漏 server 线程，污染后续用例——测试资源必须 RAII。）

### 8.3 每 Wave 的验收清单

- [ ] 新增/修改路径上无 §8.1 四类问题（逐行 review + grep 取证）；
- [ ] 所有限定等待在完成路径上 cancel；
- [ ] 协程一律自由函数；
- [ ] 线程数不随请求/会话增长（线程门禁绿）；
- [ ] Release 全量连跑 3 次无 SIGSEGV（RelWithDebInfo 或 Release+PDB）。

## 9. R20 执行契约与隔离边界（2026-12-04）

### 9.1 隔离的三层分解（决策：不接进程后端）

"隔离"此前被混为三种需求，逐层裁决后只留一层需要进程边界：

| 层 | 威胁 | 现有防线 | 进程边界 |
|---|---|---|---|
| 输入 | 模型伪造/刷调用、未声明工具 | ToolGate 三道闸（已接线闭环） | 不需要 |
| 能力 | 只读工具被诱导写、路径越界 | Gate 能力位 + 三级策略 + **执行契约 confine_path** | 不需要 |
| 代码 | 外部工具实现恶意 syscall | 生产零外部工具，External 全 fail-closed | 需要，但当前无负载 |

**"必须隔离"的严格触发条件**：① 接入不可信外部代码（MCP / 第三方插件 / 用户
技能包，其实现可任意 syscall）；② 需要硬 CPU/内存钳制防 DoS。两者任一出现之前，
进程后端保持未接——这是 fail-closed 的正确形态，不是能力缺失。用户长期纪律
（`.workbuddy/memory/MEMORY.md`）：线程不膨胀、尽量保持单一进程、除必须隔离外
不引入进程。

### 9.2 执行契约：判定到强制的最后一环（已落地）

R19 的 `sandbox::Decision` 只有"放行/拒绝"一位：`granted` 标为"归因，不参与裁决"，
`policy` 从未下传执行面——判定完即丢弃。这是安全剧场：策略说 workspace 是 `D:/ws`，
工具实现却根本不知道这个约束。R20 补齐：

- `Decision` 新增 `policy` 载荷：允许路径必带（Partial+Warn 同样必带），拒绝路径必空；
- `sandbox::confine_path(raw, decision, for_write)`：纯词法计算（不 stat、不解析符号
  链接），按规范化后是否落在 `workspace_root` / `extra_writable_roots` 内裁决，并按
  `granted` 能力位检查读写。可 offload、可重放；
- `ExecContext` 新增 `sandbox_decision`；`ToolExecutor::run` 随上下文下传判定；
  InProcess 工具显式"允许 + 零能力"，防止纯函数被误当文件工具。

**语义判据而非表象**：区内含 `..` 的合法路径（`notes/../a.txt`）不误伤，越界的
`../outside.txt` 拒绝。反向验证：把 `within(base)` 改为无条件 true 后越界断言按预测
变红，恢复后全量绿。符号链接逃逸由工作区部署纪律保证（区内不放指向外部的链接），
不属 `confine_path` 承诺。

### 9.3 工具执行 offload：取证后不接（先量后改）

`apply_command:1304` 在会话 loop 同步执行工具曾被视为性能缺口。取证推翻：三个内置
工具都是纯函数——echo = JSON 解析 + 回显，clock = `to_string`，list = 遍历三项——
执行为微秒级；投池 + post 回 loop 的线程切换开销同量级或更大，属**负收益**而非
"未到阈值"。

真实触发条件（到点再接，复用已有 `exec::ComputePool` + `await_compute`，不改
`apply_command` 的同步语义）：出现 CPU 密集型工具（大文本变换 / 批量哈希），或 IO
工具由实现方异步化后需要喂结果时，按实测 p99 决定是否 offload。当前保持同步执行。
