# OLY 世界引擎 · 服务器端

以事件流为唯一真相的世界引擎：用会话搭建世界，让每个角色按自己的设定在其中自主生活、社交与演绎。客户端是独立工程，本仓库的 **API 契约是第一交付物**。

## 文档

| 文档 | 内容 |
|---|---|
| [01-architecture.md](docs/01-architecture.md) | 系统架构：公理、线程模型、单写者域、领域对象、事件与存储 |
| [02-runtime.md](docs/02-runtime.md) | 运行时子系统：自治、网关、配置、配额、API、导演、技能、BYOM |
| [03-decisions.md](docs/03-decisions.md) | 决策结果与状态；§22 保留全部未完成规划（触发条件、执行形态、验收标准） |
| [04-engineering.md](docs/04-engineering.md) | 工程纪律、执行契约、阻塞规则、性能基线、测试体系 |
| [05-memory.md](docs/05-memory.md) | 记忆系统：候选 × 覆盖 × 结构化 × 召回 × 重建 |
| [06-scale-architecture-audit.md](docs/06-scale-architecture-audit.md) | 规模架构审计：设计意图与实现的脱锚、内存崩溃根因与不妥协的高性能重构提案（审计/提案态，未落地） |

源码注释中的 `NN §X` 是按上述文档内保留的原章节编号定位（例如 `01 §2` = 01-architecture.md 的第 01 章第 2 节）。

## 仓库布局

```
oly-engine/
├── docs/                 5 篇成品技术文档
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

无 vcpkg 依赖时 core/codec/events/logdb/app 仍可构建（tests 自动禁用）。预设见 `CMakePresets.json`；警告即错误（`/W4 /WX`、`-Wall -Wextra -Wpedantic`）。

## 当前状态

- 架构 D0（身份主表归属）/ D1（运行时建会话）/ D2（lineage fork）已完成；L1 会话迁移否决、L3 身份多片暂缓。未完成规划（M2 开放 / M3 生态 / 触发式决策）见 [03-decisions.md §22](docs/03-decisions.md)。
- REST + WS API、导演命令、explain、配额、沙箱执行契约、记忆结构化与册落盘全部接线。
- 全量测试：**391 用例 / 22,297 断言全绿**，含黄金回放与门禁反向验证。
- 性能基线与 CI 闸门见 [04-engineering.md](docs/04-engineering.md)。
