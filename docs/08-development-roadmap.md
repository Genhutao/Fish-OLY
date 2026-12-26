# 08 · 架构收敛与后续开发路线

**修订：2026-12-27。状态：记忆与召回四大增强已按依赖顺序三片递进同一批完成并逐片本地提交（见 07 §8.1.47–§8.1.49 与 09）：① 跨 owner 只读双能力位授权 MemoryShare（schema 0038，`d548f4a`）；② 外部 OpenAI 兼容向量模型输出账本与 hybrid/vector RRF 重排（schema 0039，`142d58c`）；③ RMContext 不可变钉住上下文账本、实时遗忘/撤权超控、多实例接管共享与自治 worker 召回策略开关（schema 0040，`a4892be`）。迁移由 37 升至 **40**（`world_migrations` 39 项覆盖 2–40），运行角色、逻辑恢复、provision CLI、双角色部署与 `test_build.py` 门禁全部同步到迁移 40 并通过；全树构建 `--check` 收敛，完整 Release CTest **18/18**（219.98 s，`oly.pg` 151.89 s，0 失败）。此前批次：F3 记忆召回增强（kind 过滤、同 persona 跨会话召回池、候选截断一致性与严格 UTF-8 查询解析，§8.1.46，`520e274`）已切片验收并本地提交（见 07 §8.1.46 与 09）；此前批次：列表读面第四批（同 owner 记忆跨作用域合并与角色/场景前缀过滤，§8.1.45，`1e8d207`）已切片验收并本地提交（`GET .../memories` 的 `persona`/`session` 改为可选精确过滤、owner 恒为认证调用者，支持同 owner 跨 persona/session/全 scope 合并列表并按 `(persona_id,session_id,memory_id)` 复合键集游标分页，保留精确 scope 下 `after_memory` 单独游标兼容，每个 item 带 `persona`/`session`，所有列表参数改 `raw_query_param` 严格解析；角色列表新增 `name_prefix`、场景列表新增 `title_prefix` 字面前缀过滤（支持 UTF-8 percent-decode）并补 `lifecycle` 枚举合法性校验；无 schema/迁移（保持 37）、无新 DSN/权限位；见 09 与 07 §8.1.45）；列表读面第三批（世界 owner 分页、API 审计键集过滤与预算治理列表校验收口，§8.1.44，`db2b854`）已切片验收并本地提交（新增 `GET /v1/cell/worlds/{world}/owners` 按 `principal_id` 键集分页；`GET /v1/auth/audit` 改为严格参数解析、支持 `before_seq` 键集游标与 `decision`/`status` 过滤并返回 `truncated`，修复 `limit=` 子串误匹配与 `0`/>512 静默回退；预算 roles/grants/owners 列表校验提升为 `src/budget` 领域函数并接入 `CellService` 与 PG store，角色游标强制 `(after_role_name,after_revision)` 成对；修复 `query_u64_checked` 空值静默忽略；无 schema/迁移（保持 37）、无新 DSN/权限位；见 09 与 07 §8.1.44）；列表读面第二批（世界角色/授权与场景成员/在场/访客分页，§8.1.43，`6561dba`）已切片验收并本地提交；列表读面过滤与分页批处理（世界列表新增 `lifecycle`/`created_by` 服务端过滤；`GET /v1/cell/worlds/{world}/scenes` 新增有界键集分页 `limit` 1..1024 默认 64、`after_scene`、`lifecycle` 过滤与 `truncated`，不再对超过 1024 场景硬失败；`GET /v1/auth/tokens` 新增 `limit` 1..256 默认 64、`after_digest`、`state=active|expired|revoked|all` 与 `truncated`；`GET /v1/auth/external/identities` 新增 `limit`、`issuer` 精确过滤、`(after_issuer,after_subject)` 键集游标与 `truncated`；新增严格原始查询参数解析对空/非法/超长值 fail closed 400；无 schema/迁移（保持 37）、无新 DSN/权限位；见 09 与 07 §8.1.42）已切片验收并本地提交（`53b4503`）；F3+ 作用域记忆列表读面（新增 `GET /v1/cell/worlds/{world}/memories` 精确 scope 有界键集分页：scope 由装配 tenant + 路径 world + 认证 owner + query persona/session 构成；默认仅返回当前可召回集合（overlay `active` 且保留分类 `retained`），正交 `kind=fact|summary|episode`、`state=active|deleted|merged|all`、`retention=retained|expired|forgotten|all` 过滤可放宽至审阅/审计；按稳定 `memory_id` 升序 keyset（`limit` 默认 32/上限 64、`after_memory` 非 nil ULID），响应含覆盖后有效内容/重要度、候选与覆盖 revision、状态与保留分类；新增领域 `MemoryListRequest`/`MemoryListPage`/`memory_kind_name`/`validate_memory_list_request` 与 store/service/gateway/HTTP 读面，PG 单语句单时钟快照与共享保留分类一致校验；无 schema/迁移（保持 37）、无新 DSN/权限位；见 09 与 07 §8.1.41）已切片验收并本地提交（`6094173`）；F1+ 世界列表读面（新增 `GET /v1/cell/worlds` 权限过滤有界键集分页：单只读快照内按数据库当前时间计算 owner 全权或 active 固定 revision 授权 OR 合并的有效权限，仅返回含 `perm_read_world` 的世界摘要，不含 canon/owners；`limit` 默认 64/上限 256、`after_world` 非 nil ULID；新增领域 `WorldSummary`/`WorldPage`/`WorldListRequest` 与 store/service/gateway/HTTP 读面，不可读世界省略不报 403；无 schema/迁移（保持 37）、无新 DSN/权限位；见 09 与 07 §8.1.40）已切片验收并本地提交（`0b45b49`）；F5++++ 导演注入转记忆后台对账 worker（新增 `app::DirectorMemoryReconcileWorker` 固定单后台线程按周期调用既有 `CellService::apply_director_memory_translations`，有界 `limit` 1..32 默认 8、interval 默认 1000ms 1..3600000、`retry_blocked` 默认 false，结果与累计诊断含 items/applied/blocked/unknown/truncated/failed 与告警分类 `director.memory_reconcile_failed|blocked|unknown`；`oly-server` 按显式 `OLY_DIRECTOR_MEMORY_RECONCILE_ACTOR` 装配并强制 `OLY_DIRECTOR_DSN`+`OLY_MEMORY_DSN`，可选 LIMIT/INTERVAL_MS/RETRY_BLOCKED 均入 `configured_cell_dsn` 键表与无 worker 拒绝分支，新增就绪探针 `director_memory_reconcile_worker`、指标 `oly_director_memory_reconcile_worker_*`/直方图与 `ThreadBudget` 行 `director_memory_worker`；无 schema/迁移（保持 37）、无新 DSN/路由；见 09 与 07 §8.1.39）已切片验收并本地提交（`998d17e`）；F5 自治步输出回写 F3 记忆（已提交步骤回执 `committed` 后、推进时间线/结束步骤/ack 前，把 `TextTaskResult.output` 经既有 `CellService::put_memory_revision` 写入精确同作用域 `(tenant,world,owner=actor,persona=actor,session)` 的 episode 记忆；`MemoryId`/命令由 `(tenant,world,session,actor,turn_seq,step_index)` 域分离确定性派生，先记忆后推进使崩溃/重试幂等收敛为一条；`memory_writeback`/`OLY_AUTONOMY_MEMORY_WRITEBACK` 默认开，`memory.unavailable` 静默、确定性拒绝计 `memory_write_rejections` 不阻塞、其他错误与 `UnknownCommit` 计 `memory_write_failures` 且步骤保持 `submitted` 下轮重试不丢输出；新增 `steps_remembered` 与三项指标、限频告警 68；无 schema/迁移/DSN/锁变更（保持迁移 37）；见 09 与 07 §8.1.38）已切片验收并本地提交（`7e20552`）；F3→F5 自治步骤记忆召回上下文（步骤提示词按同作用域 `(tenant,world,owner=actor,persona=actor,session)` 经 `CellService::recall_memory` 召回至多 8 条记忆为 `[memory]` 块，`memory_recall_limit`/`OLY_AUTONOMY_RECALL_LIMIT` 0..8 默认 4，`memory.unavailable` 静默、其他召回失败仅计 `recall_failures` 不阻塞步骤/不耗重试/不降级，`steps_with_memory` 与两项新指标；无 schema/迁移/DSN/锁变更；见 09 与 07 §8.1.37）已切片验收并本地提交（`fb1c7b8`）；OIDC 授权码登录（配置版本 4 `oidc_client`、discovery 端点/`response_types_supported`/PKCE 与客户端认证方式校验、进程内待完成登录台账 `ExternalLoginLedger`、`Oly::net::outbound_http_post` 有界换 token、`POST /v1/auth/external/authorize|complete`（PKCE S256 + 一次性 state + nonce，RS256/ES256 ID Token 校验）、`oidc_io` 线程预算与 `oly_auth_external_login_*` 指标；见 09 与 07 §8.1.36）已切片验收并本地提交（`3ed550d`）；F5++++++ 导演自治执行闭环（`director_autonomy_runs` CAS 检查点与 schema 0036、纯领域 `autonomy.hpp/.cpp` 确定性 tick/ack/advance 命令与 prompt、`app::AutonomyWorker` 经既有纯文本任务车道消费 turn→观察回执→推进时间线→游标 ack 与失败重试/驻留不静默消费、HTTP `GET .../director/autonomy` 与 `POST .../autonomy/retry`、`oly-server` 严格 `OLY_AUTONOMY_*` 装配/就绪探针/指标/线程预算修正，见 09 与 07 §8.1.34）已切片验收并本地提交（`3af23a9`）；远程 OIDC discovery 与 JWKS 自动刷新（新增有界出站 HTTP(S) 客户端 `Oly::net`：严格 URL/回环明文策略/超时/头部与响应体上限/受限重定向/TLS 证书链与主机名校验；`api::parse_oidc_discovery` 与 `fetch_oidc_jwks`；配置版本 3 `oidc_discovery_url`；`ExternalIssuerRing` 启动同步解析 + 固定单后台线程周期刷新/失败保留旧公钥集/显式 reload/按需节流刷新；兑换验签失败触发刷新；`server_main` `OLY_AUTH_EXTERNAL_OIDC_REFRESH_MS|RETRY_MS|CA_FILE` 严格解析；OIDC 刷新指标；见 09）已切片验收并本地提交（`e5ef7ed`）；统一进程监督入口 `oly-supervisor`（`app::supervisor::Supervisor` 纯策略状态机与严格环境配置、启动序 worker→server 与停机序 server→worker、指数退避重启/崩溃循环保护/配置拒绝退出码 2 快速失败、每子进程优雅停机宽限与 5 s 强杀确认、Windows Job Object/CTRL_BREAK 与 POSIX 进程组实现、`server_main`/`task_worker_main` `SIGBREAK` 适配、`scripts/test_two_role_deployment.py` 扩展真实托管/硬杀重启/有序停机/失败快速退出，见 09）已切片验收并本地提交（`bd309e3`）；非对称断言校验与 JWKS 热重载（`api::ExternalJwks` 解析 RSA 2048..4096/P-256 验签公钥、`verify_external_assertion` 支持 HS256/RS256/ES256 且算法与 issuer 密钥类型严格绑定、`ExternalIssuer` 增加 `jwks`/`jwks_file` 与配置版本 2、`ExternalIssuerRing` 配置及引用 JWKS 文件原子热重载并保留旧快照、`ServerConfig::external_issuer_ring`/`server_main` 接线与 reload 指标，见 09）已切片验收并本地提交（`a0fccaf`）；正式双角色部署与连接冒烟（迁移 0035 `partition_share_lock` SECURITY DEFINER 共享行锁能力与 5 个固定函数 definer 属性、运行角色仍无管理表 DML、`scripts/test_two_role_deployment.py` 管理/运行角色 + `oly-server`/`oly-task-worker` 双进程完成文本任务闭环与重启持久，见 09）已切片验收并本地提交（`b6ac348`）；外部身份映射与断言兑换（`api::ExternalIdentityDirectory` 有界 `(issuer,subject)→人类主体` 绑定与原子快照、`core::hmac_sha256` 与严格 base64url、受信任 issuer 的 HS256 紧凑 JWS 校验与一次性 jti 重放表、`POST /v1/auth/external/exchange` 匿名兑换、Owner 绑定/列表/撤销与自动发放人类主体、`server_main` `OLY_AUTH_EXTERNAL_ISSUERS_FILE` 与 `<root>/external_identities.v1.json`、身份指标，见 09）已切片验收并本地提交（`608d851`）；API 凭据持久化、过期与撤销（`api::Auth` SHA-256 摘要表、`ServerConfig::credentials_file` 原子快照与 fail closed、绝对 TTL/撤销/自撤销/列表路由、`OLY_API_TOKEN_TTL_MS`/`OLY_API_CREDENTIAL_CAPACITY`、重启存活与凭据 gauge，见 09）已切片验收并本地提交（`c253ef0`）；生产启动模式与显式安全引导（`oly-server` 默认生产模式、显式 `OLY_PLATFORM_OWNER` 与引导令牌文件、真实 provider/Cell 依赖前置校验、`ServerConfig::bootstrap_platform_owner` 持久引导与 fail closed、demo 显式 opt-in，见 09）已切片验收并本地提交（`854bea3`）；模型任务受理配置接入 `oly-server`（`app::cell_text_task::parse_config` 严格解析 `OLY_TEXT_TASK_PROVIDER/MODEL/CONFIG_VERSION/MAX_OUTPUT_BYTES/PARTITION`、缺 `OLY_CELL_DSN` 拒绝、`configure_cell` 应用 `text_task_*`/`max_output_bytes_limit`/`text_task_partition`、30 天保留期与不含凭据的启用日志，见 09）已切片验收并本地提交（`973993f`）；N1 收口·延迟直方图与阶段耗时观测（`Oly::obs` 固定桶 `Histogram` 与 Prometheus `_bucket/_sum/_count`、`oly-server` `oly_http_request_duration_seconds`、预算到期/权益对账 worker `on_tick` 耗时直方图、任务存储车道 `on_pump` 与 `oly_task_worker_pump_duration_seconds`，见 09）已切片验收并本地提交（`4bea6d1`）；N1 收口·运营指标导出与任务入口就绪面（`src/obs` 有界指标登记表与 Prometheus 文本、`oly-server` `GET /v1/metrics` 请求/响应/生命周期/回执/限流与 worker 诊断读数、`oly-task-worker` 可选运营 HTTP `/health/live|ready` 与 `/metrics`、`OLY_TASK_OPS_*` 严格配置与非回环明文策略，见 09）已切片验收并本地提交（`11ea254`）；N1 收口·期限收束运营告警与就绪装配（`app::BudgetExpiryWorkerDiagnostics`/`EntitlementReconcileWorkerDiagnostics` 与纯告警分类、线程安全散读、降级 tick 固定原因码 WARN 与待对账告警、`TaskStorageWorker` 期限告警分类、`api::ServerConfig::readiness_probes` 与 `Server::readiness()`、`/v1/health/ready` 组件级读数、`oly-server` worker 探针与启动日志，见 09）已切片验收并本地提交；N1 收口·历史积压排空（`oly-provision` schema 4、迁移 0034 的 `admission_backlog_drain_commands` 幂等账本、`PostgresCellStore::drain_legacy_backlog` 有界终结无证据无期限遗留回执、CLI 进程级与真实 PG 验收，见 09）已切片验收并本地提交（`33896f3`）；R1 共享 libpq 存储管道去重（新 `src/pg`/`Oly::pg`：`PgResult`/`Params`/`ErrorProfile`+`sanitized_error`/`Deadline`/`Sql`/行访问器/共享 `ConnectionPool` lazy+closeable 两模式；六个 `*_pg` 适配器复用结果与参数，五个复用连接池与期限，错误码/消息/池语义不变，完整行为回归见 09）已切片验收并本地提交（`4a04006`）；F3 遗忘策略（按完整 `MemoryScope` 版本化的保留策略修订、`memory.retention.set`/`memory.forget` 确定性命令与幂等重放、读时 `retained/expired/forgotten` 分类、过期/遗忘退出 recall/explain 与重建投影且不删改权威证据、遗忘后拒绝写入/恢复/合并并清除派生投影副本、HTTP `memories/governance|governance/retention|memories/{memory}/forget`，schema 0033）已切片验收并本地提交；F5+ 切点与保留 pin 到期（可选 `retention_ms` 保留窗口、读时 `active/pinned/expired`、过期切点默认隐藏可审计读取且不删事实、`timeline.cutpoint.reap` 有界释放到期 pin 回收派生部分索引，schema 0032）已切片验收并本地提交（`52bbc47`）；F2++ 场景消息治理（授权隐藏/恢复的不可变审核事件、不可变保留策略修订、读时按最新审核+数据库时间计算 visible/hidden/expired 且不删改消息事实、世界 `perm_moderate_scenes=bit15`、HTTP `governance|retention|moderation` 路由与 `include_hidden`，schema 0031）已切片验收并本地提交（`694b9e8`）；F4++ 权益后台自动对账调度（复用既有 worker 基建、有界周期 `apply` 双账本对账、`app::EntitlementReconcileWorker` 与 `oly-server` 显式 opt-in 装配）已切片验收并本地提交（`7374ccd`）；F4+ 预留到期收束（schema 0030、显式 TTL 租约、到期终态释放、不可变 `expire` 分录、有界 due 扫描、`app::BudgetExpiryWorker` 与 `oly-server` 显式 opt-in 装配）已切片验收并本地提交（`9406bd3`）；F5+++++ 世界级批量导演控制（schema 0029、有界会话集合原子 pause/resume/step、确定性逐会话命令与不可变批次/快照审计读面）已切片验收并本地提交；F5++++ 导演注入转记忆（schema 0028、注入同事务不可变翻译账本、确定性 memory/memory-command ID、显式 `apply` 经既有 F3 记忆权威幂等物化为 episode 候选 revision、读面与 HTTP 装配）已切片验收并本地提交；F2+ 场景消息实时订阅（WS `subscribe_scene`/`unsubscribe_scene`、授权重检、有界背压与 `resync`）已切片验收并本地提交；F5+++ 导演消费游标（schema 0027、消费水位/幂等 ack/pending 读面/按注入召回与 HTTP 装配）已切片验收并本地提交；F1 世界/角色/权限（`bcfbe40`）、F2 场景/共处/在场（`025bccf`）、F3 记忆作用域与检索（`9ac80cd`）、F4 预算会计与治理（`a41a57f`）已验收并本地提交；F5 时间线/谱系分支/切点已通过定向验收（schema 0021、真实 PostgreSQL/HTTP、记忆祖先可见性、脚本与回归证据见 09）；F4 边界增量（schema 0022 跨子树划拨/预留审计/账期报表/回收上界修正）、F5 持久导演控制面（schema 0023）、F4++ 订阅/权益装配（schema 0024 订阅意图账本→预算根授信翻译）与 F4+++ 订阅角色授予自动翻译（schema 0025 角色翻译账本→世界 grant.issue/revoke）、F5++ 导演运行时推进账本（schema 0026 tick→不可变 turn 意图）已验收（见下表和 09）。** 本文定义执行顺序；权威状态和验收规则以 [07-vnext-architecture.md](07-vnext-architecture.md) 的 C-ID～C-EVOLVE 及 §8.1.1/§8.1.5/§8.1.6/§8.1.7/§8.1.8/§8.1.9/§8.1.10/§8.1.11/§8.1.12/§8.1.14/§8.1.15 为准。下方旧 P 系列记录保留为历史基线，不继续作为默认排期；“完成”只表示当时切片，不能推出满足新契约。

## 功能架构主线（2026-12-18 重排）

原则：以世界引擎最初的“世界/会话/角色/记忆/权限/预算”哲学为准，以真实产品语义、算法与数据设计体现架构质量，同时保留分区、幂等、提交点权限、有界资源与可扩展性。近期底层正确性成果作为底座冻结，不再沿窄恢复故障窗口继续扩张；任何被证明不合理的旧实现可以按显式迁移替换。

| 阶段 | 功能目标与产物 | 数据/算法/性能设计 | 验收 |
|---|---|---|---|
| **F1 世界、角色与权限（切片已验收）** | 一等 `World` 聚合与控制流；版本化角色策略；成员授权、显式权限、委托/撤销级联；owner 保护；生命周期；PG 规范化投影 + REST 读面/写命令 | Cell 命令身份/摘要/回执/epoch 复用；角色策略不可变；授权固定 role revision；有效权限位集合与委托深度有界；按 `(tenant, world, principal)` 索引；世界控制行串行化低频配置写 | schema 0017 在真实 PG 应用；创建/重放/权限拒绝/角色 revision/委托防提权/撤销级联/最后 owner/生命周期/重启后读回/过期授权即时失权通过；本轮联合回归 `[world]` 19 个用例/5,050 条断言通过（F2 回归证据见 09） |
| **F2 场景、共处与在场（切片已验收）** | 世界内 `Scene`、参与者、持久在场租约、受限访客能力、场景消息；控制面走世界命令，数据面共置世界分区 | 心跳只更新租约行并记录最后命令/摘要以支持同命令重放，不写事件流/不推进世界流头；TTL/代次/过期索引；场景行锁分配每场景 seq；访客能力单场景隔离与过期/撤销；有界读面 1024/256/256KiB | schema 0018 在全新回环库应用；`[scene]` 13 个用例/2,709 条断言通过（领域、真实 PG、HTTP e2e），覆盖控制面创建/重放/更新/生命周期/重启读回、容量/离开/双连接并发心跳/心跳重放、TTL 过期与重新进入、访客隔离/撤销/到期、消息序号/冲突/分页、心跳与消息不推进世界事实流；`[world]` 19/5,050 无回归 |
| **F3 记忆作用域与检索（切片已验收）** | 显式 `MemoryScope`（tenant/world/owner/persona/session）、稳定 `MemoryId`+不可变 candidate revision、独立 overlay revision 与旧 32 字节指纹精确绑定；纯领域召回/explain、schema 0019 权威/投影分层、CellService/HTTP 读面与写命令；后续增量已扩展 kind 过滤、同 persona 跨会话召回池、跨 owner 只读双能力位授权（0038）、向量模型输出账本与 hybrid/vector RRF 重排（0039）与 RMContext 钉住上下文账本（0040，详见队列表 33–36 行） | 完整 scope 为隐私硬边界；谱系 `replay_chain` 切点过滤在评分前；确定性 Q16.16 五信号评分与同一求值路径 explain；ASCII/CJK 词法与实体/谓词/时间倒排；按 scope 增量投影 + watermark，变更只更新受影响记忆 | schema 0019、脚本兼容与正式 opt-in 入口实测通过：纯领域 7/251、真实 PG 6/850、HTTP 1/186；完整 Release CTest 18/18（159.07 s）、运行角色脚本 7/7、逻辑恢复 9/9（迁移 1–19）；覆盖 revision/overlay CAS、旧指纹一对一、跨主体零泄露、谱系切点/旁支、时态/衰减、recall/explain 同源、投影陈旧失败与重建 |
| **F4 预算会计与治理（切片已验收）** | 不可变预算分录、显式账期、预算树、分区 grant、事务预留/一次结算、根降级、用量读面；租户预算 owner/版本化角色/授权委托治理；订阅/权益只翻译为根授信与角色授予 | 自顶向下预分配 + 叶子行热点本地扣减；整数结算与 `limit = allocated_out + consumed + reserved + available` 构造不变量；账期 `open → closing → closed` 与显式结转；分录增量与 head 对账；并发预留行锁串行化 | schema 0020 在真实回环库应用（8 表/21 触发器）；纯领域 19/884、真实 PG 11/2421、HTTP 2/538 通过，覆盖并发不超支、结算一次与重放、回收不移动在途预留、关闭前置条件与结转、撤权/降级不回退为无限放行、用量与分录对账；运行角色脚本 7/7、逻辑恢复 9/9（迁移 1–20） |
| **F4 边界增量：跨子树划拨、预留审计与账期报表（切片已验收）** | 新 `budget.transfer` 在不相交非根子树间只移动未用额度（同父父行净零、跨父双方父行 `allocated_out` 同额移动，消费/预留不动），`transfer_out`/`transfer_in` 分录、幂等重放/异摘要冲突/UnknownCommit；预留键集审计读面；账期汇总与逐节点对账报表；修正 `budget_reclaimable` 为节点可用余额 | 四节点按 `node_id` 升序一次锁定；递归 CTE 检查祖先重叠；固定分录序号 0..3；SQL 聚合溢出守卫与逐节点增量/最新快照核对（总账一致仍检出反向篡改）；schema 0022 仅扩宽 kind 约束并新增审计索引 | schema 0022 在真实回环库应用；纯领域 19/973、真实 PG 13/3105、HTTP 3/823 通过，覆盖同父/跨父划拨、根/同节点/祖先-后代/目标父可用不足/消费预留锁定拒绝、重放与冲突、权限门禁、预留过滤分页截断、报表汇总与反向篡改不 reconcile、父节点回收上界；完整 CTest 18/18（316.90 s）；运行角色 7/7、逻辑恢复 9/9（迁移 1–22） |
| **F5 时间线、谱系分支与切点（切片已验收）** | 持久会话谱系图、fork/advance/sandbox/discard/rollback、不可变切点与保留 pin、分支隔离；F3 记忆 `include_ancestors` 祖先可见性接入 | 复用 `lineage` 纯图逻辑；深度 ≤8、fork 位点不写未来、advance 严格前进；切点=checkpoint 元数据锚 + 有界祖先链重建；pin 为追加式保留证据不删数据；内容级/跨分区 fork 留后续 | schema 0021 真实应用（4 表/9 触发器）；纯领域 36/599、真实 PG 8/1657、HTTP 5/956 通过，覆盖 fork/discard 封存子树/rollback/重启读回、切点双连接 pin 并发、分支隔离与记忆祖先零泄露；完整 CTest 18/18（174.14 s）、运行角色 7/7、逻辑恢复 9/9（迁移 1–21） |
| **F5+ 持久导演控制面（切片已验收）** | 按 `(tenant, world, session)` 持久导演状态（running / paused_autonomy / paused_full、Q16.16 倍率 0.25..16、单步 1..16、单调模式迁移与计数器）、不可变注入与召回标记、幂等命令回执与键集分页读面；世界 `perm_director` 权限位与生命周期门禁；CellService/Gateway/HTTP 与 `OLY_DIRECTOR_DSN` 显式装配 | 未初始化会话返回规范默认读且不物化行；封存会话拒绝全部导演写但可审计读/重放；注入/召回不可变追加不改水位；`director_control_resource` 域分离确定性资源、非 Cell 流；事务锁序世界 `FOR SHARE` → 回执 → 会话 `FOR UPDATE`；schema 0023（4 表/10 触发器、追加表禁 UPDATE/DELETE/TRUNCATE） | schema 0023 真实应用；纯领域 `[director]` 9/419、真实 PG 7/1811、HTTP 4/987 通过，覆盖默认读不物化、暂停/恢复/单步/倍率生命周期与模式限制、注入/召回不可变与重放/重复/未来目标/分页截断、动态授权撤销、冻结/归档拒写可读、封存拒写可读、重启读回、直接 SQL 篡改拒绝、双连接并发串行化、scope 与错误映射及未装配 fail closed；完整 CTest 18/18（见 09 历史记录）、运行角色 7/7、逻辑恢复 9/9（迁移 1–23） |
| **F4++ 订阅/权益装配（切片已验收）** | 按 `(tenant, unit, subscriber)` 持久订阅意图账本：subscribe（含取消后重新激活）/upgrade/downgrade/cancel、商业修订与连续 `applied_revision`、不可变翻译行（grant/downgrade 差额/全额）与幂等回执；显式对账 `apply` 以确定性预算命令把翻译入账为既有 `budget.grant`/`budget.downgrade`；复用预算治理权限（read / manage_periods）；CellService/Gateway/HTTP 与 `OLY_ENTITLEMENT_DSN` 显式装配 | 翻译与预算命令确定性派生（时间戳沿用原命令，预算命令 principal=原命令操作者）；`apply` 每订阅只取最早未应用一条、按 `translation_id` 升序、`limit` 1..32；成功记 `budget_entry`，确定拒绝 `blocked`+错误码，预算 COMMIT 不确定保持 pending 报 `unknown`，下次同命令重放不重复入账；锁序订阅行→翻译行；schema 0024（3 表/6 触发器、命令回执仅追加、三表禁删与截断守卫） | schema 0024 真实应用；纯领域 `[entitlement]` 8/329、真实 PG 5/1101、HTTP 3/647 通过，覆盖完整订阅生命周期与重放/冲突/重激活、翻译有序应用/blocked/retry_blocked、键集分页、并发完成与并发变更串行化、预算根 limit 与 usage `reconciled` 对账、治理授权/撤销后 blocked/恢复后重试、scope/输入/错误映射、直接 SQL 篡改拒绝与未装配 fail closed；完整 CTest 18/18（见 09）、运行角色 7/7、逻辑恢复 9/9（迁移 1–24） |
| **F4+++ 订阅角色授予自动翻译（切片已验收）** | 订阅头携带可选世界角色绑定；subscribe/cancel/重新激活同事务追加不可变角色翻译（grant_role/revoke_role）；`apply` 双账本逐条对账，把角色翻译翻译为既有世界 `grant.issue`/`grant.revoke`；确定性世界 grant ID 收敛同一意图的重放/重试；HTTP `.../role-translations` 读面与 `apply` 的 `role_items`；复用 `OLY_ENTITLEMENT_DSN` | 角色翻译 ID 与 `world::GrantId` 域分离确定性派生；每订阅取最早未应用一条、`retry_blocked` 重置 blocked、要求同订阅更早修订已 applied；确定性 grant ID 收敛、命令身份每次重试新铸；成功记 applied，确定拒绝 blocked+机器错误码，COMMIT 不确定 pending 报 unknown，`grant_exists`/`grant_already_revoked` 幂等收敛；actor 为订阅原操作者，委托签发 grant 要求角色 `max_delegation_depth>=1`；schema 0025（订阅加 2 列、1 表/2 触发器、禁删与截断守卫） | schema 0025 真实应用；纯领域 `[entitlement]` 10/472、真实 PG 8/1836、HTTP 4/1071、gate 7/4118 通过，覆盖绑定订阅→世界 grant、升级/降级保留绑定、取消撤销、重新激活确定性新 grant、缺失角色 blocked 后发布重试、受限操作者权限 blocked 后授予可委托角色重试、scope/输入/分页；完整 CTest 17/18（唯一失败分片单独重跑通过，flaky）、运行角色 7/7、逻辑恢复 9/9（迁移 1–25） |
| **F4+ 预留到期收束（切片已验收）** | 预留可选 `expiry_policy=manual|lease`（lease 必带 TTL）；manual 过期仍仅信息字段、永不自动释放；到期 `budget.expire` 把到期 lease 终态置 `expired` 并释放在途 `reserved`，写不可变 `expire` 分录/幂等回执/`UnknownCommit`；`GET /v1/cell/budget/due-reservations`、`POST .../reservations/{reservation}/expire`；`app::BudgetExpiryWorker` 有界周期扫描与 `oly-server` 显式 `OLY_BUDGET_EXPIRY_ACTOR/UNIT` 装配 | 预留摘要保持 manual 向后兼容（仅 lease 增加字段）；DB 时间判定到期、node→reservation 行锁序、`expire` 分录快照与 usage 对账；due 扫描按 `(expires_at_ms,reservation_id)` 键集且 `limit` 1..256；worker 逐条经 CellService 签发命令、冲突/不存在/不再到期 skipped、未知 COMMIT 计 unknown 不伪造失败、线程预算登记与停机 join；schema 0030（无新表，迁移 30，预算门禁 30） | schema 0030 真实应用；纯领域 `[budget]` 20/1043、真实 PG `[integration][cell_pg][budget]` 15/4121、HTTP `[integration][api][cell][budget]` 4/1171 通过；gate 7/4178；完整 CTest 18/18（160.08 s，`oly.pg` 128.50 s）、运行角色 7/7 与逻辑恢复 9/9（迁移 1–30） |
| **F4++ 权益后台自动对账调度（切片已验收）** | 复用既有 worker 基建，固定线程按周期调用既有 `CellService::apply_entitlement_translations`，按订阅有序推进预算翻译（确定性预算命令）与角色翻译（世界 `grant.issue/revoke`）；`app::EntitlementReconcileWorker` 与 `oly-server` 显式 `OLY_ENTITLEMENT_RECONCILE_*` 装配；无 schema/路由变更 | 每 tick 串行、`batch_limit` 1..32、`interval` 1..3600000ms；默认只处理 pending、`retry_blocked` 显式开启才重置 blocked；结果按 `budget_items`/`role_items`/`applied`/`blocked`/`unknown`/`truncated` 报告，准备失败带机器错误码 fail closed；UnknownCommit 保持 pending 由下一 tick 以同一确定性意图收敛；线程预算登记 `entitlement_worker` 并 join 停机 | 纯领域 `[entitlement]` 11/484、真实 PG `[integration][cell_pg][entitlement]` 9/2377、HTTP `[integration][api][cell][entitlement]` 4/1175 通过；gate 7/4208；完整 CTest 18/18（146.00 s，`oly.pg` 124.20 s）、运行角色 7/7 与逻辑恢复 9/9（迁移 1–30） |
| **F5+ 切点与保留 pin 到期（切片已验收）** | 切点创建与 pin 追加可选 `retention_ms`（0 永久或 100ms..10 年），自动创建 pin 共享切点窗口；派生状态 `active/pinned/expired` 与 `pin_count`（仅未释放未过期）；默认切点列表隐藏过期、`include_expired` 审计读、按 id 读带 state；有界 `timeline.cutpoint.reap` 释放到期未释放 pin（行保留）回收部分索引并统计过期切点；不删切点、无后台 worker、无新 DSN/权限位 | 过期由 DB 当前时间读时判定，`expired_at = created + retention`；pin 过期不可复活（`timeline.cutpoint_expired` 409）；reap 锁序按 `(expires_at_ms, pin_id)` 升序 `FOR UPDATE` 后逐条写 `released_at_ms=now`、`CommandKey` 摘要/幂等回执 `reaped.r.e`；摘要仅非零保留追加保持旧回执重放；schema 0032（两表各加 2 列/CHECK、pin 守卫纳入列、2 部分索引、迁移 32 门禁） | schema 0032 真实应用；纯领域 `[timeline]` 37/653、真实 PG `[integration][cell_pg][timeline]` 9/2395、HTTP `[integration][api][cell][timeline]` 6/1489、gate 7/4208 通过；完整 CTest 18/18（192.81 s，`oly.pg` 130.33 s）、运行角色 7/7、逻辑恢复 9/9（迁移 1–32） |
| **F2++ 场景消息治理（切片已验收）** | 场景消息授权隐藏/恢复的不可变审核事件（`hide`/`restore`，每 `(scene,seq,revision)` 唯一、`(scene,command_id)` 唯一，FK 绑定消息 ON DELETE RESTRICT）与不可变保留策略修订（`retention_ms=0` 关闭或 100ms..10 年）；读时按最新审核 + 最新策略与数据库当前时间计算 `visible/hidden/expired`，普通读过滤隐藏/过期、`include_hidden=1` 额外要求世界 `perm_moderate_scenes`（bit15）并返回有效状态；治理读 `GET .../governance|messages/{seq}/moderation`、写 `POST .../retention|messages/{seq}/moderation`；不删改消息事实，无后台清理或新 DSN | 审核隐藏优先于过期；`hide/restore` 与保留策略按世界分区 guard→场景行 `FOR UPDATE`→权限/active 场景→回执查重/修订递增插入；同命令同摘要重放原行、异摘要 `scene.identity_conflict`、重复同动作 `scene.moderation_conflict`、缺失消息 `scene.message_not_found`、冻结/归档拒写可读；保留策略缺省读返回 revision 0 不物化；schema 0031（2 表/4 触发器：两表行守卫拒绝 UPDATE/DELETE、两表复用截断守卫，迁移 31 门禁） | schema 0031 真实应用；纯领域 `[scene]~[integration]` 11/631、真实 PG `[integration][cell_pg][scene]` 6/1801、HTTP `[integration][api][cell][scene]` 10/3863、`[world]~[integration]` 10/2076、gate 7/4208 通过；完整 CTest 18/18（185.00 s，`oly.pg` 124.71 s）、运行角色 7/7、逻辑恢复 9/9（迁移 1–31） |
| **F5++ 导演运行时推进账本（切片已验收）** | 持久导演控制面之上增加不可变 turn 意图账本：有界 tick 把 mode/rate/注入/召回状态折叠成确定性推进意图（自治推进量、Q16.16 余数、可见水位），供后续运行时执行器消费；turn 不修改 timeline committed_seq、不删事实、不消费注入/召回；HTTP `.../director/tick|turn|turns`；复用 `OLY_DIRECTOR_DSN` | Q16.16 推进决策 `(acc+rate*ticks)/65536`、余数 [0,65536) 精确携带、单 tick 硬上限 16（超限饱和）、paused 零推进；每 tick 独立决策（前序余数固定 0、余数仅审计）保持无状态可重放；确定性 `DirectorTurnId` 与规范摘要、独立回执表（不改写 0023 约束）、锁序世界→回执→会话 `FOR SHARE`→状态 `FOR UPDATE`→插入；schema 0026（2 表/5 触发器、禁删与截断守卫） | schema 0026 真实应用；纯领域 `[director]` 13/485、真实 PG 8/2184、HTTP 5/1278、gate 7/4118 通过，覆盖半数累加/倍率饱和/paused 零推进、幂等重放/异摘要冲突/键集分页、直接 SQL 篡改与截断拒绝、权限与 scope 门禁；完整 CTest 18/18（300.75 s）、运行角色 7/7、逻辑恢复 9/9（迁移 1–26） |
| **F5++++ 导演注入转记忆（切片已验收）** | 每条已提交注入同事务写一条不可变身份翻译行；显式 `apply` 按 `translation_id` 升序取有界批次，经既有 F3 `memory.revision.put` 把注入物化为注入主体的 episode 候选 revision（owner=persona=操作者、session=注入会话）；状态 pending/applied/blocked，applied 终态、blocked 可重试；HTTP `POST /v1/cell/director/memory-translations/apply` 与 `GET .../timeline/sessions/{session}/director/memory-translations`；复用 `OLY_DIRECTOR_DSN` + 既有 `OLY_MEMORY_DSN` | 确定性 `translation_id`/`memory_id`/`memory_command` 域分离派生（memory command 保留原注入命令 ULID 时间戳前缀）；`prepare` 只选 active 世界且 actor 按 DB 时间持 `perm_director`，联表取注入正文并锁翻译行，`retry_blocked` 重置 blocked；memory 命令经既有摘要/签名/校验执行，成功记 candidate revision，`memory.commit_unknown` 留 pending 报 unknown，确定拒绝折叠为合规机器错误码记 blocked；schema 0028（1 表/2 触发器、禁删与截断、身份不可变与状态转换守卫，门禁 28/10 表） | schema 0028 真实应用；纯领域 `[director]` 19/823、真实 PG 9/2748、HTTP 8/2287 通过，覆盖确定性 ID 与敏感性、注入同事务 pending 与重放去重、权限/冻结/过滤、applied 幂等与冲突、blocked 重试、直接 SQL 篡改拒绝、HTTP apply→F3 记忆读回与召回、隐私 scope 隔离、重复 apply 不重复物化与缺记忆存储 fail closed；gate 7/4148；完整 CTest 18/18（179.51 s，`oly.pg` 119.64 s）、运行角色 7/7、逻辑恢复 9/9（迁移 1–28） |

| **F5+++++ 世界级批量导演控制（切片已验收）** | 显式 1..32 个唯一会话的有界批次动作 pause/resume/step；单事务原子执行逐会话既有状态迁移，逐会话确定性命令 ID 与完整结果状态快照；不可变批次回执与只读审计分页；HTTP `POST .../timeline/director/batches` 与 `GET .../batches[/{batch}]`；复用 `OLY_DIRECTOR_DSN` | 会话集合按 16 字节 ID 升序规范化为单一摘要字段，摘要无关输入顺序、敏感于动作/mode/n/会话/世界/主体/命令；`batch_id` 与逐会话命令域分离派生；`ON CONFLICT` 回执冲突校验实现重放/异请求冲突；锁序世界 `FOR SHARE`→`perm_director`→批次回执→会话与状态 `FOR UPDATE`（按 ID 升序）；任一失败整批回滚；schema 0029（2 表/6 触发器：批次/条目不可变、动作-结果一致守卫、延迟完整性恰 N 条、删改截断拒绝，门禁 29/12 表） | schema 0029 真实应用；纯领域 `[director]` 21/942、真实 PG 10/3255、HTTP 9/2693 通过，覆盖原子暂停/恢复/单步、失败整批回滚、精确重放与同命令冲突、封存/未知会话/冻结世界/越权/scope 门禁、不可变详情快照、keyset 分页、直接 SQL 篡改与延迟空批 COMMIT 拒绝；gate 7/4148；完整 CTest 18/18（233.52 s，`oly.pg` 133.22 s）、运行角色 7/7、逻辑恢复 9/9（迁移 1–29） |
| **F5++++++ 导演自治执行闭环（切片已验收）** | 持久执行器检查点（活动 turn/步骤/`none`·`submitted`·`failed` 三态/`step_attempts`/预留 `step_command`/机器错误码）+ 有界 `app::AutonomyWorker`：running 会话 tick→认领最早 pending turn→纯文本模型任务提交/观察→已提交输出回写同作用域 F3 episode（确定性 id/命令，`OLY_AUTONOMY_MEMORY_WRITEBACK` 默认开）→推进时间线 `committed_seq`→下一步 prompt（前序模型输出+未召回注入+同作用域 F3 记忆召回）→游标 `ack`→idle；失败有限重试后驻留不吞注入、显式 retry 恢复；新会话默认 `paused_autonomy`，只有显式 `resume` 才纳入自治以避免未经授权的模型调用/费用；HTTP `GET .../director/autonomy` 与 `POST .../autonomy/retry`；`oly-server` `OLY_AUTONOMY_*` 装配/就绪/指标/线程预算 | 流绑定 `StreamId = session bytes`（不隐式建流；缺流/无流 ACL/分区不匹配会话跳过不拖累就绪）；步骤命令先 CAS 落盘再提交，`lookup_text_task_receipt` 按原命令核对回执，UnknownCommit 重试原命令；tick/ack/advance 命令域分离确定性（ack 总同时具名两水位保证命令→摘要唯一）；CAS revision 乐观锁与直接 SQL 守卫禁 DELETE/TRUNCATE；schema 0036 执行检查点 + schema 0037 仅调整数据库默认值（既有状态不改写，门禁 37/13 表） | 纯领域及真实 PG/HTTP/回环模型端到端验证新会话默认无模型任务、显式 resume 才执行，暂停/恢复、幂等重放、重启与失败恢复均通过；完整验收数字见 09 |

**后续切片队列（2026-12-20 排定）。** 下表把各切片“尚未覆盖”清单中未冻结的功能项与不合理的旧实现排成执行顺序。每项沿用同一验收纪律：领域 / 真实 PG / HTTP 定向、运行角色脚本与逻辑恢复、完整 CTest、07/08/09/AGENTS/README 同步；状态与验收证据在 09 跟踪。并行切片各自在独立 worktree 中实现，由主会话合并后做全量回归。

| 顺序 | 切片 | 目标 | 迁移 | 状态 |
|---|---|---|---|---|
| 1 | F5+++ 导演消费游标 | 每会话 turn / 注入消费水位、有界 `pending` 读面、幂等 `ack`；召回对未消费注入即时生效 | 0027 | 已完成（2026-12-21：`a791032`/`15b4601`） |
| 2 | F2+ 场景消息实时订阅 | `subscribe_scene`：补发 → `sync` → 实时；授权同 REST 读面，有界缓冲与 `resync` 背压 | — | 已完成（2026-12-22：`bc80af3`） |
| 3 | F5++++ 注入转记忆 | 导演注入经不可变翻译账本物化为 F3 记忆候选 revision，`apply` 幂等对账 | 0028 | 已完成（2026-12-22） |
| 4 | F5+++++ 世界级 / 多会话批量导演控制 | 世界级批量暂停 / 恢复 / 步进，逐会话命令与审计，有界批次 | 0029 | 已完成（2026-12-22：`f42118f`） |
| 5 | F4+ 预留到期收束 | 显式 lease TTL、到期终态 `expired` 释放在途额度、不可变 `expire` 分录、有界 due 扫描与收束 worker | 0030 | 已完成（2026-12-22：`9406bd3`） |
| 6 | F4++ 权益后台自动对账调度 | 有界周期 `apply`（预算翻译 + 角色翻译），复用既有调度基础设施 | — | 已完成（2026-12-22：`7374ccd`） |
| 7 | F2++ 场景消息治理 | 授权隐藏 / 审核标记与保留到期（不删事实） | 0031 | 已完成（2026-12-23） |
| 8 | F5 保留到期 | pin / cut 保留到期与派生索引回收（不删切点） | 0032 | 已完成（2026-12-23：`52bbc47`） |
| 9 | F3 遗忘策略 | scope 级保留规则与不可逆 `forget` 覆盖 | 0033 | 已完成（2026-12-23） |
| 10 | R1 PG 存储管道去重 | 各 `*_pg` 私有的 libpq 结果 / 参数 / 期限 / 连接池副本合并为共享模块，行为不变、测试先行 | — | 已完成（2026-12-23：`4a04006`；`src/pg` 共享模块、6 个适配器结果/参数复用、5 个连接池/期限/Sql 复用，`cell_pg` 传输与 `memory_pg` execute 通路保留） |
| 11 | N1 收口 | 期限收束默认启用与告警、历史积压排空、`oly-server` 就绪装配 | 0034（历史积压） | 基本完成（2026-12-23：历史积压排空 `33896f3`；期限收束运营告警与 `oly-server` 就绪装配已切片验收；运营指标导出与任务入口就绪面 `11ea254` 已切片验收；模型任务受理配置 `973993f`、生产启动模式/显式安全引导 `854bea3`、API 凭据持久化/过期/撤销 `c253ef0`、外部身份映射/断言兑换 `608d851` 与正式双角色部署/连接冒烟 `b6ac348`（迁移 0035）已切片验收，见 09；控制命令保留容量冻结、外部告警路由/OTLP、统一编排进程监督仍待外部环境/后续） |
| 12 | 运营指标导出与任务入口就绪面 | 有界指标登记表 + Prometheus 文本；`oly-server` `/v1/metrics` 与 worker 诊断指标；`oly-task-worker` 独立 `/health/live|ready`、`/metrics` 与严格监听配置 | — | 已完成（2026-12-23：`11ea254`；`src/obs`、`Oly::obs`，`[obs][metrics]` 4/75、`[unit][app][task_worker][ops]` 3/73、API 指标 1/22、gate 7/4328、完整 CTest 18/18（234.63 s）） |
| 13 | 延迟直方图与阶段耗时观测 | `Oly::obs` 固定桶 `Histogram`（Prometheus `_bucket/_sum/_count`）；`oly-server` HTTP 请求耗时、预算到期/权益对账 worker tick 耗时、任务存储车道 pump 耗时直方图与观察者异常隔离 | — | 已完成（2026-12-24：`4bea6d1`；`[obs][metrics]` 6/113、API 指标 1/27、生命周期 3/159、task storage 25/910、worker tick 观察者 1/21 与 1/18、gate 7/4328、真实任务进程指标含 pump 直方图、完整 CTest 18/18（194.82 s）） |
| 14 | 模型任务受理配置接入 `oly-server` | `app::cell_text_task::parse_config` 严格组解析；`configure_cell` 设置服务端固定 supplier、输出上限与分区范围；30 天保留期约束与启用日志 | — | 已完成（2026-12-24：`973993f`；`[unit][app][cell_text_task]` 3/102、gate 7/4343、真实 `oly-server` 进程配置拒绝与启用冒烟、完整 CTest 18/18（187.65 s）） |
| 15 | 生产启动模式与显式安全引导 | `oly-server` 默认生产模式；`OLY_PLATFORM_OWNER` + `OLY_API_BOOTSTRAP_TOKEN_FILE` 引导；生产前置校验（Cell DSN/禁止 bootstrap/真实 provider/禁止 FakeProvider）；`ServerConfig::bootstrap_platform_owner` 持久 `AddPrincipal`、共享日志激活后引导、既有身份缺 Owner fail closed；demo 显式 opt-in | — | 已完成（2026-12-24：`854bea3`；`[unit][startup]` 7/90、`[unit][app][server_bootstrap]` 2/48、`[golden][api][lifecycle][bootstrap]` 1/19、`[golden][api][lifecycle]` 4/178、gate 7/4358、真实生产/重启与 demo 进程冒烟、完整 CTest 18/18（197.59 s）） |
| 16 | API 凭据持久化、过期与撤销 | `api::Auth` SHA-256 摘要索引与生命周期元数据；`ServerConfig::credentials_file` 原子快照（仅摘要、严格校验、fail closed）；`POST /v1/auth/tokens\|service-tokens` 可选 `ttl_ms`、`POST /v1/auth/revoke`、`GET /v1/auth/tokens`、`POST /v1/auth/tokens/{digest}/revoke`；`OLY_API_TOKEN_TTL_MS`（默认 24h）与 `OLY_API_CREDENTIAL_CAPACITY`；`oly_api_credentials*` 指标 | — | 已完成（2026-12-24：`c253ef0`；`[api][auth][credentials]` 3/88、`[api][auth]` 9/257、`[golden][api][lifecycle][auth]` 1/97、`[golden][api][lifecycle]` 5/275、gate 7/4388、真实服务重启冒烟、完整 CTest 18/18（200.54 s）） |
| 17 | 外部身份映射与断言兑换 | `api::ExternalIdentityDirectory` 有界 `(issuer,subject)→人类主体` 绑定/原子快照；`core::hmac_sha256`+严格 base64url；受信任 issuer 的 HS256 JWS 校验与一次性 jti 重放表；匿名 `POST /v1/auth/external/exchange`；Owner 绑定/列表/撤销/自动发放人类主体；`OLY_AUTH_EXTERNAL_ISSUERS_FILE` 与 `<root>/external_identities.v1.json`；外部身份指标 | — | 已完成（2026-12-24：`608d851`；`[api][external_identity]` 5/188、`[core][hash]` 7/874、`[golden][api][lifecycle][external_identity]` 1/91、`[golden][api][lifecycle]` 6/366、gate 7/4418、真实进程重启冒烟、完整 CTest 18/18（195.60 s）） |
| 18 | 正式双角色部署与连接冒烟 | 迁移 0035：`partition_share_lock` SECURITY DEFINER 共享行锁 + 5 个固定函数 definer 属性；运行角色仍无 `partitions`/`identity_issuers` DML；运行角色脚本门禁升 35；`scripts/test_two_role_deployment.py` 管理角色迁移/发放/角色组 + 双 LOGIN 进程 + 回环 provider 完成文本任务闭环与重启持久 | 0035 | 已完成（2026-12-24：`b6ac348`；辅助单测 2、双角色冒烟 1（5.74 s）、运行角色 7/7、发放 CLI 1/1、逻辑恢复 9/9（迁移 1–35）、完整 CTest 18/18（181.14 s，`oly.pg` 119.63 s）） |
| 19 | 非对称断言校验与 JWKS 热重载 | `api::ExternalJwks` 解析 RSA 2048..4096/P-256 验签公钥；RS256/ES256 验签与算法混淆拒绝；配置版本 2（`secret_hex`/内联 `jwks`/`jwks_file`）；`ExternalIssuerRing` 原子热重载并保留旧快照；`ServerConfig::external_issuer_ring`/`server_main` 装配；reload 指标 | — | 已完成（2026-12-24：`a0fccaf`；`[api][external_identity]` 9/393、`[golden][api][lifecycle][external_identity]` 2/112、`[golden][api][lifecycle]` 5/275、gate 7/4418、真实进程配置拒绝/启用冒烟、完整 CTest 18/18（177.46 s，`oly.pg` 116.00 s）） |
| 20 | 统一进程监督入口 `oly-supervisor` | `app::supervisor::Supervisor` 纯策略状态机与严格环境配置；启动 worker→server、停机 server→worker；退避重启/崩溃循环/配置拒绝退出码 2 快速失败；优雅宽限与强杀确认；Windows Job Object/CTRL_BREAK、POSIX 进程组；`server_main`/`task_worker_main` `SIGBREAK`；双角色冒烟扩展真实托管/硬杀重启/有序停机/失败快速退出 | — | 已完成（2026-12-25：`bd309e3`；`[unit][app][supervisor]` 10/236、gate 7/4463、`scripts/test_two_role_deployment.py` 3 个用例/7.52 s、完整 CTest 18/18（203.37 s，`oly.pg` 136.77 s）） |
| 21 | 远程 OIDC discovery 与 JWKS 自动刷新 | `Oly::net` 有界出站 HTTP(S) GET（严格 URL、仅回环 http、TLS 校验、总超时、头部/响应体上限、受限重定向、拒绝降级）；`parse_oidc_discovery`/`fetch_oidc_jwks`（issuer 精确匹配、jwks_uri 校验、alg 子集、大小与状态码）；配置版本 3 `oidc_discovery_url`；`ExternalIssuerRing` 选项/后台刷新/失败保旧/按需节流刷新/显式 reload；`request_refresh` 接入兑换验签失败路径；`server_main` OIDC 环境项严格解析；`oly_auth_external_oidc_refresh*_total` 指标 | — | 已完成（2026-12-25：`e5ef7ed`；`[net][http]` 5/108、`[api][external_identity]~[golden]` 10/378、`[golden][api][lifecycle][external_identity]` 3/133、`[golden][api][lifecycle]~[external_identity]` 5/275、gate 7/4523、真实进程非法/不可达配置退出 2 与合法配置启用冒烟、完整 CTest 18/18（208.29 s，`oly.pg` 138.10 s）） |
| 22 | F5++++++ 导演自治执行闭环 | 持久执行器 CAS 检查点（schema 0036）、`app::AutonomyWorker` 消费 turn 经纯文本任务车道回写时间线/游标、失败有限重试+驻留不消费+显式 `autonomy/retry` 恢复、HTTP 检查点读面、`oly-server` 严格 `OLY_AUTONOMY_*` 装配/就绪/指标/线程预算修正 | 0036 | 已完成（2026-12-25：`3af23a9`） |
| 23 | OIDC 授权码登录（PKCE/nonce/单次 state） | 配置版本 4 `oidc_client` 绑定受信任 discovery issuer；`parse_oidc_discovery` 必填授权/token 端点与 `code` 响应类型并校验 `grant_types`/PKCE S256/声明签名算法；环快照原子携带端点与 JWKS 并校验配置认证方式（缺省仅 basic）；`ExternalLoginLedger`（4096 条/TTL 10 分钟、32B CSPRNG、S256、一次性 state）；`outbound_http_post` 有界 POST（不跟随重定向、请求/响应上限、Authorization 单行校验）；`complete_oidc_authorization` 三种客户端认证 + token 响应与 RS256/ES256 ID Token（iss/sub/aud(+azp)/nonce/iat/exp/nbf）校验；`verify_oidc_id_token`；HTTP 匿名 `POST /v1/auth/external/authorize|complete` 复用绑定与凭据签发；`oidc_offload` 单线程在途 ≤8 | — | 已完成（2026-12-26：`3ed550d`） |
| 24 | F3→F5 自治步骤记忆召回上下文 | 步骤 prompt 经 `CellService::recall_memory` 以精确作用域 `(tenant,world,owner=actor,persona=actor,session)` 召回至多 8 条 F3 记忆作 `[memory]` 块（置于指令后、前序输出与注入前；64 KiB/8 条上限、UTF-8 整块截断、无记忆逐字节兼容）；`memory_recall_limit`/`OLY_AUTONOMY_RECALL_LIMIT` 0..8 默认 4；`memory.unavailable` 静默、其他召回失败仅计 `recall_failures` 且步骤继续不耗重试不降级；`steps_with_memory` 及两项新指标 | — | 已完成（2026-12-26：`fb1c7b8`；`[director][autonomy]` 12/1632、`[autonomy][worker]` 1/5、`[integration][cell_pg][autonomy][golden]` 4/1350、gate 7/4613、完整 CTest 18/18（227.35 s，`oly.pg` 121.27 s）、运行角色 7/7、逻辑恢复 9/9（迁移 1–37）、`test_provision_cli.py` 1/1、双角色部署冒烟 3/3、`test_build.py` 28/28） |
| 25 | F5 自治步输出回写 F3 记忆 | 已提交步骤输出在 `advance_timeline`/结束步骤/ack 之前经既有 `memory.revision.put` 写入精确同作用域 episode（owner=persona=actor、session=精确分支、valid_from=observed_at=active_turn_created_at_ms、source_seq=turn_seq、inducer=`director.autonomy.step.v1`、confidence=1.0/importance=0.5、expected_revision=0）；`MemoryId`/命令由 `(tenant,world,session,actor,turn_seq,step_index)` 域分离确定性派生（与 tick/ack/advance 命令域互不冲突）；`memory_writeback`/`OLY_AUTONOMY_MEMORY_WRITEBACK` 默认开；`memory.unavailable` 静默、确定性拒绝计 `memory_write_rejections` 不阻塞、其他错误与 `UnknownCommit` 计 `memory_write_failures` 且步骤保持 `submitted` 下轮重试不丢输出；`steps_remembered` 仅计首次非重放写入，新增三项指标与限频告警 68；无 schema/迁移（保持 37） | — | 已完成（2026-12-26：`7e20552`；`[director][autonomy]` 13/1661、`[autonomy][worker]` 1/5、`[integration][cell_pg][autonomy][golden]` 6/2090、gate 7/4613、完整 CTest 18/18（258.69 s，`oly.pg` 149.60 s）、运行角色 7/7、逻辑恢复 9/9（迁移 1–37）、`test_provision_cli.py` 1/1、双角色部署冒烟 3/3、`test_build.py` 28/28） |
| 26 | F5++++ 导演注入转记忆后台对账 worker | `app::DirectorMemoryReconcileWorker` 固定线程有界周期调用既有 `apply_director_memory_translations`（limit 1..32 默认 8、interval 默认 1000ms 1..3600000、`retry_blocked` 默认 false；失败/告警分类与累计诊断，阻塞与未知不置降低就绪）；`oly-server` 按 `OLY_DIRECTOR_MEMORY_RECONCILE_ACTOR` 显式装配（需 `OLY_DIRECTOR_DSN` 与 `OLY_MEMORY_DSN`，可选 LIMIT/INTERVAL_MS/RETRY_BLOCKED）、`configured_cell_dsn` 键表与无 worker 拒绝分支、就绪探针 `director_memory_reconcile_worker`、指标 `oly_director_memory_reconcile_worker_*` 与 tick 直方图、`ThreadBudget` 行 `director_memory_worker`；无 schema/迁移（保持 37）、无新 DSN/HTTP 路由 | — | 已完成（2026-12-26：`998d17e`；新用例 5/886、`[director]` 58/10244、`[gate]` 7/4643、完整 CTest 18/18（250.36 s，`oly.pg` 140.00 s）、运行角色 7/7、逻辑恢复 9/9（迁移 1–37）、`test_provision_cli.py` 1/1、双角色部署冒烟 3/3、`test_build.py` 28/28） |
| 27 | F1+ 世界列表读面 | `GET /v1/cell/worlds`（read scope）：租户内按 `world_id` 升序 keyset 分页（`limit` 1..256 默认 64、`after_world` 非 nil ULID），只返回调用者当前有 `perm_read_world` 的世界摘要（owner 全权；非 owner 活动未撤销未过期固定 revision 授权 OR 合并），不可读世界直接省略不泄露存在性；响应 `{tenant,worlds:[{world,canon_schema,canon_digest,lifecycle,created_at_ms,created_by,version,permissions}],truncated}` 不含 canon/owners；新增 `WorldSummary`/`WorldPage`/`WorldListRequest` 与 store/service/gateway 端口；无 schema/迁移（保持 37） | — | 已完成（2026-12-26：`0b45b49`；世界 PG 8/2784、世界 HTTP 3/1126、`[world]` 21/5986、`[gate]` 7/4643、完整 CTest 18/18（254.31 s，`oly.pg` 144.80 s）、运行角色 7/7、逻辑恢复 9/9（迁移 1–37）、`test_provision_cli.py` 1/1、双角色部署冒烟 3/3、`test_build.py` 28/28） |
| 28 | F3+ 作用域记忆列表读面 | `GET /v1/cell/worlds/{world}/memories`（read scope）：精确完整 scope（tenant 装配、world 路径、owner=认证调用者、persona/session 必填 query）按 `memory_id` 升序 keyset 分页（`limit` 1..64 默认 32、`after_memory` 非 nil ULID）；默认仅 active+retained 的当前可召回集合，`kind=fact\|summary\|episode`、`state=active\|deleted\|merged\|all`、`retention=retained\|expired\|forgotten\|all` 过滤正交组合；响应含覆盖后 `content`/`effective_importance`、`candidate_revision`/`overlay_revision`、`effective_state`/`retention_state`、`reviewed`/`observed_at_ms`/`source_seq`/`inducer_version`、`count`、`truncated`；新增 `MemoryListRequest`/`MemoryListPage`/`memory_kind_name`/`validate_memory_list_request` 与 `ScopedMemoryStore::list`（内存与 PG 同步实现；PG 单语句单时钟快照与共享保留分类一致校验）；无 schema/迁移（保持 37）、无新 DSN/权限位 | — | 已完成（2026-12-26：`6094173`；`[memory_scope]` 9/475、真实 PG 记忆 8/2059、记忆 HTTP 3/966、`[gate]` 7/4643、完整 CTest 18/18（251.92 s，`oly.pg` 140.51 s）、运行角色 7/7、逻辑恢复 9/9（迁移 1–37）、`test_provision_cli.py` 1/1、双角色部署冒烟 3/3、`test_build.py` 28/28） |
| 29 | 列表读面过滤与分页批处理（世界/场景/凭据/外部身份） | 世界列表 `lifecycle`/`created_by` 服务端过滤；场景列表有界键集分页（`limit` 1..1024 默认 64、`after_scene`、`lifecycle`、`truncated`）；`GET /v1/auth/tokens` 与 `GET /v1/auth/external/identities` 分页/状态/issuer 过滤；严格原始查询参数解析 | — | 已完成（2026-12-26：`53b4503`；世界 PG 8/2803、世界 HTTP 3/1154、场景 PG 7/2253、场景 HTTP 11/4451、`[golden][api][lifecycle]` 10/601、gate 7/4643、完整 CTest 18/18（213.21 s，`oly.pg` 139.58 s）、运行角色 7/7、逻辑恢复 9/9、`test_provision_cli.py` 1/1、双角色部署 3/3、`test_build.py` 28/28） |
| 30 | 列表读面第二批（世界角色/授权、场景参与者/在场/访客） | 世界角色按名键集分页；授权默认 `all` 含已撤销行（有效权限 0）并支持 `state/principal/role` 过滤与 `limit/after_grant`；场景参与者/在场按 `principal_id` 分页；访客支持 `limit/after_grant/state/principal`；统一页对象与严格 400 校验，无新 schema | — | 已完成（2026-12-26：`6561dba`；世界 PG 9/3113、场景 PG 8/2562、世界 HTTP 3/1242、场景 HTTP 11/4511、权益 HTTP 4/1319、`[world]` 22/6431、`[scene]` 30/7703、gate 7/4643、完整 CTest 18/18（207.86 s，`oly.pg` 135.36 s）、运行角色 7/7、逻辑恢复 9/9（迁移 1–37）、`test_provision_cli.py` 1/1、双角色部署 3/3、`test_build.py` 28/28） |
| 31 | 列表读面第三批（世界 owner、API 审计、预算治理列表校验） | 新增 `GET /v1/cell/worlds/{world}/owners`（read scope、`limit` 1..256 默认 64、`after_principal` 非 nil ULID 按 `principal_id` 键集分页、单只读快照读权限校验与 `OwnerPage`/`OwnerListRequest` 全链路）；`GET /v1/auth/audit` 支持 `before_seq` 排他游标、`decision` 封闭五值与 `status` 100..599 过滤、`truncated` 与槽位 `seq` 一致性扫描，严格 400 `validation_failed`；`budget::validate_list_budget_roles/grants/owners_request` 移入 `src/budget` 领域并在服务层与 PG store 双端调用，角色游标强制 `(after_role_name,after_revision)` 成对且 revision 为正 bigint；`query_u64_checked` 空文本视为非法，预算治理列表文本参数全部改 `raw_query_param` 严格解析 | — | 已完成（2026-12-26：`db2b854`；`[api][audit]` 2/48、`[api][rate]` 4/76、`[budget]` 41/7161、预算 PG 15/4675、预算 HTTP 4/1371、世界 PG 10/3393、世界 HTTP 4/1540、gate 7/4643、完整 CTest 18/18（182.83 s，`oly.pg` 113.72 s）、运行角色 7/7、逻辑恢复 9/9（迁移 1–37）、`test_provision_cli.py` 1/1、双角色部署 3/3、`test_build.py` 28/28） |
| 32 | 列表读面第四批（同 owner 记忆合并与前缀过滤） | `MemoryListScope`（`persona`/`session` 可选，`owner` 恒为认证调用者），`MemoryListRequest` 支持同 owner 跨 scope 合并并按 `(persona_id,session_id,memory_id)` 键集分页（复合游标三元组或精确 scope 下 `after_memory`），PG 单时钟快照 SQL 与内存 store 同步实现、行级 scope/顺序/保留一致性校验；HTTP `GET .../memories` 参数全改 `raw_query_param` 且 item 带 `persona`/`session`；角色 `name_prefix` 与场景 `title_prefix`（`starts_with` 字面过滤，`title_prefix` 支持严格 `%HH` 解码 UTF-8）跨 store/service/gateway/HTTP 接入；场景 `lifecycle` 枚举非法值拒绝 | — | 已完成（2026-12-26：`1e8d207`；`[memory_scope]` 10/529、记忆 PG 9/2306、记忆 HTTP 3/1017、世界 PG 10/3400、世界 HTTP 4/1555、场景 PG 8/2571、场景 HTTP 11/4535、`[world]` 24/7042、gate 7/4643、完整 CTest 18/18（246.21 s，`oly.pg` 139.25 s）、运行角色 7/7、逻辑恢复 9/9（迁移 1–37）、`test_provision_cli.py` 1/1、双角色部署 3/3、`test_build.py` 28/28） |
| 33 | F3 记忆召回增强（kind、跨会话池与一致性） | `MemoryRecallRequest.kind` 硬过滤与 `MemoryHit.kind`/`rejected_kind`；`include_persona_sessions`（`session_scope=persona`）在同一 `(tenant,world,owner,persona)` 隐私边界内跨会话召回，与 `include_ancestors` 严格互斥、上限 64 会话（超限 `memory.visibility_limit_exceeded`）；内存候选预截断改为 `observed_at_ms DESC, memory_id, session` 与 PG 对齐，PG 水位/保留元数据批查询（每 segment 3 查询降为全局 2 查询）；HTTP recall/explain 改 `raw_query_param`/`decoded_query_param` 严格解析，修复 `q` >128 字节静默置空与中文 `subject`/`object` 不可过滤，`include_ancestors` 与 `session_scope` 互斥 | — | 已完成（2026-12-27：`520e274`；`[memory_scope]` 11/649、记忆 PG 10/2674、记忆 HTTP 4/1101、时间线 PG 10/2620、时间线 HTTP 6/1639、`[director][autonomy]` 13/1661、gate 7/4643、完整 CTest 18/18（219.11 s，`oly.pg` 130.70 s）、运行角色 7/7、逻辑恢复 9/9（迁移 1–37）、`test_provision_cli.py` 1/1、双角色部署 3/3、`test_build.py` 28/28） |
| 34 | F3+ 跨 owner 只读双能力位授权 | 独立 `memory_shares` 能力模型（`read`/`recall` 双能力位、grantor/grantee/persona/可选 session 边界、到期与一次性撤销、不可转授/不跨 owner 写）；`requester` 与数据 `owner` 分离且 HTTP 恒为认证主体；PG 单只读快照按 DB 时钟核权与交集收窄；`/v1/cell/worlds/{world}/memory-shares...` 与 `owner`+`share` 读参数 | 0038（`memory_shares` 1 表/2 触发器） | 已完成（2026-12-27：`d548f4a`；跨 owner 领域/真实 PG/HTTP 与运行角色、逻辑恢复门禁全通过） |
| 35 | F3+ 向量模型输出账本与混合重排 | OpenAI 兼容外部 `HttpMemoryEmbeddingProvider`（真实 HTTP 协议、Bearer、超时与严格输出校验）；模型输出 float32 向量不可变账本（重建零模型调用、遗忘禁写、`ON CONFLICT` 幂等）与独立小池后台 `MemoryEmbeddingWorker`；`lexical`/`hybrid`/`vector` 双车道整数 RRF 与确定性重排、`best_effort`/`strict` 向量新鲜度与 coverage 分解 | 0039（`memory_embedding_records` 1 表/3 触发器） | 已完成（2026-12-27：`142d58c`；真实回环模型端点 + PG 跨实例账本 + HTTP golden 通过） |
| 36 | RMContext 钉住上下文账本与自治策略开关 | 不可变上下文头/条目账本（`policy_digest`/`binding_key`/`context_id` 域分离确定性派生、原子 find-or-create、多实例接管共享）；回放铁律 `WasInSnapshot ∧ VisibleNow ∧ AuthorizedNow`（跨 owner 撤权整请求 403、单条遗忘/到期/删除实时 redacted、正文钉历史 revision）；`memory-contexts` HTTP 读写面；自治 worker 可见性/召回模式/向量一致性/上下文模式开关（strict 向量未就绪暂缓步骤不烧尝试、默认 prompt 逐字节兼容） | 0040（`memory_contexts`+`memory_context_items` 2 表/6 触发器） | 已完成（2026-12-27：`a4892be`；跨实例双 store/并发收敛/超控/GC/SQL 守卫、HTTP 与自治策略 golden 通过） |
| — | N4 / N5 生产 HA 与跨 Cell 搬迁 | 生产 HA 复用成熟 PostgreSQL 设施，需外部 HA 环境后单独验收 | — | 受阻于外部环境（冻结自研） |

**当前冻结项：** 不再扩展 `0009–0011` 后继/激活/恢复索引与文件退役；不扩展 handoff spool/fail-stop 边角；不启动控制命令保留容量；不继续扩张 HA/DR/逻辑恢复。仅保留已有核心正确性回归（原子事实/回执/幂等/ACL/epoch/有界 IO 与费用基础）。详见 [07 §8.1.1](07-vnext-architecture.md#811-功能架构优先与第一切片决策2026-12-18)。

## 当前执行路线：N0–N5

本轮先收敛提交、恢复与生命周期，不再同时把段/共享/分组三套模式发展为完整生产后端。保留旧模式拒绝保护，按域迁移与删除；不直接移除 412 后开放尚无正确性证明的能力。PostgreSQL 17+ 是首个生产候选，最终选型需完整成本验证。暂停扩展现有自研 quorum/选举，生产 HA 复用成熟设施并单独证明。

| 阶段 | 工作与产物 | 依赖 | 出口条件 |
|---|---|---|---|
| N0 契约与 schema | 完整实体键；租户/资源定址；事务、回执有效期、任务、配置和存储端口设计；旧数据歧义清单 | 本文与 07 的文档修订 | 每项权威状态有提交点、恢复源和保留规则；接口/schema 版本可测试；发布测试依赖缺失会失败 |
| N1 单 Cell 事务切片 | 创建世界、修改成员、发送消息、回执、历史分页与 WS 续传；先本机持久，真实候选后端 | N0 | 原子事实/当前态/ACL/回执；202 持久 inbox；超时按原身份核对；读不依赖 actor；同语义 Release 基线 |
| N2 热冷执行与任务 | 可驱逐缓存、持久到期任务、端到端 credit、公平调度、模型/工具尝试与结算 | N1 | 驱逐不丢自治唤醒；慢盘/慢模型时积压受限；取消与迟到结果唯一收束；外部未知不盲重送 |
| N3 业务与派生迁移 | 稳定 MemoryId、版本化结构与人工覆盖；导演/分叉、费用与权限、配置发布 | N1；依赖外拨者需 N2 | 每个迁入域有行为/权限/schema 回归；派生增量更新，有预算重建；旧写路径按域退出 |
| N4 HA 与跨 Cell | 成熟存储 HA、证据与未知核对、旧主隔离、稳定分区目录、可重入搬迁、备份恢复 | N1/N2；可先小切片演练 | 承诺故障模型内已确认数据零损失；旧 epoch 零成功提交；目标半导入、回复丢失和旧主复活可收束 |
| N5 离线迁移与删除 | 转换工具、完整身份歧义处理、逐流校验、封口切换与回切；删除旧模式分支 | 各迁入域已通过相应 N1–N4 验收 | 单一生产权威写路径；人工覆盖/ACL/回执/任务/账本不丢；不长期双写；旧数据有可查保留范围 |

阶段按依赖安排，不按日历承诺工期。N1 不等待全部生态或 HA 功能；N4 的设计与故障实验可提前进行，生产启用仍有独立门槛。N5 可逐域进行，不能为了“兼容层尚在”长期保留两套可写权威。

### 实施状态（2026-12-14）

当前切片与验收记录见 [09 持续开发记录](09-continuous-development.md)；阶段未完成项不得由组件测试通过推定完成。

- **完整身份（C-ID）**：DomainRegistry、IdentitySnapshot、成员授权与 presence 使用完整强类型 ID；快照 v5 以 16 字节身份持久化，v3/v4 前缀缓存显式丢弃并由事件重建，定向与全量回归通过。
- **N0 事务契约**：`src/cell` 已提供完整键、稳定虚拟分区（v1 = tenant‖stream FNV-1a → 65536 分区）、命令身份/摘要、提交批次与状态代数；`schema/0001_cell_kernel_v1.sql` 已在本机 PostgreSQL 18.4 全新库实际应用。
- **PostgreSQL CellStore**：admit/commit/genesis/lookup/history/authority、TaskStore 与锁序、任务代数、版本/epoch/ACL/配额校验已落在真实事务中。`6c46e67` 已提交客户端逐查询 deadline/UnknownCommit；`7108a75` 已提交固定容量事务连接池。`pool_size` 为 1..64、默认 1，`pool_acquire_timeout_ms` 为正数、默认 5000 ms，`client_query_timeout_ms` 为正数、默认 30000 ms。首槽打开验证、其余懒连接，每笔事务独占槽位，坏连接回收；等槽独立计时，耗尽在事务开始前返回 `cell.pool_exhausted`（写操作 `NotCommitted`）。query 采用每条查询的绝对预算，不能当作整笔事务预算；DNS/connect-start 仍可能同步阻塞。deadline 定向 5 个用例/279 条断言；`[pool]` 定向 14 个用例/4051 条断言包含既有 writer pool 测试，并非 14 个新增 PG 用例。
- **N1 CellService 与对外接口**：创建流/genesis、成员 ACL 变更、带界版本重试的幂等追加、历史分页和回执查询已接入 REST 与 WS `subscribe_cell`（补发→sync→实时）。`1450db8` 的真实 PostgreSQL HTTP/WS 定向 40 个用例、35178 条断言通过，含成员授权/撤权、read-bit、确认重放通知、大消息订阅与重启续传。数据面自动 bootstrap 仅在显式 `OLY_CELL_BOOTSTRAP=1` 下允许；受控发放可独立使用 `oly-provision`，默认数据面 fail-closed；固定 issuer 时间窗不随重启漂移。
- **N2 持久任务与恢复**：`9bc3b62`、`8cc9398`、`f98744d` 的 dispatch、恢复预留、0002–0004 与 epoch recovery 已提交并定向验收；扫描/recovery 校验完整 scope/attempt/generation、ACTIVE epoch 及 DB clock，共享有界预算并保护 `pending_result`。`e569a84` 已接入独立 TaskStorageWorker；`0bf7db9` 已提交并验收 0006 known-result journal、完整 codec 与重启业务再验证（见 07 §6.2、09）。N2 整体仍未完成。
- **任务执行域**：`e569a84` 已提交独立 TaskStorageWorker、runner 异常收尾与 owned handoff；宿主须消费 stop report，交接不 durable、join 不代表业务完成。新增独立 `oly-task-worker` 正式入口（真实 HTTP provider、strict env、journal/candidate/successor 默认要求、默认期限收束、有界优雅停机，可选 `TaskStorageHost`/spool 持久停机报告发布），真实 PG worker 自动收束测试已覆盖；与 `oly-server`/统一运维编排的接线与就绪探测仍未完成，生产模型任务整体仍未接线。执行/发布契约见 07 §4.5。
- **线程预算与库入口**：`d6509e6` 已提交 `cell_io`、`strict_read`、`task_storage` 预算及 API library 的 `cell.io_threads <= 64` 校验。
- **受控权威发放**。`705a036` 的 schema5 原子发放覆盖 partition、issuer 与费用账户。`1b1c91f` 严格 CLI 当轮通过 9 个用例/208 条断言及真实 exe 29 项。受理账户发放的独立验证见 09。
- **受理账户发放（组件已验收）**。`oly-provision` 保持配置 schema 1。省略 `admission_accounts` 或传 `[]` 兼容数据库 schema5 和旧 v1 摘要，非空要求 schema12，显式 `max_pending_bytes` 要求 schema14。`quotas` 和 `admission_accounts` 各最多 64 项。已验证乱序重放、同命令异摘要优先拒绝、重放缺行或上限冲突时不修复、并发冲突原子回滚、字节上限混合发放，以及 COMMIT 回复丢失后按原命令核对。重放和新命令核对均保留 `pending` 与费用消耗。详见 [07 §8.2](07-vnext-architecture.md#82-生产装配与配置) 和 [发放示例](../README.md#受控权威发放)。
- **逻辑恢复**：`7df20d6` 的逻辑恢复工具与 `314148f` 的 schema6 fixture 扩展已提交；source migration 1–6、15 张表全非空（journal 126 行）、归档 1155000 bytes 的恢复比较通过。fixture 7/7 覆盖 retained/installed 两态、sequence 与实际 FK 负例。完整证据见 09，不覆盖 HA/PITR、外部 keyring 或 role。
- **N3 记忆组件切片**：`52b441a` 已提交 scoped 稳定 MemoryId 注册与 legacy 映射；`89f8db4` 修复部分插入的异常原子性，当前定向 10 个用例/484 条断言通过；`c0536b0` 已提交版本化 Edit/Delete/PinImportance/Restore 审阅组件，定向 11 个用例/638 条断言通过；两组件合计 21 个用例/1122 条断言。组件未接入旧 Store/View/runtime，不执行鉴权、签名或持久事实提交；N3 未完成。
- **启动配置**：`e5143c9` 已提交 `server_main` 的 query/pool 环境配置，Release 编译与 24 项实际启动边界校验通过；具体变量与范围见 README。
- **存量正确性与构建**：写入统一背压/fail-stop、配置单一 revision、监听失败回滚、Windows 端口占用检测和 writer 通知收尾已修复。中文路径的 MSVC 依赖编码不再依赖手工纪律：2026-12-20 查明 configure 所在控制台的代码页决定 `rules.ninja` 的 `/showIncludes` 前缀编码，GBK 控制台下会得到零依赖的假收敛或 GBK 依赖路径；现由规范入口 `scripts/build.py` 把 configure 与构建固定在同一 UTF-8 环境，并在结束时校验干跑无待做且没有零依赖对象（实测记录见 09）。历史 golden/e2e 收尾故障的定位与复验保留在 09，不再列作当前未解决阻塞。
- **固定费用切片**：`f43d596` 已提交结算资源归属校验，`2a88f71` 已提交固定费用服务，`4571e0c` 已提交有界定价文件装配。按 command ULID 时间选择连续且覆盖 issuer 窗口的可信价格，费用意图绑定摘要，完整命令生成稳定 ticket；append/member 与事实同 batch 预留并结算。可选第五个 `text_task` 规则将纯文本任务固定费用绑定摘要并在受理事务中预留 ticket，fresh 结果安装按终态结算/释放一次，无证据取消/到期收束释放本命令待处理任务票据，有证据或 unknown 保留。同键重放只收费一次，费用意图变化返回 identity_conflict；genesis 不收费。settlement 拒绝跨 stream/partition 票据，允许同 stream 的后续命令按真实 payer 结算。账户范围为 tenant/partition/principal/unit；启动文件格式与限制见 README，提交点额度与 admission quota 分开。
- **结果日志切片**：`0bf7db9` 已提交 0006 task_result_journal、versioned codec、journal-first 安装/重试、重启 fresh-owner 重验证及无本地槽未知安装的所有权保持；Release 全量 17/17，771 个用例/385699 条断言、无 SKIP（见 [09](09-continuous-development.md#结果日志切片已提交验收0bf7db9)）。N2 整体未完成；生产模型任务、通用 revalidator、unknown 对账与可变 usage 计费仍缺；固定任务费用结算已由可选 `text_task` 切片覆盖。当前为 16 个普通分片加 oly.pg，默认串行；数量仅代表该轮输出。

- **纯文本任务组件**：原子受理、版本化 envelope/result、可信 provider/model/config 绑定的有界 HTTP executor、严格纯文本 revalidator 与同车道 factory 已验收。真实回环 HTTP+PG 覆盖首次执行、保留结果重启安装与不重复请求上游；最终 Release 17/17、818 个用例/967082 条断言，无 SKIP。正式入口已具备生产模式与显式安全引导（§8.1.27，见 09）；宿主持久接管 handoff 与积压额度尚未完成，可选 `text_task` 固定费预留/一次结算/取消释放已接入，详情见 09。

- **宿主恢复证据基础**：完整运行元数据与 exact fresh batch 的 `OLYC v1`、有界 SHA-256 `OLYH v1` handoff 帧、join 后原报告访问、当前 epoch 下只读安装确认已实现；定向真实 PG/HTTP 与 codec/SHA/worker 47 个用例、484822 条断言通过。后续本地 spool/协调器与 candidate 进展见下方；宿主恢复接管、未决 claims 收束及文件退役尚缺，安装前持久候选已在显式 opt-in 切片落地，不能当作完整宿主持久交接。SHA-256/chain_hash 去除整段临时副本，标准与分块边界向量通过；最终 Release CTest 17/17、842 个用例/1442659 条断言，无测试 SKIP；完整证据见 09。

- **本地 handoff spool 与宿主协调器**：独占预配置目录、no-replace 不可变发布、exact-ID unknown 重试、有界读取与 orphan 容量计入已实现；外置 shutdown slot 在异常展开时仍保留 worker/future，确认后才释放，未解决销毁由独立子进程验证 fail-stop。保守核对有 pending 只确认、无 pending 只回存原 journal，不授予 ack/退役。定向 60 通过/1 因 OS 符号链接权限跳过、501654 条断言通过；最终 CTest 18/18、134.62 s，Catch2 877 通过/1 跳过、1686154 条断言通过，另含独立 fail-stop 探针。Windows 路径实际运行，POSIX 只审查，完整证据见 09。正式 server 入口未接入。

- **持久安装候选（组件已验收）**：`OLYB v1` 按声明顺序保存 `CommitBatch` 全 16 字段及完整认证字节，整帧上限 16 MiB，完整结构预检先于解码分配。schema 7 与 `TaskInstallCandidateStore` 每个完整 result key 只允许一个 immutable candidate，绑定原 journal 与 canonical batch/ref；原 journal 及 candidate retain 确认后才 install。业务事务原子关联 candidate/journal installed、task terminal 和精确终态 receipt；当前 ACTIVE epoch 的有界扫描包含 installed/unconfirmed，positive confirmation 才标记 confirmed。runner `candidate_required` 与 worker `require_install_candidates` 均显式 opt-in、默认 `false`，要求 journal/schema 7 readiness。`f4b343a` 基线缺 exact-key lookup，候选模式禁用 journal-only 恢复；已验收精确恢复增量见下方，支持 lookup 的适配器可安全恢复无候选结果，不支持端口仍阻塞。冲突、未知或 guard 失效保持固定证据。尚无 negative resolution、successor、文件 ack/退役或正式 server 装配。定向 30 个用例/113962 条断言通过；schema 7 独立 restore fixture 7/7、3.534 s、无 SKIP，pending 1、installed/unconfirmed 1、confirmed 0，全键/全行/schema/sequence 对比与恢复后 immutable/delete/deferred-proof 拒绝、FK 23503 检查通过。修复 5 处旧 PG 夹具的随机分区碰撞后，最终 Release CTest 18/18、93.19 s；Catch2 898 个用例中 897 通过/1 因 OS 符号链接权限跳过，3499336 条断言全部通过，三项专用 PG DSN 显式启用。组件验收不代表 N2 完成，详见 07 §6.2 与 09。

- **精确候选恢复（组件已验收）**：独立 `TaskInstallCandidateLookup` 与 PG 当前权威事务读取、runner journal-only 恢复及 fresh 提案 retain 竞争协调已实现；完整身份/原证据/canonical 校验、有界 ownership、Unknown/异常后 fixed pending 保留不变。支持 lookup 的适配器可精确判定当时 absence 后显式重验证；不支持端口仍阻塞。核心及完整依赖编译通过，真实 PG、fake 与 HTTP 重启定向 28/455551，Release CTest 18/18、94.48 s；Catch2 914 个用例，913 通过/1 OS 符号链接权限跳过，4006031 条断言通过，三项专用 PG DSN 显式启用。不改 schema/wire，不提供 negative/successor。

- **永久安装栅栏（组件已验收）**：schema8 与独立 prevention 端口已实现。完整候选引用为唯一不可逆动作的幂等身份，当前权威事务核对未安装候选及原结果后，更新 candidate 本行和 stream 的行版本，排空在途安装并栅栏未来旧安装及旧 RR 快照。真实 PG 联合定向 35/1030616、Release CTest 18/18（99.52 s）通过，Catch2 921 个用例，920 通过/1 OS 符号链接权限跳过，4828422 条断言通过；独立 schema8 恢复 7/7、4.067 s 无跳过。runner 不自动负向决议、不释放 fixed pending；先验收此屏障再引入 successor，永久禁止不构成完整负向收束或阶段完成。

- **恢复槽进度（组件已验收）**：针对新扫描且尚无本地 owner 的结果，在占槽前精确查询；明确 never_install 可继续游标且 durable journal 保留，其他错误/异常仍接管，已有 active/exact pending 不释放。核心库及测试编译通过，单槽 fake 与真实 PG 进度定向 24/130435 通过，完整 Release CTest 18/18、99.43 s 通过，详细计数与边界见 09。

- **候选引用哈希内存（已验收）**：双 span SHA-256 与固定 domain/full-key 前缀已实现，去除 canonical OLYB 的整批次拼接副本；原编码缓冲保留，候选 v1 格式不变。冻结 SHA 边界和旧引用 oracle 验证通过；关联定向 52/1176599，Release CTest 18/18、101.07 s，Catch2 929 个用例，928 通过/1 OS 符号链接权限跳过、5351741 条断言通过。不宣称未经测量的性能数字。

- **后继提案持久化（组件已验收）**：schema9 与独立端口保存精确 permanently prevented root 的一条不可变提案，首写验证当前完整 guard/权限，精确重放保留旧 guard 与创建信息；不激活 head、不开放安装、不改 schema8 proof。完整 Release build、真实 PG 联合定向 46/1635052、Release CTest 18/18（100.66 s）通过，独立恢复 fixture 7/7、6.337 s 无跳过，source migration 1–9 的 17 张非空表恢复通过。后续激活与绑定见下文。

- **后继激活与精确安装（组件已验收）**：schema10 独立唯一 activation、事务内安装预绑定及正向确认已实现，root 永久禁止、proposal 不改写，旧路径不借 activation 绕过。完整 Release build、联合定向 59/2918633、CTest 18/18（107.41 s）通过；Catch2 948 个用例，947 通过/1 OS 权限跳过，7953201 条断言通过。独立六场景恢复 7/7、12.966 s 无跳过，source migration 1–10 的 18 张非空表恢复通过。实际证据见 09。

- **后继恢复前置（组件已验收）**：OLYC v2 可选双引用、OLYH 嵌套兼容、独立 discovery/只读 exact confirmation/有界 activation scan 已实现。完整 Release CTest 18/18（110.20 s），Catch2 958 个用例、957 通过/1 OS 权限跳过、9363129 条断言通过；恢复读取组合定向 4/215129（3 个真实 PG、1 个模拟端口）。后续 runner 接线详见 09。

- **显式恢复已激活后继（组件已验收）**。runner 和存储线程均默认关闭该功能。新 owner 可确认已安装后继，旧 epoch 未安装的批次保留原绑定，只做确认。schema10 定向 129 个用例通过，Release CTest 18/18。固定 root 退出、陈旧后继退出与文件退役仍待解决。

- **候选核对与恢复索引**。schema11 新增按分区和完整结果键排序的未确认后继索引，运行时仍兼容 schema10。交接核对可显式要求精确 root 证明，已验证原批次永久禁止与同身份后继安装可区分。该报告没有所有权释放或文件退役权限。

- **受理额度**。schema12 按租户、分区、主体限制未终态命令数。已受理工作在收费失败、换主和提交不确定期间继续占用，直至回执终态。发放账户不会追溯计量历史积压。schema14 另计回执未终态期间的 inbox 与任务输入字节，恢复时按完整键重算；`oly-provision` 可显式配置可选 `max_pending_bytes`，省略保留既有上限。schema15 提供受控在线调额与 `retired` 退役（显式期望值、命令摘要幂等、不得低于当前占用、退役不重置或提前释放计数），并接入 CLI schema 2；schema 3 只读审计已验收，覆盖账户计数/字节守恒、逐回执实际输入字节、0014 前仅计条数待处理、未计量历史积压与超期待处理计数。schema 4 增设有界、幂等、可审计的遗留无期限积压排空（迁移 0034 的 `admission_backlog_drain_commands`，仅终结无效果证据的无法自动到期命令，见 09）；控制命令保留容量（冻结）与外部告警路由仍待解决（单节点进程监督已由 §8.1.32 补齐）。已提供文本任务与通用命令取消（无派发/结果/候选/outbox/不可归属费用证据时原子终态化并归还额度，释放属于本命令待处理任务的 reserved 票据；当前 `member_manage` 可代同一流内其他主体取消）；执行期限自动收束端口与 worker 显式 opt-in（schema 0016 索引、批量上限与节流、有证据仅标记 reconciliation_pending）已实现并通过真实 PG/worker 定向，`oly-task-worker` 正式入口已默认启用期限收束并输出固定原因码降级/待对账告警；`oly-server` 将预算到期与权益对账 worker 的就绪/降级纳入 `/v1/health/ready` 组件读数（见 07 §8.1.23），控制命令保留容量（冻结）与正式双角色部署/连接冒烟仍待后续。

- **宿主运行中移交**。已支持独立的单项移交与关停合并收尾，验证停止竞态、同 ID 重试、真实 PG 单槽恢复和两份快照重开。文件退役仍需独立证明。

- **固定原批次显式移交**。存储车道可调用 `take_prevented_root` 取回精确禁装批次，解除对应槽占用。单槽跨代恢复已用真实 PG 验证。陈旧后继退出和文件退役仍待解决。

尚未完成：

- **N1 阶段出口**。固定费用提交点已验收，受理条数额度已实现。费用账户按 tenant/partition/principal/unit 定址，受理账户按 tenant/partition/principal 定址，均不保证跨分区总额度。受理账户发放需按最终核对路径使用独立管理角色；字节预算与在线调额/退役已接线，最小权限运行组角色发放脚本已通过真实 PostgreSQL 权限与真实 LOGIN 继承测试，迁移 0035 以 `partition_share_lock` SECURITY DEFINER 补齐运行角色共享行锁（管理表仍无 DML），管理/运行双角色部署与连接冒烟已由 `scripts/test_two_role_deployment.py` 验证（`b6ac348`，含 `oly-server`/`oly-task-worker` 文本任务闭环与重启；`bd309e3` 扩展以 `oly-supervisor` 托管双进程、硬杀重启与有序停机）；生产入口已具备显式安全引导（§8.1.27）；外部身份支持 HS256/RS256/ES256、本地/文件 JWKS 与配置热重载（§8.1.31），并支持远程 OIDC discovery/JWKS 自动抓取与刷新（§8.1.33），OIDC 授权码登录已由 §8.1.36 接线（`POST /v1/auth/external/authorize|complete`，PKCE S256 + nonce + 单次 state，有界换 token 专项线程与 ID Token 校验）；单节点进程监督入口 `oly-supervisor` 已提供（§8.1.32），OS 服务封装（systemd/Windows 服务）、服务发现、多节点编排与跨进程指标/告警仍待后续。CellService→PostgreSQL 同语义基准入口已提供，容量对比基线与最终存储选型仍待完成；生产部署、跨 Cell 路由仍需推进。
- **N2**：生产模型任务的正式入口与完整宿主持久消费 stop report/handoff、negative/successor 协议及文件退役、unknown 外部效果对账、可变 usage 计费，以及冷热缓存/驱逐、端到端 credit 与公平调度。纯文本组件及 schema 6 跨重启已知结果业务再验证已验收；可选 `text_task` 固定费一次结算已接入；schema 7 安装前 immutable candidate、恢复扫描和 positive 确认组件已通过完整回归，默认关闭且保守阻塞未判明项。`e569a84` 独立存储 worker 与异常收尾、恢复扫描与 epoch recovery 已提交验收。
- **N3**：记忆组件的应用授权/提交接线、旧 Store/View/runtime 迁入、版本化结构与增量/预算重建，以及导演、分叉、费用、权限和配置按域迁移。
- **N4/N5**：生产 HA、同步备库/晋升/fencing、跨 Cell 搬迁、完整灾备及离线转换/旧路径删除仍未完成。逻辑恢复已验证 migration 1–16 的 20 张非空表及独立 sequence fixture；schema16 fixture/约束探针亦通过；0018 兼容脚本与迁移链预期已更新，真实 PG 逻辑恢复 fixture 9/9 通过（迁移 1–18，含 5 张空场景表），运行角色脚本真实 PG 7/7 通过（含 `scene_presence` DELETE 与场景表权限拒绝），未重跑专用主测试库完整演练。不覆盖 HA/PITR、外部 keyring、ownership 或 role 恢复。当前 PG 证据仅为 `local_flush`。

### N0 与存量版本的正确性工作

若存量版本仍有发布或使用需求，按以下状态区分已修复与剩余缺口。修复应服务统一契约，不靠提高常量掩盖限制；[06 的静态校正](06-scale-architecture-audit.md) 保留问题起点，当前修复和运行证据以本节及 09 为准。

| 项 | 当前状态与剩余边界 | 验收要求 |
|---|---|---|
| 完整身份 | 完整 ID 比较与快照 v5 已修复并回归；旧数据歧义仍需迁移处理 | 碰撞/同前缀实体不混淆；授权用完整 ID；有歧义历史不能猜测转换 |
| 回执生命周期 | 旧共享持久回执的 API TTL 回收仍不解除 runtime 成功 claim 终生 4096 上限；恢复重置 TTL | 累计超过旧上限仍能提交/恢复；过期跨重启不延长；旧键不因缓存淘汰静默新执行 |
| 提交与背压 | 已统一单在途批、满车道保留原批并拒绝新受理，写失败 fail-stop；全链路 credit 仍属 N2 | 发布与成功依据明确；所有路径的在途字节封顶；队列拒绝有调用方可查结果 |
| 恢复与缓存 | 旧快照不解除全史读取；恢复资格、自治唤醒仍依赖部分驻留/缓存状态 | 热恢复有预算；目录或缓存淘汰不删除资格；查询不启动自治 |
| 配置与启动 | 混合 PATCH 原子校验/发布、启动失败回滚重试已修复并回归 | 非法配置无部分生效；启动失败不 Ready；重试与清理可收束 |

这些缺口不表示正常路径已提交第 4097 条后才无法恢复：runtime 会先拒绝该新 claim。发布测试应验证真实异步路径及 API 受理与最终拒绝的边界。

### 选型与冻结点

- **已决定的方向**：分区事务、稳定虚拟分区、可驱逐执行缓存、持久任务、完整身份、有界查询与恢复；不让存储布局改变业务语义。
- **待验证后冻结**：PostgreSQL 的同语义容量、查询与维护成本（真实驱动/事务端口、逐查询 deadline 与连接池已有切片验收）；命令身份旧键升级与发放 role isolation；HA 确认和 unknown 核对方式；目标 Cell 容量与分区空间。
- **不预设的实现**：io_uring、无锁算法、核亲和、微服务数量、逻辑解码作为所有读的前提。必须用故障/资源/维护证据支持选择。
- **数值验收**：采用 07 §9 的开放环与故障矩阵。历史本机基准和新候选必须标注同一持久级别后才可比较；尚无新的容量或 HA SLA。

### 本次文档交付与下一切片

N0 已有 schema、端口与行为测试，当前按 N1 的真实 PostgreSQL 对外链路收口；后续执行批次、验证与阻塞见 [09 持续开发计划](09-continuous-development.md)。已有生产行为逐项进入迁移清单，未接线模块和历史规划不自动列为首切片阻塞项。提交、推送、部署及外部发布按用户实际授权执行。

---

## 历史记录：旧 P 系列与基准（保留取证）

以下内容来自 2026-12-10～12-12 的旧执行计划。历史测试数量、时间和完成标签仅对应记录时的实现；局部已完成与系统满足新契约不同。旧节号保留便于追踪源码注释。与上方新路线或 07 契约冲突的排期、假设和能力推断均已被替代；不再按旧工期或子 agent 分工继续开发。


## 0 · 历史基线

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

## 1 · 历史执行规则（不再作为自动授权）

旧批次采用过正确性优先、Release 定向回归、隔离临时目录与基准资源限制等工作纪律；这些技术原则仍适用。原“不做迁移”“提交但不推送”“语义只能保守兼容”等批次规则不再定义目标架构，也不构成本次或后续操作授权。当前允许按 07 的版本/迁移协议替换不合理实现；保留无关修改，禁止用弱持久语义换性能。提交与外部操作按用户实际授权执行。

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
| P1-4 | `committed_receipts_` 保留/驱逐 | P1 | **API 窗口切片完成，统一生命周期未完成** | 已加入 TTL、墓碑和容量背压；但 runtime 成功 claim 终生 4096、恢复重置 TTL、墓碑丢失等边界仍在，不能宣称窗口已满足生产幂等契约。详见本文件新路线与 §11 |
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

## 4 · 子 agent 分工（历史）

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
- P1-4 的历史窗口实现只能在仍有回执或墓碑证据时识别过期；墓碑被挤出会失去识别能力，指标可见不等于满足幂等契约。目标改为持久有效期身份及窗口索引，见 07 §3.3。API 回收还未解除 runtime 的终生 claim 上限。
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
- 旧全局 `idem/cmds` vs 共享持久回执：P1-7 已加入 Identity 段的 legacy key 重放，但不等于所有命令结果与受理已达 fsync 确认；两套语义仍需收敛。
- **身份持久化校正**：P1-7 后段/分组也有节点级 Identity 事件；完整 ACL 检查点和统一提交点仍缺，不能继续将“仅共享模式持久”作为当前状态。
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
| 持久回执 | 不支持共享日志严格回执；legacy 幂等另见 P1-7 | 强制开启 | 共享模式要求 `X-OLY-Durable-Receipt`；仍有终生 claim 上限 |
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
pause/resume），但保留段模式的非回执消息读面与在线建流。P1-7 后身份经节点级 Identity 段持久化，完整 ACL 检查点仍缺；`session_loops` 变更需离线重分布，拓扑不符启动即拒绝。这是旧模式限制，新路线以稳定分区解除计算拓扑耦合。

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

**历史起点**：实施前是单主推送 + 游标 ack。其后已补 epoch、租约和多数派承诺，但仍无完整选举/成员变更及多数派数据提交协议。复制落后取决于实际积压、吞吐与故障时长，不能承诺固定为一个 `replica_interval_ms`，也不能由写权票数推导已确认数据可恢复。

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

**当前测试可观察行为**：备份拒绝低 epoch；旧主发现 fenced 后停写；租约耗尽本地停写；未过期租约阻止提升；handoff 拒绝低代次载荷。多数派承诺/续租的后续实现见 §9.2，但数据面仍单备异步。

**未证明的保证**：至多一个有效写者、异构窗口/暂停/延迟条件下的租约互斥、自动 failover、亚秒接管与脑裂零丢失。源侧持久封口未做；Receiver 不复制身份/ACL 等完整权威状态。因此不能把“默认 3 秒窗口”作为脑裂时长或恢复时限承诺，也不以本节配置作为生产 HA 依据。

1. 复制 append/cursor RPC 携带 `epoch`；备份持久记录已确认的最高 epoch，
   低 epoch 的 append 一律拒绝。主侧把 epoch 写入自身持久元数据，写前校验。
2. 接管 = 先取得新 epoch 的 quorum/租约，再提升备份；旧主恢复后以旧 epoch
   写入必须被拒（不依赖旧主自愿停机）。接管时间可测量但不承诺亚秒。
3. 验收：kill -9 主 → 提升备份 → 旧主重启写入被拒；已 ack 的 durable 前缀
   在新主可读且零丢失；未 ack 的尾允许丢失并显式报告。

**不承诺**：自动 failover、亚秒接管、脑裂下零丢失、跨地域强一致。上述边界
必须在 API/运维读面写明，不能用“主备”一词暗示强一致。

### 9.1 两节点租约（已实施，2026-12-12）

**历史假设校正**：授时租约试图用窗口限制旧主写入，但不能只由 `lease_ms > 2 × interval_ms + RPC 往返` 和“时钟单调”证明互斥。消息延迟、进程暂停、时钟漂移、授予起算及成员/候选唯一性都需协议约束；现有测试不是完整分布式证明。quorum 不自动带来亚秒接管，租约也不保证数据多数派持久。新主线不继续扩张该协议，改按 07 §3.2 验收成熟 HA 与 fencing。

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

**历史机制**：下面表格描述当前承诺/续租的实现步骤，不称为 Raft RequestVote 的等价或瘦身实现；它缺少完整的候选身份、日志新旧与成员变更协议。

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

**目标判据与现状差距**：窗口内同摘要应返回原结果，窗口外需可识别过期。这只是旧 P1-4 的目标；现行墓碑丢失、恢复重新计时和 runtime 成功 claim 终生上限尚不满足统一生命周期，不能标为契约已完成。

**墓碑的作用**：现行 cid 是 `(sid, actor, action, key)` 的确定性摘要，缓存丢失后仅凭 cid 不能区分过期与新请求。墓碑提供有限历史证据，但不是所有协议中唯一方案。目标使用 07 §3.3 的持久有效期身份及回执索引，避免首次请求全历史扫描。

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

**已知边界**：窗口不落盘，恢复回填时间会重新计时；墓碑不落盘。API 失去旧键证据后可能走新受理分支，但 runtime 成功 claim 仍按全史保留并以 4096 封顶，不能简单推断一定重新执行。两层割裂是待修复问题，不是可接受的生产回执契约；新设计见 07 §3.3。
