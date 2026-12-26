# OLY 世界引擎 · 服务器端

用会话搭建世界，让每个角色按自己的设定在其中自主生活、社交与演绎。客户端是独立工程，本仓库的 **API 契约是第一交付物**。会话历史可按事实流重放；权限、配置和计费的权威与持久边界分别定义。

> **项目状态**：核心引擎（确定性 Cell 事务 + PostgreSQL 权威）与 F1–F5 功能主线、外部身份/OIDC 登录、生产启动/双角色部署/进程监督等已切片验收；N0 已完成，N2–N5 仍在演进。当前 schema 迁移 0001–0040；最新验证与精确边界见 [09-continuous-development.md](docs/09-continuous-development.md)。

## 核心特性

- **Cell 事务内核与 PostgreSQL 权威**：强类型 ULID 身份、`CommandKey` + 请求摘要、幂等回执重放、`ACTIVE(epoch)` 所有权、提交点 ACL/生命周期、有界查询/连接池与 `UnknownCommit` 语义。
- **世界、角色与权限（F1）**：World 为一等聚合，版本化 RolePolicy、Grant 委托（深度 ≤8 与过期）、owner 保护、生命周期与权限撤销级联；`GET /v1/cell/worlds` 提供权限过滤、`lifecycle`/`created_by` 过滤的有界世界列表；角色与授权列表支持有界键集分页，授权可按 `state`/`principal`/`role` 过滤并默认包含已撤销行（有效权限 0）。
- **场景与在场（F2）**：场景/访客能力/在场租约/消息；数据面与 REST 同源授权；`/v1/stream` 实时订阅（`subscribe_scene`，背压与慢消费者 `resync`）与不删改事实的审核隐藏/保留期限；场景列表支持 `limit`/`after_scene`/`lifecycle` 有界键集分页（响应含 `truncated`）；参与者/在场按 `principal_id`、访客按 `grant_id` 的有界键集分页，访客支持 `state`/`principal` 过滤。
- **作用域记忆（F3）**：显式 `MemoryScope`、稳定 `MemoryId` 与不可变 revision、独立 overlay、谱系切点召回、时态/衰减评分、`recall`/`explain` 同源、保留策略与不可逆遗忘、同 owner 跨 persona/session 列表与召回池，以及跨 owner 只读双能力位授权（MemoryShare）、外部 OpenAI 兼容向量模型输出账本与 hybrid/vector 重排、RMContext 不可变钉住上下文账本（实时遗忘/撤权超控与多实例接管共享）。
- **预算与权益（F4）**：账期状态机、自顶向下预算树、事务预留/结算/释放、不可变分录与对账报表；订阅/权益翻译、角色授予自动翻译、预留到期收束与后台自动对账调度。
- **时间线与导演（F5）**：持久会话谱系（fork/advance/sandbox/discard/rollback）、不可变切点与保留 pin；导演控制面、运行时 turn 账本、消费游标/ack、注入转记忆、世界级批量控制与自治执行闭环（`AutonomyWorker`，步骤提示词含同作用域 F3 记忆召回上下文，已提交步骤输出回写同作用域 F3 episode 记忆；导演注入转记忆可由显式装配的后台 worker 周期自动对账）。
- **身份与外部登录**：API 凭据仅保存 SHA-256 摘要并支持 TTL/撤销与重启后继续有效；外部身份映射、HS256/RS256/ES256 断言兑换、JWKS 热重载、远程 OIDC discovery/JWKS 自动刷新与授权码登录（PKCE S256、一次性 state/nonce、有界换 token）。
- **生产入口与运维**：生产默认模式与显式安全引导、`oly-task-worker` 独立文本任务入口、最小权限运行角色发放、双角色部署冒烟、`oly-supervisor` 进程监督、Prometheus 指标/直方图与就绪探针、逻辑备份恢复演练。

## 快速开始

前置条件：Windows x64（Visual Studio，含 CMake/Ninja，MSVC `/W4 /WX`）或 Linux（GCC/Clang）；vcpkg 根目录通过 `VCPKG_ROOT` 提供（依赖清单见 `vcpkg.json`）；可选 PostgreSQL 18 用于真实存储与集成测试。

Windows 推荐使用规范构建入口：

```bat
set VCPKG_ROOT=D:\Player\VS\vcpkg
python scripts\build.py
build\win-release\src\app\oly-server.exe --demo 8080 data
```

Linux 预设：`cmake --preset linux-debug && cmake --build --preset linux-debug && ctest --preset linux-debug`。

运行测试（Windows）：

```bat
ctest --preset win-release
```

真实 PostgreSQL 集成测试需显式设置 `OLY_PG_DSN` 指向专用回环测试库（库名 `oly_continuous_test`）；故障注入用例还需 `OLY_PG_DEADLINE_DSN`/`OLY_PG_POOL_DSN`，未设置时显式 SKIP（详见下文“构建与测试”）。`--demo` 模式注册 `dev-root`、示例世界与开发令牌，仅用于本地开发；缺省为生产模式，必须在启动前提供 `OLY_CELL_DSN`、`OLY_LLM_HOST`、`OLY_PLATFORM_OWNER` 与 `OLY_API_BOOTSTRAP_TOKEN_FILE` 等安全引导配置（见“生产启动与安全引导”）。

## 文档

| 文档 | 内容 |
|---|---|
| [01-architecture.md](docs/01-architecture.md) | 现行架构与历史约定，不约束目标实现 |
| [02-runtime.md](docs/02-runtime.md) | 当前运行时、接口、模式与已知限制 |
| [03-decisions.md](docs/03-decisions.md) | 决策与实施记录；历史决策可被新契约替代 |
| [04-engineering.md](docs/04-engineering.md) | 工程与验收；区分现行门禁和目标要求 |
| [05-memory.md](docs/05-memory.md) | 记忆现状与稳定身份、版本化结构、增量重建目标 |
| [06-scale-architecture-audit.md](docs/06-scale-architecture-audit.md) | 历史基准、成本证据与本轮静态校正 |
| [07-vnext-architecture.md](docs/07-vnext-architecture.md) | **目标架构契约**：C-ID～C-EVOLVE；N0 与后续局部切片已实现，整体未完成 |
| [08-development-roadmap.md](docs/08-development-roadmap.md) | **当前路线**：N0–N5；旧 P 系列保留作历史记录 |
| [09-continuous-development.md](docs/09-continuous-development.md) | **当前开发状态与关键历史证据**：切片验收、提交记录和剩余边界 |

文档使用顺序：07 定义目标契约，08 定义实施依赖，09 记录当前状态与验收证据；01–06 描述现状和历史证据。待验证选型、历史基准与设计目标均不代表已完成能力或 SLA。

源码注释中的 `NN §X` 是按上述文档内保留的原章节编号定位（例如 `01 §2` = 01-architecture.md 的第 01 章第 2 节）。

## 仓库布局

```
oly-engine/
├── docs/                 目标契约、路线、验收证据与历史文档
├── schema/               PostgreSQL 迁移 0001–0040
├── scripts/              构建、角色发放、部署冒烟与逻辑恢复脚本
├── src/
│   ├── core/             ULID / 强类型 ID / SHA-256 / CRC-32C / Result
│   ├── codec/            规范二进制编码
│   ├── events/           事件包络：命令/事实两域、哈希链
│   ├── logdb/            段存储：组帧、CRC、滚动、尾读
│   ├── exec/             执行内核：loop 池、轮式调度、两车道队列、计算池
│   ├── domain/           领域内核：主体/卡片/会话/权限 + 权威注册表
│   ├── identity/         身份分片：单写者 + 原子快照 + 谱系
│   ├── session/          会话运行时：准入/估分/提示板/决策/记忆/重放
│   ├── memory/           长期记忆：候选 × 覆盖 × 结构化 × 召回；F3 scope/revision/retrieval
│   ├── memory_pg/        F3 记忆 PostgreSQL 权威/投影适配器
│   ├── budget/           F4 租户预算：账期/预算树/不可变分录/预留/角色授权
│   ├── budget_pg/        F4 预算 PostgreSQL 权威适配器
│   ├── timeline/         F5 时间线：会话谱系/分支/不可变切点/保留 pin
│   ├── timeline_pg/      F5 时间线 PostgreSQL 权威适配器
│   ├── director/         F5+ 持久导演领域：控制状态/注入/召回/确定性摘要
│   ├── director_pg/      F5+ 导演 PostgreSQL 权威适配器
│   ├── entitlement/      F4++ 订阅/权益账本领域：订阅头/翻译意图/确定性预算命令
│   ├── entitlement_pg/   F4++ 权益 PostgreSQL 权威适配器
│   ├── world/            世界聚合领域：权限位、角色策略、授权委托与确定性编解码
│   ├── scene/            场景共处领域：场景/访客能力/在场租约/消息类型与确定性 ID
│   ├── lineage/          会话谱系：fork / discard / 父链重放
│   ├── config/ / quota/  配置面 / 配额
│   ├── gateway/          模型网关：优先级车道、预留结算、熔断
│   ├── api/              REST + WS：鉴权、命令受理、流订阅
│   ├── cell/             Cell 契约：完整身份、命令摘要、提交批次与状态代数
│   ├── cell_svc/         CellService 事务业务编排与有界重试
│   ├── pg/               共享 libpq 管道：结果/参数/期限/连接池（各 *_pg 适配器复用）
│   ├── cell_pg/          PostgreSQL Cell 存储适配器
│   ├── obs/              运营指标注册表、延迟直方图与就绪探针
│   ├── net/              有界出站 HTTP(S) 客户端（OIDC discovery/JWKS）
│   └── app/              oly-server / oly-task-worker / oly-provision / oly-supervisor 入口
├── tests/
│   ├── unit/             模块单元、集成与 HTTP/WS 测试
│   ├── gate/             门禁：模块三态、锁白名单、线程预算
│   ├── golden/           黄金回放与端到端测试
│   ├── support/          测试用 HTTP/TLS 服务与辅助设施
│   └── fixtures/         测试证书等固定夹具
└── bench/                Cell PostgreSQL 同语义基准
```

模块是独立静态库 target（`Oly::core` …），依赖单向，由 CMake 强制。

## 构建与测试

依赖走 vcpkg 清单（`catch2`、`boost-asio/beast/json`、`spdlog`）。Windows 的规范入口是 `python scripts\build.py`（见下文），它执行的手工序列如下，仅供排错时对照：

```bat
chcp 65001
set VSLANG=1033
set VCPKG_ROOT=D:\Player\VS\vcpkg
cmake --preset win-release
cmake --build --preset win-release
ctest --preset win-release
```

源码路径含中文时，配置与编译所在的控制台代码页决定 MSVC `/showIncludes` 依赖行的编码，进而决定 Ninja 能否记录依赖；在 GBK 控制台下配置或构建会造成零依赖的假收敛（改头文件不再触发重编译）或每次重编。Windows 下统一使用规范入口，它把 configure、构建与校验固定在同一 UTF-8 环境（代码页 65001、`VSLANG=1033`），自动定位 Visual Studio，并要求干跑无待做且没有零依赖对象，否则以退出码 2 结束：

```bat
set VCPKG_ROOT=D:\Player\VS\vcpkg
python scripts\build.py
python scripts\build.py oly_tests --jobs 8
python scripts/build.py --check
```

不要绕过该入口直接运行 `cmake`/`ninja`，也不要使用临时构建脚本。构建产物只放在 `build/<preset>/`，日志与临时输出写入 `build/logs/`。Linux/macOS 不受代码页影响，仍按预设命令构建；上面的手工序列仅供排错时对照。

Linux：`cmake --preset linux-debug && cmake --build --preset linux-debug && ctest --preset linux-debug`。

Boost 是主构建硬依赖；启用测试（默认）时缺少 Catch2 3 会在配置阶段失败，只有显式 `-DOLY_BUILD_TESTS=OFF` 才允许无测试构建。验收前用 `ctest --preset win-release -N` 确认测试已注册。预设见 `CMakePresets.json`；默认警告即错误。PostgreSQL/libpq 是可选依赖：找到时编译 `src/cell_pg` 集成测试，设置 `OLY_PG_DSN` 后才实际连接数据库，否则用例显式 SKIP。deadline/断连/连接池故障测试还须分别显式设置 `OLY_PG_DEADLINE_DSN`、`OLY_PG_POOL_DSN`，仅接受带明确端口、库名 `oly_continuous_test` 的专用回环测试库；不得将故障注入指向业务库。只设置 `OLY_PG_DSN` 不代表这些故障用例已实际运行。

## 运维与部署

### 受控权威发放

在受控环境设置 `OLY_PROVISION_DSN`。`oly-provision` 的 JSON 配置仍用 `schema: 1`。省略 `admission_accounts` 或传 `[]` 时，数据库迁移到 0005 即可，旧请求的 v1 摘要不变。下例同时发放费用和受理额度，**非空 `admission_accounts` 要求数据库迁移到 0012 或更高版本**。工具先核对命令摘要，再检查 0012 是否就绪。新命令在检查未通过时返回 `cell.schema_upgrade_required`，不会部分发放。

将示例保存为 `provision.json`，按实际发放意图调整完整 ID、分区、owner/epoch、issuer 时间窗和两类额度。窗口不能随重启重算。密钥只通过 `key_file` 引用。

```json
{
  "schema": 1,
  "tenant": "01ARZ3NDEKTSV4RRFFQ69G5FAV",
  "partition": 1,
  "command": "01ARZ3NDEKTSV4RRFFQ69G5FAW",
  "cell": "01ARZ3NDEKTSV4RRFFQ69G5FAX",
  "epoch": 1,
  "issuer": {
    "generation": 1,
    "issue_from_ms": 1797033600000,
    "issue_until_ms": 1797120000000,
    "max_window_ms": 86400000,
    "key_reference": "cell-signing-v1",
    "key_file": "../secrets/cell-signing.key"
  },
  "quotas": [
    {"principal": "01ARZ3NDEKTSV4RRFFQ69G5FAY", "unit": "credit", "limit_amount": 1000}
  ],
  "admission_accounts": [
    {"principal": "01ARZ3NDEKTSV4RRFFQ69G5FAY", "max_pending": 8}
  ]
}
```

```bat
oly-provision --config provision.json
```

仅接受 `--config <file>` 或 `--help`，DSN 仅从上述环境变量读取。配置最大 64 KiB、深度 4，拒绝未知字段、缺失必填字段和重复键（含转义后重复）。数值须为 JSON 整数。`key_file` 相对配置文件目录解析，文件须为 64 位 hex，可带末尾 LF 或 CRLF。

| 数组 | 每次发放的独立上限 | 账户约束 |
|---|---|---|
| `quotas` | 必填，可为 `[]`，最多 64 项 | `(principal, unit)` 唯一，`limit_amount` 为费用额度 |
| `admission_accounts` | 可选，最多 64 项 | 必填非 nil 且唯一的 `principal` 和 `max_pending`，可选 `max_pending_bytes`。两个上限均为 `0..9223372036854775807` 的整数 |

示例为同一主体发放 1000 credit，允许最多 8 条已计量命令同时待完成。`max_pending: 0` 仍创建账户，拒绝需要占用额度的新受理。省略账户不会删除既有配置。

迁移到 0014 后，可在同一项中增加 `"max_pending_bytes": 1048576`，把待处理输入限制为 1 MiB。省略时，新账户不设字节上限，已有账户保留原值。显式指定时必须与已有上限完全一致，不能借发放调整上限。JSON `null` 无效。

分区、签发者、两类账户与发放记录在同一事务内提交，任一冲突整笔回滚。数组重排不改变摘要。同一发放命令增删账户或改变上限会返回 `cell.identity_conflict`。新命令只能创建缺失账户或核对相同上限，重放只核对原请求中的账户。受理上限不符或重放时账户缺失返回 `cell.admission_quota_conflict`，不自动修复。两种路径都保留 `pending` 和费用账户的 `used/reserved`。旧 issuer 的 NULL fingerprint 仍按 `cell.issuer_unverified` 拒绝。

退出码 0 表示已发放或重放，2 表示输入错误，3 表示未提交或打开失败，4 表示结果未知。遇到 `unknown` 须以同一 `command`、完整配置和相同密钥材料重试核对。仅 `provisioned` 和 `replayed` 输出请求项数 `quota_count` 与 `admission_account_count`，不披露密钥、路径、key reference 或摘要。

迁移 0015 后可用同一工具接受 `schema: 2` 对既有受理账户在线调额或退役，不改变 `schema: 1` 的发放行为。`schema: 1` 只创建或核对账户，不会解除已有 `retired` 标记，也不会修改限额；需要解冻或调额时必须使用对应期望值的 `schema: 2` 命令：

```json
{
  "schema": 2,
  "tenant": "01ARZ3NDEKTSV4RRFFQ69G5FAV",
  "partition": 1,
  "command": "01ARZ3NDEKTSV4RRFFQ69G5FAZ",
  "changes": [
    {
      "principal": "01ARZ3NDEKTSV4RRFFQ69G5FAY",
      "max_pending": 12,
      "max_pending_bytes": null,
      "retired": false,
      "expected_max_pending": 8,
      "expected_max_pending_bytes": null,
      "expected_retired": false
    }
  ]
}
```

`changes` 为 1..64 项且主体唯一；每项必须显式给出新配置和 `expected_*` 当前值，`max_pending_bytes` 与 `expected_max_pending_bytes` 为整数或 `null`（无字节上限），布尔字段必须是 JSON 布尔值。新上限不得低于当前 `pending` 或 `pending_bytes`；期望值不匹配、账户缺失或越界分别返回 `cell.admission_quota_conflict`、`cell.admission_account_missing`、`cell.admission_limit_below_usage`，整笔事务回滚。`retired: true` 仍计量并允许在途命令结束归还额度，但拒绝新的受理；不会删除账户或重置计数。同一 `command` 同参数的精确重试返回 `replayed`，即使之后账户又被其他命令修改，仅返回原命令成功记录而不再次改写；同键改参数返回 `cell.identity_conflict`。UnknownCommit 仍按同一完整配置核对。仅 `reconfigured` 与 `replayed` 输出 `change_count`，不披露密钥、路径、reference 或摘要。

迁移 0015 后，同一工具还接受只读 `schema: 3` 审计某个 `(tenant, partition)` 的受理账户与积压，不写入任何状态、不返回主体或命令身份：

```json
{"schema": 3, "tenant": "01ARZ3NDEKTSV4RRFFQ69G5FAV", "partition": 1}
```

输出固定结构 `scope/accounts/receipts/checks`：`accounts` 为账户数、退役数、待处理条数与字节总数；`receipts` 区分已计量待处理、旧 0014 前仅计条数的待处理、未计量积压及其实际输入字节、已超过 `execution_deadline_ms` 的待处理数；`checks` 报告账户条数、账户字节、逐回执输入字节三类漂移计数。三者全为 0 时 `status=clean` 并退出 0；存在漂移时向 stderr 输出 `status=drift` 并退出 5；数据库/schema 不可用退出 3，输入非法退出 2。该工具只核对，不取消、不排空、不自动收束积压。

迁移 0034 后，同一工具接受 `schema: 4` 做一次有界、幂等、可审计的**历史遗留积压排空**（仅目标为执行期限/受理计量之前产生、无 `execution_deadline_ms` 且 `NOT admission_metered OR admission_bytes IS NULL` 的 accepted/running 回执）：

```json
{"schema": 4, "tenant": "01ARZ3NDEKTSV4RRFFQ69G5FAV", "partition": 1, "command": "01ARZ3NDEKTSV4RRFFQ69G5FAW", "epoch": 1, "before_ms": 1790000000000, "retention_ms": 86400000, "limit": 8}
```

- `before_ms` 不得晚于数据库当前时间；`retention_ms` 为 1..31536000000，`limit` 为 1..64；`epoch` 必须匹配 ACTIVE 分区当前 owner epoch。
- 事务按 partition→stream→receipt→quota account→reservation→task/outbox 锁序执行，扫描窗口 `min(512, limit*8)`；无效果证据（无 attempt/journal/候选/outbox/费用保留票据）的命令原子终结为 `failed`/`legacy_drained`，归还受理条数/字节并释放仅属于待处理任务的 `reserved` 票据；有证据项只计入 `skipped_evidence` 且不改写任何持有标记；`limit` 仅限制本次终结条数，其余合格项计 `deferred`。
- 命令账本 `admission_backlog_drain_commands` 以 `(tenant, partition, command)` 幂等：首次输出 `status=drained` 与 `counts{scanned,drained,skipped_evidence,skipped,deferred}`，精确重放输出 `status=replayed` 与存储计数且不再扫描，同命令改参数返回 `cell.identity_conflict`，COMMIT 未确认退出 4 并须以同一完整配置重试。需要迁移 0034；缺迁移退出 3 `cell.schema_upgrade_required`。该命令只排空历史遗留类别，不处理带 `execution_deadline_ms` 的命令（由期限收束 worker 处理）或已有证据的命令（需显式对账）。

### 纯文本模型任务（组件已验收）

库接口新增 `CellService::submit_text_task` 和 `POST /v1/cell/streams/{stream}/model-tasks`，由可信装配设置 `CellServiceOptions.text_task_provider`、`text_task_model`、`text_task_config_version`、`max_output_bytes_limit` 和可选 `text_task_partition`。未装配时端点返回 `cell.text_task_unconfigured`。`oly-server` 现可通过严格环境组 `OLY_TEXT_TASK_PROVIDER` + `OLY_TEXT_TASK_MODEL` + `OLY_TEXT_TASK_CONFIG_VERSION`（三者必须同设）及可选 `OLY_TEXT_TASK_MAX_OUTPUT_BYTES`（1..65536，默认 65536）、`OLY_TEXT_TASK_PARTITION`（0..65535；启用时 `OLY_CELL_RECEIPT_RETENTION_MS` 不得超过 30 天）启用任务受理；只设部分键、名称为空/非法、缺 `OLY_CELL_DSN` 或值越界均启动失败，成功时记录不含凭据的启用参数日志。联合部署时该分区应与 `oly-task-worker` 的 `OLY_CELL_PARTITION` 对齐。`oly-server` 现已默认以生产模式启动并支持显式安全引导（见上文）；宿主持久消费 shutdown handoff 与统一编排接线仍待完成，管理/运行双角色部署与文本任务连接冒烟已由 `scripts/test_two_role_deployment.py` 验证（迁移 0035）。可选固定 `text_task` 费用、受理预留、结果一次结算与取消/到期释放已接入服务与存储。

提交格式：

```http
POST /v1/cell/streams/{stream}/model-tasks
Authorization: Bearer ...
Content-Type: application/json

{"command":"<非 nil ULID>","prompt":"...","max_output_bytes":256}
```

受理事务同时写 accepted receipt、inbox 与 ready task，确认后返回 `202` 及签名 receipt、task 和 `local_flush` evidence。同 command 同请求重放返回原 task/receipt，终态后返回 `200`；UnknownCommit 仍要求按原身份核对。结果读取复用 receipts/history。任务不把命令受理时间窗用作执行期限，积压不会仅因受理窗结束失去执行资格。执行组件使用单存储车道、有界 HTTP executor 与严格纯文本业务 revalidator；可信 provider/model/config_version 必须与受理 envelope 一致，缺失 usage 保持缺失，外部未知效果不自动重发。真实回环 HTTP+PG 闭环和保留结果重启安装已通过，Release 全量 17/17、818 个用例/967082 条断言。组件验收与正式入口完成分别记录在 [09](docs/09-continuous-development.md)。

`POST /v1/cell/streams/{stream}/model-tasks/{command}/cancel`（需 reply scope，且调用者仍持有该流 `message.write` 权限）可取消本主体尚未派发的文本任务；通用入口 `POST /v1/cell/streams/{stream}/commands/{command}/cancel` 接受 `{"action":"message.send"}`（取消自身主体，要求当前 `message.write`），或 `{"action":"...","principal":"<目标主体 ULID>"}`（当前持有 `member_manage` 可代同一流内其他主体取消），除此之外不允许多余字段。两者的存储事务按 partition→stream→receipt→quota→reservation→task 锁序重验当前 epoch、生命周期与 actor ACL：将 accepted/running 回执、inbox 及 ready/claimed 且无 attempt 的任务转为 `cancelled`/`terminal`，归还受理条数与字节，并释放属于该命令待处理任务且仍为 `reserved` 的固定任务票据。已有 dispatching/result/unknown 任务、attempt、结果日志、安装候选、其他费用或 outbox 证据，以及 audit/recovery hold 或 reconciliation 状态均返回 `409 cell.command_in_flight` / `cell.command_hold`；已进入其他终态返回 `409 cell.command_terminal`，未知命令返回 `404 cell.receipt_missing`。重复取消返回 `200` 且 `replayed=true`，终态时间与保留期不变；取消重放忽略后来保留期配置变化。取消不证明任何外部效果失败，也不授予重发或其他费用释放权限。

`PostgresCellStore::expire_due_commands`（`CommandExpiryStore` 端口）按数据库时钟对有持久 `execution_deadline_ms` 且已过期的 accepted/running 命令做有界收束（limit 1..64）：无 attempt/journal/候选/outbox 证据且无 hold 时，原子将回执与 inbox 置为 `failed`（`result_code=deadline_exceeded`）、无 attempt 的 ready/claimed 任务置为 terminal，释放属于该命令待处理任务的 `reserved` 票据，并通过触发器归还受理条数与字节；存在效果证据时只标记 `reconciliation_pending=true`，不伪造终态、不释放占用或票据。非 active 生命周期、hold 或并发状态变化跳过；终态与重放幂等，COMMIT 丢失返回 `CommandExpiryUnknown`。批次先按确定键序锁定 stream/receipt，再按全局排序的 `(tenant, partition, principal, unit)` 锁定批次内全部 quota accounts，随后逐命令按 reservation→task 顺序检查，避免跨命令锁序颠倒。schema 0016 为到期扫描增加 partial index。`TaskStorageWorkerOptions::expire_due_commands` 默认 `false`，显式启用时要求 `expiry_retention_ms>0`、`max_expiries_per_pump` 为 1..64、`expiry_interval` 为 1..3600000 ms（默认 1000 ms），仅在存储车道正常运行期间按间隔调用，quiesce/stop 时不收束；`Unknown`/`NotCommitted` 不使 worker 失败并下轮重试，Snapshot 记录 `commands_expired`、`command_expiries_marked`、`command_expiry_errors`。正式 `oly-server` 仍未默认启用该选项，阈值与告警运维尚未接线。

独立正式任务入口 `oly-task-worker`（仅支持 `--help` 或无参数）提供文本任务运行时：strict 环境配置读取 `OLY_CELL_DSN`、`OLY_CELL_PARTITION`、`OLY_CELL_OWNER_EPOCH`、`OLY_TEXT_TASK_PROVIDER/MODEL/CONFIG_VERSION` 与真实 `OLY_LLM_*` 配置；不提供 FakeProvider 降级，不输出 DSN/API key/异常文本。它使用独立 Postgres 单槽存储车道、`TextTaskExecutor` 与按当前 partition/epoch 构造的 `TextTaskRevalidator`，默认要求 journal + install candidate + successor recovery 并启用期限收束（保留期来自 `OLY_CELL_RECEIPT_RETENTION_MS`，默认 7 天，须与 API 服务一致；可用 `OLY_TASK_*` 严格 `0|1`/边界参数调整批量、节拍与期限收束）。收到 SIGINT/SIGTERM 时执行有界 stop/join 并仅在所有本地工作收束、无未发布 handoff、无 journal flush 失败时返回 0；非法配置退出 2，启动/运行/停机失败退出 1。可选持久停机报告组：同时设置 `OLY_TASK_SPOOL_DIR`（预配置目录）与 `OLY_TASK_STORE_NAMESPACE`（非零 64 位十六进制 SHA-256 标识），可选 `OLY_TASK_HANDOFF_ID`（非 nil 26 字符 ULID，缺省启动时生成）；三者只允许完整出现，缺项或非法值拒绝启动。启用后通过 `TaskStorageHost`/`TaskHandoffSpool` 在停机时发布完整 stop report（含 handoff evidence）并仅在发布确认后正常退出，未确认发布保留原 worker/slot 并由 fail-stop 语义阻止静默丢弃。`OLY_CELL_RECEIPT_RETENTION_MS` 同时受 1..365 天限制。可选运营 HTTP 监听组：`OLY_TASK_OPS_PORT`（1..65535）启用，可选 `OLY_TASK_OPS_HOST`（数值 IPv4/IPv6，缺省 `127.0.0.1`），非回环地址必须显式 `OLY_TASK_OPS_PLAINTEXT_ALLOWED=1`，缺端口但设置其余项拒绝启动；提供 `/health/live`、`/health/ready` 与 `/metrics`（就绪区分存储车道与有界结果日志，停机请求后立即回报 `task_worker.stopping`），未知路径 404、非 GET 405。该入口可由 `oly-supervisor` 与 `oly-server` 一起托管（见下文“单节点进程监督 oly-supervisor”），并已与 `oly-server` 在共享 PostgreSQL 与独立运行/登录角色下完成连接冒烟（见下文“正式双角色部署与连接冒烟”）。

本地交接库现已提供 `TaskHandoffSpool`、`TaskStorageHost` 与保守核对器：独占目录、不覆盖发布、exact-ID 未知重试，发布失败保留 worker/future，恢复核对不重派发。它们尚未接入正式入口，且不提供文件 ack/退役；spool 本身不提供安装前 write-ahead，当前默认关闭的持久安装候选见下段。不能据此声明 N2 完成。此前本地交接切片 Release CTest 18/18；Catch2 879 通过/1 因 OS 符号链接权限跳过，1,779,044 条断言通过；独立子进程验证未解决 slot 的 fail-stop。ULID 解码已拒绝超过 128 bit 的首字符别名（首字符仅 `0..7`），不改变合法旧编码/字节映射，也不等于标准字节互通迁移完成。平台及故障验证边界见 [09](docs/09-continuous-development.md)。

安装候选切片已验收：`OLYB v1` canonical codec 保存 `CommitBatch` 全 16 字段，整帧上限 16 MiB；schema 7 每个完整 result key 仅保留一个 immutable candidate。原结果 journal 与 candidate 均 retain 确认后才安装，业务事务原子关联 candidate/journal installed、task terminal 与精确终态 receipt；有界扫描包含 installed/unconfirmed，只有当前权威下的 positive confirmation 才标记 confirmed。runner 的 `candidate_required` 与 worker 的 `require_install_candidates` 均为显式 opt-in、默认 `false`，启用要求 journal 与 schema 7 readiness。`f4b343a` 基线缺 exact-key candidate lookup，候选模式禁用 journal-only 恢复；当前精确查找与恢复协调增量已验收（定向 28/455551；Release CTest 18/18、94.48 s；914 个用例中 913 通过/1 OS 符号链接权限跳过，4006031 条断言通过），支持端口的适配器可在当前权威下确认缺失后显式业务重验证，固定 pending 不变。未实现该端口仍保守阻塞；尚无 negative resolution、successor candidate、文件退役或正式 server 装配。candidate 定向 30 个用例/113962 条断言通过；schema 7 独立 restore fixture 7/7、3.534 s、无 SKIP，通过全键/全行/schema/sequence 对比及恢复后约束检查。修复 5 处旧 PG 夹具的随机分区碰撞后，最终 Release CTest 18/18、93.19 s，Catch2 898 个用例中 897 通过/1 因 OS 符号链接权限跳过，3499336 条断言全部通过；三项专用 PG DSN 显式启用。N2 仍未完成，细节见 [07 §6.2](docs/07-vnext-architecture.md#62-已知任务结果日志0006已提交验收) 和 [09](docs/09-continuous-development.md)。

schema8 永久安装栅栏已验收：独立端口按精确候选引用执行不可逆禁止，数据库行版本与触发器栅栏阻挡后续旧安装；原始日志、pending 及外部效果不确定性保留。独立逻辑恢复 7/7、定向 35/1030616 与 Release CTest 18/18（99.52 s）通过；Catch2 921 个用例，920 通过/1 OS 符号链接权限跳过，4828422 条断言通过。当前不提供后继候选、自动禁止或文件退役。迁移须先停写并排空旧事务/快照/prepared，不能仅依赖 DDL 锁。当前进度见 [09](docs/09-continuous-development.md)。

### PostgreSQL 最小权限运行角色

迁移 36 的数据库上可用独立脚本发放受限 NOLOGIN 组角色（脚本只创建/核对组角色，不创建登录账号或密码，不创建数据库）：

```bat
python -I scripts/provision_postgres_runtime_role.py --dsn-env OLY_PROVISION_DSN --pg-bin "C:/Program Files/PostgreSQL/18/bin" --role oly_cell_runtime
```

操作者另建登录角色并授权成员关系（例如 `CREATE ROLE oly_app LOGIN ...; GRANT oly_cell_runtime TO oly_app;`），须使用独立管理角色执行迁移、`oly-provision`、引导和角色发放。脚本可重复执行且不输出 DSN/错误细节；它撤销 PUBLIC 对 schema/表/函数/序列的权限，给运行角色授予 schema USAGE、所有表的 `SELECT/INSERT/UPDATE`、函数 EXECUTE 及序列读取，但 `schema_migrations`、`partitions`、`identity_issuers`、`authority_provisions`、`admission_account_commands` 仅保留 `SELECT`；迁移 17/18 的世界与场景表同样纳入运行授权，仅对 `oly_cell.world_owners`（owner 移除且受最后 owner 触发器保护）与 `oly_cell.scene_presence`（场景离开删除在场行）额外授予 `DELETE`，其余世界/场景表继续拒绝 DELETE。脚本不授予 DDL、TRUNCATE、REFERENCES、TRIGGER、WITH GRANT OPTION 或 `session_replication_role`。后续迁移新增对象后需重新执行脚本。迁移 0035 新增 SECURITY DEFINER 的 `oly_cell.partition_share_lock(integer)`（只对指定分区块执行 `FOR SHARE` 并返回既有三列 `cell_id/owner_epoch/phase`，运行角色通过函数 EXECUTE 调用，无需也不获得 `partitions` 的 DML 权限），并把 5 个固定 SQL 函数（`lock_commit_scope`、`check_receipt_issue_window`、`guard_task_install_candidate`、`guard_task_candidate_successor_proposal`、`guard_task_candidate_successor_activation`）调整为 `SECURITY DEFINER` + 固定 `search_path`，使触发器内的共享行锁不再要求调用者拥有管理表 UPDATE 权限；`partitions`/`identity_issuers` 等管理表仍只有 SELECT；迁移 0036 的自治检查点 `director_autonomy_runs` 只授 `SELECT/INSERT/UPDATE`（触发器同样拒绝 DELETE/TRUNCATE）。该隔离不替代认证/TLS/备份，也不改变现有单连接测试方式。

### 正式双角色部署与连接冒烟

`scripts/test_two_role_deployment.py` 是可重复的生产部署冒烟：在专用回环 PostgreSQL 上用管理角色创建全新数据库并应用迁移 1..36、以 `oly-provision` 发放分区归属/签发者窗口、以 `provision_postgres_runtime_role.py` 发放运行组角色，另建两个仅继承该组的 LOGIN 角色分别给 `oly-server` 与 `oly-task-worker`；回环 OpenAI 兼容桩充当真实 HTTP provider，两个进程以生产模式/严格环境运行，验证 live/ready（健康端点按契约使用平台 Owner + admin 凭据）、bootstrap 令牌兑换 Owner 令牌、`/v1/metrics`、创建流、文本任务受理→执行→`committed` 回执（`model-text-ok`）→`model.text.completed` 事实、上游恰一次请求，以及同数据根同运行 DSN 重启后的令牌/回执/历史持久性；随后以 `oly-supervisor` 托管两进程，验证硬杀 worker 后自动重启且新任务再次完成、Ctrl-Break/SIGTERM 有序停机（server→worker）且 supervisor 退出 0、缺配置子进程退出 2 且不重启不建根、缺子进程可执行文件退出 2；结束时清理临时库与角色，脚本/服务日志不输出引导令牌或签名密钥。设置以下环境后运行（需已构建 `oly-server`、`oly-task-worker`、`oly-supervisor`、`oly-provision`）：

```bat
set OLY_DEPLOY_SMOKE_DSN=postgresql://postgres@127.0.0.1:55432/oly_continuous_test
set OLY_DEPLOY_SMOKE_PG_BIN=C:\Program Files\PostgreSQL\18\bin
set OLY_DEPLOY_SMOKE_BIN_DIR=<repo>\build\win-release\src\app
python -I -B -m unittest discover -s scripts -p "test_two_role_deployment.py" -v
```

该路径覆盖管理/运行角色分离、两个独立 LOGIN、生产进程启动、文本任务连接与 `oly-supervisor` 托管（崩溃重启、有序停机、失败快速退出）；正式部署仍需运维配置登录角色口令、pg_hba/TLS、OS 服务封装（systemd/Windows 服务）、服务发现、外部指标抓取/告警与备份。

### 单节点进程监督 `oly-supervisor`

`oly-supervisor` 把 `oly-task-worker` 与 `oly-server` 作为一组托管，用法与 `oly-server` 一致（`--demo`/`--production`，缺省生产；`[port [root]]`），两个子进程继承同一份环境变量，因此先按上文配置好两入口所需环境即可：

```bat
set OLY_SUPERVISOR_CHILD_DIR=<repo>\build\win-release\src\app
oly-supervisor --production 8080 D:\oly-data
```

- **生命周期。** 启动序固定为 worker→server；收到 Ctrl+C/Break（Windows）/ SIGTERM（Linux）时先停 server（停止新受理）再停 worker，每个子进程有独立优雅停机宽限期，超时强制终止并以非 0 退出；Windows 下可执行/控制台无法送达优雅信号时回退 `TerminateProcess` 并记失败。
- **重启与失败策略。** 子进程异常退出（含未请求的 0 退出）按 `base * 2^(failures-1)` 退避重启并封顶；运行时长达到 `stable_after_ms` 后重置失败计数；连续失败达上限视为崩溃循环，停止另一子进程并以 1 退出；任一子进程以退出码 2（配置拒绝）退出时不重启，停止另一子进程并以 2 退出；缺任一子进程可执行文件在启动前退出 2。
- **配置（均可选，严格校验）。** `OLY_SUPERVISOR_CHILD_DIR`（缺省为本可执行文件目录）；`OLY_SUPERVISOR_BACKOFF_BASE_MS`（10..60000，默认 250）；`OLY_SUPERVISOR_BACKOFF_MAX_MS`（≥ base，10..600000，默认 30000）；`OLY_SUPERVISOR_STABLE_MS`（100..3600000，默认 10000）；`OLY_SUPERVISOR_GRACE_MS`（100..600000，默认 30000）；`OLY_SUPERVISOR_MAX_FAILURES`（1..64，默认 8）。
- **边界。** 只负责 OS 进程生命周期（Windows Job Object 保证 supervisor 异常退出时子进程被回收），不代理 HTTP/WS 流量、不替代两子进程各自的健康/就绪/指标面，不输出环境值/DSN/令牌/密钥；不提供按角色差异化环境注入、服务发现、滚动升级或跨节点编排。Windows 下请使用 `CREATE_NEW_PROCESS_GROUP` 或服务封装投递停止信号，两段子进程会收到定向 `CTRL_BREAK_EVENT`。

### Cell PostgreSQL 同语义基准

Release 构建提供 `oly-cell-bench`，用于在专用回环 PostgreSQL 测试库上直接度量真实 `CellService → PostgresCellStore` 路径（签名、Admission、Commit、重放、授权回执查询、历史分页，无 HTTP/代理/RTT），输出单调时钟延迟分位数与吞吐 JSON。`OLY_CELL_BENCH_DSN` 必须显式设置，且仅接受 host `127.0.0.1`/`::1`、显式端口、`*_test` 或 `oly_cell_bench_*` 数据库，不接受 URI query/fragment、service 覆盖或非回环地址；专用库会保留随机 tenant/stream 测试数据，不用于生产库。参数：`--messages`（默认 200，1..100000）、`--replays`（100）、`--lookups`（100）、`--history`（50）、`--clients`（1..16）、`--pool`（1..16）、`--warmup`（10）、`--out <file>`；错误只输出固定 JSON 码，不输出 DSN/密钥/异常文本。结果语义为 `local_flush; cell_service; postgresql; no_http`，不含 HTTP、网络 RTT、HA/PITR，也不构成跨存储选型的容量承诺。

### 逻辑备份恢复演练

以下命令从仓库根目录执行。先停止专用源库业务写入及 DDL，并在受控环境中设置 `OLY_N4_DSN` 为 PostgreSQL URL；须显式提供数字回环地址（127.0.0.1 或 ::1）、端口、用户和库名，不接受 query/fragment。源库名仅允许 `*_test` 或脚本识别的 fixture 名，且须与 `--source-db` 完全一致。客户端须为 PostgreSQL 17+，major 与服务器一致。示例假定源库名为 `oly_continuous_test`，安装目录按本机调整。

```bat
python -I scripts/verify_postgres_logical_backup.py --dsn-env OLY_N4_DSN --source-db oly_continuous_test --pg-bin "C:/Program Files/PostgreSQL/18/bin"
```

三个参数已按脚本核实：`--dsn-env` 是保存源库 DSN 的环境变量名，`--source-db` 是显式源库名，`--pg-bin` 是 psql/pg_dump/pg_restore 所在绝对目录。脚本从环境读取 DSN，不将其放进子进程 argv；操作账号须具备源库读取和 CREATE DATABASE 等演练权限；备份恢复工具不迁移 ownership、角色授权或 cluster-global 对象，运行角色隔离由独立脚本负责。成功返回码为 0，stdout JSON 的 `status` 为 `passed`；报告只输出摘要/计数等校验信息，不输出行数据或凭据。每次 CREATE 新库，拒绝复用已有库，不使用 `--clean` 或 DROP；成功与失败的恢复库均保留，由操作者按报告确认后显式清理。custom archive 是临时文件，退出时删除；该工具用于恢复完整性演练，不能充当持久备份仓库。文档不记录临时数据库 UUID 详单。

## 功能与接口参考

### 生产启动与安全引导

生产启动模式（`oly-server` 默认，2026-12-24）：省略 `--demo`/`OLY_DEMO=1` 即进入生产模式；日志线程、目录与 Server 创建前强制校验 `OLY_CELL_DSN` 非空（PostgreSQL Cell 后端）、`OLY_CELL_BOOTSTRAP=0`、`OLY_LLM_HOST` 非空（真实 HTTP provider，不使用 FakeProvider）、`OLY_PLATFORM_OWNER`（非 nil ULID）与 `OLY_API_BOOTSTRAP_TOKEN_FILE`（文件含 32..256 个可见 ASCII 字符，可带单个 LF/CRLF；错误不回显内容）。`--production` 可显式指定生产，`--demo` 与 `--production` 或 `OLY_DEMO` 冲突/重复均退出 2，且失败不创建数据根目录。生产不注册 `dev-root`、不创建示例世界/身份/`world.txt`；启动后先以 `Authorization: Bearer <bootstrap token>` 调用 `POST /v1/auth/tokens`（body `{"principal_id":"<OLY_PLATFORM_OWNER>"}`）兑换平台 Owner 人类令牌，bootstrap token 本身不能直接访问其他端点。首启在身份状态为空时持久写入该 Owner（段模式与共享日志均生效），同存储重启复用；既有身份状态不含配置 Owner 时以 `identity.platform_owner_missing` fail closed。启动日志记录 `mode=production` 与 `platform_owner`，不打印令牌。demo 入口（`--demo`/`OLY_DEMO=1`）仍保留固定身份、`dev-root`、示例世界与可选 FakeProvider，仅用于本地开发与测试。

### API 凭据与令牌生命周期

API 凭据持久化与生命周期（2026-12-24）：`api::Auth` 表以 SHA-256(token) 摘要为键，内存与磁盘都不保存 Bearer 明文；`oly-server` 两种模式都使用 `<root>/credentials.v1.json` 原子快照（仅摘要与元数据、严格校验、损坏 fail closed），每次签发/撤销先持久提交再替换内存表，写失败返回 500 `auth.credential_persist_failed` 且内存不变。新签发的人类/服务令牌默认 `OLY_API_TOKEN_TTL_MS=86400000`（24 小时；0 表示不过期，允许 0..2592000000），请求体可选 `ttl_ms` 覆盖；`OLY_API_CREDENTIAL_CAPACITY` 默认 4096（1..65536），满时仅清理过期/撤销记录，活跃记录永不驱逐（仍满返回 429 `auth.credential_capacity`）。`POST /v1/auth/tokens` 与 `/v1/auth/service-tokens` 响应保留 `token` 并增加 `digest/kind/scopes/created_at_ms/expires_at_ms/revoked_at_ms/state`；`POST /v1/auth/revoke` 以当前 Bearer 自撤销；`GET /v1/auth/tokens` 与 `POST /v1/auth/tokens/{digest}/revoke` 仅 Owner 人类令牌可用（列表永不含明文且按摘要升序；`GET` 支持 `limit` 1..256 默认 64、`after_digest` 非 nil 64-hex 摘要键集游标与 `state=active|expired|revoked|all` 过滤，响应含 `count`/`truncated`；非法或空值 400 `validation_failed`；按摘要撤销幂等返回 `already_revoked`，未知摘要 404）。过期/撤销凭据在所有鉴权入口统一返回 401；`/v1/metrics` 增加 `oly_api_credentials`/`_active`/`_expired`/`_revoked` gauge。重启后已持久化的活跃令牌继续有效；`dev-root` 与 bootstrap token 语义不变；多实例并发写同一快照仍待后续。

API 审计读面 `GET /v1/auth/audit`（平台 Owner 人类令牌 + admin scope，按令牌限流裁决落环、不落 query 与凭据原文）支持 `limit` 1..512 默认 64、`before_seq` 正整数排他键集游标（按 `seq` 降序翻页留存环条目）、`decision=admit|rate_limited|table_full|anonymous|unknown_token` 与 `status`（100..599）过滤并返回 `truncated`；空值/非法值统一 400 `validation_failed`。该端点读取单进程定容内存环，用于进程内运维排障与留存窗口导出，不等同跨实例持久 SIEM 汇聚。

### 外部身份映射与 OIDC 授权码登录

外部身份映射与断言兑换（2026-12-24）：新增 `api::ExternalIdentityDirectory` 与持久快照 `<root>/external_identities.v1.json`（版本 1，仅 `issuer/subject/principal/bound_at_ms`，按 `(issuer,subject)` 排序、严格校验、损坏 fail closed、原子替换），把外部 `(issuer, subject)` 一对一绑定到本服务人类主体（同一映射同主体幂等，改绑其他主体返回 409 `external_identity.conflict`；容量 65536）。Owner 人类令牌可调用 `POST /v1/auth/external/identities`（body `{issuer, subject, principal_id?}`；省略 `principal_id` 时经身份分片异步发放属主为操作者的新人类 User 主体并返回 202 `state=provisioning`，物化前兑换返回 409 `auth.external_identity_pending`；显式指定须为已存在 User，返回 200 `state=bound`；重复同请求幂等）、`GET /v1/auth/external/identities`（排序列表与计数；支持 `limit` 1..256 默认 64、`issuer` 精确过滤与 `(after_issuer, after_subject)` 成对键集游标，响应含 `count`/`truncated`，非法或空值 400 `validation_failed`）与 `POST /v1/auth/external/identities/revoke`（body `{issuer, subject}`；解除绑定后既有令牌仍按原 TTL/撤销生效，需另行按摘要撤销）。受信任 issuer 通过 `OLY_AUTH_EXTERNAL_ISSUERS_FILE` 指向 JSON 文件配置：版本 1 仅 HS256 `{"version":1,"issuers":[{"issuer":"...","audience":"...","secret_hex":"<64..128 hex>"}]}`；版本 2 每项在 `issuer`/`audience` 外恰选 `secret_hex`（HS256，32..64 字节）、内联 `jwks`（`{"keys":[...]}`）或 `jwks_file`（相对配置文件目录）之一以启用 RS256/ES256 非对称验签。版本 3 在版本 2 之外允许 `oidc_discovery_url`（如 `https://idp.example.test/.well-known/openid-configuration`）：`oly-server` 启动时同步抓取 discovery 文档与 `jwks_uri`（要求 discovery `issuer` 与配置完全一致、`jwks_uri` 为 https 或回环 http、声明的签名算法含 RS256/ES256），之后由固定单后台线程周期刷新；配置/抓取失败保留上一份可用公钥集。远程抓取使用新的有界出站客户端 `Oly::net`（仅 https 或回环 http、TLS 证书链与主机名校验、每跳总超时、头部/响应体上限、最多 2 次同源/升级重定向并拒绝 https→http 降级，错误 `net.http.*` / `external_oidc.*`）。JWKS 只接受 RSA 2048..4096 位与 EC P-256 验签公钥（最多 64 键、文档 256 KiB、文件 1 MiB；`use` 非 `sig`/`key_ops` 无 `verify`/其他 alg 跳过；弱键、非法曲线点、重复 `kid`、空集拒绝）。`oly-server` 将配置装配为 1 秒检查间隔的 `ExternalIssuerRing`：配置文件或引用的 `jwks_file` 变化后原子重载，损坏输入保留上一份可用快照并累计失败（`external_issuer.*`/`external_jwks.*`/`external_assertion.*` 错误码稳定且不回显密钥；启动非法退出 2 且不建数据根）。`POST /v1/auth/external/exchange`（body `{assertion, ttl_ms?}`，无需 Bearer；未配置 issuer 返回 503 `auth.external_unconfigured`）校验紧凑 JWS：header `alg` 必须为 HS256/RS256/ES256 且与 issuer 密钥类型严格匹配（不匹配返回 `external_assertion.algorithm_mismatch`，防止算法混淆），可选 `typ=JWT`、拒绝 `crit`；RS256/ES256 按 `kid` 选键（缺失时尝试该算法全部公钥，无匹配 `external_assertion.key_unknown`），ES256 要求 64 字节 P1363 签名；`iss/sub/aud/exp/iat/nbf/jti` 严格校验，有效视界与生命周期 ≤24 小时，`nbf` 5 秒宽容，`iat` 超前 ≤60 秒。校验通过后按绑定查找主体（未绑定 403、pending 409、非人类 403），一次性 `jti` 重放表（进程内，重放 401、表满 429），成功后签发普通用户令牌（同一持久提交/容量/默认 TTL 与 `ttl_ms` 覆盖语义）并在响应附带 `issuer`/`subject`。新增指标 `oly_api_external_identities`、`oly_auth_external_exchange_succeeded_total`、`oly_auth_external_exchange_rejected_total`、`oly_auth_external_issuer_reloads_total` 与 `oly_auth_external_issuer_reload_failures_total`。远程 OIDC 配置环境项：`OLY_AUTH_EXTERNAL_OIDC_REFRESH_MS`（1000..86400000，默认 300000）、`OLY_AUTH_EXTERNAL_OIDC_RETRY_MS`（100..3600000，默认 5000）、`OLY_AUTH_EXTERNAL_OIDC_CA_FILE`（可选 PEM CA 文件，1 B..4 MiB，空用系统信任库）；任一 OIDC 环境项存在但未设置 `OLY_AUTH_EXTERNAL_ISSUERS_FILE` 时启动失败，不可达 discovery 在启动期退出 2 且不建数据根。验签遇 `key_unknown`/`signature_invalid` 会节流触发刷新以尽快恢复密钥轮换；新增指标 `oly_auth_external_oidc_refreshes_total` 与 `oly_auth_external_oidc_refresh_failures_total`。OIDC 授权码登录流程（配置版本 4、discovery 端点与 PKCE/nonce/单次 state、`POST /v1/auth/external/authorize|complete`）见下段；多实例共享重放表与绑定快照并发写仍待后续。

OIDC 授权码登录（2026-12-26，配置版本 4）：受信任 issuer 文件版本 4 允许在 `oidc_discovery_url` 条目上附加 `oidc_client`（`client_id` 1..256 可见 ASCII、`auth_method` 为 `client_secret_basic`/`client_secret_post`/`none`、`redirect_uri` https 或回环 http 无片段；非公开客户端须提供 16..128 字节的 `client_secret_hex`，`none` 必须省略），端点只来自 discovery 文档（`parse_oidc_discovery` 必填 `authorization_endpoint`/`token_endpoint`/`response_types_supported` 且须含 `code`；声明 `grant_types_supported` 须含 `authorization_code`、`code_challenge_methods_supported` 须含 `S256`、`id_token_signing_alg_values_supported` 须含 `RS256`/`ES256`；配置的 `auth_method` 须被 `token_endpoint_auth_methods_supported` 接受，未声明按 OIDC 默认仅 `client_secret_basic`）。`POST /v1/auth/external/authorize`（匿名，body 可空或 `{"issuer":"..."}`；多个可登录 issuer 时须显式指定，未知 400 `external_oidc.issuer_unknown`，未配置任何登录客户端 503 `auth.external_unconfigured`）生成 256-bit 随机 state/nonce/PKCE verifier（S256，仅在进程内有界台账保存 10 分钟/容量 4096、只清理过期不驱逐未过期条目、重启丢弃在途登录）并返回 200 `{issuer, authorization_url, state, expires_at_ms}`；授权 URL 保留端点既有 query 并追加百分号编码的 `response_type=code&client_id&redirect_uri&scope=openid&state&nonce&code_challenge&code_challenge_method=S256`。`POST /v1/auth/external/authorize/complete`（匿名，body `{code, state, ttl_ms?}`）先单次消费 state（未知/已用 401 `external_oidc.state_invalid`，过期 401 `external_oidc.state_expired`，不触发 IdP 请求；失败后需重新发起），随后在专用 `oidc_io` 单线程（线程预算行；在途上限 8，饱和 503 `external_oidc.busy`；复用环的 `oidc_http_timeout`/`oidc_ca_file`）以有界 `application/x-www-form-urlencoded` POST 到 `token_endpoint`（不跟随重定向、请求体默认 ≤16 KiB、响应 ≤64 KiB、总超时；`client_secret_basic` 以 `Basic base64(form(client_id):form(client_secret))`、`client_secret_post` 放表单、`none` 仅 PKCE），校验 token 响应（`token_type` 忽略大小写为 `Bearer`、非空 `access_token`（仅校验存在，不使用/不落盘/不回显）与非空 ≤16 KiB `id_token`），再用 issuer JWKS 验 ID Token：仅接受 `RS256`/`ES256`（HS256/none 一律拒绝）、`iss` 精确匹配、`sub` 合法、`aud` 含 `client_id`（多 aud 须 `azp=client_id`，`azp` 出现时须等于 `client_id`）、`nonce` 常量时间等于本次登录 nonce、`iat`/`exp` 必填（`exp > now`、`iat ≤ now+60s`、`exp > iat`）、可选 `nbf` 5s 宽容；`at_hash`/`c_hash` 不校验（ID Token 来自 token endpoint 且 access_token 不被使用）。成功后按既有 `(issuer, subject)` 绑定解析主体并签发普通用户令牌（未绑定 403、待物化 409、非人类主体 403、容量/持久失败同兑换），响应与 `/exchange` 同形并含 `issuer`/`subject`；失败映射：`code_invalid` 400、state/IdP 拒绝/claims/签名 401、`token_request_failed`/`token_response_invalid`/`id_token_malformed` 502、`jwks_unavailable`/`endpoints_unavailable`/`client_unconfigured`/`unavailable`/`busy` 503、台账满 429；验签 `key_unknown`/`signature_invalid` 触发环 `request_refresh()`。新增指标 `oly_auth_external_login_{started,succeeded,rejected}_total`；无 schema/迁移（保持 37）、无新增 DSN 或环境变量。多实例共享待完成台账、refresh_token/撤销、`at_hash`/`c_hash`、`private_key_jwt`/mTLS 仍待后续。

### Cell 后端、功能模块与接口

Cell N1 后端默认关闭；设置 `OLY_CELL_DSN` 后 `server_main` 在启动期打开 PostgreSQL CellService，并要求 `OLY_CELL_TENANT`、`OLY_CELL_OWNER_CELL`、`OLY_CELL_OWNER_EPOCH`、`OLY_CELL_SIGNING_GENERATION`（正整数）与固定的签发窗 `OLY_CELL_ISSUE_FROM_MS`/`OLY_CELL_ISSUE_UNTIL_MS`（非负 Unix 毫秒，跨度不超过 30 天），以及 `OLY_CELL_SIGNING_KEY`（64 位 hex）或 `OLY_CELL_SIGNING_KEY_FILE`。旧版的 `OLY_CELL_ISSUE_BEFORE_MS`/`OLY_CELL_ISSUE_WINDOW_MS` 滚动窗口已停止接受：它们的窗口上界会随重启时间漂移，使同 generation 的创建重放在重启后与已持久化的签发者行冲突。`OLY_CELL_KEY_REFERENCE` 必须与数据库中 `identity_issuers.key_reference` 一致。生产装配应预先发放分区 owner 与签发者窗口并保持 `OLY_CELL_BOOTSTRAP=0`；只有开发/受控引导可显式设置 `OLY_CELL_BOOTSTRAP=1`，让生成流时幂等补齐并校验这些权威行。HTTP 面为 `POST /v1/cell/streams`、`POST /v1/cell/streams/{stream}/messages|members`、`POST /v1/cell/streams/{stream}/model-tasks`、`POST /v1/cell/streams/{stream}/model-tasks/{command}/cancel`、`POST /v1/cell/streams/{stream}/commands/{command}/cancel`、`GET /v1/cell/streams/{stream}/history|authority`、`POST /v1/cell/receipts`；WS 用 `subscribe_cell`（tenant/stream/since）先补发再 `sync`，随后接收实时事件。创建流必须显式提供非 nil 的 stream 与 command；响应丢失后原样重试两者，否则会落到新的命令身份。

F1 世界/角色/权限面（迁移 0017）为 `POST /v1/cell/worlds`、`GET /v1/cell/worlds`、`GET /v1/cell/worlds/{world}`、`GET|POST /v1/cell/worlds/{world}/roles`、`GET|POST /v1/cell/worlds/{world}/grants`、`POST /v1/cell/worlds/{world}/grants/{grant}/revoke`、`GET|POST /v1/cell/worlds/{world}/owners`、`POST /v1/cell/worlds/{world}/owners/{principal}/remove`、`POST /v1/cell/worlds/{world}/lifecycle`。写操作要求 admin service-token scope，读操作要求 read scope。`GET /v1/cell/worlds`（read scope）在调用者租户内按 `world_id` 升序键集分页（`limit` 1..256 默认 64、`after_world` 非 nil ULID，可选 `lifecycle=active|frozen|archived` 与 `created_by=<non-nil ULID>` 服务端过滤并在分页前生效，非法/空值 400 `validation_failed`）返回调用者当前拥有 `perm_read_world` 的世界摘要（owner 隐式全权，非 owner 由未撤销未过期固定 revision 授权 OR 合并；不可读世界直接省略），响应 `{tenant,worlds:[{world,canon_schema,canon_digest,lifecycle,created_at_ms,created_by,version,permissions}],truncated}` 不含 canon/owners，`truncated` 由单行 lookahead 计算。`GET /v1/cell/worlds/{world}/roles` 按角色名字典序键集分页（`limit` 1..256 默认 64、`after_role` 合法角色名、可选 `name_prefix` 角色名字面前缀过滤、`truncated`）；`GET /v1/cell/worlds/{world}/grants` 按 `grant_id` 键集分页（`limit` 1..256 默认 64、`after_grant` 非 nil ULID、`state=active|expired|revoked|all` 默认 all、`principal` 非 nil ULID、`role` 合法角色名、`truncated`），默认含已撤销行且 `effective_permissions=0`，`state=active` 仅返回未撤销且未到期授权；两者非法/空值均 400 `validation_failed`。`GET /v1/cell/worlds/{world}/owners`（read scope）按 `principal_id` 升序键集分页（`limit` 1..256 默认 64、`after_principal` 非 nil ULID），响应 `{tenant,world,owners:[{principal,granted_by,created_at_ms}],truncated}`，非法/空值 400 `validation_failed`。`WorldId` 与控制流 `stream_id` 共用同一 16 字节 ULID，分区沿用 `partition_v1(tenant, world_id)`；世界命令复用 Cell 身份/摘要/回执/epoch/UnknownCommit 语义，世界元数据、版本化角色 revision、授权/委托、owner、生命周期、控制流事实与 ACL 镜像在同一事务维护。owner 隐式拥有全部已定义世界权限；非 owner 权限来自活跃未过期授权并固定引用角色 revision；委托受限深度与过期时间、撤销父授权级联后代、最后 owner 不可移除。写命令响应包含 `state/replayed/tenant/world/stream/version/evidence/receipt/effect`，同键同摘要重放返回原效果。

F2 场景/共处/在场面（迁移 0018）为 `POST|GET /v1/cell/worlds/{world}/scenes`、`GET /v1/cell/worlds/{world}/scenes/{scene}`、`POST .../scenes/{scene}/update|lifecycle`、`POST|GET .../scenes/{scene}/visitors`、`POST .../scenes/{scene}/visitors/{grant}/revoke`，以及数据面 `POST .../scenes/{scene}/enter|leave|heartbeat|messages`、`GET .../scenes/{scene}/participants|presence|messages`。场景与所属世界共置在同一分区，不建立独立 Cell 流：创建/更新/生命周期/访客能力经世界控制流命令与回执提交，进入/离开/心跳/消息走场景行，均先校验世界分区 `ACTIVE(epoch)`；心跳仅更新在场租约行并记录最近命令身份/摘要，支持同命令同摘要重放且不推进世界流头/不写事实，过期按数据库时间与过期索引判定。进入需要世界 `perm_enter_scene` 或该场景有效访客能力（`view/enter/speak` 位），访客隔离在单个场景。场景消息在场景行锁下分配每场景递增 `seq`，同键同摘要重放返回原消息、异摘要冲突；`GET /v1/cell/worlds/{world}/scenes` 支持有界键集分页 `limit` 1..1024（缺省 64）、`after_scene` 非 nil ULID、`lifecycle` 过滤与字面前缀 `title_prefix`（percent-encoded UTF-8 可含中文，≤200 字节），响应 `{world,scenes,truncated}`；读面有界：`GET .../participants` 与 `GET .../presence` 按 `principal_id` 键集分页（`limit` 1..1024 默认 64、`after_principal` 非 nil ULID、`truncated`），`GET .../visitors` 按 `grant_id` 键集分页（`limit` 同、`after_grant` 非 nil ULID、`state=active|expired|revoked|all` 默认 all、`principal` 非 nil ULID、`truncated`，保留 `expires_at_ms`/`revoked_at_ms` 证据），消息页最多 256 条且 256 KiB。写 scope 沿用 read/admin/reply 门禁；领域、真实 PG/HTTP 与 `[world]` 回归证据见 [09](docs/09-continuous-development.md)。

F2+ 场景消息实时订阅在既有 `/v1/stream` WS 上新增 `subscribe_scene` / `unsubscribe_scene`（请求字段与 `subscribe_cell` 同形，另含 `tenant`/`world`/`scene` 与可选 `since_seq`）：read scope 先校验，再按与 REST 相同的授权函数按授权页补发 `since_seq` 之后的消息（每帧 `{op:"scene.message", stream, id, seq, sender, body_hex, created_at_ms}`），补发完成后发 `{op:"sync", stream, from_seq, to_seq}`，此后实时投递；每次投递重新授权，访客能力或世界授权被撤销/按数据库时间到期时，在下一条消息前以流内 `{op:"error", stream, code:"scene.permission_denied"}` 终结。单连接最多同时 64 个场景订阅（超出 `scene.subscription_limit`），同场景重订阅替换旧订阅；两场景单链扇出互不干扰。背压有界：每订阅缓冲（已读未交付 + 已交付未写出）合计不超过一页 REST 消息（256 条 / 256 KiB），越界或上一页在 500ms 内无任何帧写出时以 `{op:"resync", stream, to_seq, reason:"buffer_exceeded"|"slow_consumer"}` 终态收尾且不丢弃已入队帧，客户端据 `to_seq` 重新 `subscribe_scene` 即无损续传；`unsubscribe_scene` 与连接关闭立即释放订阅与扇出索引。

F3 记忆作用域与检索面（迁移 0019）为 `POST /v1/cell/worlds/{world}/memories`、`POST .../memories/{memory}/reviews`、`GET .../memories/{memory}?persona=&session=`、`GET .../memories/recall|explain?persona=&session=[&q=&subject=&predicate=&object=&kind=&session_scope=&include_ancestors=&valid_at_ms=&as_of_ms=&reference_time_ms=&recency_window_ms=&limit=&candidate_limit=]`。写使用 reply scope、读使用 read scope；`owner` 始终取自认证主体，`persona/session` 显式构成完整 `(tenant,world,owner,persona,session)` 隐私 scope。候选 revision 不可变，人工覆盖独立版本化并以候选/覆盖双期望值 CAS；`MemoryId` 与内容哈希和旧 32 字节指纹分离，旧指纹仅精确一对一绑定、冲突不改写。召回在评分前应用完整 scope、谱系 `replay_chain` 切点、active/logical-hide、有效时间 `[valid_from,valid_to)`、观测上界和 subject/predicate/object 硬过滤；词法/实体/谓词/时间投影按 scope 增量更新并带 watermark，`recall` 与 `explain` 读取同一索引版本并共享同一求值路径。F3 遗忘策略（迁移 0033）：`GET .../memories/governance?persona=&session=`（read）、`POST .../memories/governance/retention`（reply，`retention_ms` 0 或 100..315360000000，追加不可变策略修订）、`POST .../memories/{memory}/forget`（reply，不可逆终态，缺失/冲突 404/409）与 `GET .../memories/{memory}/forget?...`（read 证据）；`GET .../memories/{memory}` 返回有效 `retention_state`（`retained/expired/forgotten`），`retention_ms` 到期按数据库时间让记忆退出 `recall`/`explain` 与重建投影（新策略可恢复可见），`forget` 超控策略且拒绝后续写入/恢复/合并并清除派生投影副本，权威行不删改可作为审计读取；`recall`/`explain` 统计含 `rejected_retention`。记忆列表读面 `GET /v1/cell/worlds/{world}/memories[?persona=&session=&kind=&state=&retention=&limit=&after_memory=&after_persona=&after_session=]`（read scope）默认按 `(persona_id,session_id,memory_id)` 升序 keyset 分页（`limit` 1..64 默认 32）；`persona`/`session` 均为可选精确过滤——都给定时退化为精确 scope 列表并可只用 `after_memory` 游标（`after_memory` 非 nil ULID），省略任一时在同一 `owner` 内跨该维度合并枚举，跨 scope 游标须同时提供非 nil 的 `after_persona`、`after_session` 与 `after_memory`。默认只返回 active+retained 的当前可召回集合，`kind=fact|summary|episode`、`state=active|deleted|merged|all`、`retention=retained|expired|forgotten|all` 正交过滤用于审阅/审计，响应 `{tenant,world,owner,persona,session,state:"ok",memories:[{persona,session,memory,kind,candidate_revision,overlay_revision,effective_state,retention_state,content,effective_importance,reviewed,observed_at_ms,source_seq,inducer_version}],count,truncated}`（`content` 为覆盖后的有效值，无过滤维度时顶层 `persona`/`session` 为 `null`，每个 item 自带所属 `persona`/`session`；`owner` 恒为认证调用者，**永不跨 owner 泄露**，`recall`/`explain` 默认按精确 scope 召回，可用 `session_scope=lineage`（或兼容参数 `include_ancestors=1|true`，需配置 `OLY_TIMELINE_DSN`）按谱系切点召回祖先，或显式 `session_scope=persona` 在同一 `(tenant,world,owner,persona)` 内跨全部 session 召回（上限 64 会话，超限 400 `memory.visibility_limit_exceeded`，与 `include_ancestors` 互斥））。`recall`/`explain` 另支持 `kind=fact|summary|episode` 硬过滤，命中带 `kind`，`explain.stats` 带 `rejected_kind`；`q`/`subject`/`object` 支持 `%HH` percent-encoded UTF-8（中文可用，空格用 `%20`，`q` 解码后 ≤4096 字节、不受旧 128 字节截断影响），显式空值（`q=`/`kind=`/`include_ancestors=` 等）与非法参数均 400 `validation_failed`。`OLY_MEMORY_DSN` 为显式 opt-in；配置后 `server_main` 打开迁移 0019 的 PostgreSQL 记忆存储，未配置时记忆端点 fail closed 为 `memory.unavailable`。

F4 预算会计与治理面（迁移 0020）为 `POST|GET /v1/cell/budget/periods`、`GET /v1/cell/budget/periods/{unit}/{period}`、`POST .../begin-close|close|grants|downgrade|allocations|reserve`、`POST .../nodes/{node}/reclaim`、`POST .../reservations/{reservation}/settle|release`、`GET .../nodes|entries|usage`、`GET|POST /v1/cell/budget/roles|role-grants|owners`、`POST .../role-grants/{grant}/revoke`、`POST .../owners/{principal}/remove`、`GET /v1/cell/budget/permissions`。账期只允许 `open → closing → closed`：`closing` 停新授信/分配/预留但允许结算/释放，`close` 要求零在途预留并按策略把根节点未用余额结转到已存在的下一账期。预算树为 `tenant → {world, principal, partition}` 与 `world → {principal, partition}`，恒有 `limit = allocated_out + consumed + reserved + available`，分配/回收/根降级只移动未使用额度（回收上限为节点可用余额 `limit - allocated_out - consumed - reserved`）；消费走 `reserve → settle(actual ≤ reserved) | release` 一次结清，同命令同摘要重放不重复效果（返回当前 head + 原不可变分录并 `replayed=true`），异摘要 409。每次 head 变化写不可变 `budget_entries`，`GET .../usage` 返回按种类的分录汇总与 `reconciled`；租户预算 owner/版本化角色/授权委托（深度 ≤8、撤父级联后代、最后 owner 保护、撤权/到期即时失权）在提交事务内按 DB 时间校验。治理写用 admin scope、预留/结算/释放用 reply、读用 read；`OLY_BUDGET_DSN` 为显式 opt-in，未配置时预算端点 fail closed 为 `budget.unavailable`。治理列表 `GET .../roles|role-grants|owners` 均在 read scope 下提供有界键集分页与 `truncated`：角色列表按 `(role_name, revision)` 翻页且游标须成对提供 `after_role` 与 `after_revision`（正整数，缺任一项或空 `limit=` 均 400 `validation_failed`），授权列表支持非 nil `principal` 过滤与 `after_grant`、owner 列表支持 `after_principal`；`limit`/游标范围与过滤合法性在领域层、`CellService` 与 PostgreSQL store 三层一致校验。

F4 边界增量（迁移 0022）为预算树增加显式跨子树托管划拨与审计读面：`POST /v1/cell/budget/periods/{unit}/{period}/transfers`（admin scope，要求 `allocate` 权限与账期 open）把未用额度从 `source_node` 移到 `target_node`，两端必须是非根且互不为祖先/后代的不相交子树；源/目标 `limit` 反向移动，父节点不同时双方父行 `allocated_out` 同额移动（同父净零不写父分录），`consumed`/`reserved` 永不移动；命令内写 `transfer_out`/`transfer_in` 不可变分录（至多四条），同命令同摘要重放原证据、异摘要 409。`GET .../reservations`（read scope）按键集列在途/终态预留，支持 `state`/`node`/`limit`(1..256)/`after_reservation`；`GET .../report`（read scope）返回账期 head 合计、按种类分录汇总与 `reconciled`（要求总账合计和每个节点的增量/最新快照都等于当前 head，反向篡改两个节点仍会报告未对账）。schema 0022 只扩宽分录 kind 约束并新增预留审计索引；预算存储门禁与运行角色脚本要求迁移 22。验收数字见 [09](docs/09-continuous-development.md)。

跨 owner 只读共享（迁移 0038）：`POST /v1/cell/worlds/{world}/memory-shares`（reply scope，body `grantee`/`persona`/可选 `session`/`permissions`（1=read、2=recall、3=两者，不可转授）/可选 `expires_at_ms`/`command`）、`GET .../memory-shares[?direction=&state=&limit=&after_grant=&counterparty=]`、`GET .../memory-shares/{grant}` 与 `POST .../memory-shares/{grant}/revoke`（`grantor` 恒为认证主体）。被授权主体在 `GET .../memories/{memory}`、`GET .../memories` 与 `GET .../memories/recall|explain` 上额外传 query `owner=<目标 owner>&share=<grant_id>`（`persona`/`session` 只能在该授权边界内收窄，不可跨 owner 写）；权限位不足/过期/撤销返回 403 `memory.permission_denied`，重放返回 200 `replayed=true`。

向量/语义与混合召回（迁移 0039）：外部 OpenAI 兼容向量端点由 `oly-server` 环境 `OLY_MEMORY_EMBEDDING_URL` + `OLY_MEMORY_EMBEDDING_MODEL` + `OLY_MEMORY_EMBEDDING_DIMENSIONS`（8..4096）显式配置（缺任一或非法退出 2；可选 `OLY_MEMORY_EMBEDDING_MODEL_VERSION` 默认 `v1`、`OLY_MEMORY_EMBEDDING_API_KEY`、`OLY_MEMORY_EMBEDDING_BATCH`、`OLY_MEMORY_EMBEDDING_INTERVAL_MS` 默认 1000、`OLY_MEMORY_EMBEDDING_TIMEOUT_MS`、`OLY_MEMORY_EMBEDDING_CA_FILE`、`OLY_MEMORY_EMBEDDING_POOL_SIZE` 默认 2）。配置后后台 `MemoryEmbeddingWorker` 在事务外编码 active 未遗忘记忆并以 float32 字节写入不可变账本 `memory_embedding_records`（遗忘记忆永不编码入账，派生重建不调模型）；查询向量在打开 DB 事务前经同一 provider 计算。`GET .../memories/recall|explain` 新增 `mode=lexical|hybrid|vector`（默认 `lexical` 行为不变）与 `vector_consistency=best_effort|strict`（默认 `best_effort`），以及 `rrf_k`（1..10000 默认 60）、`vector_candidate_limit`（1..1024 默认 256）、`lexical_weight_q16`（0..65536 默认 32768）；`hybrid`/`vector` 融合词法与余弦相似度做整数 RRF 与可分解重排，命中 `score` 含 `vector_q16`/`rrf_q16` 等明细、`stats` 含 `vector_coverage_q16`/`vector_uncovered_docs`。`strict` 在覆盖未达 100% 时返回 503 `memory.vector_index_stale`，未配置 provider 时 `vector`/`hybrid` 返回 503 `memory.embedding_unavailable`；模型 HTTP 5xx/超时与坏响应分别映射 503 `memory.embedding_unavailable`/`memory.embedding_invalid_response`。

RMContext 钉住上下文账本（迁移 0040）：`POST /v1/cell/worlds/{world}/memory-contexts`（reply scope，body `session`、`persona`、`q`、`limit` 1..64、`turn_seq`、`ttl_ms`（100..2592000000 默认 60000）、`mode`、`vector_consistency`、`session_scope`、`origin`、`policy_label`；跨 owner 可带 query `owner`+`share`）原子物化/复用不可变召回快照（首次 201，绑定键 `(session,turn_seq,policy_digest)` 重放 200 `replayed=true`）；`GET .../memory-contexts/{context_id}` 与 `GET .../memory-contexts?session=&turn_seq=&policy_digest=`（read scope）按钉住顺序返回存活条目（钉住 `content` 不受后续 `Edit` 影响）与 `redacted_count`：当前被遗忘、保留过期或已删除的条目被实时抑制；跨 owner 条目原 `share` 一旦撤销/到期整个回放 403 `memory.permission_denied`；非原 `requester` 读取 403；到期后读取 410 `memory.context_expired`，过期账本由 `gc_expired_memory_contexts` 物理回收（触发器禁止未到期删除与任何 UPDATE/TRUNCATE）。

F5 持久时间线/谱系面（迁移 0021）为 `POST /v1/cell/worlds/{world}/timeline/sessions`、`GET .../timeline/sessions[/{session}|/{session}/chain]`、`POST .../sessions/{session}/advance|forks|sandbox|rollback|discard`、`POST|GET .../timeline/cutpoints`、`GET .../cutpoints/{cut}`、`POST .../cutpoints/{cut}/pins`、`POST .../cutpoints/{cut}/pins/{pin}/release`。谱系按 `(tenant, world, session)` 持久化：fork 只能引用父已提交前缀，深度 ≤8，`advance` 严格前进；`sandbox` 为草稿分支，`discard` 递归封存分支与全部后代（行永不删除、封存后不可再写/再分叉/复活），根不可丢弃；`rollback(source,to_seq)` 从更早切点追加新分支、不改写原线。切点固化已提交前缀且不可变（`digest` 由完整元组确定性派生），保留 pin 为追加式证据且一次性 release。记忆 `GET .../memories/recall|explain` 支持 `session_scope=lineage`（等价 `include_ancestors=1`）：服务端从持久谱系重建 `lineage::Lineage` 后交给 F3 同源召回，切点前祖先共享可见，切点后父新增、兄弟/旁支与跨 owner/persona 零泄露；未启用或未配置时间线存储时保持精确 session 隔离（后者 fail closed 为 `timeline.lineage_unavailable`）。治理写用 admin scope、分支推进/reply、读用 read；`OLY_TIMELINE_DSN` 为显式 opt-in。

F5+ 持久导演控制面（迁移 0023）为 `GET /v1/cell/worlds/{world}/timeline/sessions/{session}/director`、`GET .../director/injections|recalls`（read scope，query `limit` 1..256、`after_seq` 正整数）与 `POST .../director/pause|resume|step|rate|inject|recall`（admin scope，事务内校验世界权限）。导演状态按 `(tenant, world, session)` 绑定既有时间线会话：模式 `running`/`paused_autonomy`/`paused_full`，仅暂停态可 `step`（`n` 1..16），`paused_autonomy` 可单向上调为 `paused_full`、`resume` 回 `running`，倍率为 Q16.16 定点 `0.25..16`（默认 1.0）；新会话默认 `paused_autonomy`，只有授权管理员显式 `resume` 才会被自治执行器消费，注入、调速与读取均不会隐式启用模型任务；既有持久 running 状态保持不变。未初始化会话返回规范默认视图且不物化行，封存会话拒绝全部导演写入但可审计读取与重放。注入按每会话 `injection_seq` 追加、正文 UTF-8 ≤16 KiB 且无控制字符（`kind` 为 `narration`/`ambient`）；召回按 `(scope, session, target_seq)` 唯一标记已提交前缀位置（`target_seq ≤ committed_seq`，重复 `director.already_recalled`，`reason` 可空 printable ASCII ≤256），二者不可变、不删事实、不改水位。写命令要求世界 `perm_director`（bit14），读要求 `perm_read_world`，世界冻结/归档拒写可读；命令复用 `CommandKey`/规范摘要/幂等回执/`UnknownCommit`（`director_commit_unknown`），`director_control_resource` 按 `(tenant, world)` 域分离派生且不写 Cell 流；`OLY_DIRECTOR_DSN`（及 `OLY_DIRECTOR_POOL_SIZE` 1..16，默认 4）为显式 opt-in，未配置时 fail closed 为 `director.unavailable`。

F4++ 订阅/权益装配（迁移 0024）为 `POST|GET /v1/cell/entitlement/subscriptions`、`GET .../subscriptions/{subscription}`、`POST .../subscriptions/{subscription}/upgrade|downgrade|cancel`、`GET .../subscriptions/{subscription}/translations`、`GET /v1/cell/entitlement/translations?status=&limit=&after_translation=` 与 `POST /v1/cell/entitlement/translations/apply`（admin scope，body 可选 `limit` 1..32、`retry_blocked`）。订阅按 `(tenant, unit, subscriber)` 唯一，`subscribe` 创建 active rev1 或对同一 `subscription_id` 重新激活已取消订阅，`upgrade`/`downgrade` 仅 active 且额度严格增/减（≥1），`cancel` 为终态；每次变更在同一事务写订阅头、一条 pending 不可变翻译（grant 差额 / downgrade 差额或取消全额）与幂等回执，同命令同摘要重放返回当前头 + 原翻译（`replayed=true`），异摘要/动作/操作者 409。`apply` 不是 `CommandKey` 命令：每个订阅只取最早未应用的一条翻译（按 `translation_id` 升序，`retry_blocked` 可重置 blocked），服务层以确定性预算命令（时间戳沿用原命令、principal 为记录的操作者、`source_ref=entitlement:<subscription>:<revision>`）调用既有 `budget.grant`/`budget.downgrade` 并记录 `budget_entry_id` 与 `applied_revision`；确定拒绝把翻译记为 `blocked`+机器错误码，预算 COMMIT 不确定保持 pending 并报告 `unknown`，重试以同一预算命令幂等重放不重复入账。权限复用租户预算治理（读需预算 `read`，订阅写与 apply 需预算 `manage_periods`，owner 隐式），撤销操作者权限会使翻译 `blocked` 为 `budget.permission_denied`，恢复后 `retry_blocked` 可入账。命令响应 `{state,replayed,tenant,effect:{subscription,translation}}`（201/重放 200），apply 响应 `{tenant,state:"reconciled",applied,blocked,unknown,truncated,items}`；`OLY_ENTITLEMENT_DSN`（及 `OLY_ENTITLEMENT_POOL_SIZE` 1..16，默认 4）为显式 opt-in，且需同时配置 `OLY_BUDGET_DSN`，否则 fail closed 为 `entitlement.unavailable`。

F4+++ 订阅角色授予自动翻译（迁移 0025）在订阅头增加可选世界角色绑定（`role:{world,role_name}`，两字段同时给出）：首次 `subscribe` 携带绑定产生 `grant_role` 翻译，`upgrade`/`downgrade` 绑定不变则不追加，`cancel` 追加引用原 grant 的 `revoke_role`，取消后重新激活携带新绑定产生新的 `grant_role`。角色翻译 ID 与 `world::GrantId` 由域分离确定性派生，使同一意图的重放/重试收敛到同一世界授权。`GET .../subscriptions/{subscription}/role-translations` 与 `GET /v1/cell/entitlement/role-translations?status=&limit=&after_role_translation=` 提供键集分页读面（read scope）；`POST .../translations/apply` 在同一调用中先对账预算账本、再对账角色账本，响应新增 `role_items`（`kind=role`、`role_translation`、`action`、`world`、`role_name`、`grant_id`、`status`、`error_code`）。角色翻译确定拒绝记 `blocked`+机器错误码，COMMIT 不确定保持 pending 报 `unknown`，`grant_exists`/`grant_already_revoked` 幂等收敛为 applied；应用角色命令的 actor 是订阅原操作者，以委托方式签发 grant 要求该角色 `max_delegation_depth>=1`。复用 `OLY_ENTITLEMENT_DSN`，无新增 DSN；schema 0025 只新增（订阅加 2 列 + 1 表/2 触发器），权益体系共 4 表/8 触发器。

F5++ 导演运行时推进账本（迁移 0026）在导演控制面之上增加不可变 turn 意图账本：`POST .../director/tick`（admin scope，body `ticks` 1..16 与 `command`）把当前导演状态折叠成一条推进意图——running 模式按 Q16.16 倍率 `rate` 计算自治推进量（`turns`），余数 `accumulator` 在 [0,65536) 精确携带，单 tick 硬上限 16（超限饱和）；paused 模式 `turns=0` 且保持余数（手动 `step` 是独立命令，不混入自治账本）。turn 还记录决策时的注入/召回可见水位（`injection_watermark`/`recall_watermark`，仅证据快照、不代表消费）与模式/倍率快照；**turn 不修改时间线 committed_seq、不删事实、不消费注入/召回**，供后续运行时执行器消费。读面 `GET .../director/turn`（最新 turn，空时 `director.turn_not_found`）与 `GET .../director/turns?limit=&after_seq=`（read scope 键集分页）暴露证据字段。tick 复用 `CommandKey`/规范摘要/幂等回执（同命令同摘要 200 重放原 turn、异摘要 409、COMMIT 不确定 503 `director.commit_unknown`），写需世界 `perm_director`、读需 `perm_read_world`，冻结/归档拒写可读；复用 `OLY_DIRECTOR_DSN` 无新增 DSN，schema 0026 只新增（2 表/5 触发器）。

F5+++ 导演消费游标（迁移 0027）在 F5+/F5++ 之上为每个 `(tenant, world, session)` 增加运行时消费水位与按注入召回：`GET .../director/cursor` 读当前水位（未初始化返回规范默认 `turn_seq=0`/`injection_seq=0`/`revision=0` 且不物化行），`GET .../director/pending?limit=&after_turn_seq=&after_injection_seq=` 在同一快照返回水位之后未消费的 turn 与未召回注入（`limit` 1..256，各自 `*_truncated`；锚点不得低于游标），`POST .../director/ack`（admin，body `{command, turn_seq?, injection_seq?}`，至少一个水位且只前进/不越过账本，同命令同摘要 200 重放原回执、异摘要 409，201 新建，`state=acked`）与 `POST .../director/injections/{injection_seq}/recall`（admin，body `{command, reason?}`，召回立即从 pending 隐藏且不可重复，201/200，`state=recalled`）。写需世界 `perm_director`、读需 `perm_read_world`；封存会话拒新写仍可重放旧回执，冻结/归档拒写可读；schema `0027_director_consumption`（3 表/7 触发器）只新增，`OLY_DIRECTOR_DSN` 门禁要求迁移 27。

F5++++ 导演注入转记忆（迁移 0028）把每条已提交注入接入 F3 记忆作用域与检索：注入提交事务内同事务追加一条 pending `director_memory_translations`（`(tenant, world, session, injection_seq)` 唯一、`(tenant, memory_id)` 唯一），确定性派生 `translation_id`、`memory_id` 与保留原命令 ULID 时间戳前缀的 `memory_command`；`POST /v1/cell/director/memory-translations/apply`（admin scope，body 可选 `limit` 1..32、`retry_blocked` bool）按 `translation_id` 升序取 active 世界且 actor 持 `perm_director` 的待处理翻译，经既有 F3 `memory.revision.put` 权威把注入正文物化为注入主体的 episode 候选 revision（`owner=persona=注入操作者`、`session=注入所在会话`、`source_seq=注入 seq`、`inducer_version=director.inject.v1`）：成功记 applied（终态）、`memory.commit_unknown` 保持 pending 报 `unknown`、确定拒绝折叠为有界机器错误码记 blocked（可 `retry_blocked` 重置重试），重复 apply 不重写记忆。`GET /v1/cell/worlds/{world}/timeline/sessions/{session}/director/memory-translations?status=&limit=&after_translation=`（read scope + `perm_read_world`）提供状态过滤与键集分页证据。导演账本不直接写记忆表、不改写注入/时间线水位/事实；复用 `OLY_DIRECTOR_DSN` 与既有 `OLY_MEMORY_DSN`（两者均需装配，未配置记忆存储时 apply 返回 `memory.unavailable`），schema 0028 只新增（1 表/2 触发器，门禁 28/10 表）。该对账可由 `app::DirectorMemoryReconcileWorker` 在 `oly-server` 内按显式 `OLY_DIRECTOR_MEMORY_RECONCILE_ACTOR` 周期自动执行（需 `OLY_DIRECTOR_DSN` 与 `OLY_MEMORY_DSN`；可选 `OLY_DIRECTOR_MEMORY_RECONCILE_LIMIT` 默认 8/1..32、`OLY_DIRECTOR_MEMORY_RECONCILE_INTERVAL_MS` 默认 1000/1..3600000、`OLY_DIRECTOR_MEMORY_RECONCILE_RETRY_BLOCKED` 默认 0；blocked/unknown 不使就绪失败、下轮以同一确定性记忆命令收敛；就绪组件 `director_memory_reconcile_worker`、指标 `oly_director_memory_reconcile_worker_*`，见 07 §8.1.39）。

F5+++++ 世界级批量导演控制（迁移 0029）新增有界原子批量命令：`POST /v1/cell/worlds/{world}/timeline/director/batches`（admin scope，body `{command, action: "pause"|"resume"|"step", sessions: [ULID...], mode?: "autonomy"|"full", n?: 1..16}`）在一个事务内对同一世界显式列出的 1..32 个唯一会话执行 pause/resume/step；会话集合按 16 字节 ID 升序规范化后计入规范摘要（请求顺序不影响摘要与锁序），逐会话生成确定性 `command_id`，成功逐会话写完整结果状态快照并返回 `state:"batched"` 与 `effect:{batch, items}`。批次回执不可变且同命令同摘要重放返回原快照（200，不重复迁移），同命令异请求 409；任一目标不存在/封存/状态转换非法/计数溢出使整批回滚。`GET .../timeline/director/batches?limit=&after_batch=`（read scope + `perm_read_world`，按 `batch_id` 键集分页）与 `GET .../timeline/director/batches/{batch}` 返回批次与逐会话快照审计；冻结/归档世界拒写可读。schema 0029 只新增（2 表/6 触发器：批次/条目不可变、动作-结果一致、两表延迟完整性恰 N 条、删改与截断拒绝；门禁 29/12 表），复用 `OLY_DIRECTOR_DSN` 无新增 DSN。


F5++++++ 导演自治执行闭环（迁移 0036）在 F5+/F5++/F5+++ 之上提供真正消费 turn 驱动纯文本模型的运行时执行器 `app::AutonomyWorker` 与持久检查点 `director_autonomy_runs`（每 `(tenant, world, session)` 一行、revision 乐观 CAS、`step_state` 为 `none`/`submitted`/`failed`、记录 `step_attempts` 与预留 `step_command`；DELETE/TRUNCATE 由触发器拒绝）。闭环流程：对 `running` 会话（paused 一律不 tick 也不执行已授予 turn，恢复后继续）发确定性 `director.tick` → 认领最早 pending turn 并先 CAS 落盘步骤命令 → 经既有 `submit_text_task` 提交纯文本模型任务（由 `oly-task-worker`/`TaskStorageWorker` 调模型并提交 `model.text.completed` 事实）→ 用 `lookup_text_task_receipt` 按原命令核对回执 → 若步骤已提交，先以确定性身份把模型输出回写为同作用域 F3 episode 记忆 → 将时间线 `committed_seq` 推进到回执流头 → 下一步 prompt（携带最近至多 4 条前序模型输出、窗口内未召回注入与同作用域 F3 记忆召回块）或完成 turn 后 `director.ack` 推进游标并把检查点归 idle。每一步只消费已有权威，不隐式创建 Cell 流：会话绑定的 Cell 流是 `StreamId` 16 字节等于 `session` 16 字节的既有流，缺流、流 ACL/生命周期不满足或流分区不匹配 `text_task_partition` 的会话按跳过处理且不拖低服务就绪。终态未提交任务按 `max_step_attempts`（默认 3）换新鲜命令有限重试；达到上限后进入 `failed` 驻留而**不 ack 游标、不推进步/消费注入**，由显式恢复重置后重跑。HTTP 提供 `GET /v1/cell/worlds/{world}/timeline/sessions/{session}/director/autonomy`（read scope + `perm_read_world`，未初始化返回 revision 0 且不物化行）与 `POST .../director/autonomy/retry`（admin scope + `perm_director`，body `{"expected_revision":N}`，把 `failed` 步骤 CAS 重置回 `none`/`step_attempts=0` 而不动游标/时间线，200 返回最新 `autonomy`；CAS 冲突/非失败步/封存会话均 409）。

`oly-server` 在显式设置 `OLY_AUTONOMY_ACTOR`（非 nil 主体 ULID）与 `OLY_AUTONOMY_WORLD`（非 nil 世界 ULID）时装配单后台自治线程；要求已配置 `OLY_CELL_DSN`、`OLY_DIRECTOR_DSN`、`OLY_TIMELINE_DSN` 且已启用文本任务受理组（`OLY_TEXT_TASK_PROVIDER`/`MODEL`/`CONFIG_VERSION`）。可选 `OLY_AUTONOMY_INTERVAL_MS`（默认 5000，1..3600000）、`OLY_AUTONOMY_TICKS`（默认 4，1..16）、`OLY_AUTONOMY_SESSIONS`（默认 8，1..64）、`OLY_AUTONOMY_PENDING_LIMIT`（默认 64，1..256）、`OLY_AUTONOMY_MAX_OUTPUT_BYTES`（默认 2048，1..65536，受服务端上限约束）、`OLY_AUTONOMY_MAX_STEP_ATTEMPTS`（默认 3，1..8）、`OLY_AUTONOMY_RECALL_LIMIT`（默认 4，0..8，0 关闭记忆上下文）、`OLY_AUTONOMY_MEMORY_WRITEBACK`（0/1，默认 1，关闭则不回写步骤输出）、`OLY_AUTONOMY_MEMORY_VISIBILITY`（`exact_session` 默认 / `lineage_chain` / `persona_sessions`）、`OLY_AUTONOMY_RECALL_MODE`（`lexical` 默认 / `hybrid` / `vector`）、`OLY_AUTONOMY_RECALL_VECTOR_CONSISTENCY`（`best_effort` 默认 / `strict`）与 `OLY_AUTONOMY_MEMORY_CONTEXT`（`ephemeral` 默认 / `pinned_turn`，可配 `OLY_AUTONOMY_MEMORY_CONTEXT_TTL_MS` 默认 900000）。新增策略枚举非法时启动前退出 2；默认组合保持原 prompt 逐字节兼容。`strict` 向量模式遇 `memory.vector_index_stale` 或向量端点不可用时不提交该步模型任务（不计模型重试、不烧预算，下轮重试）；`best_effort` 保持降级继续。`pinned_turn` 用 schema 0040 不可变上下文账本按 `(session, turn_seq, policy_digest)` 跨步骤、跨实例复用同一钉住召回结果，读取时实时执行遗忘/过期/删除抑制与跨 owner 撤权 403 超控。每次提交新步骤前经 `CellService::recall_memory` 以 `(tenant, world, owner=actor, persona=actor, session)` 召回至多 `memory_recall_limit` 条记忆，作为 `[memory]` 块置于 prompt 最前（≤8 条、64 KiB 上限内按条目边界截断，保持 UTF-8 完整）；`memory.unavailable`（未配置记忆存储）静默忽略，其他召回错误计数 `recall_failures` 且步骤继续、不消耗模型重试、不置降级。步骤回执 `committed` 后、`advance_timeline`/ack 之前，把模型输出经既有 `CellService::put_memory_revision` 写入 `(tenant, world, owner=actor, persona=actor, session)` 的 episode 记忆（`confidence=1.0`、`importance=0.5`、`source_seq=turn_seq`、`inducer_version=director.autonomy.step.v1`、`expected_revision=0`），`MemoryId`/`CommandId` 由 `(tenant, world, session, actor, turn_seq, step_index)` 域分离确定性派生，同步骤重跑以同身份幂等重放不重复写；`memory.unavailable` 静默跳过，确定性拒绝（非法内容/空输出等）计 `memory_write_rejections` 且继续推进不阻塞，暂时性错误或 COMMIT 未知计 `memory_write_failures` 并保持步骤 `submitted` 待下轮重试。任一 `OLY_AUTONOMY_*` 设置却缺 `OLY_CELL_DSN`、缺依赖存储 DSN、缺文本任务组或值越界均在启动前退出 2，不会静默忽略。启用后 `/v1/health/ready` 含 `autonomy_worker` 探针，`/v1/metrics` 导出 `oly_autonomy_worker_*` 计数（含 `oly_autonomy_worker_steps_with_memory_total`、`oly_autonomy_worker_recall_failures_total`、`oly_autonomy_worker_steps_remembered_total`、`oly_autonomy_worker_memory_write_failures_total`、`oly_autonomy_worker_memory_write_rejections_total`）、降级 gauge 与 `oly_autonomy_worker_tick_duration_seconds` 直方图；停机在 `Server::stop` 前先 join worker。复用既有 DSN（不新增 DSN）；`PostgresDirectorStore::open` 门禁要求迁移 37（导演 13 表），运行角色脚本要求迁移 40（含 `director_autonomy_runs` SELECT/INSERT/UPDATE 与后续记忆新表最小权限）。验收数字见 [09](docs/09-continuous-development.md)。

F4+ 预留到期收束（迁移 0030）为 F4 预留增加显式 TTL 租约与有界到期收束：`reserve` 请求可选 `expiry_policy`（默认 `manual`；`lease` 必须带未来 `expires_at_ms`），预留响应显示 `expiry_policy`。`manual` 保持原语义——`expires_at_ms` 仅信息字段、永不自动释放；仅 `lease` 在数据库时间达到截止点后可由 `POST /v1/cell/budget/periods/{unit}/{period}/reservations/{reservation}/expire`（admin scope，body `{command}`，201/200，`state:"expired"`，`effect:{reservation,node,entry}`）终结为 `expired`，在同一节点行释放 `reserved` 并写不可变 `expire` 分录与幂等回执（重放返回原件 `replayed=true`，异摘要 409；`reservation_not_expirable`/`reservation_not_due`/`reservation_conflict` 409，COMMIT 未知保留 `budget.commit_unknown`）。`GET /v1/cell/budget/due-reservations?unit=&limit=`（read scope，`limit` 1..256）以数据库时间按 `(expires_at_ms, reservation_id)` 有界扫描到期租约。`app::BudgetExpiryWorker` 逐条经 CellService 签发 `budget.expire` 命令并有界收束到期租约（冲突/不存在/不再到期 skipped，未知 COMMIT 计 unknown 不伪造失败）；`oly-server` 在显式设置 `OLY_BUDGET_EXPIRY_ACTOR` 与 `OLY_BUDGET_EXPIRY_UNIT` 时装配该后台线程（要求 `OLY_BUDGET_DSN`；可选 `OLY_BUDGET_EXPIRY_LIMIT` 默认 32、`OLY_BUDGET_EXPIRY_INTERVAL_MS` 默认 1000），否则保持关闭。schema 0030 无新表（扩 `budget_reservations` 列/状态约束、`budget_entries.kind` 加 `expire`、新增部分 due 索引、替换守卫触发器），预算存储门禁与运行角色/逻辑恢复脚本要求迁移 30。验收数字见 [09](docs/09-continuous-development.md)。

F4++ 权益后台自动对账调度不新增 schema 或 HTTP 路由：`app::EntitlementReconcileWorker` 固定线程按周期调用既有 `CellService::apply_entitlement_translations`，在同一批次分别推进预算翻译（确定性预算命令 → `budget.grant`/`budget.downgrade`）与角色翻译（确定性世界 grant ID → `world.grant.issue`/`revoke`），报告 `budget_items`/`role_items`/`applied`/`blocked`/`unknown`/`truncated`，准备或授权失败返回 `failed=true` 与机器 `error_code`。默认 `retry_blocked=false` 只处理 pending；显式开启才把 blocked 重置重试；预算/世界 COMMIT 未知保持 pending 由下一周期以同一确定性意图收敛。`oly-server` 仅在显式设置 `OLY_ENTITLEMENT_RECONCILE_ACTOR` 时装配（需 `OLY_ENTITLEMENT_DSN` 与 `OLY_BUDGET_DSN` 及合法 `OLY_CELL_TENANT`；可选 `OLY_ENTITLEMENT_RECONCILE_LIMIT` 默认 8/1..32、`OLY_ENTITLEMENT_RECONCILE_INTERVAL_MS` 默认 1000/1..3600000、`OLY_ENTITLEMENT_RECONCILE_RETRY_BLOCKED` 默认 0），未配置时保持关闭；线程预算表登记 `entitlement_worker`。
F2++ 场景消息治理（迁移 0031）为场景消息增加不删改事实的授权隐藏与保留期限：`POST /v1/cell/worlds/{world}/scenes/{scene}/messages/{seq}/moderation`（admin scope，body `{command, action: "hide"|"restore", reason?}`，201/200，`state:"moderated"`）追加不可变审核事件（每 `(scene, seq, revision)` 唯一、`(scene, command_id)` 唯一，同命令同摘要重放原事件、异摘要 409、与当前状态相同的重复动作 409 `scene.moderation_conflict`）；`POST .../scenes/{scene}/retention`（admin scope，body `{command, retention_ms}`，0 关闭或 100..315360000000 毫秒，201/200，`state:"retention_set"`）追加不可变保留策略修订，`GET .../scenes/{scene}/governance`（read scope）读取当前策略（未配置返回 revision 0 且不物化行）。消息有效状态读时按最新审核与最新保留策略/数据库时间计算为 `visible`/`hidden`/`expired`（审核隐藏优先于过期）；普通 `GET .../messages` 只返回可见消息，`include_hidden=1` 额外要求世界权限 `perm_moderate_scenes`（bit15）并在每条消息返回 `state`；`GET .../messages/{seq}/moderation?limit=&after_revision=`（read scope）分页读取该消息审核历史。写要求世界 `perm_moderate_scenes`、active 世界分区与未冻结/归档场景；隐藏/过期消息行与审核证据永不删除或改写（schema 0031 两张表由触发器拒绝 UPDATE/DELETE/TRUNCATE）。验收数字见 [09](docs/09-continuous-development.md)。

F5+ 切点与保留 pin 到期（迁移 0032）为不可变切点与保留 pin 增加可选 `retention_ms` 窗口（0 永久或 100 ms..10 年）：`POST .../timeline/cutpoints` 与 `POST .../cutpoints/{cut}/pins` 接受可选 `retention_ms`，切点创建自动追加的首个 pin 共享切点窗口；切点读面返回 `retention_ms`、`expires_at_ms`（无到期为 null）、活跃 `pin_count`（仅未释放且未过期 pin）与派生 `state`（`active`/`pinned`/`expired`，存在活跃 pin 为 `pinned`，否则按数据库当前时间判断是否过期）。默认 `GET .../timeline/cutpoints` 隐藏 `expired` 切点，`include_expired=1` 返回全部用于审计；按 id 读取仍返回过期切点状态。过期切点不能通过新 pin 复活（`timeline.cutpoint_expired` 409），切点永不删除或改写。`POST .../timeline/cutpoints/reap`（admin scope，body `{command, limit? 1..256}`，201/200，`state:"reaped"`，`effect:{released_pins, expired_cutpoints}`）按 `(expires_at_ms, pin_id)` 有界释放已到期未释放 pin（写一次性 `released_at_ms`，pin 行保留），回收这些 pin 在派生部分索引中的条目并统计已过期切点；同命令同摘要重放原计数。保留窗口为 0（缺省）完全保持旧行为与旧摘要/回执兼容。验收数字见 [09](docs/09-continuous-development.md)。

R1 共享 libpq 管道（无 schema/路由变化）：新增 `src/pg`（`Oly::pg`），为 PostgreSQL 适配器集中提供 `PgResult`、`Params`、固定脱敏错误分类 `ErrorProfile`/`sanitized_error`、绝对查询期限 `Deadline`/`Sql`、事务辅助、行访问器与有界 `ConnectionPool`（保留 lazy 与 closeable 两套历史设置/回滚/关闭/错误语义）。`budget_pg`/`director_pg`/`entitlement_pg`/`memory_pg`/`timeline_pg` 复用全部管道，`cell_pg` 复用结果与参数并保留专属非阻塞握手/能力探测/槽池，`memory_pg` 保留原错误映射与无期限 execute 通路；全部既有错误码、脱敏文案、摘要与池行为按原测试零变更通过。验收数字见 [09](docs/09-continuous-development.md)。

### 连接池、查询预算与启动配置

Cell 存储预算与连接池：`PostgresStoreOptions.pool_size` 为 1..64（默认 1），`pool_acquire_timeout_ms` 为正数（默认 5000 ms），`client_query_timeout_ms` 为正数（默认 30000 ms）。打开时先连接并验证一个槽，其余槽懒连接；每笔事务独占一个槽，超时或协议异常后的坏连接回收。等槽采用独立预算，耗尽时在事务开始前报告 `cell.pool_exhausted`（写操作为 `NotCommitted`）。客户端 query 预算是每条查询（包括 COMMIT 与协议清理）的单调时钟绝对期限，不因响应字节到达续期，也不构成整笔事务预算；等槽和 connect 有各自预算。libpq 的 DNS/connect-start 仍可能同步阻塞，需要规避 DNS 阻塞时使用 conninfo `hostaddr`。

`server_main` 提供以下启动配置，Release 编译及 24 项实际启动边界检查通过。这些变量在未设置 `OLY_CELL_DSN` 时也会导致启动拒绝。

| 环境变量 | 默认值 | 启动允许范围 | 含义 |
|---|---|---|---|
| `OLY_CELL_CLIENT_QUERY_TIMEOUT_MS` | 30000 | 1..3600000 | 每条查询客户端绝对预算（ms），含 COMMIT |
| `OLY_CELL_POOL_SIZE` | 1 | 1..64 | 固定事务连接槽上限 |
| `OLY_CELL_POOL_ACQUIRE_TIMEOUT_MS` | 5000 | 1..600000 | 等待连接槽的独立预算（ms） |
| `OLY_CELL_REQUIRE_ADMISSION_QUOTA` | 0 | 0 或 1 | 启用后要求迁移 0012，缺额度账户拒绝新受理 |

预算租约到期收束线程为显式 opt-in：`OLY_BUDGET_EXPIRY_ACTOR`（非 nil principal ULID）与 `OLY_BUDGET_EXPIRY_UNIT`（合法 unit）同时设置时启用（需 `OLY_BUDGET_DSN`，且 `oly-server` 配置了 Cell 后端）；可选 `OLY_BUDGET_EXPIRY_LIMIT`（默认 32，1..256）与 `OLY_BUDGET_EXPIRY_INTERVAL_MS`（默认 1000，1..3600000）控制单批上限与周期；未显式设置时 worker 关闭，线程预算表登记 `budget_worker`。

订阅/权益后台自动对账线程同样为显式 opt-in：`OLY_ENTITLEMENT_RECONCILE_ACTOR`（非 nil principal ULID）设置时启用（需同时配置 `OLY_ENTITLEMENT_DSN`、`OLY_BUDGET_DSN` 与合法 `OLY_CELL_TENANT`，且 `oly-server` 配置了 Cell 后端）；可选 `OLY_ENTITLEMENT_RECONCILE_LIMIT`（默认 8，1..32）、`OLY_ENTITLEMENT_RECONCILE_INTERVAL_MS`（默认 1000，1..3600000）与 `OLY_ENTITLEMENT_RECONCILE_RETRY_BLOCKED`（0/1，默认 0）控制单批上限、周期与是否重置 blocked 行重试；未显式设置时 worker 关闭，线程预算表登记 `entitlement_worker`。

导演注入转记忆后台对账线程同样为显式 opt-in：`OLY_DIRECTOR_MEMORY_RECONCILE_ACTOR`（非 nil principal ULID）设置时启用（需 `OLY_CELL_DSN`、`OLY_DIRECTOR_DSN` 与 `OLY_MEMORY_DSN`）；可选 `OLY_DIRECTOR_MEMORY_RECONCILE_LIMIT`（默认 8，1..32）、`OLY_DIRECTOR_MEMORY_RECONCILE_INTERVAL_MS`（默认 1000，1..3600000）与 `OLY_DIRECTOR_MEMORY_RECONCILE_RETRY_BLOCKED`（0/1，默认 0）控制单批上限、周期与是否重置 blocked 行重试；未显式设置时 worker 关闭，线程预算表登记 `director_memory_worker`。

后台收敛告警与就绪：预算到期/权益对账/导演注入转记忆对账 worker 提供线程安全 `diagnostics()`（累计 ticks/各类计数与 last 快照，`degraded()` 只看最后一次硬失败）与纯告警分类（`budget.expiry_scan_failed|item_failed|unknown`、`entitlement.reconcile_failed|blocked|unknown`、`director.memory_reconcile_failed|blocked|unknown`），降级 tick 以固定原因码 WARN 输出；`TaskStorageWorker` 期限收束对 `reconciliation_marked>0` 与未知/拒绝结果同样输出固定原因码 WARN（`cell.command_expiry_rejected|unknown`），`oly-task-worker` 默认启用期限收束即生效。`api::ServerConfig::readiness_probes` 可装配非阻塞就绪探针；`GET /v1/health/ready` 返回 `{check, ok, scope, components:[{name, ok, reason?}], write_block_reason?}`，其中 `local`/`write_lease` 与 `oly-server` 装配的 `budget_expiry_worker`/`entitlement_reconcile_worker`/`director_memory_reconcile_worker` 探针共同决定 200/503，`/v1/health/live` 保持独立。运营指标：`oly-server` 的 `GET /v1/metrics`（同样要求 Bearer + 平台 Owner + admin scope）以 Prometheus 0.0.4 文本导出有界低基数读数：请求/响应状态类、live/ready/写租约/复制、配置与包络修订、限流与审计、回执窗口、归档进度，以及已装配预算到期/权益对账/导演注入转记忆对账 worker 的累计计数与 `*_degraded`；不回显 token/DSN。独立任务入口配置 `OLY_TASK_OPS_PORT`（可选 `OLY_TASK_OPS_HOST` 数值地址，缺省 `127.0.0.1`；非回环须显式 `OLY_TASK_OPS_PLAINTEXT_ALLOWED=1`）后提供 `/health/live`、`/health/ready`（区分 `worker_lane` 与 `journal`，就绪才 200）与 `/metrics`，监听为固定单线程、有界请求头与超时。另导出固定桶延迟直方图（微秒观察、秒文本 `_bucket`/`_sum`/`_count`，默认桶 5ms..10s）：`oly-server` 的 `oly_http_request_duration_seconds` 与已装配 worker 的 `oly_budget_expiry_worker_tick_duration_seconds`/`oly_entitlement_reconcile_worker_tick_duration_seconds`/`oly_director_memory_reconcile_worker_tick_duration_seconds`，以及任务 worker 启用运营面后的 `oly_task_worker_pump_duration_seconds`。外部抓取/告警路由与统一进程监督尚未接线；管理/运行双角色部署与 `oly-server`/`oly-task-worker` 连接冒烟已验证（见下文“正式双角色部署与连接冒烟”）。

迁移 0012 后，可用下方的 `oly-provision` 按 `(tenant_id, partition_id, principal_id)` 发放 `oly_cell.admission_accounts`。已有账户即按未完成命令数计量，`OLY_CELL_REQUIRE_ADMISSION_QUOTA` 只控制是否允许无账户受理。满额返回 HTTP 429，严格模式缺账户返回 503。历史未计量的回执不追溯扣减，启用前须排空写入并检查既有积压。发放工具不提供删除操作；迁移 0015 后可通过 `schema: 2` 在线调额或将账户标记 `retired`（见下方“受控权威发放”）。

迁移 0013 后重新打开连接池。同步建流在同一事务中直接写入终态回执和 inbox，数据库以受理时刻作为完成时刻。即使账户上限为零或已满，建流也不占用积压额度。普通 `admit` 即使使用同名操作仍受限。旧连接和旧版本适配器继续使用先受理再提交的路径。

迁移 0014 前停写并排空进行中的事务。之后新计量的回执还会累计待处理输入字节。`max_pending_bytes` 为 NULL 时仍记录用量，零只允许空输入。计量包括 inbox 和任务各自保存的输入，同一内容存两份就计两份。首次终态同时归还条数和字节。旧回执保留原条数计量方式，不追溯字节。启用硬上限前需单独核对并排空历史积压。

### 固定费用配置（已验收）

`FixedPricingPolicy` 按 command ULID 的时间选择 `[from_ms, until_ms)` 窗口；schedule 须连续覆盖 issuer 签发窗。可信 operation 选择 `append_message`、`change_member`，以及窗口可选提供的 `text_task` 费率，payer 为命令主体；genesis 不收费。费用意图进入请求摘要，以完整 `CommandKey` 加费用意图的 SHA-256 前 16 字节生成 ticket；append/member 在同一业务 batch 中 reserve+settle，与业务变更原子提交。`admit` 可以先 accepted，随后 commit 返回 `quota_exhausted`，这是提交点额度检查，不是 admission quota。历史价格、启用开关或版本变更造成费用意图变化时，同键返回 `identity_conflict`，不重复扣费；不承诺任意改价后仍能重放原结果。

`text_task` 规则存在时，纯文本任务 `model.text.generate` 在受理事务中同时写入 accepted receipt、inbox、ready task 与 `reserved` ticket，任务 `ticket_id` 与票据一致；费用字段同样进入请求摘要。窗口省略 `text_task` 时该窗口内任务不计费，摘要不追加费用字段。结果安装只在 fresh 业务事务中结算一次：`committed` 终态按固定全额 `settled`（`actual_amount = reserved_amount`），其他终态释放票据；终态回执重放不再次结算。取消只释放属于本命令待处理任务、仍为 `reserved` 的票据，已有 attempt/journal/候选/outbox 或其他费用证据仍拒绝或保留；到期收束的无证据路径同样原子释放该票据，有证据路径只标记 reconciliation 并保留占用。缺失的 token usage 字段在结果格式中保持 absent，不默认为零；`text_task` 是固定费用规则，不按 usage 动态计费。

PostgreSQL settlement 校验 reservation 的 stream 与 partition 归属，拒绝跨流结算；允许同 stream 跨命令结算及不同 payer，锁定 reservation 实际 payer 的账户，不能借用当前命令 actor 的账户。account 粒度仍为 tenant/partition/principal/unit，不构成跨分区总额度保证。

实际 app 通过 `OLY_CELL_PRICING_FILE` 加载定价 JSON；不配置时保留旧行为。文件最大 64 KiB，`schema` 为 1，`schedule` 最多 128 个 window，JSON 最大深度 8，未知字段拒绝。每个 window 必须包含 `from_ms`、`until_ms`、`append_message`、`change_member`，可选第五项 `text_task`；每条 rule 包含 ASCII `version`（最长 128）、ASCII `unit`（最长 64）和正数 `cost`。窗口出现除该可选字段外的其他字段或第五字段名称不符时拒绝。

例如设置 `OLY_CELL_PRICING_FILE` 指向以下内容的文件；示例窗口须与部署实际 issuer 签发窗匹配并完整覆盖，不能原样用于任意签发窗。

```json
{
  "schema": 1,
  "schedule": [
    {
      "from_ms": 1797033600000,
      "until_ms": 1797120000000,
      "append_message": {"version": "message-v1", "unit": "credit", "cost": 1},
      "change_member": {"version": "member-v1", "unit": "credit", "cost": 2}
    }
  ]
}
```

费用切片已提交：`f43d596` 加固票据归属，`2a88f71` 接入固定费用服务，`4571e0c` 接入定价文件；新增 11 项实际启动检查及 parser 2 个测试通过，费用/解析/bootstrap 联合复验 11 个用例、1051 条断言通过。最终完整回归包含显式启用的网络与连接池故障测试，17/17 通过，无 SKIP。规则版本在整份配置内代表不可变价格，同一 version 的 unit/cost 必须一致；不同价格应使用不同版本。

## 项目状态与边界

- **已落地（切片验收）**：确定性 Cell 事务/回执/epoch/ACL 与 PostgreSQL 权威；F1 世界与权限、F2 场景/在场/消息与实时订阅/治理、F3 作用域记忆与遗忘、F4 预算/权益账本与自动对账、F5 时间线/导演控制/运行时/自治执行闭环；N1 收口的生产启动、API 凭据持久化、外部身份与 OIDC 授权码登录、双角色部署冒烟、`oly-supervisor`、运营指标/延迟直方图与就绪探针。
- **未完成/边界**：N1 仍余 OS 服务封装（systemd/Windows 服务）、服务发现、多节点编排、跨进程指标聚合与外部告警；N2–N5 的 unknown 外部效果对账、可变用量计费、冷热执行、旧 Store/View/runtime 迁入、生产 HA/灾备与旧路径删除尚未完成。当前 PG 证据为 `local_flush`，不构成生产 HA 承诺。
- 完整状态、剩余边界与验收证据见 [09-continuous-development.md](docs/09-continuous-development.md)；路线见 [08-development-roadmap.md](docs/08-development-roadmap.md)；性能基线与工程门禁见 [04-engineering.md](docs/04-engineering.md)。

<details>
<summary>历史状态详情（按切片记录，最新以上文与 09 为准）</summary>

- 现行版本已支持同进程会话迁移和跨节点交接；后者不是带写权栅栏的生产 HA。身份多片仍暂缓。开放与生态范围见 [03-decisions.md §22](docs/03-decisions.md)。
- 后续开发按 [架构契约](docs/07-vnext-architecture.md)、[N0–N5 路线](docs/08-development-roadmap.md) 和 [持续开发记录](docs/09-continuous-development.md) 收敛为稳定分区、单一生产提交协议、可驱逐执行缓存与持久任务。**N0 已完成并验证**；N1 的真实 PostgreSQL CellService/HTTP/WS 纵向切片已验收，N2/N3 整体仍未完成。
- PostgreSQL CellStore 已覆盖 admit/commit/genesis/lookup/history/authority、配额、ACL、版本/epoch 校验及 TaskStore；客户端逐查询 deadline 与固定容量事务连接池已验收，COMMIT 发出后丢失回复仍返回 `UnknownCommit`，按原命令身份核对。`e5143c9` 已提交启动 pool/query 配置，Release 编译及 24 项实际启动边界检查通过。适配器只声明本机 `local_flush`；N4 的生产 HA、跨 Cell 与 N5 的离线迁移/旧路径退出均未完成。
- 持久任务 dispatch 边界、迁移 0002/0003、有界 runner 与 scoped recovery slot 预留已提交。`f98744d` 已提交持久恢复扫描与 0004 索引：当前 epoch 可发现旧 owner claim，recover 校验完整 scope/attempt/generation、ACTIVE epoch 与 DB clock；runner 交替优先处理本地过期 active 与持久扫描，共享 `max_recoveries_per_pump` 预算，每 pump 至多 1 次 scan 加预算次数的 recover，保护 `pending_result`，terminal 取消后移除 active。定向 26 个用例/2632 条断言通过，含 scope 与真实 PG 的扫描前/后并发恢复覆盖。`e569a84` 已提交独立 TaskStorageWorker 与 owned handoff；`0bf7db9` 已提交并验收 0006 known-result journal、完整 codec 与重启业务再验证：没有显式 revalidator 时保留证据、不重发外部效果；恢复安装先接管完整 fresh 命令，UnknownCommit 或异常后继续按同一命令核对。生产模型任务接线、unknown 对账与冷热公平仍未完成。
- 记忆身份注册的异常原子性修复已提交 `89f8db4`，当前 10 个用例/484 条断言；版本化 Edit/Delete/PinImportance/Restore 审阅已提交 `c0536b0`，11 个用例/638 条断言；两组件合计 21/1122。均未接入旧 Store/View/runtime，不执行鉴权、签名或持久事实提交，N3 未完成。
- 固定费用已覆盖 append/member 同 batch reserve+settle 与纯文本任务可选 `text_task` 固定费率的受理预留、结果一次结算、取消/到期释放；genesis 不收费，未配置定价保留旧行为。文本结果中的 token usage 仍只作为结果数据保留，缺失不默认为零；不构成 admission quota、可变 usage 计费、外部任务未知效果对账或跨分区总额度保证。
- F1 世界/角色/权限功能主干已落地：`World` 为 Cell 一等聚合，`WorldId` 与控制流共享 ULID，schema 0017 维护 `worlds`/`world_owners`/`world_roles`/`world_grants` 与触发器保护；不可变角色 revision、固定 revision 的授权、显式额外权限、有界委托/过期约束、递归撤销级联、最后 owner 保护与 active/frozen/archived 生命周期均在 PostgreSQL 提交事务中执行，并复用 Cell 命令身份、请求摘要、幂等回执、epoch 与 `UnknownCommit` 语义。世界命令先经 `CellService` 的 admit→commit 路径并物化 ACL 镜像，REST 面见上文；领域、真实 PG 与 HTTP 验收记录见 [09](docs/09-continuous-development.md#最新验证)。
- F2 场景/共处/在场功能主干已落地：schema 0018 共置场景表（`scenes`/`scene_participants`/`scene_presence`/`scene_visitor_grants`/`scene_messages`）与触发器/截断保护；控制面复用世界控制流命令/回执/v2 确定性编解码，数据面走场景行并校验分区 `ACTIVE(epoch)`；心跳只更新租约行且支持同命令同摘要重放，TTL 过期由数据库时间与过期索引判定；访客能力限定单场景 `view/enter/speak` 位，消息按场景行锁分配 `seq` 并支持同键重放/异摘要冲突，读面有界。本轮 `[scene]` 13 个用例/2,709 条断言与 `[world]` 19 个用例/5,050 条断言通过，迁移脚本兼容测试记录见 [09](docs/09-continuous-development.md)。
- F4 预算会计与治理功能主干已落地：schema 0020 的 8 张权威表与触发器保证账期状态机、预算树总量不变量、不可变分录快照一致、预留一次终态、授权单向撤销与最后 owner；`src/budget_pg` 以有界连接池和确定性锁序实现幂等命令回执、`UnknownCommit`、跨期结转与用量/分录对账；路由、scope 与 `OLY_BUDGET_DSN` opt-in 见上文。F4 边界增量（schema 0022）新增 `budget.transfer` 不相交非根子树划拨（`transfer_out`/`transfer_in` 不可变分录、同父净零/跨父双父行移动、消费与预留不动）、预留键集审计列表、账期对账报表（总账 + 逐节点快照/增量核对），并把 `budget_reclaimable` 修正为节点可用余额；`[budget]` 19/973、真实 PG 13/3105、HTTP 3/823 通过；完整 CTest 18/18（316.90 s）、运行角色 7/7 与逻辑恢复 9/9（迁移 1–22）见 [09](docs/09-continuous-development.md)；下一阶段继续 N 系生产装配与 F4/F5 边界增量。
- F5 时间线/谱系分支/切点功能主干已落地：schema 0021 的 4 张权威表与触发器保证根/子形状、深度、父链与分叉位点不写未来、水位严格前进、封存单向与不可复活、切点/pin/回执不可变；`src/timeline_pg` 以有界池与确定性锁序实现幂等命令回执、递归子树封存、切点/pin 并发与 `UnknownCommit`；F3 记忆 `include_ancestors` 完成持久谱系到祖先可见性的端到端接入。`[timeline]` 36/599、真实 PG 8/1657、HTTP 5/956 通过，完整 CTest 18/18（174.14 s）、脚本 7/7 与逻辑恢复 9/9（迁移 1–21）证据见 [09](docs/09-continuous-development.md)。
- F5+ 持久导演控制面功能主干已落地：schema 0023 的 4 张权威表（`director_states` 可变 head、不可变 `director_injections`/`director_recalls`、幂等 `director_commands`）与 10 个触发器保证模式单向迁移、修订 +1、时间单调、计数不回退、会话存在未封存、召回目标已提交与追加表不可改/删/截断；`src/director` 纯领域与 `src/director_pg` 以有界池与确定性锁序实现默认不物化读、六类 `director.*` 命令幂等重放/异摘要冲突/`UnknownCommit`、世界 `perm_director` 权限与冻结/归档/封存门禁；HTTP 导演读写路由、`OLY_DIRECTOR_DSN`/`OLY_DIRECTOR_POOL_SIZE` opt-in 见上文。`[director]` 9/419、真实 PG 7/1811、HTTP 4/987 通过，完整 CTest 18/18、脚本 7/7 与逻辑恢复 9/9（迁移 1–23）证据见 [09](docs/09-continuous-development.md)。F5++ 导演运行时推进账本已在其上落地：schema 0026（2 表/5 触发器）、确定性 Q16.16 推进决策与不可变 turn 意图、`.../director/tick|turn|turns` HTTP 读面，复用 `OLY_DIRECTOR_DSN`；`[director]` 13/485、真实 PG 8/2184、HTTP 5/1278、gate 7/4118 通过，完整 CTest 18/18（300.75 s）、脚本 7/7 与逻辑恢复 9/9（迁移 1–26）。
- F4++ 订阅/权益装配功能主干已落地：schema 0024 的 3 张权威表（`entitlement_subscriptions` 订阅头、`entitlement_translations` 状态/证据翻译行、不可变 `entitlement_commands` 幂等回执）与 6 个触发器保证身份列不可变、状态/修订单调、进度只能按序因已应用翻译推进、翻译终态与回执/截断保护；`src/entitlement` 纯领域与 `src/entitlement_pg` 实现订阅生命周期、确定性预算命令派生与有序翻译对账；`CellService` 复用预算治理权限并编排 `apply` 把翻译入账为现有 `budget.grant`/`budget.downgrade`（确定拒绝 blocked、COMMIT 不确定保持 pending 报 unknown、重试幂等），HTTP 路由、`OLY_ENTITLEMENT_DSN`/`OLY_ENTITLEMENT_POOL_SIZE` opt-in 见上文。`[entitlement]` 8/329、真实 PG 5/1101、HTTP 3/647 通过，完整 CTest 18/18、脚本 7/7 与逻辑恢复 9/9（迁移 1–24）证据见 [09](docs/09-continuous-development.md)。F4+++ 订阅角色授予自动翻译已在其上落地：schema 0025（订阅加 2 列 + 1 表/2 触发器）、确定性世界 grant ID 与双账本 `apply`（预算 + 角色分别报告）、`.../role-translations` 读面；`[entitlement]` 10/472、真实 PG 8/1836、HTTP 4/1071、gate 7/4118 通过，完整 CTest 17/18（唯一失败分片单独重跑通过，flaky）、脚本 7/7 与逻辑恢复 9/9（迁移 1–25）。F5++++ 导演注入转记忆已在其上落地并提交（`b89f512`）：schema 0028（1 表/2 触发器，门禁 28/10 表）、注入同事务 pending 翻译、确定性 translation/memory/memory-command ID、有序 `apply` 经既有 F3 记忆权威物化 episode 候选 revision、HTTP admin apply 与读面；`[director]` 19/823、真实 PG 9/2748、HTTP 8/2287、gate 7/4148 通过，完整 CTest 18/18（179.51 s）、运行角色 7/7 与逻辑恢复 9/9（迁移 1–28）。F5+++++ 世界级批量导演控制已在其上落地并提交（`f42118f`）：schema 0029（2 表/6 触发器，门禁 29/12 表）、1..32 会话原子 pause/resume/step、确定性逐会话命令与不可变批次/快照审计、HTTP admin batch 与 read 列表/详情；`[director]` 21/942、真实 PG 10/3255、HTTP 9/2693、gate 7/4148 通过，完整 CTest 18/18（233.52 s）、运行角色 7/7 与逻辑恢复 9/9（迁移 1–29）。F4+ 预留到期收束已在其上落地并提交（`9406bd3`）：schema 0030（无新表，迁移 30）、显式 `manual|lease` TTL 策略、到期终态 `expired` 释放 `reserved` 与不可变 `expire` 分录、`list_due_reservations`/HTTP expire/due、`app::BudgetExpiryWorker` 与 `oly-server` 显式装配；`[budget]` 20/1043、真实 PG 15/4121、HTTP 4/1171、gate 7/4178 通过，完整 CTest 18/18（160.08 s）、运行角色 7/7 与逻辑恢复 9/9（迁移 1–30）。下一阶段继续 N 系生产装配与 F4/F5 边界增量（支付/发票/按量计价、跨 Cell 搬迁等）。
- F5++++++ 导演自治执行闭环已落地（schema 0036）：`director_autonomy_runs` CAS 检查点、确定性命令身份与 prompt、`app::AutonomyWorker` 纯文本任务驱动闭环、失败有限重试与驻留不静默消费、`GET .../director/autonomy` 与 `POST .../autonomy/retry` HTTP 面、`oly-server` `OLY_AUTONOMY_*` 严格装配/readiness/指标与线程预算行（详见上文与 07 §8.1.34）；模型消费不再只是账本意图；步骤提示词含同作用域 F3 记忆召回上下文，已提交步骤输出以确定性身份回写同作用域 F3 episode 记忆（`OLY_AUTONOMY_MEMORY_WRITEBACK` 默认开，见 07 §8.1.37/§8.1.38）；导演注入转记忆已可由显式 `OLY_DIRECTOR_MEMORY_RECONCILE_ACTOR` 装配的后台 `DirectorMemoryReconcileWorker` 周期自动对账（见 07 §8.1.39）。验收记录见 [09](docs/09-continuous-development.md)。
- 已修复：完整身份比较、统一写入背压与 fail-stop、配置原子发布、可回滚启动、Windows 端口占用检测、writer 通知收尾及中文路径构建依赖编码。回执 claim 终生上限、全史恢复与拓扑耦合等旧路径限制仍见 [静态限制校正](docs/06-scale-architecture-audit.md#static-limits)。
- 后继提案持久化：schema9 与独立 `TaskInstallSuccessorProposalStore` 保存精确 permanently prevented root 的唯一不可变提案；首写校验当前完整 guard，精确重放保留原字节与创建信息。提案尚无安装资格，root 永久禁装、旧安装门禁和 runner 默认行为继续适用。验收与激活协议见 [09](docs/09-continuous-development.md)。
- 后继安装协议：schema10 的独立 `TaskInstallSuccessorStore` 提供显式激活、精确安装及正向确认，已通过联合定向、全量 Release 和逻辑恢复验收。安装事务先预绑定唯一 successor，再原子提交业务变化；root 永久禁装、proposal 不改写。实际运行证据见 [09](docs/09-continuous-development.md)。
- 后继恢复前置：OLYC v2 可选双引用与 OLYH 嵌套兼容、只读 discovery/有界 activation 扫描/零 DML 精确确认已通过完整回归与真实 PG 定向；`TaskRunnerOptions::successor_recovery` 或 `TaskStorageWorkerOptions::require_successor_recovery` 显式开启已激活后继恢复，默认关闭。已有固定批次继续保留，文件退役尚未接入。证据见 [09](docs/09-continuous-development.md)。
- 验证记录：本批提交与验收证据见 [09 最新验证](docs/09-continuous-development.md#最新验证)，不据局部通过扩大生产能力或阶段完成声明。
- 性能基线与 CI 闸门见 [04-engineering.md](docs/04-engineering.md)。

</details>

<details>
<summary>历史提交速览（早期切片）</summary>

`d6509e6` 已提交线程上界/预算，`705a036` 原子权威发放，`e569a84` 任务存储专线与 owned handoff，`1b1c91f` 严格 CLI，`7df20d6` 逻辑恢复工具，`0bf7db9` 持久 known-result journal 与重启业务再验证；CLI 与非空数据库恢复已通过专项验证，证据见 [09](docs/09-continuous-development.md#最新验证)。worker 独立 1 线程、control 默认 32/上限 1024、合并 tick；stop 仅在 pump 间检查 steady deadline，宿主须消费 report future 中的 handoff。handoff 不 durable，join 不等于业务完成，生产模型任务尚未接线；最小权限运行组角色发放脚本已通过真实 PostgreSQL 权限测试，管理/运行双角色部署与连接冒烟已由 `scripts/test_two_role_deployment.py` 验证（迁移 0035，见下文），`oly-server` 生产入口已支持显式安全引导。0006 已验收：Release 全量 17/17、771 个用例/385699 条断言、无 SKIP，真实 PG 覆盖 restart/fresh-owner 重验证；external completion 至 retain 前崩溃仍可能 unknown，N2 不视为完成。细节见 [07](docs/07-vnext-architecture.md#62-已知任务结果日志0006已提交验收) 和 [09](docs/09-continuous-development.md#结果日志切片已提交验收0bf7db9)。

</details>
