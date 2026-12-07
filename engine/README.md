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
  `memory-<persona>.json`（缓存，可删，靠事件重放重建）+ `memory-pending.jsonl`（记忆暂存库，
  备份时才提交进 VSA）。server 级设置在 `data/server.json`。
- **uid 规则**：Unicode 字母/数字/`-`/`_`，最多 32 个字符（中文用户名不会被吞掉）。
  查找按目录名逐字节精确匹配，大小写/归一化别名不算同一个用户；普通 API 对不存在的
  uid 返回 404，不会因为乱传 uid 就凭空播种一个世界（建用户请走 `POST /api/v1/users`）。
- **启动目录**：`-data` 会转成绝对路径，从任何工作目录启动都读写同一套世界。
- **日计划**：每角色每天 6-10 段 intent（种子 = H(user, persona, day)，可重放），
  一天 1440 tick，tick 0 对应本地 04:00。
- **计划期交集**：串门在计划阶段对表（±60 tick 微调，重叠 ≥20 才成立）；
  成立 → pair 会话；不成 → 留信 + 访客写「没见到」。
- **在场（C1）**：自由时间窗切块认领，一个角色任一 tick 只属于一个会话（有单测）。
- **执行（后台时间自动刷新）**：每用户一个调度协程，每秒醒来按设置间隔把世界时间对齐到
  现实时间（默认 10s 一次）；间隔、单次推进上限（等效限速）、开关都在 server 设置里改，
  改完即时生效。solo 只漂状态（模板），pair 每 5 tick 按 attention 决定谁开口；
  会话结束两端各写 K/E 记忆 + 关系边 ±0.25。
- **预算（C5）**：每日事件（自主模型调用）上限由 server 设置给出（默认 40），当天实际
  上限按 uid+日期 种子随机落在 [1/4 上限, 上限]——每天繁忙度不同，同一天重放/重启一致；
  超预算自动降级模板（degraded），不阻塞世界。
- **快进（C8）**：断档 ≤3 天按模板补会话（backfilled）；>3 天写 `world.dormant`，
  只补日程与位置，不补内容（dormant 判定不受推进限幅影响）。
- **记忆边界（C7）**：记忆按 persona 分库，跨角色/跨用户互不可见。

## 记忆暂存与备份回滚

情景/对话类记忆**不直接写 VSA**，先写暂存库（内存队列 + `memory-pending.jsonl`）；
召回时暂存条目与已提交记忆一起打分（Hit 带 `pending:true`），所以不因暂存而滞后。
种子记忆、卡库世界书、撤回/巩固仍直写（既定事实与管理动作）。

**摘要 / 事实抽取层**：用户发言先过确定性规则抽成短事实（`用户喜欢 X`、`用户的名字是 X`、
`用户答应 X`…，按分句匹配、支持省略主语、第三人称不误记），抽不出结构才回退整句记忆。
pair 会话收尾会把最后几句压成「聊到：…」跟 E 记忆一起进暂存；同文事实不会重复写。
全程不调模型，同文本同结果，不破坏事件重放。

**备份 = 记忆提交点**：每次备份先把暂存逐条提交进 VSA 并落 `memory.remember` 事件
（dup 幂等兜底），再快照数据目录到 `data/.backups/<时间戳>/<uid>/`（暂存文件不进快照）。
恢复备份 = 该用户的 VSA 与世界时间拨回备份点（原目录挪 `data/.trash/` 可捞回），
**未提交的暂存保留**。默认每 6 小时一轮、保留 7 轮，间隔/轮数/开关在 server 设置改。

## server 设置（data/server.json）

| 键 | 默认 | 说明 |
|---|---|---|
| `autoRefresh.enabled/intervalSec/maxTicks` | true / 10 / 0 | 后台时间自动刷新；maxTicks=单次推进限幅，0=不限 |
| `backup.enabled/hours/keep` | true / 6 / 7 | 定时备份节奏与保留轮数 |
| `dailyEventCap` | 40 | 每日事件上限（当天实际值按种子取 [1/4 上限, 上限]） |

管理台「设置」页或 `PUT /api/admin/settings` 修改，落盘 + 即时生效（不重启）。
启动旗标 `-auto-tick=false` 只作为首次默认值。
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
| GET | `/api/v1/users/{uid}/visits?box=inbox\|sent` | 跨用户访客收件箱/发件箱 |
| POST | `/api/v1/users/{uid}/visits` | 发起异步拜访 `{hostUid, guestPersonaId, hostPersonaId, sceneId, message?, durationMins?}` |
| POST | `/api/v1/users/{uid}/visits/{id}/accept` | 主人接受（uid = 主人） |
| POST | `/api/v1/users/{uid}/visits/{id}/reject` | 主人拒绝 `{reason?}` |
| GET/PUT/DELETE | `/api/v1/users/{uid}/model` | 每用户模型配置（含 Key 管理，需用户管理区域权限） |
| GET | `/api/v1/health` | 服务状态（`version`、`uptimeSec`、用户数、模型） |

管理台账号接口：

| 方法 | 路径 | 说明 |
|---|---|---|
| POST | `/api/admin/login` | `{username,password}` → 设置会话 Cookie |
| GET | `/api/admin/session` | 当前管理员 + 可用区域 |
| POST | `/api/admin/password` | `{oldPassword,newPassword}`（首登强制） |
| POST | `/api/admin/logout` | 退出登录 |
| GET | `/api/admin/users` | 用户列表 + 管理员徽标（需用户管理区域） |
| PUT | `/api/admin/users/{uid}/admin` | root 授予/撤销管理员、分配区域、重置密码 |
| GET | `/api/admin/admins` | 管理员清单（root） |

### 服务端行为约定

- **错误封套**：所有 API 错误返回 JSON `{"error":"..."}`（不再有纯文本 `http.Error`），
  管理台与客户端都按这个字段取文案；panic 由中间件兜底成 JSON 500。
- **请求体上限**：8MB（卡片导入 PNG 一般 <2MB），超限返回 413。
- **优雅停机**：收到 SIGINT/SIGTERM 后停止接收新请求，SSE 通过内部 closing 信号主动断开；
  等待在途请求（用户对话最长 45s）后停备份循环与调度协程，最后关闭事件日志。
  构建脚本会把 `git describe` 注入 `-X main.version`，`/api/v1/health` 可查。
- **备份与删除的并发守卫**：删除/恢复用户时该 uid 进入 blocked，期间任何请求都拿不到
  世界、也不会重新播种；恢复完成后解禁。`StopWorld` 会等调度协程退出再关日志/搬目录。
- **SSE 心跳**：15 秒无状态变化发 `: ping` 注释帧，防止代理掐长连接。

## MCP stdio（给 dsh / agent 调用）

```bash
./engine/bin/oly-engine -mcp -data ./engine/data
```

`-mcp` 模式不监听 HTTP、不跑备份循环，stdin/stdout 走换行分隔的 JSON-RPC 2.0
（stdout 只有协议消息，日志全走 stderr）。实现 `initialize` / `tools/list` /
`tools/call` / `ping`，未知方法回 -32601。可用工具：

| 工具 | 作用 |
|---|---|
| `oly_list_users` | 用户列表（tick / 天数 / 消息数 / 模型） |
| `oly_get_state` | 紧凑世界快照（角色、场景、会话、记忆统计、最近 10 条消息） |
| `oly_create_user` | 新建/复用用户（支持中文名） |
| `oly_tick` | 手动推进 N 个 tick（1-60） |
| `oly_chat` | 与角色单聊，返回回复 / mock 标记 / 召回摘要 |
| `oly_search_memory` | 角色记忆检索（含暂存条目） |
| `oly_list_cards` | 卡库列表 |
| `oly_adopt_card` | 收养人设卡 |

所有 uid 先过注册表校验，未知用户返回工具级错误（`isError:true`），不会凭空播种世界。
dsh 侧把它配成 stdio MCP server 即可（command 指向引擎二进制，args 加 `-mcp -data ...`）。

## DSH 插件兼容层（可以直接加 dsh 插件）

OLY 用一条 Node 边车进程承载 dsh / Cordis 插件（`name` / `inject` / `apply` 约定），
把插件能力桥到自己的对话链路上：

| dsh 插件面 | OLY 行为 |
|---|---|
| `ctx.tools.register(tool)` | 注册给模型（OpenAI tools）；模型调用 → 插件宿主执行 → 结果回填，最多 5 轮 |
| `ctx.systemPrompt.section({name, order, text})` | 按 order 追加到 system prompt；支持静态文本和函数 |
| `ctx.on('agent/pre-step', listener)` | 用户每次发言前运行；插件追加的 user 消息紧贴用户发言进入模型请求 |
| `ctx.effect(fn)` | 注册 disposer，插件重载/停用时执行 |
| `ctx.agents.roots()/list()` | 每次对话一个合成 root agent（OLY 没有 dsh 的子代理概念） |

安装来源支持 npm 包名、本地目录、`.tgz`、`link:/绝对路径`。安装走
`npm install --ignore-scripts` 进 `data/plugins/`，`DSH_HOME` 指向
`data/plugins/.dsh`（插件默认落盘也留在 OLY 数据目录）。第三方插件包走 npm 时
可以自行带依赖。管理台「插件」页可安装/启停/改 config/卸载/重载宿主，也可直接调：

```
GET    /api/admin/plugins              列表 + Node/宿主状态
POST   /api/admin/plugins              {source, config} 安装/更新
PATCH  /api/admin/plugins/{id}         {enabled?, config?, resetConfig?}
DELETE /api/admin/plugins/{id}         卸载
POST   /api/admin/plugins/reload       重载宿主
```

运行前提：**Node ≥ 22.5**（VSA 这类插件用 `node:sqlite`；dsh 0.2.x 官方建议 Node 24），
可用 `OLY_NODE` 指定二进制；没有 Node 时引擎正常工作，只是插件页报不可用。
插件是任意 JS 代码，等同本机进程权限，只应安装可信来源。

已验证：`dsh-plugin-vsa-memory@0.1.0` 从本地 `link:` 安装后，用户发言自动写入、
下一次提问自动注入召回，`memory_search` 等工具注册进模型请求；仓库里还有
fixture 插件的集成测试和假模型工具循环测试。

边界：只桥接上面列出的 ctx 面；插件若在运行时 `import '@deepseek-ai/*'`，需要
自己的依赖已装进 `data/plugins/`（大多数插件会把 dsh 包作为 peer 依赖，纯 JS 插件
不受影响）。后台自主会话（tick 推进）不跑插件 `agent/pre-step`；插件自己的数据库
默认是全局的，不按 OLY 用户/角色自动分库；OLY 自带的 VSA 记忆仍然生效，
装 VSA 类记忆插件时两层记忆会同时出现在提示词里。

## 跨用户异步访客（C2）

实时会话的参与者必须属于同一用户；跨用户只能走异步访客协议：

1. 访客申请：`POST /api/v1/users/{uid}/visits`（目标用户、双方角色、公开场景、留言、时长）。
   同一角色每天最多 3 次；同用户不走这条线。
2. 主人处理：`GET .../visits?box=inbox` 看收件箱，`POST .../visits/{id}/accept|reject`。
3. 接受时只读主人**公开场景**最近消息生成摘要，双方各自写自己的 E 记忆（C7），
   主人场景留一条「远方来客」系统消息；**不建立跨用户实时会话**。
4. 未遇到（主人角色当时不在目标场景）摘要写「没遇到 + 留言」；申请一天内有效。
5. 两端各落 `visit.requested/completed/rejected` 事件，重放后收件箱/发件箱都恢复。

## 每用户模型配置

模型接入默认继承全局（环境变量 + `data/settings.json`）；每个用户可在
`data/<uid>/model.json` 覆盖 `apiEndpoint / apiKey / model`（0600，原子写）。
管理台用户详情可改，也可直接调：

- `GET/PUT/DELETE /api/v1/users/{uid}/model`（含 Key 管理，需要登录且有「用户管理」区域权限）
- 管理面别名 `/api/admin/users/{uid}/model`

GET 永远只回 Key 尾部掩码；PUT 省略字段 = 保持原值，空串 = 清空该字段；
删除文件即回退全局。用户世界快照里的 `model` 跟随实际生效配置。

## 管理台（web/admin）

服务端专用控制台，内嵌二进制（无 client/dist 时 `/` 直接落到 `/admin/`）。
极简扁平风：1px 边框两档灰阶一个强调色，动效只有 hover 变色；浅/深主题可切。
各模块（设置/备份/插件页不自动轮询，其余按各自节奏轮询，页面隐藏时暂停）：

| 页面 | 内容 |
|---|---|
| 总览 | 规模卡片（用户/角色/记忆成员含暂存/消息/事件）、宿主与进程健康条、全用户世界表（记忆列带撤回/暂存徽标）、跨用户最近事件流 |
| 用户管理 | 建用户、删用户（目录搬 `data/.trash/` 可捞回，default 不可删）、详情抽屉、手动推进 |
| 角色管理 | 在世角色（直建/直改设定层，`persona.updated` 只动设定不动运行态）+ 人设卡库（新建/编辑/导入预览/导出 oly·ST·PNG/收养/同步/删除） |
| 记忆管理 | 全局槽浏览（成员级撤回/恢复、暂存计数徽标）、跨用户语义检索、一键巩固 |
| 数据统计 | 事件类型直方图（按 events.jsonl 精确计数，带 mtime 缓存）、消息/日、会话状态、预算、Top 角色 |
| 系统状态 | 进程（堆/GC/goroutine/RSS/rusage）、宿主（CPU/内存/swap/负载）、磁盘、各用户数据占用、模型接入、运行参数摘要（server.json 只读回显）、CPU/内存历史 |
| 备份 | 备份列表（用户/大小）、立即备份、按用户恢复（确认弹窗）、删除 |
| 插件 | dsh 插件安装/启停/配置/卸载、Node 与宿主状态、注册的工具/提示词 |
| 设置 | 后台自动刷新（开关/间隔/单次限幅）、备份节奏（间隔/保留轮数）、每日事件上限 |

### 管理台账号与权限

- **首次启动**会自动创建默认管理员 `admin / admin`，同时建一个名为 `admin` 的普通用户世界；
  **首次登录必须修改密码**，不改密除了改密/登出/会话接口外全部 403。
- 账号库在 `data/accounts.json`（0600），密码用 PBKDF2-HMAC-SHA256 加盐存储；会话是
  HttpOnly Cookie（24 小时），接口也接受 `X-Admin-Session` 头。
- **管理员 = 普通用户 + 管理权限**：管理员用户照常出现在用户列表里，root 可以在用户详情
  直接授予/撤销管理员、分配区域、重置密码；撤销管理员不会删除用户世界。
- **root** 拥有全部区域，并且只有 root 能管理管理员账户。可分配区域：
  总览 / 用户管理 / 角色管理 / 记忆管理 / 数据统计 / 系统状态 / 备份 / 插件 / 设置 / 访客。
- 管理台导航按区域隐藏，接口侧同样按区域校验（403 带 `code`：`login_required` /
  `password_change_required` / `forbidden_scope` / `root_only`）。
- 忘记 root 密码：停服务后删 `data/accounts.json` 会重建默认 `admin/admin`（会丢其他管理员账号）；
  也可由另一个 root 重置。

| 方法 | 路径 | 说明 |
|---|---|---|
| GET | `/api/admin/overview` | 总览：服务器摘要 + 用户行 + 最近事件 |
| GET | `/api/admin/system` | 进程 / 宿主 / 磁盘 / 数据目录占用 |
| GET | `/api/admin/stats` | 全局统计（事件直方图走文件扫描缓存） |
| GET | `/api/admin/users/{uid}` | 用户详情（世界快照 + 数据占用） |
| DELETE | `/api/admin/users/{uid}` | 删用户（数据搬进 `data/.trash/`） |
| GET | `/api/admin/personas` | 跨用户角色清单 |
| POST | `/api/admin/users/{uid}/personas` | 直建角色（`persona.created` 事件） |
| PATCH | `/api/admin/users/{uid}/personas/{pid}` | 改角色设定层（`persona.updated` 事件，空字段保持原值） |
| GET | `/api/admin/memory/slots?uid=&personaId=` | 全局记忆浏览（槽 + 成员，不含向量） |
| GET | `/api/admin/memory/search?uid=&q=&k=` | 全局检索（uid 缺省 = 所有用户） |
| POST | `/api/admin/memory/forget` | 撤回 `{uid, memberId}` |
| POST | `/api/admin/memory/revive` | 恢复 `{uid, memberId}` |
| POST | `/api/admin/memory/consolidate` | 巩固 `{uid}`（uid=all 跑全部用户） |
| GET | `/api/admin/settings` | server 设置（server.json 视图） |
| PUT | `/api/admin/settings` | 改设置（校验 + 落盘 + 即时生效） |
| GET | `/api/admin/backups` | 备份列表 + 当前备份配置 |
| POST | `/api/admin/backups` | 手动备份（先提交暂存记忆再快照） |
| POST | `/api/admin/backups/{id}/restore` | `{uid}` 回滚该用户到备份点 |
| DELETE | `/api/admin/backups/{id}` | 删一轮备份 |
| GET/PUT/DELETE | `/api/admin/users/{uid}/model` | 每用户模型配置（Key 脱敏） |
| GET | `/api/admin/users/{uid}/visits` | 访客收件箱/发件箱 |
| POST | `/api/admin/users/{uid}/visits/{id}/accept` | 接受拜访 |
| POST | `/api/admin/users/{uid}/visits/{id}/reject` | 拒绝拜访 |
| GET | `/api/admin/plugins` | dsh 插件列表 + Node/宿主状态 |
| POST | `/api/admin/plugins` | 安装/更新插件 `{source, config}` |
| PATCH | `/api/admin/plugins/{id}` | 启停/改配置 `{enabled?, config?, resetConfig?}` |
| DELETE | `/api/admin/plugins/{id}` | 卸载插件 |
| POST | `/api/admin/plugins/reload` | 重载插件宿主 |

宿主资源采集（`systeminfo.go`）纯标准库：Linux 读 `/proc`；新版 macOS 把
`kern.cp_time` 等内核计数器藏掉了、stdlib `syscall` 对整型键只回原始字节，
所以 darwin 用少量 CLI 采样（`vm_stat` / `ps` / `sysctl -n`，2 秒缓存），
全机 CPU% 是近似值。Linux 侧全部精确。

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

- **事实抽取仍靠规则**：常见偏好/身份/约定能抽，复杂的语义事实还没接模型兜底。
- **计划期对表的 ±60 微调**还没回写「为什么调整」的解释事件。
- **访客协议是异步 MVP**：没有实时跨用户会话、没有关注/黑名单、没有自动过期清扫
  （过期申请在主人接受时按过期处理）。
- **场景容量**只在计划期检查；执行期用户加入还没有挤位逻辑。
- **漫游文案**：solo 会话的台词仍是模板。
- **client/ 的卡片管理界面**：管理台（web/admin）已有完整的卡 CRUD/导入导出/收养；
  正式客户端 client/ 还没有（纯 UI 活，API 形状已定死）。
- **V3 特有字段落库**：导出 PNG 已同时写 `chara`(V2) 与 `ccv3`(V3)，`assets` 写空数组；
  但 `group_only_greetings` / `nickname` / 多语言 creator_notes 仍没有独立卡模型字段，
  导入时会被并入相近字段或随 `extensions` 保留，不参与装配。
