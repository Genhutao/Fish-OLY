# 21 · 开发排期（2026-12-04）

> 依据：评审稿 v0.2（B1–B6）+ `docs/20` 评审意见 + 代码实测。
> 纪律：纯测试项优先（零生产风险）；需要新读面/新端点的项排后；
> 产品语义决策项先拍板再写码。每项都有可执行验收（正向 + 反向）。

## 已完成（本轮）

| 批次 | 内容 | 提交 |
|---|---|---|
| R20 | sandbox 执行契约：Decision 载荷下传 + confine_path | `b50a74d` |
| — | 压缩摘要按完整轮截断 | `cc859de` |
| R21 | 覆盖层字段级叠加 + 显式 Restore（B4 主体） | `570df79` |

## Wave A · 记忆质量与运维闭环（零生产风险，先做）

| 序 | 项 | 前置 | 验收 |
|---|---|---|---|
| ✅ A1 | REST restore 的 e2e 断言（state 三态） | 无 | 已完成 `4d64ee5`：edit/delete/restore → state 三态；读面改用生效值 |
| ✅ A2 | B3 评测集扩展：分题型 + 近义改写不硬卡 | 无 | 已完成 `5a23b31`：lexical 24 条 / silence / paraphrase 只记录 |
| ✅ A3 | 质量指标函数共用 | A2 | 已完成：`support/memory_eval.hpp` 共用；limit=5 口径用例 + 反向验证 |

> A2 的形态按 `docs/20 §3.2`：**否决** jsonl 读文件（CI 无路径依赖），
> 语料编译进测试；**否决** "近义改写硬卡"（会逼出违反可重放的向量路）。

## Wave B · 记忆结构化（中风险，分两阶段）

| 序 | 项 | 前置 | 验收 |
|---|---|---|---|
| B1 ✅ | `S\|P\|O` 谓词词表 + 发布期派生索引（只读投影） | A2 | 已完成：`memory/fact_shape.hpp` + `View::as_of/entries_with_entity/latest_by_sp`；召回名次逐位不变（全量绿），新实体/谓词查询命中；反向：索引忽略失效链 → V2 断言红 |
| B2 | `by_entity` 泛化为 `by_(S,P)`，不加第 4 路 — **暂缓** | B1 | 前置缺失：查询侧谓词词表不存在（词表是英文标识，中文查询无法匹配；加别名表属 canon 数据，违反 A3）。且实体名 ≥2 字时查询含实体名 ⇒ 内容含同名 ⇒ 二元组必重合 ⇒ 词法路已命中，结构路**不新增命中**，只收窄提案集。→ 待 U4（词表只在代码）拍板后随别名契约一起做 |
| B3 | D4 删除沿 supersedes 传播（tombstone）决策 + 实现 | **产品拍板** | 删主题后滚动残窗不再复活；不传播则文档明写界限 |

> 结构是**读时投影**，不写回候选、不改指纹、不加事件——这是"不新增第二真相源"的落点。
> B1 实施记录：谓词词表是**代码常量**（A3）；未登记谓词保守沿用"取代"旧语义（词表职责是显式豁免
> multi，不是重新发明默认值）；结构读面强制带 persona + 在座主体（N4 零泄露，比 `docs/19 §4.3`
> 里的 `as_of(S,P,at_seq)` 签名更严——结构查询不得成为绕过作用域的旁路）。

## Wave C · 读面（需新端点，成本中）

| 序 | 项 | 前置 | 验收 |
|---|---|---|---|
| C1 ✅ | B6 配额水位只读 + `degraded_reason` | 无 | 已完成：`Ledger::levels()` + `GET /v1/quota` + `OLY_QUOTA_*` 装配；反向：读面常数化 → 6 条断言按预测红 |
| C2 ✅ | B5 explain 读面 | 无 | 已完成：`session::explain_command`（纯函数折叠）+ `GET /v1/sessions/{sid}/explain`；反向：伪造"字段已解出" → 用例按预测红 |
| C3 ✅ | 世界键 derive（`world_ref` 零赋值） | C1 | 已完成：`world_ref_of` 从 canon 派生（`docs/09:31` 已定义「世界 = 同 canon 会话族」）；同 canon 共享 / 换 canon 换世界 / 空 canon 旁路 / 显式注入优先，四判据各有断言；反向：撤派生 → `!(wa.is_nil())` 按预测红 |

> C2 实现形态（结构决策的结论）：解释**不是另存调试日志**，而是把事件流按 `command_id`
> 聚合解码——`decision.recorded`（14 字段，尾部追加字段可缺）/ `presence.mode_changed`
> （mode + reason + virtual_tick）/ `cmd.denied`（reason）。三条纪律：
> ① 只读事件流，不碰会话 loop 私有态（`last_trace` 是当前拍私有，跨线程读即竞争）；
> ② 字段缺失必须显式标 `has_outcome_fields=false`，否则读端会把"缺失"当成
> "error_class=0 成功、换号 0 次"——那是编造；
> ③ `since/limit` 扫描窗口必须回传 `truncated`，让"没扫到"与"什么都没发生"分得开。
> 未做：按 seq/tick 的审计式全流 dump（那是审计工具，不是读面）。

> C1 取证结论（此前排期低估）：配额**从未被实例化**——网关 `Gateway(provider, caps, ledger)` 与
> 准入 `Deps::quota_consume` 都有完整实现，但生产永远传 `nullptr`，等于配额面不存在。
> 本次补齐：`OLY_QUOTA_{RATE,BURST,CAP,WINDOW_MS,WORLD_CAP,WORLD_WINDOW_MS}` → 装配 Ledger
> → 网关（唯一写侧，预留-结算）+ 会话准入（**只读水位**早退，绝不 reserve：会话 loop 多写者
> 会与网关竞争）+ `GET /v1/quota` 读面。默认不配置 = 旁路，既有行为不变。
> 时钟域：读面与准入共用 `Server::quota_now_ms()`（自启动的毫秒，与会话拍域同基准），
> 不各自取时钟——两处不同源会让"窗口重置时刻"与"实际窗口起点"分叉。

> 实测：explain / quota 读面当前**都不存在**（`grep` 零结果）。评审稿把 B5/B6
> 估为"低风险"低估了——它们不是挂载，是新建读面。

## Wave E · 收尾（不需要产品决策的剩余项，2026-12-05 全部落地）

| 序 | 项 | 前置 | 验收 |
|---|---|---|---|
| ✅ E1 | P1 首读尾读：`SegmentStore::read_tail`（按批次索引倒走） | 无 | `test_logdb` 尾读用例：不限类型 / 类型过滤 / `before_seq` 排他 / 预算耗尽 / 重开后一致，与 `read_range` 全量切片逐位对比 |
| ✅ E2 | P4 cmd 清扫摊平（不再全表 `erase_if`） | 无 | 队首未过期且未超容 → 一次 find 就返回；超容/过期才按预算淘汰 |
| ✅ E3 | L4 剩余：writer `group_max` 参数化 | 无 | `OLY_WRITER_GROUP_MAX`；与 `capacity` 解耦（背压面 vs 批面） |
| ✅ E4 | R4 配置字段映射唯一点 + 台账用例 | 无 | `apply_effective_values` + `test_values_mapping`（每个 Values 字段拿到自己的行为落点） |
| ✅ E5 | R5 upcaster 淘汰窗口（判据 + 取证点） | 无 | 头注写清判据/动作；load 命中旧版发 `session.snapshot.upcast` WARN |
| ✅ E6 | R9 零调用 `*_name()`（6 个）清理 | 无 | 全仓 `grep` 零引用；所属模块（artifact/schedule/seam）生产零消费者 |
| ✅ E7 | R10 记忆册落盘（启动加速） | 无 | `test_memory_persist`（往返/导出指纹/采用后名次/坏文件） + `test_memory_dump_recover`（重启后册不变、挂驱动只提交 ≤1 条、续写后残窗不并存） |
| ✅ E8 | 记忆写者成组发布（O(N²) → O(1)） | 无 | 一次排空再 publish；`published()` 计数语义不变（现有用例 `>=1` 仍绿） |
| ✅ E9 | 异步 tick 记忆面同构（生产路径） | E7 | `test_async_tick_memory` 走 `co_await async_on_tick`：异步路径同样 `mem submit/publish`；真实服务端冒烟停机落盘 `mem.bin` |
| ✅ E10 | `Server::stop()` 幂等 | 无 | 显式 stop + 析构重入只收尾一次；冒烟日志 `mem dump saved` 只出现一次 |
| ✅ E11 | 调查暴露缺陷收口：事件协议统一 / 撤回帧 / 静默丢 | 无 | docs/04 事件表按代码订正；WS 下发 `message.recalled{target_seq}`（`test_event_projection`）；`shard.cpp` 路由失配改限流 WARN；01/05 迁移承诺更新 |

三个真缺陷是在做 E7–E10 时顺手挖出来的（都是"没人跑过就没人发现"型）：

1. **MemoryWriter 逐条 publish** → 启动期 N 个会话各一次整册重制。不是"优化余地"，而是 O(N²) 的崩塔形曲线。
2. **`covered_seq` 必须同时看 `last_seq`** —— 重提刷新会把 `last_seq` 推到 `observed_seq` 之后，
   只看 `observed_seq` 会把"已折到位"误判为"没折完"。
3. **异步 tick 与同步 tick 分叉**（E9）—— 记忆增量只挂在同步路径上，生产走异步路径时
   记忆面永久静默。这暴露出一条通用纪律：**同语义的同步/异步双路径必须有共享前缀或
   对拍用例**，否则"测试全绿"只证明其中一条活着；本次用"两路径逐字同构 + 异步专项用例"收口。

## Wave D · 架构前置（最重，最后）

| 序 | 项 | 前置 | 验收 |
|---|---|---|---|
| D0 | **身份域运行期写入协议**（identity shard 受理 CreateSessionCmd → 发布快照） | 架构裁决 | 运行时建会话不被 `domain:frozen` 拒绝；主表归属明确 |
| D1 | 运行时创建会话的异步编排（API post → shard loop → 回调） | **D0** | 端点可在运行期建会话并等待结果 |
| D2 | lineage fork 接线（fork / 父链重放 / 谱系读面 / discard） | D1 | 子会话继承父链历史；兄弟支隔离；记忆过滤 |

> **D1 取证修正（比原排期估的更深）**：`DomainRegistry::create_session` 在
> `identity_frozen_` 为真时直接返回 `domain:frozen`，而引导装配后一律冻结（F2 的设计）。
> 所以"缺 REST 入口"只是表象——真前置是**身份域运行期写入协议**（D0）：
> 会话主表归谁、身份分片如何受理并广播快照、与注册表冻结纪律如何共存。
> 这是跨域编排 + 主表归属重裁决，不能作为"一批小活"推进。

> lineage 模块实现完整（163 行 + 195 行测试）；决策时生产零引用，缺的不是 fork 算法，
> 是"运行时动态建会话"的编排。D1 不做，fork 无附着点。D1/D2 均已完成，lineage 已 Wired。

## 依赖图

```
A1 ─────────────┐
A2 → A3 ────────┼→ B1 → B2
B3(决策) ───────┘
C1, C2（独立）
D1 → D2
```

## 本轮执行顺序

A1 → A2 → A3 →（视情况）B1 第一阶段。
（2026-12-05：A/B1/C1–C3/E1–E11 全部落地；D0/D1/D2 按 `22-decisions.md` 已敲定并完成；
L1 暂缓、L3 有触发条件，B2/B3 待触发。完整清单与决策结果见 `22-decisions.md`。）
