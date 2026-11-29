# OLY 世界引擎 · 多用户 demo

架构稿 `../design/architecture.html`（v0.2）与 `../design/multi-persona.html`（v0.3 多用户调度）的
可运行切片。服务端 + 客户端分离：

```
engine/          Go 服务端：用户世界、日计划、会话、事件、记忆、模型调用
client/          React 客户端：Vite + TS，只通过 HTTP/SSE 说话
```

服务端零外部依赖（标准库），客户端只依赖 React。

## 跑

```bash
./engine/启动.command          # 构建（首次）并打开 http://127.0.0.1:8787
```

开发模式（前后端分开跑，改前端热更新）：

```bash
# 终端 A：服务端（1 tick = 2 秒，演示压缩；正式口径 1 tick = 1 分钟）
cd engine && "$HOME/.local/go/bin/go" run . -data ./data -tick-step 2s -web ../client/dist
# 终端 B：客户端（Vite，5273，代理 /api → 8787）
cd client && pnpm dev
```

## 多用户模型（v0.3 落地版）

- **User → World**：一个用户一个世界。数据在 `data/<uid>/`：`events.jsonl`（唯一真相）+
  `memory-<persona>.json`（缓存，可删，靠事件重放重建）。
- **日计划**：每角色每天 6-10 段 intent（种子 = H(user, persona, day)，可重放），
  一天 1440 tick，tick 0 对应本地 04:00。
- **计划期交集**：串门在计划阶段对表（±60 tick 微调，重叠 ≥20 才成立）；
  成立 → pair 会话；不成 → 留信 + 访客写「没见到」。
- **在场（C1）**：自由时间窗切块认领，一个角色任一 tick 只属于一个会话（有单测）。
- **执行**：每用户一个调度协程，10 秒对齐一次应到 tick；solo 只漂状态（模板），
  pair 每 5 tick 按 attention 决定谁开口；会话结束两端各写 K/E 记忆 + 关系边 ±0.25。
- **预算（C5）**：每用户每天 40 次自主模型调用，超了自动降级模板（degraded），不阻塞世界。
- **快进（C8）**：断档 ≤3 天按模板补会话（backfilled）；>3 天写 `world.dormant`，
  只补日程与位置，不补内容。
- **记忆边界（C7）**：记忆按 persona 分库，跨角色/跨用户互不可见。

## 接口

所有世界级路由都带用户 id；`/api/v1/*` 旧别名仍指向默认用户。

| 方法 | 路径 | 说明 |
|---|---|---|
| GET | `/api/v1/users` | 用户列表 |
| POST | `/api/v1/users` | 建新用户 `{name}` |
| GET | `/api/v1/users/{uid}/state` | 整屏快照：角色、卡库、场景、日程、会话、记忆 |
| GET | `/api/v1/users/{uid}/stream` | SSE，状态一变就推 |
| POST | `/api/v1/users/{uid}/tick` | 手动推进一分钟 |
| POST | `/api/v1/users/{uid}/chat` | 单聊 `{personaId, text}` |
| POST | `/api/v1/users/{uid}/scenes/{sid}/messages` | 场景发言（有会话则加入） |
| GET | `/api/v1/users/{uid}/memory/search?personaId=&q=&k=` | 分层检索（单角色库内） |
| POST | `/api/v1/users/{uid}/memory/forget` | 撤回一条成员 `{memberId}` |
| POST | `/api/v1/users/{uid}/memory/revive` | 恢复一条成员 |
| POST | `/api/v1/users/{uid}/memory/consolidate` | 巩固（所有角色） |
| GET | `/api/v1/users/{uid}/cards` | 人设卡库列表 |
| POST | `/api/v1/users/{uid}/cards` | 新建/更新卡（JSON=卡字段，id 空即新建） |
| GET | `/api/v1/users/{uid}/cards/{cid}` | 单张卡 |
| DELETE | `/api/v1/users/{uid}/cards/{cid}` | 删卡（已收养角色不受影响） |
| POST | `/api/v1/users/{uid}/cards/import` | 导入 PNG/JSON 卡（酒馆 V1/V2/V3/Pygmalion/OLY），`?dry=1` 只预览 |
| GET | `/api/v1/users/{uid}/cards/{cid}/export?fmt=` | 导出 `oly`(默认) / `st`(V2 JSON) / `png`(酒馆 PNG 卡) |
| POST | `/api/v1/users/{uid}/cards/{cid}/adopt` | 收养成角色 `{sceneId?, greetingIndex?}` |
| POST | `/api/v1/users/{uid}/cards/{cid}/sync` | 把卡的当前设定重新快照进已收养角色 |
| GET | `/api/v1/health` | 服务状态 |

## 人设卡（Card）

角色的「设定层」与 Persona（运行态）分离：卡是库里的模板，收养（adopt）时把设定
拍快照进 persona——之后卡删改都不影响在世角色，要跟进调 `sync`。世界书条目在
收养时落进该角色的记忆库 F 层（refs 带 `card:` 前缀），靠 VSA 语义召回替代酒馆
的关键词触发；`constant`（常驻蓝灯）条目不进记忆，直接进提示词。

- **OLY 卡格式**（`card.go`）：酒馆 V2 字段超集 + `Anchor`（核心锚点）/`Speech`
  （说话风格单列）。事件化：`card.created/updated/deleted`，重放重建卡库
  （`TestCardReplayEquivalence` 守住）。
- **导入**（`cardfile.go ParseCardInput`）：PNG（tEXt `ccv3` 优先于 `chara`，
  大小写不敏感）、酒馆 V2/V3 JSON（spec 包裹）、V1 扁平 JSON、Pygmalion
  （`char_name` 系）、OLY JSON。`extensions` 整包透传保留（spec 强制）。
- **导出**：`fmt=st` 出酒馆 V2 JSON，`fmt=png` 出标准酒馆 PNG 卡（`chara` 块，
  酒馆/RisuAI 可直接导入）；OLY 特有字段走 `extensions.oly` 回环不丢。
- **宏**：`{{char}}`/`<BOT>` → 角色名，`{{user}}`/`<USER>` → 「你」，卡里存原文，
  装配/开场白时才展开，导出保持原样。
- **提示装配**（`board.go`）：卡快照角色走完整路径（人设/性格/说话风格/锚点/
  世界观/对话示例 + system_prompt 前置 + post_history 末尾重申），旧种子角色走
  原 identity 短路径。
- 国产 App（猫箱/星野/Talkie 等）无导出格式，全是表单制——字段是酒馆卡子集，
  用 OLY 表单建卡即可对齐；`POST /cards` 收的就是这些字段。

## 这一版真的做到了

| 设计 | 实现 |
|---|---|
| 事件先于状态 | 每用户 `events.jsonl` 只追加；启动重放，世界不回到种子 |
| 记忆也只信事件 | 写入/撤回/恢复/巩固都记 `memory.*` 事件；删缓存可逐位重建（有单测） |
| 成员级撤回 | 撤一条成员，同槽其它成员不受影响；恢复后指纹逐位回原值 |
| 计划可重放 | 日计划带种子进事件；visit 结果走 `plan.amended`；重放逐位一致 |
| 计划期交集 | 串门先对表，失败降级留信；同天同对最多一次 pair |
| 单在场（C1） | 自由窗切块认领；`TestSessionsNoLeaseOverlap` 守住 |
| 幂等（C4） | 会话游标 `NextTick` 进事件；重放不重复发言、不重复记忆 |
| 预算先行（C5） | 每用户日预算 40；超了 degraded，只出模板 |
| 可解释（C6） | 每条发言带 session/score；日程页能看到 intent 状态 |
| 双视角记忆（C7） | 会话结束 host/guest 各写一份，措辞按视角；记忆按 persona 分库 |
| 模型失败 | 自主发言降级模板并标记；用户对话显式报错，不静默吞掉 |

## 评测（记忆内核的回归闸门）

```bash
./engine/bin/oly-engine -eval /Users/yhx/WorkBuddy/VSA/p0/dataset
```

当前结果（与单世界版一致，内核未动）：

```
n=95  recall@5=0.747  mrr=0.585  silence=25 clean=0.76  T1=0.70 T2=0.85 T3=0.64
```

## 还没做

- **摘要 / 事实抽取层**：六层里的 E/F 仍靠规则打标直接写。
- **计划期对表的 ±60 微调**还没回写「为什么调整」的解释事件。
- **跨用户访客协议**（C2 的异步访客）没实现——现在用户之间完全隔离。
- **每用户独立模型配置**：模型接入还是全局 settings.json（`data/settings.json`，环境变量
  `OLY_ENDPOINT / OLY_MODEL / OLY_API_KEY` 可覆盖）。
- **场景容量**只在计划期检查；执行期用户加入还没有挤位逻辑。
- **漫游文案**：solo 会话的台词仍是模板。
- **人设卡前端**：卡的 CRUD/导入导出/收养 API 都在，client/ 还没有卡片管理界面。
- **酒馆 PNG 双 chunk**：导出只写 `chara`（V2）；酒馆官方会同时写 `ccv3`，
  需要时在 `wrapCardPNG` 里加一段即可。
- **V3 特有字段落库**：assets / creator_notes_multilingual / nickname 等导入时
  随 `extensions` 保留在 `Ext`，但 OLY 卡模型还不消费它们。
