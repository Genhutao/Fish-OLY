# AGENTS.md · oly-engine 协作与构建记忆

本文件给后续 agent / 会话快速恢复上下文。权威设计仍以 `docs/07-vnext-architecture.md`、`docs/08-development-roadmap.md`、`docs/09-continuous-development.md` 为准；本文只概括最常用的事实、路径与纪律。

## 1. 项目与当前方向

- 项目：`D:/Administrator/桌面/OLY/oly-engine`，C++20，CMake + Ninja，MSVC `/W4 /WX`，Boost.Asio/Beast/JSON，Catch2 3，PostgreSQL 18/libpq，OpenSSL，spdlog/fmt。
- 分层：API/HTTP/WS → `api::CellGateway` → `app::CellServiceGateway` → `cell_svc::CellService` → `PostgresCellStore` → PostgreSQL；旧会话引擎（`domain/identity/session/memory/lineage/visit/quota/billing`）仍存在，新持久主线是 Cell/PostgreSQL。
- **2026-12-18 方向重排**：停止在窄正确性/可恢复性故障窗口继续扩张；优先功能架构主干。见 `docs/07-vnext-architecture.md` §8.1.1/§8.1.2、`docs/08-development-roadmap.md`：
  - **F1 已切片验收（`bcfbe40`）**：一等 World + 版本化 RolePolicy + Grant/委托/权限/owner 保护 + 生命周期，落在 Cell 流/事务/回执/epoch/ACL 底座。
  - **F2 已切片验收（2026-12-19）**：场景/共处/在场租约/访客能力/场景消息，共置世界分区 + schema 0018 + 世界控制面 v2 编解码 + 数据面场景行。
  - **F3 已切片验收（2026-12-19）**：显式 `MemoryScope(tenant/world/owner/persona/session)`、稳定 `MemoryId`+不可变 candidate revision、独立 overlay revision、旧 32 字节指纹精确绑定、谱系切点召回、结构化时态/衰减、确定性 Q16.16 recall/explain 同源与按 scope 增量投影；schema 0019 + `src/memory_pg` + CellService/HTTP。定向 7/251 + 6/850 + 1/186，完整 CTest 18/18，脚本 7/7 与逻辑恢复 9/9。
  - **F4 已切片验收（2026-12-19）**：租户账期（open→closing→closed、零在途预留关闭与根余额结转）、自顶向下预算树（tenant/world/principal/partition、`limit = allocated_out + consumed + reserved + available`）、事务预留与一次结算、根授信/降级、不可变分录 + 用量对账、租户预算 owner/版本化角色/授权委托与级联撤销；schema 0020 + `src/budget`/`src/budget_pg` + CellService/HTTP。定向 19/884 + 11/2421 + 2/538，完整 CTest 18/18（162.79 s），脚本 7/7 与逻辑恢复 9/9（迁移 1–20）。
  - **F5 已切片验收（2026-12-19）**：持久会话谱系图 `(tenant, world, session)`、fork/advance/sandbox/discard（递归封存整棵子树）/rollback（从更早切点追加分支、不改写原线）、不可变切点与保留 pin、深度 ≤8 与严格前进水位；F3 记忆 `include_ancestors` 祖先可见性接入；schema 0021 + `src/timeline`/`src/timeline_pg` + CellService/HTTP。定向 36/599 + 8/1657 + 5/956，完整 CTest 18/18（174.14 s），脚本 7/7 与逻辑恢复 9/9（迁移 1–21）。
  - **F4 边界增量已切片验收（2026-12-20）**：`budget.transfer` 不相交非根子树间只移动未用额度（同父父行净零/跨父双父行 `allocated_out` 同额移动、消费与预留绝不移动、四节点按 `node_id` 升序锁、递归 CTE 拒绝祖先重叠）、`transfer_out`/`transfer_in` 不可变分录与幂等重放/异摘要冲突/UnknownCommit；预留键集审计列表 `list_reservations`；账期核对报表 `period_report`（SQL 溢出守卫、总账 + 逐节点增量/最新快照核对、反向篡改仍不 reconcile）；`budget_reclaimable` 修正为节点可用余额 `limit - allocated_out - consumed - reserved`。schema 0022（扩宽 `budget_entries.kind` 约束 + `budget_reservations_audit` 索引，无新表，存储/脚本门禁要求迁移 22）+ `src/budget`/`src/budget_pg` + CellService/CellGateway/CellServiceGateway/HTTP `transfers|reservations|report`。定向 19/973 + 13/3105 + 3/823，完整 CTest 18/18（316.90 s，保留 1 个既有 OS 符号链接跳过），脚本 7/7 与逻辑恢复 9/9（迁移 1–22）。
  - **F5+ 持久导演控制面已切片验收（2026-12-20）**：按 `(tenant, world, session)` 绑定 `lineage_sessions` 的权威导演状态（`running`/`paused_autonomy`/`paused_full`、Q16.16 倍率 0.25..16、`step` 1..16 仅暂停态、`paused_autonomy→paused_full` 单向升级、计数/修订有界）、未初始化规范默认读不物化行、封存会话拒写可审计读/重放、不可变注入（每会话 `injection_seq` 递增、UTF-8 ≤16 KiB 无控制字符、`narration`/`ambient`）与召回标记（`(scope, session, target_seq)` 唯一且 ≤ `committed_seq`、可空 printable ASCII reason、不删事实/不改水位）、按键集分页；世界权限位 `perm_director = bit14`（写需 `perm_director`、读需 `perm_read_world`，冻结/归档拒写可读）；`director_control_resource` 域分离确定性资源（非 Cell 流）、六个 `director.*` 命令复用 `CommandKey`/摘要/幂等回执/`director.commit_unknown`→`cell::UnknownCommit`；schema `0023_director`（4 表 + 10 触发器，追加表禁 UPDATE/DELETE/TRUNCATE）+ `src/director`/`src/director_pg` + `CellService`/`CellGateway`/`CellServiceGateway`/HTTP `.../timeline/sessions/{session}/director[...]` + `OLY_DIRECTOR_DSN`/`OLY_DIRECTOR_POOL_SIZE` 显式 opt-in。定向 9/419 + 7/1811 + 4/987，完整 CTest 18/18（见 09），脚本 7/7 与逻辑恢复 9/9（迁移 1–23）。
  - 冻结：不再扩展 `0009–0011` 后继提案/激活/恢复索引/文件退役；不扩展 handoff spool/fail-stop 边角；不启动控制命令预留容量 schema；不继续自研 HA/quorum/fencing/DR/逻辑恢复。
- 必须保留的底座语义：完整强类型 ULID 身份、`CommandKey` + 请求摘要、幂等回执重放、分区 `ACTIVE(epoch)`/所有权、提交点 ACL/lifecycle 检查、有界查询/IO/连接池、`local_flush` 证据、`UnknownCommit` 语义。
- `UnknownCommit`：COMMIT 发出后超时/断连/未知回复只能保留原命令身份核对；不能把它当失败，不能因后来的 `NotCommitted` 推定先前未提交，不能盲目重派外部效果。不得降低现有 ACL/issuer/epoch/lifecycle/状态机检查。
- 安全/操作：禁止输出真实密钥、凭据、带密码 DSN、签名材料或原始适配器异常细节；不推送、不部署、不删除/覆盖既有业务数据；数据库测试仅使用专用回环测试库或测试创建的新 UUID 库；schema 迁移只新增版本，不修改已提交历史迁移。

## 2. 编译与构建（本机实际路径）

已有构建目录：`build/win-release`（Ninja + MSVC Release，缓存已配置，vcpkg 依赖在 `build/win-release/vcpkg_installed/x64-windows`）。

- 工具链位置：
  - VS 2026：`D:/Player/VS/VS2026`；环境脚本 `D:/Player/VS/VS2026/VC/Auxiliary/Build/vcvars64.bat`
  - CMake：`D:/Player/VS/VS2026/Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin/cmake.exe`
  - Ninja：`D:/Player/VS/VS2026/Common7/IDE/CommonExtensions/Microsoft/CMake/Ninja/ninja.exe`
  - vcpkg 根：`D:/Player/VS/vcpkg`
  - PostgreSQL 18：`C:/Program Files/PostgreSQL/18/bin`（libpq / pg_ctl / pg_isready）
- **Git Bash 中不要直接调用裸 `cmake`/`ninja`**（通常不在 PATH）。先初始化 MSVC 环境再构建，例如：
  ```bash
  cmd //d //s //c "call D:\Player\VS\VS2026\VC\Auxiliary\Build\vcvars64.bat >nul && D:\Player\VS\VS2026\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe --build build\win-release --target oly_tests -j 4"
  ```
  常用目标：`oly_tests`、`oly-server`、`oly-task-worker`、`oly-provision`、`oly-cell-bench`；只改库时可先构建对应 `Oly::*` target（如 `oly_cell_pg`、`oly_cell_svc`、`oly_world`、`oly_memory_pg`）再构建 `oly_tests`。
- **VS x64 Native Tools / cmd 中重新配置或构建**：
  ```bat
  chcp 65001
  set VSLANG=1033
  set VCPKG_ROOT=D:\Player\VS\vcpkg
  cmake --preset win-release
  cmake --build --preset win-release
  ctest --preset win-release
  ```
- UTF-8 纪律：源码路径含中文；配置与编译必须保持同一 UTF-8 控制台（`chcp 65001`, `VSLANG=1033`）。否则 MSVC `/showIncludes` 依赖前缀编码不一致，可能造成 Ninja 重复全量编译或漏依赖。
- 并发构建注意：多个 agent 不要同时向同一个 `build/win-release` 目录执行全量 ninja 构建（会争用 Ninja 状态/文件锁）；优先由主会话串行构建，或只构建各自独立 target 并避免同时链接 `oly_tests`。`ninja -n`（在 `build/win-release`，已初始化环境）可用于检查是否还有意外重编译。
- 若 vcpkg 在 configure 阶段尝试下载其内部 CMake/PowerShell 工具而失败（离线/代理不稳），可先执行 `cmake --preset win-release -DVCPKG_MANIFEST_INSTALL=OFF` 复用已有 `vcpkg_installed`；不要修改 `vcpkg.json` 依赖清单来绕过。
- `CMakePresets.json` 定义 `win-debug/win-release/linux-debug/linux-release`；默认 `OLY_WARNINGS_AS_ERRORS=ON`、`OLY_BUILD_TESTS=ON`、`CMAKE_EXPORT_COMPILE_COMMANDS=ON`。Boost 与 Catch2 是硬依赖；PostgreSQL/libpq 可选（找不到则 `cell_pg` 跳过）。

## 3. 测试运行

- 测试可执行文件：`build/win-release/tests/oly_tests.exe`（Catch2）。运行前需让 DLL 可被加载：
  ```bash
  export PATH="$PWD/build/win-release/tests:$PWD/build/win-release/vcpkg_installed/x64-windows/bin:/c/Program Files/PostgreSQL/18/bin:$PATH"
  build/win-release/tests/oly_tests.exe "[world]" -r compact
  ```
  常用 tag：`[integration]` 需要数据库的分片、`[integration][api][cell]`、`[integration][cell_pg]`、`[world]` 纯领域、`[scene]` 场景切片、`[cell_task_fee]`、`[expiry]`、`[pricing]` 等。
- 真实 PostgreSQL 测试：必须显式设置 `OLY_PG_DSN`；未设置时测试 SKIP，不等于通过。专用测试库：
  `postgresql://postgres@127.0.0.1:55432/oly_continuous_test`
  （仅本机回环专用测试库；不得指向业务库或带真实密码的库）。故障注入测试还需要分别设置 `OLY_PG_DEADLINE_DSN`、`OLY_PG_POOL_DSN`，且只接受专用 `oly_continuous_test` 回环库；只设置 `OLY_PG_DSN` 不代表故障用例执行。
- 测试定位 schema 依赖环境变量：`OLY_SOURCE_ROOT=<repo>`、`OLY_PG_SCHEMA_FILE=<repo>/schema/0001_cell_kernel_v1.sql`（CTest 已配置；直接跑用例时可显式 export）。新迁移按序追加应用，测试内需自行检查 `oly_cell.schema_migrations` 候选名再应用缺失迁移；不要清空共享测试库既有表，使用随机 tenant/world/principal/partition 避免碰撞。
- PG 服务位置：端口 `55432`。本机专用回环测试集群当前位于 `D:/oly-test-pg/data`（此前 `%TEMP%/oly-pg18-*/data` 会被宿主清理并导致集群损坏，故迁出临时目录；日志 `D:/oly-test-pg/server.log`）。先用：
  ```bash
  'C:/Program Files/PostgreSQL/18/bin/pg_isready.exe' -h 127.0.0.1 -p 55432 -d oly_continuous_test
  ```
  若不可用，仅启动该专用临时集群，不修改系统服务或既有业务库：
  ```bash
  'C:/Program Files/PostgreSQL/18/bin/pg_ctl.exe' -D '<专用临时data目录>' -l '<server.log>' -o '-p 55432 -h 127.0.0.1' -w -t 60 start
  ```
- 测试节奏：日常用定向 tag/单个用例；阶段收口再跑 `[integration]`/相关分片或 CTest。不要每改一行就做完整回归。当前 CTest 为 16 个普通分片 + `oly.pg` + 独立 fail-stop 进程；默认串行。既有全量断言数很大，避免无意义的重复全量运行；但与本次切片直接相关的真实 PG/HTTP 用例必须实跑并记录结果。
- 门禁自扫按标识符边界匹配令牌（`world_commit(` 不算 CRT `_commit(`）；新增锁/线程/`sleep_for` 必须登记 `tests/gate/gate_scan.hpp`。共享测试库会遗留 sealed 分区，PG 夹具只分配未分配分区（`next_unassigned_stream`/`cell_pg::Fixture::seed` 模式），不要复用旧运行的分区生命周期。
- 世界/权限切片测试（F1）：纯领域 `tests/unit/test_world_domain.cpp`（`[world]`）；真实 PG `tests/unit/test_world_pg.cpp`（`[integration][cell_pg][world]`）；HTTP `tests/golden/test_world_api_pg.cpp`（`[integration][api][cell][world]`）。需要迁移 `schema/0017_world_roles.sql`（依赖 0001–0016 迁移行）。
- 场景/共处/在场切片测试（F2）：纯领域 `tests/unit/test_scene_domain.cpp`（`[scene]`）；真实 PG `tests/unit/test_scene_pg.cpp`（`[integration][cell_pg][scene]`）；HTTP `tests/golden/test_scene_api_pg.cpp`（`[integration][api][cell][scene]`）。需要迁移 `schema/0018_scenes.sql`（依赖 0001–0017 迁移行）；共享夹具 `tests/support/world_pg_fixture.hpp` 会按序补齐 0002–0018 缺失迁移。
- 记忆作用域/检索切片测试（F3）：纯领域 `tests/unit/test_memory_scope.cpp`（`[memory_scope]`）；真实 PG `tests/unit/test_memory_pg.cpp`（`[integration][cell_pg][memory]`）；HTTP `tests/golden/test_memory_api_pg.cpp`（`[integration][api][cell][memory]`）。需要迁移 `schema/0019_memory_scopes.sql`（依赖 0001–0018）；共享夹具 `world_pg_fixture.hpp` 已补齐到 0021。
- 预算会计/治理切片测试（F4 + 边界增量）：纯领域 `tests/unit/test_budget_domain.cpp`（`[budget]`）；真实 PG `tests/unit/test_budget_pg.cpp`（`[integration][cell_pg][budget]`，含划拨/预留审计/报表/父节点回收回归）；HTTP `tests/golden/test_budget_api_pg.cpp`（`[integration][api][cell][budget]`）。需要迁移 `schema/0020_budget.sql` + `schema/0022_budget_transfer.sql`（依赖 0001–0021；`PostgresBudgetStore::open` 门禁为版本 22）；共享夹具 `world_pg_fixture.hpp` 已补齐到 0022。
- 时间线/谱系/切点切片测试（F5）：纯领域 `tests/unit/test_timeline_domain.cpp`（`[timeline]`）；真实 PG `tests/unit/test_timeline_pg.cpp`（`[integration][cell_pg][timeline]`）；HTTP `tests/golden/test_timeline_api_pg.cpp`（`[integration][api][cell][timeline]`，含记忆 `include_ancestors` 端到端）。需要迁移 `schema/0021_timeline.sql`（依赖 0001–0020）；共享夹具 `world_pg_fixture.hpp` 已补齐到 0021。
- 导演控制面切片测试（F5+）：纯领域 `tests/unit/test_director_domain.cpp`（`[director]`）；真实 PG `tests/unit/test_director_pg.cpp`（`[integration][cell_pg][director]`）；HTTP `tests/golden/test_director_api_pg.cpp`（`[integration][api][cell][director]`）。需要迁移 `schema/0023_director.sql`（依赖 0001–0022，`PostgresDirectorStore::open` 门禁为版本 23）；共享夹具 `world_pg_fixture.hpp` 已补齐到 0023。

## 4. 关键模块与当前 F1–F5 设计摘要

- `src/world/`（纯领域，依赖 `Oly::core` + `Oly::cell`）：
  - `world.hpp`：类型与权限代数；`WorldId`、`GrantId` 强类型 ULID；世界控制流与 `WorldId` 共享 16 字节（`world_stream_id`）。
  - 权限位：`perm_read_world=bit0`、`perm_manage_members=bit8`、`perm_manage_roles=bit9`、`perm_manage_lifecycle=bit10`、`perm_manage_owners=bit11`、`perm_create_scene=bit12`、`perm_enter_scene=bit13`、`perm_director=bit14`；未知/bit62/63 位拒绝。owner 隐式全部已定义世界权限。
  - 角色名：小写 ASCII 字母开头，`[a-z0-9_.-]`，1..64，`owner` 保留。`RolePolicy` 不可变 revision；授权固定 `(role_name, role_revision)`，可带 `extra_permissions`、过期时间；`grant_id_for(CommandKey)` 域分离 SHA-256 前 16 字节。
  - 委托：非 owner 需当前 `manage_members`、请求权限 ⊆ 当前有效权限、父授权剩余深度>0 且覆盖请求权限；`delegated_grant_bounds` 限制深度/剩余深度 ≤8；子过期不得晚于父；撤销父授权在同一事务递归撤销全部后代。
  - `codec.hpp`：`WorldEvent` / `WorldCommandEffect` 确定性二进制编解码；F1 kinds 保持 OLYW v1 字节布局，场景控制面 kinds 使用 v2 帧并拒绝 version/kind 不匹配、畸形/截断/尾随。
  - `store.hpp`：`WorldStore` 端口（`world_create`、`world_commit`、`read_world`、`list_world_roles`、`list_world_grants`）。
- `schema/0017_world_roles.sql`：`oly_cell.worlds`（引 `stream_heads`，`partition_id = partition_v1(tenant, world_id)`）、`world_owners`、`world_roles`、`world_grants`；触发器保护角色/授权不可变、授权单向撤销、父链/深度/过期、最后 owner、世界生命周期 `active <-> frozen` 或 `-> archived`。`oly_cell.acl` 存世界流有效权限镜像。
- 世界控制流：`StreamKey{tenant, world_stream_id(world_id)}`，复用 `stream_heads/facts/receipts/inbox`、命令身份/摘要、分区 epoch 与幂等重放。世界命令来临时先 `admit` 再 `commit_world`（同事务另写规范化表与 ACL 镜像）；`world.created` 等事件入控制流事实。角色发布推进 `policy_revision`；授权/owner 变更推进 `acl_revision` 并更新镜像；生命周期变更推进 `policy_revision` + `state_revision`。为允许 frozen -> active，`frozen` 世界在 `stream_heads.lifecycle` 仍映射为 `active` 以便 `admit`，真正的冻结拒绝在 `worlds.lifecycle`/`commit_world` 判断；`archived` 才映射流生命周期 `archived`。
- `src/cell_svc/`：`world_service.hpp` 公开请求/结果类型；`CellService` 增加世界读写方法；实现签发身份/规范摘要/重试/UnknownCommit 映射，复用 `issue_for`/`digest_request`/`store.authority`/`store.admit`/`store.world_commit`。
- `src/api/` + `src/app/`：`api::CellGateway` 的世界方法必须保持**可选虚函数默认 unsupported**，避免破坏既有 fake gateway；`CellServiceGateway` 实现转换；HTTP `/v1/cell/worlds*`（创建/读取/角色/授权/撤销/owner/生命周期），世界写操作要求 admin service-token scope，读要求 read scope；返回 `state/replayed/tenant/world/stream/version/evidence/receipt` + `effect` 字段。
- `src/scene/`（纯领域，依赖 `Oly::core` + `Oly::cell` + `Oly::world`）：`id.hpp` 定义 `SceneId`/`SceneVisitorGrantId`/`SceneMessageId`、场景权限位 `view=1/enter=2/speak=4`、标题 UTF-8/容量/TTL/正文边界常量与校验；`scene.hpp`/`store.hpp` 定义 `SceneView`、`SceneParticipantView`、`ScenePresenceView`、`SceneVisitorGrantView`、`SceneMessageView/Page`、数据面 `SceneStore` 端口与请求（`digest` 驱动幂等）；`scene_visitor_grant_id_for`/`scene_message_id_for` 对完整 `CommandKey` 域分离 SHA-256 前 16 字节。
- `schema/0018_scenes.sql`：`scenes`（`partition_id = partition_v1(tenant, world_id)`，生命周期 active<->frozen/archived、revision 仅随更新递增、`next_message_seq` 由场景行锁推进）、`scene_participants`（present/left 与 join/left 命令/摘要证据，触发器保护不可变并允许过期后同事务两段重入）、`scene_presence`（generation>0、TTL、过期索引、可选最近心跳命令/摘要重放证据列）、`scene_visitor_grants`（单场景、权限 1..7、单向撤销、保留历史）、`scene_messages`（每场景 seq 主键、命令/消息 ID 唯一、正文 ≤16 KiB、不可变）；每表截断触发器保护。
- F2 语义要点：控制面 5 个 mutation（create/update/lifecycle/visitor grant/revoke）走世界命令，要求 `perm_create_scene`（owner 隐式），与事实/回执同事务；数据面 enter/leave/heartbeat/message 校验世界分区 `ACTIVE(epoch)` 与 owner guard。进入需世界 `perm_enter_scene` 或访客 grant 的 enter 位；发言需世界 enter 或访客 speak 位；访客读面仅 view/enter 位允许单场景与消息，管理员列表需世界权限。心跳同命令同摘要重放返回原 presence 不推进代次；不同命令代次不匹配 `stale_lease`，过期 `lease_expired`；过期租约读面隐藏且参与者显示不在场；消息同键同摘要重放、异摘要/重复命令 `identity_conflict`；读面边界 1024 行 / 消息页 256 行且 256 KiB。REST 路由控制写 admin、数据写 reply、读 read；响应 JSON `state`（committed/present/left/recorded）与 `effect` 场景字段见 `src/api/src/server.cpp`。
- `src/memory/`（F3 scoped 引擎，依赖 `Oly::core`+`Oly::cell`+`Oly::world`+`Oly::lineage`）：`scoped_memory.hpp` 定义 `MemoryScope(tenant/world/owner/persona/session)`、稳定 `MemoryId`+不可变 candidate revision、版本化结构 v1（lexicon/subject/predicate/object/object_type）、有效/观测时间、confidence/importance/decay、独立 overlay 历史（accept/edit/merge/delete/pin_importance/restore）与双期望值 CAS、旧 32 字节指纹精确绑定、确定性 Q16.16 五信号评分、ASCII/CJK 词法 tokenizer 与 `replay_chain` 可见段；`scoped_memory_store.hpp` 定义 `ScopedMemoryStore` 端口及同源 `recall`/`explain`、scope 增量投影/rebuild/watermark。
- `schema/0019_memory_scopes.sql`：权威表 `memory_scopes`（单调 watermark）、不可变 `memory_revisions`/`memory_overlays`/`memory_legacy_bindings`/`memory_commands`（幂等命令快照）、可变 `memory_heads`（候选/覆盖 revision 单调、folded state 与最新 overlay 一致性触发器）与可重建投影 `memory_search_docs`/`memory_search_terms`/`memory_entities`/`memory_predicates`/`memory_index_meta`；所有 ID 使用 `oly_cell.id16`，权威表拒绝 UPDATE/DELETE/TRUNCATE，投影允许增量重建。
- `src/memory_pg/`：`PostgresMemoryStore` 实现 `ScopedMemoryStore`，有界连接池、migration 0019 门禁、scope/head 行锁、幂等 `memory_commands` 回执、候选/overlay CAS、精确 legacy 绑定、失效投影 `memory.index_stale`、只在受影响 memory 上重建 docs/postings、COMMIT 无确定回复返回 `memory.commit_unknown`；检索 SQL 先按完整 scope、可见 lineage 段、active state、valid/as-of 和结构/词项/实体/谓词 postings 过滤，再将行交给共享纯评分函数。
- F3 语义要点：`owner` 是认证主体，HTTP body/query 不提供 owner；同一 `MemoryId` 在不同 scope 独立；新候选不清除既有 overlay（保留 based-on revision）；同命令同摘要重放、异摘要 `memory.identity_conflict`；旧指纹只全 32 字节精确映射，冲突拒绝且不改写；删除/合并隐藏可恢复，merge target 必须同 scope；无谱系仅精确 session，有谱系用分叉切点/祖先段隔离；`recall` 与 `explain` 同源、同 watermark；陈旧投影 fail closed，重建只读权威、不调用模型/工具。REST 写 reply、读 read，`OLY_MEMORY_DSN` 显式 opt-in。
- `src/budget/`（F4 纯领域，依赖 `Oly::core`+`Oly::cell`+`Oly::world`）：`id.hpp` 定义 `BudgetPeriodId`/`BudgetNodeId`/`BudgetEntryId`/`BudgetReservationId`/`BudgetGrantId`、权限位 `read=bit0`、`allocate=bit8`、`spend=bit9`、`manage_periods=bit10`、`manage_grants=bit11`、`manage_owners=bit12`（owner 隐式、未知位拒绝）、unit/角色名/金额/委托深度边界；`budget.hpp` 定义 `(tenant, unit, period_no)` 账期与 `open→closing→closed` 状态机、预算树节点（tenant/world/principal/partition 及父子种类矩阵）、12 种不可变 `BudgetEntry`（四 delta + 四 after 快照，含 `transfer_out`/`transfer_in`）、`BudgetReservation`、角色/授权/owner 视图、`BudgetUsageView` 与 `BudgetPeriodReport`（entry_totals + reconciled）、`BudgetTransferResult`、预留审计页、16 个规范摘要（含 `digest_transfer_budget`）与 6 个确定性 ID（完整 `CommandKey` 域分离 SHA-256 前 16B、`budget_control_stream_id` 只依赖 tenant）；`budget_store.hpp` 定义 28 个方法的持久端口与 replayed 结果。
- `schema/0020_budget.sql`：8 张权威表 `budget_periods`、`budget_nodes`、不可变 `budget_entries`、`budget_reservations`、幂等 `budget_commands`、`budget_owners`、不可变 `budget_roles`、`budget_role_grants`；触发器保护账期状态机/revision 单调、树父子矩阵与总量不变量、分录快照一致与不可变、预留一次终态与不可删、回执/角色/owner 不可变、授权单向撤销与延迟级联守卫、最后 owner、全表截断守卫。`schema/0022_budget_transfer.sql`：扩宽 `budget_entries.kind` 约束接纳 `transfer_out`/`transfer_in`，新增 `budget_reservations_audit(tenant_id, unit, period_no, reservation_id)` 索引，无新表。
- `src/budget_pg/`：`PostgresBudgetStore` 实现 `BudgetStore`，有界连接池 1..16、migration 0022 门禁、确定性锁序 period → nodes（node_id 升序，`transfer` 一次锁定至多四个相关节点）→ reservations（reservation_id 升序）、幂等 `budget_commands` 回执（同命令同摘要重放返回当前 head + 原分录并 `replayed=true`）、`budget.commit_unknown`、业务时间统一 DB `wall_ms()`、有界 keyset 读面（含 `list_reservations`）、`usage` 与 `period_report` 对账（总账合计与逐节点 Σdelta/最新快照均等于 head 才 `reconciled=true`；SQL 溢出守卫返回 `budget.amount_overflow`）。
- F4 语义要点：账期 `open` 才允许授信/分配/划拨/预留，`closing` 停新预留但允许结算/释放，`close` 要求零在途预留并按策略只结转根节点未用余额到已存在的下一账期；树恒有 `limit = allocated_out + consumed + reserved + available`、`Σ子≤父`，分配/回收/根降级/划拨只移动未用额度（回收上限 = 可用余额），绝不回退已分配、已消费或在途预留；`budget.transfer` 两端必须非根、不同且无祖先重叠，同父净零、跨父双父行移动，`transfer_out`/`transfer_in` 分录序号 0..3；`reserve→settle(actual≤reserved)/release` 一次结清，异摘要 `budget.identity_conflict`；首 owner 由首个 `open_period` 引导，租户预算角色/授权固定 role revision、委托深度 ≤8、撤父级联后代、最后 owner 不可移除，撤权/到期即时失权（无预算≠无限）；治理写 admin、预留/结算/释放 reply、划拨 admin、读 read，`OLY_BUDGET_DSN` 显式 opt-in 且未配置 fail closed 为 `budget.unavailable`；与固定费用/受理额度/authority provision 各自权威、不双记。
- `src/timeline/`（F5 纯领域，依赖 `Oly::core`+`Oly::cell`+`Oly::world`+`Oly::lineage`）：`id.hpp` 定义 `TimelineCutId`/`TimelinePinId`、深度上限 8、切点 schema 版本与分页边界；`timeline.hpp` 定义 `TimelineScope(tenant, world)`、`TimelineNode`（session/parent/fork_offset/canon/committed_seq/depth/sandbox/sealed/revision）、`TimelineCutpoint`（cut_seq/canon/schema_version/digest/pin_count）、`TimelineChain`、8 个 mutation 请求与结果、5 个读查询、8 个规范摘要、切点/pin 确定性 ID、严格前进水位与 `cut_seq ≤ committed` 校验、`build_timeline_chain`（根→叶、父链/offset/深度/作用域一致、≤9）与 `build_lineage_from_chain`（转换为纯 `lineage::Lineage`）；`timeline_store.hpp` 定义 13 个方法的持久端口。
- `schema/0021_timeline.sql`：可变 `lineage_sessions`（根/子形状、深度、父链、`fork_offset ≤ parent.committed_seq`、水位严格前进、封存单向、身份列不可变）与不可变 `lineage_cutpoints`、追加式 `lineage_cut_pins`（一次性 release）、幂等 `lineage_commands`；触发器/截断守卫保护切点与 pin 不可变、封存不可复活、根不可丢弃。
- `src/timeline_pg/`：`PostgresTimelineStore`（有界池、migration 0021 门禁、锁序 sessions→cutpoints→pins→回执、递归子树封存、切点/pin 并发、keyset 读面、DB 时钟、`timeline.commit_unknown`；重放返回当前 head + 原证据 `replayed=true`）。
- F5 语义要点：谱系为 `(tenant, world)` 内会话图，fork 只引用父已提交前缀，`advance` 严格前进（重复当前值的新命令 `timeline.watermark_invalid`）；`sandbox` 为草稿分支，`discard` 递归封存分支与后代且根不可丢弃，`rollback(source, to_seq)` 从更早切点追加新分支、原线不改写；切点固化已提交前缀且不可变，pin/release 为追加式保留证据；记忆 `recall/explain?include_ancestors=1` 从持久谱系重建 `lineage::Lineage`，切点前祖先可见，切点后父新增、旁支、跨 owner/persona 均零泄露，未配置时 fail closed 为 `timeline.lineage_unavailable`；`OLY_TIMELINE_DSN` 显式 opt-in。
- `src/director/`（F5+ 纯领域，依赖 `Oly::core`+`Oly::cell`+`Oly::world`+`Oly::timeline`）：`id.hpp` 定义 `DirectorInjectionId`/`DirectorRecallId`、倍率边界（16384..1048576 Q16.16，默认 65536）、步数 1..16、注入正文 UTF-8 ≤16 KiB 无控制字符、reason 可空 printable ASCII ≤256、分页 1..256；`director.hpp` 定义 `DirectorMode(running/paused_autonomy/paused_full)`、`DirectorInjectionKind(narration/ambient)`、`DirectorScope`、`DirectorState`（initialized/revision/mode/rate/steps_issued/injections_total/recalls_total/时间戳）、`DirectorInjection`/`DirectorRecall`、6 个 mutation 请求与结果/3 个读请求、`director_injection_id_for`/`director_recall_id_for`（完整 `CommandKey` 域分离 SHA-256 前 16B）、6 个规范摘要、请求/结构校验、`initial_director_state` 与单步纯状态转移；`director_store.hpp` 定义 9 个方法的 `DirectorStore` 端口。
- `schema/0023_director.sql`：`director_states`（每会话 head，FK `lineage_sessions ON DELETE RESTRICT`）、不可变 `director_injections`、`director_recalls`、幂等 `director_commands`（结果种类/ID 一致 CHECK）；10 个触发器保护状态行删除拒绝、身份/创建时间不可变、revision 单调 +1、更新时间单调、模式合法迁移、计数器不回退、会话存在且未封存、召回目标 ≤ `committed_seq`、三张追加表 UPDATE/DELETE/TRUNCATE 拒绝与全表截断守卫。
- `src/director_pg/`：`PostgresDirectorStore`（有界池 1..16、migration 0023 门禁 + 4 表检查、锁序世界 `FOR SHARE` → 回执 → 会话 `FOR UPDATE` → 状态/注入/召回/回执、权限 `perm_director`/`perm_read_world`、生命周期 frozen/archived 拒写、封存拒写但读/重放可用、未初始化读不物化行、keyset 读面、DB `wall_ms()`、`director.commit_unknown`；重放返回当前 head + 原证据 `replayed=true`）。
- F5+ 语义要点：导演作用域 `(tenant, world, session)` 绑定既有时间线会话；`step` 仅暂停态、`paused_full→paused_autonomy` 非法、`resume` 回 `running`；注入按会话 seq 递增、召回目标必须已提交且唯一（`director.already_recalled`/`director.target_not_committed`），注入/召回不可变追加且不删事实/不改水位；世界写要求 `perm_director`、读要求 `perm_read_world`；服务层 `director_control_resource` 域分离派生（非 Cell 流），未配置存储 fail closed `director.unavailable`/`cell.unsupported`；HTTP `GET|POST .../timeline/sessions/{session}/director[/injections|/recalls|/pause|/resume|/step|/rate|/inject|/recall]`，写 admin、读 read，`OLY_DIRECTOR_DSN`/`OLY_DIRECTOR_POOL_SIZE`（默认 4，1..16）opt-in；响应 `state=paused|resumed|stepped|rate_set|injected|recalled`，首次 201、重放 200。
- `scripts/` 兼容：迁移 23 后 `provision_postgres_runtime_role.py` 要求 0023 迁移行；权威 `memory_revisions/overlays/legacy_bindings/commands`、`budget_entries/budget_commands/budget_roles`、`lineage_cutpoints/lineage_commands` 与 `director_injections/director_recalls/director_commands` 只授 SELECT/INSERT，`memory_scopes/heads`、`budget_periods/nodes/reservations/role_grants`、`lineage_sessions/lineage_cut_pins` 与 `director_states` 授 SELECT/INSERT/UPDATE，可重建投影表授 SELECT/INSERT/UPDATE/DELETE；DELETE 例外仅 `world_owners`、`scene_presence`、5 张记忆投影表与 `budget_owners`（4 张导演表全部无 DELETE/TRUNCATE）。`verify_postgres_logical_backup.py` 预期迁移 1–23 与 5 张场景 + 11 张记忆 + 8 张预算 + 4 张时间线 + 4 张导演表（fixture 验证空表）；运行脚本单元/真实 PG 测试记录见 09。
- 旧路径与兼容：旧会话/身份/记忆/配额/计费模块仍独立存在；不要用世界/场景切片破坏旧接口。所有新模块遵循 `Result<T>`/`err(...)`/`unexpected(...)` 风格，C++20 零新依赖，`/W4 /WX` 无警告。

## 5. 协作与提交纪律

- 用户要求：按项目实际需求与最初哲学决策；不合理旧实现可优化但必须显式、兼容、有测试；实现不因量降质；充分并行子 agent；**及时本地提交但不推送**；保持统一性与完整性。主会话可只派发任务，负责接口协调、审查、构建、测试、文档、提交。
- 并行子 agent 必须明确文件所有权，避免同时改同一文件/构建目录；完成后报告改动、接口、验证结果和偏差。主会话统一编译、修复集成、提交。
- 提交前检查 `git status --short`/`git diff`，只暂存本批相关文件；提交信息沿用 `feat(scope): ...`/`docs: ...`。测试/文档更新要与实现一并提交；验证记录写入 `docs/09-continuous-development.md`，设计决策写入 `docs/07`/`08`。
- 不把组件测试通过写成阶段完成；不宣称未运行/跳过（SKIP）/未注入的故障通过；未实测性能不写具体加速数字；不向外推送、部署、发布。
