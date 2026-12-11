# 08 · 后续开发路线与排期（v0.1，2026-12-10）

本文件是规模优化后的执行计划，不是验收报告。测量口径与历史证据见
[06-scale-architecture-audit.md](06-scale-architecture-audit.md)；运行时语义见
[02-runtime.md](02-runtime.md)。标注“估算”的数字不得当作 SLA。

## 0 · 当前基线

- 段模式 100k：建场 123 s（4 分片并行），5k/s 下 p99 1.36 ms；句柄受
  `session_loops × max_resident` 与 stdio 上限约束。
- 共享日志 100k（批量 genesis + 预算内装配）：建场 **0.70–0.72 s**
  （注册表 126 ms：create 84 + ACL 42；批量 ~462 ms；已扣除 bench ULID
  工厂 0.9 s 工具开销）；1k/s、8k/s 两档均 0 错误/8/8；8k/s + 128 客户端
  实测 7.6k ops/s；256 热集 p50 1.27 ms、p99 2.69 ms；峰值 **155–160 MB**、
  909 句柄（ACL 扁平化 + presence 小表 + 回执计数合并后）。
- 全驻留 100k（25k/片）：setup 3.5 s、7,981 ops/s、p50 1.36 ms、
  p99 2.57 ms、698 MB；验证 128 桶 RCU 在高常驻下成立。
- 冷扫 p50 ~16 ms 是 4 分片每片约 2k 次/秒的激活排队；单请求冷激活 285 µs。
- 分组会话段（P0-4 方案 A，opt-in）：100k 建场 **0.82–0.98 s**；100k @1k/s
  + 128 客户端、热集 256：0 错误、8/8、p99 **0.76–1.04 ms**；@8k/s 实测
  **7,986 ops/s、p99 3.14 ms、0 错误**；峰值句柄 913–914、工作集 142–172 MB
  （4×1024 常驻）。详见 06 §5.10。
- `RcuKeySet` 已改 128 桶：100k key Release A/B 插入 4.28 s→32 ms、
  摘除 1.04 s→20 ms。
- **重启基线（2026-12-12，Release，`oly_scale --restart`）**：分组段 100k =
  建场 ~0.57 s（批量 genesis），**重开 20.7 s**（create 222 ms + start 20.5 s）。
  start 几乎全部是身份事件全量重放：段/分组模式没有检查点，registry 里的 100k
  会话与成员必须逐条 apply。**这比建场慢 36 倍**，是 P2-1 的量化依据。
- 100k 内存估算：注册表 42–47 MB、身份快照 ~26 MB、API 派生 ~74 MB
  （ACL ~31 MB）、journal 索引 21–26 MB、runtime/基线 60–70 MB。启动 ACL
  播种的 26 MB 临时快照已移除。

## 1 · 无人值守决策规则

1. **正确性与持久性优先**：不弱化 fsync/确认/回执语义，不做数据迁移或双写，
   不自动修剪坏尾。性能数字不能换 durability。
2. **结构性问题优先于微优化**：先消除无界增长、O(N²)、整表复制、句柄泄漏；
   再做常数级调优。
3. **每次改动可验证**：Release 构建 + 定向测试；提交前跑全量回归。
   无法复现或无法解释的失败必须记录，不能靠放宽断言通过。
4. **提交但不推送**；一个连贯改动一个提交；保留无关修改与子 agent 在途文件。
5. **探测纪律**：只在全新临时目录启动自己的子进程；Job 内存上限；
   剥离继承的 `OLY_*`；不按名称杀进程；不为基准放宽持久语义。
6. **语义决策保守**：涉及幂等窗口、持久格式、权限可见性的改动，先写选项与
   风险，默认选择不减弱既有承诺的方案；无法确定时留待显式决策。
7. **协作边界**：主线与子 agent 按文件所有权分工；跨文件问题先报告再改；
   子 agent 的未提交改动不由主线擅自回退。

## 2 · 优先级与验收

| ID | 项 | 优先级 | 来源/状态 | 验收 |
|---|---|---|---|---|
| P0-1 | 注册表/ACL 建项预留 + 批量 allow | P0 | **完成** | registry 1094→126 ms（create 84 + ACL 42）；setup 0.84 s |
| P0-2 | 启动 ACL 播种不再构造临时全量快照 | P0 | **完成** | 省 `identity_snapshot(0)` 65 ms/约 26 MB 峰值；授权集合不变 |
| P0-3 | Release 全量 + 高常驻 RCU 验证 | P0 | **完成** | 全量 528/528、326,786 断言；10k 全驻留 p99 1.2 ms；100k 全驻留 7,981 ops/s、p99 2.57 ms、698 MB |
| P0-4 | 段模式批量 genesis | P0 | **完成（S1–S4）：100k 建场 0.82–0.98 s** | 每分片 `SharedJournal` + `GroupSegmentLog`；REST 读写/在线建流/重启发现；崩溃矩阵覆盖活动段残尾截断、完整坏 CRC fail-closed、拓扑不符拒绝。100k @1k/s p99 0.76–1.04 ms；@8k/s 7,986 ops/s、p99 3.14 ms、0 错误；913–914 句柄/142–172 MB |
| P1-1 | ACL 扁平化（单 owner 内联） | P1 | **完成** | 100k 峰值 232→211 MB；ACL/越权测试通过 |
| P1-2 | `presence` 小表 + 成员块 COW | P1 | **完成（含成员块共享）** | presence 100k 峰值 211→164 MB、setup 860→700 ms；`MemberBlock`（shared_ptr<const vector<Member>>）让未变会话跨快照共享同一不可变块、变更会话 COW 分离，去每次发布的 O(会话×成员) 深拷贝（约 6MB/100k）。生产唯一发布调用点 = `identity::Shard::publish()` 单写者，缓存无 data race；`[domain][identity]`/`[d0]` 覆盖共享地址、COW 分离、旧快照不回写、权限裁决一致 |
| P1-3 | `msg_tail_` 定容/LRU | P1 | **完成** | 单会话 512 条 + 跨会话 4096 LRU；淘汰即重建，读/撤回语义不变 |
| P1-4 | `committed_receipts_` 保留/驱逐 | P1 | **完成（TTL 窗口 + 墓碑识别）** | 全局 `max_receipt_entries`（4M）与每会话 `max_receipts_per_session`（≤4096）仍是突发背压；新增 `receipt_ttl_ms`（默认 1h）：命中/未命中都按窗口判过期，过期即回收进墓碑并返回 `409 idempotent-expired`，绝不静默重放成第二次执行；会话窗口满改为回收该会话最老回执（不再静默停止记录）。`GET /v1/receipts/status` 暴露规模/驱逐/过期命中；`[receipt-window]`/`[receipt-ttl]` + 既有 `[receipt-cap]`/`[durable-receipts]` 覆盖 |
| P1-5 | 审计发现的测试缺口 | P1 | **回执/批量/回放缺口完成；慢拍守卫已按同步化重做** | 回执回收→激活→重启、旧键重放/异载荷 409；批量 genesis chunk 注入失败后重试不重复写 session.created。takeover flaky 已定位：读面可能含最后一次同步后的本地追加，改为逐条核对三条已镜像用户消息（复制按 seq 幂等，排除重复/游标错配）。慢拍守卫改为**纯同步单拍函数**（`exec::beat_once` + `BeatStats`），协程只负责等待与调用；`[exec][beat]` 4 例 30 断言直接同步驱动，不再引入 io_context::poll/假时钟（上一批两版均死等，已回退并归档） |
| P2-1 | 身份事件流压缩 | P2 | **基线已量化（100k 重启 20.7 s）；检查点已存在但段模式禁用** | 检查点机制（`identity.snapshot` + 尾部重放）在共享模式每 4096 条启用，段/分组模式被 `persist_identity_snapshot` 显式关闭：`encode_identity_state` 只写 `canon_lock`、不带会话 ACL。打开它需要 ① 编码写完整会话+成员 ② 检查点分块（100k 会话 > 4 MiB 单记录上限）③ 已存在会话（CLI 种子）的成员合并语义。预期 20.7 s → 1–2 s（一次批量反序列化替代 200k+ 次 apply） |
| P2-2 | 旧实现/死路径清理 | P2 | **审计完成；不可信回包边界 + admission 假阶段已清** | billing 死赋值、process/clock/contract 旧注释已清。BYOM 回包 text+error 合计限额（堵住 error 无界攻击面）；BYOM 成功按服务器预留结算、自报 token 仅作统计（堵住自报 0 退预留的配额绕过）；tier 冷段由归档线驱动且失败显式上报（默认源无冷段为空操作）。**admission 删除 SocialGuard/SkillGrant 两个恒 true 阶段**（无策略、无载荷、不拒绝，只是让 trail 显示"已检查"）；Envelope 保留但在代码里写明它不判定。BYOM/remote、sandbox 外部后端维持零生产接线（不造空后端）；PromptBoard 轮级/open_sessions_batch 仍为域外缺口 |
| P2-3 | M 系列文档遗留收口 | P2 | **审计完成，主要项收口** | 文档状态与源码一致；docs/03 追加校正；归档 docs 保留历史 |
| P2-4 | 段模式句柄/stdio 长期方案 | P2 | 与 P0-4 合并 | 共享段或 ledger 方案；不做半迁移 |
| P1-6 | 跨节点写权栅栏 + 接管验收 | P1 | **备份侧 epoch + 主侧租约 + quorum 多数派 + 旧主写门 + handoff 代次已实施** | 复制 RPC 携 epoch、Receiver 持久最高 epoch、低 epoch 409 且不落盘；复制线锁存 fenced 后 session 写 503；handoff v2 载荷携源代次、目标拒绝低代次；**租约**：备份持久 `fence.lease`、只有当前代次能续窗、旧窗未过期时提升被 `lease-hold` 拒绝、主侧单调倒计时到点停写（`503 lease-expired`，抖动不停写）；**quorum**：`replica.promise` 抬升代次并作废旧租约、续租与承诺都只认多数派、多数派后仍需等满一个旧窗、任一 voter 报更高代次立即停写（§9.2）。`[replica][lease]` 5 例 + `[replica][quorum]` 2 例 + `[replica][fence]`/`[handoff]`/`[golden][replica]` 覆盖。多数派**提交**、自动选举、源侧持久 migrate.out、身份/ACL 复制仍缺 |
| P1-7 | 默认段模式身份/幂等持久化缺口 | P1 | **完成（身份 + legacy 幂等）** | 段/分组模式 principal/persona/会话/成员与已受理 Idempotency-Key 经 Identity 段重放；`[identity-persist]` 覆盖角色/会话/旧键重放。持久消息回执仍仅共享日志；检查点需补会话 ACL 后才启用 |
| P1-8 | 模式能力矩阵与共享日志 parity | P1 | **共享模式 route guard 完成；严格读面 lineage 待做** | fork/discard/lineage/migrate/handoff/director 非白名单已 412；tier/replica status/sync 已补 412；e2e `[route-guard]` 覆盖 |
| P2-5 | 文档/注释旧状态校正 | P2 | **主要项完成** | docs/06 旧述、5 处源码注释已校正；docs/03 追加状态校正；归档 docs 保留历史 |
| P2-6 | M2 开放面：OAuth/IdP、MCP 宿主/签名/沙箱、PG sink/冷段、身份同步 | P2 | M 系列审计 O-1..O-5/O-8 | 先定外部接入与安全边界；每项有产品读面/权限协议；公网前升 P1 |
| P2-7 | M3/VNext：集群水平扩展、市场、公网内容安全、VNext 存储/HA | P2 | M 系列审计 E-1..E-3/V-1..V-2 | 集群收益可量化；市场/公网安全有审核闭环；VNext 不替换实验切片除非有迁移协议 |
| P2-8 | BYOM/remote、PromptBoard 轮级、tier 冷段、sandbox 后端 | P2 | 源码审计 A/C | 接线生产路径或降级为 Experimental/删除，并同步模块门禁与文档承诺 |

## 3 · 排期

| 阶段 | 内容 | 预计 | 出口条件 |
|---|---|---|---|
| S1 ✅ | P0-1/P0-2 整合、P0-3 Release 验证、P0-4 设计定稿 | 完成 | 全量 528/528；100k setup 0.84 s；全驻留 p99 3.1 ms；段模式方案已定 |
| S2 ✅ | P0-4 S1 尾恢复、S2 `GroupSegmentLog` + Host/SessionRuntime 接线；P1-8 共享 route guard | 完成 | group Host e2e（批量/在线建流/重启）通过；全量 540/540 |
| S3 ✅ | P0-4 S3 Server 装配/拓扑/100k；P1-8 严格读面 lineage 待做 | 完成（P0-4） | group 模式可经 REST 读写、100k setup 0.82–0.94 s；模式能力矩阵可查 |
| S4 | P0-4 S4 崩溃矩阵完成；P1-7 完成（身份+legacy 幂等）；P1-6 写权栅栏/接管验收；P2-1 身份压缩；P2-6/P2-7/P2-8 开放面 | 按评估 | 正确性协议先于功能；公网项先过安全边界；无静默降级 |

## 4 · 子 agent 分工（当前）

- 注册表/ACL agent：`src/domain/*`、`src/api/*`、`bench/*`；**P0-1/P0-2 完成**
  （registry 1094→126 ms；ACL 临时快照移除）。
- 段模式 agent：**P0-4 方案 A 详细规划完成**（2026-12-10）；结论：123 s≈100k 次
  per-file fsync，WriterLane 跨 store 不摊薄；方案 A 复用 `SharedJournal`，每分片
  一个 journal + `GroupSegmentLog` 门面，S1/S2 已由主线实施。
- 文档/源码/测试审计 agent：只读产出 P2-3/P2-2/P1-5 清单（完成）。
- 能力 parity agent：共享模式 fork/discard/lineage/migrate/handoff/director 核实
  为已正确 412；补齐 tier/replica status/sync 412 与 `[route-guard]` e2e（完成）。
- 身份持久化 agent：只读产出 P1-7 现状与方案 B（完成）。
- 主线：`src/exec/*`、`src/session/*`、`src/logdb/*`、测试、文档与集成；负责
  Release 验证与提交。

## 5 · 风险与阻塞

- Release 构建/压测与子 agent 计时互斥：主线不在其运行期间占用 `win-release`。
- P0-4 若需要“离线跨 store 组提交”而无法保持各流确认语义，则不做；
  改为文档化“100k 走共享日志、段模式保持 6,144 句柄上限”。
- P1-4 涉及幂等语义：窗口一旦过期就必须**显式拒绝**（`409 idempotent-expired`），
  不能靠"表里没有就当新命令"——那是静默重复执行。墓碑是唯一能在不扫历史的前提下
  区分"过期键"与"全新键"的证据；墓碑被挤出后该键退回新命令语义，这是有界资源下的
  已知边界，不是静默降级（`tombstones_dropped` 在读面可见）。
- 身份事件流压缩需要写者/读者保留边界协议；在此之前依赖滚段/归档。

## 6 · 审计附录（待填）

- 文档 M 系列遗留：审计进行中。
- 源码旧实现/死路径：审计进行中。
- 测试缺口/不稳定项：**完成**。未发现 `[.]`/`[!mayfail]`/SKIP；时序依赖集中在
  51 处 `sleep_for`；基线多为 WARN 无阈值。E1/E2 的实现大多已存在（异步日志/
  ERROR 旁路、唯一 `event_to_json`、命令 TTL、配置映射、256 重放缓存），缺的是
  测试与静态门禁：日志溢出/ERROR 旁路、模块 logger、`event_to_json` 唯一调用点、
  命令 TTL/容量、配置单源、256 FIFO 淘汰。

### 6.1 最值得补的 5 个测试

| 序 | 缺口 | 建议形态 | 优先级 |
|---|---|---|---|
| 1 | 回执生命周期：4096 满 429、回收→激活→重启、旧键/异载荷、全局索引有界 | 共享日志 + `max_resident=1` + 调小上限注入 | P0 |
| 2 | 批量 genesis 边界/失败：32767/32768/32769、chunk N 注入失败、重启接管 | 注入 + 重启 e2e | P0 |
| 3 | `RcuKeySet` 迁移并发：同桶 insert/erase + 读者、反复迁移 | 压力 + TSan | P1 |
| 4 | 慢拍确定性守卫：并发进入数、假定时器/手动 advance | 插桩驱动 + 变异用例 | P1 |
| 5 | 段模式资源预算：配置边界表、句柄随常驻预算封顶 | 配置矩阵 + 1k/10k 计数；100k nightly | P1 |

已补（2026-12-10/11）：配置边界矩阵、RCU 并发擦写压力、`commit_bootstrap`
多流一次同步/阶段守卫/重开恢复、32769 会话跨 32768 块边界后第 2 块激活读写、
每会话回执上限（cap=2：新键 429、旧键同载荷仍 202 replayed）、
`GroupSegmentLog` 门面（拓扑/require_existing/尾截断/生命周期）、
分组 Host 批量 genesis/在线建流/重启发现、分组 REST 读写与能力 412、
共享 route-guard、Identity 段身份与 legacy 幂等重启重放、分组段残尾截断/
完整坏 CRC fail-closed/拓扑不符拒绝、回执回收→激活→重启旧键重放、
批量 genesis 注入失败后的幂等重试。仍缺：慢拍确定性守卫；takeover 在负载下
观察到一次消息计数多 1（已改为“接管后与观察前缀等值”，未定位来源）。

次优先：共享日志 × 周期快照重启、身份冷激活后权限可见性、E1 队列溢出/
ERROR 旁路。未定位风险：历史日志中一次 Catch2 “redirect is already active”
abort，测试代码未见自行重定向，需单独复跑归档。

审计已返回的结论追加到本节；M 系列文档与源码旧路径审计返回后继续补 §6.2/§6.3。

### 6.2 M 系列文档审计（完成）

- **命名口径**：不存在 M4。`docs/03` 的 M1/M2/M3 是里程碑，归档 `14-m2-engineering-plan.md`
  的 M2-0–M2-7 是工程批次，归档 `17-memory-persona-proposal.md` 的 M1/M2/M3 是
  记忆检索方案。本路线统一用 P 编号，不新增 M4 口径。
- **M1**：完成声明证据不足——20 人 24h 锚点漂移只有 30 拍用例；限流/耗尽/降级
  混沌演练无专门注入套件。
- **M2**：按 `docs/03` 窄口径已收口；按归档 M2-0–M2-7 口径，artifact 热重载、
  schedule 宿主排程、seam、ReflectionHost 仍是 Experimental、生产零消费者。
  开放面：身份同步、MCP 插件宿主/签名/沙箱、OAuth/真实 IdP、PG sink/深史/冷段、
  跨节点写权栅栏未完成；flatten/沙盒试演的库与测试已具备但 REST/产品面缺失。
- **M3**：商业/串门首片已落地；市场为零，集群水平扩展/移动端 WS 未验证，
  公网内容安全闭环未实现。
- **VNext**：目标架构；除共享日志/持久回执实验切片外均未实现。
- **已修正**：`docs/06` 的可激活上限 16384、回执“扫描全局表”、开头“不能认定根因”
  表述；`auth.hpp` 的“OAuth 随 M1”、`shard.hpp` 迁移旧述、`identity/shard.hpp`
  多片旧述、`server.hpp`“POST 未开放”、`budget.hpp`“网关未装配”已按源码更新；
  `docs/03` 追加“状态校正（2026-12-10）”。归档 `14/17` 保留历史，不再作为排期依据。
- **优先 5 项**：P0-4 段模式 100k；O-6/O-7 写权栅栏与接管验收（P1-6）；
  回执保留窗口（P1-4）；身份压缩/`msg_tail_`/成员 COW（P2-1/P1-3/P1-2）；
  验收证据补齐（P1-5）。

### 6.3 源码旧实现/死路径审计（完成，只读）

`src/` 无 TODO/FIXME/HACK/XXX；项目用 Pxx/Mx/§、“未接线/换型点”表达待办。
模块级三态门禁存在；`remote` 已补登记为 Dormant（gateway 暴露 attach_remote，
但无调用/Broker 未实例化）。`sandbox` 仍为 Wired：Gate 在工具执行路径生效，但
生产 `Backend` 为空、后端缺席 fail-closed；是否降级取决于 P2-8 的接线决定。

**A · 零生产引用/死路径（可删除或降级）**

- BYOM/remote：`attach_remote` 无调用、`Broker` 仅测试构造、无 `RouteKind::Remote` 生产者。
- tier 冷段：`mirror_cold_segments` 只在测试调用，生产 `run_once` 只调 `mirror`。
- sandbox 外部后端：`BackendRegistry`/`/v1/sandbox/backend` 可达，但无生产 `Backend`，
  外部工具永远 fail-closed。
- PromptBoard 轮级 `rounds`/`memory_pre_turn`：生产 `assemble` 只填 `recent`。
- `open_sessions_batch` 无生产入口（100k 能力目前只在 bench/测试）。
- `Scoring::score` 批量入口、`SessionRouter::unbind`、artifact hash 源、
  seam/schedule/artifact/reflection 四模块生产零引用。
- 旧 `oly` 入口只打印版本；admission 的 SocialGuard/SkillGrant 恒 passthrough **已删除**
  （2026-12-12：没有策略、没有载荷、不会拒绝任何命令的阶段只是安全剧场，
  explain 的 trail 却会显示"已检查"）。接入社交保护限/技能速率时新增阶段并同步矩阵。

**B · 仍在使用但新旧两套（不能直接删）**

- 默认段模式 vs 共享日志：两套存储/读面；共享模式拒绝迁移/交接/归档/复制，
  导演仅 pause/resume，严格读面缺 fork 父链拼接。
- 旧全局 `idem/cmds`（进程内 1h）vs 持久回执；默认仍走旧路径，重启丢失。
- **身份持久化只在共享模式**：段模式运行期建会话/角色重启不恢复，是默认部署
  最实质的数据/语义缺口（P1-7）。
- 同步 `on_tick` 与异步 `async_on_tick` 双实现；测试多覆盖同步路径。
- gateway `begin/take` fallback；process 流独立段存储；两套 archive 语义不同。

**C · 注释承认的临时点/兼容窗**

- 快照 v1 upcaster（保留，按 WARN/发布周期淘汰）；admission 假阶段已删除
  （SocialGuard/SkillGrant；Envelope 保留但明确不判定，越界在 apply 变 denial）；
  WS 坏帧已回 `{"op":"error","code":"bad_frame"}`（2026-12-10）；experimental 路由与契约不一致；
  熔断状态无进程事件；HTTP provider 能力全 Unavailable、无流式；
  receipt ready/beat 双调度与 writer coalesce 两套默认；
  process/迁移/POST 等旧注释；clock 无 HTTP 面；billing 一处死赋值；
  QuotaTree 未接生产准入；legacy 命令入队即占幂等位。

**最值得先做 5 项**：P1-7 默认段模式身份/幂等持久化；P1-8 模式能力矩阵与
共享日志 parity；P2-8 BYOM/remote、PromptBoard、tier 冷段、sandbox 的接线或
降级；P1-5 相关重启/能力测试；P2-2 先清死赋值与旧注释。

## 7 · 模式能力矩阵（2026-12-10，源码核实）

“不支持”必须在 API 返回显式 412/501，不能静默 404 或造出半可用状态。

| 能力 | 段模式（默认） | 共享日志（实验） | 备注 |
|---|---|---|---|
| 存储 | 每会话 `SegmentStore` + `FILE*` | 单文件 `session.wal` + 组帧 | 共享模式句柄不随会话数增长 |
| 建场 | 并行 `schedule_create_session`，逐会话 fsync（100k≈123s） | 批量 genesis，100k≈0.7s | P0-4 待把段模式批量化 |
| 持久回执 | 可选（默认关） | 强制开启 | 共享模式要求 `X-OLY-Durable-Receipt` |
| 身份持久化 | 节点级 Identity 段：事件重放（P1-7 已落地） | Identity 流 mutation + 检查点 | 段/分组均持久；持久幂等仍只共享模式 |
| 在线 `POST /v1/sessions` | 以路由实际实现为准 | 支持 | 共享模式经身份 mutation + writer 车道 |
| 跨分片迁移 `/migrate` | 支持 | 拒绝（412） | 共享模式无 WriterPin/恢复协议 |
| 跨节点 handoff | 支持（RPC 切片） | 拒绝（路由 412；create 拒绝配置） | 同上 |
| fork / lineage | 支持 | 拒绝 fork/discard/lineage（412） | 共享严格读面尚无父链拼接 |
| 导演面 | 完整（pause/resume/step/inject/rollback/recall） | 仅 pause/resume | 其余 412 |
| tier 归档 | 支持（FileSink） | 拒绝（create 拒绝 tier 配置；`GET /v1/tier/status` 412）；共享 journal 有独立 sealed-segment archive | 两套 archive 语义不同 |
| replica 主备 | 支持（env 开） | 拒绝（create 拒绝配置；`GET /v1/replica/status`、`POST /v1/replica/sync` 412） | 共享模式单节点 |
| 周期快照 | 支持 | 支持（已补快照+WAL 尾部恢复用例） | 重启恢复路径已验证 |
| 冷段/PG sink | 占位，生产未接 | 不适用 | P2-6/P2-8 |
| BYOM/remote | 零生产接线 | 零生产接线 | P2-8 |
| sandbox 外部后端 | 注册表为空，fail-closed | 同左 | P2-8 |

变更任一行前先补模式 × 能力测试与 API 错误语义；不得用“文档已写支持”替代路由/权限实现。

**分组段（`grouped_session_segments`，opt-in）**：存储 = `store_root/sessions/
shard-N/session.wal`，建场/读写按 §8；拒绝面与共享日志一致（migrate/handoff/
fork/discard/lineage/tier/replica/handoff/archive 显式 412，director 仅
pause/resume），但保留段模式的非回执消息读面与在线建流。身份持久化仍无
（P1-7）；`session_loops` 变更需离线重分布，拓扑不符启动即拒绝。

## 8 · P0-4 方案 A：每分片共享段（定稿 2026-12-10）

**目标**：段模式 100k 建场从“每会话一次 fsync”降为“每分片每组一次 fsync”，
同时保留每会话顺序、逐流确认语义与现有 `SegmentStore` 读面。不新造磁盘格式。

### 8.1 结构

- 复用 `SharedJournal` + `JournalDomain`：组帧/CRC、逐流 seq/hash 链、滚段、
  双槽 manifest、`commit_ready`“真实 sync 成功后才发布游标”均已具备。
- 新增薄门面 `logdb::GroupSegmentLog`（每分片一个）：`open/bind/bind_confirmed/
  contains/commit_bootstrap/streams/activate/seal/finish_drain/status`。它不是
  第二个 `StreamLog` 实现，`bind` 仍返回 `JournalDomain::BoundStream`。
- 新开关 `grouped_session_segments`（opt-in）。段/共享/group 三种布局禁止混用、
  禁止静默回退；group 根与旧段根隔离，不自动迁移。
- Phase 1 不开放 tier/replica/handoff/fork/discard；`migrate`/`handoff`/`fork`
  必须显式 412/409，不能静默 404。group 模式仍保留 principal/角色持久化缺口
  （P1-7），只从 `session.created` 重建会话域。

### 8.2 尾恢复状态机（S1 已实施）

`SharedJournal::Options::TailRecovery` 默认 `Reject`；仅 group 模式设
`TruncateIncompleteActiveGroup`。

| 条件 | 活动段 | 非活动段 |
|---|---|---|
| 剩余字节 < 最小组合法长度 | 截断到最后完整组 | fail-closed |
| 帧长前缀非法/超组上限/超剩余字节 | 截断到最后完整组 | fail-closed |
| 完整帧 CRC 错误、ordinal 断裂、逐流链断裂 | fail-closed | fail-closed |
| header 非法、读/seek/truncate/sync I/O 错误 | fail-closed | fail-closed |

- 只丢弃最后一个完整组之后的字节；**完整帧永不截断**（即使 CRC 错）：它可能
  已 sync 并对外确认，撕裂写也可能把文件扩到完整帧长。
- 截断后必须 `check_end → truncate_to → 真实 sync → check_end` 成功才允许
  `open` 返回；失败则本次打开失败，不发布任何前缀。
- 恢复阶段只累积完整组；`durable_seq`/`pin_cursor` 在 open 完成后才暴露。
- 不把“每组确认偏移”写入 manifest：每组多一次 fsync 会抵消批量收益，滞后
  watermark 也不能证明完整组未被确认。

### 8.3 分阶段

- **S1（完成）**：`shared_journal.{hpp,cpp}` 尾策略与 `contains`；测试覆盖
  活动段截断、超大长度前缀、完整坏 CRC 拒绝、密封段拒绝、截断 sync 失败、
  多流同组回退后重新提交与严格重开。
- **S2**：`group_segment_log.{hpp,cpp}` + `Shard::open_store`/`schedule_create_session`
  的 journal 分支、`SessionRuntime` journal guard 拆分（journal-bound 不再绑定
  `durable_message_receipts`）、`Host::open_sessions_batch` 单分片分桶提交、
  `Server` 装配与 API 读面。验收：单分片 group 模式读写/快照/回收激活/重启等价。
- **S3**：多分片分桶（每块每分片一次提交）、`recover_shared_sessions` 逐分片
  发现、topology（journal 数 = `session_loops`）校验、per-shard 状态面、
  100k 建场/重启。验收：同步次数有计数、100k setup 目标 <2 s、重启数据完整。
- **S4**：崩溃矩阵（残尾/header-only/跨组/部分分片失败）、周边能力拒绝、
  CLI `OLY_GROUPED_SESSION_SEGMENTS`、文档与运维收口。

### 8.4 durability 底线

1. 组 sync 成功返回后才置 writer slot `ok`/完成 ack；组内任一记录失败则所有流
   都不前进。
2. 同步失败即停写，不发布 cursor、不 ack；必须离线恢复。
3. 任一分片 journal 验证失败默认启动失败，不带着未验证分片服务。
4. 跨分片批量提交不是原子事务；接口不得宣称全有或全无，重试必须幂等
   （提交前 `contains` 跳过已持久 genesis）。
5. journal 批只允许 `Durable` tier；WriterLane 现有拒绝不放宽。

**不做**：旧段目录/共享日志自动迁移；`session_loops` 在线变更；完整坏 CRC
组截断；每组第二份确认 fsync；group 模式默认开启。方案 A 落地并经过 100k +
崩溃矩阵验收前，100k 仍推荐共享日志，段模式保持现有句柄上限。

## 9 · P1-6 跨节点写权栅栏（现状与方案，2026-12-11）

**现状**：replica 是单主推送 + 游标 ack，没有 epoch/term、租约或 fencing；
接管演练由测试手工翻转角色，kill -9 后没有自动选举，也没有“旧主恢复后必须
被拒”的证明。因此当前**不能**宣称“至多一个写者”，只能承诺备份落后一个
`replica_interval_ms`。

**实施状态（2026-12-12）**：已完成**备份侧栅栏 + 主侧租约 + 旧主本地写门 + handoff 代次传递**。

- 复制 RPC 在 append/cursor 前带 u64 epoch；`Receiver` 用 `<replica_root>/fence.epoch` 原子持久化最高 epoch（Windows `MoveFileEx` 替换 + 目录项持久化），低于它的调用返回 `replica:fenced` 且**在解码/建流之前**失败（旧主不落任何字节），重开仍拒。
- **租约（本批新增，§9.1）**：备份是唯一授予方，持久化 `fence.lease`（代次 + 截止时刻）；
  只有持有当前代次的主能续到窗口，每次续租都原子落盘。提升（`adopt_epoch`）时若旧租约
  仍未过期，直接返回 `replica:lease-hold`——不让"提升即接管"把两个节点同时变成写者。
- 主侧每轮按备份授予的窗口做**单调时钟倒计时**（注入时钟便于测试），窗口耗尽即
  `writes_blocked()`，API 对 `/v1/sessions/*` 写返回 `503 lease-expired`，读仍可用；
  短暂抖动（一次续租失败但未到期）不停写。`replica:fenced` 仍是终局锁存。
- `GET /v1/replica/status` 增加 `writes_blocked` / `block_reason` / `lease_remaining_ms`；
  `OLY_REPLICA_LEASE_MS`（默认 3000，0 = 关闭租约门）。

**当前保证**（可证伪的部分）：备份拒绝旧 epoch；旧主在复制线发现后被拒；旧主在租约窗口
耗尽后**本地**停写；提升必须等旧租约过期（重启不重置窗口）；handoff 目标拒绝低代次载荷。
**仍不承诺**：quorum/租约多数派、自动 failover、亚秒接管、脑裂零丢失；源侧持久 `migrate.out`
封口未做（源重启仍可写，只能靠租约窗口兜）；Receiver 只复制 session 流（registry/identity/
ACL/幂等不在副本内）。因此仍不能宣称"至多一个写者"，只能宣称"**任意时刻最多只有一个节点
持有未过期租约**，旧主最长可写一个 lease 窗口"。

**残余窗口的量化边界**：两节点部署下，脑裂可写窗口 = `lease_ms`（默认 3 s）+ 墙钟漂移。
提升节点在 `adopt_epoch` 被 `lease-hold` 拒绝时必须等剩余毫秒后重试；这条把"接管"
从"改个数字立刻生效"变成"有下界的状态转换"，接管时延因此 ≥ lease 窗口。真正亚秒接管
需要 quorum 租约（多数派时间戳），不在本切片。

1. 复制 append/cursor RPC 携带 `epoch`；备份持久记录已确认的最高 epoch，
   低 epoch 的 append 一律拒绝。主侧把 epoch 写入自身持久元数据，写前校验。
2. 接管 = 先取得新 epoch 的 quorum/租约，再提升备份；旧主恢复后以旧 epoch
   写入必须被拒（不依赖旧主自愿停机）。接管时间可测量但不承诺亚秒。
3. 验收：kill -9 主 → 提升备份 → 旧主重启写入被拒；已 ack 的 durable 前缀
   在新主可读且零丢失；未 ack 的尾允许丢失并显式报告。

**不承诺**：自动 failover、亚秒接管、脑裂下零丢失、跨地域强一致。上述边界
必须在 API/运维读面写明，不能用“主备”一词暗示强一致。

### 9.1 两节点租约（已实施，2026-12-12）

**为什么不是 quorum**：三节点 quorum 需要多数派时间戳与投票持久化，收益是亚秒接管；
在两节点部署里多数派恒为 2，等于"备份在就在"。所以先做**授时租约**：把"谁还能写"
从"对端是否发话"变成"我手里的窗口是否还没过期"。它不需要新进程、新线程，也不改磁盘格式。

**判据**：任意时刻至多一个节点持有未过期租约 ⇒ 至多一个节点接受写。成立条件是
`lease_ms > 2 × interval_ms + RPC 往返` 且两侧时钟单调。默认 3000 / 1000 满足。
它不解决墙钟回拨（`fence.lease` 存 unix ms，回拨只会让提升多等一个窗口，安全方向）。

| 状态 | 触发 | 结果 |
|---|---|---|
| 授予 | `renew_lease(epoch)` 且 epoch == 已持久代次 | 落盘 `{epoch, now+lease_ms}`，返回窗口 |
| 拒绝（旧代次） | epoch < 已持久代次 | `replica:fenced`，主侧终局锁存 |
| 拒绝（未持有） | epoch > 已持久代次 | `replica:epoch-not-owned`（提代只能经 `adopt_epoch`） |
| 拒绝提升 | `adopt_epoch(new)` 时旧租约未过期 | `replica:lease-hold` + 剩余毫秒，**不落盘** |
| 本地停写 | 窗口耗尽 / 从未取得 | `503 lease-pending` / `503 lease-expired` |
| 自动恢复 | 下一轮续租成功 | 无需重启即回到可写 |

**测试**（`[replica][lease]`，5 例 51 断言）：授予/拒绝三态、未过期提升被拒后过期放行、
租约跨重启仍挡提升、主侧 pending→可写→抖动不停写→过期停写→恢复、未配置窗口保持旧形态。
e2e `[golden][replica][fence]` 改为"旧 epoch 主**启动即**被拒"（装配期先续一次租约，
比等下一轮复制更早；旧主不该先进可写状态再被拦）。

**未做的两件事**：① 源侧持久 `migrate.out` 封口——源重启仍可写，只能靠租约窗口兜；
② 提升后的 API 侧"等旧租约过期"门——当前靠 `adopt_epoch` 的 `lease-hold` 拒绝启动，
运维必须重试；若改成一键提升，需要把剩余毫秒暴露给控制面。

### 9.2 quorum 多数派（已实施，2026-12-12）

**单 peer 租约的漏洞**：它只能证明"备份还活着"，不能证明"没有别人也认为自己是主"。
三节点里若旧主只与 C 通信、备份 B 与 C 构成多数派，单 peer 形态下旧主仍会整窗可写。

**协议（Raft RequestVote 的瘦身版）**

| 步骤 | 动作 |
|---|---|
| 承诺 | 新主向投票集发 `replica.promise(epoch)`；voter 若 epoch 更新则**持久抬升并作废旧租约**，返回 200 |
| 成立 | 承诺数（含自己）≥ ⌊(n+1)/2⌋+1 才算取得多数派 |
| 等待 | 取得多数派后仍要等满一个 `lease_ms`（`promotion-hold`）：活分区的旧主可能还在旧窗内写 |
| 续租 | 每轮向投票集续租，同样只认多数派；少数派的同意不算数 |
| 停写 | 任一 voter 回报 `replica:fenced` ⇒ **立即**锁存停写，不等窗口耗尽 |

**收益（精确）**：旧主在**能通信**的情况下从"等 TTL 自然过期"变成"下一轮续租即被
多数派拒绝"。活分区旧主仍只能靠 TTL 停写——这是理论下界，除非把写路径改成多数派提交
（那就不再是"本地日志 + 异步复制"，本切片不做）。

**不承诺**：多数派提交（写仍落本地再异步复制）、自动选举、亚秒接管、跨地域一致。
`quorum` 决定"谁能写"，**不决定"复制到几处"**——数据面仍是 `replica_peer_node` 单备。

**配置**：`ServerConfig::replica_voters`（node/host/port，**不含本节点**；空 = 单 peer
形态，多数派恒为 1）。读面 `GET /v1/replica/status` 增 `quorum_need`（0 = 未启用）。

**测试**（`[replica][quorum]`，2 例）：3 节点容错 1（一个 voter 缺席仍能承诺/续租）、
拿不到多数派即不可写、多数派承诺后的 promotion-hold 到期才可写、任一 voter 报更高代次
立即 fenced。

## 10 · P1-7 方案 B：节点级 Identity segment（定稿 2026-12-10）

**实施状态（2026-12-11）**：节点级 Identity 段已落地（`identity_dir`，默认
`store_root.parent/identity`）；身份 hook 两模式都注入，非共享模式在 `start()`
中、CLI 种子之后全量重放事件再发布权限快照。`idempotency.recorded` 作为
Identity mutation 持久化，启动时回填 legacy `idem` 表；`[identity-persist]`
覆盖 persona/会话/旧键重放。含 ACL 的检查点仍未做（当前全量重放），
202 的持久点仍是 writer lane 提交而非 fsync 回执。

**方案**：新增一条**节点级 Identity 段**（`identity::FactLog`），复用
`SegmentStore`/`StreamLog`/writer lane，不碰消息段格式、不做迁移/双写：

1. 一条流承载三类事实：身份 mutation、会话登记（`session.created` 已存在）、
   `idempotency.recorded`（key/command_id/epoch_ms）。
2. 段模式打开 `Identity` StreamRef 的 SegmentStore，身份 hook 两模式都注入；
   写失败不装配会话（返回 503/504），成功才对外可见。
3. **先全量重放事件**，不依赖旧 checkpoint；恢复顺序移到 CLI 种子之后、
   `freeze_identity()` 之前，使种子会话的 AddMember/SetRole 也能应用。
4. 后续再加检查点，但 checkpoint 必须包含完整会话 ACL；否则不启用。
5. 幂等：带 `Idempotency-Key` 的 legacy 请求在受理成功后写
   `idempotency.recorded`，启动灌入 `impl.idem`；容量/TTL 与现 4096 条/1h 对齐。
   写失败返回 503，不先回 202。

**验收**：段模式 e2e：建 persona→建会话→add_member→set_role→publish_card→
重启后 GET/权限判定一致；运行期会话首次访问按需激活；句柄不随会话数增长；
build 100k 仍只有 1 个 Identity `FILE*`。失败注入：writer lane 满、append 失败、
残段尾、4 MiB/事件上限。**残余**：fork 谱系不随重放恢复（显式 412 或后续补）；
202 的持久确认点是 writer lane 提交，不是 fsync 完成回执（与共享模式现状一致）。

## 11 · P1-4 持久回执窗口（已实施，2026-12-12）

**问题**：回执表原本"只增不减"，撞 `max_receipt_entries` 后所有新请求 429——
内存安全了，服务却停摆；而直接驱逐又会让旧键重放变成**第二次执行**（静默数据错误）。

**判据**：窗口内同一 `Idempotency-Key` 返回原 `command_id`（202 replayed）；窗口外
一律 `409 idempotent-expired`。窗口 = `receipt_ttl_ms`，从受理时刻起算。

**为什么要墓碑**：cid 是 `(sid, actor, action, key)` 的确定性摘要，驱逐后表里没有它，
"过期键"与"全新键"不可区分。墓碑只存 CommandId（16 B），是"曾存在"的唯一证据。
不做全历史扫描，是因为未命中是**正常首次请求**的路径，不能变成 O(N)。

| 情形 | 行为 |
|---|---|
| 窗口内命中，载荷一致 | 202 + 原 `command_id` + `replayed:true` |
| 窗口内命中，载荷不同 | 409 `idempotency_conflict`（既有语义） |
| 窗口外命中 | 回收该条 + 409 `idempotent-expired` |
| 未命中且墓碑命中 | 409 `idempotent-expired` |
| 未命中且墓碑未命中 | 正常受理 |
| 会话窗口满 | 回收该会话最老回执（不再静默停止记录） |
| TTL 内突发撞全局上限 | 429 `receipt_capacity`（可重试，优于把可确认回执逐出） |
| 墓碑被挤出（超 `max_tombstones`） | 该键退回"新命令"语义；`tombstones_dropped` 可见 |

**配置（两侧同源，env 覆盖）**

| 键 | 默认 | 环境变量 |
|---|---|---|
| `receipt_ttl_ms` | 3 600 000（1 h） | `OLY_RECEIPT_TTL_MS`（0 = 不回收） |
| `max_receipt_entries` | 4 000 000 | `OLY_MAX_RECEIPT_ENTRIES` |
| `max_receipts_per_session` | 4096 | `OLY_MAX_RECEIPTS_PER_SESSION` |
| `max_tombstones` | 262 144 | `OLY_MAX_TOMBSTONES`（0 = 不留墓碑） |

**运维读面**：`GET /v1/receipts/status`（平台 Owner）返回 committed / pending /
tombstones / evicted / tombstones_dropped / expired_hits 与四个上限；
`GET /v1/config` 的 `receipts` 段回显生效配置。

**测试**：`[receipt-window]`（会话窗口回收→重放 409、窗口内仍 replayed、读面计数）、
`[receipt-ttl]`（窗口内 replayed → 过期 409，且历史读面不受影响）、
既有 `[receipt-cap]`（TTL 内突发仍 429）与 `[durable-receipts]` 保持绿。

**已知边界**：窗口不落盘——重启后回执由事件流重建、`received_at_ms` 重置为重建时刻，
窗口因此**重新计时**（保守方向：更晚才过期）；墓碑不落盘，重启后不保留"过期识别"，
退回新命令语义。要跨重启保证 409 需持久墓碑索引（未做，等窗口语义稳定后再评估）。
