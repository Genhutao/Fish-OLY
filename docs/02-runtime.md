# OLY 世界引擎 · 运行时子系统

自治、网关、配置、配额、API、导演、技能与自带模型。

**定位与优先级（2026-12-12）：本文记录现行实现及其接口行为，不约束新架构。** 新系统以 [07 目标架构契约](07-vnext-architecture.md) 为优先依据，[08](08-development-roadmap.md) 为当前执行路线；现有对象、线程、存储模式和历史决策不构成新设计的前置条件。文中状态与数字均非生产 SLA，也不能据此推断目标已经实现。现行总览见 [01](01-architecture.md)，历史决策见 [03](03-decisions.md)。

**本轮静态核实，未运行复现。** 回执生命周期、身份可见与持久的间隙、快照恢复读放大、group 拓扑、慢 writer 预算以及驱逐后的自治边界，统一见 [06 §01.1 限制表](06-scale-architecture-audit.md#static-limits)；下文实现描述须连同该表理解。

## 06 · 自治引擎

### 1. 感知与估分

确定性纯数值内核：注意力评分 `attention` 由 mention / topic / novelty / urgency / relation 等信号定点融合（Q16.16），阈值校准 + 硬冷却；种子 = `hash(stream_id, tick)`，同一拍重演得同一序列。沉默经 `collect_silences` 显式接收生效阈值后采样入流——**沉默也是行动**。

### 2. 决策协议

一次 Deliberation = 感知 → 估分 → 提示板装配 → 网关调用 → 工具循环 → speak / silence。提示板按槽位与 token 预算装配（Identity / Output 地板锁定，降级序 Memory → Recent → Skills），产出 `board_manifest` 记录各槽位实际 token。`decision.recorded` 与发言逐位同源，是 explain 的唯一原料。

### 3. 反思管线

背景车道滞后容忍：事实抽取与关系更新由会话反思驱动（确定性抽取已并入运行时）；独立的 LLM 批化 `reflection` 模块当前零生产消费者，保留为换型点而不造空接口。

### 4. 可观测性

每次决策可经 `GET /v1/sessions/{id}/explain` 展开：attention 分数与阈值 / 特征表 / 生效配置 ContentId / 卡片版本 / 引用记忆及其 seq / board_manifest / 模型 tier / token / 成本 / 因果链。发言与被记沉默共用同一份归因原料。

## 07 · 模型网关

### 1. 域结构

`LLMProvider` 适配器接口 + 确定性 `FakeProvider`（开发与黄金回放）。网关跑在独立 loop 池，调用线程与等待分离；异步通道 `submit/pump` 以 `awaitable` 暴露。BYOM 的 HTTP 适配器以非阻塞形式接入，见 §15。

### 2. 优先级与削减

P0 交互 / P1 重要背景 / P2 常规背景 / P3 低优。提交侧按优先级车道有界；过载自底削减（P3→P2），P0 永不丢。deadline 超时回收预留。

### 3. 预留-结算

submit 预估预留 → 响应多退少补 → 取消 / deadline 释放。配额与网关同域裁决，避免跨 loop 记账竞争。

### 4. 饱和度闭环

τ_speak 随 `max(网关队列水位, 配额水位)` 上调：预算将尽时角色群体性「今日话少」，而非报错。沉默采集与决策共用上调后的 τ。

### 5. 熔断与降档

滑窗失败率触发开断，冷却期满半开单件探测恢复；按错误分桶（auth/rate/timeout/other）决定重试与切路。配置经 `PATCH /v1/config` 的 gateway 段热调，COW + CAS 换手；`source` 字段区分手动 PATCH 与配置派生。

### 6. 成本台账

按 tier / 世界 / 角色聚合计数与 token，供配额与 explain 使用。

## 08 · 配置面

### 1. 形态

配置即内容：`config::Values` 规范编码 → ContentId，同 id 同行为。分层合并 platform → world → session → persona，下层覆盖上层。平台包络承诺写入越界拒绝 + 合并端防御钳制，Identity / Output 槽位地板锁死，预算和超 1 等比缩回。

### 2. 自调分类

人格类仅创建者；操作类创建者或 `tune_self` 授权；world 层 `canon_lock` 时下层覆盖整体失效。`config.set` 入会话流，下一拍生效，恢复时按序回放还原。

### 3. 与参数域的边界

`config::Values`（行为语义）与 `gateway::CompiledConfig`（资源上限）是**两个参数域，不自动合并**——合并会让配额与熔断归因把行为变更误记为资源变更。需要时由装配方显式转换并标记来源。

## 09 · 配额与限流

### 1. 资源总账

两层桶：突发 token-bucket + 体量固定窗；主体 / 世界双维，`min` 裁决，主体失败原子回滚。配额树对偶于权限树：子节点分配之和 ≤ 父节点。

### 2. 执行点与耗尽语义

网关提交与会话准入是两处硬墙。P0 交互硬失败；P2 / P3 拒绝走降级阶梯。`GET /v1/quota` 暴露只读水位（levels）与降级原因；准入只读水位，绝不 reserve——预留只在网关唯一写侧。

### 3. 记账

预留-结算-释放全程可解释；成本按 tier / 世界 / 角色聚合，`source` 归因键区分配置来源。未配置 `OLY_QUOTA_*` 时配额模块不实例化（默认旁路）。

## 10 · API 契约

### 1. 总则

HTTP REST + WebSocket。Bearer 鉴权（人类令牌 / scope 限定的服务令牌；服务令牌读方法要
`read`、写会话内容要 `reply`、平台运维动作要 `admin`，缺则 403 `insufficient_scope`）；写操作返回 `202 {command_id}`，事件确认经 WS 或 `GET /v1/commands/{command_id}` 轮询。默认路径的 `202` 不证明落盘，默认幂等键属于进程内保留窗口。错误包含 code / message / retryable。

**单节点持久消息回执（实验，默认关闭）**：以 `OLY_DURABLE_MESSAGE_RECEIPTS=1` 启用，向 `POST /v1/sessions/{id}/messages` 发送 `X-OLY-Durable-Receipt: 1` 和非空 `Idempotency-Key`。先鉴权，再按会话、调用主体和消息动作解释键。成功消息的规范请求摘要与消息事实在同一记录；同一键与载荷重试不再追加；在途与已确认的键改载荷则冲突。`202` 仍然只表示易失受理，重启前未形成可恢复事实的命令可能需要用同键重试。只有经真实同步和回执索引确认的成功终态才是持久回执。查询持久回执还要匹配发起主体与当前会话权限。

新请求返回 `202` 和 `state: "pending"`。用原键重试可得到原 `command_id`；只有成功确认才会出现 `state: "committed"`、`durable: true` 和原消息 `seq`。同键异载荷返回 `409 idempotency_conflict`，显式请求但服务端未启用返回 `412 durable_receipts_disabled`，不会降级成默认写入。未授权或找不到的回执查询返回 `unknown`，不披露回执是否存在。

启用回执模式后，入箱和上一批确认会唤醒会话属主执行器；每轮有处理预算。writer 满时保留本批，容量归还后才唤醒停驻的会话，不在执行器上等待或自旋。heartbeat 仍负责自治、快照和遗漏唤醒的兜底。`OLY_RECEIPT_DISPATCH=beat` 可切回按拍调度用于对照，不改变回执语义；复现见 [工程验收 §18.7](04-engineering.md#7-复现单节点持久回执探针)。运行时的 `StreamLog` 与严格 REST/WS 使用的 `StreamReader` 指向同一流对象；读方持有读接口和属主给出的确认水位，不自行重开文件推断可见范围。

API 回执索引受 `ServerConfig::max_receipts_per_session`（可调低、不得高于 4096）和全局 `ServerConfig::max_receipt_entries`（默认 4,000,000，含 committed + pending）约束；API 已接 TTL、会话窗口回收与有界墓碑，容量仍不足时新的 durable POST 返回 `429 receipt_capacity`。这些 API 窗口与 runtime claim 的限制并不一致，详见 [静态限制表](06-scale-architecture-audit.md#static-limits)，不能据 API 回收推断会话可无限持续写入。多个 API I/O 线程与会话确认回调共用命令索引的短内存临界区；E2.3 门禁将该锁限定在 API 实现内，不允许跨磁盘读取或协程挂起持锁。启动独占重开时重新校验并同步前缀，然后重建回执，不把已恢复历史重新推送为实时事件。消息列表和 WS 补发受已证实前缀约束。旧段的同步读取由实验模式独占的单个 I/O 工作线程承载，最多 32 个在途读取；超出读取预算返回过载或缺口错误，不在网络执行器上同步读取。实验模式的历史只包含已验证的本地流，不拼接分支祖先，也不覆盖其它旧读面。同步失败停止受影响会话写入，不能据此断言磁盘上没有该消息。旧段残尾或损坏时拒绝恢复，不自动截断。该模式不提供持久 inbox、在线迁移或跨节点故障接管保证。

**共享会话日志（本地试验，需显式启用）。** 用新数据根同时设置 `OLY_DURABLE_MESSAGE_RECEIPTS=1` 和 `OLY_SHARED_SESSION_JOURNAL=1`。预装会话与在线会话写入 `<root>/seg/session.wal`；单段满后滚到 `session.wal.NNNNNN`，`session.wal.manifest` 指向活动段，启动按 manifest 校验整组段后恢复。单段上限、组上限与段数上限分别由 `OLY_SHARED_JOURNAL_MAX_FILE_BYTES`（默认 512 MiB）、`OLY_SHARED_JOURNAL_MAX_GROUP_BYTES`（默认 8 MiB）和 `OLY_SHARED_JOURNAL_MAX_SEGMENTS`（默认 64）控制；容量耗尽拒绝新提交，不删除已确认段。`GET /v1/shared-journal/status`（owner-only）暴露活动段、段数、live/归档段数与字节、上限；容量跨 80% / 95% 阈值各告警一次。已封闭段可在启动时归档到 `OLY_SHARED_JOURNAL_ARCHIVE_ROOT`（空 = 关闭）：归档目录保存逐字节段副本与 `session.wal.archive` CRC 目录，按 `OLY_SHARED_JOURNAL_RETAIN_SEGMENTS`（默认 2）保留最近封闭 live 段；目录确认后 live 副本在下次启动清理，归档段对历史读透明。已有段会话或遗留快照的根不直接切换，已有共享日志的根不能以段模式重开。CLI 重开还要求有效的 `<root>/world.txt`。共享域支持在线创建会话：`POST /v1/sessions` 的 `session.created` 先经 writer 车道真实同步，再装配 runtime；预装会话可用 `Host::open_sessions_batch` 按块（32768 条流）批量提交 genesis，每块一次真实同步；只在常驻预算内恢复装配，预算外标记可激活。启动时从 WAL 枚举已确认的会话流，重建缺失的注册项并恢复。创建成员必须是已存在的主体/角色。身份主表（主体、角色卡片、会话成员）的持久 hook 向共享 WAL 的 Identity 流入队 mutation 事件，每 4096 条再入队一份全量检查点；发布与入队的持久边界见上述限制表。启动先恢复最近检查点并回放其后事件，再由会话流发现会话。`canon_lock` 由检查点恢复；创建后的成员变更不在重启后恢复（会话 genesis 不含这些字段）。会话激活（启动发现或在线建流完成）后按 Persona 成员装配自治驱动；共享导演面保留 pause/resume，其余操作显式拒绝。分叉、迁移、归档和复制仍不支持，不支持的会话操作不转到段存储。停机不把仍在易失队列中的 `202` 视作已执行；未知结果重启后按原键查证或重试。

**分组会话段（P0-4，本地试验，opt-in）。** 设置 `OLY_GROUPED_SESSION_SEGMENTS=1` 后，每分片一个 `SharedJournal`，位于 `<store_root>/sessions/shard-<i>/session.wal`；`session_loops` 即拓扑，启动时 journal 数/序号必须与配置一致，否则显式失败。预装会话用 `Host::open_sessions_batch` 按分片分桶，每分片约 8 MiB 一组、一次真实同步；在线 `POST /v1/sessions` 仍先经 writer 车道提交 `session.created` 再装配。100k 建场实测 0.82–0.94 s（06 §5.10）。读历史走分片 journal 的已确认流；回收会话时 API 丢弃缓存读句柄，下一次读/写触发激活。Phase 1 不开放持久消息回执、tier、replica、handoff、fork/discard/lineage/归档；相关路由显式 412，不静默 404。`GET /v1/shared-journal/status` 返回 `mode=grouped` 与每分片容量/同步计数。`session_loops` 变更需离线重分布，不支持在线迁移。身份事实另存于节点级 Identity 段（默认 `<store_root>/../identity`，可用 `OLY_IDENTITY_DIR` 覆盖）：段/分组模式启动时在 CLI 种子之后全量重放 `identity.mutation`，再发布权限快照；已受理的 legacy `Idempotency-Key` 也作为 Identity 事实重放，重启后同键返回原 command_id。含会话 ACL 的检查点仍未实现。

**会话常驻预算与按需恢复（段模式）。** 段模式下每个常驻会话持有 runtime 与一个段存储句柄；总量不受限会把内存和 stdio 流（Windows 默认 512，启动时抬到 8192）推到硬上限。`OLY_MAX_RESIDENT_SESSIONS`（每分片，默认 1024）给出常驻上限：超限时按 LRU 回收空闲 runtime（先 `quiesce`，再关闭段句柄、摘除轮式槽），注册表与日志保留；下一条命令进入有界激活队列，在 owner loop 上恢复后按序投递，队列满时 `post` 返回背压（429），不静默丢弃。API 的会话存在性以注册表为准，读历史走段存储，因此被回收的会话仍可读；`resident` 只表示“运行时当前在内存”。`Server::create` 拒绝不限常驻或段模式下 `session_loops × max_resident_sessions > 6144` 的配置。共享日志/持久回执形态同样回收：回收时 API 释放该会话的 `StreamReader`，下一次读/写触发激活，恢复完成后由 `receipt_bootstrap` 重新绑定读面。启动发现先补注册表，常驻预算外的会话不装配 runtime，而是记入可激活集合（精确 LRU，默认上限 1,000,000）；读/写触发激活。回执重绑按会话维护的待确认/已确认计数计算，不扫描全局回执表；激活窗口返回 `503 session_activating`，客户端短重试。压测纪律见 [06 §5](06-scale-architecture-audit.md)。

### 2. 端点

```
认证       POST /v1/auth/tokens（M0 公开签发：主体存在即签发，引导期用）
           POST /v1/auth/service-tokens（M2 开放：平台 Owner 签发 scope 限定的服务令牌）
           GET /v1/me
           ── 凭据两类：人类令牌（权限全由域裁决）/ 服务令牌（scope = read|reply|admin，
              逐层收紧不互相隐含；服务令牌不能是平台 Owner、不能签发任何令牌）
角色       GET/POST /v1/personas · GET /v1/personas/{id}/versions[/seq]
           PUT /v1/personas/{id}/card · POST /v1/personas/{id}:share/:offer
           PUT /v1/relationships/{persona_id} · GET/PUT /v1/personas/{id}/grants
会话       POST /v1/sessions · GET /v1/me/sessions · GET/PATCH /v1/sessions/{id}
           POST /v1/sessions/{id}/members · PUT …/members/{pid}/role
           POST /v1/sessions/{id}:transfer/:archive
           POST /v1/sessions/{id}/fork · POST /v1/sessions/{id}/discard
           GET  /v1/sessions/{id}/lineage
           PUT  /v1/sessions/{id}/read
消息       POST/GET /v1/sessions/{id}/messages · GET /v1/sessions/{id}/events
           GET /v1/sessions/{id}/state?at_seq=（时间旅行投影）· POST /v1/messages/{id}:recall
           GET /v1/sessions/{id}/route（归属分片：bound/resident/migrating）
           POST /v1/sessions/{id}/migrate（跨分片迁移，owner-only，202 只受理；
           完成判据 = route 读面的 shard/resident）
           POST /v1/sessions/{id}/recover（把只在磁盘的会话拉回运行态，owner-only）
           ── 受理语义：会话不驻留时区分 409 session_migrating（可重试）与
              404 not resident（真不存在，或迁移失败后停在磁盘 → 走 recover）
记忆       GET /v1/sessions/{id}/memory · GET /v1/sessions/{id}/memory/explain
           POST /v1/sessions/{id}/memory/reviews
配置       GET/PUT /v1/configs/envelope（R4 运行期下发平台包络，owner-only，
           部分字段补丁；202 = 已发表+广播排入，完成判据 = 读面 applied == true）
           GET/PATCH /v1/config · GET /v1/config/history（gateway 段在同一补丁内）
           GET /v1/process/events?since=&limit=（进程流审计，owner-only）
           GET /v1/auth/audit?limit=（开放 API 独立审计读面，owner-only + admin scope：
           每次 HTTP 请求的 method/path/status/裁决/令牌指纹/主体；query 与凭据原文不落盘）
           GET /v1/tier/status（归档读面，owner-only：每流 committed/mirrored/lag +
           sink 行数；`enabled=false` = 该部署未启用归档）
           GET /v1/replica/status（复制读面，owner-only：发送侧每流 source/mirrored/lag
           + 收包侧已建流与持久游标；`ship_enabled`/`receive_enabled` 两角色独立）
           GET /v1/shared-journal/status（共享 WAL 容量读面，owner-only：活动段/段数/
           live/归档段数与字节/单段/单组/段数上限与总容量；常驻 runtime 数、激活积压
           命令数、每片常驻上限、可激活会话数；`enabled=false` = 未启用共享日志）
           POST /v1/sessions/{id}/handoff（跨节点会话交接，owner-only + admin scope；
           源导出 self-contained 交接单 → RPC 送目标 → 目标重建后落 in 事实；
           需要 handoff_peer_node/port 装配发送面、目标 handoff_listen=true）
           POST /v1/replica/sync（手动追平一轮，owner-only + admin scope；
           与复制线同一条 pass，不另写一套同步逻辑）
           POST /v1/sessions/{id}/visits（串门：owner 授予访客令牌，owner-only + admin scope；
           令牌只进 VisitRegistry、不进 Auth，不能用于普通 API/WS）
           GET  /v1/sessions/{id}/visits/scene（X-Visit-Token 读公开场景切片：canon + 最近
           N 条消息；不含成员/角色/presence/内部态；令牌绑单会话 + 到期即拒）
           POST /v1/sessions/{id}/visits/return（X-Visit-Token 提交 seen_seqs → 确定性回归
           摘要 + visit.returned 审计 + 令牌撤销）
           GET  /v1/visits/status（串门台账，owner-only + admin scope）
           GET /v1/rpc/status（传输读面，owner-only：calls/failures + 物理建连数 /
           成功复用数 / 池满 / 陈旧摘除；`enabled=false` = 本节点无发送面）
           （未接：GET/PUT /v1/configs/{scope}、DELETE /v1/configs/{scope}/{key}）
配额       GET /v1/quota · GET /v1/quotas/me
商业       POST /v1/billing/subscriptions（owner + admin：payer/member/tier 授予订阅，
           先落 billing.subscription.changed 事实、后换手账册）
           POST /v1/billing/subscriptions/revoke（owner + admin：撤销席位订阅）
           GET  /v1/billing/status（owner + admin：revision/digest/席位/父节点与总量水位）
           GET  /v1/billing/subscriptions/{principal}（owner + admin：单席位授予）
           GET  /v1/billing/quotas/me（当前主体授予水位；无订阅 = bypass）
安全收口   POST /v1/auth/tokens 需要 bootstrap_token 或平台 Owner 人类令牌
           （cfg.bootstrap_token 非空时；空 = M0 开发兼容）
           非 loopback 绑定必须 cfg.plaintext_allowed=true（TLS 由 sidecar 终结；
           进程内 TLS 见 RPC 传输的 tls_ctx 装配）
           （未接：PUT /v1/quotas/me/allocations）
导演       POST /v1/sessions/{id}/director · GET /v1/sessions/{id}/explain?command_id=
           （解释的单位是**命令**不是事件：按 command_id 聚合 decision.recorded /
              presence.mode_changed / cmd.denied，since&limit 限定扫描窗口）
技能       GET /v1/skills · GET /v1/tools
沙箱       GET/POST/PATCH /v1/sandbox
命令       GET /v1/commands/{command_id}
```

标注"未接"的路由是规划项：调用会返回 404，不要按文档假设它们存在。这份表只列
**已实现**的路由加显式的未接标注——把规划项写成已完成，会让接入方按不存在的协议
写代码，比缺失更难排查。

### 3. WebSocket

`WS /v1/stream`：上行 `subscribe/unsubscribe/ping/signal`；下行 `sync`（续传范围）/ `event`（对外投影帧）/ `pong` / `error`。重连带 `since` 先补齐段再转实时；游标缺段返回 `gap_too_large` + REST 回退指引。每订阅者有界缓冲，持续超限即断开并携带 `last_seq`。心跳 30s，两周期无响应断开。订阅即鉴权。

### 4. 对外投影

| 内部事件 | 对外帧 | 说明 |
|---|---|---|
| message.appended | `message` | AI 发言附 `causality.actor` |
| message.recalled | `message.recalled{target_seq}` | 帧带 target_seq；REST 历史带 `recalled: true` |
| persona.silenced | `presence.hesitated` | 仅被@沉默的必记类 |
| decision.recorded | 不下发 | 经 explain 按需取 |
| member.* / role.* | `membership` | |
| persona.card_changed | `persona.updated` | 附 diff 摘要与版本 |
| memory.updated / cost.recorded | 不下发 | 内部审计面 |
| config.patched（进程流） | 不下发 | owner-only `GET /v1/process/events` 审计；append-only + 哈希链 |
| （API 面）按令牌限流 | 不下发 | M2 开放 API：GCRA 单原子 CAS，按令牌指纹定容分桶（装配期 slots），突发耗尽 → 429 `rate_limited` + `Retry-After`；`rate_per_s=0` = 不限流（兼容既有形态）。无新锁/线程，不随请求增长内存 |
| （API 面）独立审计 | 不下发 | 每次请求一条定容环形记录（原子槽快照），裁决/状态/令牌指纹/主体；与进程流审计分工：后者记进程级事实，前者记访问面。读面 `GET /v1/auth/audit`，owner-only + admin scope |
| （全部流）归档镜像 | 不下发 | L2 归档：只镜像**已持久收口**前缀（durable 游标），按流游标对齐、跨重启零重发；运维看 `GET /v1/tier/status` |
| （会话流）主备复制 | 不下发 | M2 多节点数据面：只送 durable 前缀，发送侧不存本地游标（每轮向备份要游标），收包侧验证而不重封链；源/备份游标与 lag 看 `GET /v1/replica/status`。跨节点走 rpc 帧，不产生对外事件；每节点连接槽装配期定容，复用计数看 `GET /v1/rpc/status` |
| envelope.applied（进程流） | 不下发 | 平台承诺边界变更：revision + 字段名 + 内容指纹（不记值）；与 config.patched 分开，因为"动了旋钮"与"改了承诺"审计价值不同 |
| session.migrate.out / .in | 不下发 | 迁移审计面：cutoff_seq + loop + state_digest（out/in 两侧须逐字相同）；重放按未知事件忽略，不改投影 |
| director.* | `director` | source=director，房间可见 |

瞬态信令（typing / online）零持久化、不占 seq、不重放。

## 11 · 导演控制

导演 = 世界控制者，全部操作是命令事件（source=Director），同准入、同审计。

```
POST /v1/sessions/{id}/director
  {op:"pause", mode:"autonomy"|"full"} · {op:"resume"} · {op:"step", n:1..16}
  {op:"set_rate", r:0.25..16} · {op:"inject", payload:{…}}
  {op:"rollback", target_seq|target_tick, reason?}
  {op:"recall", target_seq}           // 标记性撤回
```

`pause(autonomy)` 摘轮槽、用户仍可发言；`pause(full)` 只读冻结、拒绝用户命令；`resume` 回填不补拍；`step(n)` 可在暂停态投拍并保持暂停。注入走正常感知-估分：导演推剧情，角色仍按人设行动。`rollback` 是投影层时间线重置——cancel 在途决策、快照+重放重建 target、写 `session.rolled_back`，日志不删、seq 单调不复用，superseded 区间可审计但记忆不召回。非法 op 返回 400。

## 12 · 技能与插件

技能包是版本化、可授权的提示与工具集合；目录 provider 从 `OLY_SKILLS_FILE` 读完整快照，不完整则工具面退避。`GET /v1/skills` / `GET /v1/tools` 暴露装配结果（ready = 目录门结论）。

工具声明 `isolation`：InProcess 仅限代码注册点，显式允许但零能力；External 必须由 sandbox Gate 裁决，生产默认零后端 → fail-closed。执行契约：Decision.policy 下传执行面，`confine_path` 做词法路径强制，按能力位校验读写；区内 `..` 不误伤，越界拒绝。内置工具为微秒级纯函数，不做线程池 offload。

## 15 · 自带模型与网关非阻塞化

Provider 由宿主注册、REST 只能选择；凭据池按 client 分槽，回复按 client 匹配，池满显式拒绝。HTTP 往返不阻塞 reactor：`submit` 投递、`pump` 回收，超时与取消槽覆盖每一次外部等待。分层借鉴成熟网关项目的多通道队列形态，不作整体迁移。
