# 09 · 持续开发状态与关键历史证据

修订：2026-12-23。执行依据为 [07 目标契约](07-vnext-architecture.md)（含 §8.1.1–§8.1.18 功能架构决策）和 [08 阶段路线](08-development-roadmap.md)。本文区分已提交、切片已验收与阶段完成；源码存在或定向测试通过不代表生产装配、容量或 HA 已完成。

## 2026-12-18 方向重排与 F1 实施记录

本轮起停止继续扩张窄恢复/正确性子协议，转入功能架构主线 F1（World/Role/Permission）。已提交基线为 `5785325`；详细决策与设计见 07 §8.1.1/§8.1.2，阶段与冻结清单见 08。F1 已实现纯领域模块 `src/world`、schema `0017_world_roles`、PostgreSQL `WorldStore`、`CellService` 世界服务与 REST 路由/网关，领域、真实 PostgreSQL 与 HTTP 定向验证记录见下方“最新验证”。本切片验收不改变 N2–N5 未完成状态。

## 2026-12-19 F2 场景/共处/在场实施记录

F2 已实现纯领域模块 `src/scene`（强类型 Scene/VisitorGrant/Message ID、场景权限位、标题/容量/TTL/正文校验、确定性域分离 ID）、schema `0018_scenes`、World 控制面 v2 版本化事件/效果编解码、`WorldStore` 扩展与 PostgreSQL `SceneStore` 数据面、`CellService` 场景服务、`CellGateway`/应用网关与 REST 路由，以及领域/真实 PostgreSQL/HTTP e2e 测试。决策与接口契约见 07 §8.1.3，阶段路线见 08。

- 场景与所属世界共置在同一分区，不建立独立 Cell 流：创建/更新/生命周期/访客能力签发与撤销经世界控制流命令、完整摘要/回执/epoch 与 `UnknownCommit` 语义提交；进入/离开/心跳/消息数据面直接操作场景行并校验世界分区 `ACTIVE(epoch)`。
- 心跳只更新 `scene_presence` 租约行并记录最近心跳命令身份/摘要，支持同命令同摘要重放而不推进代次或世界流头；不同命令代次不匹配返回 `stale_lease`，超时后返回 `lease_expired` 并允许重新进入。TTL 过期通过与数据库时间比较和 `scene_presence_expiry` 索引判定，读面隐藏/派生不在场而不依赖后台任务。
- 访客能力绑定单场景和主体，权限位限定 `view/enter/speak` 且支持到期和一次性撤销；撤销保留历史行，访客只能读取/进入被授予场景及消息，不能枚举场景或管理员访客列表。
- 场景消息在场景行锁下分配每场景 `seq`，同键同摘要重放原消息、异摘要或重复命令冲突；正文上限 16 KiB，分页有界 256 条/256 KiB，场景/参与者/在场/访客列表上限 1024 行；控制面与数据面均不将心跳/消息写入世界事实流。
- schema 0018 在全新专用回环测试库 `oly_scene_f2_1797616975_test` 应用；`[scene]` 13 个用例/2,709 条断言通过（领域、5 个真实 PostgreSQL 用例、3 个真实 HTTP + PG 用例），`[world]` 19 个用例/5,050 条断言回归通过。运行角色脚本单元与真实 PG 7/7 通过（含新 LOGIN 继承实测、仅 `scene_presence`/`world_owners` 允许 DELETE、其他世界/场景表拒绝 DELETE）；逻辑备份恢复单元与真实演练 9/9 通过（迁移 1–18、5 张新场景表为空表、全行/完整键/schema/sequence 对比与负例通过，恢复库保留）。
- 尚未覆盖：场景消息的 WebSocket/增量订阅广播与慢消费者扇出、跨分区/跨 Cell 场景搬迁协议、场景审核/封禁/历史归档清理、端到端性能基准；不改变 N2–N5 未完成状态。

## 2026-12-19 F3 记忆作用域与检索实施记录

F3 已实现纯领域 scoped memory 引擎 `src/memory/{scoped_memory,scoped_memory_store}.{hpp,cpp}`、schema `0019_memory_scopes`、PostgreSQL 权威/投影适配器 `src/memory_pg`、`CellService` 记忆命令/读面、`CellGateway`/应用网关与 REST 路由，以及纯领域/真实 PostgreSQL/HTTP 测试。决策与契约见 07 §8.1.4，路线见 08。

- `MemoryScope(tenant/world/owner/persona/session)` 是隐私硬边界：查询、读取、召回、explain、重建和审阅都先按完整 owner/persona/world/tenant 与可见 session 段过滤，再做评分；同一 `MemoryId` 在不同 scope 中独立。`owner` 由认证主体注入，客户端不能指定或借用其他 owner 的 scope。
- `MemoryId` 与内容哈希/旧 32 字节指纹/旧截断 16 字节 ID 分离。候选 revision 不可变，保存版本化结构 v1、正文、有效/观测时间、置信度、重要度、衰减半衰期、来源 seq 与 inducer；人工覆盖独立追加并记录 `overlay_revision`、`base_candidate_revision`、操作者与命令；候选/覆盖双期望值 CAS，过期/冲突显式拒绝。旧指纹全 32 字节一对一精确绑定，前缀相同互不干扰，冲突绑定拒绝且不改写原映射；旧 overlay 迁移先精确解析完整指纹再版本化审阅，不重写旧事件。
- 谱系过滤下沉到索引候选：无谱系时仅精确 session；有 `lineage::Lineage` 时使用 `replay_chain(viewer)` 的 `(session, [from_seq,to_seq])` 段，分叉位点后父会话新增、兄弟/旁支、父看不到子均零泄露。查询硬过滤还包括 active/logical-hide、`valid_at` 半开区间、as-of 观测上界与 subject/predicate/object 精确结构条件，全部先于评分。
- 结构化/时态/衰减与确定性评分：ASCII 字母数字词与 UTF-8 码点 unigram/bigram 词法索引、subject/object 实体倒排、predicate 倒排、有效/观测时间索引；Q16.16 五信号（词法 19661、重要度 26214、最近度 6554、置信度 6554、结构 6553）排序以 `MemoryId`/session/revision 确定性打破平局。`recall` 与 `explain` 共享同一求值路径、索引版本与 watermark，返回相同命中、分值分解、匹配词、可见谱系段与过滤统计。
- schema 0019 分离权威表（`memory_scopes/revisions/overlays/heads/legacy_bindings/commands`）与可重建投影（`memory_search_docs/search_terms/entities/predicates/index_meta`）。全部身份列使用既有 `oly_cell.id16` 域，与 Cell/世界/场景共用完整 16 字节 ID 约定。权威 revision/overlay/binding/command 不可变并有触发器/截断守卫，head 指针单调且折叠状态与最新 overlay 一致；投影按 scope 增量维护，写入只清理/重建受影响 memory 的文档与倒排并推进 watermark。写事务锁 scope 行与 head 行、校验签名命令身份/完整摘要、写幂等命令回执；COMMIT 回复丢失保留 `memory.commit_unknown` 供原命令核对，不回退为失败。
- `CellService` 为记忆写入签发命令身份并复用 `UnknownCommit` 映射；HTTP 写使用 reply scope、读使用 read scope。路由：`POST/GET /v1/cell/worlds/{world}/memories`、`POST .../memories/{memory}/reviews`、`GET .../memories/{memory}`、`GET .../memories/recall|explain`；`OLY_MEMORY_DSN` 为显式装配 opt-in，未配置时记忆端点 fail closed。
- 尚未覆盖：持久谱系跨重启/时间线分叉（F5）、物理擦除/保留/遗忘策略、模型抽取输入记录与旧 `memory.reviewed` 批量迁移工具、跨 Cell/分区搬迁、记忆消息实时订阅与端到端性能 SLA；本切片不改变 N2–N5 未完成状态。
- **定向验证**：纯领域 `[memory_scope]` 7 个用例/251 条断言通过，覆盖 scope 隔离、稳定 revision/overlay CAS、旧指纹全 32 字节一对一与冲突不改写、谱系切点/旁支零泄露、结构/有效时间/观测时间/衰减评分、CJK/ASCII 分词、recall/explain 同源、增量更新与重建一致性。真实 PostgreSQL `[integration][cell_pg][memory]` 6 个用例/850 条断言通过，覆盖迁移 0019 应用、命令重放/异摘要冲突/回滚、跨 owner/persona/world/session 零泄露、谱系切点前置过滤、投影增量更新/陈旧显式失败/重建一致性；真实 HTTP+PG `[integration][api][cell][memory]` 1 个用例/186 条断言通过，覆盖 candidate/review/read/recall/explain、scope 拒绝与跨主体隔离。
- **回归与脚本复验**：完整 Release CTest 18/18 通过、159.07 s（16 个普通分片 + `oly.pg` 84.24 s + 独立 fail-stop 0.05 s），三项专用 PG DSN 显式启用、无 SKIP；运行角色脚本 7/7（真实 PG，4.158 s，要求迁移 19，记忆权威表只授 SELECT/INSERT、5 张可重建投影表允许 DELETE、其余拒绝）；逻辑恢复 9/9（真实演练 19.016 s，迁移 1–19、11 张记忆表为空表，全行/完整键/schema/sequence 对比与负例通过，恢复库保留）。
- **验收中修复的旧测试基础设施缺口**：门禁自扫此前只做子串匹配，`world_commit(` 会被误判为 CRT `_commit(`，且 F1/F2 的世界/场景服务 ID 工厂锁与任务 worker 停机轮询未登记。现改为标识符边界匹配（新增反向用例），并补齐登记。`test_cell_service` 的 authority 夹具会复用共享测试库上一轮遗留的 sealed 分区；现只分配未分配分区，不再依赖旧运行的生命周期阶段。

## 2026-12-19 F4 预算会计与治理实施记录

F4 已实现纯领域 `src/budget`（强类型 ID/权限位/账期状态机/树与总量整数代数/规范摘要/确定性 ID）、schema `0020_budget`、PostgreSQL 适配器 `src/budget_pg`、`CellService` 预算命令与读面、`CellGateway`/应用网关与 REST 路由，以及纯领域/真实 PostgreSQL/HTTP 测试。决策与契约见 07 §8.1.5（`D-BUD-1..2a..6`），路线见 08。

- 账期以 `(tenant, unit, period_no)` 定址、半开时间窗 `[starts_at_ms, ends_at_ms)`；状态只允许 `open → closing → closed`：`closing` 停止新授信/分配/预留但允许结算/释放，`close` 要求零在途预留（否则 `budget.reservations_outstanding`），按策略把根节点自身未分配未用余额结转至已存在的下一账期根节点（`carry_out`/`carry_in` 两条不可变分录），下一账期缺失显式失败；关闭/降级/撤权不重置消耗、不追溯已结算分录、重启不重置。
- 预算树恒有 `limit = allocated_out + consumed + reserved + available` 且四项非负、`allocated_out+consumed+reserved <= limit`，由数据库 CHECK、entries 快照触发器、提交事务与纯领域校验共同保证；分配只从父可用余额划拨，回收只移动子节点未消费未预留部分，根降级 `budget.downgrade` 只回收根自身可用额度（`budget.insufficient_available` 超限），因此 `Σ 子 limit <= 父 limit` 是构造不变量。
- 消费采用 `reserve → settle | release`：预留要求账期 open、当前有效 `spend` 权限与节点可用额，节点行锁内原子增加 `reserved`；结算要求 `0 <= actual <= reserved` 且一次结清，释放归还全部预留；预留行记录命令/摘要/操作者/过期时间，重复结算不同命令显式冲突，同命令同摘要重放。并发预留由叶子行锁串行化，父行只在低频分配/回收/关闭时更新。
- 每次 head 变化写一条不可变 `budget_entries`：节点、种类（grant/allocate/reclaim/reserve/release/settle/carry_out/carry_in/downgrade/forfeit）、金额、四个显式增量与四项变化后快照、命令/摘要/操作者/时间；分录 ID 由完整 `CommandKey` 域分离 SHA-256 前 16 字节加序号确定性派生；权威表拒绝 `UPDATE`/`DELETE`/`TRUNCATE`。用量读面按节点自身聚合分录增量与最新快照，只有全部等于可变 head 时 `reconciled=true`。
- 预算命令身份复用 `CommandKey`/规范摘要/幂等回执，resource 位为按租户确定性派生的 `budget_control_stream_id`（不是 Cell 流，不写 `stream_heads/facts`，不要求分区 epoch）；同命令同摘要重放、异摘要 `budget.identity_conflict`，COMMIT 无确定回复保留 `budget.commit_unknown` 交原命令核对。schema `budget_commands` 与业务变更同事务写入。
- 租户预算治理：`budget_owners`（首 owner 由 open_period 建立，最后 owner 不可移除）、不可变 `budget_roles` revision、固定引用角色 revision 的 `budget_role_grants`（显式额外权限、父授权、深度/剩余深度 ≤8、到期、单向撤销并同事务递归撤销后代）；权限位 `read/allocate/spend/manage_periods/manage_grants/manage_owners`，未知 bit 拒绝，owner 隐式全部；读写均在提交事务内按 DB 时间重算有效权限，撤权/到期立即失权，不存在“无预算=无限放行”。
- 与既有账务边界：F4 是期间/树/分区划拨层新权威，不写入、不改写、不借用 `charge_reservations`、`quota_accounts`、`admission_accounts`、`authority_provisions`，命令级固定费用与受理额度保持各自权威且不双记；分区节点是显式托管/划拨额度，不是跨分区共享总额行。
- HTTP 面：`POST|GET /v1/cell/budget/periods`、`GET /v1/cell/budget/periods/{unit}/{period}`、`POST .../begin-close|close|grants|downgrade|allocations|reserve`、`POST .../nodes/{node}/reclaim`、`POST .../reservations/{reservation}/settle|release`、`GET .../nodes|entries|usage`、`GET|POST /v1/cell/budget/roles|role-grants|owners`、`POST .../role-grants/{grant}/revoke`、`POST .../owners/{principal}/remove`、`GET /v1/cell/budget/permissions`；治理写 admin、预留/结算/释放 reply、读 read，tenant 来自服务装配、actor 来自认证 principal，`OLY_BUDGET_DSN` 显式 opt-in 且未配置时 fail closed 为 `budget.unavailable`。
- 尚未覆盖：跨 Cell 划拨协议与搬迁、订阅/权益到根授信的正式装配、预算用量周期报表/导出、预留到期后台收束（过期不自动释放以免抹掉上游已发生效果）、端到端性能基准；本切片不改变 N2–N5 未完成状态。
- **定向验证**：纯领域 `[budget]` 19 个用例/884 条断言通过（单位/角色名/权限位/账期状态机/整数溢出/树总量/可回收与结转/15 个规范摘要/6 类确定性 ID）；真实 PostgreSQL `[integration][cell_pg][budget]` 11 个用例/2421 条断言通过，覆盖迁移 0020、开账期与 owner 引导、授信/分配/回收/降级不变量、双连接并发预留不超支、结算一次与重放、关闭前置条件与跨期结转、撤权/委托/级联撤销/最后 owner、重启读回、用量与分录对账、直接 SQL 篡改被触发器/对账拒绝；HTTP + PG `[integration][api][cell][budget]` 2 个用例/538 条断言通过，覆盖生命周期/树/预留/治理/结转全流程、scope 独立门禁、未装配时 fail closed 503。验收同时修正测试侧两处断言（预算 head 单调时重放返回当前 head + 原分录证据；直接 SQL 撤销使用 DB 时钟）与 API 错误映射（`budget.period_state_conflict` → 409）。

## 2026-12-19 F5 持久时间线、谱系分支与切点实施记录

F5 已实现纯领域 `src/timeline`（强类型切点/pin ID、确定性 ID 与切点摘要、节点/链校验、`TimelineChain → lineage::Lineage` 纯转换）、schema `0021_timeline`、PostgreSQL 适配器 `src/timeline_pg`、`CellService` 时间线命令/读面、`CellGateway`/应用网关与 REST 路由，并把 F3 记忆 `recall/explain` 的 `include_ancestors` 祖先可见性接到持久谱系上；含纯领域/真实 PostgreSQL/HTTP 测试。决策见 07 §8.1.6，路线见 08。

- 谱系以 `(tenant, world, session)` 持久化：根节点无父、`fork_offset=0`、`depth=0`，分支记录父会话、分叉位点、canon、已提交水位 `committed_seq`、深度与 `sandbox/sealed`；深度上限 8，分叉位点不得越过父已提交水位；`advance` 严格前进（重复当前值的新命令 `timeline.watermark_invalid`，只有同命令同摘要重放幂等）。
- `fork` / `sandbox` 追加新分支；`discard` 递归封存分支及全部后代（`sealed_at` 一次性写入、行永不删除、封存后不可再写/再分叉/复活），根不可丢弃；`rollback(source, to_seq)` 从更早的已提交位点追加新分支、不改写或删除原线，原线可继续审计。封存/水位/身份列全部由触发器保护，直接 SQL 篡改被拒绝。
- 切点 `TimelineCutpoint` 固化一条已提交前缀 `(scope, session, cut_seq, canon, schema_version, digest)`，digest 由完整元组确定性 SHA-256 派生、切点 ID 由完整 `CommandKey` 域分离派生；切点不可变不可删除且 `cut_seq ≤ committed_seq`、canon 必须与当前会话一致。保留 pin 追加式记录、一次性 release，pin_count 由未释放 pin 计数；双连接并发 pin/release 与重复释放冲突已实测。
- 命令复用 `CommandKey` + 规范摘要 + 幂等回执 + `UnknownCommit`：resource 位由 `(tenant, world)` 确定性派生的 timeline 控制资源构造（不是 Cell 流），同命令同摘要重放返回当前权威 head 与原证据、异摘要 `timeline.identity_conflict`，COMMIT 无确定回复返回 `timeline.commit_unknown`；锁序固定为会话行（session 字节序）→ 切点 → pin → 回执。
- 记忆祖先可见性：`GET .../memories/recall|explain` 的 `include_ancestors` 由服务端从持久谱系取根→叶链并转换成纯 `lineage::Lineage` 后交给 F3 同源召回；切点前共享祖先可见，切点后父新增、兄弟/旁支、父看不到子与跨 owner/persona 零泄露；未启用该开关或未配置时间线存储时保持 F3 精确 session 隔离（后者 fail closed 为 `timeline.lineage_unavailable`）。
- 尚未覆盖：会话内容事实的 checkpoint 复制与跨分区/跨 Cell fork 共置协议、持久导演暂停/冻结/单步/调速/注入/撤回命令、切点 GC 与保留到期执行、时间线实时订阅与端到端性能基准；本切片不改变 N2–N5 未完成状态。
- **定向验证**：纯领域 `[timeline]` 36 个用例/599 条断言通过（节点/链/摘要/ID/水位/链→lineage 复现 `replay_chain`/`memory_visible`）；真实 PostgreSQL `[integration][cell_pg][timeline]` 8 个用例/1657 条断言通过（迁移 0021、register/advance/fork/discard/rollback、切点/pin 双连接并发、重启读回、重放与异摘要冲突、直接 SQL 篡改拒绝）；HTTP + PG `[integration][api][cell][timeline]` 5 个用例/956 条断言通过（完整图操作、切点与保留、scope 门禁、`include_ancestors` 记忆祖先/旁支/跨 owner 隔离、未配置存储 fail closed）；完整 Release CTest 18/18（174.14 s，无 SKIP）通过；运行角色脚本 7/7 与逻辑恢复 9/9（迁移 1–21、4 张时间线表空表核对）通过。

## 2026-12-20 F4 边界增量：跨子树划拨、预留审计与账期报表实施记录

本切片在 F4 主切片上补齐预算树内部跨分区/跨子树额度调拨原语、在途预留审计读面和账期级对账报表，并修正回收上界缺陷；schema 0022 仅扩宽分录种类约束并新增审计索引，无新表、无新权限位、无第二套写协议。决策与接口契约见 07 §8.1.7（`D-BUD-7..10`），路线见 08。

- 新增 `budget.transfer`（要求 `allocate` 权限与账期 `open`）：在同一 `(tenant, unit, period_no)` 树内把未用额度从 `source_node` 移到 `target_node`，两端均非根、互不相同且无祖先-后代关系（递归 CTE 在行锁下校验）。源 `limit` 减、目标 `limit` 加；父节点不同时源父 `allocated_out` 减、目标父 `allocated_out` 加（分别校验源端可用额与目标父可用额），同父时父行净变化为零、不写父分录；两端 `allocated_out`/`consumed`/`reserved` 永不移动。提交事务按 `node_id` 字节序一次性锁定至多四个节点，与 allocate/reclaim 共用固定锁序。
- 分录词汇扩展 `transfer_out`/`transfer_in`：端点与（跨父时的）父节点各写一条不可变分录，命令内序号固定 0..3（源、目标、源父、目标父）；快照触发器继续强制四条 `*_after` 等于当前 head。摘要分别绑定 `source_node` 与 `target_node`（交换方向即不同命令）；同命令同摘要重放返回当前 head 与原分录证据并 `replayed=true`，异摘要 `budget.identity_conflict`，COMMIT 缺失回复仍为 `budget.commit_unknown` → `UnknownCommit`。
- schema `0022_budget_transfer.sql`：要求迁移 0021，重建 `budget_entries.kind` 约束接纳 `transfer_out`/`transfer_in`（原十种保持有效），新增 `budget_reservations_audit(tenant_id, unit, period_no, reservation_id)` 索引；记录迁移行 22。`PostgresBudgetStore::open` 门禁提升为迁移 22；运行角色脚本要求迁移 22（8 张预算表授权不变，分录仍只读+插入）；逻辑恢复预期迁移 1–22、8 张预算表空表核对。
- `GET /v1/cell/budget/periods/{unit}/{period}/reservations`（read scope + 预算 `read` 权限）：按 `reservation_id` 键序，支持可选 `state`/`node` 过滤、`limit`（1..256）+ `after_reservation` 独占游标与 `truncated`；未知状态、空游标、越界页在纯领域校验/HTTP 解析处拒绝。`GET .../report`：单事务快照返回账期状态/修订、节点数、head 合计、按种类分录汇总、扫描条目数与 `reconciled`；SQL 溢出守卫使 int64 溢出显式返回 `budget.amount_overflow`。`reconciled=true` 同时要求会计分录合计等于 head 合计，且每个节点的增量合计与最新快照均等于其 head（两个节点以相反方向被直接 SQL 改动、总账仍一致时依然 `reconciled=false`）。缺失账期 `budget.period_not_found`；未装配预算存储时 fail closed 为 `budget.unavailable`。
- 回收上界修正：`budget_reclaimable` 返回 `limit - allocated_out - consumed - reserved`（即 `budget_node_available`），不再忽略向下分配。此前对已向下分配子节点的 world 等中间节点，旧实现会按 `limit - consumed - reserved` 声称可回收超出可用余额的额度，并在更新时触发 `node_overcommitted`；现域校验、提交事务与数据库总量不变量一致，父节点越界回收返回 `budget.insufficient_available`，合法可用余额回收成功且账本继续对账。
- **定向验证**：纯领域 `[budget]` 19 个用例/973 条断言通过（新词汇、划拨摘要/方向与形状校验、预留审计/报表请求校验、含子节点分配的回收上界）；真实 PostgreSQL `[integration][cell_pg][budget]` 13 个用例/3105 条断言通过（迁移 0022 与新索引、同父/跨父划拨与 4 分录、重放/冲突、根/同节点/祖先-后代/目标父可用不足/消费预留锁定/权限拒绝、usage 与 report 对账、父节点回收上界、预留过滤/分页/截断、报表汇总与反向篡改不 reconcile、缺失账期）；真实 HTTP+PG `[integration][api][cell][budget]` 3 个用例/823 条断言通过（`transfers`/`reservations`/`report` 路由、scope 与预算权限门禁、错误状态映射、未装配 fail closed 503）。
- **回归与脚本**：完整 Release CTest 18/18（316.90 s）通过，保留既有 1 个 OS 符号链接权限跳过（`test_task_handoff_spool`）；运行角色脚本 7/7（真实 PG，要求迁移 22）通过；逻辑恢复 9/9（真实演练迁移 1–22、8 张预算表空表、全行/schema/sequence 对比与负例，46.155 s）通过。首轮全量中新增 PG 用例把两条并发预留 ID 的期望顺序写死为调用顺序，实际按 `reservation_id` 键序返回，已改为按 ULID 排序期望值后复验通过。
- 尚未覆盖：跨 Cell 搬迁/导入导出协议、订阅/权益到根授信与角色授予的正式装配、预留到期后台收束、预算容量/性能基准；本切片不改变 N2–N5 未完成状态。

## 2026-12-20 持久导演控制面实施记录

本切片为持久会话谱系增加权威导演控制面，补齐 F5 之后的“导演暂停/恢复/单步/调速/注入/召回”持久命令与读面；不新建 Cell 流、不改写会话事实流和时间线协议、不引入外部效果执行器。决策与接口契约见 07 §8.1.8（`D-DIR-1..4`），路线见 08。

- 新增 `src/director` 纯领域（`Oly::core`+`Oly::cell`+`Oly::world`+`Oly::timeline`）与 `src/director_pg` PostgreSQL 适配器；新增迁移 `schema/0023_director.sql`（4 张权威表 + 10 个触发器，要求迁移 22），仅新增版本不改写历史迁移。
- 导演作用域固定为 `(tenant, world, session)` 并绑定既有 `lineage_sessions`：状态 `running`/`paused_autonomy`/`paused_full`（仅暂停态可 `step` 1..16、`paused_autonomy→paused_full` 单向升级、`paused_full→paused_autonomy` 非法、`resume` 回 `running`），Q16.16 倍率 `0.25..16`（默认 1.0）；未初始化会话读面返回规范默认视图（`initialized=false`、`revision=0`、`running`、65536、时间戳 null）且不物化行，首次写才建行（`revision=1`）；修订/计数有 signed int64 上界，溢出返回 `director.revision_exhausted`/`director.amount_overflow`。
- 注入按每会话 `injection_seq` 从 1 追加（UTF-8 ≤16 KiB、拒绝 NUL/C0 控制字符（TAB/LF/CR 除外）与 DEL、`narration`/`ambient`）；召回按 `(scope, session, target_seq)` 唯一标记已提交前缀（`target_seq ≤ committed_seq`，未来目标 `director.target_not_committed`，重复 `director.already_recalled`，`reason` 可空 printable ASCII ≤256），二者不可变追加、不删事实、不改水位；读面按键集分页（`limit` 1..256、默认 64、`after_seq` 独占游标、`truncated`）。
- 世界权限模型新增 `perm_director = bit14`：导演写要求 `perm_director`、读要求 `perm_read_world`（owner 隐式全权，非 owner 按未撤销未过期授权联合固定角色 revision 计算，撤销即时生效）；世界 `frozen`/`archived` 拒写（`director.lifecycle_denied`）但保留读取；封存（sealed）时间线会话拒绝全部导演写（`director.session_sealed`）但状态/注入/召回与命令重放可审计读取。
- 六类命令 `director.pause/resume/step/set_rate/inject/recall` 复用 `CommandKey` + 规范摘要 + 幂等回执 + `UnknownCommit`：resource 位使用按 `(tenant, world)` 域分离派生的 `director_control_resource`（非 Cell 流，不写流头/事实/ACL 镜像）；注入/召回 ID 由完整 `CommandKey` 域分离 SHA-256 前 16 字节派生；同命令同摘要重放返回当前 head + 原证据并 `replayed=true`，异摘要 `director.identity_conflict`，COMMIT 无确定回复 `director.commit_unknown` 由服务层映射 `cell::UnknownCommit`；事务锁序世界 `FOR SHARE` → 回执 → 会话 `FOR UPDATE` → 状态/注入/召回/回执。
- 接入 `CellService`（`director_store` 选项）、`api::CellGateway`（可选虚函数默认 fail closed）、`CellServiceGateway`、`server.cpp` REST 路由与 `server_main` 的 `OLY_DIRECTOR_DSN`/`OLY_DIRECTOR_POOL_SIZE`（1..16，默认 4）显式 opt-in；路由为 `GET .../timeline/sessions/{session}/director[/injections|/recalls]`（read scope）与 `POST .../director/pause|resume|step|rate|inject|recall`（admin scope，事务内再校验世界权限），首次 201、重放 200，未配置时 fail closed 为 `director.unavailable`/`cell.unsupported`；新区块由 `status_for` 映射 400/403/404/409/503。
- 脚本兼容：`provision_postgres_runtime_role.py` 门禁提升到迁移 23（`0023_director`），4 张导演表默认仅 SELECT/INSERT/UPDATE 且无 DELETE，注入/召回/命令三张追加表撤销 UPDATE 并拒绝全部 DELETE/TRUNCATE；`verify_postgres_logical_backup.py` 预期迁移 1–23 与 4 张导演表空表核对；对应单元与真实 PG 脚本测试同步更新。
- **定向验证**：纯领域 `[director]` 9 个用例/419 条断言通过（边界与 Q16.16、注入文本 UTF-8 安全编码/召回 reason、确定性 ID 与六类规范摘要敏感性、请求/结构校验含 digest 不符 `director.identity_conflict`、模式状态机、step/rate/计数与 int64 上界溢出）；真实 PostgreSQL `[integration][cell_pg][director]` 7 个用例/1811 条断言通过（迁移 0023 门禁与 4 表/10 触发器、未初始化默认读不物化、缺会话/世界/无权限、完整生命周期与重放/冲突/跨会话 identity conflict、注入/召回不可变与重复/未来目标/分页截断、动态授权与撤销、冻结/归档拒写可读、封存拒写可读可重放、重启读回、直接 SQL 篡改拒绝、双连接并发在会话行锁上串行化且计数/修订单调）；真实 HTTP+PG `[integration][api][cell][director]` 4 个用例/987 条断言通过（默认读、scope 与权限拒绝、参数/错误映射、分页、动态授权撤销、封存六种写全 409、重启读回与重放、冻结/归档、未装配 503 且 scope 检查先于可用性）。
- **回归与脚本**：完整 Release CTest 18/18（320.56 s，仅保留既有 1 个 OS 符号链接权限跳过）通过；运行角色脚本 7/7（真实 PG，要求迁移 23）通过；逻辑恢复 9/9（真实演练迁移 1–23、4 张导演表空表、全行/schema/sequence 对比与负例）通过。
- 尚未覆盖：导演状态的运行时消费/执行器、世界级/多会话批量暂停、注入转记忆、召回对模型输出的实时影响、导演命令订阅推送与性能基准；本切片不改变 N2–N5 未完成状态。

## 2026-12-20 F5++ 导演运行时推进账本实施记录

本切片在 F5+ 持久导演控制面之上增加不可变的推进意图账本（turn ledger），把持久化的导演状态（mode/rate/注入/召回）折叠成可供运行时消费的确定性输出；turn 只追加证据，不修改时间线 committed_seq、不删事实、不消费注入/召回。决策与接口契约见 07 §8.1.11（`D-DIR-5..6`），路线见 08。

- 领域扩展：`src/director` 新增 `DirectorTurnId`、`DirectorTurnScope`、`DirectorTurn`（turn_id/scope/session/seq/mode/rate_q16/ticks/turns/accumulator/injection_watermark/recall_watermark/actor/command/digest/created_at_ms）、`DirectorTurnPage`、`TickDirectorRequest`、`DirectorTurnResult`、`GetDirectorTurnRequest`、`ListDirectorTurnsRequest`，以及 `decide_director_turn`/`director_turn_id_for`/`digest_tick_director` 与 5 个校验函数。`decide_director_turn` 在 running 模式按 `(accumulator + rate_q16*ticks)/65536` 得整步、余数 [0,65536) 精确携带，单 tick 硬上限 16（超限饱和），paused 模式零推进且保持余数；watermark 是可见证据快照而非消费声明。
- schema `0026_director_runtime.sql`（只新增、要求迁移 25）：`director_turns`（每会话 turn_seq 单调、唯一 `(tenant,turn_id)`、状态形状 CHECK、paused 快照不得授予自治推进、禁 UPDATE/DELETE/TRUNCATE）与独立回执表 `director_turn_commands`（不改写 0023 的 result_kind 约束、禁 UPDATE/DELETE/TRUNCATE）；5 个触发器。权益/导演体系全程只新增迁移。
- `PostgresDirectorStore` 新增 `tick`/`get_turn`/`list_turns`：锁序世界 `FOR SHARE` → 世界 `perm_director` → 回执查重 → 会话 `FOR SHARE` → 导演状态 `FOR UPDATE` → turn/回执插入；同命令同摘要重放原 turn（`replayed=true`），异摘要 `director.identity_conflict`，COMMIT 不确定映射 `director.commit_unknown`；未初始化会话用规范默认状态计算且不物化 director_states 行；有意每 tick 独立决策（前序余数固定 0，余数仅审计快照、不跨 tick 携带），保持无状态可重放。open 门禁提升到迁移 26 + 6 表检查。
- `get_turn` 返回该会话最新 turn（请求无 turn id，空时 `director.turn_not_found`）；`list_turns` 按 turn_seq 键集分页（1..256、`after_seq`），读需 `perm_read_world` 且在事务内校验。
- 接入 `CellService`（复用 `director_store`）、`api::CellGateway`（可选虚函数默认 fail closed）、`CellServiceGateway`、`server.cpp`，无新增 DSN。路由：`POST .../timeline/sessions/{session}/director/tick`（admin，body `ticks` 1..16 与 `command`，201 新建/200 重放，`effect.turn`）、`GET .../director/turn`（最新）、`GET .../director/turns?limit=&after_seq=`（read scope 键集分页）；turn JSON 暴露 `rate`/`rate_q16`/`ticks`/`turns`/`accumulator`/水位与证据字段；错误沿用 400/403/404/503 既有映射。
- 脚本兼容：`provision_postgres_runtime_role.py` 门禁提升到迁移 26（`0026_director_runtime`），两张新表作为不可变追加表只授 SELECT/INSERT（UPDATE/DELETE/TRUNCATE 均被触发器拒绝）；`verify_postgres_logical_backup.py` 预期迁移 1–26 与两张新表空表核对；对应单元与真实 PG 脚本测试同步更新。
- **定向验证**：纯领域 `[director]` 13 个用例/485 条断言通过（Q16.16 半数累加/跨 tick 精确携带、倍率饱和裁剪、paused 零推进、turn ID 与摘要字段敏感性、行/请求校验）；真实 PostgreSQL 8 个用例/2184 条断言通过（迁移 0026 门禁与 2 表/5 触发器、running 有推进、half-rate 每 tick 独立决策、paused 零推进、幂等重放/异摘要冲突、最新 turn 与键集分页、权限门禁、直接 SQL 篡改与截断拒绝）；真实 HTTP+PG 5 个用例/1278 条断言通过（空账本读、scope 门禁、tick 新建设效与证据字段、同命令重放、ticks 越界 400、paused 零推进、最新 turn 与分页、错误映射）。
- **回归与脚本**：gate 自扫 7 个用例/4118 条断言通过；运行角色脚本 7/7（真实 PG，要求迁移 26）通过；逻辑恢复 9/9（真实演练迁移 1–26、2 张新表空表核对）通过；完整 Release CTest 18/18（300.75 s）通过。
- 尚未覆盖：运行时执行器真正消费 turn 并驱动模型、注入转记忆、召回对模型输出的实时影响、多会话批量暂停、turn 消费水位推进与性能基准；本切片不改变 N2–N5 未完成状态。

## 2026-12-20 F4++ 订阅/权益装配实施记录

本切片新增租户级订阅意图账本与有序翻译对账面，把订阅生命周期幂等翻译为既有预算根授信/降级命令；预算仍是唯一额度权威，不双记账、不新建 Cell 流。决策与接口契约见 07 §8.1.9（`D-ENT-1..4`），路线见 08。

- 新增 `src/entitlement` 纯领域（`Oly::core`+`Oly::cell`+`Oly::budget`）与 `src/entitlement_pg` PostgreSQL 适配器；新增迁移 `schema/0024_entitlement.sql`（3 张权威表 + 6 个触发器，要求迁移 23），只新增不改写历史迁移。
- 订阅按 `(tenant, unit, subscriber)` 唯一，`subscription_id` 由首次 `subscribe` 的完整 `CommandKey` 域分离派生；`subscribe` 创建 active rev1，已取消订阅复用同一 `subscription_id` 重新激活并替换 plan/amount/period；`upgrade`/`downgrade` 仅 active 且额度严格增/减（≥1），分别生成差额 grant/downgrade 翻译；`cancel` 为 active→cancelled 终态并生成全额 downgrade 翻译；每次变更 `revision+1`，`applied_revision` 仅按连续已应用翻译推进。
- 每次订阅变更同事务写订阅头、一条 pending 不可变翻译（动作/金额/账期/操作者/原命令 ID 与摘要/确定性 `budget_command`）与幂等回执；同命令同摘要重放返回当前头 + 原翻译并 `replayed=true`，异摘要/动作/操作者 `entitlement.identity_conflict`，COMMIT 无确定回复 `entitlement.commit_unknown` → `cell::UnknownCommit`；数据库触发器拒绝身份列改写、跳修订、非法迁移、无证据/跳序进度推进、翻译终态改写与删除/截断。
- 确定性预算命令：`budget_command` 高 6 字节时间戳沿用原订阅命令（保持签发窗口），后 10 字节由 `oly.entitlement.budget-command.v1` 对翻译 ID、动作与原命令哈希派生；预算 resource 用 `budget_control_stream_id(tenant)`、action 为 `budget.grant`/`budget.downgrade`、principal 为原订阅命令操作者；grant 的 `source_ref` 为 `entitlement:<subscription-ulid>:<revision>`。
- 对账 `apply` 不是 `CommandKey` 命令，按翻译逐条幂等：`prepare` 每订阅只选最早未应用的一条（按 `translation_id` 升序，`limit` 1..32，`retry_blocked` 把 blocked 重置为 pending 并清错误码），服务层逐条签发预算命令调用 `BudgetStore::grant_budget`/`downgrade_budget`；成功记录 `budget_entry_id` 并推进 `applied_revision`；确定拒绝把翻译记 blocked + 机器错误码（如 `budget.permission_denied`、`budget.insufficient_available`、`budget.period_state_conflict`）；预算 `budget.commit_unknown` 保持 pending 并报告 `unknown`；预算成功但记录完成失败/不确定同样可重试，下次以同一预算命令重放不重复入账。锁序为订阅行 `FOR UPDATE` → 翻译行 `FOR UPDATE` → 插入。
- 权限不另建角色表：通过公开 `BudgetStore::effective_permissions` 复用租户预算治理（读需预算 `read`，订阅写与 apply 需预算 `manage_periods`，owner 隐式）；翻译执行时预算事务再按记录的操作者校验当前权限，撤销后翻译 blocked 为 `budget.permission_denied`，恢复后 `retry_blocked` 可入账。
- 接入 `CellService`（`entitlement_store` 选项）、`api::CellGateway`（可选虚函数默认 fail closed）、`CellServiceGateway`、`server.cpp` REST 路由与 `server_main` 的 `OLY_ENTITLEMENT_DSN`/`OLY_ENTITLEMENT_POOL_SIZE`（1..16，默认 4，需同时配置 `OLY_BUDGET_DSN`）显式 opt-in；未配置任一时 fail closed 为 `entitlement.unavailable`。路由：`POST|GET /v1/cell/entitlement/subscriptions`、`GET .../subscriptions/{subscription}`、`POST .../subscriptions/{subscription}/upgrade|downgrade|cancel`、`GET .../subscriptions/{subscription}/translations`、`GET /v1/cell/entitlement/translations?status=&limit=&after_translation=`、`POST /v1/cell/entitlement/translations/apply`；写/apply 用 admin scope、读用 read scope；命令响应 201 新建/200 重放，apply 返回 `applied/blocked/unknown/truncated/items`。
- 脚本兼容：`provision_postgres_runtime_role.py` 门禁提升到迁移 24（`0024_entitlement`），订阅/翻译表 SELECT/INSERT/UPDATE 且无 DELETE，命令回执仅 SELECT/INSERT，三表均拒绝 DELETE/TRUNCATE；`verify_postgres_logical_backup.py` 预期迁移 1–24 与 3 张权益表空表核对；对应单元与真实 PG 脚本测试同步更新。
- **定向验证**：纯领域 `[entitlement]` 8 个用例/329 条断言通过（词汇/边界、确定性 ID 与预算命令、摘要字段敏感性、四类请求与行形状校验、生命周期迁移表）；真实 PostgreSQL `[integration][cell_pg][entitlement]` 5 个用例/1101 条断言通过（迁移 0024 门禁与 3 表/6 触发器、完整订阅生命周期与重放/冲突/重激活、翻译有序应用/blocked/retry_blocked/分页、并发完成与并发升级/降级串行化、直接 SQL 篡改与截断拒绝）；真实 HTTP+PG `[integration][api][cell][entitlement]` 3 个用例/647 条断言通过（grant→upgrade→downgrade→cancel→reactivate 根 limit 与 usage `reconciled` 对账、重放/冲突、预算治理授权/撤销后 blocked/恢复后 retry_blocked、scope 门禁、输入校验/错误映射、分页、未装配 fail closed）。
- **回归与脚本**：完整 Release CTest 18/18（325.26 s）通过（首轮发现测试以 ULID 字符串比较分页游标，而仓库 Crockford 编码非字节序保序，改为解析后比较 ULID 字节序并复验通过）；运行角色脚本 7/7（真实 PG，要求迁移 24）通过；逻辑恢复 9/9（真实演练迁移 1–24、3 张权益表空表核对、全行/schema/sequence 对比与负例）通过。
- 尚未覆盖：角色授予随订阅自动翻译、支付/发票/退款与按量计价、跨租户合并订阅、后台自动对账调度与订阅实时推送；本切片不改变 N2–N5 未完成状态。

## 2026-12-20 F4+++ 订阅角色授予自动翻译实施记录

本切片在 F4++ 订阅/权益装配之上增加第二条翻译账本：订阅头携带可选世界角色绑定，订阅变更时同事务追加一条不可变角色翻译，对账 `apply` 把它翻译为既有世界 `grant.issue`/`grant.revoke` 命令。世界 `WorldStore` 仍是唯一角色权威，不新建第二套授权写协议；预算翻译与角色翻译在同一 `apply` 中逐条对账、按 `kind=budget|role` 分别报告，不合并账、不共享顺序。决策与接口契约见 07 §8.1.10（`D-ENT-5..6`），路线见 08。

- 领域扩展：`EntitlementRoleBinding{world,role_name}`（世界为强类型 `WorldId`、角色名 1..64 小写 ASCII）、`EntitlementRoleTranslationAction(grant_role/revoke_role)`、`EntitlementRoleTranslation`（角色翻译 ID、订阅、修订、动作、world、角色名、principal、确定性 `grant_id`、状态、错误码、原命令 ID 与摘要、时间戳）；新增角色翻译列表/准备/完成请求与四个校验函数。`entitlement_role_translation_id_for(subscription,revision,action)` 由域分离 SHA-256 派生，`entitlement_role_grant_id_for(translation)` 取 `oly.entitlement.role-grant-id.v1` 哈希前 16 字节得到确定性 `world::GrantId`，保证同一意图重放/重试收敛到同一世界授权。
- schema `0025_entitlement_roles.sql`（只新增，要求迁移 24）：`entitlement_subscriptions` 增加 `role_world_id`/`role_name` 两列（合法角色绑定时两列同时非空或同时为空），新增 `entitlement_role_translations`（唯一 `(tenant, role_translation_id)`、唯一 `(tenant, grant_id)`、状态/证据 CHECK 约束、状态与修订索引）；2 个触发器保护角色翻译身份列不可变、状态单向推进与进度按序、拒绝 DELETE/TRUNCATE。至此权益体系共 4 张表（0024 的 3 张 + 0025 的 1 张）、8 个触发器（0024 的 6 个 + 0025 的 2 个），全程只新增不改写历史迁移。
- 订阅生命周期中的角色语义：首次 `subscribe` 携带绑定产生 `grant_role` 翻译；`upgrade`/`downgrade` 不改变绑定则不追加角色翻译；`cancel` 对当前有效绑定追加 `revoke_role` 翻译并引用原 grant ID；取消后 `subscribe` 重新激活并携带新绑定产生一条新的 `grant_role` 翻译（确定性 grant ID 与旧的不同）。角色翻译与预算翻译共用订阅修订号，但按各自账本独立推进已应用前缀。
- 对账 `apply` 在预算账本之后追加角色账本：`prepare_role_translations` 每订阅只选最早未应用的一条（按 `role_translation_id` 升序、`limit` 1..32、`retry_blocked` 把 blocked 重置为 pending 并清错误码，且要求同订阅更早修订均已 applied）；服务层用确定性 `grant_id` 签发世界 `grant.issue`/`grant.revoke`（命令身份每次重试新铸、效果收敛靠确定性 grant ID，不依赖陈旧命令键）；成功记 applied，确定拒绝记 blocked 并保存机器错误码（如 `world.no_delegation_authority`、`world.role_not_found`、`cell.permission_denied`），世界 COMMIT 不确定保持 pending 报 `unknown`。已存在 grant（`grant_exists`）或已撤销（`grant_already_revoked`）按幂等收敛为 applied。应用角色命令的 actor 是订阅记录的原操作者，世界事务内再按该操作者校验当前世界权限；因此被授权者若要以委托方式签发 grant，其角色需 `max_delegation_depth>=1`。
- 接入 `CellService`（`entitlement_store` 选项）、`CellGateway`、`CellServiceGateway`、`server.cpp` REST 路由与 `server_main`，无新增 DSN（复用 `OLY_ENTITLEMENT_DSN`）。新增路由：`GET .../subscriptions/{subscription}/role-translations`、`GET /v1/cell/entitlement/role-translations?status=&limit=&after_role_translation=`，读用 read scope；`apply` 响应新增 `role_items`，每条 item 带 `kind=role`、`role_translation`、`action`、`world`、`role_name`、`grant_id`、`status`、`error_code`。`world_service` 的 `IssueWorldGrantRequest` 增加可选显式 `grant_id`，供确定性收敛使用；未指定时仍按原 `CommandKey` 派生。
- 脚本兼容：`provision_postgres_runtime_role.py` 门禁提升到迁移 25（`0025_entitlement_roles`），角色翻译表 SELECT/INSERT/UPDATE 且无 DELETE、拒绝 TRUNCATE；`verify_postgres_logical_backup.py` 预期迁移 1–25 与 4 张权益表空表核对；对应单元与真实 PG 脚本测试同步更新。
- **定向验证**：纯领域 `[entitlement]` 10 个用例/472 条断言通过（新增角色绑定形状校验、确定性角色翻译/grant ID、摘要字段敏感性、角色列表/准备/完成请求校验、生命周期迁移表）；真实 PostgreSQL 8 个用例/1836 条断言通过（迁移 0025 门禁与角色表/触发器、角色翻译有序应用/blocked/retry_blocked/分页、身份列与状态篡改拒绝、并发完成串行化）；真实 HTTP+PG 4 个用例/1071 条断言通过（绑定订阅→世界 grant、升级/降级保留绑定、取消撤销、重新激活新绑定确定性 grant、缺失角色 blocked 后发布重试、受限操作者权限 blocked 后授予可委托角色重试、scope 门禁、输入校验、全局角色翻译分页）。`gate` 自扫 7 个用例/4118 条断言通过，新增 apply 的 `id_mutex` 参数按登记制补登为世界/场景服务同构的“ID 工厂短串行化”。
- **回归与脚本**：完整 Release CTest 17/18（334.36 s）——唯一失败分片 `oly.shard.0` 为并行 flaky（`test_api_e2e` 期望 202 得 409），单独按 shard 参数重跑 60 用例/1800 断言全部通过，与本次改动无关；运行角色脚本 7/7（真实 PG，要求迁移 25）通过；逻辑恢复 9/9（真实演练迁移 1–25、4 张权益表空表核对、全行/schema/sequence 对比与负例）通过。
- 尚未覆盖：支付/发票/退款与按量计价、跨租户合并订阅、后台自动对账调度、订阅实时推送、世界角色翻译的到期/委托链展开；本切片不改变 N2–N5 未完成状态。

## 2026-12-20 构建收敛、规范入口与仓库清理记录

**问题。** 12-20 05:15 的 configure 在 GBK 控制台下运行，CMake 把本地化 `/showIncludes` 前缀按 GBK 写入 `CMakeFiles/rules.ninja`。此后 `build/win-release` 无法再增量收敛：CP936 控制台下构建，依赖被记成不可解析的 GBK 路径，每次构建重编约 200 个对象（15:38–15:44 实测 202 个）；CP65001 控制台下构建，前缀与编译器的 UTF-8 输出不匹配，Ninja 回显全部依赖行并把 206 个对象记成 `#deps 0`，`ninja -n` 报 no work 但改头文件不再触发重编译（漏依赖）。本机 `VSLANG=1033` 不改变 `cl` 的前缀语言，起决定作用的是 configure 与构建各自所在控制台的代码页。

**修复与规范入口。** 新增 `scripts/build.py`：所有 configure / 构建 / 查询固定在同一环境（`vcvars64` → `chcp 65001` → `VSLANG=1033`），VS 按 `OLY_VS_INSTALL` → 构建缓存 → `vswhere -prerelease` 定位；`rules.ninja` 前缀非 UTF-8 时自动在固定环境下重配置；构建后要求干跑无待做且 `ninja -t deps` 中没有零依赖对象，否则删除零依赖对象重建一次，仍不收敛则退出码 2。`--check` 只校验，`--configure [--define NAME=VALUE]` 重配置，`--preset` / `--jobs` 选预设与并行度。构建方式、产物位置与清理纪律写入 AGENTS.md §2/§3/§5 与 README，08 中“完整构建后 `ninja -n` 为 no work”的表述同步更正。入口单测 20 例通过（`python -I -B -m unittest discover -s scripts -p test_build.py`，不调用编译器，含真实控制台代码页固定用例）。

**收敛验证（2026-12-20）。** 固定环境下重配置后 `rules.ninja` 前缀为 UTF-8。`python scripts/build.py --jobs 6` 检出 222 个零依赖对象（206 个来自旧前缀下的构建，其余 16 个为本次之前已存在）并删除重建：222 次编译、17 次链接，16:46:33–16:51:48（约 5 分钟）；随后 `--check` 连续两次 converged。依赖跟踪实证：`touch src/world/include/oly/world/world.hpp` 后 `--check` 报 105 步待做，恢复原时间戳后回到无待做；全依赖日志 310 条记录中零依赖 0 个、含 `oly-engine` 的 GBK 畸形路径 0 个，新编的 `server.cpp.obj` 记录 1606 条依赖。完整 Release CTest 18/18（223.60 s，`OLY_PG_DSN` / `OLY_PG_DEADLINE_DSN` / `OLY_PG_POOL_DSN` 三项显式启用）。日志见 `build/logs/converge-20261220-build.log` 与 `build/logs/ctest-20261220.log`。

**仓库清理（均为未跟踪且已忽略的文件，不涉及已跟踪内容与业务数据）。** 删除：仓库根目录 8 个 `.obj` / `.pdb`；`scripts/__pycache__/`；`build/` 顶层 244 个临时脚本、日志、输出与源码备份（`.py` 66、`.log` 93、`.txt` 41、`.bak` 15、`.bat` 14 等）；`build/win-release/` 顶层 89 个会话脚本/记录与 `tests/` 下 15 个测试日志；`build/agent-{a,b,c}-archive/`（12-12 源码备份）；`build/win-debug/`（3.1G，12-18 后未用）与 `build/rel-sym/`（1.1G，12-09 符号构建树）。`build/` 由 5.7G 降到 1.5G。保留待定：`archive/`（1.1M，11-29 / 12-05 改动前快照）与 `build/` 顶层 25 个 12-06/07 的旧 JSON 探针/回执输出；`.workbuddy/` 为工具数据未动。仓库外的测试集群 `D:/oly-test-pg` 未清理，本轮结束后已正常关停。

**构建入口 SDK 回退（2026-12-21）。** `scripts/build.py` 先在一个 `cmd.exe` 中运行 `vcvars64` 并捕获其环境（每个 configure / 构建 / 查询复用同一份环境，不再每条命令重启 vcvars）；当 `vcvars64` 无法通过 `reg.exe` 读取 Windows SDK（受限沙箱 / 精简镜像）时，回退为枚举 `%ProgramFiles(x86)%\Windows Kits\10` 中最新的完整版本，向 `INCLUDE`/`LIB`/`PATH` 追加 `ucrt`、`shared`、`um`（及 `winrt`）目录。已捕获环境的 SDK 不重复追加，无 Visual Studio 时仍沿用调用方环境。此前沙箱实测 `vcvars64` 只给出 MSVC 目录，编译报 `crtdbg.h` 不存在；回退后 `scripts/build.py` 在 `--jobs 4` 下正常增量编译并收敛。`test_build.py` 增至 28 例（新增 SDK 枚举、不完整版本跳过、已有 SDK 不重复、无 VS 继承环境）。

## 2026-12-21 F5+++ 导演消费游标实施记录

- **范围。** 在 F5+ 控制面与 F5++ turn 意图账本之上增加每会话消费水位：`director_cursors`（可变异步 head，未初始化 (0,0,0) 规范默认读不物化）、`director_cursor_commands`（不可变 ack 回执，记录该命令建立的水位与游标修订）、`director_injection_recalls`（召回绑定到一条具体注入）。schema `0027_director_consumption` 只新增（要求迁移 26）：3 表/7 触发器；`PostgresDirectorStore::open` 门禁提升到迁移 27（6 表检查不变，原 0023/0026 表约束不改写）。`src/director` 纯领域：`advance_director_cursor`（只前进、不越界、至少前进一个水位）、`digest_ack_director`（具名水位与存在性进入摘要，命令 nonce 不进摘要）、`digest_recall_director_injection` 与对应校验/请求/结果类型。`src/director_pg` 实现 `ack_cursor`/`get_cursor`/`list_pending`/`recall_injection`：锁序世界 `FOR SHARE` → 权限 `perm_director` → 回执查重 → 会话 `FOR UPDATE` → 游标行 → 回执插入（锁下二次查重），封存会话重放旧回执可用但新写 `director.session_sealed`，冻结/归档 `director.lifecycle_denied`；pending 单快照（会话 `FOR SHARE`），锚点不得低于游标；召回立即从 pending 排除。`CellService`/`CellGateway`/`CellServiceGateway`/HTTP 新增 `GET .../director/cursor`、`GET .../director/pending?limit=&after_turn_seq=&after_injection_seq=`、`POST .../director/ack`、`POST .../director/injections/{seq}/recall`，复用 `OLY_DIRECTOR_DSN`。
- **权限与 scope。** 读需 read scope + 世界 `perm_read_world`，写需 admin scope + `perm_director`；路径与 body 校验错误 400（`validation_failed`/`director.invalid_*`）、权限 403（`director.permission_denied`/`insufficient_scope`）、未知会话/注入 404（`director.session_not_found`/`director.injection_not_found`）、幂等与守卫冲突 409（`director.identity_conflict`/`director.cursor_*`/`director.injection_already_recalled`）、COMMIT 不确定 503 + `UnknownCommit`。
- **验证。** Release 构建收敛（`python scripts/build.py --jobs 4`）；纯领域 `[director]` 17 个用例/725 条断言、真实 PostgreSQL `[integration][cell_pg][director]` 8 个用例/2349 条断言、真实 HTTP+PG `[integration][api][cell][director]` 6 个用例/1692 条断言全部通过（新增 HTTP 用例覆盖游标/待消费读面、ack 重放与冲突、注入召回即时生效、封存/冻结与 scope 门禁）；gate 自扫 7 个用例/4118 条断言通过；脚本侧 `test_provision_postgres_runtime_role`、`test_verify_postgres_logical_backup`、`test_build` 共 44 例通过（4 例因未配置运行角色/恢复 DSN 跳过）；完整 Release CTest **18/18**（274.30 s，`oly.pg` 181.49 s）通过。
- **测试夹具修复。** 共享测试库已累积数千个分区（先前运行遗留 sealed 分区），世界/导演/权益 HTTP 测试此前用随机 `WorldId` 直接 `seed_world_owner`，有概率命中旧分区并触发 `cell_pg_fixture.hpp` 的 `"sealed" == "active"` 断言失败。新增 `next_unassigned_world`/`next_unassigned_world_with_tenant` 只抽取未分配分区，并在 `next_unassigned_stream`/`occupied_partitions` 中以普通解析填充占用表、去掉每行计分断言（避免共享库分区数把断言数放大到数万）。
- **本机测试注意事项（2026-12-21）。** 沙箱下 `reg.exe` 被拦截时 `vcvars64` 只给出 MSVC 目录，`scripts/build.py` 已通过文件系统 SDK 回退修复（见上节）。专用 PG 集群 `D:/oly-test-pg` 在 autovacuum 开启时曾出现子进程 `error code 487`（共享内存保留失败）导致 reinit 卡死；以 `-c autovacuum=off` 启动并在同一命令内完成启动→测试→`pg_ctl stop -m fast` 可稳定复跑；完整 CTest 约 275 s。
- **尚未覆盖。** 真正的运行时执行器消费 turn 驱动模型、注入转记忆、召回对模型输出的实时影响、世界级批量暂停/步进、消费水位性能基准；本切片不改变 N2–N5 未完成状态。

## 2026-12-22 F2+ 场景消息实时订阅实施记录

- **范围。** 在既有 `/v1/stream` WS 上新增 `subscribe_scene` / `unsubscribe_scene`（与 `subscribe_cell` 同一请求约定）：read scope → 场景键（tenant/world/scene）→ 租户配置 → `since_seq` → 每连接 64 个订阅上限 → 先挂扇出再读授权页 → 补发 → `sync` → 实时。新增纯领域 `src/scene/include/oly/scene/subscription.hpp` + `src/scene/src/subscription.cpp` 的 `SceneMessageFeed`：授权游标、已交付水位、缓冲 + 在途未写帧合计 ≤ 一页 REST 上界（256 条 / 256 KiB）、页必须严格接续游标（`invalid`）或越界（`overflow` 不接收本页任何一条），`observe_written` 按连接单调帧号释放配额；`max_scene_subscriptions_per_connection = 64`。无 schema 迁移、无新增 DSN、无脚本门禁变化。
- **服务端装配。** `src/api/src/server.cpp`：`SceneSub`（每订阅串行 drain，`wait_scene_progress` 在上一页未写完或队列触顶时让出 io 线程）、`try_enqueue_scene` 不触发 `drop_slow`、终态 `resync`（`slow_consumer`/`buffer_exceeded`）保留已入队帧、`publish_scene` 仅置 `pending` 由 drain 重读授权页、世界授权/角色/访客变更触发 `publish_scene_world` 让订阅在下一条投递前重检；`scene_fan_` 复用 `FanIndex` 弱引用索引，取消订阅与连接关闭释放。慢消费者停滞预算改为 `steady_clock` 500ms（原 1ms tick × 500 在 Windows 约 15ms 定时器粒度下会被拉长到数秒，导致慢消费者无法在预期窗口内收到 `resync`）。
- **测试修正。** 复核用例时修正两处测试自身问题：授权到期用例只发布了 5 条消息却按 6 条断言；慢消费者用例在 96 条 32 KiB 消息发布（约 0.44 s）后立即开始读取，尚未越过停滞预算，现于发布后停留 800ms 不读再从上次 seq 续订。修正后 9 个 WS HTTP 用例全部通过。
- **验证。** Release 构建收敛（`python scripts/build.py oly_tests --jobs 4`）；纯领域 `[scene]` 10 个用例/597 条断言、真实 PostgreSQL 5 个用例/1312 条断言、真实 HTTP+PG 9 个用例/3321 条断言（含 6 个 WS 订阅端到端用例）通过；gate 自扫 7 个用例/4148 条断言通过；完整 Release CTest **18/18**（290.72 s，`oly.pg` 195.34 s）通过。脚本门禁未变（无迁移）。
- **尚未覆盖。** 跨 Cell/跨分区扇出、消息审核与保留清理、订阅/慢消费者指标、容量与性能基准；本切片不改变 N2–N5 未完成状态。

## 2026-12-22 F5++++ 导演注入转记忆实施记录

- **范围。** 在 F5+ 导演控制面、F5++ turn 账本、F5+++ 消费游标之上，把已提交注入接入 F3 记忆作用域与检索：每条注入在同一事务追加一条 `director_memory_translations` pending 行，显式 `apply` 把 pending 翻译经既有 F3 `memory.revision.put` 物化为注入主体的 episode 候选 revision（`owner = persona = 注入操作者`，`session = 注入所在会话`）。导演账本不直接写记忆表、不修改注入/时间线 `committed_seq`/事实、不消费注入/召回，不新增后台调度或模型调用；复用 `OLY_DIRECTOR_DSN` 与既有 `OLY_MEMORY_DSN`，无新增环境变量。
- **确定性身份与 schema 0028。** `translation_id = SHA-256("oly.director.memory-translation-id.v1" || injection_id)` 前 16 字节；`memory_id = SHA-256("oly.director.memory-id.v1" || translation_id)` 前 16 字节；`memory_command` 取原注入命令前 6 字节 ULID 时间戳前缀再接 `SHA-256("oly.director.memory-command-id.v1" || translation_id || injection_command)` 前 10 字节，使重试/重放收敛到同一记忆命令且保留原时间窗。`schema/0028_director_memory.sql` 只新增（要求迁移 27）：1 表（唯一 `(tenant, world, session, injection_seq)`、唯一 `(tenant, memory_id)`、注入/会话外键、状态/证据 CHECK）与 2 触发器（行守卫：仅 pending 插入、身份列不可变、applied 终态、时间单调、合法状态转换、禁止 DELETE；语句守卫：禁止 TRUNCATE）；`PostgresDirectorStore::open` 门禁提升到迁移 28（10 张导演表检查）；0023–0027 结构不改写。
- **有序对账与失败语义。** `PostgresDirectorStore` 新增 `list_memory_translations`/`prepare_memory_translations`/`complete_memory_translation`：注入插入同事务写 pending 翻译；`prepare` 按 `translation_id` 升序取 tenant 范围内 active 世界且 actor 按 DB 当前时间持 `perm_director` 的行（limit 1..32，联表取注入正文并 `FOR UPDATE` 翻译行，`retry_blocked` 重置 blocked 为 pending）；`complete` 行锁记录 applied（candidate revision/applied_at）或 blocked（机器错误码），同证据重放 `replayed=true`，异证据 `director.state_conflict`，applied 拒绝再改。`CellService::apply_director_memory_translations` 构造 `MemoryScope` 与 episode `MemoryRevisionInput`（正文、注入时间、confidence 1.0、importance 0.5、decay_half_life 0、source_seq=注入 seq、inducer=`director.inject.v1`），用确定性命令身份签发既有记忆写入：成功记 applied；`memory.commit_unknown` 保持 pending 计 `unknown`；确定拒绝折叠为 `^[a-z0-9_.]{1,96}$` 机器错误码记 blocked；完成回执失败同样报 unknown。已 applied 不再入选，重复 apply/retry_blocked 不重写记忆。
- **HTTP 与 scope。** `POST /v1/cell/director/memory-translations/apply`（admin scope，可选 body `limit` 1..32、`retry_blocked` bool，响应 `{tenant,state:"reconciled",applied,blocked,unknown,truncated,items}`）与 `GET /v1/cell/worlds/{world}/timeline/sessions/{session}/director/memory-translations?status=&limit=&after_translation=`（read scope，世界 `perm_read_world`，响应 `{tenant,world,translations,truncated}`）。缺导演存储 `director.unavailable`（503），缺记忆存储 `memory.unavailable`（503），非法输入 400，权限 403，未知翻译 404，状态冲突与守卫错误 409。
- **验证。** Release 构建收敛（`python scripts/build.py oly_tests --jobs 4`）；纯领域 `[director]` 19 个用例/823 条断言（新增 2 个用例/98 条，覆盖确定性 ID 派生与敏感性、行/请求校验）；真实 PostgreSQL `[integration][cell_pg][director]` 9 个用例/2748 条断言（新增 1 个用例，覆盖注入同事务 pending 与重放去重、权限/冻结/过滤、applied 幂等与冲突、blocked 重试重置、直接 SQL 篡改/删除/截断拒绝与 CHECK）；真实 HTTP+PG `[integration][api][cell][director]` 8 个用例/2287 条断言（新增 2 个用例，覆盖 apply→F3 记忆读回/召回、隐私 scope 隔离、分页、重复 apply 不重复物化、冻结世界拒写、scope/输入校验及缺记忆存储 fail closed）；gate 自扫 7 个用例/4148 条断言通过；运行角色脚本 7/7（要求迁移 28，`director_memory_translations` SELECT/INSERT/UPDATE 无 DELETE/TRUNCATE）与逻辑恢复 9/9（迁移 1–28、新表空表核对）通过；`test_build.py` 28 例通过；完整 Release CTest **18/18**（179.51 s，`oly.pg` 119.64 s）通过。
- **验收中修正的测试/门禁假设。** 0028 的 applied 终态拒改探针需加 `WHERE status='applied'`（否则先命中 pending→pending 转换拒绝）；新增外键使 `director_injections` 单表 `TRUNCATE` 先被 PostgreSQL FK 检查拒绝（既有守卫测试改为断言 `foreign key constraint`，并保留新表截断守卫断言）；逻辑恢复脚本测试的空表预期清单加入 `director_memory_translations`；HTTP 分页证据按 `translation_id`（域分离哈希）排序而非注入序号，测试改为按确定性 ID 识别两侧并断言对应字段。
- **尚未覆盖。** 后台自动对账调度、模型直接消费导演记忆、注入编辑/撤回、记忆遗忘/合并策略与性能基准；本切片不改变 N2–N5 未完成状态。

## 2026-12-22 F5+++++ 世界级批量导演控制实施记录

- **范围。** 在 F5+ 控制面与确定性导演命令之上增加显式有界批量控制：一条签名命令在单事务内对同一世界 1..32 个唯一会话执行 pause/resume/step，逐会话走既有状态机并生成确定性逐会话命令 ID，记录不可变批次回执与逐会话结果状态快照。批次不修改时间线 `committed_seq`/事实/注入/召回/游标/记忆翻译，不隐式选取世界全部会话，不跨世界/跨租户，不做批次撤销、自动重试或推送；复用 `OLY_DIRECTOR_DSN`，无新增 DSN。
- **schema 0029 与触发器。** `director_batches`（主键 `(tenant_id,batch_id)`、唯一 `(tenant_id,command_id)`、world 外键、动作形状 CHECK、`session_count` 1..32）与 `director_batch_items`（主键 `(tenant_id,batch_id,ordinal)`、唯一 `(tenant_id,batch_id,session_id)` 与 `(tenant_id,command_id)`、world/session 外键、完整状态快照列与 shape CHECK）。6 个触发器：批次/条目行守卫拒绝 UPDATE/DELETE；条目插入校验父批次存在、世界一致、ordinal 范围、变更后 mode/steps 与批次动作一致；两表截断守卫；两表各一个延迟约束触发器在 COMMIT 强制恰有 `session_count` 条条目。`PostgresDirectorStore::open` 门禁提升到迁移 29（12 张导演表检查），0023–0028 结构不改写。
- **领域与事务语义。** 动作 `pause/resume/step` 对应 `director.batch_pause/resume/step`；`batch_id` 域分离派生（完整 CommandKey 字段），逐会话 `command_id` 沿用批次命令 ULID 时间戳前 6 字节 + 域分离 SHA-256 前 10 字节（batch_id+session）。摘要把唯一条目按 16 字节 ID 升序规范化后作为单个 `sessions` 字段计入，因此请求顺序不影响摘要/锁序/存储顺序，重复/空/超 32/nil 会话被拒绝。事务锁序世界 `FOR SHARE`（active）→ actor `perm_director` → `INSERT ... ON CONFLICT DO NOTHING RETURNING 1` 批次回执；冲突则读取原批次核对 world/actor/action/mode/step_count/digest/session_count，精确一致返回原快照 `replayed=true`，否则 `director.identity_conflict`。新批次按规范序逐个锁定会话与状态行（`FOR UPDATE`）、执行既有迁移、持久化状态、写条目；任一目标失败整笔回滚。读取需世界 `perm_read_world`，`get_batch` 返回不可变批次+有序条目快照，`list_batches` 按 `batch_id` 哈希序键集分页（1..64，默认 64）。
- **HTTP 装配。** `POST /v1/cell/worlds/{world}/timeline/director/batches`（admin scope，body `{command, action, sessions, mode?, n?}`，201 新建 / 200 重放，`state:"batched"`，`effect:{batch,items:[{batch_id,ordinal,session,command,state}]}`）、`GET .../timeline/director/batches?limit=&after_batch=`（read scope，`{batches,truncated}`）、`GET .../timeline/director/batches/{batch}`（read scope，`{batch,items}`）。错误映射沿用导演域：`director.batch_not_found` 404；批次/条目不可变、不完整、转换冲突 409；输入与 scope/permission 门禁 400/403；缺存储 503 `director.unavailable`。
- **验证。** Release 构建收敛（`python scripts/build.py oly_tests --jobs 4`）；纯领域 `[director]` 21 个用例/942 条断言、真实 PostgreSQL `[integration][cell_pg][director]` 10 个用例/3255 条断言、真实 HTTP+PG `[integration][api][cell][director]` 9 个用例/2693 条断言通过；gate 自扫 7 个用例/4148 条断言通过；运行角色脚本 7/7（要求迁移 29，两张批次表仅 SELECT/INSERT，拒绝 UPDATE/DELETE/TRUNCATE）与逻辑恢复 9/9（迁移 1–29、两张批次表为空表）通过；完整 Release CTest **18/18**（233.52 s，`oly.pg` 133.22 s）通过。
- **验收中修正的假设/现象。** 规范摘要不允许重复字段名，故会话集合编码为单一 `sessions` 字段（按规范顺序拼接 16 字节 ID）；`director_batches` 单表 TRUNCATE 先被条目外键拒绝（测试断言外键拒绝，条目表截断守卫单独实测）；批次按规范排序逐目标执行且整体回滚，错误码取决于首个失败目标（测试用单目标构造未知/封存错误）；`seed_session(sealed)` 保持既有夹具语义。`director_memory_translations` 的 migrated fixture 继续作为迁移链前缀保留。
- **尚未覆盖。** 世界全部会话自动选择/游标、跨世界或跨 Cell 批次、批次撤销/后台重试、批量指令实时推送与性能基准；本切片不改变 N2–N5 未完成状态。

## 2026-12-22 F4+ 预留到期收束实施记录

- **范围。** 在 F4 预算会计与边界增量之上为预留增加显式 TTL 租约语义与有界到期收束：`expiry_policy=manual|lease`（默认 manual）；只有 lease 预留（必须 `expires_at_ms`）在数据库时间达到截止点后可通过显式 `budget.expire` 命令终结为 `expired` 并释放在途 `reserved`，写不可变 `expire` 分录与幂等回执。manual 预留的既有 `expires_at_ms` 仍只是信息字段，永不被自动回收；expiry 不证明上游外部效果未发生，不替代 settle/release，不做支付/发票/按量计价、跨 Cell 租约或外部时钟协调；不改变 N2–N5 未完成状态。
- **schema 0030 与触发器。** `budget_reservations` 加 `expiry_policy`（CHECK manual/lease 且 lease 必有截止点）；状态约束扩为 `reserved|settled|released|expired`；替换 `guard_budget_reservation` 使 policy 不可变且只允许 reserved→settled/released/expired；`budget_entries.kind` 扩为含 `expire`；新增 `budget_reservations_lease_due` 部分索引；`0030_budget_reservation_expiry.sql` 只新增（要求迁移 29，`PostgresBudgetStore::open` 门禁 30，预算 8 表不变）。
- **领域与存储。** 新动作 `budget.expire` 与 `digest_expire_budget`/`validate_expire_budget_request`；reserve 摘要保持 manual 向后兼容（默认不加字段），显式 lease 才把 `expiry_policy` 计入摘要。`PostgresBudgetStore::expire` 在 spend 权限、period open 不设限（closing 仍可收束）、node→reservation 锁序下校验 reserved/lease/`expires_at_ms <= DB now`，释放 reserved、保持 consumed/limit/allocated_out，写 `expire` 分录与回执；重放/冲突/`budget.commit_unknown`→`cell::UnknownCommit` 与既有命令一致。`list_due_reservations` 以 DB 当前时间按 `(expires_at_ms, reservation_id)` 返回有界到达期租约（limit 1..256，`truncated`）。
- **服务/HTTP/worker。** CellService/CellGateway/CellServiceGateway 新增 expire 与 due 查询；HTTP 新增 `POST /v1/cell/budget/periods/{unit}/{period}/reservations/{reservation}/expire`（admin scope，201/200，`state:"expired"`，`effect:(reservation,node,entry)`）与 `GET /v1/cell/budget/due-reservations?unit=&limit=`（read scope）；`reserve` body 可选 `expiry_policy`、预留 JSON 增加 `expiry_policy`。`app::BudgetExpiryWorker` 是固定线程有界收束组件（batch 1..256、interval 1..3600000ms、显式 tenant/unit/actor），`run_once` 逐条经 CellService 签发新 `budget.expire` 命令并区分 expired/replayed/skipped/unknown/failed，`stop()` join；`oly-server` 在 `OLY_BUDGET_EXPIRY_ACTOR`+`OLY_BUDGET_EXPIRY_UNIT` 显式设置时启用（要求 `OLY_BUDGET_DSN`，可选 LIMIT 默认 32/INTERVAL 默认 1000），线程预算登记 `budget_worker`，停止时先停 worker；无配置保持关闭。
- **验证。** Release 构建收敛（`python scripts/build.py oly_tests --jobs 4`）；纯领域 `[budget]` 20 个用例/1043 条断言（新增到期策略/状态/分录词表、expire 摘要与校验、due 页校验）、真实 PostgreSQL `[integration][cell_pg][budget]` 15 个用例/4121 条断言（覆盖真实 PG 到期、manual 拒绝、未到期/越权、重放/冲突、closing 可到期、usage 对账、直接 SQL 篡改拒绝及 worker run_once/后台线程）、真实 HTTP+PG `[integration][api][cell][budget]` 4 个用例/1171 条断言通过；gate 自扫 7 个用例/4178 条断言通过（登记 worker 固定线程/短临界区锁）；运行角色脚本 7/7（要求迁移 30，无新表沿用预算授权）与逻辑恢复 9/9（迁移 1–30）通过；完整 Release CTest **18/18**（160.08 s，`oly.pg` 128.50 s）通过。
- **验收中修正的假设/现象。** 为兼容既有 F4 回执，reserve 摘要只在显式 `lease` 时加入 `expiry_policy` 字段（默认 manual 原摘要不变）；lease 创建要求截止点严格晚于 DB 当前时间，到期测试使用新鲜 DB 时钟 + ≥500ms 截止点与 650ms 等待（避免夹具启动时钟陈旧导致 `invalid_expiry`）；到期守卫拒绝改写 `expiry_policy` 或重写终态行，直接 SQL 探针断言 `reservation_immutable`/`reservation_final`；`expire` 在 period closing 仍允许（与 settle/release 一样），只在既无 reserved 时才可 close 的既有规则不变。
- **尚未覆盖。** manual 预约过期语义、上游外部效果与租约到期的显式对账、跨 Cell/分区租约、多 worker 协调/租约抢占和外部时钟；本切片不改变 N2–N5 未完成状态。

## 2026-12-22 F4++ 权益后台自动对账调度实施记录

- **范围。** F4++/F4+++ 的翻译对账此前只能由调用方显式调用 `apply` 推进。本切片复用既有后台 worker 模式增加固定线程、有界周期调度：每个 tick 调用一次既有 `CellService::apply_entitlement_translations`，同时推进预算翻译（确定性预算命令 → `budget.grant`/`budget.downgrade`）与角色翻译（确定性世界 grant ID → `world.grant.issue`/`revoke`）。不新增 schema、路由或写入协议，不改变翻译状态机、权限检查或 `UnknownCommit` 语义；不做多 worker 租约/抢占、跨租户并行调度、blocked 退避告警、支付/发票/按量计价或订阅实时推送。
- **worker 契约。** `app::EntitlementReconcileWorker`（`src/app/include/oly/app/entitlement_reconcile_worker.hpp`、`src/app/src/entitlement_reconcile_worker.cpp`）以显式 `(tenant, actor, batch_limit 1..32, interval 1..3600000ms, retry_blocked)` 构造；`run_once()` 在 tick 互斥内调用 `apply`，直接报告 `budget_items`/`role_items`/`applied`/`blocked`/`unknown`/`truncated`，服务缺失或批次准备失败置 `failed=true` 并带机器 `error_code`（缺服务 `entitlement.unavailable`）。默认 `retry_blocked=false` 仅处理 pending 行；显式 `true` 才重置 blocked 重试。后台线程启动立即 tick 一次后按间隔唤醒，`start()` 重复启动返回 `entitlement.worker_started`，`stop()` 幂等 join；预算/世界 COMMIT 未知保持 pending，由下一 tick 以同一确定性意图收敛，worker 不盲重发。
- **server 装配。** `oly-server` 仅在设置 `OLY_ENTITLEMENT_RECONCILE_ACTOR`（非 nil principal ULID）时装配 worker，要求 `OLY_ENTITLEMENT_DSN` 与 `OLY_BUDGET_DSN`（apply 依赖两个权威存储）及合法 `OLY_CELL_TENANT`；可选 `OLY_ENTITLEMENT_RECONCILE_LIMIT`（默认 8 = `default_entitlement_translation_batch`，1..32）、`OLY_ENTITLEMENT_RECONCILE_INTERVAL_MS`（默认 1000，1..3600000）、`OLY_ENTITLEMENT_RECONCILE_RETRY_BLOCKED`（0/1，默认 0）。任一相关变量设置而缺 actor/DSN 或值非法均启动失败；未编译 worker 的二进制设置这些变量同样 fail closed；停机在 `Server::stop` 前先 stop worker。线程预算表新增 `entitlement_worker` 行。
- **新增测试。** `tests/unit/test_entitlement_reconcile_worker.cpp` 真实 PG 用例：选项边界与非法值、预算 1000+300 双翻译一次 tick 后根 limit=6300 且角色 A grant 生效、缺失角色 B 记 blocked；发布角色后默认 worker 跳过 blocked，`retry_blocked=true` 重试应用且世界 grant ID 等于 `entitlement_role_grant_id_for(role_translation_id_for(...))`；取消同 tick 应用 downgrade+revoke、升级应用差额；后台线程收敛新订阅并验证重复 start 拒绝与干净 stop。
- **验证。** Release 构建收敛（`python scripts/build.py oly_tests oly-server --jobs 4`）；纯领域 `[entitlement]` 11 个用例/484 条断言、真实 PostgreSQL `[integration][cell_pg][entitlement]` 9 个用例/2377 条断言、真实 HTTP+PG `[integration][api][cell][entitlement]` 4 个用例/1175 条断言通过；gate 自扫 7 个用例/4208 条断言通过（登记 `entitlement_reconcile_worker.cpp` 的 `std::thread`/`std::mutex`/`std::condition_variable`/`std::lock_guard`/`std::unique_lock`）；运行角色脚本 7/7 与逻辑恢复 9/9（迁移 1–30）通过；完整 Release CTest **18/18**（146.00 s，`oly.pg` 124.20 s）通过。
- **验收中修正的假设/现象。** worker 测试用 `next_unassigned_world_with_tenant` + `seed_world_owner` 构造独立世界分区并以 owner 作为预算首调用者建立预算治理所有权；角色策略通过直接插入 `world_roles`（revision 1）发布，缺失时角色翻译确定拒绝为 `world.role_not_found` 并记 blocked，发布后 `retry_blocked` 才能应用；`apply` 的 `applied`/`blocked`/`unknown` 计数同时汇总预算与角色两个账本，worker 不重复计数而按 `items.size()`/`role_items.size()` 分列。
- **尚未覆盖。** 多 worker 租约/抢占、跨租户并行调度、blocked 退避/告警指标、翻译到期/撤销的独立周期策略、支付/发票/按量计价与订阅实时推送；本切片不改变 N2–N5 未完成状态。

## 2026-12-23 F2++ 场景消息治理实施记录

- **范围。** F2 场景消息是不可变追加日志，缺少授权隐藏与保留期限。本切片在不改删任何消息事实的前提下增加每场景消息治理：`hide`/`restore` 追加不可变审核事件，场景保留策略以不可变修订追加并由数据库当前时间在读时判定过期；`hidden`/`expired` 不写回消息行，审计与证据完整保留。不做内容编辑、物理清理/后台 worker、申诉/二审、跨 Cell 扇出或跨场景批量审核；不新增后台线程或 DSN。
- **权限与领域词汇。** 世界权限新增 `perm_moderate_scenes = bit15`（纳入 `all_world_permissions`，已定义合法位 8..15，owner 隐式，访问者能力不含）；`WorldStore`/世界服务沿用既有版本化角色、授权、委托与撤销。`src/scene/id.hpp` 新增 `min_scene_message_retention_ms=100`、`max_scene_message_retention_ms=315360000000`、`max/default_scene_moderation_page_rows=64`、`valid_scene_message_retention_ms`、`valid_scene_moderation_reason`（空或标题式可打印 UTF-8 ≤200 字节）；`scene.hpp`/`scene.cpp` 新增 `SceneMessageState(visible/hidden/expired)`、`SceneModerationAction(hide/restore)` 及解析/名称函数，`SceneMessageView` 增 `state`，新增 `SceneMessageModerationView`/`SceneModerationPage`/`SceneRetentionPolicyView`/`SceneMessageModerationResult`/`SceneRetentionResult`；`SceneStore` 端口新增 `moderate_scene_message`/`set_scene_message_retention`/`get_scene_message_retention`/`list_scene_message_moderation`，`list_scene_messages` 增 `bool include_hidden`。
- **schema 0031 与触发器。** `scene_message_moderation_events`：PK `(tenant,world,scene,seq,revision)`、UNIQUE `(tenant,world,scene,command_id)`、FK `(tenant,world,scene,seq)`→`scene_messages ON DELETE RESTRICT`、`seq>0`/`revision>0`、`action IN ('hide','restore')`、`reason` 长度 ≤200 字节且无 `[[:cntrl:]]`；`scene_message_retention_policies`：PK `(tenant,world,scene,revision)`、UNIQUE `(tenant,world,scene,command_id)`、FK→`scenes ON DELETE RESTRICT`、`retention_ms = 0 OR BETWEEN 100 AND 315360000000`。`guard_scene_governance_immutable` 拒绝两表 UPDATE/DELETE；两表 `BEFORE TRUNCATE` 复用 `guard_scene_truncate`（共 4 触发器）。`schema/0031_scene_message_governance.sql` 只新增迁移（要求迁移 30，迁移行 31），不修改 0018 既有场景/消息表或约束。
- **存储语义。** `PostgresCellStore` 新增 `require_scene_governance_schema`（每治理事务检查迁移 31，缺则 `scene.schema_upgrade_required` 503）与 `require_scene_moderator_access`（世界 `perm_moderate_scenes`）。`moderate_scene_message`/`set_scene_message_retention` 锁序：世界分区 guard `ACTIVE(epoch)`（`lock_scene_partition`）→ 场景行 `FOR UPDATE` → 校验 active 场景与权限 →（审核时）校验消息存在 → 按 `(scene, command_id)` 查重（同摘要重放原行 `replayed=true`，异摘要 `scene.identity_conflict`）→ 最新审核动作重复则 `scene.moderation_conflict` → 修订递增插入；消息缺失 `scene.message_not_found`。`get_scene_message_retention` 缺省返回 revision 0 默认视图不物化行；`list_scene_message_moderation` 要求消息存在、按 `revision` 升序 keyset（`limit` 1..64、`after_revision`）并 `limit+1` 判 `truncated`；`list_scene_messages` 用 LATERAL 取最新审核动作 + 最新保留策略，普通读过滤 hidden 与 `created_at_ms <= DB now - retention_ms`，`include_hidden=true` 先校验 `perm_moderate_scenes` 并输出每条有效 `state`（hidden 优先于 expired）。治理操作不写 Cell 事实/流头/回执；冻结/归档世界或场景拒写（`lifecycle_denied`）可读并保留原证据重放。
- **服务与 HTTP 装配。** `CellService` 新增 `moderate_scene_message`/`set_scene_retention`/`get_scene_retention`/`list_scene_message_moderation` 与命令名 `scene.message.moderate`/`scene.retention.set`，按操作/场景键/seq/action/reason 或 retention 生成规范摘要与 `CommandKey`；`CellGateway` 虚拟方法默认 fail closed，`CellServiceGateway` 转换。HTTP 新增 `GET /v1/cell/worlds/{world}/scenes/{scene}/governance`（read scope）、`POST .../scenes/{scene}/retention`（admin scope，`{command, retention_ms}`，201/200 `state:"retention_set"`）、`POST .../scenes/{scene}/messages/{seq}/moderation`（admin scope，`{command, action: hide|restore, reason?}`，201/200 `state:"moderated"`）与 `GET .../scenes/{scene}/messages/{seq}/moderation?limit=&after_revision=`（read scope）；`GET .../messages` 接受 `include_hidden=0|1`；错误映射 `scene.message_not_found` 404、`scene.moderation_conflict`/`scene.revision_exhausted`/`scene.governance_immutable` 409、非法输入 400、`scene.page_bound_invalid` 413、`scene.schema_upgrade_required` 503。
- **脚本与夹具。** `world_pg_fixture.hpp` 迁移列表追加 `0031_scene_message_governance`；`provision_postgres_runtime_role.py` 门禁提升到迁移 31，两张治理表列入 append-only 表仅授 SELECT/INSERT 并拒绝 UPDATE/DELETE/TRUNCATE，其余场景表仍无 DELETE（仅 `scene_presence` 允许）；`verify_postgres_logical_backup.py` 预期迁移 1–31 与两张新表空表核对；对应单元/真实 PG 脚本测试同步更新（拒绝语句含两表 UPDATE/DELETE/TRUNCATE 与 `scene_messages` DELETE）。
- **验证。** Release 构建收敛（`python scripts/build.py oly_tests --jobs 4`）；纯领域 `[scene]~[integration]` 11 个用例/631 条断言（新增治理词汇/边界用例）、真实 PostgreSQL `[integration][cell_pg][scene]` 6 个用例/1801 条断言、真实 HTTP+PG `[integration][api][cell][scene]` 10 个用例/3863 条断言、`[world]~[integration]` 10 个用例/2076 条断言（权限位 15 与已知位边界）通过；gate 自扫 7 个用例/4208 条断言通过；运行角色脚本 7/7（要求迁移 31）与逻辑恢复 9/9（迁移 1–31、两张治理表空表）通过；完整 Release CTest **18/18**（185.00 s，`oly.pg` 124.71 s）通过。
- **验收中修正的假设/现象。** 真实 PG 用例最初在授权/发布角色/授予世界角色之前捕获控制流事实数，这三步各自向世界控制流追加事实（2→5），断言失败；将基线捕获移到权限装配完成之后，治理操作本身仍保持事实数不变。测试以数据库时间 + 250ms 保留窗等待 300ms 验证到期过滤与 `expired` 状态，随后禁用保留（revision 2）恢复可见。
- **尚未覆盖。** 跨 Cell 审核传播/扇出、申诉/二审与审核者角色细分、物理清理/归档存储或后台清理 worker、按消息/主体细分的保留策略、审核指标与性能基准；本切片不改变 N2–N5 未完成状态。

## 当前状态

| 阶段 / 切片 | 当前事实 | 尚未完成的边界 |
|---|---|---|
| N0 | 完整实体键、稳定虚拟分区、命令身份、事务/schema/端口与真实 PostgreSQL 适配器已实现并验证 | 不代表后续阶段已完成 |
| N1 · CellService / API | `1450db8` 已提交真实 PostgreSQL → CellService → HTTP/WS 纵向切片；受理条数/字节额度（0012/0014）、原子发放与在线重构/退役（0015）、受控/管理代取消、最小权限运行组角色发放脚本（含真实 LOGIN 继承验证）、只读积压/计数审计（CLI schema 3）、期限收束端口/独立 worker 入口（0016）及 Cell PG 同语义基准入口已验收 | `oly-server`/统一编排集成与默认启用/告警待接、历史积压排空（只读核对已提供）、控制命令保留容量、正式双角色服务部署与连接冒烟、生产入口装配、跨 Cell 路由与同语义容量对比基线 |
| N1 · 固定费用 | FixedPricingPolicy、费用摘要与完整命令 ticket、append/member 同 batch reserve+settle 已接入；窗口可选 `text_task` 固定费支持纯文本任务受理预留、fresh 安装一次结算/释放及无证据取消/到期释放；OLY_CELL_PRICING_FILE 启动配置已有检查 | 已提交并通过定向真实 PG 验收；genesis 不收费，不构成 admission quota、可变 usage 计费、外部未知效果对账或跨分区总额度保证 |
| F2+ · 场景消息实时订阅 | `src/scene` 的 `SceneMessageFeed` + `/v1/stream` WS `subscribe_scene`/`unsubscribe_scene`：授权页补发→`sync`→实时、每投递重检访问、每连接 64 上限与重订阅替换、有界缓冲（256 条/256 KiB）与墙钟 500ms 慢消费者 `resync`、`unsubscribe`/断连释放 已落地并定向验收：`[scene]` 10/597、真实 PG 5/1312、HTTP+WS 9/3321、gate 7/4148；完整 CTest 18/18（290.72 s） | 跨 Cell 扇出、审核与保留清理、订阅指标与性能基准；不影响 N2–N5 未完成状态 |
| F2 · 场景/共处/在场 | schema 0018 与 `src/scene` 已落地；真实 PG/HTTP 覆盖控制面、心跳/TTL/并发/重放、访客隔离、消息序号/分页与事实流不变性；`[scene]` 13/2,709、`[world]` 19/5,050 通过 | 场景消息实时广播/WS 订阅扇出、跨 Cell/分区搬迁、审核与历史清理、端到端性能基准；不改变 F3–F5、N4–N5 未完成状态 |
| F3 · 记忆作用域与检索 | `src/memory` scoped 引擎、schema 0019、`src/memory_pg`、CellService/HTTP 已落地并定向验收：`[memory_scope]` 7/251、真实 PG 6/850、HTTP 1/186；完整 Release CTest 18/18（159.07 s）；运行角色脚本 7/7、逻辑恢复 9/9（迁移 1–19） | 持久谱系/F5 分叉、物理擦除/保留/遗忘、旧事件批量迁移工具、跨 Cell 搬迁与生产容量/SLA；不影响 N4–N5 未完成状态 |
| F4 · 预算会计与治理 | `src/budget` 纯领域、schema 0020、`src/budget_pg`、CellService/HTTP 已落地并定向验收：`[budget]` 19/884、真实 PG 11/2421、HTTP 2/538；脚本 7/7 + 逻辑恢复 9/9（迁移 1–20） | 跨 Cell 划拨、订阅/权益正式装配、周期报表、预留到期收束、性能基准；不影响 N2–N5 未完成状态 |
| F4+ · 跨子树划拨/预留审计/报表 | schema 0022、`transfer`/`list_reservations`/`period_report`、HTTP `transfers`/`reservations`/`report` 与 `budget_reclaimable` 修正已落地并验收：`[budget]` 19/973、真实 PG 13/3105、HTTP 3/823；完整 CTest 18/18（316.90 s）；脚本 7/7 + 逻辑恢复 9/9（迁移 1–22） | 跨 Cell 搬迁/导入导出协议、订阅/权益装配、预留到期后台收束、预算容量/性能基准；不影响 N2–N5 未完成状态 |
| F4+ · 预留到期收束 | `9406bd3` 已提交：schema 0030（无新表，迁移 30，门禁 30）、`expiry_policy=manual|lease`、到期终态 `expired` 释放 `reserved`、不可变 `expire` 分录与回执、`list_due_reservations`/HTTP expire/due、`app::BudgetExpiryWorker` 与 `oly-server` 显式装配；`[budget]` 20/1043、真实 PG 15/4121、HTTP 4/1171、gate 7/4178；完整 CTest 18/18（160.08 s，`oly.pg` 128.50 s）；运行角色 7/7 与逻辑恢复 9/9（迁移 1–30） | manual 过期、上游效果对账、跨 Cell/分区租约、多 worker 协调/外部时钟与性能基准；不影响 N2–N5 未完成状态 |
| F4++ · 权益后台自动对账调度 | `7374ccd` 已提交：复用既有 worker 基建，`app::EntitlementReconcileWorker` 固定线程有界周期调用 `apply_entitlement_translations`（预算翻译 + 角色翻译双账本）、`run_once` 报告 budget_items/role_items/applied/blocked/unknown/truncated/failed+error_code、`retry_blocked` 显式 opt-in、`oly-server` 仅 `OLY_ENTITLEMENT_RECONCILE_ACTOR` 显式装配（需 `OLY_ENTITLEMENT_DSN`+`OLY_BUDGET_DSN`，可选 LIMIT 默认 8/INTERVAL_MS 默认 1000/RETRY_BLOCKED 默认 0），线程预算登记 `entitlement_worker`；`[entitlement]` 11/484、真实 PG 9/2377、HTTP 4/1175、gate 7/4208；完整 CTest 18/18（146.00 s，`oly.pg` 124.20 s）；运行角色 7/7 与逻辑恢复 9/9（迁移 1–30） | 多 worker 租约/抢占、跨租户并行调度、blocked 退避与告警、支付/发票/按量计价、订阅实时推送；不影响 N2–N5 未完成状态 |
| F2++ · 场景消息治理 | `694b9e8` 已提交：schema 0031（2 表/4 触发器、迁移 31）、`hide`/`restore` 不可变审核事件与保留策略修订、读时计算 `visible/hidden/expired`（hidden 优先，不删改消息事实）、世界 `perm_moderate_scenes=bit15` 与 `include_hidden` 授权读、治理/保留/审核 HTTP 路由、`provision`/逻辑恢复脚本迁移 31 门禁；`[scene]~[integration]` 11/631、真实 PG 6/1801、HTTP 10/3863、`[world]~[integration]` 10/2076、gate 7/4208；完整 CTest 18/18（185.00 s，`oly.pg` 124.71 s）；运行角色 7/7 与逻辑恢复 9/9（迁移 1–31） | 跨 Cell 审核传播、申诉/二审、物理清理或归档存储、按消息/主体保留细分、审核指标与性能基准；不影响 N2–N5 未完成状态 |
| F5 · 时间线/谱系分支/切点 | `src/timeline`、schema 0021、`src/timeline_pg`、CellService/HTTP 与 F3 记忆 `include_ancestors` 已落地并定向验收：`[timeline]` 36/599、真实 PG 8/1657、HTTP 5/956；完整 CTest 18/18（174.14 s）；脚本 7/7 + 逻辑恢复 9/9（迁移 1–21） | 内容级 checkpoint/跨分区 fork、切点 GC/保留到期、实时订阅与性能基准；不影响 N2–N5 未完成状态 |
| F5+ · 持久导演控制面 | `src/director`、schema 0023（4 表/10 触发器）、`src/director_pg`、CellService/Gateway/HTTP 与 `OLY_DIRECTOR_DSN` opt-in 已落地并定向验收：`[director]` 9/419、真实 PG 7/1811、HTTP 4/987；完整 CTest 18/18（320.56 s）；脚本 7/7 + 逻辑恢复 9/9（迁移 1–23） | 世界级/多会话批量暂停、注入转记忆、召回实时影响、命令订阅推送与性能基准；不影响 N2–N5 未完成状态 |
| F5++ · 运行时推进账本 | schema 0026（2 表/5 触发器）、确定性 turn 意图与 Q16.16 推进决策、幂等 tick 回执、`.../director/tick|turn|turns` HTTP 路由，复用 `OLY_DIRECTOR_DSN` 已落地并定向验收：`[director]` 13/485、真实 PG 8/2184、HTTP 5/1278、gate 7/4118；完整 CTest 18/18（300.75 s）；脚本 7/7 + 逻辑恢复 9/9（迁移 1–26） | 执行器真正消费 turn 驱动模型、注入转记忆、召回实时影响、多会话批量暂停、turn 消费水位推进与性能基准；不影响 N2–N5 未完成状态 |
| F4++ · 订阅/权益装配 | `src/entitlement`、schema 0024（3 表/6 触发器）、`src/entitlement_pg`、CellService/Gateway/HTTP 与 `OLY_ENTITLEMENT_DSN` opt-in 已落地并定向验收：`[entitlement]` 8/329、真实 PG 5/1101、HTTP 3/647；完整 CTest 18/18（325.26 s）；脚本 7/7 + 逻辑恢复 9/9（迁移 1–24） | 支付/发票/退款与按量计价、跨租户合并订阅、后台自动对账调度与订阅实时推送；不影响 N2–N5 未完成状态 |
| F5+++ · 导演消费游标 | schema 0027（3 表/7 触发器）、`director_cursors`/`director_cursor_commands`/`director_injection_recalls`、确定性水位前进与幂等 ack、单快照 pending 键集分页、按注入召回与 HTTP `cursor|pending|ack|injections/{seq}/recall` 已落地并定向验收：`[director]` 17/725、真实 PG 8/2349、HTTP 6/1692、gate 7/4118；完整 CTest 18/18（274.30 s）；脚本 44 例通过 | 执行器真正消费 turn 驱动模型/注入转记忆/多会话批量控制与性能基准；不影响 N2–N5 未完成状态 |
| F5++++ · 导演注入转记忆 | `b89f512` 已提交：schema 0028（1 表/2 触发器、门禁 28/10 表）、`director_memory_translations` 同事务 pending 翻译、确定性 translation/memory/memory-command ID、`list/prepare/complete` 有序对账、`apply` 经既有 F3 记忆权威物化 episode 候选 revision（applied 终态/blocked 重试/UnknownCommit 留 pending）、`POST /v1/cell/director/memory-translations/apply` 与 `GET .../director/memory-translations`；`[director]` 19/823、真实 PG 9/2748、HTTP 8/2287、gate 7/4148；完整 CTest 18/18（179.51 s，`oly.pg` 119.64 s）；运行角色 7/7 与逻辑恢复 9/9（迁移 1–28） | 后台自动对账调度、模型消费导演记忆、注入编辑/撤回、记忆遗忘/合并策略与性能基准；不影响 N2–N5 未完成状态 |
| F5+++++ · 世界级批量导演控制 | `f42118f` 已提交：schema 0029（2 表/6 触发器、门禁 29/12 表）、`director_batches`/`director_batch_items` 不可变回执与逐会话完整状态快照、有界 1..32 会话原子 pause/resume/step、规范排序摘要与确定性逐会话命令、`POST .../timeline/director/batches` 与 `GET .../batches[/{batch}]`、延迟恰 N 条完整性与删改截断守卫；`[director]` 21/942、真实 PG 10/3255、HTTP 9/2693、gate 7/4148；完整 CTest 18/18（233.52 s，`oly.pg` 133.22 s）；运行角色 7/7 与逻辑恢复 9/9（迁移 1–29） | 世界全部会话选择器/游标、跨世界或跨 Cell 批次、批次撤销/后台重试、批量推送与性能基准；不影响 N2–N5 未完成状态 |
| F4+++ · 订阅角色授予翻译 | schema 0025（订阅角色列 + 1 表/2 触发器）、角色翻译账本与确定性世界 grant ID、`apply` 双账本对账、世界 `grant.issue/revoke` 接入与 `.../role-translations` HTTP 路由已落地并定向验收：`[entitlement]` 10/472、真实 PG 8/1836、HTTP 4/1071、gate 7/4118；完整 CTest 17/18（唯一失败分片单独重跑通过，flaky）；脚本 7/7 + 逻辑恢复 9/9（迁移 1–25） | 支付/发票/退款与按量计价、跨租户合并订阅、后台自动对账调度、角色翻译到期/委托链展开与订阅实时推送；不影响 N2–N5 未完成状态 |
| N1 · 客户端 deadline | `6c46e67` 已提交逐查询客户端绝对期限与 UnknownCommit 语义；定向 5 个用例、279 条断言通过 | 不提供整笔事务或端到端延迟保证；DNS/connect-start 仍可能同步阻塞 |
| N1 · 事务连接池与启动配置 | `7108a75` 已提交固定容量连接池；定向 `[pool]` 14 个用例、4051 条断言通过，包含既有 writer pool 测试，不能视为 14 个新增 PG 用例；`e5143c9` 启动配置编译及 24 项实际启动检查通过 | 容量/竞争性能仍需同语义基准 |
| N2 · 持久 dispatch / runner / 恢复 | `9bc3b62`、`8cc9398`、`f98744d` 已提交 dispatch、恢复预留与 0002–0004 epoch recovery；`e569a84` 已提交独立 TaskStorageWorker 与 owned handoff；`0bf7db9` 已提交并验收 0006 known-result journal、完整 codec 与重启业务再验证 | 生产模型任务未接线、无通用 business revalidator；外部效果完成至 retain 前崩溃仍可能 unknown；其余业务接线、费用/unknown 对账、冷热执行、公平性仍缺，N2 未完成 |
| N2 · 纯文本任务组件 | `4cb6176` 已提交原子 receipt/inbox/ready task 受理、版本化 envelope/result、配置绑定的有界 HTTP executor、严格业务 revalidator 与同车道 factory；受理条数/字节预算与受控取消 API 已接入并验收；独立 `oly-task-worker` 正式入口已构建（strict env、真实 HTTP、默认期限收束/恢复检查、优雅停机），并支持可选 `TaskStorageHost`/spool 持久停机报告发布；可选 `text_task` 固定费一次结算已接入 | 与 `oly-server`/统一运维编排和就绪探测未接线；宿主重启接管/文件退役、可变 usage 计费、外部效果未知对账与 WS 完成通知未完成 |
| N2 · 安装候选 | `f4b343a` 的 OLYB/schema7、精确恢复、schema8 永久禁止及恢复槽进度已提交验收；schema10 显式激活、精确安装及正向确认、已激活后继的显式恢复与固定原批次移交已通过定向、全量与恢复验收 | 陈旧后继退出、固定 pending 释放与文件安全退役仍缺；默认关闭，未装配正式入口 |
| N3 · 稳定记忆身份 | `52b441a` 已提交 scoped MemoryId 注册、legacy fingerprint/旧截断 ID 映射；`89f8db4` 修复注册表部分插入的异常原子性，当前定向 10 个用例、484 条断言通过 | 尚未接入旧 Store/View/runtime，不执行鉴权、签名或持久事实提交 |
| N3 · 版本化审阅 | `c0536b0` 已提交 Edit/Delete/PinImportance/Restore、CAS 和原命令重放，包含状态与去重更新的异常原子性修复；定向 11 个用例、638 条断言通过；记忆两组件合计 21/1122 | 同样未接入旧 Store/View/runtime，不鉴权、不签名、不提交持久事实；N3 未完成 |
| N4 / N5 | 均未完成；当前 PG 证据只声明 `local_flush` | 成熟 HA 证据、同步备库/晋升/fencing、跨 Cell 搬迁、完整灾备、离线转换及旧路径退出；migration 1–16 的 20 张非空表逻辑恢复已通过，0018 兼容脚本与迁移链预期已更新并通过真实 PG 逻辑恢复 fixture 9/9（迁移 1–18，含 5 张空场景表），未重跑专用主测试库完整演练 |

N1 的 REST 面包括 `POST /v1/cell/streams`、`POST /v1/cell/streams/{stream}/messages|members`、`GET /v1/cell/streams/{stream}/history|authority`、`POST /v1/cell/receipts`；WS `subscribe_cell` 按 since 补发→sync→实时。已覆盖创建、消息、同键重放/异载荷拒绝、分页、完整身份回执、成员授权/撤权、重启续传，以及 read-bit、确认重放通知和大消息订阅回归。正常数据面不隐式发放权威：仅显式 `OLY_CELL_BOOTSTRAP=1` 允许受控引导，issuer 使用固定时间窗。

## 预算与组件边界

`PostgresStoreOptions.pool_size` 范围 1..64，默认 1；`pool_acquire_timeout_ms` 必须为正数，默认 5000 ms；`client_query_timeout_ms` 必须为正数，默认 30000 ms。打开时先连接并验证首槽，其余槽懒连接；每笔事务独占槽位，坏连接回收。等槽采用独立单调时钟预算，耗尽时在事务开始前返回 `cell.pool_exhausted`，写操作为 `NotCommitted`。

客户端 query 期限是每条查询（包括 COMMIT 与协议清理）的绝对预算，响应持续到达不会续期，不能当作整笔事务预算。连接与等槽另有预算；libpq 的 DNS/connect-start 仍可能同步阻塞，需要规避 DNS 阻塞时使用 `hostaddr`。COMMIT 发出后丢失回复或超时，缺少确定证据时保持 `UnknownCommit`，按原命令身份核对，不重新创建命令。连接池没有改变这一语义。

`server_main` 已提供 `OLY_CELL_CLIENT_QUERY_TIMEOUT_MS`（默认 30000，范围 1..3600000）、`OLY_CELL_POOL_SIZE`（默认 1，范围 1..64）、`OLY_CELL_POOL_ACQUIRE_TIMEOUT_MS`（默认 5000，范围 1..600000）；未设置 `OLY_CELL_DSN` 而单独设置这些变量也会拒绝。`e5143c9` 已提交该配置，Release 编译及 24 项实际启动检查通过：缺失 DSN、空值、零、越界、非法字符与负数均拒绝；合法上下边界通过解析并到达预设闭端口的连接失败检查，未修改数据库。

`f98744d` 的恢复扫描使用 0004 索引，在当前 ACTIVE owner epoch 下发现旧 owner 留下的 claim；恢复不是只按 TaskId 操作，recover 在事务内验证完整 scope、attempt、generation 与当前 ACTIVE epoch，并按 DB clock 判断租约。runner 本地过期 active 轮询与 durable 扫描交替优先，共享 `max_recoveries_per_pump` 预算：每 pump 最多 1 次 scan 加预算次数的 recover，不能给两条路径各自一份完整 recover 预算。`pending_result` 受到保护，不因恢复丢弃已知待安装结果；terminal 取消后从 active 移除。scope 与真实 PostgreSQL 测试覆盖扫描前、扫描后的并发恢复，最终 `[task_runner]` 26/2632 通过。

intent/sent/unknown、同 attempt 身份校验、未发送安全重试与 reservation 保留已有事务切片，未知外部效果不因 claim 过期而盲重送。独立 TaskStorageWorker 隔离阻塞 TaskStore，尚无生产模型任务接线，不能直接在 reactor 上调用阻塞 TaskStore。`0bf7db9` 已提交跨重启 known-result journal 与显式业务再验证；固定任务费用的受理预留/一次结算已接入，unknown 外部效果对账、可变 usage 计费、冷热执行/驱逐、端到端 credit 和公平性仍未完成。

记忆注册表以完整 tenant/owner/persona/session scope 和独立稳定 MemoryId 定址；审阅组件校验 candidate revision 与 overlay revision，保留原命令身份及幂等重放结果。两组件已提交并通过异常原子性回归，提供 codec、未封口事件和回放折叠，不提供提交证明。调用方仍须鉴权、使用原始认证身份并先持久提交事实，再按流序折叠；legacy 导出也不会自动写入旧 Store。组件通过不代表整个版本化结构/增量重建或业务迁移已完成。

### 固定费用切片（已验收）

`FixedPricingPolicy` 按 command ULID 的时间选择 `[from_ms, until_ms)` 窗口；schedule 须连续覆盖 issuer 签发窗。可信 operation 选择 `append_message` 或 `change_member` 费率，payer 分别为 sender 或 actor；genesis 不收费。费用意图进入请求摘要，以完整 `CommandKey` 加费用意图的 SHA-256 前 16 字节生成 ticket；append/member 在同一业务 batch 中 reserve+settle，与业务变更原子提交。`admit` 可以先 accepted，随后 commit 返回 `quota_exhausted`，这是提交点额度检查，不是 admission quota。历史价格、启用开关或版本变更造成费用意图变化时，同键返回 `identity_conflict`，不重复扣费；不承诺任意改价后仍能重放原结果。

PostgreSQL settlement 校验 reservation 的 stream 与 partition 归属，拒绝跨流结算；允许同 stream 跨命令结算及不同 payer，锁定 reservation 实际 payer 的账户，不能借用当前命令 actor 的账户。account 粒度仍为 tenant/partition/principal/unit，不构成跨分区总额度保证。

实际 app 通过 `OLY_CELL_PRICING_FILE` 加载定价 JSON；不配置时保留旧行为。文件最大 64 KiB，`schema` 为 1，`schedule` 最多 128 个 window，JSON 最大深度 8，未知字段拒绝。每个 window 必须包含 `from_ms`、`until_ms`、`append_message`、`change_member`；每条 rule 包含 ASCII `version`（最长 128）、ASCII `unit`（最长 64）和正数 `cost`。 JSON示例见 README。

`f43d596` 已提交结算资源归属校验，`2a88f71` 已提交固定费用服务，`4571e0c` 已提交有界定价文件装配；新增 11 项实际启动检查、parser 2 个测试通过，费用/解析/bootstrap 联合复验 11 个用例、1051 条断言通过。费用切片当轮 Release 全量三项 DSN 均显式设置，CTest 17/17 通过、96.45 s（PG 32.16 s），实际 711 个用例、375934 条断言，无 SKIP。

## 本批已提交切片

| 提交 | 已实现与剩余边界 |
|---|---|
| `694b9e8` | F2++ 场景消息治理：schema 0031（2 表/4 触发器、迁移 31 门禁）、`hide`/`restore` 不可变审核事件与保留策略修订、读时按最新审核+数据库时间计算 `visible/hidden/expired` 且不删改消息事实、世界 `perm_moderate_scenes=bit15` 与 `include_hidden` 授权读、HTTP `governance|retention|messages/{seq}/moderation` 路由及 `GET .../messages?include_hidden=`、`provision`/逻辑恢复脚本迁移 31 门禁；`[scene]~[integration]` 11/631、真实 PG 6/1801、HTTP 10/3863、`[world]~[integration]` 10/2076、gate 7/4208、完整 CTest 18/18（185.00 s，`oly.pg` 124.71 s）、运行角色 7/7 与逻辑恢复 9/9（迁移 1–31）。跨 Cell 审核传播、申诉/二审、物理清理/归档、按消息/主体保留细分、审核指标与性能基准仍缺 |
| `7374ccd` | F4++ 权益后台自动对账调度：复用既有 worker 基建，`app::EntitlementReconcileWorker` 固定线程有界周期调用 `CellService::apply_entitlement_translations`（预算翻译 + 角色翻译），`run_once` 报告双账本 applied/blocked/unknown/truncated 与准备失败 `error_code`，`retry_blocked` 显式 opt-in，`oly-server` 在 `OLY_ENTITLEMENT_RECONCILE_ACTOR` 显式设置时装配（需 `OLY_ENTITLEMENT_DSN`+`OLY_BUDGET_DSN`，可选 `LIMIT` 默认 8、`INTERVAL_MS` 默认 1000、`RETRY_BLOCKED` 默认 0），线程预算新增 `entitlement_worker`；`[entitlement]` 11/484、真实 PG 9/2377、HTTP 4/1175、gate 7/4208、完整 CTest 18/18（146.00 s，`oly.pg` 124.20 s）、运行角色 7/7 与逻辑恢复 9/9（迁移 1–30）。多 worker 协调、blocked 退避告警、跨租户并行调度、支付/发票/按量计价与订阅实时推送仍缺 |
| `9406bd3` | F4+ 预留到期收束：schema 0030（无新表，`expiry_policy` 列/state 扩宽/`expire` kind/部分 due 索引/替换守卫，迁移 30 门禁）、`budget.expire` 到期终态释放、`list_due_reservations`、HTTP `.../reservations/{reservation}/expire` 与 `/v1/cell/budget/due-reservations`、`app::BudgetExpiryWorker` 与 `oly-server` 显式 `OLY_BUDGET_EXPIRY_ACTOR/UNIT` 装配；`[budget]` 20/1043、真实 PG 15/4121、HTTP 4/1171、gate 7/4178、完整 CTest 18/18（160.08 s，`oly.pg` 128.50 s）、运行角色 7/7 与逻辑恢复 9/9（迁移 1–30）。manual 过期、上游对外部效果对账、跨 Cell 租约与多 worker 协调仍缺 |
| `f42118f` | F5+++++ 世界级批量导演控制：schema 0029（2 表/6 触发器）、`director_batches`/`director_batch_items` 不可变回执与逐会话状态快照、1..32 会话原子 pause/resume/step、规范排序摘要与确定性逐会话命令、HTTP admin batch 与 read audit 列表/详情、延迟完整性守卫、角色/备份脚本迁移 29 门禁；`[director]` 21/942、真实 PG 10/3255、HTTP 9/2693、gate 7/4148、完整 CTest 18/18（233.52 s）、运行角色 7/7 与逻辑恢复 9/9（迁移 1–29）。世界全部会话选择器、跨 Cell 批次、批次撤销/重试与性能基准仍缺 |
| `b89f512` | F5++++ 导演注入转记忆：schema 0028（1 表/2 触发器）、注入同事务 pending 翻译账本、确定性 translation/memory/memory-command ID、`list/prepare/complete` 有序对账、`CellService` 经既有 F3 `memory.revision.put` 权威幂等物化 episode 候选 revision（applied 终态、blocked 重试、UnknownCommit 留 pending）、HTTP admin `apply` 与 read 证据页、角色/备份脚本迁移 28 门禁与测试；`[director]` 19/823、真实 PG 9/2748、HTTP 8/2287、gate 7/4148、完整 CTest 18/18（179.51 s）、运行角色 7/7 与逻辑恢复 9/9（迁移 1–28）。后台自动对账调度、模型消费导演记忆、注入编辑/撤回与性能基准仍缺 |
| `888d132` | F5++ 导演运行时推进账本：schema 0026（2 表/5 触发器）、确定性 Q16.16 推进决策与不可变 turn 意图、独立 tick 回执表（不改写 0023 约束）、`.../director/tick|turn|turns` HTTP 读面、复用 `OLY_DIRECTOR_DSN`；`[director]` 13/485、真实 PG 8/2184、HTTP 5/1278、gate 7/4118、Release CTest 18/18（300.75 s）、运行角色 7/7 与逻辑恢复 9/9（迁移 1–26）。执行器真正消费 turn 驱动模型、注入转记忆、召回实时影响与多会话批量暂停仍缺 |
| `4d53485` | F4+++ 订阅角色授予自动翻译：schema 0025（订阅加 2 列 + 1 表/2 触发器）、确定性世界 grant ID 与双账本 `apply`（预算+角色分别报告）、世界 `grant.issue/revoke` 接入、`IssueWorldGrantRequest` 显式 grant ID、`.../role-translations` HTTP 读面、gate 按登记制补登 apply `id_mutex`；`[entitlement]` 10/472、真实 PG 8/1836、HTTP 4/1071、gate 7/4118、Release CTest 17/18（唯一失败分片单独重跑通过，flaky）、运行角色 7/7 与逻辑恢复 9/9（迁移 1–25）。支付/发票/按量计价、后台自动对账、角色翻译到期/委托链与订阅实时推送仍缺 |
| `8c8232b` | F4++ 订阅/权益装配：schema 0024（3 表/6 触发器）、`src/entitlement` 纯领域、`src/entitlement_pg`、确定性预算命令派生与有序翻译对账 `apply`、预算治理权限复用、CellService/CellGateway/CellServiceGateway/HTTP `/v1/cell/entitlement/...`、`OLY_ENTITLEMENT_DSN`/`OLY_ENTITLEMENT_POOL_SIZE` opt-in；`[entitlement]` 8/329、真实 PG 5/1101、HTTP 3/647、Release CTest 18/18（325.26 s）、运行角色 7/7 与逻辑恢复 9/9（迁移 1–24）。角色授予翻译、支付/发票/按量计价、后台自动对账与订阅实时推送仍缺 |
| `029b1d3` | F5+ 持久导演控制面：schema 0023（4 表/10 触发器）、`src/director` 纯领域、`src/director_pg`、CellService/CellGateway/CellServiceGateway/HTTP 导演读写路由、世界 `perm_director` 权限位、`OLY_DIRECTOR_DSN`/`OLY_DIRECTOR_POOL_SIZE` opt-in；`[director]` 9/419、真实 PG 7/1811、HTTP 4/987、Release CTest 18/18（320.56 s）、运行角色 7/7 与逻辑恢复 9/9（迁移 1–23）。导演运行时消费/执行器、批量暂停、注入转记忆、订阅推送与性能基准仍缺 |
| `c80849d` | F4 边界增量：schema 0022（扩宽分录 kind 约束 + 预留审计索引）、`budget.transfer` 不相交非根子树划拨（`transfer_out`/`transfer_in`、同父净零/跨父双父行移动）、预留键集审计列表、账期对账报表（总账 + 逐节点增量/最新快照核对）、`budget_reclaimable` 修正为节点可用余额、CellService/Gateway/HTTP `transfers|reservations|report`；`[budget]` 19/973、真实 PG 13/3105、HTTP 3/823、Release CTest 18/18（316.90 s）、运行角色 7/7 与逻辑恢复 9/9（迁移 1–22）。跨 Cell 搬迁/导入导出、订阅/权益装配、预留到期收束与性能基准仍缺 |
| `5af6884` | F5 持久时间线/谱系分支/切点：schema 0021（4 表/9 触发器）、`src/timeline` 纯领域、`src/timeline_pg`、CellService/HTTP、F3 记忆 `include_ancestors` 祖先可见性；`[timeline]` 36/599、真实 PG 8/1657、HTTP 5/956、Release CTest 18/18（174.14 s）、运行角色 7/7 与逻辑恢复 9/9（迁移 1–21）。内容级 checkpoint/跨分区 fork、持久导演暂停/调速/注入/撤回、切点 GC/保留到期与性能基准仍缺 |
| `a41a57f` | F4 预算会计与治理：schema 0020（8 表/21 触发器）、`src/budget` 纯领域、`src/budget_pg`、CellService/HTTP、账期关闭结转/预算树/预留结算/不可变分录与用量对账/租户预算治理；`[budget]` 19/884、真实 PG 11/2421、HTTP 2/538、Release CTest 18/18（162.79 s）、运行角色 7/7 与逻辑恢复 9/9（迁移 1–20）。跨 Cell 划拨、订阅/权益正式装配、周期报表、预留到期收束与性能基准仍缺 |
| `9e4330a` | schema10 显式唯一 activation、事务内 exact 安装与正向确认；59/2918633、Release 18/18、六状态 fixture/source 恢复通过；runner adoption 与 fixed pending 退出未接入 |
| `21a564e` | 真实 retain COMMIT 丢回复的 UNKNOWN、重试前可见性与同请求核对；定向 12/400614、Release 18/18，不代替三个新安装边界的故障实测 |
| `c3173a9` | schema9 不可变后继证据提案、精确 retain/lookup 与安装隔离；定向 46/1635052、Release 18/18、schema9 fixture/source 恢复通过，提案无安装资格 |
| `0747b2a` | schema8 独立 prevention、candidate/stream MVCC 屏障与跨表守卫，永久禁止精确候选；定向 35/1030616、全量 18/18、schema8 fixture/source 逻辑恢复通过，不提供 successor 或所有权退出 |
| `8ef6df3` | 权威 exact-key lookup、journal-only 候选恢复与 retain 竞争协调；定向 28/455551、全量 18/18，通过保留 Unknown/异常固定批次语义 |
| `d6509e6` | API library 的 Cell IO 上界 64；线程预算登记 cell_io/strict_read/task_storage |
| `705a036` | 0005 partition/issuer/material fingerprint/最多 64 quota 同事务发放；完整命令及请求 digest 幂等，不重置 used/reserved，旧 NULL fingerprint issuer 拒绝 unverified；unknown 按原完整请求核对 |
| `e569a84` | 独立 1 线程 TaskStorageWorker、注入 factory/executor、有界控制、tick 合并、quiesce、runner 异常结果保留与预分配 noexcept handoff；契约详见 07 §4.5。stop 期限只在 pump 间检查；宿主须保留并消费 report future，handoff 不 durable，join 不证明业务完成，生产模型任务未接线 |
| `1b1c91f` | 严格配置/参数 CLI，读取 key_file、受控输出；已编译验收，操作示例见 README；role isolation 未实现，生产入口 demo-only |
| `7df20d6` | 只读 snapshot/custom dump/UUID 新库恢复，全行/完整 PK/hash/schema/sequence 比较；运行前停止写入/DDL，不提供 HA/PITR、外部 keyring 或 role 恢复 |
| `0bf7db9` | 0006 不可变 known-result journal、完整 versioned codec、journal-first 安装/精确确认、重启 fresh-owner 重验证；无本地槽的恢复安装在 UnknownCommit 或异常前先接管完整 fresh 命令，handoff 保留原证据与 `requires_revalidation`。外部效果完成至 retain 前崩溃仍可能 unknown；生产模型未接线 |
| `314148f` | 逻辑恢复 fixture 扩展 schema1–6，覆盖 journal retained/installed 两态；7/7 真实独立库测试通过，不替代 source schema6 快照 |
| `c75a171` | 本地不可变 handoff spool、精确 unknown 重试、保守核对与外置 shutdown slot；真实文件重开/PG、fault stages 与 fail-stop 子进程已验收。18/18，Catch2 877 通过/1 OS 权限跳过；正式入口、runner adoption、文件退役与安装前候选持久化仍缺 |
| `c3f200d` | SHA-256 直接处理输入块与固定栈尾缓冲，chain_hash 顺序处理 prefix/body，消除输入等量和拼接临时副本；公开接口及摘要兼容，标准/百万字节/分块边界向量通过 |
| `f4b343a` | OLYB/schema7 不可变安装候选、业务原子关联与精确正向确认、opt-in runner/worker；30/113962 定向、Release CTest 18/18 与 schema7 fixture/source 逻辑恢复通过。精确 journal-only 恢复、负向/替换协议与正式装配仍缺 |
| `4cb6176` | 纯文本任务受理/协议/API、配置绑定 HTTP executor、严格业务再验证与 storage-lane factory，真实 HTTP+PG 首次执行及保留结果重启安装已验收；正式入口、宿主持久交接、积压额度与任务费用仍缺 |

## 结果日志切片（已提交验收，0bf7db9）

`schema/0006_task_result_journal.sql` 新增 immutable 16 MiB/record known-result journal，分页每页最多 64 条；retain 验证当前 ACTIVE epoch、origin ACL 与 exact generation/attempt，并阻止 outstanding 结果的 recover/retry/unknown/dispatch（含 sent replay）。prepare rejection 可没有 attempt。bounded versioned big-endian `OLYR v1` codec 覆盖原始 claim/intent/completion 与 16 字段 `CommitBatch`，不包含独立运行元数据或 pending fresh 安装批次。runner 先 journal-confirm retain 再 install，未决则缓存重试；install 与精确 terminal receipt 同事务标记 installed，无独立 ack，旧 terminal receipt 不可确认。restart 仅有界扫描，并仅在显式 business revalidator 重验后安装；无 callback 不用旧 guard、不出网。已确认结果的版本冲突可进入显式重验证，原 journal payload 不变。无本地 active slot 的恢复路径在调用安装前接管原证据和完整 fresh 命令，UnknownCommit、异常或记录已提交后消失都按同一完整命令继续确认，并可通过 handoff 的 `requires_revalidation` 阻止直接安装旧 guard。worker 默认 require journal/readiness probe，shutdown 有界 flush 失败时 owned report 保留 handoff，`take_handoff` 不访问 PostgreSQL。详情见 07 §6.2。

定向 **69 tests / 11881 assertions** 通过（含真实 PostgreSQL restart/fresh-owner 一个 TEST_CASE、三个 SECTION）。最终 Release CTest **17/17** 通过、111.08 s（PG 46.85 s），**771 个用例、385699 条断言、无 SKIP**；三项 DSN 均显式设置。生产模型未接线、无通用 business revalidator；external completion 到 retain 前崩溃仍可能保持 unknown。**N2 仍未完成。**

## 纯文本模型任务组件（已验收）

`CellService::submit_text_task` 与 `POST /v1/cell/streams/{stream}/model-tasks` 通过同一事务写入 accepted receipt、inbox 与 ready task。重放按完整 origin 查唯一原 task，并在事务内重验当前 ACL/lifecycle；缺失或多义关联拒绝。provider/model/config_version 由可信装配固定并进入摘要与版本化 envelope，输入/result codec 严格检查长度、UTF-8、版本和尾随数据。文本任务不把身份受理窗作为 execution_deadline，受理窗过期不撤销已接受任务的执行资格。

`TextTaskExecutor` 绑定可信配置三元组后才可外拨，max_in_flight 为 1..32，所有待发布/就绪结果合计不超过 64。外拨前预分配完整业务批次、结果/fact 缓冲及转移载体；取得成功结果之后的物化、取消与所有权交接不再分配。`HttpLLMProvider::take_or_abort noexcept` 原子关闭发布，保留已经发表的结果，即使取消调度分配失败也不允许结果复活。缺失 usage 保持 absent，传输/上游错误保留外部效果 unknown，不声称供应商幂等或安全重送。

纯文本 `TextTaskRevalidator` 严格校验原身份、摘要、配置、输出及唯一 `model.text.completed` fact，拒绝附带 ACL、state、task、outbox 或账本变更；读取当前 ACTIVE owner/ACL/head 后才生成 fresh guard，原证据不变。worker 的 revalidator factory 在存储车道绑定同一 store，启动失败不进入 running。真实回环 OpenAI-compatible HTTP+PG 覆盖受理→执行→journal→安装→重放，以及新 worker 对保留结果再验证安装；恢复不再次请求上游。分区级扫描测试显式选未分配分区，避免积累夹具跨租户撞分区。

**正式入口仍 demo-only，未开放文本任务启动配置。** 宿主尚未持久接管全部停机/异常出口的 handoff，尤其原结果 codec 不包含 `pending_install_confirmation`，持久化时必须独立保留完整 fresh 安装批次。打印 handoff、join 或计数不构成接管。积压额度、任务费用、取消 API、WS 完成通知及远端真实供应商服务均未验收；N2 未完成。

## 宿主恢复证据基础组件（已验收）

`OLYR v1` journal payload 保持兼容；新增 `OLYC v1` 恢复记录保存原 claim/intent/completion、完整 journal record、journal_confirmed、requires_revalidation 与 exact pending_install_confirmation 全 16 字段。记录上限 50,331,904 bytes，各原始/journal/pending 组件仍各自不超过 16 MiB；fresh guard/epoch/版本/时间可不同，完整认证身份与请求摘要必须保持一致。journal payload 同时校验 SHA-256 与原证据 canonical bytes。measure/preflight 在成功路径不分配，完整结构边界先于解码分配检查。

`OLYH v1` 外层保存非秘密 store namespace、handoff ID、分区、来源 epoch、collection_error、最多 64 个 known results 及 192 个 unresolved refs，含整帧长度与 SHA-256；整帧上限 64 MiB，即使每条记录单独合法也可因总量超限拒绝，失败不消费调用方所有权。原始/journal/fresh epoch 可不同，重叠与重复 refs 原样保留。解码只恢复证据，不认证文件、授权安装或证明标志新鲜。

独立 `TaskResultInstallationReader` 在当前 ACTIVE epoch、当前 origin ACL/lifecycle 下，通过同一 repeatable-read 事务按 partition→stream→task→journal 锁序，确认精确任务/generation/attempt、原 journal codec/bytes/digest、installed 命令/摘要、完整认证回执身份及 terminal task/result 一致。即使 old fresh guard 已 stale、installed row 不在 outstanding scan 中，也可只读确认原身份/摘要的已记录安装；不证明全部旧 batch 字段相等。缺失/outstanding/unproven 与权限、IO 错误均保留待确认所有权，不重写旧 epoch、不产生外拨资格。

worker 新增 join 后不分配/不等待的报告借用通道，正常时指向 future-owned report，发布失败时指向 Impl 保留的报告；不得在 worker 销毁后使用。测试覆盖正常、启动失败、期限与 exact fresh 批次保留，promise 发布失败尚未注入。SHA-256/chain_hash 改为直接处理输入块及固定栈尾缓冲，去除整段输入与拼接临时副本，标准/边界摘要保持兼容。

这些编码与确认读取是宿主持久交接的基础，不独自提供文件持久发布或宿主出口收束；后续本地 spool/协调器切片见下一节。runner 恢复接管与文件安全退役仍未完成，不能据此开放正式入口。下方候选切片为显式 opt-in 安装提供 write-ahead；默认旧路径及外部完成至原 journal retain 前的崩溃窗口仍保留。

## 宿主本地交接与保守核对（组件已验收）

`TaskHandoffSpool` 使用预配置的 trusted-admin 目录和全生命周期 OS 独占锁，按 handoff ID 发布不可变 `.pending`。默认目录预算 256 个证据文件、256 MiB，orphan temp 也计入；POSIX 在 link/unlink 窗口保守预留双文件/双长度，Windows 使用 no-replace `MoveFileExW(MOVEFILE_WRITE_THROUGH)`，两者都检查写入、file flush 和 close。发布后同步失败、exact-ID 重试的前置 IO 错误保持 `publication_unknown`；调用方保留原 ID/bytes，不能推断文件不存在。完全相同重试再次同步后报告 replayed，异字节同 ID 拒绝；未知名称、损坏帧、scope/filename 不符均 fail-closed。scan 以完整解码 ID 排序和比较游标，不假设旧 ULID 格式化字符串字典序等于数值序。本组件不提供删除或 ack，不自动清理未决证据。

`reconcile_task_handoff` 每次最多处理 1..64 条、最多一次 storage 调用/条。有 exact pending fresh batch 时只确认原身份/摘要的记录安装，unresolved/error 不进入 retain 或重新验证；无 pending 时将 canonical ORIGINAL OLYR 回存 journal，忽略本地 journal_confirmed 标志。snapshot 保持 const 原样，未决 claims 和 collection_error 原样保留；报告明确 `is_acknowledgment=false`、`permits_retirement=false`，即使全部条目 confirmed 也不能退役文件。不调用 executor、install、recover 或 revalidator。

`TaskStorageShutdownSlot` 在 worker 启动前持有 worker、future 与固定 snapshot identity，并在协调器作用域外存活。`TaskStorageHost` 显式停机与析构收尾都执行 stop→join→借用 joined report→spool publish；通过 `TaskHandoffSnapshotView` 不深拷贝 handoff，编码仍分配有界帧。失败保留完整所有权，重试不换 ID；confirmed 后才允许 release。销毁尚未确认或仍附着 host 的 slot 会诊断并 terminate，而非静默丢失证据。独立 CTest 子进程探针验证 unresolved slot 终止；future promise 发布失败与 allocation-exception 路径仍未注入。

定向 Release：61 个用例，60 通过/1 跳过，501654 条断言通过；真实文件重开+PG 覆盖原证据回存、两次 epoch 后确认、outstanding pending 保留与当前 ACL 撤销拒绝。跳过项是本机 OS 未授予符号链接创建权限，未改权限或绕过；Windows 路径已运行，POSIX 发布分支本轮只做静态审查。独立 fail-stop 探针 1/1、0.05 s 通过。首轮测试发现数值游标/文件名字典序不一致，现按完整 ID 排序；PG 撤权夹具修复为 ACL/head revision 同事务推进，未弱化生产约束。

当前 `oly-server` 未接入该协调器或开放文本任务配置；runner adoption、unresolved claims 的权威收束及文件安全退役仍未实现。安装前 candidate write-ahead 的显式 opt-in 切片见下节，不能据此开放正式入口。本地 spool 的确认依赖文件系统和设备兑现 flush，不构成 HA/PITR 或任意断电保证，也不覆盖成功发布前的进程崩溃。

## ULID 溢出输入边界（已验收）

26 位 Base32 文本共有 130 bit，前两位必须为零，因此首字符只能为 `0..7`。旧解码忽略这两位，会把非法首字符映射为合法身份的别名；现于位写入前拒绝溢出，并通过底层 decode、Ulid::parse 与 CommandId::from_string 三个入口覆盖全部 26 个位置/256 种字节。合法大小写规则、旧格式化位序与持久 raw ID 均不改动，兼容锚点明确冻结旧 byte/text 映射。标准 ULID 字节互通仍需独立版本化迁移；本修复不把现有非标准位序改写为标准格式。

## 安装候选 write-ahead（组件已验收）

新增 cell 层 `OLYB v1` 保存完整 16 字段 CommitBatch，单帧 16 MiB，结构预检在解码分配前执行；候选引用由完整结果键与 canonical bytes 确定性计算，不改 OLYR/OLYC/OLYH 既有格式。schema7 使用每个结果键一个不可变候选，涵盖原完成批次及业务再验证后的 fresh 批次。安装前确认 journal 与候选均已持久保留，业务安装原子关联候选，已安装但未确认的记录继续可扫描；当前 ACTIVE owner 在当前 ACL/lifecycle 下验证完整原证据、canonical batch、认证回执与任务结果后才标记正向确认。

runner 的 `candidate_required` 与 worker 的 `require_install_candidates` 为显式 opt-in，默认关闭；worker 在存储车道执行候选能力/readiness probe。候选模式先扫描候选，再处理原 journal；`f4b343a` 基线缺少 exact-key lookup 时禁用 journal-only 恢复重验证，不能以一次有界扫描未发现候选推断不存在；当前精确恢复增量见下节。Unknown/error 后保留 exact pending batch，不重发外部请求；候选与本地 pending 字节冲突时不覆盖本地证据。初版不提供负面判定或 successor，旧 epoch/版本冲突可能长期阻塞，不能因 Unknown 后的新一次 NotCommitted 丢弃候选。正式入口仍未启用。

已修复 Result<bool> 值判断、安装预读连接 lease 释放、按字节分页游标、确认时精确原证据比对及普通 commit 绕过候选门槛。schema 延迟约束在 COMMIT 核对 receipt/task/candidate/journal 最终状态，拒绝独立写入半安装状态；未关闭触发器或放宽事务校验。Release 定向 **30 个用例、113962 条断言全部通过**，覆盖 codec、真实 PG、runner、worker 与真实回环 HTTP 候选闭环；完整回归及 schema7 逻辑恢复证据见下方。

## 精确候选恢复（组件已验收）

`f4b343a` 已提交上方安装候选切片。本片增加独立 `TaskInstallCandidateLookup`：按完整原 journal、认证身份和当前权限读取精确候选，包含 confirmed；只有原 journal 确切 outstanding 且当前任务合法时才返回 absence。runner 在无固定 pending 时以此选择采用已存候选或显式重验证；lookup 与 retain 之间的并发 winner 仅在本次 fresh 提案明确未写入且从未进入 Unknown/异常/安装时协调。已有 pending 永不因后续 absence/NotCommitted 换批次。本片不扩 negative/successor 或文件退役，不改 schema/wire；核心及完整依赖编译、真实 PG/HTTP 定向与完整回归均通过。

后续负向决议须在权威事务内获得与 installer 共享的 stream 屏障，排空已进入的旧安装，再以不可逆状态栅栏所有未来旧 candidate；COMMIT 未确认仍不可释放。successor 需要独立版本化迁移、唯一 active/predecessor 约束与旧写入口数据库栅栏，不能在 schema7 单行不可变候选上直接覆盖 bytes 或 patch guard。此为后续协议约束，尚未实现或验收。

首次完整依赖构建通过，首轮定向 27/28 通过，唯一失败为新增 lifecycle 拒绝夹具未推进 state revision；初次修正只推进 state 仍缺 policy revision。已按既有合法切换同时推进两者，保留 `check_head_append` 约束后复验。真实 HTTP journal-only candidate 重启、runner Unknown/并发测试在这两轮均通过，不将夹具触发器错误计作成功的 lifecycle 拒绝证据。双 revision 修正后的下一轮 lifecycle 用例通过，但 golden 观察连接在 worker 确认并发期间 lookup 返回错误；已增加错误码诊断，仅 `cell.serialization_failure` 在原 5 秒期限内重试，其他错误仍立即失败。生产 lookup 继续返回错误，不折算 absence。

## 候选永久安装栅栏（组件已验收）

在 `8ef6df3` 基础上增加 schema8 与独立 `TaskInstallCandidatePrevention`。对完整原 journal 与精确 candidate ref 执行唯一的不可逆 `prevent_candidate`，请求不引入可变原因或独立写身份；同候选引用即幂等身份。当前 ACTIVE owner、ACL/lifecycle、原完整认证身份与摘要、task/generation/attempt、canonical batch/ref 都在同一事务核对，只有候选与 journal 尚未安装且任务/回执合法时可首次禁止。COMMIT 未确认保持 Unknown，同请求重试；禁止不表示外部效果失败，不授予重发、费用释放或证据退役资格。

schema8 以 candidate 的 `prevented_at_ms/prevention_epoch` 单向更新建立行版本屏障，与 installed/confirmed 互斥。共享 stream 锁排空已进入安装事务，候选行版本变化拒绝旧 REPEATABLE READ 快照；数据库触发器阻挡旧 schema7 installer 的后续 installed link，并回滚整笔业务事务。迁移须先停止写入准入、排空旧写事务/旧快照/prepared，再原子安装约束；不能仅以 DDL 锁宣称已排空。本片先验收永久栅栏，不提供 successor、不改原批次/原 guard、不改 OLYR/OLYC/OLYH/OLYB 格式，runner 不自动执行负向决议。prevented journal 仍 outstanding；恢复扫描接管后 lookup 返回禁止错误，已有结果与 exact pending 保留，可能长期占用有界 active 槽并阻塞其他任务；永久栅栏不等于恢复进展或所有权退出。

初版独立恢复 fixture 在 SEED 提交时因 PL/pgSQL 记录变量与表别名 `c` 歧义失败，已更名修复。独立静态审查还发现旧快照看不到 prevention 更新、以及快照早于 candidate INSERT 两类窗口；已补 candidate/stream 行版本屏障和依赖写精确锁后复审无具体残留。schema8 独立恢复测试 **7/7、4.067 s、无 SKIP** 通过，pending/installed-unconfirmed/prevented 各一条，原 journal retained=2/installed=1；完整键、全行 hash、schema/sequence 与恢复后不可变/安装拒绝通过，FK `23503` 实测。bytes 仍是不透明 SQL fixture，不证明 OLYB 业务合法性；真实 adapter 与并发定向首轮 **33/35**：两失败为测试按自定义 application_name 观测锁等待（被适配器固定名称覆盖），以及测试预期 COMMIT 拒绝而新 BEFORE trigger 已更早拒绝。已改用单槽新连接的精确 backend PID 差集观测、前置错误断言与显式回滚，保留两种锁胜序和旧 RR `40001` 检查；最终复验 **35 个用例/1030616 条断言**全部通过，随后 Release CTest **18/18、99.52 s**（PG 39.40 s、fail-stop 0.04 s）通过；完整 Catch2 计数见下方。

## 已禁止结果的恢复槽进度（组件已验收）

`0747b2a` 已提交永久安装栅栏。本片仅优化尚未拥有 active/pending 的新 journal 扫描项：在创建槽位前执行权威 lookup，明确返回 `cell.candidate_never_install` 才可继续游标并保留 durable journal，不接管到 active。其他错误维持保守接管，已拥有 active 或 exact pending 一律不释放、不替换。本片不自动 prevent、不授予 redispatch 或文件退役；已新增有界 fake 与单槽真实 PG 两结果进度回归，定向 **24 个用例/130435 条断言**全部通过，完整 Release CTest **18/18、99.43 s**（PG 40.35 s、fail-stop 0.04 s）通过。真实 PG 同页单槽可继续安装并正向确认后一个结果，前一个仍 prevented/journal outstanding，executor/source starts 均为 0；独立静态审查无具体残留。核心库编译通过；首次测试整编因 3 处新 fake 断言的 signed/unsigned 三元常量比较被 `/WX` 拒绝，已改为无符号期望值后复验，未更改生产路径。

## 候选引用哈希临时内存（已验收）

`401b0f7` 已提交恢复槽进度修复。旧 `install_candidate_ref` 先编码 OLYB，再构造含完整批次副本的哈希 material；本片增加双 span 顺序 SHA-256 入口，候选身份前缀改用固定数组，消除第二份批次拼接缓冲。候选 v1 域、完整键、字节序及结果必须与旧拼接算法一致；不改变 schema/wire，不宣称编码本身零分配。先验证 SHA 分块/空段/非对齐边界与旧引用 oracle，再运行关联回归。实现已冻结：固定前缀为 domain+64 bytes，双段 SHA 状态机不变，链式哈希复用新入口；核心库编译通过。新增冻结 SHA 全切点、独立旧拼接 oracle 的 9 组完整键/10 组 padding 边界测试，统一 build、定向及完整回归均通过，结果见下方。不以现有无候选工作负载的 benchmark 声称本片性能数字。

## 后继提案持久化（组件已验收）

在 `da0849d` 基础上实现 schema9 与独立 `TaskInstallSuccessorProposalStore`。已禁止 root 可保存一个不可变后继提案：完整新批次、原 journal digest 与精确 predecessor 引用在同一事务绑定。首写验证当前 ACTIVE owner/ACL/lifecycle、原证据、完整认证身份/摘要和 fresh guard 的完整流版本；精确 replay 在当前权威下保留原字节与创建信息，不同批次永久冲突，UNKNOWN 保留确定性引用。此片只保存证据，不切换安装资格、不开放提案安装、不修改 schema8 的永久 proof、不让 runner 自动提案。后续安装绑定与唯一 head 需另行版本化实现；不能用“提案存在”豁免旧候选禁止约束。

实施与六组真实 PG 用例已冻结，独立静审未发现可复现阻塞项。核心 PG target 编译通过；schema9 独立逻辑恢复 fixture **7/7、6.337 s、无 SKIP**，覆盖 pending/installed-unconfirmed/prevented root 各一条与精确绑定的一条 proposal，完整 PK/全行 hash/schema/sequence、创建时间及恢复后不可变/安装隔离检查通过。候选 bytes 是不透明 SQL fixture，不代表 OLYB 适配器有效性。完整依赖首轮构建在新增测试三处 optional-ref 与 Result-ref 比较时报 C2678；已改为在 Result 成功断言后比较其引用值，完整 Release 重建通过，生产校验未变。测试复审另补 confirmed-root 的 observation 断言及身份/digest 篡改的明确 identity_conflict 断言；saved proposal 的 guard 改动按不可变字节冲突处理，不将其视作重新校验旧 guard 的证据。真实 PG 首轮定向 46 个用例中 45 通过、1 失败（1617024/1617026 条断言通过），原因为新增 digest-version 错误码断言错误：通用 codec/批次校验先返回 invalid_command。已修正该期望，保留身份及有效版本摘要变化的 identity_conflict 断言，最终定向 **46 个用例/1635052 条断言**全通过；Release CTest **18/18、100.66 s**（PG 42.12 s、fail-stop 0.04 s）通过，schema9 source 逻辑恢复亦通过，详细证据见下方。真实 COMMIT 丢回复 UNKNOWN 尚未注入，不将丢弃首次返回值后 reopen/replay 等同于该故障验证。此阶段不声明 successor 闭环完成。

下一协议增量方向已在 schema10 实现并验收：每个完整 result key 唯一的激活记录，完整关联 root/proposal，首次激活重验提案 guard，精确重放保留创建信息。安装在业务 DML 前建立事务内 exact successor binding，延迟 proof 原子核对 activation/journal/task/完整终态 receipt；schema7 journal guard 与 schema8 BEFORE/deferred 两层同步升级，不能凭 activation 存在放行。统一锁序为 partition→stream→task→journal→root→proposal→activation，直接 SQL 向前取锁 NOWAIT；保留 stream 行版本屏障，覆盖早于 activation INSERT 的旧 RR。已安装后的 lookup/replay/confirm 使用独立正向 proof。既有 root fixed pending 不转成 successor，提案失效仍保守阻塞；具体实现与证据见下方。

## 后继提案 UNKNOWN 故障补强（已验收）

在 `c3173a9` 后复用真实 PostgreSQL deadline 代理，分别吞掉 COMMIT 回复与在服务器 CommandComplete 后断线；独立直连须在任何重试前证明 proposal 已提交，调用方须得到 UNKNOWN 和原确定性引用。同 store 原请求显式重试必须得到 confirmed/replayed，原 canonical bytes、created epoch/time 不变，root 仍永久禁装。仅新增方法级故障证据，不改生产实现或 schema。完整 Release 编译、`[deadline],[successor_proposal]` 定向 **12 个用例/400614 条断言**全部通过；Release CTest **18/18、103.66 s**（PG 43.84 s、fail-stop 0.04 s）通过，Catch2 **936 个用例，935 通过/1 OS 符号链接权限跳过，6367438 条断言全部通过**，三项专用 PG DSN 显式启用。该增量未重跑逻辑恢复，沿用 `c3173a9` schema9 恢复证据；只证明本机已提交数据可见与未知核对，不扩张 HA 或断电保证。

## 后继激活与精确安装（组件已验收）

schema10 新增唯一 activation、独立显式 activate/lookup/install/confirm 端口。root 保持永久 prevented 且不补 installed/confirmed，proposal 保持不可变；首次激活校验 fresh guard，安装前重新核对当前权威，并在第一条业务 DML 前写入事务内 exact successor link。业务失败整体回滚；terminal replay 只验证已存在完整正向证明，不收编其他终态 receipt。schema7 journal guard 与 schema8 dependency/proof 同步升级为精确路由，所有依赖变更重查当前态；激活和预绑定发布 stream 行版本，direct SQL 逆向取锁 NOWAIT。runner、固定 pending 退出、自动替换和文件退役仍未纳入。

端口/schema/PG、独立十二组 PG 用例、六场景逻辑恢复 fixture 分文件并行实施，SQL 和 PG 各有独立静审。公共接口、表列、生产实现与测试已冻结；核心 PG target 编译通过。独立 schema10 恢复 fixture **7/7、12.966 s、无 SKIP**，保留原三场景并新增 activated-outstanding、installed-unconfirmed、confirmed，完整全键/全列/schema/sequence 与恢复后约束检查通过；opaque SQL bytes 不证明 OLYB 适配器合法。完整依赖首轮构建因新测试 seed 的 optional-ref 与 Result-ref 直接比较报 C2678；已在成功检查后比较解引用值，重建通过，首轮真实 PG 联合定向 **59 个用例中 57 通过、2 失败，2902307/2902309 条断言通过**。失败定位为新增测试：不可变 SQL 使用全零 ID 被 domain 提前拒绝（23514 而非期望 P0001）；跨 owner root 安装即使请求携带当前 epoch，旧入口仍先校验保存 batch 的旧 guard，因此返回 stale_owner 早于永久禁止。已将 SQL 改合法不同 ID，root install 断言按保存 epoch 是否当前精确区分 stale_owner/never_install，当前权限确认仍须 never_install；生产验证顺序不变。最终完整 Release build、联合定向 **59 个用例/2918633 条断言**全部通过，Release CTest **18/18、107.41 s**（PG 47.04 s、fail-stop 0.04 s）及 schema10 源库逻辑恢复通过。

## 后继三边界 UNKNOWN 故障补强（已验收）

在 `9e4330a` 后为 activation、install、confirm 分别注入真实 COMMIT 完成后断线与吞回复；代理完成消息、重试前独立可见性及 exact 请求重放必须同时证明。预期 activation 返回 boundary unknown、install 返回 UnknownCommit、confirm 返回 unresolved/commit_unknown；重试不能重写历史创建/安装/确认时间或重复业务 fact。仅测试与文档增量，生产协议保持冻结。首轮完整编译通过，定向 **19 个用例中 18 通过/1 失败，1137740/1137742 条断言通过**；两个失败断言暴露测试误判：安装预加载的只读事务也发 COMMIT，代理先命中了其结束点；确认的只读重试同样增加 COMMIT 计数。已增加代理可跳过预加载 COMMIT 的精确故障落点，目标提交消费时重置完成标记；安装初次两次/重试后四次 COMMIT，激活及确认初次一次/重试后两次。冻结版本完整 Release build、定向 **19 个用例/1146940 条断言**全通过；Release CTest **18/18、110.62 s**（PG 53.71 s、fail-stop 0.04 s），三项专用 PG DSN 显式启用，不改变生产 UNKNOWN 语义。仅测试与文档变更，无 schema/wire 改动，未重跑逻辑恢复，沿用 `9e4330a` 的 schema10 fixture/source 证据。

## 后续恢复采用前置

只采用已显式激活的 successor，不自动 prevent/propose/activate，不切换已有 root fixed pending。现有 root lookup 的 never_install 不返回 predecessor ref，新发现需要独立、当前权威的只读 exact lookup：原 journal+完整身份/digest 输入，返回双引用和已激活状态，proposal-only 为 absence，错误不转 absence。只对新扫描无 owner 的项允许选择，found 先接管完整绑定；已有 active 保持不动。

启用采用前须以 OLYC v2 保存可选双引用，继续读 root-only v1；OLYH v1 可承载带长度的嵌套新帧。spool exact bytes/ID 不重编码，reconciler 须独立只读 exact successor 安装证明，不能用只验身份/digest 的原确认替代，也不能偷偷调用写 confirmed_at 的端口。除此之外，还需有界 activation 扫描发现 installed-unconfirmed：仅 outstanding journal 扫描会漏掉安装已提交、journal 退出后且 handoff 发布前崩溃的结果。前置分片已实现并通过完整验收：OLYC v2 可选双引用与 root-only v1 原字节兼容，OLYH v1 继续承载嵌套 v1/v2（96 字节尾部、组件与整帧上限不扩大）；codec/handoff/spool 定向 **55 个用例，54 通过/1 OS 权限跳过，32057 条断言通过**。独立 discovery、只读 exact confirmation 与有界 activation scan 的组合定向 **4 个用例/215129 条断言**（3 个真实 PG、1 个模拟端口）全通过，覆盖 proposal-only absence、activated/installed/confirmed 状态、当前权威与 ACL 拒绝、只读确认不写 `confirmed_at`、confirmed 行扫描排除及 cursor 结束。完整 Release CTest **18/18、110.20 s**（PG 53.02 s）通过，Catch2 **958 个用例，957 通过/1 OS 权限跳过，9363129 条断言通过**。该前置提交不含 runner 接线；当前仍不自动 prevent/propose/activate 或切换 root fixed pending。schema 未变，本片未重跑逻辑恢复。

## 已激活后继的显式恢复

在 `ea1019a` 基础上，runner 和存储线程提供默认关闭的恢复选项。后继独立扫描覆盖安装已提交、原 journal 已退出的窗口。新 journal 项遇到 `cell.candidate_never_install` 时做精确发现。只有从无主、永久禁装的 journal 建立、从未持有安装批次的临时发现槽，才能在权威读取明确没有 activation 时归还。发现错误保留原始证据，后续即使日志扫描已无该行也能重试。已接管的后继先固定原始证据、原批次及双引用，再尝试安装及正向确认。同一轮按完整结果键去重。安装 UNKNOWN 或本次明确未提交都保留原绑定，允许精确确认此前已提交的结果。已确认安装后只重试确认。已激活但保存 guard 属于旧 epoch 的后继只核对安装证明，未确认时保留绑定与槽位，避免误判整个分区失权。已有 root fixed pending 不切换。权限或依赖错误导致扫描失败时游标不前移。此时该页后续记录可能继续等待。

候选扫描复用一次 OLYB 编码得到引用和字节数。OLYC v2 的前驱与后继 ID、摘要均须分别不同。准备阶段拒绝新任务只安装其自身的结果，避免同一轮额外重试其他待确认项。没有新增吞吐量或延迟基准。首次编译发现 fake 返回值默认构造失败（MSVC C2512），改为显式构造未提交结果。

## 最新验证

- **F1 世界/角色/权限功能主干（schema 0017）**。新增纯领域模块 `src/world`（强类型 `WorldId`/`GrantId`、权限位/角色名校验、生命周期矩阵、确定性父授权选择、有界委托与过期约束、域分离 SHA-256 `GrantId`、OLYW v1 事件与命令效果编解码）、`schema/0017_world_roles.sql`（`worlds`/`world_owners`/`world_roles`/`world_grants`、索引及不可变/单向撤销/父子深度与过期/权限子集/撤销级联/最后 owner 延迟提交检查/TRUNCATE/生命周期触发器）、`PostgresCellStore` 的 `WorldStore` 实现（分区 `ACTIVE(epoch)`→控制流头→世界行锁序，提交点权限、事件事实、规范化投影、ACL 镜像、回执与 inbox 同事务，`UnknownCommit` 保留）、`CellService` 世界命令（固定命令身份/摘要/EventId 的版本冲突有界重试，冲突创建重放一次）以及 `CellGateway`/`CellServiceGateway` 与 REST `/v1/cell/worlds*` 路由（写操作 admin scope、读操作 read scope）。评审后补强：通用 Cell authority/lookup/history/admit/commit/cancel/successor 权限检查对世界控制流改为按当前数据库时间动态计算授权，过期授权即时失权；冻结世界非生命周期命令在 `admit` 前拒绝，避免遗留 accepted 回执；读面先鉴权再读取/哈希最多 4 MiB canon，并对 owner/role/grant 列表与主体活跃授权设 1024 行读取上界（`world.read_limit_exceeded`）；回执重放校验版本、result code 与效果/动作一致性；领域委托过期语义与 SQL 触发器保持一致。验证：Release 增量编译与重链通过（未全量重编）；在测试创建的全新专用回环库应用迁移 0001–0017 后，`[world]` 合计 19 个用例/4,645 条断言全部通过（含新增领域 8、真实 PostgreSQL 集成 7、真实 HTTP→网关→服务→PG 端到端 2 个用例，以及既有 `test_world_ref` 2 个用例），其中新增用例覆盖过期短时授权在 `get_world`、`authority` 与 `get_receipt` 上即时失权。首次真实 PG 运行发现的 `world.created` 事件未编码 actor/at 问题已修复（现编码/解码并校验非 nil actor 与非负时间）。本轮未运行完整 CTest 或故障注入矩阵；0017 兼容脚本已同步更新并通过真实 PG 运行角色测试 7/7、逻辑恢复 fixture 9/9（报告含迁移 1–17 与空 0017 表），未重跑专用主测试库完整逻辑恢复演练。N2–N5 仍未完成。

- **持久任务固定费用一次结算（`text_task`）**。`FixedPricingWindow` 新增可选 `text_task` 规则（定价 JSON 第五字段，缺省窗口保持任务不计费且旧摘要不变）；`CellService::submit_text_task` 把费用字段绑定请求摘要，并经 `AdmissionRequest::charge` 与 `task.ticket` 在受理事务中原子插入 `reserved` 票据。真实 PostgreSQL 在 fresh 结果安装时预锁实际 payer 账户并按终态自动结算/释放任务票据一次（`committed` 全额 `settled`，其他终态 `released`；终态回执重放不重复结算）；无证据取消/到期收束释放本命令待处理任务名下的 `reserved` 票据，存在 attempt/journal/候选/outbox 或其他费用证据时继续拒绝/保留。`expire_due_commands` 改为先按确定键序锁定 stream/receipt，再按全局 `(tenant, partition, principal, unit)` 预锁批次内全部 quota accounts，随后逐命令按 reservation→task 顺序检查。验证：Release 构建通过；`[cell_pricing]` 4 个用例/82 条断言、`[task_fee],[expiry]` 14 个用例/1,240,586 条断言、`[integration][cell_pg]` 154 个用例/18,815,515 条断言通过。未运行完整 CTest，未做 COMMIT 丢回复故障注入或 HA 验收；结果中缺失 token usage 仍保持 absent，本片为固定费用而非 usage 动态计费。

- **任务入口可选持久停机报告（TaskStorageHost/spool）**。`oly-task-worker` 新增环境组 `OLY_TASK_SPOOL_DIR` + `OLY_TASK_STORE_NAMESPACE`（非零 64 hex；可选 `OLY_TASK_HANDOFF_ID` 非 nil ULID，缺省启动生成）：要么全部缺省沿用原进程内报告路径，要么完整提供并经 `TaskStorageHost`/`TaskHandoffSpool` 在停机时发布完整 stop report/handoff，只有发布确认且本地收束/无 collection_error 才正常退出；缺项、空/非法命名空间、非法 handoff 或目录/发布失败 fail closed，未确认所有权保留并由 slot 的 fail-stop 语义阻止静默丢弃。`[task_worker]` 定向 9 个用例/203 条断言通过；实际进程验证 `--help` 暴露新配置且不完整 spool 组返回固定码 `task_worker.spool_incomplete` 退出 2。未运行完整 CTest，也未做真实 SIGINT+spool 发布的进程级链路测试；与 `oly-server`/统一编排、就绪探测仍待接线。

- **CellService→PostgreSQL 同语义基准入口**。新增 `bench/cell_pg_bench.cpp` 与 Release 目标 `oly-cell-bench`，按显式回环专用库 gate 验证 DSN，真实执行签名/Admission/Commit/重放/授权回执查询/历史分页并输出单调时钟 p50/p95/p99/max 与吞吐。Release 单线程/单连接池小规格实测（messages=100、replays=20、lookups=20、history=10、warmup=5）：append 160.48 ops/s（p50 6003us/p95 8072us/p99 8319us/max 9516us）、replay 584.83 ops/s（p50 1562us）、lookup 1220.41 ops/s（p50 733us）、history 1062.25 ops/s（p50 909us），全部 errors=0，setup 88.829ms、total 772.073ms；语义固定 `local_flush; cell_service; postgresql; no_http`。仅单次冒烟样本，不构成容量 SLA 或跨存储对比结论；未运行完整 CTest。

- **运行角色真实 LOGIN 继承冒烟**。`scripts/test_provision_postgres_runtime_role.py` 新增真实 LOGIN 角色继承测试：管理员创建无密码临时 LOGIN 角色并授予受限运行组，直接以 LOGIN 身份连接（不 `SET ROLE`）验证 `current_user`、INHERIT 属性、schema/表/函数权限继承、代表性运行操作事务（含触发器行）可回滚执行，以及 schema_migrations 写入/删除/DDL 拒绝；本地非 trust 认证环境明确 SKIP，临时角色与授权在 finally 清理。真实专用 PG 库测试 7/7、2.671 s 通过。

- **独立任务入口与真实 PG 自动收束**。新增 `oly-task-worker` 正式进程入口：严格环境配置（DSN 必填、partition/epoch/文本任务标识与真实 `HttpLLMProvider`；无 FakeProvider 降级；错误仅固定码）、单独存储车道运行 `TextTaskExecutor`/`TextTaskRevalidator`、journal/candidate/successor 默认要求、默认启用期限收束（保留期 1..365 天，默认 7 天）及有界 SIGINT/SIGTERM 停机。真实 PG golden 测试覆盖 worker 自动收束 ready 过期命令（回执/inbox failed、result_code=deadline_exceeded、任务 terminal、配额释放、report 计数）、带 attempt 证据只置 reconciliation_pending 并保留占用，以及未过期命令保持 accepted。并行实现入口/配置测试与真实 PG 集成测试；定向 `[task_worker],[command_expiry],[expiry],[task_storage_worker]` 33 个用例/509678 条断言通过；`--help` 与非法配置退出码 2 实际进程验证通过。源库迁移 16 后逻辑恢复成功：migration 1–16、20 张表非空、归档 13,385,516 字节、schema/全行 hash 与恢复约束检查通过。未运行完整 CTest；独立 worker 与 `oly-server` 编排/就绪探测尚未接线。

- **命令执行期限自动收束（0016 + worker opt-in）**。新增 `CommandExpiryStore::expire_due_commands` 与 `PostgresCellStore` 实现：以数据库时钟扫描有 `execution_deadline_ms` 的到期 accepted/running 回执，按 partition→stream→receipt→task 锁序检查 attempt/journal/候选/费用/outbox 证据；无证据时原子终态化 `failed`/`deadline_exceeded` 并归还条数/字节，有证据时只置 `reconciliation_pending=true` 保留占用与状态，非 active 生命周期/hold/并发变化跳过。schema 0016 增加到期 partial index。`TaskStorageWorkerOptions` 增加默认关闭的 `expire_due_commands`、`expiry_retention_ms`、`max_expiries_per_pump(1..64)` 与 `expiry_interval(1..3600000 ms，默认 1000)`，仅在存储车道 running 且非 quiesce/stop 时节流调用；Unknown/NotCommitted 只计 `command_expiry_errors` 并重试。并行实现新建 0016 索引/恢复脚本预期、worker 接线与测试；定向 `[expiry],[cancel],[provision],[task_storage_worker]` 66 个用例/656300 条断言通过。逻辑恢复真实 fixture 9/9、15.919 s 通过（迁移 1–16、schema/全行 hash 与恢复约束检查）。本轮未运行完整 CTest，正式入口默认启用与告警仍待接线。

- **受理账户只读审计（CLI schema 3）**。`PostgresCellStore::audit_admission_accounts` 与 `oly-provision` schema 3 在单个 SQL 快照中按 `(tenant, partition)` 汇总账户与未终态回执，核对账户条数/字节守恒及逐回执实际 inbox/task 输入字节；区分 0014 前仅计条数待处理、未计量历史积压及按数据库时钟已超过执行期限的待处理数，只输出聚合值和三类漂移计数。存在漂移时报告输出至 stderr 并退出 5，成功退出 0，不执行取消/排空/自动收束，不披露身份或凭据。联合定向 `[provision],[admission_reconfigure]` 37 个用例/2458 条断言通过；真实 `oly-provision` 进程测试 1/1、6.664 s 通过，覆盖 schema3 clean 报告、三处漂移计数为 0、只读不改变 pending/命令表及非法配置拒绝。完整 Release CTest 18/18、121.86 s（PG 64.62 s、fail-stop 0.04 s）通过。

- **PostgreSQL 最小权限运行角色**。新增 `scripts/provision_postgres_runtime_role.py` 与 `test_provision_postgres_runtime_role.py`：在迁移 15 数据库上幂等创建受限 NOLOGIN 组角色，撤销 PUBLIC 对 schema/表/函数/序列的权限，授予运行操作所需 SELECT/INSERT/UPDATE 与函数 EXECUTE，同时保持 `schema_migrations`、`partitions`、`identity_issuers`、`authority_provisions`、`admission_account_commands` 只读；不授予 DELETE、TRUNCATE、DDL、TRIGGER、GRANT OPTION 或 `session_replication_role`。真实专用库测试 6 项（4 单元 + 2 集成）通过，覆盖重复执行、角色属性、权限与拒绝矩阵、已有登录角色安全拒绝及临时角色清理；DSN/凭据与外部错误不回显。该脚本只发放组角色，登录角色成员关系、正式双角色部署与连接冒烟仍需运维配置，不构成备份角色恢复或生产 HA 证据。

- **退役账户与 64 位边界定向**。`[admission_reconfigure]` 2 个用例/410 条断言通过：补充 `pending=0` 时 `retired=true` 仍拒绝新计量受理（排除仅因满额失败）、在途命令期间退役后经存储 `cancel_command` 原子取消并归还条数/字节且重放保持幂等，以及 `max_pending`/`max_pending_bytes` 取 `INT64_MAX` 的摘要、数据库写入与状态往返。独立审查未发现最近取消/调额提交的可复现正确性缺陷；文档明确 schema 1 发放不会解除 `retired`。完整 Release CTest 18/18、126.51 s（PG 65.50 s、fail-stop 0.04 s）通过。

- **source schema15 逻辑恢复**。在测试写入结束后对专用源库执行只读快照/逻辑备份→全新 UUID 库恢复成功；迁移 1–15（含 `0015_admission_account_lifecycle`）、20 张表非空，归档 12,703,978 字节，schema/migrations/完整主键与全行 hash 一致。恢复库保留，UUID 与临时详单不入文档；仍只证明逻辑恢复，不覆盖 HA/PITR、外部 keyring 或角色恢复。

- **管理面代他人取消与取消兼容性回归**。`CancelSubmittedCommandRequest`/`CellCommandCancelRequest` 增加可选 `actor`/`principal` 语义：自身取消要求当前 `message_write`，当前持有 `member_manage` 的调用者可通过通用 cancel 请求体的可选 `principal` 取消同一流内其他主体的 pending 命令，仍由存储事务重验当前 ACL/epoch/lifecycle 并执行相同的效果边界检查。真实 HTTP 验证仅 write 权限成员越权返回 403、`member_manage` 成功取消与重放、未知 target 404 与非法/冗余字段 400。同步验证 denied/failed 终态任务结果安装的精确重放、无 result 的取消任务拒绝迟到安装、取消重放忽略后续 retention 配置变化；修复 `test_cell_pg` 默认夹具随机命中共享测试库 sealed 分区的问题，只分配未占用分区。完整 Release CTest 18/18、123.44 s（PG 65.04 s、fail-stop 0.04 s），Catch2 1039 个用例，1038 通过、1 个 Windows 符号链接权限跳过，19,231,498 条断言。

- **受理账户在线重构与退役**。schema 0015 新增 `admission_accounts.retired` 与持久命令表 `admission_account_commands`，更新 `account_admission` 使退役账户拒绝新受理但仍允许既有命令归还条数/字节。`PostgresCellStore::reconfigure_admission_accounts` 在 partition 排他锁下按 principal 顺序核对显式 expected 配置、禁止新限额低于当前 pending/pending_bytes，并在同一事务写入持久摘要 claim；精确重放只按 claim 返回成功而不重查后续变更，同键改参数返回 `cell.identity_conflict`。`oly-provision` 接受严格 JSON `schema: 2` 并保持 `schema: 1` 行为/摘要不变；未完成的 hold 或退役后重放不重置计数。联合定向 `[admission_reconfigure],[provision],[cancel],[cell_pg]` 173 个用例、15,364,145 条断言通过，CLI 真实进程 6.590 s；逻辑恢复 fixture 9/9 通过，覆盖迁移 15、新列/命令表与退役约束探针。完整 Release CTest 18/18、130.23 s（PG 69.66 s、fail-stop 0.03 s），Catch2 1038 个用例、1037 通过、1 个 Windows 符号链接权限跳过、18,691,101 条断言。

- **受控命令取消**。`PostgresCellStore::cancel_command` 在 partition→stream→receipt→task 锁序下重验当前 epoch、生命周期与 actor ACL，仅在无 attempt、结果日志、候选、费用或 outbox 证据且无 hold/reconciliation 时原子写入 receipt/inbox cancelled 与 ready/claimed 任务 terminal，并释放受理条数/字节。`CellService::cancel_text_task` / `cancel_submitted_command` 及 `POST /v1/cell/streams/{stream}/model-tasks/{command}/cancel`、`POST /v1/cell/streams/{stream}/commands/{command}/cancel` 已接入；通用入口可选 `principal` 字段允许当前持有 `member_manage` 的调用者代同一流内其他主体取消，自身取消仍要求当前 `message_write`。终态非 cancelled、in-flight、hold、缺失和越权分别返回 409/404/403。终态安装 replay 仅确认具有已安装 result 的终态任务，不比较调用方重建批次字段，保留 denied/failed 等合法终态重放；无 result 的取消任务拒绝确认。取消重放忽略后来 retention 配置变化并保持原终态时间与保留期。定向 `[cancel]` 在补齐管理授权后通过真实 HTTP 验证写权限成员越权被拒、`member_manage` 成功取消与重放；完整回归计数见下方最新条目。

- **发放字节上限**。`oly-provision` 的 `admission_accounts` 新增可选 `max_pending_bytes`，显式指定要求 schema14 的字节列和四个输入触发器；省略兼容旧摘要、保留已有上限且新账户不设字节上限。显式值进入独立摘要域，记录约定 `oly.authority.admission_bytes.v1`。新命令只读核对既有上限，重放不补建、不改写占用。真实进程验证 schema12 拒绝、迁移至 14 后 64 项混合发放、逆序重放、身份与账户上限冲突及触发器停用回滚。联合定向 43 个用例、773887 条断言，CLI 6.053 s，Release CTest 18/18、125.54 s（PG 67.29 s、fail-stop 0.05 s），Catch2 1030 个用例、1029 通过、1 个 Windows 符号链接权限跳过、16685662 条断言。

- **受理字节预算与恢复**。0014 按实际写入的 inbox 与任务输入计量。条数和字节定向 9 个用例、732206 条断言，覆盖跨流竞争、任务超额回滚和终态归还。修正并行编写测试时 `require_pending` 参数数量不一致后，含发放切片的 Release CTest 18/18，130.22 s（PG 68.73 s），Catch2 1025 个用例，1024 通过，1 个 Windows 符号链接权限跳过，15860289 条断言。独立恢复测试 9/9，16.555 s，含迁移前条数占用和源库、恢复库逐回执核对。停写专用库完整逻辑恢复通过，迁移 1–14，19 张非空表，归档 10523113 字节。

- **受理账户原子发放**。发放定向 29 个用例、1619 条断言通过，包含重叠账户反序竞争、丢失 COMMIT 回复和保留已占额度。`scripts/test_provision_cli.py` 在全新 UUID 数据库用真实进程验证 schema5 旧摘要与冲突优先级、升级到 0012、逐个停用三个触发器后的拒绝和回滚、64 项发放、非零占用逆序重放、配置错误与退出码 0/2/3，核对两个输出通道。夹具已按项目 v1 的 ID 位序修正。设置 `OLY_PROVISION_TEST_EXE`、`OLY_N4_PG_BIN` 和专用回环 `OLY_N4_INTEGRATION_DSN` 后运行 `python -I -B -m unittest discover -s scripts -p test_provision_cli.py -v`。测试保留新库。

- **同步建流与受理额度**。schema12 兼容定向 7 个用例通过。迁移 0013 后验证零上限、满额和重放，联合定向 14 个用例、513587 条断言通过。首次编译 C2397 来自 PgConn 聚合参数错位，已改为按字段赋值。首次完整回归时连接池夹具随机命中 sealed 分区，现仅使用自行创建的活动分区。复测 Release CTest 18/18，140.44 s，Catch2 1011 个用例，1010 通过，1 个 Windows 符号链接权限跳过，14770237 条断言通过。独立逻辑恢复 9/9，19.449 s。专用测试库恢复通过，迁移 1–13，19 张非空表，归档 9861918 字节。

- **持久受理额度**。迁移 0012 为配置账户计量 accepted/running 回执，首次终态原子归还。`OLY_CELL_REQUIRE_ADMISSION_QUOTA=1` 要求账户及数据库能力。真实 PG 定向 7 个用例、396441 条断言，跨流竞争、四种终态、任务冲突回滚、丢回复和补资重放通过。HTTP 独立用例 485 条断言。Release CTest 18/18，124.87 s（PG 63.71 s），1010 个用例中 1009 通过、1 个 Windows 符号链接权限跳过，13777763 条断言通过。独立恢复测试 8/8。专用库逻辑恢复通过，19 张非空表、33 个受理账户、归档 9205814 字节。同步建流的临时占用另行处理。

- **后继扫描读取去重**。分页只取完整键、引用、摘要与组件长度，原日志在逐条加锁后读取并校验 SHA-256。页内复用同一事务已取得的分区锁与 schema10 检查，沿用逐条 ACL、终态及安装证明。激活结果移入原提案，省去额外批次复制及页预算二次编码。按代码路径每个成功行减少三次查询（迁移标记、分区、回执），未测端到端加速。撤销页尾主体权限时整页失败，原游标恢复权限后可续读。联合定向 64 个用例、3251549 条断言通过。Release CTest 18/18，122.88 s（PG 61.56 s、fail-stop 0.05 s）。Catch2 1003 个用例，1002 通过、1 个 Windows 符号链接权限跳过，12947591 条断言通过。

- **宿主接管禁装原批次**。`[prevented_host]` 非集成 5 个用例按种子 1–10 各运行一轮，每轮 639 条断言通过。真实 PG 和回环 HTTP 1 个用例、46334 条断言通过，验证单次外部请求、移交和普通关停快照重开后字节一致。Release CTest 18/18，124.46 s（PG 63.27 s、fail-stop 0.05 s）。Catch2 1002 个用例，1001 通过、1 个 Windows 符号链接权限跳过，12408250 条断言通过。排队中停止保留普通交接，执行中停止等待证明完成，读取失败和异常保留原批次。文件发布失败可重试，未覆盖进程崩溃前所有内存数据的持久性。

- **显式移交永久禁装的原批次**。`TaskRunner::take_prevented_root` 只接受完整结果键和精确候选引用。调用方接管完整原始证据，runner 仅在当前权威确认永久禁装后才释放对应槽。模拟端口 7 个用例、1238 条断言，真实 PG 单槽用例 44735 条断言全部通过。换主后两次扫描都保留原批次，移交后下一轮恢复已激活后继，上游 HTTP 请求共一次、业务 fact 一条。Release CTest 18/18、126.06 s（PG 65.57 s、fail-stop 0.04 s）。Catch2 996 个用例，995 通过，Windows 符号链接权限跳过 1 个，11966462 条断言通过。首次构建 C2607 暴露 C++20 Result 值构造缺少 noexcept 保证，现先构造返回容器再无异常移动。并行编辑期间测试夹具曾报 C1075，完整文件重建后通过。

- **固定原批次只读裁决**。启用 `exact_root_required` 后，无后继绑定的待确认批次走独立 `resolve_candidate`，由保存的批次和完整任务键派生引用。真实 PG 在同一事务校验当前权限、原证据、精确候选、安装关联与任务结果。原批次永久禁止时返回 `root_prevented` 和该引用，不附安装证明。混合 OLYH 重开后同身份、同结果的后继独立获得正向证明。runner 对历史 epoch 的 root 也只尝试精确确认，保留原批次，真正失权仍短路。组合定向 104 个用例、1378794 条断言通过。Release CTest 18/18，121.73 s（PG 61.92 s、fail-stop 0.06 s）。Catch2 988 个用例，987 通过，Windows 符号链接权限跳过 1 个，11533750 条断言通过。此片未改 schema 或 wire。前一片 `d6950ec` 的停写恢复验证了 1–11 迁移、18 张非空表、439 行 activation 和 7394555 字节归档。

- **未确认后继索引**。`0011_task_successor_recovery_index` 增加以 partition 和完整结果键排序的部分 B-tree，仅过滤已确认行。安装后未确认的记录仍在索引中。普通 `CREATE INDEX` 会阻塞该表写入，迁移时需排空写入。运行时保持 schema10 门槛，当前仓库的逻辑恢复验证要求完整 1–11 迁移链。PG 18.4 的专用库在 355 条 activation（277 条未确认）上，对同一空分区、起始游标和 LIMIT 4 的键查询，迁移前顺序扫描过滤 355 行并排序，迁移后 `Index Only Scan`、0 次回表。只测了选键步骤，未据此推算端到端加速。定向 `[successor_recovery],[successor_installation]` 39 个用例、1889903 条断言通过。Release CTest 18/18，123.78 s。独立六状态恢复演练 7/7，14.819 s，源库和恢复库均校验迁移登记及索引完整定义。专用测试源库的停写逻辑恢复通过，保留 UUID 恢复库。

- **显式恢复已激活后继**。schema10 下 Release 定向 `[successor_recovery],[task_storage_worker],[task_runner],[task_result_codec],[task_handoff_reconciler]` 129 个用例、1092722 条断言通过。完整 CTest 18/18，112.94 s（PG 54.85 s、fail-stop 0.04 s）。Catch2 980 个用例，979 通过，1 个因 Windows 账户无符号链接权限跳过，10423518 条断言通过。真实回环 HTTP 与 PG 覆盖首次安装、安装后换主确认、安装前换主保留原批次并用空槽完成另一任务。恢复期间执行器启动次数为零。多项分页和超预算首行续扫通过。初次并行编辑期间跨代夹具编译报 C2143，完整夹具落盘后重建通过。未改数据库结构。尚未解决所有槽都被陈旧批次占用时的进度问题。

- **后继绑定与恢复读取前置最终全量**：完整 Release build、codec/handoff/spool 定向 **55 个用例/32057 条断言**（54 通过/1 OS 符号链接权限跳过）及组合定向 `[successor_recovery]`（3 个真实 PG、1 个模拟端口） **4 个用例/215129 条断言**全部通过；Release CTest **18/18、110.20 s**（PG 53.02 s、fail-stop 0.05 s），Catch2 **958 个用例，957 通过/1 OS 符号链接权限跳过，9363129 条断言全部通过**。OLYC v1 字节 oracle 与 v2 固定 96 字节双引用/整帧 cap 通过；OLYH v1 嵌套 v1/v2、spool publish/reopen 保留完整 binding；discovery 状态矩阵、proposal-only absence、当前 ACL/identity 拒绝、只读确认不写 confirmed_at、scan 排除 confirmed 与 cursor 结束均实测。schema 未变，本片未重跑逻辑恢复；该片不含 runner 接线。

- **后继三边界 UNKNOWN 最终全量**：完整 Release build、`[deadline],[successor_installation]` 定向 **19 个用例/1146940 条断言**全通过；Release CTest **18/18、110.62 s**（PG 53.71 s、fail-stop 0.04 s），Catch2 **949 个用例，948 通过/1 OS 符号链接权限跳过，8417184 条断言全部通过**。三项专用 PG DSN 显式启用。activation/install/confirm 各断线和吞回复两路径，目标 COMMIT 完成、显式重试前独立可见性、完整快照/时间不变与单次 fact 均实测。安装故障显式跳过预加载读 COMMIT，确认读重试也计入 COMMIT；首轮错误计数与修复见上。生产/schema/wire 未变，本片未重跑逻辑恢复。

- **后继激活与精确安装最终全量**：完整 Release build、联合定向 **59 个用例/2918633 条断言**全部通过；Release CTest **18/18、107.41 s**（PG 47.04 s、fail-stop 0.04 s），Catch2 **948 个用例，947 通过/1 OS 符号链接权限跳过，7953201 条断言全部通过**，三项专用 PG DSN 显式启用。覆盖显式 activation/安装/确认、当前权威与完整证据、四版本 guard、exact replay/reopen/跨 owner 确认、业务失败原子回滚、PID 双胜序、旧 RR 屏障、半状态与 IMMEDIATE 后依赖破坏拒绝；旧候选、runner、worker 回归保留。独立 schema10 restore fixture **7/7、12.966 s、无 SKIP**，六状态、完整键/全列/schema/sequence 与恢复后约束通过。新 activation/install/confirm 的 COMMIT 丢回复尚无方法级故障注入，沿用公共 try_commit 语义与 exact 重放；不以 schema9 retain 的故障测试代替这三个新方法的故障实测。runner adoption、fixed pending 退出、文件退役与正式装配均未完成。

- **source schema10 逻辑恢复**：测试写入结束后，专用源库只读 snapshot/custom dump→全新 UUID 库恢复通过；migration 1–10、18 张表全非空，activation **66** 行、proposal **169** 行、root candidate **845** 行、journal **2563** 行，归档 **5336381 bytes**；完整主键/全行 hash、schema/migrations 一致。恢复库保留，源库无 sequence，sequence 由独立 fixture 验证。只证明 logical restore，不覆盖 HA/PITR、外部 keyring 或 role。

- **后继提案持久化最终全量**：完整 Release build、真实 PG 联合定向 **46 个用例/1635052 条断言**通过；Release CTest **18/18、100.66 s**（PG 42.12 s、fail-stop 0.04 s），Catch2 **935 个用例，934 通过/1 OS 符号链接权限跳过，6088109 条断言全部通过**，三项专用 PG DSN 均显式启用。覆盖 exact prevented-root 资格、完整认证/guard/当前权限、replay/reopen/owner 推进、受控双 store 唯一 winner、提案安装拒绝与业务状态不变、direct SQL immutable/资格约束。独立 schema9 restore fixture **7/7、6.337 s、无 SKIP**，三种 root 状态与一条 proposal、完整键/全行/schema/sequence、恢复后拒绝检查通过。真实提案 COMMIT 丢回复 UNKNOWN 未注入，现有代码语义及 reopen/replay 覆盖不冒称该故障实测。

- **source schema9 逻辑恢复**：测试写入结束后，专用源库只读 snapshot/custom dump→全新 UUID 库恢复通过；migration 1–9、17 张表全非空，proposal 21 行、root candidate 509 行、journal 2050 行，归档 **4623777 bytes**，完整主键/全行 hash、schema/migrations 一致。恢复库保留；源库无 sequence，sequence 由独立 fixture 验证。仅 logical restore，不覆盖 HA/PITR、外部 keyring 或 role。

- **候选引用哈希内存最终全量**：Release build、关联定向 **52 个用例/1176599 条断言**通过；完整 Release CTest **18/18、101.07 s**（PG 41.31 s、fail-stop 0.04 s）。Catch2 **929 个用例，928 通过/1 OS 符号链接权限跳过，5351741 条断言全部通过**，三项专用 PG DSN 显式启用。冻结 SHA 全切点与旧拼接 oracle 证明候选 v1 字节兼容；生产路径去除整批次拼接分配/复制，编码缓冲仍存在。未运行候选吞吐/时延基准，不宣称实测速度提升；schema/wire 不变，本片未重跑逻辑恢复。

- **恢复槽进度最终全量**：Release build 与定向 **24 个用例/130435 条断言**通过；Release CTest **18/18、99.43 s**（PG 40.35 s、fail-stop 0.04 s）。Catch2 **926 个用例，925 通过/1 OS 符号链接权限跳过，5082033 条断言全部通过**，三项专用 PG DSN 显式启用。覆盖单槽同页/跨页、分区游标回绕、固定 active/pending、异常先接管和真实 PG 两结果进度及零外拨。schema/wire 未变，本片未重跑逻辑恢复，沿用 `0747b2a` 的 schema8 fixture/source 证据。已有 active 仍可阻塞，successor、文件退役与正式装配未完成。

- **source schema8 逻辑恢复**：测试写入结束后，专用源库只读 snapshot/custom dump→全新 UUID 库恢复通过；migration 1–8、16 张表全非空，candidate 229 行、journal 1505 行，归档 3767098 bytes，完整主键/全行 hash、schema/migrations 一致。恢复库保留；源库无 sequence，sequence 由独立 fixture 验证。仅 logical restore，不覆盖 HA/PITR、外部 keyring 或 role。

- **永久安装栅栏最终全量**：完整 Release build、联合定向 **35 个用例/1030616 条断言**通过；Release CTest **18/18、99.52 s**（PG 39.40 s，fail-stop 0.04 s）。Catch2 **921 个用例，920 通过/1 OS 符号链接权限跳过，4828422 条断言全部通过**；三项专用 PG DSN 显式启用。真实 PG 覆盖 prevention/install 两种受控锁胜序、精确重放与当前权限、旧 RR 可见候选及候选插入前快照的版本屏障、跨表半状态拒绝；schema8 独立逻辑恢复 **7/7、4.067 s、无 SKIP**。schema 与 PG 专项静态复审未发现具体残留。禁止安装不证明外部失败，不释放 fixed pending、不提供 successor/文件退役/正式装配，N2 未完成。

- **精确候选恢复最终全量**：完整 Release build 与定向 **28 个用例/455551 条断言**通过，含真实 PG lookup absence/跨 store retain 竞争/confirmed 行/当前权限与精确证据、runner Unknown/异常/固定 pending，以及真实 HTTP journal-only candidate 重启。Release CTest **18/18、94.48 s**（PG 35.12 s、fail-stop 0.04 s）；Catch2 **914 个用例，913 通过/1 OS 符号链接权限跳过，4006031 条断言全部通过**。三项专用 PG DSN 显式启用。独立核心静态审查无具体残留发现；测试观察连接仅重试明确序列化冲突，生产错误不转 absence。schema/wire 未变，本片未重跑逻辑恢复，schema7 fixture/source 证据仍为下方已提交切片结果。无负向/替换协议、文件退役或正式装配，N2 未完成。

- **安装候选最终全量**：Release 构建及 CTest **18/18、93.19 s**（PG 32.97 s、fail-stop 0.05 s）通过；Catch2 **898 个用例，897 通过/1 OS 符号链接权限跳过，3499336 条断言全部通过**，三项专用 PG DSN 显式启用。定向 30/113962 全通过，含真实回环 HTTP+PG 候选闭环。默认关闭、单一不可变候选、无负向/替换协议及 journal-only 恢复禁用边界不变，N2 未完成。

- **候选切片首轮回归诊断**：首轮 Release CTest 17/18、96.56 s；普通 16 分片及 fail-stop 通过，PG 103 个用例中 102 通过/1 夹具失败，`Fixture::seed` 随机命中既有 sealed 分区。独立 PG 复跑 103/103、1629518 条断言通过（34.14 s）。将 5 处旧夹具统一改用 `next_unassigned_stream`，保留 sealed 拒绝、现有 owner/epoch 和事务约束，不删除旧数据；修复后整轮证据另列。

- **source schema7 逻辑恢复**：在测试写入结束后，对专用源库执行只读快照/custom dump→全新 UUID 库恢复成功；migration 1–7、16 张表全部非空，candidate 35 行、journal 1112 行，归档 3017591 bytes，schema/migrations/完整主键与全行 hash 一致。恢复库保留，UUID/临时详单不入文档。源库无 sequence，sequence 仍由独立 fixture 验证；不提供 HA/PITR、外部 keyring 或 role 恢复证明。

- **schema7 独立逻辑恢复 fixture**：Python unittest 7/7、3.534 s 通过，无 SKIP；真实新 UUID 源库/恢复库保留，migration 1–7、完整主键/全行 hash/schema/sequence 一致。候选 pending=1、installed/unconfirmed=1、confirmed=0，原 journal retained=1/installed=1；恢复后不可变/delete/半安装 COMMIT 拒绝与 FK `23503` 通过。候选 bytes 为不透明 SQL fixture，不证明 OLYB 适配器有效性；原业务源库未被种入数据，亦不提供 HA/PITR/keyring/role 恢复证明。

- **ULID 溢出边界最终全量**：Release CTest 18/18、131.23 s（PG 68.06 s，fail-stop 0.04 s）；Catch2 880 个用例，879 通过/1 OS 符号链接权限跳过，1779044 条断言全部通过，三项专用 PG DSN 显式启用。ULID/认证/交接关联定向 36 个用例，35 通过/1 同权限跳过，28065 条断言通过；底层、强类型身份和 HTTP/WS/RPC/配置解析调用方的有限静态检查未发现新增失败解引用。合法旧 ID 编码/字节映射不变；该结果不代表标准 ULID 字节互通已迁移。

- **本地交接最终全量**：冻结 Release build 与门禁定向 7 个用例/3170 条断言通过；CTest 18/18、134.62 s（PG 69.10 s，独立 fail-stop 0.05 s）。Catch2 共 878 个用例，877 通过/1 因 OS 符号链接权限跳过，1686154 条断言全部通过；三项专用 PG DSN 显式启用，不把 CTest 进程成功写成无 SKIP。首轮全量 17/18 的唯一失败是新增宿主同步 IO/锁未登记；已按精确执行域/令牌登记并补相邻文件与线程/休眠反向拒绝测试，未关闭扫描或放宽全局门禁。初次 fail-stop 探针检查未链接，随后缺少 PG DLL 路径超时；统一 CTest 依赖路径后复验通过。

- **宿主恢复基础最终全量**：Release CTest 17/17、132.67 s（PG 67.20 s），842 个用例/1442659 条断言，无测试 SKIP，三项专用 PG DSN 均显式启用。覆盖 OLYR 兼容、OLYC/OLYH 完整元数据/敌意帧边界、join 后原报告访问、真实 PG 跨 epoch 只读确认及 SHA 标准/边界向量。此前一次编译因 MSVC explicit Number 聚合初始化失败，已修；首轮定向 6 项外层夹具身份不匹配失败，保留完整原身份后复验通过，未放宽生产校验。
- **宿主恢复基础定向**：冻结版 Release build 通过，codec/SHA/worker、跨 epoch 安装确认及既有恢复/真实 HTTP+PG 集合共 47 个用例/484822 条断言通过；无测试 SKIP。专项静态审查未发现新增问题，受可信装配与现有数据库不可变/安装约束限制。

- **纯文本组件最终全量**：Release CTest 17/17、126.46 s（PG 60.86 s），818 个用例/967082 条断言，无测试 SKIP；三项专用 PG DSN 均显式启用。定向含 executor、HTTP 和真实 PG，共 71 个用例/552177 条断言通过。最终 close/ownership 专项静态审查无新增发现；此结论受同车道、源关闭和生命周期契约约束。

- **结果日志最终全量（含 0006 与 recovery 所有权修复）**：Release CTest 17/17 通过、111.08 s（PG 46.85 s），771 个用例/385699 条断言，无 SKIP；`OLY_PG_DSN`、`OLY_PG_DEADLINE_DSN`、`OLY_PG_POOL_DSN` 三项 DSN 均显式。定向 69 个用例/11881 条断言通过。
- **恢复演练扩展**：schema1–6 fixture 7/7 通过、5.354 s，journal retained=1/installed=1 与 FK `23503` 实际校验。
- **source schema6 逻辑恢复**：对停止写入的专用源库执行逻辑备份/新库恢复成功；migration 1–6、15 张表全非空（`task_result_journal` 126 行），custom archive 1,155,000 bytes，schema/migrations/全行 hash 一致；临时恢复库按报告保留，UUID 与临时详单不入文档。仅证明 logical restore，不覆盖 HA/PITR、外部 keyring 或 role。
- **核心历史回归（不含 CLI 新增测试及 0006）**：定向 54 个用例/6078 条断言通过；Release 全量 CTest 17/17、98.82 s（PG 35.05 s），732 个用例/376400 条断言，无 SKIP。`OLY_PG_DSN`、`OLY_PG_DEADLINE_DSN`、`OLY_PG_POOL_DSN` 三项 DSN 均显式，普通 PG、deadline/断连与连接池故障测试实际启用。
- **CLI 专项**：build 与 9 个用例/208 条断言通过；真实 exe 29 项通过，覆盖 first/replay/changed-limit conflict，used/reserved 保持 17/9，输出无 secret。
- **上批最终全量（不含当前 0006）**：Release CTest 17/17 通过、99.45 s（PG 36.02 s），741 个用例、376645 条断言，无 SKIP；包含 CLI 新增 9 个测试。`OLY_PG_DSN`、`OLY_PG_DEADLINE_DSN`、`OLY_PG_POOL_DSN` 三项 DSN 均显式设置。
- **逻辑恢复证据（migration 1–5，历史）**：PostgreSQL 18.4 的 source 只读 restore 成功；migration 1–5、14 tables 全非空，包含 `authority_provisions` 2 行，custom 归档 664610 bytes。source 无 sequence，sequence 恢复由独立 fixture 证明；脚本 7/7 真实独立库测试通过，FK 负例实际 SQLSTATE `23503`。临时数据库 UUID 详单不入文档。该轮不含 0006，当前 schema6 证据见上。
- **定向证据**：N1 API 40 个用例/35178 条断言；deadline 5/279；`[pool]` 14/4051（含既有 writer pool 用例）；memory identity 10/484；versioned review 11/638，两记忆组件独立复验 21/1122；最终 `[task_runner]` 26/2632（真实 PG 已启用）。各定向集合有自己的范围，不能相加后作为新增或全量用例总数。
- **测试布局**：当前为 16 个普通分片、`oly.pg` 与独立 `oly.task_host_failstop`（共 18 个 CTest 进程）；分片使用独立工作目录，默认串行，fail-stop 探针不连接数据库。门禁和 schema 通过 `OLY_SOURCE_ROOT`/`OLY_PG_SCHEMA_FILE` 定位。用例、断言及实际运行/SKIP 状态以当轮输出为准，不硬编码不可靠的源码声明总数。
- **故障测试启用**：deadline/断连与 pool 故障用例分别要求显式 `OLY_PG_DEADLINE_DSN`、`OLY_PG_POOL_DSN`，仅接受带明确端口、`dbname=oly_continuous_test` 的专用回环数据库；不设则显式 SKIP，不能拿普通 `OLY_PG_DSN` 的成功代替故障验收。故障注入不得指向业务库。
- **构建与启动**：Release 完整编译及 24 项 pool/query 实际启动边界检查通过；中文路径的 MSVC showIncludes 编码已修复，完整构建后 `ninja -n` 报 no work。后续源码增量仍需各自编译验证。

## 接续工作与约束

本批结果日志、纯文本任务组件及恢复证据已验收，最终全量证据见上方；不以切片通过推定生产接线或阶段出口完成。

1. **N1 收口**：固定费用提交点、受理条数/字节额度、原子发放/CLI、在线调额/退役、受控/管理代取消、最小权限运行组角色脚本、只读积压/计数审计及期限收束端口/worker opt-in 已验收；继续完成正式入口期限收束默认启用与告警、历史积压排空、控制命令保留容量、正式双角色部署与 `oly-server` 生产装配、跨 Cell 路由及同语义 Release 容量基线，不宣称跨分区总额度。
2. **N2 其余出口**：纯文本任务组件闭环、可选固定任务费用一次结算、OLYC/OLYH 恢复基础、本地 spool/保守核对/外置 shutdown slot 均已有组件验收；尚未接入正式入口。精确候选恢复、永久安装栅栏、schema9 提案与 schema10 显式激活/安装/确认、已激活后继的显式恢复及固定原批次移交已实现并验收；继续补陈旧后继退出、未决 claims 权威收束与文件安全退役。Unknown 后的某次 NotCommitted 不能证明前次未提交，替换必须经过明确权威协议，不能仅重新调用 revalidator。不能拿 shutdown spool 代替安装前持久化，亦不能拿候选切片代替全部停机/崩溃出口。继续推进 unknown 外部效果对账、可变 usage 计费、冷热执行、驱逐不丢唤醒、端到端 credit 与公平性。N2 整体仍未完成。
3. **N3 接线**：应用层权限/事务接线、旧 Store/View/runtime 按域迁入，补完整版本化结构、增量派生和预算重建；导演/分叉/配置/费用按依赖推进，N3 整体未完成。另将现有 ULID 文本位序兼容列入版本化迁移：当前 formatter 从 bytes[15] 低位遍历，字符串不保完整 raw ID 数值序，也不能未经转换当作标准 ULID byte 映射；本轮只修 spool 以完整 ID 排序，不静默改动旧 encode/decode 或既有持久身份。标准互通须有显式版本/转换与歧义回归。
4. **N4/N5**：非空逻辑恢复已验证；在外部 HA 环境具备后单独验收故障切换、持久证据及完整灾备，再按域转换与退出旧路径。逻辑恢复局部通过不完成 N4/N5，当前 `local_flush` 不扩张为生产 HA 承诺。

当前未记录外部阻塞。已解决的构建编码、writer 通知收尾、客户端 deadline、连接池与启动配置、记忆异常原子性、持久恢复扫描、epoch recovery 及 known-result journal 不再列作待实施项。旧路径的回执 claim 终生上限、全史恢复和拓扑耦合仍按 08 的边界推进。

各批次明确文件所有权，保留已有成果；先审查与验收，再由主代理按用户授权提交。测试使用隔离工作目录及专用数据库，不持久化或记录凭据；提交、部署、推送或外部发布均按用户实际授权执行。

## 关键历史证据

以下保留问题定位与早期验收的出处，不替代上方最新状态。

| 记录 | 证据与当前解释 |
|---|---|
| `9fb7e49` | 最初持续开发计划；现按当前状态与历史证据重整 |
| 本机构建/数据库基线 | MSVC 14.51 + Ninja + vcpkg（Boost 1.91、Catch2 3.15）；独立 PostgreSQL 18.4 临时 cluster，回环地址、独立数据目录，不改既有数据库目录或系统服务；0001 schema 实际应用 |
| 首轮全量 15/17 | fake WS 空帧源于权威历史补读后 fake 数据模型未同步，已修；另有 reflection SIGSEGV，随后通过 CDB 定位前一异步用例 writer notify 回投已销毁 io_context |
| `3550128` | Host 排空 writer 通知、RAII 异常收尾及 gateway 生命周期修复已提交；相关两例组合连续 25 轮通过，每轮 2 个用例/25 条断言，普通分片及后续全量通过。测试残留进程引起的 LNK1104 已随清理/重建解决，不作当前阻塞 |
| `1450db8` | N1 成员管理与可续传 HTTP/WS 已提交；40 个定向用例/35178 条断言通过。早期独立 PG 13.40 s 是当时证据，现已被最终全量覆盖 |
| `9bc3b62` | durable dispatch/runner 与 0002/0003 已提交；早期全量 17/17、79.93 s，DB 时钟恢复追加 PG 17.42 s；该提交未包含后续扫描恢复、生产装配或结算 |
| `8cc9398` | scoped recovery slot reserve 已提交；恢复容量在 claim 前预留，后续持久扫描/epoch recovery 由 `f98744d` 实现 |
| `6c46e67` | 客户端逐查询期限与 UnknownCommit 已提交；故障测试证明等待有界且不误报确定失败 |
| `52b441a` / `89f8db4` | scoped 稳定记忆身份重新落地，随后修复注册异常原子性；当前 10 个用例/484 条断言 |
| `7108a75` / `e5143c9` | pool 及启动 pool/query 配置分别提交，24 项实际启动边界检查通过；早期 pool 轮 17/17、92.30 s（PG 27.72 s）仅为历史证据 |
| `c0536b0` | 版本化审阅已提交并验收，11 个用例/638 条断言；与身份组件合计 21/1122，未接入旧运行时 |
| 恢复首版与并发审查 | 首版全量曾 17/17、93.00 s（PG 28.81 s），698 个用例/374444 条断言、无 SKIP；随后发现扫描前并发恢复窗口，已修复并由最终复验覆盖，不再列作当前问题 |
| `f98744d` | 持久恢复、0004 索引、完整 scope/attempt/generation/ACTIVE epoch 与 DB clock 校验、runner 共享恢复预算已提交；scope/真实 PG 覆盖扫描前/后并发恢复。最终 task_runner 26/2632，全量 17/17、92.28 s（PG 28.90 s），701 个用例/374693 条断言、无 SKIP，三项 DSN 均显式 |
| UTF-8 构建修复 | GBK showIncludes 曾导致 Ninja 重复全量编译；统一 UTF-8 并重新生成规则后，完整依赖记录与 full `ninja -n` no work 已确认，不再仅是 core 实验 |
| `f43d596` / `2a88f71` / `4571e0c` | 费用结算归属、固定费用服务和有界启动文件已提交；最终 17/17、96.45 s（PG 32.16 s），711 个用例/375934 条断言、无 SKIP；11 项定价启动检查及联合复验 11/1051 通过。此前全量暴露 bootstrap 夹具随机撞已有全局分区，现显式选未分配分区，生产拒绝外来 owner 的保护保留 |
