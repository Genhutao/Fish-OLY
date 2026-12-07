# OLY 世界引擎 · 工程纪律与验收

本文记录现行工程边界与验收；新实现的异步及确认契约见 [07-vnext-architecture.md](07-vnext-architecture.md)。现行例外是待偿还的技术债，不是后续实现的豁免。

## 16 · 工程约束

### 1. 单写者域与状态归属

每个可变状态只有一个写者 loop；跨线程只能通过有界通道投递命令或只读快照读。`Server::registry_` 是身份权威主表；分片通过命令通路写入；派生层（API 尾窗、记忆册、explain）从事件流重建，不做第二真相源。

### 2. 并发与线程预算

复制注册表锁只保护流到段存储的映射；`Receiver` 的每流锁目前串行化该流的 append 和 sync，实际跨磁盘 I/O。`ReplicaService` 还有 pass 锁与注册表锁（锁序 pass → 注册表）。每流锁跨同步 I/O 是现行限制，不是新路径的写法。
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
- **新增路径不得在 reactor 上同步 I/O 或阻塞等待。** 沿用原生异步接口；旧段存储的同步刷盘隔离在定容 writer，归档、复制收口分别走已登记的后台执行域。现行复制 RPC 收包仍在 I/O 线程同步 append 到页缓存；不做 fsync 并不能证明不阻塞，且收包回执不是持久确认。API 冷读及同步交接等待也是现行例外，不能作为新路径的模式。
- 外部异步操作使用截止点、取消和唯一完成槽；完成撤销计时器。捕获型协程 lambda 不能作为脱离闭包生命周期的任务使用，优先用按值传参的协程函数。
- 派生层锁内只做内存操作。把冷读移到锁外不等于从 reactor 隔离。
- 分开计量受理、持久确认、投影可见和送达。新路径以确认前缀驱动发布；现行 `SegmentStore::committed_seq()` 可先于实际刷盘推进，不能拿它证明持久。弱同步设置也不能给出刷盘承诺。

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

新路径的冷尾读和全链重放都须走异步 I/O 或隔离车道；在 reactor 上直接调用 `read_tail`、拆段校验或移到锁外，仍可能阻塞。现行 API 的冷读和订阅补发不满足这一点。命令 TTL 清扫按队首逐条摊平，不以全表 `erase_if` 替代。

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

现行全量入口为 `oly.all`；用例与断言数以实际运行输出为准。

### 6. 规模与故障验收（从历史设计恢复）

以下是验收场景，不是已达成的生产指标。原文可用 `git show <提交>:<路径>` 查阅：
`5427fca:docs/14-m2-engineering-plan.md` §2 E3、`5427fca:docs/18-performance-concurrency-plan.md` §5.10 R2、
`5427fca:docs/05-storage.md` §6。保留可观测结果，不冻结段布局、同步原语或调度算法。

| 路径 | 恢复的验收口径 |
|---|---|
| 提交与发布（E3） | 计量每逻辑批的编码、入队与同步次数；会话向 API 发布的交接不复制全量状态。身份快照另测，不用会话发布指标替代 |
| WS 扇出与 REST 尾读（E3） | 扇出工作量按实际订阅者计，历史补发按游标缺口计；热尾读按返回窗口计。分别记录排队字节、冷读耗时和慢订阅续传，不能只测热缓存 |
| 记忆召回（E3） | 查询按命中候选计，不在查询时全册重算派生字段；召回延迟和索引更新成本分开测，不能把读放大转成不计量的写放大 |
| 线程与周期快照（E3 / R2） | 固定部署配置下，线程数不随会话数增长。固定每拍快照预算和投影大小，单独测每轮首拍与普通拍；不得把建表、排序或复制移出采样来满足 p99 |

规模梯度沿用 1k / 10k / 100k，但总会话数、活跃数、每流历史长度和订阅数须能独立变化。固定活跃数与输入速率看常驻成本；固定总会话数升高活跃数或输入速率找饱和点。报告句柄数、内存、积压、拒绝数和各水位的延迟：现行 `202` 的内存受理、VNext `202` 的持久 inbox 受理、业务终态提交、投影可见，四个口径不得混计。结果应注明构建类型、机器、后端和同步配置。

| 故障点 | 恢复的验收口径 |
|---|---|
| 批次未写完即退出 | 仅在能确认残批位于持久边界之后时丢弃；恢复后的流无 seq 空洞。已确认前缀损坏应报错，不能静默截断 |
| 持久化之后、发布之前退出 | 恢复后从已确认游标补发；相同命令 ID 不重复生成事实 |
| 磁盘满或同步错误 | 停止受影响写域的准入，不报告持久成功；若仍提供旧投影，须标明陈旧。结果未知与确定未提交分开报告 |
| 节点失联或切换 | 分开验收已确认前缀、未复制尾部、旧写者失权和恢复时间；异步复制不沿用旧文的亚秒目标作为保证 |

### 7. 复现：单节点持久回执探针

在已配置的 Windows x64 MSVC 环境中构建 Release 服务，用 Python 3.11+ 运行 [receipt_probe.py](../bench/receipt_probe.py)：

```sh
cmake --build --preset win-release --target oly-server
python -I bench/receipt_probe.py --server build/win-release/src/app/oly-server.exe --dispatch ready verify
python -I bench/receipt_probe.py --server build/win-release/src/app/oly-server.exe --dispatch ready bench --rate 40 --requests 200 --require-all
```

探针只连接自己启动的回环服务，使用新临时目录和随机监听端口，不继承外部模型配置。`verify` 在观察到持久终态后强制终止自己的子进程，同目录重启，在重试前查询原回执，再检查同键同载荷返回原 ID/seq、异载荷返回 409、历史仅一条。它不验证断电或刷盘成功但尚未发布这一内部时点；后者由故障注入回归覆盖。

`bench` 在确认自治暂停后开始，以固定到达计划驱动有界队列；每个客户端协程在同一连接顺序提交、查询回执。报告计划到达、尝试提交、`202`、客户端观察到的持久确认及失败；连接数、复用请求数、轮询量和排队分位数单列。未确认是未知结果，不等于未写入。确认延迟含客户端排队、网络、轮询与服务端处理，不是纯刷盘时间；未测独立的投影可见延迟。`--require-all` 可作为小规格冒烟判据，未确认的请求仍出现在 JSON 计数中。不同机器、并发和到达率应重新测量，不将结果外推为容量上限。

一次本机实测（Windows build 26200、16 逻辑 CPU、MSVC Release、Python 3.14.6、单会话、1 KiB 消息、16 个客户端协程、20 ms 轮询）：

| 计划到达 | 已确认 / 计划数 | 含排空确认吞吐 | 到达→发送 p99 | 到达→202 p99 | 到达→观察确认 p99 |
|---|---:|---:|---:|---:|---:|
| 40 条/s | 200 / 200 | 39.5 条/s | 16.7 ms | 17.3 ms | 181.8 ms |
| 120 条/s | 600 / 600 | 118.6 条/s | 28.5 ms | 29.9 ms | 178.9 ms |

两档均无拒绝或未确认，各建立 16 条测量连接；确认查询分别为 817 和 2,413 次。虽然受理 p99 低于 30 ms，客户端确认 p99 仍接近 180 ms。这组数据来自按拍调度版本，不等于刷盘延迟。

**Writer 容量与同步域。** `OLY_WRITER_CAPACITY` 是每车道排队与正在收口的批次额度，`OLY_WRITER_GROUP_MAX` 则只限制单组取件数。满时属主保留本批，并按车道停驻；收口释放额度后合并唤醒，唤醒不等于预留名额，提交仍要验额。只有未遇满时才按预算续跑，heartbeat 用于补漏，不是正常退压路径。持久回执默认不为成组主动等待（`coalesce_ms=0`），但总是合并已经就绪的批。显式正值窗口（非回执模式默认 2 ms）只对单个待处理批生效，后续入队或停机可提前结束等待，不重置首批截止点。热路径同步仍在既有定容 writer 域执行。

`groups` 计调度取件组，`batches` 计提交批，`syncs` 计 writer 实际调用 `SegmentStore::sync()` 的次数，不是操作系统刷盘系统调用数，也不代表调用都成功。不同 store 在同组仍各自同步；同 store 组内按原序写、共用组末同步。若中途跨段，未同步的旧段必须在关闭前先真实同步；这次调用发生在 store 内部，不计入 writer 的组末 `syncs`。每流严格模式只有一个在途写批，不能用跨 store 成组来假设已摊薄独立同步。共享提交日志的独立验证边界见 §18.8。

**历史对照：按拍与就绪调度。** 持久回执模式默认按就绪唤醒；`OLY_RECEIPT_DISPATCH=beat` 可作对照，非持久模式的会话调度不变。`--dispatch` 要求服务启动明确报告相同模式，避免意外对旧二进制做伪对照。下列历史基准使用当时的 2 ms 合批设置和 20 ms 轮询；在新版本显式指定 `--coalesce-ms 2` 只能固定配置值，不会恢复旧版的无条件睡眠实现。

```sh
python -I bench/receipt_probe.py --server build/win-release/src/app/oly-server.exe --dispatch beat --coalesce-ms 2 bench --rate 120 --requests 600
python -I bench/receipt_probe.py --server build/win-release/src/app/oly-server.exe --dispatch ready --coalesce-ms 2 bench --rate 120 --requests 600
python -I bench/receipt_probe.py --server build/win-release/src/app/oly-server.exe --dispatch ready --coalesce-ms 2 --timing bench --rate 120 --requests 600
python -I bench/receipt_probe.py --server build/win-release/src/app/oly-server.exe --dispatch ready bench --rate 1000 --requests 3000 --workers 64 --queue 128 --require-all
```

诊断单独跑：入箱等候按投递采样，writer 排队、写入至组合批同步返回、同步后发布按批采样。组同步段不等于单次文件同步耗时；不同分位数不能相减当作某阶段耗时。就绪路径不改变刷盘、发布和重启恢复契约。

**同一二进制对照。** 同上本机环境，单会话、1 KiB、自治暂停、真实同步、100 ms heartbeat、writer 配置的 2 ms 聚合窗口、20 ms 回执轮询；下表均未开启诊断日志。40 和 120 条/s 用 16 个客户端和 64 个排队槽，千条档用 64 个客户端和 128 个槽。

| 计划到达 | 调度 | 已确认 / 计划数 | 含排空确认吞吐 | 到达→202 p99 | 到达→观察确认 p99 | 查询次数 |
|---|---|---:|---:|---:|---:|---:|
| 40 条/s | `beat` | 200 / 200 | 39.0 条/s | 17.7 ms | 175.6 ms | 803 |
| 40 条/s | `ready` | 200 / 200 | 39.9 条/s | 17.4 ms | 50.8 ms | 400 |
| 120 条/s | `beat` | 600 / 600 | 118.2 条/s | 29.0 ms | 178.5 ms | 2,393 |
| 120 条/s | `ready` | 600 / 600 | 119.4 条/s | 16.5 ms | 74.0 ms | 1,238 |
| 1,000 条/s | `ready` | 3,000 / 3,000 | 981.7 条/s | 19.8 ms | 84.7 ms | 7,656 |

所有计划命令均实际提交、获 `202` 并观察到持久确认；无客户端丢弃、服务拒绝或未知终态。千条档排空共 3.056 s，客户端队列峰值 21 / 128，到达→开始 POST p99 为 18.4 ms。它验证了单会话短跑的确认比例，不满足 50 ms 参考门槛，也不验证长时稳态、跨流同步代价、订阅负载或 1k/10k/100k 会话扩展性。

**分段诊断 p99（ms）。** 以下为另跑样本；批次统计可能包含准备阶段的控制事实，不按消息条数加权。入箱时钟在属主取件结束，不覆盖命令随后等待已有在途批的时间。

| 模式 / 计划到达 | 入箱等待（样本） | writer 排队（批） | 写入＋组同步 | 同步返回→批发布 |
|---|---:|---:|---:|---:|
| `beat` / 120 条/s | 116.04（600） | 18.34（49） | 3.23 | 0.59 |
| `ready` / 120 条/s | 0.88（600） | 16.65（300） | 2.83 | 0.14 |
| `ready` / 1,000 条/s | 0.60（3,000） | 16.90（181） | 3.84 | 0.30 |

就绪调度证实去掉了交互命令的主要等拍开销。配置的 2 ms 聚合窗口不保证 writer 在 2 ms 后开始写入，排队中位数仍为 14.64–15.33 ms（两档 `ready` 诊断）。不要把分段分位数相加当端到端延迟；会话内等待上一批收口的时间仍未单列。

**历史千条档分项对照。** 用同一二进制、同一单流负载，分别改变 writer 主动合批等待和客户端轮询间隔。`--coalesce-ms 0` 只是去掉主动等待，仍合并已排队的工作，仍执行真实同步；当时默认窗口仍为 2 ms。

| 配置的合批窗口 / 轮询间隔 | 已确认 / 计划数 | 含排空确认吞吐 | 到达→观察确认 p99 | 查询次数 |
|---|---:|---:|---:|---:|
| 2 ms / 20 ms | 3,000 / 3,000 | 981.7 条/s | 84.7 ms | 7,656 |
| 0 ms / 20 ms | 3,000 / 3,000 | 985.6 条/s | 48.4 ms | 5,435 |
| 2 ms / 5 ms | 3,000 / 3,000 | 986.7 条/s | 66.2 ms | 10,454 |
| 0 ms / 5 ms | 3,000 / 3,000 | 992.5 条/s | 31.6 ms | 5,512 |

```sh
python -I bench/receipt_probe.py --server build/win-release/src/app/oly-server.exe --dispatch ready --coalesce-ms 0 --poll-ms 5 bench --rate 1000 --requests 3000 --workers 64 --queue 128 --require-all
```

另跑诊断（0 ms / 20 ms）将 writer 排队 p99 从 16.90 ms 降到 0.16 ms，但记录到的确认批数由 181 增到 1,386；两次采集分别覆盖 3,003 和 3,002 条事实（含准备阶段）。因此不能用全局取消等待替代有截止点的合批，也不能用更密的轮询替代持久确认通知。两种 0 ms 配置仅在这次约三秒的单流短跑中通过 50 ms 门槛。

**容量唤醒与默认机会合批。** 同一台 Windows 主机，Release、单会话、1 KiB、自治暂停、真实同步，64 个客户端、128 个客户端排队槽、20 ms 轮询。未覆写 writer 配置，启动确认 `ready` / `coalesce_ms=0`。1,000 条/s 开放环计划的 3,000 条全部实际提交、受理并观察到持久确认，未拒绝或丢弃；含排空耗时 3.037 s、确认吞吐 987.7 条/s，队列峰值 15 / 128，到达→观察确认 p99 **48.4 ms**。这与旧版本显式配置 0 ms 的一次结果接近；不能据此归因出容量回投的吞吐增益，也未证实多流稳态。

Release 18 个定向用例覆盖容量含在途、按车道释放、同流机会合批、无拍续跑和失败不误确认。实际子进程强退后可在重试前查到原回执，同键同载荷序号不变，异载荷冲突，历史只有一条。该轮只验证单流短跑和必要正确性，不外推到共享提交域。

### 8. 本地共享日志验证

`SharedJournal` 是共享写入域的单文件后端。以物理目标分组并同步，不用调度组大小推算物理刷盘次数；`journal_syncs` 单列 writer 发起的共享日志同步尝试（含失败，不计打开和重开），不与旧段的 `syncs` 混算。写前检验整组，成功同步后才推进各流视图；关闭并重开时完整校验后再次同步。结果不明停写，坏尾不自动修剪。以下是第一阶段的组提交验收；当前并发读与写权契约见 §18.10。

在已配置的 MSVC 环境运行定向验收，排除吞吐规模用例：

```sh
cmake --build --preset win-release --target oly_tests
build/win-release/tests/oly_tests.exe '[logdb],[writer]~[scale],[receipt],[self-scan]'
```

本次 Windows x64 MSVC Release 定向验收通过 **38 个用例、14,824 条断言**。写池夹具先完成一个准备批，再将两个逻辑流的三个批排成一组：`journal_syncs` 只增加一次。重开后两条流各自延续 `seq` 和哈希链，即使流 ID 的前 64 位相同也不串流。另覆盖同步失败不发布、坏尾不截断、超限拒绝，以及旧段滚动时仅先确认已经同步的旧段。

现有服务没有切换读取、重放或写入后端，也没有双写。见 [共享提交域契约](07-vnext-architecture.md#35-本地共享提交域首个验证切片)。

### 9. 每流读写契约

`StreamLog` 是运行时的每流句柄，提交和额度唤醒都用它给出的同一个物理域。恢复核对完整流标识，按原有规则取得同步证据；只读折叠通过 `StreamReader`，不拿写权限。严格 API 启动时在同一临界区发布读对象、排他确认水位和回执，不允许在线换绑。读取仍由原读池执行，并以确认水位约束结果，不以磁盘可读位置作为可见边界。

服务仍装配 `SegmentStore`；段文件开关、复制导入和交接等后端操作仍留在装配层。共享日志的并发前缀读和物理域写权交接见 §18.10。

定向复现（Release，排除规模基准）：

```sh
cmake --build --preset win-release --target oly-server oly_tests
build/win-release/tests/oly_tests.exe '[session]~[scale],[logdb],[writer]~[scale],[receipt],[durable-receipts],[self-scan],[cmd-index]'
```

本次 Windows x64 MSVC Release 构建 `oly-server` 和 `oly_tests` 通过；定向运行 **89 个用例、15,533 条断言**全部通过。回归覆盖不同完整 ID 共用路由键时的错流拒绝、经非 `SegmentStore` 流句柄完成真实写入与重开回放，以及严格 REST/WS 的确认围栏。未重跑吞吐基准。

### 10. 共享日志确认前缀与写权交接

- `SharedJournal` 先复制少量已确认索引，再按位置读盘，不与写入共用文件游标。Windows 从实际已打开的文件句柄重新取得定位读取句柄；POSIX 用 `pread`。索引锁不跨读盘或同步，读取不越过入场时的确认水位。稳定的每流游标仅在真实同步、组索引公布后推进，不在运行时读游标时加锁。
- `JournalDomain` 独占后端。启动写同步完成才交给唯一固定车道；writer 用不可重用的令牌取得在途许可。封门阻止新许可，不影响已经受理的批。同步、完成回调投递都结束后才释放许可；排空后才可独占收尾，而且不能再次激活同一代。执行器上已投递、尚未消费的回调仍由会话属主收束，不能用 writer 排空代替它。
- `StreamLog` 的共享域句柄按同一物理域投递，批同时绑定完整流标识。同步仍在既有 writer 域，冷读为同步位置读能力，由服务交给原有有界读域。没有新增生产线程，也不迁移既有数据或双写。试验性服务装配见 §18.11。

验证入口（不含规模基准）：

```sh
cmake --build --preset win-release --target oly-server oly_tests
build/win-release/tests/oly_tests.exe '[logdb],[writer]~[scale],[receipt],[durable-receipts],[self-scan],[cmd-index]'
```

Windows x64 MSVC Release 的 `oly-server`、`oly_tests` 构建成功；**47 个定向用例、23,426 条断言**通过。回归覆盖 writer 暂停发布时两个读者都能读到旧确认前缀、释放后读到各自新水位、错流批不写入，以及完成回调未结束时不得交回独占写权；排空后独占追加并重开核对。未重跑吞吐基准，POSIX 位置读分支未在本环境实测。

### 11. 共享日志服务试验

默认仍使用段存储。`OLY_DURABLE_MESSAGE_RECEIPTS=1` 与 `OLY_SHARED_SESSION_JOURNAL=1` 只在本地试验中使用，初次启用指定一个新数据根；预装会话与在线创建的会话共用同一组 WAL 段。不迁移遗留文件、不双写；已有 `<root>/seg/session.wal` 的根不允许降级成段存储。CLI 将会话 ID 放在 `<root>/world.txt`，重开要求保留原文件，不能以另一个 ID 在同一日志中创建替身。单段满时自动滚到下一段；同步异常或恢复发现坏尾时均不自动截断或回落到另一套后端。

滚段以段 0 = `session.wal`、后续段 = `session.wal.NNNNNN` 命名；`session.wal.manifest` 用双槽 CRC 记录活动段，交替代数可承受一次撕裂写。顺序固定为：新段头真实同步 → manifest 换代 → 写组。启动要求段号从 0 连续且 manifest 覆盖最高段；manifest 缺失但存在滚段、manifest 指向已删除段、中间段缺失均拒绝打开。仅当 manifest 尚未换代、最高段头不完整且没有任何已确认组时，才重建该尾段头；有已确认组的段一律不截断。单段字节、单组字节与段数上限分别由 `OLY_SHARED_JOURNAL_MAX_FILE_BYTES`（默认 512 MiB）、`OLY_SHARED_JOURNAL_MAX_GROUP_BYTES`（默认 8 MiB）和 `OLY_SHARED_JOURNAL_MAX_SEGMENTS`（默认 64）控制；总容量上界 = 单段 × 段数，耗尽后拒绝新提交，不删除已确认段。容量耗尽与任何写/同步失败走既有故障语义：在途批不发布、会话停写待离线恢复，已确认段保留。`GET /v1/shared-journal/status`（owner-only）提供活动段、段数、live/归档段数与字节、上限读面；容量跨 80% / 95% 阈值各告警一次。

归档只在启动打开阶段处理已封闭段：`OLY_SHARED_JOURNAL_ARCHIVE_ROOT`（空 = 关闭）下保存逐字节段副本与 `session.wal.archive` 追加式 CRC 目录，`OLY_SHARED_JOURNAL_RETAIN_SEGMENTS`（默认 2）保留最近封闭 live 段。顺序为复制并真实同步 → 改名 → 目录记录真实同步 → 下次启动删除 live 副本；目录撕裂尾忽略，归档文件缺失/字节数或 CRC 不符拒绝打开。`max_segments` 只约束 live 段数，归档段号可继续增长；归档段与 live 段同样逐组校验并参与历史读，`GET /v1/shared-journal/status` 的 `live_segments`/`archived_segments`/`live_bytes`/`archived_bytes`/`archive_root` 暴露水位。归档目录同卷时只释放 live 额度，不释放物理磁盘。

两个流可以共用物理写域，但各自的已确认序列、权限和历史必须隔离。停机验收分开核对：拒绝新投递、等待全部已接纳写批、在 owner loop 消化确认，再交回独占写权。只收尾已生成事实，入箱或仍未执行的 `202` 不承诺落盘。兼容性范围见 [API 契约](02-runtime.md#1-总则)。

在线创建走两阶段：身份主表先受理 `POST /v1/sessions`，归属分片把 `session.created` 作为 writer 批提交；真实同步成功后才从已确认前缀恢复 runtime、发布严格读面并标记驻留。writer 满时按 10 ms 有界重试；停机窗口内已提交但未激活的 genesis 由下次启动发现。身份 apply 后把主体/角色卡片检查点写入 Identity 流，检查点先于会话 genesis 入 writer；启动先恢复身份，再枚举 WAL 中全部已确认会话流，缺失的注册项按 `session.created` 的 canon/成员重建后再恢复，`canon_lock` 由检查点回填。创建成员必须是已存在的主体/角色；创建后的成员变更不在重启后恢复，fork/迁移/归档/复制仍拒绝。会话激活（启动发现或在线建流完成）后按 Persona 成员装配自治驱动，共享导演面保留 pause/resume。

实际进程探针只使用自己新建的临时根，校验启动标记、真实持久回执、强退后同一会话及同键重试，并确认未创建每会话段目录：

```sh
python -I bench/receipt_probe.py --server build/win-release/src/app/oly-server.exe --shared-journal --dispatch ready verify
```

本次 Windows x64 MSVC Release 构建 `oly-server` 与 `oly_tests` 通过。定向回归（上述标签加 `[shared-session-journal],[shared-journal],[api],[session]`）**129 个用例、25,304 条断言**全部通过；其中新增 2 个共享日志用例、179 条断言覆盖同一 WAL 双流确认与重开、在线创建会话与角色、身份检查点与 `canon_lock` 回填、重启发现与恢复、完整流 ID 隔离、拒绝降级为段存储，以及拒绝遗留段/孤儿快照；共享自治用例覆盖启动发现与在线建流的驱动装配、暂停/恢复和重启重挂。滚段用例覆盖整批切分、跨段链读、段号/组上限、尾段缺失检测、manifest 双槽与中断头修复；共享 API 滚段用例在小段容量下确认跨段历史、命令回执与重启恢复。容量读面用例覆盖 `GET /v1/shared-journal/status` 的 owner-only 访问、活动段/段数/总字节与上限一致性；容量耗尽用例覆盖写满停写、已确认历史保留、状态读面，以及调大段数重启后继续滚段写入；manifest 双槽损坏用例覆盖基线段重建与滚段后拒绝；共享路由边界用例覆盖 fork/archive/migrate/lineage 与 pause/resume 外导演操作的 412 拒绝；归档用例覆盖启动归档、目录确认、下次启动 live 清理、归档段历史读与状态水位、live 内归档目录与缺失归档段的拒绝，以及撕裂目录尾截断后的继续追加。共享模式下 CLI 不再默认启用 `<root>/tier` 归档；显式 `OLY_TIER_DIR` 仍由预检拒绝，复制与交接同理不装配。

探针实测通过：启动标记为 `session_store=shared`，收到持久回执后强退（退出码 1）；同目录重开仍选同一会话，原键重试返回原 `command_id` 与 `seq`，同键异载荷返回 409，历史仅一条原消息，未创建每会话段目录。

共享日志单流有界负载（1 KiB、ready 派发、`coalesce=0`）：200 条 @40/s 与 600 条 @200/s 均 `all_confirmed`；200/s 档 accepted→confirmed p99 34.6 ms、端到端 p99 49.6 ms，吞吐 197.4/s。该延迟含探针 20 ms 轮询，不是极限压测。
