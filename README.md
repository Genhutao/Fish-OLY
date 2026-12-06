# OLY 世界引擎 · 服务器端

用会话搭建世界，让每个角色按自己的设定在其中自主生活、社交与演绎。客户端是独立工程，本仓库的 **API 契约是第一交付物**。会话历史可按事实流重放；权限、配置和计费的权威与持久边界分别定义。

## 文档

| 文档 | 内容 |
|---|---|
| [01-architecture.md](docs/01-architecture.md) | 系统架构：公理、线程模型、单写者域、领域对象、事件与存储 |
| [02-runtime.md](docs/02-runtime.md) | 运行时子系统：自治、网关、配置、配额、API、导演、技能、BYOM |
| [03-decisions.md](docs/03-decisions.md) | 决策结果与状态；§22 保留全部未完成规划（触发条件、执行形态、验收标准） |
| [04-engineering.md](docs/04-engineering.md) | 工程纪律、执行契约、阻塞规则、性能基线、测试体系 |
| [05-memory.md](docs/05-memory.md) | 记忆系统：候选 × 覆盖 × 结构化 × 召回 × 重建 |
| [06-scale-architecture-audit.md](docs/06-scale-architecture-audit.md) | 现行架构的规模成本、历史取证边界与候选改造 |
| [07-vnext-architecture.md](docs/07-vnext-architecture.md) | VNext 目标架构：分区事务、按需执行、有界异步、故障契约与功能超集验收（未实现） |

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

Boost 是主构建硬依赖；仅缺 Catch2 时会禁用测试。验收前用 `ctest --preset win-debug -N` 确认测试已注册。预设见 `CMakePresets.json`；默认警告即错误。

## 当前状态

- 现行版本已支持同进程会话迁移和跨节点交接；后者不是带写权栅栏的生产 HA。身份多片仍暂缓。开放与生态范围见 [03-decisions.md §22](docs/03-decisions.md)。
- 新实现的异步、确认与恢复契约见 [VNext 架构](docs/07-vnext-architecture.md)。现行实现与目标架构不作等同承诺。
- 全量测试由 CTest 注册为 `oly.all`，包括单测、黄金回放和门禁反向验证；最新用例及断言数以本次运行输出为准。
- 性能基线与 CI 闸门见 [04-engineering.md](docs/04-engineering.md)。
