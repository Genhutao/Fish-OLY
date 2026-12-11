# OLY 世界引擎 · 服务器端

用会话搭建世界，让每个角色按自己的设定在其中自主生活、社交与演绎。客户端是独立工程，本仓库的 **API 契约是第一交付物**。会话历史可按事实流重放；权限、配置和计费的权威与持久边界分别定义。

## 文档

| 文档 | 内容 |
|---|---|
| [01-architecture.md](docs/01-architecture.md) | 现行架构与历史约定，不约束目标实现 |
| [02-runtime.md](docs/02-runtime.md) | 当前运行时、接口、模式与已知限制 |
| [03-decisions.md](docs/03-decisions.md) | 决策与实施记录；历史决策可被新契约替代 |
| [04-engineering.md](docs/04-engineering.md) | 工程与验收；区分现行门禁和目标要求 |
| [05-memory.md](docs/05-memory.md) | 记忆现状与稳定身份、版本化结构、增量重建目标 |
| [06-scale-architecture-audit.md](docs/06-scale-architecture-audit.md) | 历史基准、成本证据与本轮静态校正 |
| [07-vnext-architecture.md](docs/07-vnext-architecture.md) | **目标架构契约**：C-ID～C-EVOLVE、事务、恢复、任务、分区与运维（未实现） |
| [08-development-roadmap.md](docs/08-development-roadmap.md) | **当前路线**：N0–N5；旧 P 系列保留作历史记录 |

文档使用顺序：07 定义目标契约，08 定义实施依赖；01–06 描述现状和历史证据。待验证选型、历史基准与设计目标均不代表已完成能力或 SLA。

源码注释中的 `NN §X` 是按上述文档内保留的原章节编号定位（例如 `01 §2` = 01-architecture.md 的第 01 章第 2 节）。

## 仓库布局

```
oly-engine/
├── docs/                 现行设计、工程验收与 VNext 目标架构
├── src/
│   ├── core/             ULID / 强类型 ID / SHA-256 / CRC-32C / Result
│   ├── codec/            规范二进制编码
│   ├── events/           事件包络：命令/事实两域、哈希链
│   ├── logdb/            段存储：组帧、CRC、滚动、尾读
│   ├── exec/             执行内核：loop 池、轮式调度、两车道队列、计算池
│   ├── domain/           领域内核：主体/卡片/会话/权限 + 权威注册表
│   ├── identity/         身份分片：单写者 + 原子快照 + 谱系
│   ├── session/          会话运行时：准入/估分/提示板/决策/记忆/重放
│   ├── memory/           长期记忆：候选 × 覆盖 × 结构化 × 召回
│   ├── config/ / quota/  配置面 / 配额
│   ├── gateway/          模型网关：优先级车道、预留结算、熔断
│   ├── api/              REST + WS：鉴权、命令受理、流订阅
│   ├── lineage/          会话谱系：fork / discard / 父链重放
│   └── app/              oly / oly-server 可执行入口
└── tests/
    ├── unit/             各模块单元测试
    ├── gate/             门禁：模块三态、锁白名单、线程预算
    └── golden/           黄金回放与 e2e（确定性断言）
```

模块是独立静态库 target（`Oly::core` …），依赖单向，由 CMake 强制。

## 构建与测试

依赖走 vcpkg 清单（`catch2`、`boost-asio/beast/json`、`spdlog`）。在 VS x64 Native Tools 命令行中：

```bat
set VCPKG_ROOT=D:\Player\VS\vcpkg
cmake --preset win-debug
cmake --build --preset win-debug
ctest --preset win-debug
```

Linux：`cmake --preset linux-debug && cmake --build --preset linux-debug && ctest --preset linux-debug`。

Boost 是主构建硬依赖；启用测试（默认）时缺少 Catch2 3 会在配置阶段失败，只有显式 `-DOLY_BUILD_TESTS=OFF` 才允许无测试构建。验收前用 `ctest --preset win-release -N` 确认测试已注册。预设见 `CMakePresets.json`；默认警告即错误。PostgreSQL/libpq 是可选依赖：找到时编译 `src/cell_pg` 集成测试，设置 `OLY_PG_DSN` 后才实际连接数据库，否则用例显式 SKIP。

## 当前状态

- 现行版本已支持同进程会话迁移和跨节点交接；后者不是带写权栅栏的生产 HA。身份多片仍暂缓。开放与生态范围见 [03-decisions.md §22](docs/03-decisions.md)。
- 后续开发按 [架构契约](docs/07-vnext-architecture.md) 和 [N0–N5 路线](docs/08-development-roadmap.md) 收敛为稳定分区、单一生产提交协议、可驱逐执行缓存与持久任务。**N0 已完成并验证**：完整强类型身份（快照 v5）、Cell 事务契约与 schema、命令身份，以及真实 PostgreSQL CellStore 适配器。N1 服务纵向切片进行中。
- PostgreSQL 适配器通过 8 个真实事务集成用例（admit/commit/lookup/history/authority、配额、ACL 撤权、版本/epoch 拒绝、COMMIT 断连 `UnknownCommit`）。它只声明本机 `local_flush`，不构成生产 HA；连接池、COMMIT deadline 与 HA 证据仍待验证。
- 已修复：完整身份比较、统一写入背压与 fail-stop、配置原子发布、可回滚启动、Windows 端口占用检测、回执窗口部分边界。仍待修复：回执 claim 终生上限、全史恢复与拓扑耦合等，见 [静态限制校正](docs/06-scale-architecture-audit.md#static-limits)。
- 全量回归由 CTest 运行 16 个独立分片（单测、黄金回放、门禁和 PG 集成）；分片默认串行。最新用例及断言数以本次运行输出为准。
- 性能基线与 CI 闸门见 [04-engineering.md](docs/04-engineering.md)。
