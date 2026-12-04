# 19 · 记忆结构化增强方案（可编辑性 × 可记忆性）

| 项 | 内容 |
|---|---|
| 文档状态 | **提案（Proposal）**，未落地 |
| 版本 | v1 · 2026-12-04 |
| 依据基线 | `oly-engine` HEAD `b50a74d`（取证时工作树干净；此后并行会话的改动与本提案无关） |
| 只读约束 | 本文不修改 `src/` 与 `tests/`；所有 file:line 为阅读取证 |
| 相关文档 | `02-domain-model.md §5`、`14-m2-engineering-plan.md §3`、`17-memory-persona-proposal.md`、`18-performance-concurrency-plan.md §5.6/§5.11/§5.12` |

> 标记约定：**【事实】**= 已逐行核对代码；**【推断】**= 由事实推导但未跑用例；
> **【待核实】**= 需要写用例或实测才能定论。**不确定项**集中在 §9。

---

## 0. 摘要（先给结论）

结构化不应表现为"给记忆条目加字段"，而应表现为**在不可变候选之上再叠一层纯派生投影**。
理由是我方记忆册**不落盘**（`docs/18 §5.6`「记忆是事实流的确定性派生，不单独持久化」），
候选条目 `LongTermEntry` 的唯一持久载体是**内容文本本身**——它同时是 `id` 的来源
（`src/memory/src/memory.cpp:218-226`，指纹 = `session ‖ source_seqs ‖ content`）。
因此任何"结构"若只存在于内存字段里，重启即丢；若写回条目，则破坏"删库重建逐位一致"。

本方案的核心三句话：

1. **结构 = 语法**：把"类型"落在 `Fact` 条目的 canonical 文本上（`S|P|O`），
   由**谓词词表（代码）**声明元数/基数/时态/取代策略；解析结果只在 `View` 发布期派生，
   **不写回条目、不进指纹、不新增事件**。
2. **可编辑性 = 字段级覆盖**：现行覆盖是"每条目一条 `Review`、latest-wins"
   （`memory.cpp:266-272`），这使 `Edit → Delete → Restore` **必然丢失人工修订**
   （§3.1，本文最重要的缺陷发现）。改为**位域覆盖（OverlayMask）**：每个 op 只写自己的位，
   `Delete` 置位、`Restore` 清位，修订文本仍在。
3. **可记忆性 = 复用第三路，不造第四路**：现有 `CandidateProposer` 钩子
   （`memory.hpp:151-155`）已经把"结构命中 → 豁免相关性闸 + `base/1000` 微调"
   这条语义钉死了（`memory.cpp:644-648`）。结构化只需把 `RelationIndex`
   （`src/relation/src/relation.cpp:58-70`）的 `by_entity` **泛化为 `by_(S,P)`**，
   不新增召回通道、不新增第 6 信号，因此既有名次逐位不变。

---

## 1. 现状取证（只列与本方案相关的）

### 1.1 数据模型

| 事实 | 位置 |
|---|---|
| 候选不可变；`kind ∈ {Fact, Summary, Episode}`，`Episode` 预留未用 | `memory.hpp:33-37`、`:50-84` |
| `valid` 是**流内 seq 域**的生效区间，右端开放 = 至今有效 | `memory.hpp:39-47` |
| 双时态：`valid`（有效时间）+ `observed_seq`（观测位点） | `memory.hpp:60`、`:69` |
| ADD-only 失效链：`supersedes` 单向，`superseded_by` 发布期派生 | `memory.hpp:63-70`、`memory.cpp:116-146` |
| 覆盖 = `vector<pair<ContentId, Review>>`，**每指纹一条** | `memory.hpp:188`、`:90-96` |
| `Review` 是**单个 op + 少量字段**（不是字段集合） | `memory.hpp:90-96` |
| 指纹只依赖 `session + source_seqs + content`（标签不入指纹） | `memory.cpp:218-226`、`memory.hpp:82` |

### 1.2 派生链（谁生成什么）

```
消息流 Msg[]
  ├─ reflect_memory()       确定性折叠 → Summary（importance 0.3、open valid）   memory_reflection.cpp:26-96
  ├─ extract_relation_facts 确定性 SPO  → Fact("A|mentions|B"、0.4)             memory_reflection.cpp:124-166
  └─ ReflectionHost         可选 LLM    → Fact(fact_text(S,P,O)、confidence)    reflection.cpp:165-200
        ↓ submit_candidates（单写者 MemoryWriter）
      Store: entries_（指纹序）+ overlays_（人工覆盖）
        ↓ publish()：整册重制 → View（grams_/fps_/postings_/succ_/dormant_）
        ↓ recall(persona, members, query, at_seq, limit, out, relation?)
      Recalled[]（含 provenance）
```

**【事实】** 记忆册不持久化；重启由 `rebuild_reflection` + `extract_relation_facts` 重算
（`session_runtime.cpp:310-335`）。**【事实】** LLM 抽取的 Fact **不在重放路径上**——
`ReflectionHost` 只 `submit_candidates`，未落事实（`reflection.cpp:196-202`）；
`reflection.hpp:13-18` 声称"抽取结果是已记录的外部输入"，但**当前代码没有记录动作**。
→ 记为 **D5（文档与实现不一致，见 §9 不确定项 1）**。

### 1.3 覆盖层的真实语义（本文的出发点）

**【事实】** `Store::review` 对同指纹是**整条替换**：

```cpp
// memory.cpp:266-272
const auto ov = std::lower_bound(overlays_.begin(), overlays_.end(), target, overlay_before_fp());
if (ov != overlays_.end() && ov->first == target) { ov->second = r; }   // ← 整条覆盖
else { overlays_.insert(ov, {target, r}); }
```

由此推得三个**真实缺陷**：

| # | 缺陷 | 证据 | 后果 |
|---|---|---|---|
| **D1** | `Edit → Delete → Restore` 丢修订 | `:269` 整条替换；`Review.content` 随 `Delete` 一起被覆盖 | 恢复后回到**原文**，"人工劳动永不丢失"在删除路径上不成立 |
| **D2** | `Edit` 与 `Pin` **互斥** | 同上（一条记录只装一个 op） | 先改文本再钉重要度 → 文本退回原文；两种人工劳动不能叠加 |
| **D3** | 读面无法表达"不召回的原因" | `server.cpp:886-902` 只过滤 `active_at`、只暴露 `reviewed` 布尔 | `Delete` 条与 `Merge` 被吸收条（`memory.cpp:552-555`）在列表里**看起来与正常条一模一样**；运营/前端无法区分"删了"、"并了"、"还在" |

> D1 直接决定评审稿 B4 的可行性：其验收判据"恢复后 id/分数/provenance 逐位一致"
> 在"删除前是 Edit/Pin"的情形下**不可满足**。详见 `20-review-response.md` R6。

### 1.4 结构化的现有半成品

**【事实】** 结构并非从零开始，已有三块可复用的地基：

1. **canonical 语法契约**：`relation::fact_text` 明确"三段不得含 `|`，空段不成文"
   （`relation.cpp:7-22`）；`parse_fact` 是同一个契约的逆运算（`relation.cpp:26-41`）。
2. **派生索引范式**：`RelationIndex` 从 `View` 整册重建，`rebuild()` 对同一册逐位同索引
   （`relation.hpp:29-40`）。
3. **取代裁决已有实现**：`find_supersede_target` 按 `(owner, persona, S, P)` 找链尾
   （`reflection.cpp:28-53`）——注意它是 **O(N) 全册扫描**，每条事实一次。

**【推断】** 因此结构化的正确形态是"把 1 的语法、2 的范式、3 的语义合并成一层"，
而不是发明新模型。

---

## 2. 结构模型

### 2.1 三条公理（准入条件，先立后做）

| # | 公理 | 违反后果 |
|---|---|---|
| A1 | **结构不写成条目字段**。`LongTermEntry` 一个字段都不加（`tags` 是既有例外）。 | 条目变成"派生 + 缓存"混合体，重建须同时重算结构，`fingerprint` 之外的隐式状态进入真相源 |
| A2 | **结构只从内容派生**。输入 = `content`（覆盖后生效文本），输出 = 只读投影。 | 结构一旦独立存储，就出现第二个真相源（S1） |
| A3 | **解析器版本是代码，不是数据**。词表/解析规则变更 → 全册重解析，**不回写历史**。 | 与 `docs/17 §3.3` 同一条教训：规则变了历史就分叉 |

> A3 与 P34「衰减永不写回」（`memory.hpp:72-75`）是同一个纪律的两种形态。

### 2.2 三层结构

```
L0  Entry          既有扁平条目（content + 元数据）                    不变
L1  FactShape      content 的解析结果（subject/predicate/object/otype） 只读、按需
L2  FactIndex      发布期派生索引（by_(S,P) / by_entity / shapes_）    View 私有
```

**L1 定义（不新增存储，仅结构体）**

```cpp
enum class ObjType : uint8_t { Entity, Time, Literal };
struct FactShape {
    std::string_view subject;
    std::string_view predicate;
    std::string_view object;
    ObjType otype = ObjType::Literal;
    bool parsed = false;     // false = 非 SPO 文本（Summary 的常态）
};
```

**L2 定义（`View` 私有成员，`publish()` 内构建）**

```cpp
std::vector<FactShape> shapes_;                          // 与 entries_ 下标对齐（alive 才有）
std::map<std::pair<std::string, std::string>,            // (subject, predicate)
         std::vector<uint32_t>> by_sp_;                  // 候选下标，升序
std::map<std::string, std::vector<uint32_t>> by_entity_; // 实体（S 与 O 双侧）→ 下标
```

- 只用 **alive** 条目（与 `grams_`/`fps_` 同纪律，`memory.cpp:393-398` 的 `if (!alive[i]) continue;`）
  → dormant 条目不为索引付成本，时间旅行时按需解析（§5.3）。
- 实体键是**字符串**而非 `PrincipalId`：`View` 不持有 registry
  （名字 → id 的映射在 `SessionRuntime` 侧，`relation_names(*sess,*registry)`，
  `session_runtime.cpp:322`）。**保持这个分层**，否则 View 与 registry 生命周期耦合。

### 2.3 谓词词表（代码常量，不是配置）

**【事实】** 现在只有 `mentions` 一个谓词（`memory_reflection.cpp:156`）。
**【推断】** 结构化缺的不是"实体识别"，而是**谓词语义未声明**——所以 `find_supersede_target`
只能对所有 Fact 一刀切按 `(S,P)` 取代，而 `mentions` 恰恰**不该**被取代（多次提及应并存）。

| 谓词 | 元数 | 基数 | 时态 | 取代策略 | 语义 | 现状 |
|---|---|---|---|---|---|---|
| `mentions` | 2 | multi | instant | **none** | A 在某条消息里提过 B | 已实现（`memory_reflection.cpp:156`），但**依赖"抽取器不设 supersedes"这一隐式约定**，不是词表声明 |
| `located_at` | 2 | single | state | by (S,P) | 角色当前所在 | 待建 |
| `met` / `not_met` | 2 | multi | instant | none | 会面成立 / 未见到 | 与评审稿 B1 联动 |
| `knows` | 2 | multi | state | none | 认识 | 待建 |
| `owns` | 2 | multi | state | none | 持有 | 待建 |
| `prefers` | 2 | single | state | by (S,P) | 偏好（O = 字面量） | 待建 |
| `promised` | 2 | multi | interval | none | 承诺（O = 事由） | 待建 |
| `conflict_with` | 2 | multi | interval | none | 冲突 | 待建 |

**词表元组语义**

- `cardinality = single` → 新事实对同 `(owner, persona, S, P)` **必须** `supersedes` 旧条
  （即把 `reflection.cpp:189-198` 的裁决从"LLM 抽取专属"提升为"词表驱动、所有抽取器共用"）。
- `cardinality = multi` → 不取代，多条并存，`as_of(S,P)` 返回集合。
- `temporal = instant | state | interval` **只用于解释与查询算子，不改变 `valid`**（见 §2.5 辨析）。

### 2.4 事件 / 属性 / 关系 / 时间如何同构表达

**【判断】** 不新增 `EntryKind::Event`。四类语义全部用 `Fact + 词表元数据` 表达：

| 概念 | 结构表达 | 例子 |
|---|---|---|
| 关系 | 二值 Fact，`O` ∈ 实体，multi | `小明|knows|小紅` |
| 属性 | 二值 Fact，`O` ∈ 字面量，single | `小明|prefers|喝浓茶` |
| 事件 | 二值 Fact，instant（时刻由 `observed_seq` 承载） | `小明|met|小紅` |
| 时间 | `valid`（有效区间）+ `observed_seq`（观测位点）+ `as_of()` 算子 | 见 §5.1 |

理由：`EntryKind` 三值已在多处被穷举（`memory.cpp:33-37` 的注释、`Recalled.kind` 的 REST 读面
`server.cpp:894`）。**新增 kind 是 API/读面破坏性变更**，而四类语义用元数据已可区分
——这正是"结构在词表、不在类型枚举"的价值。

### 2.5 关键辨析：`valid` 表达"陈述为真的时间"，不是"事件发生的时刻"

**【推断，需在评审中确认】** 这一点若理解错，会连带破坏 P35：

- "A 在 seq=42 提过 B" 这条陈述，**从 42 起永远为真** → `valid = [42, ~0)`（现状正确）。
- 事件发生在 42，由 `observed_seq = 42` / `source_seqs = {42}` 承载。
- 因此 **instant 型事实不应闭合 `valid`**。把 `valid.to_seq = 42` 会让它在 43 之后
  `valid.covers(at_seq)` 失败（`memory.cpp:528-531`）→ 历史上发生的事突然"不存在"。

结论：时态分类只影响**查询算子**（`latest` 取 `observed_seq` 最大者），不改 `valid`。

---

## 3. 可编辑性

### 3.1 现状缺陷（D1 / D2）

**【事实】** 见 §1.3。补充一条时序推演：

```
t1: Edit(target=F, "修订版")        overlay[F] = {Edit, "修订版"}
t2: Delete(target=F)                overlay[F] = {Delete}        ← "修订版"已丢
t3: restore（评审稿 §5.4 方案：移除 Delete 覆盖）
        → 若"移除"发生在内存：重启重放 t2 的 memory.reviewed 事实 → Delete 又回来了
        → 若"重置为 Accept"：overlay[F] = {Accept} → 召回文本 = 原文
    两种路径都拿不到 "修订版"
```

**【事实】** 评审稿 §5.4 写的"restore 内部映射为移除该指纹的 Delete 覆盖"在事件溯源下
**不可重放**：覆盖册是事实的折叠结果，`fold` 只能追加/覆盖，**不能删键**
（否则重放顺序不同 → 结果不同，破坏 N2）。

### 3.2 设计：字段级覆盖（OverlayMask）

```cpp
struct Overlay {                       // 取代 Review 的驻留形态
    bool deleted = false;              // 生命周期位（Delete 置 / Restore 清）
    std::optional<std::string> content;      // Edit / Merge 改写文本
    std::optional<MemoryId> merge_with;      // Merge 对端
    std::optional<double> importance;        // Pin
    ReviewOp last_op{};                // 归因（读面/explain 用）
};
```

**折叠规则（唯一，写进注释与用例）**：

| op | 效果 | 是否清其它位 |
|---|---|---|
| `Accept` | 清 `deleted`（= 显式确认"这条是好的"） | 否 |
| `Edit` | 设 `content`、清 `deleted` | 否 |
| `Merge` | 设 `content` + `merge_with`、清 `deleted` | 否 |
| `Delete` | 置 `deleted`（**不动** `content`/`importance`） | 否 |
| `PinImportance` | 设 `importance` | 否 |
| `Restore`（新） | 清 `deleted` | 否 |

- 这张表是**非对称**的：只有 `deleted` 是"位"，其余是"最后一次设置值"。
  这正是"两种人工劳动可以叠加"的实现形态（修 D2）。
- **`Restore` 仍然是必要的显式 op**（采纳评审稿 R6 的方向，但理由比"审计更清晰"硬得多）：
  1. 不可重放问题（上节）；
  2. `Accept` 不能复用：`Accept` 的语义是"确认候选无误"，`Restore` 的语义是"撤销删除"，
     读面/审计必须能区分（否则"被恢复过"这件事从事件流里看不出来）；
  3. 归因：`Recalled` 需要能回答"这条被删过又救回来了"（`docs/17 §0`「可解释」判据）。

### 3.3 事实载荷的前向兼容扩展

**【事实】** 现行载荷是定序 6 段（`session_runtime.cpp:1345-1353`）：

```
content(32) ‖ u8 op ‖ ulid by ‖ text content ‖ ulid merge_with ‖ u64 importance_bits
```

**【事实】** 解码端逐段读、不校验是否读尽（`replay.cpp:137-152`）；`Decoder` 提供
`remaining()`（`codec.hpp:57`）。项目已有"尾字节追加、旧读端忽略"的先例
（`replay.cpp:161` 关于 `decision.recorded` 的 P32 注释）。

**扩展方案**：在尾部追加 `u8 flags`（bit0 `has_content`、bit1 `has_importance`、
bit2 `has_merge_with`、bit3 `deleted`），并在读取时：

```cpp
Overlay ov;
if (d.remaining() >= 1) { const auto flags = d.u8(); /* 新语义 */ }
else { /* 旧事实：按 op 推导（Delete→deleted, Edit→content, …）*/ }
```

**验收要求**：同一份事件流，新读端与旧读端在**旧事实**上产出逐位相同的覆盖效果
（旧事实没有 flags，推导规则必须与 `memory.cpp` 现行行为等价）。

### 3.4 结构化编辑语义（编辑后派生不失灵）

**【事实】** 现在 `Edit/Merge` 改写正文后，`grams_` 失效 → 走 `rewritten_` 兜底现算
（`memory.cpp:415-434`、`:589-595`）。**结构索引必须共用这条纪律**，否则会出现
"召回用新文本、索引用旧文本"的分叉。

**【事实】更隐蔽的一处**：`RelationIndex::rebuild` 用 `view.entry_at(i).content`
（**候选原文**，`relation.cpp:61`），而不是覆盖后文本。`tests/unit/test_relation.cpp:93-122`
把这个选择**写成了设计意图**（"实体来自候选册原始内容……关系路是改写不丢可发现性的保底通道"）。

**【推断】** 这条设计有**单向性缺陷**：改写前实体可发现，改写**新引入**的实体不可发现
（旧文本里没有）。建议（不破坏该用例）：

```
by_entity = 实体(候选原文) ∪ 实体(覆盖后生效文本)
```

并集只增不减 → `test_relation.cpp:93` 的断言仍绿（它只要求"小明"仍可命中），
同时补齐"改写后新实体同样可发现"。**反向验证**：改写文本引入 "阿青"，查询 "阿青"
必须命中；把并集改回单源 → 必须红。

### 3.5 编辑后的结构降级（明确语义，不阻断）

人工可能把 `A|located_at|庭院` 改成自由散文。规则：

1. publish 期对**覆盖后文本**重新解析 → `shapes_[i].parsed = false`；
2. 该条**退出** `by_sp_`/`by_entity_`（不再作为结构事实）；
3. 词法路与 `rewritten_` 兜底**完全不变**（仍可凭改写文本召回）。

即：**编辑不会让记忆消失，只会让它从"结构事实"降级为"文本记忆"**。
这条必须写进注释与文档，否则使用者会误以为改写会"删除关系"。

---

## 4. 可记忆性（召回增强）

### 4.1 现状（事实）

| 要素 | 现状 | 位置 |
|---|---|---|
| 候选枚举 | 查询二元组倒排 ∪ `rewritten_` ∪ `pinned_` ∪ 关系提案 | `memory.cpp:500-521` |
| 打分 | Q16.16 五信号 0.3/0.4/0.1/0.1/0.1，整数比较 | `memory.cpp:74-107`、`:629-635` |
| 相关性闸 | 正文零重合 && 标签零重合 && 未 pin && 未提案 → 不入册 | `memory.cpp:602-611` |
| 关系路 | 提案只豁免闸 + `base/1000` 微调，**不加第 6 信号** | `memory.cpp:644-648` |
| 明令 | "往融合里加第 6 信号会改变全部既有名次，破坏黄金逐字节一致" | `memory.hpp:148-150` |

### 4.2 结论：不新增第四路，而是把第三路泛化

**做法**：`RelationIndex` 内部索引从 `实体 → 下标` 升级为 `(S,P) → 下标` + `实体 → 下标`，
对外的 `proposer()` 签名/语义**一个字节不改**（`relation.hpp:41-44`）。

**为什么这是"更优"而不是"更大"**：

1. 零新增召回通道 → 零新增接线点（`server.cpp:1531-1538` 的 `set_on_publish` 不变）；
2. 输出集**只可能变大**（同 `(S,P)` 是实体命中的子集关系？——不，需澄清）：
   实际是 `by_sp` 提供"实体 + 谓词"双约束，**收窄**提案集；`by_entity` 保持原语义。
   于是"是否启用谓词约束"成为一个**开关**，默认关 = 逐位等于现状。
3. `find_supersede_target` 的 O(N) 全册扫描（`reflection.cpp:33-52`）可改为
   `by_sp[{S,P}]` 的 O(log n) + 少量线性 → **顺带解决一个既存性能点**。

### 4.3 查询侧约束解析（确定性，零依赖）

- 实体：复用 `RelationIndex::entities_in` 的**字典最长匹配扫描**（`relation.hpp:36-37`）；
- 谓词：词表名字的最长匹配（同一算法，字典换成谓词表）；
- 时间：**不做自然语言时间解析**（不可确定性重放）。只提供两个确定性算子，
  供 explain 与内部使用：

```cpp
// 在 at_seq 位点，(S,P) 的权威取值集合（已考虑 valid + 失效链）
std::vector<std::size_t> as_of(std::string_view s, std::string_view p, uint64_t at_seq) const;
```

- `as_of` 的实现必须**调用与 `recall` 相同的 `superseded_at(at_seq)` 判据**
  （`memory.cpp:477-490`），不得另写一套——`memory.cpp:113-115` 已经吃过
  "两处各写一份必然漂移"的教训。

### 4.4 与三路的衔接（不引入重型依赖）

| 路 | 提供什么 | 依赖 | 是否确定性 |
|---|---|---|---|
| 词法（倒排） | 字面重合 | 无 | 是 |
| 关系（`by_entity`） | 实体命中 | 无（字典来自 registry 名字） | 是 |
| 结构（`by_sp`，**默认关**） | 实体 + 谓词命中 | 无 | 是 |
| 向量（usearch，M3 备选） | 语义近似 | embedding 模型 | **否**（`docs/17 §1.5`） |

结构路的定位与向量路**正交**：它解决的是"知道问的是哪个属性"，不是"换个说法还能懂"。
近义改写仍然只能靠向量——这是**已知且被明文接受的缺口**（`20-review-response.md` B3 裁决）。

### 4.5 评测衔接

结构化的收益必须**先量后判**（`docs/17 §1.3` 的判据修正教训）：

- 新增题型 `structural`：正文与查询**零二元组重合**，仅实体/谓词命中 → 必须召回；
- 新增题型 `multi`：同 `(S,P)` 多值（`mentions`），查询应召回**多条**而不是被单值取代；
- 上述两题型的基线先测量、后设阈（不预设 0.9/0.75，见 `20-review-response.md` R5）。

---

## 5. 失效链与版本

### 5.1 双时态映射（明确，不改语义）

| 维度 | 字段 | 语义 | 现有机制 |
|---|---|---|---|
| 有效时间 | `valid`（`from_seq`/`to_seq`，流内 seq） | 该陈述何时为真 | `covers(at_seq)` 硬过滤（`memory.cpp:528-531`） |
| 事务时间 | `observed_seq` | 何时被观测到 | 后继未观测不得取代过去（`memory.cpp:485`） |
| 取代关系 | `supersedes` / 派生 `superseded_by` | 谁改写了谁 | `kSupersedeDepth=8` 环防御（`memory.cpp:109-111`） |

**【事实】** `valid` 是**流内** seq 域（`memory.hpp:39`）；跨流比较只能靠虚拟拍号
（`presence.mode_changed` 尾部带 `virtual_tick`，`session_runtime.cpp:725`；
`decision.recorded` 同法，`replay.cpp:168`）。→ 任何"跨会话时间线"的设计
**不得**假设 seq 可比（这是评审稿 B2 的要害，见 `20-review-response.md`）。

### 5.2 谓词级取代（把隐式约定变成显式契约）

```
single 基数：新 Fact 对同 (owner, persona, S, P) 的链尾 supersedes
multi  基数：不 supersedes，多条并存
```

- 现状：`find_supersede_target` 对**所有** Fact 生效，只由"抽取器有没有调用它"决定
  （LLM 路径调用 `reflection.cpp:189-198`；确定性 `mentions` 路径**不调用**，
  `memory_reflection.cpp:151-162`）——这是一条**靠调用点纪律维持的隐式约定**。
- 目标态：`extract_relation_facts` 也查词表，`mentions` 声明 multi → 行为不变；
  新增 `located_at` 声明 single → 自动取代。**行为可证伪**：把 `mentions` 误标为 single，
  `test_memory_pipeline` 的多条提及会塌成一条 → 必须红。

### 5.3 与 `dormant` / GC 共存

**【事实】** `publish()` 只为 alive 条目算 `grams_`/`fps_`/`postings_`
（`memory.cpp:389-398`）；dormant 条目在时间旅行时**现算**（`:515-519`、`:545-548`）。
GC 只丢失效条且沿链成段（`memory.cpp:331-343`）。

结构索引照抄这条分工：

- `shapes_`/`by_sp_`/`by_entity_` **只为 alive 建**（发布成本 ∝ 有效数）；
- 时间旅行查询（`at_seq < max_observed_seq_`）→ 对 `dormant_` 下标**按需解析**
  （慢路径，与 `grams_` 完全同构）；
- GC 后索引自然重建（`publish()` 每次都重建）→ **索引不需要自己的重建协议**。

### 5.4 版本：结构是读时投影，不写回

| 版本对象 | 载体 | 变更后果 |
|---|---|---|
| 条目 `generation` | 条目字段（`memory.hpp:61`） | 归纳代数；不变 |
| 解析器 `kShapeVersion` | **代码常量** | 全册重解析；历史条目 shape 可能变化，**但历史事实不变** |
| 覆盖语义版本 | 事实载荷 `flags`（§3.3） | 必须向后兼容旧事实 |

> 若把 `shape_version` 写进条目，就会重演 `docs/17 §3.3` 的错误：规则变更与历史分叉。
> **明确否决**"条目携带解析结果"的任何变体。

---

## 6. 迁移与兼容（分阶段，风险递增）

| 阶段 | 内容 | 改召回？ | 黄金影响 | 风险 | 建议 |
|---|---|---|---|---|---|
| **S0** | `FactShape` 解析 + 读面诊断字段（`shape`/`entities`） | 否 | 无（只增 REST 字段） | 极低 | 先做，纯观测 |
| **S1** | `RelationIndex` 内部加 `by_sp_`，`proposer` 语义不变；`find_supersede_target` 走索引 | 否（输出逐位相同） | `test_relation` 全绿即证 | 低 | 与 S0 同批 |
| **S2** | 词表驱动的取代策略（`mentions`=multi 显式声明） | 否 | 无（行为不变） | 低 | 同批，配反向用例 |
| **S3** | 谓词约束提案（开关，默认关）+ `as_of()` 算子 | **关时否** | 关时无 | 中 | 与 B3 题型同批验证 |
| **S4** | 覆盖层字段级（OverlayMask）+ `Restore` | 逻辑等价 | `test_memory_review`/`test_memory_pipeline` 需增用例，不改断言 | 中高 | **独立批**，含迁移推导 |
| **S5** | LLM 抽取事实事件化（`memory.extracted`） | 否 | 新事件只在 LLM 路径出现 | 高（seq 基线/权限/审计） | 单列，另行评审 |

**为什么 S4 风险最高却必须做**：D1/D2 使"人工劳动永不丢失"这条承诺在删除路径上不成立
（§1.3）。这不是新功能，是**既有契约的补洞**。

**迁移形状**：S0-S3 **零数据迁移**（记忆册不落盘，见 §1.2）。
S4 需要**旧事实推导演算**（§3.3），这是一次性代码，且有等价性用例兜底。

---

## 7. 验收（逐项，正向 + 反向）

| # | 设计点 | 正向用例 | 反向验证（注入错误必须失败） |
|---|---|---|---|
| V1 | `FactShape` 解析 | 12 条现有 canonical Fact（`memory_reflection.cpp:156` 形态）全部 `parsed=true`，S/P/O 逐字符相等 | 注入 `A\|b\|c\|d`（三段以上）与 `A\|b`（两段）→ 必须 `parsed=false` 且不入 `by_sp_`（宁缺毋造歧义，`relation.cpp:16-21`） |
| V2 | 索引只为 alive | 构造 A←B 失效链 → `by_sp_[A]` 为空、`by_sp_[B]` 命中 | 关掉 `if (!alive[i]) continue;` → 失效条进索引 → 用例红（证明索引真的在看失效链，不是"最后写入赢"） |
| V3 | 结构路开关关闭 | 不传 proposer → 全部既有记忆用例断言逐位不变（`test_memory_quality` 14 条 `REQUIRE`、`test_relation` 5 例、`test_memory_pipeline`） | 打开开关但把 `score += score/1000` 改成 `+= base/10` → 既有名次变化 → 用例红（证明微调量级被钉住） |
| V4 | `by_entity` 并集（§3.4） | Edit 改写引入 "阿青" → 查询 "阿青" 命中该条 | 改回单源（只解析原文）→ 该用例红 |
| V5 | `as_of` 与失效链同源 | 同 `(S,P)` 两条，旧条已被取代 → `as_of(now)` 返回 1 条（新） | 去掉 `superseded_at` 调用 → 返回 2 条 → 红 |
| V6 | 时间旅行慢路径 | `at_seq` 早于取代位点 → `as_of` 返回旧值 | 删掉 dormant 补扫（`memory.cpp:517-519`）→ 早期位点返回空 → 红 |
| V7 | 覆盖层字段级（S4） | `Edit("修订版") → Delete → Restore` → 召回文本 == "修订版" | 把 `Delete` 改回整条替换 → 文本退回原文 → 红（**当前实现必红，D1 的直接证明**） |
| V8 | 旧事实等价（S4） | 用无 `flags` 的旧载荷重放 → 覆盖效果与现行实现逐位一致 | 把推导规则改错（如 `Delete` 不清 `deleted`）→ 等价用例红 |
| V9 | 读面状态（D3 / R7） | `delete` 后列表 `state=deleted`；`merge` 后对端 `state=merged` | 只返回 `active` → 运营看不到"删了什么"，用例红（与 `docs/18 §5.12` 「审阅要能看见」一致） |
| V10 | 编辑降级（§3.5） | 把 Fact 改成散文 → `shape.parsed=false`，但词法路仍可召回 | 编辑后结构仍返回旧三元组 → 红（会给出"已被改写的旧事实"） |
| V11 | 谓词基数契约（S2） | `mentions` 三条历史提及并存（`as_of` 返回 3） | 把 `mentions` 标成 single → 塌成 1 条 → 红 |
| V12 | 确定性（A3） | 同一册 rebuild 两次 → `by_sp_`/`by_entity_` 逐位相同（map 序 + 指纹序遍历） | 把 `std::map` 换成 `unordered_map` → 遍历序不稳定 → 随机红（证明容器选择是契约，不是实现细节） |

---

## 8. 与既有设计的边界（明确不做什么）

| 不做 | 理由 |
|---|---|
| 不新增 `EntryKind::Event` | 破坏 REST 读面 `kind` 语义（`server.cpp:894`），且四类语义用元数据已可表达（§2.4） |
| 不把结构写进条目 | A1/A2；且 `fingerprint` 不含结构字段，写回会造成"同 id 不同结构"的隐式状态 |
| 不新增第五路召回 | `CandidateProposer` 已够用（`memory.hpp:151-155`）；通道数增加 = 融合权重争论回归 |
| 不加第 6 信号 | `memory.hpp:148-150` 明文禁止；名次逐位一致是黄金基线的前提 |
| 不引入图数据库 / 三元组存储 | 与 `relation.hpp:2-4` 的裁决一致（Zep 式重图 23× 膨胀） |
| 不做情感极性 / affinity 数值 | 不可确定性重放（`memory_reflection.hpp:63-64`、`docs/17 §3.2`） |
| 不做自然语言时间解析 | 同上；只提供 `as_of(seq)` 确定性算子 |
| 不闭合 instant 事实的 `valid` | §2.5：会让历史事件在 `at_seq` 之后"不存在" |

---

## 9. 未决问题与不确定项

| # | 项 | 性质 | 需要什么才能定论 |
|---|---|---|---|
| U1 | ~~`reflection.hpp` 声称"抽取结果已记录"但没落事实~~ | **✅ 已核实不成立**（2026-12-05） | `reflection.cpp` 现在确实 `submit_candidates`（facts 入册）；但模块仍**生产零消费者**（`grep` 只命中自身）——这是 docs/18 §5.15 的三态裁决事项，不是本文的缺陷 |
| U2 | LLM 事实在重启后**丢失**（不在 `rebuild_reflection` 路径上） | 【推断】 | 写一条"LLM 抽取 → 重启 → 事实仍在"用例，当前预期**红** |
| U3 | `by_entity` 并集后，同一实体在两份文本里名字不同（别名）仍需字典维护 | 【推断】 | 需要 `relation_names` 的别名清单实际形态 |
| U4 | 谓词词表由谁维护（开发者 or 作品作者 canon） | **不确定** | 若进 canon，则词表是数据 → 违反 A3；建议**词表只在代码**，canon 只能引用不能定义 |
| U5 | 结构路与向量路的优先级（M3 若引入向量） | 未定 | 先看 B3 的 `structural` 与 `paraphrase` 题型实测差距 |
| U6 | ~~覆盖层字段级改造是否影响 `MemoryWriter` 队列语义~~ | **✅ 已确认不影响**（2026-12-05） | 队列传的是**单条 `Review` 事实**，字段级叠加发生在 `Store::fold_review`（`Overlay` 位域）——队列形态不变，`Item` 无需改 |
| U7 | ~~大册下 `shapes_` 的 `string_view` 生命周期~~ | **✅ 已写死在注释**（2026-12-05） | 前提：`shapes_` 只指向本 `View` 自己的 `entries_`/`overlays_`，而这两个容器在 `View` 装配完成后**不再改写**（新一轮 publish 是另一个 View）。任何"就地更新册目"的改动都会把它们变成悬垂引用 |

---

## 10. 落地顺序建议

```
S0+S1（同批，零召回影响） → S2（词表契约） → S4（覆盖层补洞，最高价值）
   → S3（谓词约束，开关） → S5（LLM 事实事件化，单列）
```

**理由**：S4 修的是**既有承诺的漏洞**（"人工劳动永不丢失"），S0-S2 是它的地基
（读面要能表达"为什么这条不在召回里"，才能让删除/恢复可被运营验证）。
S3/S5 是**能力增量**，必须在 S0-S2 的观测面就位、且 B3 题型能给出退化信号之后再做。

---

## 11. 变更记录

| 版本 | 日期 | 变更 |
|---|---|---|
| v1 | 2026-12-04 | 首版：三层结构模型、字段级覆盖、第三路泛化、分阶段迁移、12 条验收 |
