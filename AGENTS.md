# AGENTS.md · oly-engine 协作与构建记忆

本文件给后续 agent / 会话快速恢复上下文。权威设计仍以 `docs/07-vnext-architecture.md`、`docs/08-development-roadmap.md`、`docs/09-continuous-development.md` 为准；本文只概括最常用的事实、路径与纪律。

## 1. 项目与当前方向

- 项目：`D:/Administrator/桌面/OLY/oly-engine`，C++20，CMake + Ninja，MSVC `/W4 /WX`，Boost.Asio/Beast/JSON，Catch2 3，PostgreSQL 18/libpq，OpenSSL，spdlog/fmt。
- 分层：API/HTTP/WS → `api::CellGateway` → `app::CellServiceGateway` → `cell_svc::CellService` → `PostgresCellStore` → PostgreSQL；旧会话引擎（`domain/identity/session/memory/lineage/visit/quota/billing`）仍存在，新持久主线是 Cell/PostgreSQL。
- **2026-12-18 方向重排**：停止在窄正确性/可恢复性故障窗口继续扩张；优先功能架构主干。见 `docs/07-vnext-architecture.md` §8.1.1/§8.1.2、`docs/08-development-roadmap.md`：
  - **F1 当前**：一等 World + 版本化 RolePolicy + Grant/委托/权限/owner 保护 + 生命周期，落在 Cell 流/事务/回执/epoch/ACL 底座。
  - F2 场景/共处/在场租约；F3 记忆作用域与检索；F4 预算会计/治理/权益；F5 持久导演/时间线/分叉。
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
  常用目标：`oly_tests`、`oly-server`、`oly-task-worker`、`oly-provision`、`oly-cell-bench`；只改库时可先构建对应 `Oly::*` target（如 `oly_cell_pg`、`oly_cell_svc`、`oly_world`）再构建 `oly_tests`。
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
- `CMakePresets.json` 定义 `win-debug/win-release/linux-debug/linux-release`；默认 `OLY_WARNINGS_AS_ERRORS=ON`、`OLY_BUILD_TESTS=ON`、`CMAKE_EXPORT_COMPILE_COMMANDS=ON`。Boost 与 Catch2 是硬依赖；PostgreSQL/libpq 可选（找不到则 `cell_pg` 跳过）。

## 3. 测试运行

- 测试可执行文件：`build/win-release/tests/oly_tests.exe`（Catch2）。运行前需让 DLL 可被加载：
  ```bash
  export PATH="$PWD/build/win-release/tests:$PWD/build/win-release/vcpkg_installed/x64-windows/bin:/c/Program Files/PostgreSQL/18/bin:$PATH"
  build/win-release/tests/oly_tests.exe "[world]" -r compact
  ```
  常用 tag：`[integration]` 需要数据库的分片、`[integration][api][cell]`、`[integration][cell_pg]`、`[world]` 纯领域、`[cell_task_fee]`、`[expiry]`、`[pricing]` 等。
- 真实 PostgreSQL 测试：必须显式设置 `OLY_PG_DSN`；未设置时测试 SKIP，不等于通过。专用测试库：
  `postgresql://postgres@127.0.0.1:55432/oly_continuous_test`
  （仅本机回环专用测试库；不得指向业务库或带真实密码的库）。故障注入测试还需要分别设置 `OLY_PG_DEADLINE_DSN`、`OLY_PG_POOL_DSN`，且只接受专用 `oly_continuous_test` 回环库；只设置 `OLY_PG_DSN` 不代表故障用例执行。
- 测试定位 schema 依赖环境变量：`OLY_SOURCE_ROOT=<repo>`、`OLY_PG_SCHEMA_FILE=<repo>/schema/0001_cell_kernel_v1.sql`（CTest 已配置；直接跑用例时可显式 export）。新迁移按序追加应用，测试内需自行检查 `oly_cell.schema_migrations` 候选名再应用缺失迁移；不要清空共享测试库既有表，使用随机 tenant/world/principal/partition 避免碰撞。
- PG 服务位置：端口 `55432`，本机集群数据目录历史上位于 `C:/Users/Administrator/AppData/Local/Temp/oly-pg18-43f470c1ea1e4c1fbee74388ff2383d0/data`（临时路径可能变化）。先用：
  ```bash
  'C:/Program Files/PostgreSQL/18/bin/pg_isready.exe' -h 127.0.0.1 -p 55432 -d oly_continuous_test
  ```
  若不可用，仅启动该专用临时集群，不修改系统服务或既有业务库：
  ```bash
  'C:/Program Files/PostgreSQL/18/bin/pg_ctl.exe' -D '<专用临时data目录>' -l '<server.log>' -o '-p 55432 -h 127.0.0.1' -w -t 60 start
  ```
- 测试节奏：日常用定向 tag/单个用例；阶段收口再跑 `[integration]`/相关分片或 CTest。不要每改一行就做完整回归。当前 CTest 为 16 个普通分片 + `oly.pg` + 独立 fail-stop 进程；默认串行。既有全量断言数很大，避免无意义的重复全量运行；但与本次切片直接相关的真实 PG/HTTP 用例必须实跑并记录结果。
- 世界/权限切片测试（F1）：纯领域 `tests/unit/test_world_domain.cpp`（`[world]`）；真实 PG `tests/unit/test_world_pg.cpp`（`[integration][cell_pg][world]`）；HTTP `tests/golden/test_world_api_pg.cpp`（`[integration][api][cell][world]`）。需要迁移 `schema/0017_world_roles.sql`（依赖 0001–0016 迁移行）。

## 4. 关键模块与当前 F1 设计摘要

- `src/world/`（纯领域，依赖 `Oly::core` + `Oly::cell`）：
  - `world.hpp`：类型与权限代数；`WorldId`、`GrantId` 强类型 ULID；世界控制流与 `WorldId` 共享 16 字节（`world_stream_id`）。
  - 权限位：`perm_read_world=bit0`、`perm_manage_members=bit8`、`perm_manage_roles=bit9`、`perm_manage_lifecycle=bit10`、`perm_manage_owners=bit11`、`perm_create_scene=bit12`、`perm_enter_scene=bit13`；未知/bit62/63 位拒绝。owner 隐式全部已定义世界权限。
  - 角色名：小写 ASCII 字母开头，`[a-z0-9_.-]`，1..64，`owner` 保留。`RolePolicy` 不可变 revision；授权固定 `(role_name, role_revision)`，可带 `extra_permissions`、过期时间；`grant_id_for(CommandKey)` 域分离 SHA-256 前 16 字节。
  - 委托：非 owner 需当前 `manage_members`、请求权限 ⊆ 当前有效权限、父授权剩余深度>0 且覆盖请求权限；`delegated_grant_bounds` 限制深度/剩余深度 ≤8；子过期不得晚于父；撤销父授权在同一事务递归撤销全部后代。
  - `codec.hpp`：`WorldEvent` / `WorldCommandEffect` 确定性二进制编解码（OLYW v1），畸形/截断/尾随拒绝。
  - `store.hpp`：`WorldStore` 端口（`world_create`、`world_commit`、`read_world`、`list_world_roles`、`list_world_grants`）。
- `schema/0017_world_roles.sql`：`oly_cell.worlds`（引 `stream_heads`，`partition_id = partition_v1(tenant, world_id)`）、`world_owners`、`world_roles`、`world_grants`；触发器保护角色/授权不可变、授权单向撤销、父链/深度/过期、最后 owner、世界生命周期 `active <-> frozen` 或 `-> archived`。`oly_cell.acl` 存世界流有效权限镜像。
- 世界控制流：`StreamKey{tenant, world_stream_id(world_id)}`，复用 `stream_heads/facts/receipts/inbox`、命令身份/摘要、分区 epoch 与幂等重放。世界命令来临时先 `admit` 再 `commit_world`（同事务另写规范化表与 ACL 镜像）；`world.created` 等事件入控制流事实。角色发布推进 `policy_revision`；授权/owner 变更推进 `acl_revision` 并更新镜像；生命周期变更推进 `policy_revision` + `state_revision`。为允许 frozen -> active，`frozen` 世界在 `stream_heads.lifecycle` 仍映射为 `active` 以便 `admit`，真正的冻结拒绝在 `worlds.lifecycle`/`commit_world` 判断；`archived` 才映射流生命周期 `archived`。
- `src/cell_svc/`：`world_service.hpp` 公开请求/结果类型；`CellService` 增加世界读写方法；实现签发身份/规范摘要/重试/UnknownCommit 映射，复用 `issue_for`/`digest_request`/`store.authority`/`store.admit`/`store.world_commit`。
- `src/api/` + `src/app/`：`api::CellGateway` 的世界方法必须保持**可选虚函数默认 unsupported**，避免破坏既有 fake gateway；`CellServiceGateway` 实现转换；HTTP `/v1/cell/worlds*`（创建/读取/角色/授权/撤销/owner/生命周期），世界写操作要求 admin service-token scope，读要求 read scope；返回 `state/replayed/tenant/world/stream/version/evidence/receipt` + `effect` 字段。
- 旧路径与兼容：旧会话/身份/记忆/配额/计费模块仍独立存在；不要用世界切片破坏旧接口。所有新模块遵循 `Result<T>`/`err(...)`/`unexpected(...)` 风格，C++20 零新依赖，`/W4 /WX` 无警告。

## 5. 协作与提交纪律

- 用户要求：按项目实际需求与最初哲学决策；不合理旧实现可优化但必须显式、兼容、有测试；实现不因量降质；充分并行子 agent；**及时本地提交但不推送**；保持统一性与完整性。主会话可只派发任务，负责接口协调、审查、构建、测试、文档、提交。
- 并行子 agent 必须明确文件所有权，避免同时改同一文件/构建目录；完成后报告改动、接口、验证结果和偏差。主会话统一编译、修复集成、提交。
- 提交前检查 `git status --short`/`git diff`，只暂存本批相关文件；提交信息沿用 `feat(scope): ...`/`docs: ...`。测试/文档更新要与实现一并提交；验证记录写入 `docs/09-continuous-development.md`，设计决策写入 `docs/07`/`08`。
- 不把组件测试通过写成阶段完成；不宣称未运行/跳过（SKIP）/未注入的故障通过；未实测性能不写具体加速数字；不向外推送、部署、发布。
