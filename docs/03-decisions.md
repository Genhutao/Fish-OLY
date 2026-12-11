# OLY 世界引擎 · 决策记录

**定位与优先级（2026-12-12）：本文保留现行实现的取舍与历史决策，不约束新架构。** 新架构以 [07 目标契约](07-vnext-architecture.md) 为优先依据，[08](08-development-roadmap.md) 为当前执行路线。历史决策可由说明依据、影响范围和验收条件的新决策替代；触发条件是重新评估的输入，不是自动执行或禁止讨论的命令。历史取证过程见 git 历史，本轮静态限制见 [06 §01.1](06-scale-architecture-audit.md#static-limits)。

状态口径：正文中的**已完成**、**暂缓**、**否决**等保留记录当时的范围与证据，不能据此推断当前所有模式已实现、目标架构已验收或形成生产 SLA。新决策只定义方向，必须另有源码、测试和验收证据才能改列已实现；数字是历史结果、估算或待验证门槛，均非 SLA。

| 类 | 项 | 状态 | 决策 |
|---|---|---|---|
| 架构 | D0 身份主表归属 | 已完成 | 单一权威表；分片持引用；冻结只禁直写，`shard_*` 通路豁免 |
| 架构 | D1 运行时建会话 | 已完成 | API 校验 → 分片 apply+publish → 回调装配 runtime |
| 架构 | D2 lineage fork | 已完成 | 谱系与会话插入同 loop 原子；父链只读继承、不复制事件 |
| 架构 | L1 会话迁移 | 已接显式迁移 | 同进程按路由改绑；跨节点交接搬运运行态，但不等同于有集群写权栅栏的故障接管 |
| 架构 | L3 身份多片 | 暂缓 | 与 D0 单一权威写权限冲突；仅当身份变更吞吐实测成为瓶颈再评估 |
| 产品 | U-B4-1 删除传播 | 已决策 | 不沿 supersedes 传播；删除作用于条目不作用于主题 |
| 产品 | U4 谓词词表 | 已完成 | 仅代码常量；canon 只能引用。U4 断言保证 canon 文本永不成为谓词键 |
| 产品 | P7 ERROR 同步旁路 | 已决策 | 保留同步（不变量违例必达）；仅 nightly 观测到热点才改异步 |
| 参数 | Values → Caps | 已决策 | 不自动合并；两个参数域分离以保住归因真实性 |
| 配置 | 未接线模块三态 | 已完成 | 机器门禁判 Wired / Dormant / Experimental，优于物理归档 |
| 触发 | B2 单在场租约 | 暂缓 | 折叠器建在 `virtual_tick` 轴，禁用 seq 轴 |
| 触发 | B2 结构索引二元组 | 已完成 | `by_(S,P)` 派生索引 + U3 别名常量规范化，别名/规范名逐位同果 |
| 触发 | B3 语料评测集 | 暂缓 | 24 / 48 题，编译期常量，分层，阈值先测后设 |
| 触发 | 向量检索 | 暂缓 | 仅当语义 bad case 实测显著差于词法路再启动 |
| 触发 | M2 乘法闸 | 暂缓 | 顺序即闸序，需真实 bad case 支撑 |
| 触发 | M3 分层存储 | 暂缓 | order-preserving 冷层，不改召回语义 |
| 触发 | P1 角色一致性 | 暂缓 | 纯投影记录到 trace，不阻断生成 |
| 触发 | P3 关系事件化 | 暂缓 | 先取证 relation 是否已有事件 |
| 触发 | U2 LLM 事实重启丢失 | 暂缓 | 先写红用例取证 |
| 触发 | U3 别名清单 | 已完成 | `kAliases` 编译期常量表；rebuild/查询共用规范化，禁止运行期猜测 |
| 触发 | C2 压缩缩水闸 | 观测已落地 | `board.compact.summary` 尾部带 before/after/facts 字段；真摘要接入后才升级为阻断闸 |
| 触发 | 运营下发通道 | 已完成（启动期 + 运行期） | `OLY_ENVELOPE_FILE` 注入 + 坏配置启动失败；运行期 `PUT /v1/configs/envelope`（owner-only，部分字段补丁），广播逐分片重钳制，`envelope.applied` 事实入进程流 |
| 触发 | 召回 explain 读面 | 已完成 | `GET /v1/sessions/{id}/memory/explain` 复用 `View::recall`，无第二套打分 |
| 保留 | SessionRouter | 重开待排期 | 装配期 bind + 只读路由面；rebind 仅显式运维调用，不等于启用 L1 |
| 保留 | P2 fan_mu / L7 上限 | 否决改造 | 订阅低频锁、安全上界，改造无收益 |
| 保留 | 快照 upcaster 链 | 否决改造 | 历史兼容必要冗余，淘汰窗口已补 |
| 纪律 | 事件类型命名 | 已统一 | 代码唯一权威，一律过去式 |
| 纪律 | 单进程 / 线程预算 | 已生效 | 线程装配期定容；只有不可信外部代码或硬资源钳制才引入进程边界 |

## 13 · 路线图与验收

原则：每个里程碑以可回放、可断言的场景验收，不以功能清单验收。黄金场景基于确定性重放 + 断言，常驻 CI。

### 1. 里程碑与退出标准

| 里程碑 | 范围 | 状态 | 退出标准 |
|---|---|---|---|
| M0 基座 | 执行内核、事件与存储、领域最小集、API 最小集、自治雏形 | 完成 | 重启不丢世界（快照 + 重放一致）；段哈希链全量校验通过；两角色脚本无人对话 30 轮；1k 会话冒烟 p99 < 50ms |
| M1 自治完整 | 阈值 / 冷却 / 沉默事件化、记忆管线、提示板、配置面、配额 v1、导演基础、撤回、网关完整 | 完成 | 20 人会话 24h 无人值守锚点漂移达标；世界 token 预算硬顶零突破；限流 / 耗尽 / 降级混沌演练通过；记忆重建完整保留人工审阅覆盖 |
| M2 工程批次 | R20–R31、A / B1 / C1–C3 / E1–E11 八批 | 完成 | 全量测试绿；门禁反向验证不漏报、零误报 |
| M2 开放 | 推演、身份同步、技能开放、开放 API、归档层、多节点 | 未完成，见 §22.2 | fork 可撤回且 flatten 校验通过；技能装配越权全 denial；外部开发者只读 API 接入演练成功；节点 kill -9 接管 < 1s 且零事件丢失 |
| M3 生态 | 市场、商业、串门、规模 | 未完成，见 §22.2 | 有付费世界与稳定创作者供给；集群线性扩展验证 |

### 2. CI 评测闸门

| 闸门 | 内容 |
|---|---|
| 黄金回放 | 30 轮无人对话、锚点漂移脚本、多人群像脚本；重放 + 断言，任何 PR 不得破坏 |
| 确定性 | 同版本同种子同输入 → 事件流逐字节一致（Gate A）；跨版本语义等价（Gate B：相同 durable 关键字段集 + 相同消息投影序列 + 相同终态，允许 shadow 差异） |
| 恢复矩阵 | kill -9 / 段截断 / PG 断连 / 磁盘满，逐项自动化演练 |
| 成本 | 每世界 token 硬顶断言；预算反馈闭环收敛性测试 |
| 记忆质量 | 召回命中率、矛盾率、污染率、上下文节省率四指标回归 |
| 契约 | spec ↔ 处理器一致性 + 黄金请求 / 响应样例 |

BYOM 客户端回包属外部不确定输入，必须作为事实落盘；`decision.recorded` 记 `backend` 与来源归因（`request_ref` / `remote` / `credential_id`，尾部追加字段），重放时绝不重新发起请求。来源归因缺失与五态缺失各自独立标记（`has_source_fields` / `has_outcome_fields`），旧事件不得被误读成内置的默认成功。

### 3. 风险与对策

| 风险 | 表现 | 对策 |
|---|---|---|
| 成本 | 多角色持续对话 token 膨胀 | 档位路由、批化归纳、配额硬顶、饱和度闭环 |
| 漂移 | 角色越演越偏 | 锚点槽地板、范例对白、黄金回放断言、`card.propose` 审批制 |
| 记忆污染 | 错误事实累积 | 去重 / 时效双闸、审阅覆盖层、删除级联、重放重建 |
| 跑偏 | 角色无视世界规则 | Canon 槽高优先、`canon_lock`、导演暂停 / 回滚、护栏 |
| 安全 | 越界内容与未成年人 | Output 槽护栏、内容分级、审核与举报闭环（公网前必须完备） |
| 冷启动 | 没有世界可逛 | 模板世界包、种子创作者运营 |
| 平台依赖 | 单一模型供应商风险 | LLMProvider 多适配器、档位自动切换 |

## 21 · 开发排期（已收口）

A / B1 / C1–C3 / E1–E11 与 D0 / D1 / D2 的完成状态保留为历史批次记录；§22 保存当时的未完项，不再决定当前排期，现行执行路线见 [08](08-development-roadmap.md)。

## 22 · 未完成规划（触发式）

本节保留历史上**已决策、未实现**的范围与触发依据，不是当前排期的排他清单。触发条件出现时，结合 [07](07-vnext-architecture.md) 与 [08](08-development-roadmap.md) 重新评估；可用带依据的新决策替代旧项，并保留替代关系。实施时先写可证伪用例，不因文档中的“已决策”推断已经实现。

审计裁决（历史批次）：确定性只守护「事实流权威 + 同版本可重放 + 单写者域」，不否决只读投影、外部输入事实化或运维热调。当时落地顺序为：只读读面/投影 → 外部输入事实化 → 迁移事实与路由投影；当前顺序由 §24 与 08 决定。

**本轮已落地（原触发项）**：C4 保留最新完整轮 + C2 缩水观测；U3 别名常量与 B2 结构查询规范化；`Store::publish` 派生缓存复用；召回 explain 读面与谱系 `memory_visible` 硬过滤；空根会话位点 0 fork 修复；`decision.recorded` 的 BYOM / 网关来源归因尾字段（`request_ref` / `remote` / `credential_id`）与 explain 读面；配置运维读面（`GET /v1/configs/envelope` 生效包络、`GET /v1/config/history` 谁在何时改了哪些键，有界 RCU、非真相源）；时间旅行 `GET /v1/sessions/{id}/state?at_seq=`（`recover_at` 与启动恢复共用同一 fold）；文档承诺的四个只读路由全部补齐（`GET /v1/me/sessions`、`/v1/personas/{id}/versions[/seq]`、`/v1/quotas/me`、`/v1/sessions/{id}/members`，均从身份快照/配额册派生）；三个身份写路由补齐（`PUT /v1/personas/{id}/card`、`POST /v1/sessions/{id}/members`、`PUT /v1/sessions/{id}/members/{pid}/role`，经身份分片异步生效，权限裁决沿用 domain::check）；进程流基础设施（`src/process` 模块 + `config.patched` 事实 + `GET /v1/process/events` owner-only 审计读面，append-only + 哈希链、跨重启可审计）；**L1 迁移前置：可交接状态显式化**（`MigratableState` 只装事件流与快照都不含的纯内存态，`export_migratable` 拒绝在途批、`import_migratable` 先全量校验后一次提交并重算 committed 镜像；`LaneQueue` 分道导出/导入；`ReflectionCursor` 提升到命名空间级；零丢失零重复证伪测试）。

**开放 API service token**（`Auth` 从 `token → principal` 扩为 `token → Credential{principal, kind, scopes}`；服务令牌 scope = `read` / `reply` / `admin`，逐层收紧不互相隐含；`POST /v1/auth/service-tokens` owner-only 签发、主体不得是平台 Owner、未知/空 scope 一律 400；服务令牌不能自我繁殖——新签发口与 M0 公开签发口都拒绝；迁移/恢复另需 `admin` scope；e2e 覆盖读写分离、提权拒绝与签发纪律。M0 公开签发缺口仍留档（随 OAuth 收口））。

**归档层装配**（`src/tier` 从"实现了没装配"变为生产路径：`FileSink` 是 PG sink 的换型实现——append-only 行式归档、游标从文件内容派生（不存第二份元数据）、尾部半行打开时截断、坏行打开失败；`TierService` 注册表 + 归档线（预算表 `archive=1`，只在启用时存在；不借会话 loop/api io/compute 池）；装配面默认 `<root>/tier`（`OLY_TIER_DIR` 可关/改），会话流在分片创建/恢复时登记、迁移摘除时注销，进程流装配期登记；**只镜像 `durable` 前缀**（`SegmentStore::durable_seq()` 在 sync 收口后推进，与 `committed` 区分），跨线程读面（`read_range`/`read_tail`/`index_batches`）走索引读写锁 + 游标原子投影；`GET /v1/tier/status` owner-only 读面；e2e 覆盖"消息/配置热调入档 + 重启零重发"）。

**主备段复制**（`src/replica`：`Shipper` 是传输 seam，真实现 = `rpc::Channel`，测试可注入"传输失败/游标超前"；发送侧每轮先要备份的 **durable 游标**再读源 durable 前缀，单轮单批（吞吐 = `batch_rows`/`interval_ms`），游标只由备份推进——三态可证伪：未收口 → 重发（幂等）、收口 → 零重发、失败 → 不推进且错误可见；收包侧幂等三态：整批已存在 → 直接成功、部分重叠 → 只追加尾部、中间缺口/链分叉 → 显式失败；`Receiver` 的游标查询**不建目录**（问一句不该多出一个空副本），重启后从段存储派生游标；`GET /v1/replica/status` + `POST /v1/replica/sync` owner-only；预算表 `replica=1`（启用时），收包 handler 跑 rpc 线程只做页缓存 append、收口由复制线 `sync_all` 推进——"回执 ≠ 持久"在这里是显式两段。反向验证：①不向备份要游标（本地推进）→ 未收口重发用例按预测红；②收包改用 `append` 重封链 → 分叉被静默接受，`REQUIRE_FALSE(split.has_value())` 红；③收包即刻 fsync（回执当持久）→ 持久游标用例红）。

**第二档收口（TLS / 多路复用 / 签发口）**：
- TLS 用 OpenSSL 3.x + Boost.Asio `ssl::stream`（vcpkg manifest 依赖），不用自研加密。
  `make_server_tls`/`make_client_tls` 装配期建	ctx 一次、所有连接共享；**verify_peer
  必须显式设置 `host_name_verification(server_name)`**——只设 verify_peer 不验主机名
  等于给中间人留门（反证：关掉回调 → 错主机名用例红）。`tls_ctx` 空 = 明文
  （loopback / sidecar 终结形态）；handshake 有独立超时，失败 = `rpc:node-down`。
- 多路复用：线格式 v2 帧加 `request_id`，`call_many()` 在一条连接流水线发 N 个请求、
  按 id 匹配应答；旧 v1 头仍可读。连接槽仍装配期定容，无新线程。
- 签发口收口：`ServerConfig::bootstrap_token` 非空时，`POST /v1/auth/tokens` 必须带
  引导令牌或平台 Owner 人类令牌；服务令牌仍不能换人类令牌。空 = M0 开发兼容。
- 公网暴露：非 loopback 绑定必须显式 `plaintext_allowed=true`，否则 start() 返回
  `api:plaintext-exposed`——"TLS 由 sidecar 终结"变成可执行纪律。
- 跨节点**会话迁移**（`src/session/handoff.hpp` + `POST /v1/sessions/{id}/handoff`）：
  完整垂直切片已闭环。交接单 **self-contained**：带事件流副本（含源侧 migrate.out 事实）
  + 可传输运行态（幂等集/两队列/反射游标/审阅/生命周期/时钟/时间点/感知分界）
  + 装配物身份表 + 完整指纹；目标侧用 `append_replicated` 验证而不重封链地重建 store，
  按身份表重建驱动（无法重建即拒）、指纹逐字核对后才落 in 事实。源侧 quiesce →
  begin_migration（out 事实 + 冻结）→ 封单 → 摘除；RPC `session.handoff` 送目标，
  双面确认（out/in 事实 digest 相同、目标 resident、历史零丢失、目标可继续写）。
  不是"重放恢复"冒充迁移——运行态队列/时钟/驱动都显式搬运/重建。

**串门（Visit）协议首片（M3 生态）**：`src/visit` 的 `VisitRegistry` 是独立 RCU 定容注册表
（容量装配期 `visit_capacity`，满即 `visit:table-full`）——**访客令牌从不进 Auth 表**，因此拿它
打任何普通 REST/WS 路由都是 401；这是权限面的根，不靠 scope 约定。`POST /v1/sessions/{id}/visits`
（owner + admin）授予令牌，`GET .../visits/scene` 用 `X-Visit-Token` 读**公开场景切片**：只含
canon + 最近 N 条消息（E2.2 可见表同源），不含成员表/角色/presence/内部事实/审计。`POST
.../visits/return` 提交 seen_seqs → 确定性回归摘要（去重+升序，访问顺序无关）+ 进程流
`visit.returned` 审计 + 令牌撤销（一次性）。`GET /v1/visits/status` owner-only 台账。
反证：去掉 resolve 的会话绑定 → 跨会话单测与 e2e 按预测红。

**商业面（订阅档位 ↔ quota.granted）**：`src/billing` 把档位目录（id/grant/period）翻译成
「平台 → 付费方 → 席位」的 `quota::QuotaTree`，父节点限额 = 子节点授予额之和 + 装配期
headroom——Σ 子 ≤ 父是构造不变量，不靠事后校验。订阅变更是两段式：持写锁 → 先落
`billing.subscription.changed` 到进程流 → 再换手原子快照；事实失败则内存不变，启动按
seq 从 **0** 重放（空流首条 seq=0），逐条核对 revision 连续性与整册 sha256 指纹，
坏事实 fail-fast。网关在 Ledger 预留之后再向 `quota::GrantMeter` 预留，任一处耗尽即拒
且全局预留立即退回；结算/释放两处同进同退，同步/异步/BYOM 三条路径共用同一结算口。
无订阅主体 Bypass——商业面不能凭空给陌生人加闸。读侧 RCU 无锁，计量走席位定容原子槽
（单次 CAS 撑起硬闸），不建线程。**计量窗口与既有 `quota::Ledger` 一样是进程内状态**：
重启重新从零开始，账期边界由外部计费系统通过订阅变更驱动；订阅事实与指纹才是持久真相源。

**开放 API 速率面 + 独立审计**（M2 开放 API 收口）：`RateLimiter` 用 GCRA 单原子 CAS
（tat = 理论到达时间，容忍 = (burst-1)×emission——写成 burst×emission 会多放一次），按令牌
指纹定容分桶（装配期 `OLY_API_RATE_SLOTS`，槽满 = `rate:table-full` 而非扩容）；`rate_per_s=0`
= 不限流（既有部署行为不变）。`ApiAudit` 定容环形 + 原子 `shared_ptr` 槽（RCU 家族，无新锁/
线程），每次请求一条：method/path（剥 query）/status/裁决/令牌指纹/主体，**不记凭据原文**。
`GET /v1/auth/audit` owner-only + admin scope。反证：关掉入口限流判定 → 429 断言按预测红。

**RPC 连接复用**（`TcpTransport` 每节点固定 N 个连接槽，`rpc_connections_per_node` 装配期定容；
优先复用已连接槽，全忙才有界等待，超时 = `rpc:pool-busy`——不随请求增长连接/线程；
出错即关 socket 并标槽断开，下一次 call 自动另连。**传输层不自动重试业务**：请求幂等性只有
业务层知道，偷偷重放会把"没收到回执"变成"执行了两次"；replica 段复制本就是幂等三态，按
Transport error 在下一轮自行重试。服务端 `max_requests_per_connection` 支持滚动重连。
`GET /v1/rpc/status` 把 connections_created/reuses 变成可证伪事实。反证：强制每次断连 →
复用断言红；陈旧槽不摘除 → 重连断言红；池不按配置定容 → pool-busy 断言红）。

**L1 迁移窗口协议**（`session.migrate.out` / `.in` 两条事实；`MigrationPlan` 带 `state_digest` 供两侧核对；`begin_migration` 导出+落事实+冻结源，冻结后 `enqueue` 返回 `Enqueue::Migrated`、`drain/on_tick` 不再执行；`finish_migration` 先全量校验 import、后落 in 事实，两侧 cutoff/digest 必须逐字相同；跨 store 实例接管测试 + 反向验证）。

**L1 装配层接线**（`SessionRouter` 接入 Host：`Host::create` 建表、引导期 bind 与 M0 取模同值故行为不变、路由优先查表回落取模；`Host::migrate_session` 是唯一 rebind 入口，跨 loop 异步两阶段 —— 源 loop 导出+落 out 事实+冻结+`drop_session` 摘除 runtime/store 后改绑，目标 loop `recover_session`+`finish_migration`；`loop_of`/`route_count` 只读读面；`tests/golden/test_session_migrate_host.cpp` 覆盖路由/归属/新落点受理/两条事实与反向验证）。

### 1. 触发式决策细则

| 项 | 触发条件 | 执行形态 | 验收 / 不做的后果 |
|---|---|---|---|
| B2 单在场租约 | 需要跨会话在场归因 | 折叠器建在 `virtual_tick` 轴；seq 是流内域，跨会话不可比 | 用 seq 轴会给出错误重叠，且用例难以证伪 |
| B3 记忆评测集 | 需要量化召回质量 | 24 事实 / 48 题，编译期常量；题型分 `structural` / `paraphrase`，阈值先测后设。现有 lexical 24 条 + silence，paraphrase 只记录 | 拍 0.90 / 0.75 会被近义改写拖垮，反成「引入向量的借口」 |
| B2 结构索引二元组（已落地） | U3 别名契约已落地 | `by_(S,P)` + `kAliases` 常量规范化；rebuild/entities_in/propose 共用，不加第四路 | 别名/规范名查询逐位同果；未知别名不臆测（36 断言） |
| 向量检索 | 语义 bad case 实测显著差于词法路 | 先补可证伪 bad case 与共用指标函数；优先级先看 B3 的 `structural` / `paraphrase` 差距。P36 测试集偏袒词法，不能单独作为依据 | 提前引入会破坏可重放与确定性 |
| M2 乘法闸 | 真实 bad case 显示加权求和误触发 | 保持闸序分离，不改入册集合 | 无数据支撑的改法破坏确定性基线 |
| M3 分层存储 | 内存压力实测 | order-preserving 冷层；不改召回语义与指纹 | 热层淘汰无保序保证会破坏可重放 |
| P1 角色一致性可测 | 卡片字段稳定 | 纯投影记录到 trace 的 `consistency` 段，不阻断生成 | 阻断生成会把「一致性」变成新的拒绝源 |
| P3 关系事件化 | 确认 `relation` 无事件 | 确有缺口才落 `relation.observed` 事实 | 盲目落盘重复已有事实源 |
| U2 LLM 事实持久化 | 红用例证实重启丢失 | LLM 抽取结果必须落事件流（`memory.extracted`），不进派生缓存；与 B3 题型同批验证 | 派生缓存重启即丢，且不可重放 |
| U3 别名清单（已落地） | 出现同实体异名 | `relation::kAliases` 编译期常量，精确匹配；禁止 LLM 运行期猜测 | 运行期猜测不可确定性重放；常量表可审计 |
| C2 压缩缩水闸（观测已落地） | C4 真摘要落地后升级为阻断闸 | `board.compact.summary` 尾部追加 before/after/facts_total/facts_kept/provider | 当前只告警不阻断；纯截断阶段设硬闸会误伤黄金用例 |
| 运营下发通道 | 出现真实运营形态 | 启动期 `OLY_ENVELOPE_FILE` 注入 + 运行期 `PUT /v1/configs/envelope` 均已接：校验先于换手（坏包络保持原状并报错）、广播逐分片重钳制既有会话、`envelope.applied` 入进程流、读面 `applied` 为唯一完成判据 | 提前接空入口等于造一个没人用的协议 |
| L3 身份多片 | 身份变更吞吐实测成为瓶颈且定位到单片写入 | 先按 principal 分区权威表，再 hash 路由；快照 = 各分区合并的只读投影，version 由单一序列分配 | D0 单一权威表与多片写权限冲突，不得先分片后改表 |

### 2. 路线图未完成范围

| 阶段 | 范围 | 未完成内容 | 已覆盖部分 |
|---|---|---|---|
| M2 开放 | 推演 | flatten 校验、沙盒试演 | fork / discard / lineage REST（D2）；`memory_visible` 已接入 REST 记忆列表硬过滤，召回内部 scope 仍待接 |
| M2 开放 | 身份同步 | `share.offered` / `share.accepted`、binding 通知 | `persona.card_changed` 事件与 `persona.updated` 投影已接；分享/绑定协议零实现 |
| M2 开放 | 技能开放 | 插件宿主（MCP 形态）、清单签名 | 技能目录 `StaticProvider` + `SkillCatalog` + ToolHost 接线已接（快照恒完整） |
| M2 开放 | 开放 API | 只读 + 显式回复网关（独立审计与速率面） | **scope 限定的服务令牌已接**：`read`/`reply`/`admin` 三层、owner-only 签发、不可自我繁殖、迁移/恢复需 admin；未完成：OAuth/密码外接（真实 IdP）。bootstrap_token 门槛已接：**按令牌限流 + 独立审计读面已接**：GCRA 单原子按令牌指纹定容分桶、定容审计环去敏、owner-only + admin 读面 |
| M2 开放 | 归档层 | 真实 PG sink、历史深查询、冷段对象存储 | **已装配**：`FileSink`（PG 同接口的换型实现）+ 归档线（预算表 archive）+ 会话/进程流登记 + `GET /v1/tier/status`；只镜像 durable 前缀、按流游标、重启零重发（e2e 证伪）。未完成：libpq 实例、按归档查询的深史 REST、冷段上传（接口在位、无生产者） |
| M2 开放 | 多节点 | TLS、多路复用、跨节点迁移 | `src/rpc` 三种 Transport 共用同一 Handler/Channel：Local（直调）、Loop（FIFO 参照）、**TcpTransport/TcpServer**（长度前缀帧 + 定长头、单帧 ≤8MiB、连接/读写超时、坏帧即刻断开；测试覆盖 1MiB 载荷、4 线程并发、节点不可达、坏帧后仍可用）。**已装配**：`src/replica` 主备数据面（`OLY_REPLICA_PEER` 发送 / `OLY_REPLICA_LISTEN` 收包，两角色独立）——发送侧只送 durable 前缀且不存本地游标（每轮向备份要游标，杜绝"两侧各按各的游标切片"的静默缺段）；收包侧 `logdb::append_replicated` **验证而不重封链**（seq 连续 / prev_hash 接上本地链头 / hash 与规范字节一致，任一不符整批拒绝）；备份落盘布局 = 段存储原样，接管 = 用 `replica_root` 当 `store_root` 起一次恢复（e2e 真实 TCP 走完"追平 → 主下线 → 备份目录接管，消息一条不少"）。跨节点会话交接已接，仍缺跨节点写权栅栏和可中断恢复的切换协议。TLS（OpenSSL + ssl::stream）与多路复用（v2 帧 request_id + call_many）已接；连接复用已接：每节点定容连接槽 +
陈旧检测/重连 + 传输层不重放业务 + `GET /v1/rpc/status`（反证三组覆盖）。`src/remote` BYOM 转发层已实现 |
| M3 生态 | 市场 | 技能 / 世界模板发布审核流、二创血缘 | — |
| M3 生态 | 商业 | 订阅档位 ↔ `quota.granted`、计费树对接 | **已接**：档位目录 → 计费树授予 → GrantMeter 第二道硬闸 → 进程流事实/启动重放 → owner-only REST 水位；计量随进程窗口重置（与既有 Ledger 同语义） |
| M3 生态 | 串门 | —（首片已落地，见下） | 访客令牌只进独立 VisitRegistry（不进 Auth → 无法打普通 API）；公开场景切片只投影 canon + 有界消息尾窗；回归摘要确定性；进程流 visit.granted/returned 审计 |
| M3 生态 | 规模 | 多节点水平扩展压测至集群目标、移动端 WS 调优 | 已有 1k 会话冒烟。规模压测历史故障缺少可复核现场；已确认的成本结构和候选改造见 [06-scale-architecture-audit.md](06-scale-architecture-audit.md)，目标及验收顺序见 [07-vnext-architecture.md](07-vnext-architecture.md) |

退出标准见 §13.1；公网前必须完成内容分级与审核举报闭环。

### 3. 接线前置与性能触发

| 项 | 触发条件 | 执行形态与边界 |
|---|---|---|
| `Store::publish` 派生缓存（已落地） | 已实现按内容键复用 bigram / 形状派生，未变条目不重算；完整结构共享仍待压测 | `derived_recomputations()` 计数；指纹序重建与「删库重建逐位一致」不变 |
| 缓冲池化 | `assemble_board` / `render_prompt` 实测占每拍 > 10% | 池化分配；无实测不做 |
| C4 轮级压缩（已落地） | 真模型摘要仍需 P3 批化接线 | 纯截断已按完整**后缀轮**保留最新内容，摘要尾部带缩水观测；真摘要接入后同一字段升级 |
| C3 KV cache 前缀稳定 | 接真实 LLM 后（FakeProvider 无 KV cache） | 摘要输入构造为对话真前缀；prompt 顺序契约固定，命名槽位 / 内容槽位分开 |
| S3 谓词约束开关 | B3 题型给出退化信号 | 谓词约束提案带开关，默认关；`as_of()` 算子同批验证；关时既有召回名次逐位不变 |
| 召回 explain 读面（已落地） | `GET /v1/sessions/{id}/memory/explain` 已提供 | 复用 `View::recall` 同一入参与 proposer，C1 的 `explain_command` 仍只解释命令 |
| 残窗 GC | 内存曲线证明需要 | 册增长率 = 消息数时回收不可达派生，不改事实流 |
| compaction 失败分类 | 自动化压缩接线 | `busy / cancelled / changed / summary / commit / persistence` 六类入 denial 观测 |
| 持久化缓存 fail-soft | 投影缓存接线 | 写失败只警告、下次自愈，不阻塞主路径 |
| toolResultPruner | 工具结果进消息流 | 压缩前先剪工具结果，可能无需摘要即可推进 |
| `snapshot_now()` / `ReflectionHost::run_pending()` | 生产接线 | 必须走 writer / 后台任务，禁止在 reactor 写盘或占会话 / 网关 loop |
| 执行器绑定 | 网关 executor 换型 | `any_io_executor`，resume 只 `post`，回调线程绝不内联 |
| 惰性 `Task<T>` | 真实压测数据 | 一次往返合并已把每 tick 两次分配降为一次；无数据不重写协程类型 |
| `when_all` 多角色并行 | 不做 | 同会话多角色 step 共享序号，并行打乱 `decision.recorded` 顺序；跨会话并行由分片 × loop 提供 |
| ERROR / `fan_mu` 观测 | nightly | 观测 ERROR 频率与订阅风暴；成为热点再改异步 / RCU，不预设结论 |
| 时间旅行 / 考古视图（已落地） | `GET /v1/sessions/{id}/state?at_seq=` | 复用 `recover_at` 的同一 fold（从创世折到 seq<=at_seq、忽略快照未来态、跳过 committed 锚校验）；三态 active/paused/frozen + 第四态 superseded，加值不破坏兼容 |

### 4. 迁移批次的前提（L1 已重开）

审计结论：`session.migrate.*` 事实 + cutoff + 路由投影可以在不复制事件、不破坏确定性的前提下实现；「确定性不允许迁移」不成立。L1 排入第三批，前提是：可交接状态（命令队列、`seen_`、pending facts、in-flight、reflection / review pending、`perceived_seq_`）显式化——**已落地**（`MigratableState` + `export_migratable` / `import_migratable`，见 §22）；`session.migrate` 事件名与载荷统一——**已落地**（`session.migrate.out` / `.in`，载荷 = cutoff_seq + loop + `state_digest`，两侧逐字相同才可断言"搬的是同一段历史"；`begin_migration` 落事实后冻结源、`finish_migration` 先 import 后落事实）；有「迁移窗口零丢失零重复」证伪测试——**已落地**（`tests/unit/test_migrate_state.cpp`：跨 store 实例接管、冻结后 `Enqueue::Migrated`、两条事实 seq/digest 核对、含反向验证）；预算表允许分片数受控变化——**待核**（`exec` 线程/分片预算表在装配期定容，迁移只改映射不改分片数）。`SessionRouter` 同批装配期 bind + 只读路由读面，rebind 仅显式运维调用——**已落地**（`Host::create` 建路由表、`create_session`/`recover_session` 引导期 bind 且与取模同值不改变行为；`Host::migrate_session` 是唯一 rebind 入口：源 loop 导出+落 out 事实+冻结+摘除 runtime/store 后改绑，目标 loop recover+import+落 in 事实；`loop_of`/`route_count` 只读读面走路由表原子快照，任意线程可查）。

**L1 迁移运维入口**（`GET /v1/sessions/{id}/route` 读面：`bound`/`resident`/`migrating` —— 迁移异步，这是唯一完成判据；`POST /v1/sessions/{id}/migrate` owner-only，202 只表示"已排入"，不伪造结果；跨分片搬会话影响他人 loop 负载，故不开放给普通成员；失败只在日志与"out 有 in 无"的事实对比里可见）。

**L1 收尾（读面与失败路径）**：
- **驻留读面去竞争**：`sessions_` 是 loop 独占容器，API 层跨线程读它（哪怕是 `!= nullptr`）是 data race。新增 `exec::RcuKeySet`（COW + 原子快照，多写者 CAS），`Shard` 在创建/恢复/摘除时维护、`Host::resident()` 经同一条路由查询。`Shard::session()` 收窄为"仅 loop 线程或池已停"。
- **迁移窗口精确化**：`migrating` 由协议自己置位/清除（RAII mark 覆盖全部失败路径），不再用 `bound && !resident` 推导——搬迁失败后窗口已关，那是"该 recover"而非"请重试"。受理前置据此区分 `409 session_migrating`（可重试）与 `404 not resident`。
- **运维恢复入口**：`POST /v1/sessions/{id}/recover`（owner-only，202 只受理）。迁移失败、或未来懒加载，都把只在磁盘的会话拉回运行态；已驻留 409、窗口未关 409、不存在 404。
- **预算核算**：迁移只改"会话落在哪个 loop"，不改分片数、不改线程数（线程数 = 分片数，装配期定容）。用例显式断言 `shard_count`/`pool.size()` 迁移前后不变。

**L1 迁移装配物搬运**（`MigratableState` 增加 `drivers` / `pre_step`：驱动是策略对象、不绑会话 loop，但它是"谁会主动开口"的唯一来源——不搬则目标侧会话静默活着（事件流完好、队列也在，只是没人说话）；导入走 `mount_driver` 而非整表赋值，保证驱动态按 persona 回灌（否则等于"满血重启"）；指纹纳入驱动身份表使"驱动没搬"可断言；`migrate_session` 源 loop 先 `quiesce` 排空本会话——运维"恰好赶上一拍在途"不应成为迁移失败的理由）。多节点复制属 M2 开放域，与迁移可并行但不互为前置（复制数据面已落地：接管判据是"已镜像前缀零丢失"，未镜像尾段的 RPO = 一个复制周期；跨节点**会话迁移**仍待做，它要的是"搬运行态"而不是"同步段副本"）。

**R4 运行期包络下发（运营通道收口）**：
- 包络从"启动期常量 + 每个 runtime 一份拷贝"改为 **`Server` 原子快照**（`EnvelopeState{revision, env}` 一体快照，内容与代数不撕裂）；`envelope()` 读侧无锁，写侧仅 `publish_envelope` 一处 CAS。
- `PUT /v1/configs/envelope`（owner-only，202 只受理）：**部分字段补丁**（只出现的那几个字段生效，其余保持）、未知字段 400、空补丁 400；校验走 `config::validate_envelope`（**校验先于换手**，坏包络保持原状并报错，不钳制到能接受）。
- **既有会话立即重钳制**：`SessionRuntime::rebind_envelope` 对 `session_values_` 重新 clamp + finalize。只对新会话生效等于把世界劈成两套边界，而读面显示"已下发"——这是最坏的一种静默失效；用例专门覆盖这一点（收窄后 `max_decisions` 4→2、内容寻址 id 变化、再放宽不把会话旋钮偷换成包络值）。
- `Shard::apply_envelope` 同时换分片包络（此后创建/恢复的会话即用新边界），`Host::apply_envelope` 逐分片投递、全部分片完成后回调。
- **完成判据是代数而非计数**：`envelope_applied_revision` 存放"已全量应用到的代数"，读面 `applied = (applied_revision >= revision)`。用单个原子避免"revision 已换、applied 还是上一代满值"的撕裂。
- 审计：`envelope.applied` 进进程流（revision + actor + 字段名 + 内容指纹，不记值）。与 `config.patched` **分成两种事实**——"谁动了旋钮"与"谁改了平台承诺"审计价值不同，混成一种会让审计面无法区分。
- 反向验证：去掉 `rebind_envelope` 的重算 → 3 处断言按预测红（既有会话仍是 4/6，正是"只对新会话生效"）。

### 5. 共享日志实验收尾（历史批次）

共享 WAL 已具备单节点共享提交、严格读面、在线建流、身份检查点、自治装配与滚段/容量上限；默认路径仍是段存储，共享 WAL 需新数据根显式启用。容量水位与告警已落地：owner-only `GET /v1/shared-journal/status` 暴露活动段、段数、总字节与上限，跨 80% / 95% 阈值各告警一次；容量耗尽 e2e 已覆盖写满停写、已确认历史保留与调大段数重启后续写。以下保留当时的收尾候选与验收，不要求先逐项完成才能推进新架构；当前取舍与发布顺序见 §24 及 [08](08-development-roadmap.md)。

| 项 | 当前边界 | 收尾形态 | 验收 |
|---|---|---|---|
| 保留与归档 | 启动归档已落地：逐字节副本 + `session.wal.archive` CRC 目录，`retain_live_segments` 保留最近封闭段，下次启动清理 live 副本；后台归档/对象存储/压缩/加密未做 | 后台归档线程、对象存储与按时间/字节保留；归档目录同卷不释放物理磁盘，需外部清理或独立介质 | 归档后重启可读；删除不早于归档确认；容量释放可观测 |
| 故障矩阵 | 已测小段容量滚段、容量耗尽、缺段、manifest 双槽损坏、中断滚段头、归档缺失段 | 多段长跑、跨段重启、撕裂 manifest、同步失败注入、POSIX 位置读分支 | 每项可证伪；坏尾/缺段拒绝打开，不自动截断 |
| 失败语义 | 写/同步失败后会话停写待离线恢复；在途批不发布；API pending 回执可能滞留到重启 | 健康读面/明确 503 或回执失败态；容量耗尽与 I/O 失败可区分 | 客户端不会无限 pending；运维能定位到会话与段 |
| 功能边界 | fork/migrate/archive/copy 与 pause/resume 外的导演操作显式 412，契约测试已覆盖；创建后成员变更不随重启恢复；无持久 inbox/在线迁移/跨节点接管 | 要么补齐，要么固化为契约并在 API 读面返回明确错误 | 不支持的操作不落到段存储；契约测试覆盖 |
| 生产化切换 | 默认段存储；共享 WAL 新根显式启用；禁止双写 | 默认路径切换评估；离线转换 + 单写权切换 + 回切；多进程/多节点同写不支持 | 切换前后逐流语义比较；回切尊重已确认新事实；无双写 |

#### 5.1 段归档格式与保留协议

**范围。** 只处理已封闭（非活动）的共享 WAL 段；活动段永不归档。归档目录由 `OLY_SHARED_JOURNAL_ARCHIVE_ROOT` 显式指定，空 = 不归档；目录必须位于 live 目录之外。归档是本地目录中的逐字节副本，不是压缩/加密/对象存储；归档目录与 live 目录同卷时只释放 live 段额度，不释放物理磁盘，运维需把归档目录放到独立介质或外部清理。

**目录与文件。**
- live：`<store_root>/session.wal`、`session.wal.NNNNNN`、`session.wal.manifest`。
- archive：`<archive_root>/session.wal.NNNNNN`（与 live 段逐字节相同）、`<archive_root>/session.wal.archive`（追加式目录）。
- 临时副本：`<archive_root>/session.wal.NNNNNN.tmp`；打开时不信任无目录记录的临时/孤儿文件，重做对应段时清理临时文件与未目录化的归档目标。

**目录记录（32 字节，追加式，小端）。**

| 偏移 | 字段 | 说明 |
|---|---|---|
| 0 | `magic[8]` | `OLYJARC\0` |
| 8 | `version u32` | 1 |
| 12 | `ordinal u32` | 段号，从 0 连续 |
| 16 | `bytes u64` | 归档文件字节数 |
| 24 | `file_crc32c u32` | 整个归档文件的 CRC32C |
| 28 | `record_crc32c u32` | 前 28 字节的 CRC32C |

目录只追加，每条记录在归档文件与目录均真实同步后才写。打开时逐条读 32 字节；最后一条不完整或 CRC 不符视为撕裂尾并停止，之后的记录不再接受。记录必须从段 0 开始连续、无重复、无空洞；否则 `logdb:corrupt`。

**归档与删除顺序。**
1. 复制 live 段到临时文件；复制过程中计算 CRC。
2. 临时文件真实同步；改名为最终归档文件；POSIX 同步归档目录。
3. 追加目录记录并真实同步目录文件。
4. 下一次打开在任何 live 句柄建立前，才删除已确认的 live 副本；本次打开只复制并确认目录。这样 Windows 上已打开的句柄不会阻止删除，崩溃后也可重试。
5. 运行期只在启动打开阶段执行归档；活动段与仍被保留的最近封闭段不参与。

**崩溃矩阵。**
- 复制中/临时文件残留：无目录记录，live 仍在；下次打开忽略并清理临时文件。
- 归档文件完成、目录未写：无目录记录，live 仍在；归档文件视为孤儿，可清理后重做。
- 目录已写、live 未删：归档为权威；打开校验归档后使用归档，再删除 live（失败只告警，下次重试）。
- live 已删、目录存在：只从归档打开；缺失、字节数或 CRC 不符一律拒绝打开，不回退到“看起来完整”的残段。
- 目录撕裂尾：忽略尾记录；对应 live 段必须仍在，否则拒绝打开。

**保留策略。**
- `OLY_SHARED_JOURNAL_RETAIN_SEGMENTS`（默认 2）表示除活动段外保留的最近封闭 live 段数；启动归档阶段从最老的封闭段开始归档，直到封闭 live 段数 ≤ 该值。启用归档时该值必须小于 `max_segments`。
- `max_segments` 只约束 live 段数（活动段 + 保留的封闭段），不再约束已归档段号；活动段号可以大于 `max_segments`。
- 归档后 live 字节数下降、归档字节数上升；容量上界仍为 `max_file_bytes × max_segments`（只计 live），归档字节单独报告。归档目录同卷时总磁盘占用不下降。

**打开与读面。**
- 目录记录给出归档前缀 `0..A-1`；live 段必须从 `0` 或 `A` 连续到最高段 `H`（前者是归档确认后尚未清理的 live 副本），不得空洞或重叠；活动段必须是 live。manifest 仍指向 `H`，或 `H-1` 的中断滚段按既有规则修复。
- 归档段与 live 段同样逐组校验 CRC、组序号和逐流链；统一段表按段号索引，`Record.segment` 不变，`read_range`/`read_tail` 对归档段透明。归档段不写入，活动段仍为唯一写者；删除 live 只发生在启动阶段且归档已确认，不在读路径上删除。
- `GET /v1/shared-journal/status` 增加 `live_segments`、`archived_segments`、`live_bytes`、`archived_bytes`、`archive_root`、`retain_live_segments`。

**分期（历史批次）。** 本批实现启动归档、目录、删除与读面透明；后台归档线程、对象存储、压缩/加密、按时间/字节保留、跨节点归档当时不在本批。§22.1 保留触发依据，当前实施取舍遵循 §24、07 与 08。

## 24 · 后续发布顺序与架构转向（2026-12-12，新决策，未实现）

后续发布遵循 [07 §9 的目标契约与发布门槛](07-vnext-architecture.md#9-验证容量与发布顺序)，具体工作与状态以 [08 当前执行路线](08-development-roadmap.md) 为准。§22 的历史触发项、共享 WAL 收尾表和旧实验的完成先后不再约束发布；07 中保留的共享切片说明仍是历史实验边界，不是新系统的实施前置。

| 新决策 | 依据与范围 | 状态／验证要求 |
|---|---|---|
| 暂停自研 quorum 扩张 | 已有 epoch／租约／多数派切片不等于多数派提交、自动选举或完整故障接管证明；先明确所选生产存储的确认、晋升和写权栅栏 | 新决策，未实现目标 HA；保留实验供取证，不据此宣称接管 SLA |
| PostgreSQL 为待验证的生产基准 | 用成熟事务与复制建立事实、收据、权限、账本和任务的原子边界；按 07 的确认前缀、预算和故障矩阵实测 | 新决策，PG 生产链路、容量与 HA 尚未实现或验收；选为基准不代表已迁移，也不保证性能领先 |
| 不要求三模式 parity | 段／共享／group 的布局与功能缺口是旧实现差异；新系统验收客户端行为、授权与持久语义，不要求逐一补齐每种实验模式 | 新决策，未实施兼容或迁移；保留明确的拒绝语义，实际切换须另有版本、转换、单写权和回切验收 |

按 07 §9 建立消息提交／回执／确认前缀与补发切片，再推进冷热执行及预算／WS 与授权、自治记忆账本的功能矩阵、最后验证存储 failover／分区搬移／Cell 扩展；具体切片可以由 08 带依据调整。每项先定义可证伪验收，完成后单独记录证据。历史的“kill -9 接管 <1s 且零丢失”等数字不能直接变成新架构承诺。

## 状态校正（2026-12-10）

历史正文保留当时决策；以下是 2026-12-10 校正时的源码记录，不是本轮重新验收的生产保证。身份、回执及恢复边界以 [06 静态限制表](06-scale-architecture-audit.md#static-limits) 补充限定，后续发布以 §24、07／08 为准：

- **会话迁移**：同进程跨分片迁移与 handoff 切片已闭环（`session::Host`、
  `handoff.hpp`、REST `/handoff`）；跨节点写权栅栏/可中断切换仍未完成，
  “kill -9 接管 <1s 且零丢失”尚无计时用例，且 `04-engineering.md` 明确异步
  复制不承诺亚秒。见 `08-development-roadmap.md` P1-6。
- **身份**：当前单片执行器；按 `principal_id` hash 的多片路由未实现。
- **鉴权**：服务令牌/scope/GCRA/审计已落地；OAuth/真实 IdP 未实现。
- **在线建会话**：共享日志形态已开放 `POST /v1/sessions`（身份 mutation +
  genesis 经 writer 车道真实同步）；段模式仍走引导装配。
- **M 系列口径**：`docs/03` 的 M1/M2/M3 是里程碑；归档 `14` 的 M2-0–M2-7
  是工程批次；归档 `17` 的 M1/M2/M3 是记忆检索方案。全仓无 M4；排期统一用
  `08` 的 P 编号，见其 §6.2。
- **已过时的触发项**：记忆“残窗 GC”已由容量治理默认启用（`memory.cpp` +
  `OLY_MEMORY_MAX_ENTRIES` 默认 20 万），不再列为未做。
