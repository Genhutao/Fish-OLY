# 15 · 自带模型与网关非阻塞化（BYOM）

> 状态：核心链路已落码（`src/remote` + 网关 `begin/take` 改造）。
> 本文是 07/10/12 的**扩展章**，不替代它们；接口面与代理无关的纪律以本文为准。

## 1. 需求与边界

允许用户用**自己的模型服务**，API Key 与供应商地址只存在于客户端。服务器不转发模型流量，
但需要下发"请求包"、接收客户端回包以同步；同时保留服务器网关路径。

三条不可让渡的边界：

1. **隐私**：服务端永不持有 API Key / base URL。`Outbound` 结构上只有"要什么"
   （model_id / prompt / max_tokens / deadline），没有"怎么连"。
2. **非阻塞**：任何等待都不得发生在网关 loop 上。`pump()` 拿不到结果就返回空。
3. **不静默降级**：BYOM 不可用（未接线/客户端未连/能力不足）直接拒绝，
   **绝不**改走服务器模型——那会花我们的钱、却让用户以为用的是自己的 key。

## 2. 为什么不是"再加一个 provider"

原 `LLMProvider::complete()` 是同步接口。`Gateway::pump()` 在网关 loop 上内联调用它。
生产环境此前只有 `FakeProvider`（零延迟纯函数），因此这个问题被掩盖了。

取证结论：

| 事实 | 位置 |
|---|---|
| 同步 `complete()` 接口 | `gateway.hpp` `LLMProvider` |
| pump 内联调用 | `gateway.cpp` `c = target.complete(entry.req)` |
| `GatewayAsync::drive` 把闭包 post 到网关 loop | `async.hpp` |
| 每会话每 tick `submit`+`pump` 一次 | `deliberation.cpp` |

接入任何真实 HTTP provider 后，一次 `complete()` = 一次 HTTP 往返阻塞整片网关 loop。
BYOM 更甚：客户端回包是外部事件，等待时间是秒到分钟量级，根本不能同步等。

## 3. 分层借鉴 multichannel-gateway-cpp（不是整体迁移，也不是全盘拒绝）

调研了该参考项目的全链条：`Task`/`CoroScheduler`/`CurlMultiEngine`/`BoundedSpScQueue`/
`CoroSemaphore`/`when_all`/`CircuitBreakerGuard`/`DirectApiKeyChannel`，以及它的线程门禁。

必须把**领域层**和**执行器层**分开看，不能因为其中一层不合适就拒绝另一层：

| 层 | 参考项目 | OLY | 裁决 |
|---|---|---|---|
| 领域 | 无状态 HTTP 代理：转发完即结束 | 有状态单写者域：车道、熔断、配额预留结算、成本台账、`decision.recorded` 归因 | **保留 OLY**（这些是产品审计面，迁移等于丢掉） |
| 执行器 | 惰性 `Task` + 对称转移 + `CoroScheduler`（post 纪律） + `CurlMultiEngine` 单事件线程 + 有界 `CoroSemaphore` + `when_all` 计数闩 | `GatewayAsync::drive`：每次 tick 每角色 2× `channel`+`std::function` 分配，**无 deadline timer**，`gw_exec` 停止或 op 阻塞时会话协程无限挂起 | **采纳参考项目形态**，见 docs/16 改造项 A-EX |

承认一处此前的判断错误：曾以「OLY 已用 asio + GatewayAsync，具备等价能力」为由拒绝借鉴执行器。
审查证据（docs/16 G4）表明二者**不等价**——OLY 现行方案缺少惰性任务、对称转移、
显式 deadline 与有界并发。这是包袱思维，已撤销。

已吸收的纪律：

| 参考项目纪律 | OLY 落点 |
|---|---|
| 回调线程只 post 就绪句柄，绝不内联 resume | `GatewayAsync::drive` + 本文 `begin/take` |
| 提交后立即返回，结果经 sink 回投 | `LLMProvider::begin` / `take` / `abort` |
| 惰性任务 + 对称转移（无栈增长） | **待落地**：A-EX 改造项 |
| 显式 deadline + 有界并发 | **待落地**：A-EX 改造项（现行仅靠 `req.deadline_ms`） |
| 数据面零临时线程、有界池投递 | E4 门禁（`gate_scan.hpp`） |
| 每 host 独立熔断 + RAII 幂等记录 | P09 分片凭据池 + 熔断滑窗 |

## 4. 架构：谁执行与谁等待分离

```
                   ┌─ 内置路线：LLMProvider.begin(req) ─┐
Gateway::submit ───┤                                    ├─ 在途表（≤256）
                   └─ Remote 路线：Broker.open(packet) ─┘
                                        │
                                   客户端拉取 Outbound
                                        │
                                   客户端本地调自己的模型
                                        │
                                   Broker.deliver(reply)
                                        │
Gateway::pump ─ poll_inflight / pump_remote ─ settle（统一记账）
```

### 4.1 网关异步在途（`LLMProvider::begin/take/abort`）

- `begin()` 只做"登记 + 启动 IO"，**不等待**；`take()` 只读结果槽，无货返回空；
- `abort()` 在到期/取消时回收，避免迟到结果写进已释放的槽；
- 默认 `begin` 返回 false → 回退同步 `complete()`，因此 `FakeProvider` 与既有黄金流逐位不变；
- 在途上限 `kMaxInflight=256`：无界在途等于把队列搬进内存；
- 同步与异步两条路线共用 `settle()`：**结果怎么来的，不改变结果怎么记账**。

### 4.2 远程路线（`src/remote`）

- `Registry`：client_id → {Outbox, 自述 Caps}，RCU 换表；读侧单次 load 得到一致版本；
- `Outbox`：单生产者（网关 loop）/单消费者（该客户端连接）的 SPSC 有界环（64），
  满即拒，不无界堆积；
- `Broker`：无锁信箱。`ref & mask` 定槽，`meta`/`claimed`/`reply` 三段原子投递，
  CAS 后**复核 meta** 以覆盖"槽被回收又装入新件"的竞态；
- 回包校验：`client_id` 必须匹配（另一终端代答 = `WrongClient`）、
  重复 = `Duplicate`、迟到 = `Stale`、超 256KB = `TooLarge`；
- `poll()` FIFO：未到货的队头会挡住后到件（保序），但超时件先从 deadline 索引取出，
  不会让一件永不回包堵死整个队列。

### 4.3 隐私与信任

- 请求包不含任何密钥字段；客户端自行把 key 注入自己的 HTTP 头；
- 客户端回包是**不可信输入**：长度硬上限、错误文本走同一五态分类；
- 客户端自报 token 只作统计，**不作计费依据**（BYOM 不花我们的 token 预算）；
- BYOM 失败不计入网关熔断滑窗：用户的坏密钥不能让所有人的流量降档。

## 5. 待接（下一阶段）

- API 面：`POST /v1/model-bindings`、`GET /v1/relay/pending`、`POST /v1/relay/{id}/result`
  及 WS `relay.job` 下行帧（瞬态信令，零持久化）；
- 会话侧：`CmdAction::ModelResult`（inbox 命令），把回包接到 turn/step 生命周期；
- 幂等与重放：客户端回包落盘为事实，`decision.recorded` 记 `backend=byom` +
  请求包哈希，**重放时绝不重新发起请求**；
- 能力自述的可信度模型：客户端声明的 caps 只影响"要不要发"，不影响服务端工具闸。
