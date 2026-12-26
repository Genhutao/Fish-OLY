# OLY VNext · 架构契约

**状态：目标契约，N0 与后续局部切片已实现；整体架构、容量与 HA 尚未完成验收。修订：2026-12-14。** 本文约束后续设计与实现；现行代码的能力、例外和历史基准分别见 [02-runtime.md](02-runtime.md)、[06-scale-architecture-audit.md](06-scale-architecture-audit.md)。[08-development-roadmap.md](08-development-roadmap.md) 定义执行顺序，[09-continuous-development.md](09-continuous-development.md) 记录当前状态与关键验收证据。文档修订不改变当前 API、数据格式或部署行为。

本文中的“必须 / 不得”是验收要求，“建议 / 候选”是可替换设计。契约编号用于追踪代码和行为测试，不要求复制本文的对象、表名或线程布局。旧实现和旧测试不自动构成兼容义务；已对外发布的行为通过显式版本和迁移处理。

## 1. 目标、不变量与适用边界

目标是高规模、高性能、高扩展性和易运维。规模必须分别描述总目录、活跃世界、历史长度、任务、连接与扇出；不能用建场速度代替持久吞吐，也不能把本机数据外推为集群容量。

| 编号 | 必须保持的契约 | 不作为结构公理的选择 |
|---|---|---|
| C-ID | 身份相等比较完整的带类型 ID；租户边界显式参与定址和授权 | 哈希、前缀、桶号只用于定位与分区，不能代替身份 |
| C-AUTH | 权限、额度和生命周期在权威提交点裁决；披露检查不借用过期索引授权 | 创建者永久权限超集、固定角色树、一切能力都包装为工具 |
| C-COMMIT | 同流事实序号唯一且连续；同一业务提交的权威变更全有或全无 | 固定 loop、单线程、全系统全局顺序、所有状态只能存在日志里 |
| C-RECEIPT | 同一有效请求身份与摘要对应一个可查结果；结果未知不能解释为未执行 | 永久内存去重、无期限保存所有不透明键、靠墓碑缓存证明过期 |
| C-RECOVER | 所声明的持久状态有恢复来源；热恢复有字节、事件数和时间预算 | 必须从创世全量物化、缓存损坏即在前台重建、永久保留原始日志 |
| C-RUN | 已持久受理的工作不随 actor 驱逐、执行器退出或通知丢失而丢失 | 常驻即活跃、tick 等于 turn、每个世界绑定固定执行线程 |
| C-BUDGET | 接入至提交、查询、派生和发送的在途资源均受预算约束 | 用调大常量或把积压移出有界队列维持表面可用 |
| C-EFFECT | 外部效果有稳定身份、可恢复意图、结果去重和未知结果处置 | 无条件恰好一次、租约过期即安全重送 |
| C-READ | 查询声明来源水位与一致性；历史披露受当前有效权限约束 | 所有读取全局同步、读请求必须激活自治 runtime |
| C-MOVE | 持久归属与计算位置分离；迁移可重入，陈旧属主不能成功提交 | 扩线程必搬数据、RPC 返回成功即完成交接 |
| C-OPS | 启停、配置、备份、故障及容量都有可查询状态、期限和失败语义 | 演示入口即生产入口、只靠日志或静态 include 证明可运维 |
| C-EVOLVE | schema、折叠器和接口版本可演进；迁移不丢已承诺状态 | 永久兼容全部实验布局、跨版本派生结果必须逐字节相同 |

世界可经历草拟、单人编辑、有成员运行、冻结和归档。具体创建条件及转换权限由版本化策略定义，不要求所有状态都至少两名成员。Canon、卡片和配置的**内容版本不可变**，当前引用可经授权演进；`canon_lock` 是策略，不是内存容器限制。用户与角色可共用主体和授权接口，但认证、自治及生命周期无需相同。

## 2. 组件、键与所有权

```text
REST / WS / 管理适配器
           │
           ▼
应用服务：命令、查询、身份、配置、任务
           │ 完整 ID → 稳定虚拟分区 → Cell
           ▼
Cell：权威事务存储 + 短状态转移 + 有预算的查询
           │                     │
     可驱逐执行缓存         已确认 outbox / 任务
                                 │
                   投影、WS、模型、工具、归档
```

### 2.1 分区与故障域

- **流**是事件顺序与因果边界；`(tenant_id, stream_id, seq)` 完整定址。跨流没有隐含顺序，必要关系显式记录。
- **虚拟分区**是稳定的持久归属、限额和搬迁单位。哈希算法、分区空间及映射版本可查询；不得因 worker/loop 数变化对全部业务键重新取模。
- **Cell** 承载若干虚拟分区，是容量与存储故障域。进程可合并部署，计算 worker 与 Edge 可独立扩展；不为模块边界强制引入 RPC。
- **lane / actor** 是计算机制。同流可并行准备候选，由提交点验证版本并整序；actor 可换核、退出和重建。
- 会话 ACL、流头、当前态、命令回执及需要原子变化的任务尽量同分区。跨 Cell 工作采用持久工作流；严格跨域额度使用预分配托管额度等有明确正确性证明的机制。

全租户目录不要求全量驻留或广播。归属缓存、权限快照、在场表与路由索引均可按预算淘汰；淘汰不删除持久存在性、恢复资格或自治资格。

### 2.2 模块依赖与权威

依赖方向：`app 装配 → API/管理适配器 → 应用服务 → 领域逻辑与存储端口`。存储、身份提供方、传输和模型适配器由装配层注入。领域层不得依赖 HTTP、环境变量、具体 Server 或文件根路径。

| 状态 | 权威来源 | 可重建部分 |
|---|---|---|
| 世界履历 | 已提交事实及受保留协议保护的历史基线 | 尾窗、时间线和历史查询索引 |
| 当前态、ACL、生命周期 | 与相关事实原子提交的版本化状态 | 进程内只读快照 |
| 主体与凭据 | 持久身份目录；凭据发行/验证有独立协议 | 按键缓存、短期授权许可 |
| 命令 | 持久 inbox、回执及命令身份有效期记录 | 等待槽、通知与查询缓存 |
| 自治与外部工作 | 持久任务、尝试记录、结果和费用预留 | runtime、timer、worker claim 的本地镜像 |
| 记忆与检索 | 来源引用、稳定记忆身份、人工覆盖与版本 | 候选索引、排序缓存和向量/词法索引 |
| 配置与账本 | 配置修订、发布记录；额度预留与结算记录 | 配置快照、统计聚合 |

不得把滞后检索索引作为授权或结算权威。权威当前态与事实的对应关系、可恢复基线和源位点必须可校验。

## 3. 写入、确认与恢复

### 3.1 分区事务与命令生命周期

建议的逻辑记录如下；表名和物理布局可替换，原子性与版本约束不可省略。

| 记录 | 关键约束 | 职责 |
|---|---|---|
| 分区归属 | `partition_id, owner_epoch, phase` | 在业务提交所在存储域验证写权，归属切换排除旧写者 |
| 流头与有界当前态 | 完整流键、`head_seq, state_revision, policy_revision` | 冲突裁决与有界激活，不把长集合塞进不断增长的单行 |
| 事实 | 完整流键 + `seq` 唯一；稳定事件 ID、schema 与因果 | 一个业务批原子追加 |
| inbox / 回执 | 租户、主体、动作域、资源、命令身份唯一 | 规范请求摘要、受理状态、结果引用和保留期限 |
| 任务 / outbox / 账本 | 稳定任务 ID、attempt、generation、费用票据 | 可恢复后续工作与一次结算 |
| 投影与检查点 | 源版本、位点、格式和摘要 | 派生更新与断点原子推进 |

提交必须在同一事务域验证 `ACTIVE(epoch)`、权限、生命周期、额度和预期版本，再分配序号、写事实、更新当前态并写终态回执和后续任务。实现必须处理写偏斜和授权检查后变更的竞争：用足够的隔离级别、版本条件或有序行锁证明正确性，不能只做事务外预查。归属切换与业务写的栅栏在同一权威域生效；不要求每条写都取得分区独占锁。

复杂规划、压缩、检索和远程调用在事务外完成。安装结果时重新验证所依赖的版本；失效后有界重算或给出明确终态。不得持事务锁等待模型、网络或其他池的容量。

- 短命令可直接提交终态。异步接口的 `202 accepted` 必须表示 inbox 和待处理回执已达到声明的持久级别；易失排队只能作为明确命名的实验协议，不能冒充持久受理。
- `accepted → running → committed / denied / cancelled / failed` 是命令业务状态的示例；状态转换须持久、可重入。`unknown` 是观察者或外部尝试的不确定性，不能凭超时把可能已提交的命令改成失败。
- 取消已受理命令须与执行竞争；已经提交时返回原结果，不能报告取消成功。当前 PostgreSQL 适配器提供受控取消：锁序为 partition SHARE → stream UPDATE → receipt UPDATE → quota accounts → reservation → task UPDATE，重验当前 owner epoch、流 lifecycle 与 actor 当前 ACL；同主体取消要求 write，代他人取消由服务层要求 manage 并把固定 actor/principal 交给存储层在同一事务核对；仅当命令没有 attempt、结果日志、候选、outbox 或其他费用证据且无核对/审计/恢复 hold 时，将回执和 inbox 置为 `cancelled`，把 ready/claimed 且无 attempt 的任务置为终态，释放属于该命令待处理任务且仍为 `reserved` 的固定任务票据，并在同一事务释放受理条数与字节。存在派发尝试、结果/候选/journal/outbox 或不可归属待处理任务的费用证据时返回明确拒绝，不猜测外部效果；同键重放返回原 `cancelled` 终态（不比较调用方重建批次字段，也不因后来 retention 配置变化失败），COMMIT 回复丢失保持 UnknownCommit。已派发的外部效果另按 §6 对账。
- 持久受理后再次检查当前 ACL 和生命周期；失效命令以可查询拒绝终态收束。接入鉴权与资源限流先于占用昂贵资源；无权限的未受理请求不强制写进目标世界事实流。

### 3.2 持久级别与结果证据

| 级别 | 成功所代表的证据 | 明确不保证 |
|---|---|---|
| 本机持久 | 权威事务已按可信存储的刷盘契约完成 | 主机/介质永久丢失时零损失 |
| 单故障域可恢复（生产 HA） | 提交已到本机和批准的可晋升持久副本；接管保持该确认集合 | 任意副本可晋升、同步目标不可用仍持续确认、跨区域零损失 |
| 异步灾备 | 在本机级别确认；独立报告已复制且验证的前缀 | 未复制尾部、固定一个复制周期的 RPO |

初期先验证本机事务闭环；生产 HA 单独验收，不沿用现有 quorum/租约名称推断保证。建议复用成熟事务存储与 HA 管理，停止把当前 replica.promise 继续发展成自研选举/成员变更协议。旧异步复制可留作受限实验或明确 RPO 的灾备工具，不成为新 HA 的确认依据。

PostgreSQL 适配器的 HA 候选可采用指定同步晋升目标与远端刷盘；`remote_write` 不等于远端持久。旧主必须被有效隔离，候选覆盖已确认提交；失去合格同步目标时停止该级别确认，不静默降级。切同步目标先追平并受控交接。自动化由成熟 HA 组件承担，负载均衡摘流不等于 fencing。

**数据库行可见、事务已提交与达到 HA 确认级别必须区分。** 提交超时或连接断开后，可见回执只能证明相应本地提交，不能独自证明远端刷盘。存储适配器输出绑定实例、角色代次与提交位点的证据；故障切换后旧证据必须重新验证。

发布按用途分层：

- 成功回执、不可逆效果派发、严格 WS 历史与严格导出，必须满足其声明的确认级别；投影完整性不得跨过缺失或未判明批次。
- 普通查询可使用有水位的滞后投影，声明它的持久级别；`min_seq` 提供读己之写的有界等待。不得把仅本机可见的行包装成已 HA 确认。
- 结果未知时停止该流或有因果依赖的严格发布，按原命令身份核对。通知、连接返回值或行最大 ID 不能代替提交证据；不得因此停止无关分区的所有读取。

HA 适配器必须在启用前选择并验证证据取得、未知结果核对和重建方式。逻辑解码的事务边界、确认前缀和版本化投影是候选机制，不是所有后端及所有读取的强制前提；若选择它，必须同时解决 timeline、断槽、WAL 保留、基线和背压。没有足够证据时关闭对应保证，不能降为扫描任意可见 outbox 后直接派发。

### 3.3 幂等、保留与有界恢复

**C-RECEIPT：** 有效身份为租户、主体、资源/动作域与命令身份的组合，绑定版本化规范请求摘要。同身份不同摘要拒绝；窗口内同身份返回原结果。未知结果的查询不得因缓存未命中就当作新请求执行。

有限存储无法永久识别任意历史不透明键。目标协议采用可验证的签发代次/期限或等价的持久有效期证据；拒绝伪造和未授权签发，服务端检查有效期，客户端不能任意回填时间。详细回执清理后，过期身份仍可被识别并返回 expired；业务唯一键可提供更长去重。兼容任意旧键时必须另定义保留承诺和升级方式，不悄悄套用新保证。墓碑是缓存或加速索引，不是无限期正确性的唯一证据。

受理时间、到期策略、代次和结果保留信息持久化。重启不得从当前时间重算整个窗口。runtime 的成功 claim 只保留工作集，不能形成每世界终生成功次数上限；过期判断与去重由同一持久协议负责。

请求身份期限只限制新的受理，已受理工作的执行截止点另行记录；身份到期不撤销已经受理的任务。accepted/running 及存在未知提交或外部尝试的记录、费用预留和必要核对证据，不得仅因重试窗口结束而清理。查询仍可在授权范围内取得未收束状态；对账超过期限要告警并显式升级处理，不能伪造终态后 GC。终态后的结果保留、身份过期证明与审计保留分别计算。

**C-RECOVER：** 热恢复读取一致的完整基线及有界尾部，ACL、回执、任务和账本有独立索引，不靠读全史补齐。基线绑定流/分区、源位点、schema、编码器/折叠器版本及摘要；按页或块校验。大历史查询走预算化查询/重建任务，不回退到 reactor 同步全链物化。

损坏或过时的派生缓存可丢弃，进入受预算的后台重建；返回 rebuilding、可用旧水位或明确不可用状态。权威基线损坏则停止相关范围，使用验证备份或其他合法副本；不能以空默认状态继续。只允许在能证明不会删除已确认数据的协议下修复未提交残尾，完整坏帧不能因“位于末尾”就被删除。

归档、检查点、复制、分叉引用、订阅保留和合规策略共同约束 GC。实现维护可回收范围与阻塞原因，先持久写对象及校验清单，再原子发布索引；删除不早于所有必要恢复锚和读者要求满足。若存储已有原生压缩/备份机制，复用其事务语义，不另造一份不一致权威。

### 3.4 现有段存储的单节点验证切片

本节仅说明旧切片的定位：SegmentStore、共享 WAL、GroupSegmentLog 仍按现行模式运行，旧 `202`、同步水位和能力拒绝不因本文修订改变。现状及配置见 [02-runtime.md](02-runtime.md)，已核实限制见 [06-scale-architecture-audit.md](06-scale-architecture-audit.md)。这些模式不是目标存储能力矩阵，也不是目标协议的生产实现。

### 3.5 本地共享提交域：首个验证切片

历史切片证明了不同逻辑流可以共享物理组提交，完整流标识、逐流序号和链校验仍独立。JournalDomain 的唯一写权、容量唤醒、完成槽及真实同步后发布可作为复用材料。旧段/共享/分组布局、启动发现和独占收尾协议不能替代本章的事务、授权、回执、GC 与 HA 契约。无需先补齐三模式 parity 才进入目标切片；在旧数据退出前保留拒绝保护和只读转换能力。

## 4. 异步执行、池、轮询与调度

### 4.1 执行与生命周期

actor 是可驱逐的物化工作集。世界存在性、自治开关、到期任务和已受理输入在持久层；驱逐不得清除它们。查询不启动自治；并发激活合并，恢复在隔离执行域分页准备，仅在所有者上短时安装并验证 generation。

reactor 和活跃 lane 不执行同步磁盘、全史重放、长计算或阻塞等待。有合格原生异步接口则直接组合；不可异步库由定容阻塞 I/O 池隔离，与 CPU 池分开。CPU/IO 池满时等待 credit、拒绝未受理工作或执行声明的降质策略，不回退到 owner 内联重负载。线程和连接按预算复用，不随每请求、每会话、每定时器创建。

状态只在明确所有权或事务协议内变化。跨域传递不可变负载、句柄和结果；必要锁有等待上界与锁序，不把“禁止任何锁”或某文件白名单作为正确性证明。每次异步操作先取得额度并登记 ID、generation、deadline、完成槽，再启动；成功、取消和超时只由一个终态获胜，迟到回调不得访问复用对象或重复释放/结算。

### 4.2 就绪调度、时间与公平性

只调度就绪邮箱和到期任务，不周期扫描全部目录。入队和 scheduled 标志的竞态必须保证不丢唤醒；每次执行同时限制条数、字节和运行时间。通知可合并或丢失，正确性由持久任务索引和有限补查保证。远期任务保存在索引，近期待办进入小堆或时间轮。

持久任务用墙钟期限/逻辑锚；进程内等待用单调钟。跳时、暂停、重启和驱逐有明示推导规则。tick 是唤醒机制，turn/step 是业务状态；合并唤醒不能无条件增加 turn，也不能丢精确导演任务。自治可在无 runtime 驻留时保持未来唤醒资格。

交互、确认/撤权/取消等控制工作、后台派生各有权重、最低服务和保留容量。后台可降级，但不得永久饥饿；只能丢弃尚未持久受理且声明可重算的提示，不丢任务或已受理命令。

### 4.3 端到端资源预算

预算包含项数、字节、并发、最长等待及执行成本，并具租户/连接局部额度和进程总额。范围覆盖解析、跨核 post、完成回调、待写事实、写入在途、查询工作集、订阅缓冲和压缩缓冲。申请顺序不能形成持满一个池等待另一个池的环。

应用变更或生成大事实批之前取得下游额度；所有模式统一背压，不把积压从有界队列搬到 pending vector。拒绝发生在持久受理之前；已持久受理任务保留可恢复状态。批次同时受条数、字节和最大等待限制，后台 backlog、WAL、投影与归档积压也纳入容量。过载先合并可重算工作，再拒绝新请求，报告原因、重试策略和实际水位。

### 4.4 当前 PostgreSQL 预算切片（已验收边界）

`PostgresStoreOptions` 已提供固定容量连接池：`pool_size` 范围 1..64、默认 1，`pool_acquire_timeout_ms` 必须为正数、默认 5000 ms。打开时连接并验证首槽，其余槽懒连接；一次操作在整笔事务内独占槽位，坏连接回收后重连。等槽超时在事务发送前返回 `cell.pool_exhausted`，写操作归为 `NotCommitted`；不能把它解释为 COMMIT 未知。

`client_query_timeout_ms` 必须为正数、默认 30000 ms，对每条查询（含 COMMIT 与协议清理）使用单调时钟绝对预算，响应持续到达不延长期限。它不是整笔事务预算；pool 等槽预算和 connect 预算独立。COMMIT 发出后超时/断连且缺乏确定证据时仍为 `UnknownCommit`，须按原命令身份核对。libpq 在 DNS/connect-start 阶段仍可能同步阻塞，需规避 DNS 阻塞时配置 `hostaddr`；该切片不证明所有调用均无阻塞，也不构成端到端延迟或 HA 保证。

定向 `[pool]` 14 个用例、4051 条断言包含既有 writer pool 测试，并非 14 个新增 PostgreSQL 用例；deadline 定向 5 个用例、279 条断言。故障测试仅在显式专用回环测试库上启用，详情见 09。

`bench/cell_pg_bench.cpp`（`oly-cell-bench`）提供 Release CellService→PostgreSQL 同语义基准：真实签名/Admission/Commit/重放/授权回执查询/历史分页，按单调时钟输出 p50/p95/p99/max 与吞吐；DSN 仅接受显式回环专用测试库并脱敏错误。该基准只声明 `local_flush; cell_service; postgresql; no_http`，不含 HTTP/网络 RTT/HA/PITR，专用库会保留随机测试数据。

### 4.5 任务存储执行域（已提交）

`e569a84` 已提交 `TaskStorageWorker`：独立 1 条线程，注入 TaskStore factory/executor，PostgreSQL factory 在线程内打开独立单槽 store。control 队列默认 32、允许 1..1024，tick 合并，quiesce 为优先且可合并的屏障。stop 使用 steady-clock deadline，重复请求只可缩短期限，仅在 pump 之间检查，不能抢占当前阻塞调用；逐查询期限不保证整笔事务、启动、join 或总停机期限。stop report future 持有 owned handoff，已知结果保留原 claim/intent/completion，未决项保留 claim ref；宿主必须保留 future 并消费结果。handoff 只转移进程内所有权，不是 durable 结果交付；join 只证明线程退出，不代表业务完成，locally_drained 也不证明持久 ready/unknown 已收束。独立 `oly-task-worker` 正式入口已提供（真实 HTTP provider、strict env、默认期限收束与恢复要求、优雅停机）；`oly-server` 与统一运维编排尚未接线。

runner 在 poll 抛异常时保留已输出的部分结果，prepare rejection 保留完整业务结果批次，start 前先登记可能已发送的 active 项。`take_handoff() noexcept` 使用 open 时预分配容量，不分配也不调用存储。executor 的 `completion_capacity=64` 约束已排队及停机期间可发布的全部结果（含重复/迟到项）；poll 调用方须提供空 out，或预留至少 limit 个额外槽位，runner 始终清空其预留缓冲。违反容量前置条件可在收集前抛错，不适用后续进度保证。其余异常 poll 如仍有可发布项必须交出至少一项，空 poll 证明没有就绪结果。cancel 返回前封闭该任务的 publication，保留已知结果并使其立即可 poll，之后不得再发布；每次 start 最多发布一个 completion，新 start 才重开发布资格。worker 收尾依赖这一契约。

`d6509e6` 已提交线程预算，新增 `cell_io`、`strict_read`、`task_storage`；API library 入口自身拒绝 `cell.io_threads > 64`（允许 0..64），不只依赖 CLI 检查。预算登记不代表已接入生产模型任务。

## 5. 查询、订阅与权限

查询服务按索引分页读取权威范围或有来源水位的投影，不要求 actor 常驻。分页锚定上界、格式版本和权限域；历史 `at_seq` 使用合法检查点加有界折叠，超预算转重建任务或明确返回期限/保留范围。不能把截断结果伪装成完整历史。

`min_seq` 必须绑定完整流 ID、所需投影和确认级别。只有相应投影的完整连续应用水位达到该值、且其来源满足声明的确认级别时，才返回“已满足读己之写”；跨流使用水位向量，不拿某流的最大值代表所有流。等待到期、投影重建、历史超保留或无法验证确认级别时，返回明确的 not_caught_up、rebuilding、resync_required 或 unavailable 及可公开水位，不能把普通滞后结果作为成功。权限检查仍可拒绝该读取，`min_seq` 不授予历史披露权限。

WS 先建立水位提示，再取得符合声明级别的上界 H，分页补发到 H，随后按同一游标追索。提示只加速；丢通知由有界补查恢复。游标表示已扫描范围，可跨过不可披露事实，但只能在对应可见帧发送后推进。客户端按已处理游标续传并按事件 ID 去重。慢消费者超预算断开；超保留窗口返回 resync/快照协议，不永久为连接保留全史。

HTTP、WS、后台任务和模型上下文共用资源动作授权。历史披露使用当前权限，不用历史成员资格绕过撤权。短期许可须绑定资源、动作、权限版本和期限；撤权先停止签发新许可，只有旧许可失效或屏障回收后才报告 effective。在途已发数据不可撤回。暂停/重启必须使旧许可安全失效。严格动作在权威不可达时拒绝；访客凭据仅能访问会话绑定公开切片。

派生消费至少一次，按源位点去重；投影修改和断点原子提交，缺口查权威范围。跨流查询声明各自水位，不假造全局最新。

## 6. 自治、记忆、导演与账本

### 6.1 可恢复任务与外部效果

自治、模型、BYOM、工具、归纳和反思采用稳定任务身份。任务持久记录输入引用、策略/上下文版本、因果、逻辑期限、attempt、generation 和费用预留；runtime 不持有唯一 continuation。

状态区分 ready、claimed、dispatching、result、需要对账的 unknown 和 terminal。外拨前意图及尝试状态须达到所需确认级别。worker 声明用短事务，远程调用不占事务锁；结果以任务 ID 与 generation 回到提交点复核冻结、权限、取消和上下文。彼此独立的角色可并行准备，最终事实仍整序。

在出站边界崩溃后，claim 超时不能证明外部未执行。有供应商幂等键才按原键安全重送；否则查询、对账或报告不确定。取消等待不等于撤销副作用。一个票据只结算一次，缺失 usage 不默认为零；结果、结算与取消竞争有唯一收束规则。不可信外部工具须有合格隔离后端，缺失则拒绝。

worker 失主后的重新声明必须提升 generation，并拒绝旧代次后续提交和新的派发授权。只有持久证据能证明尚未进入 dispatching 的尝试，才能直接回到 ready；已经进入或可能越过派发边界的尝试转 unknown/对账，再依据供应商幂等或结果查询决定续做。派发资格由可验证的短期许可或受控出站域管理，撤销提交权不能被误认为已阻止旧 worker 继续外拨。无法证明旧派发者失效时暂停冲突尝试，不能一边启动新尝试一边寄望旧结果被提交栅栏丢弃。

### 6.2 已知任务结果日志（0006；已提交验收）

`0bf7db9` 已提交 `schema/0006_task_result_journal.sql`。journal 保存不可变的完整 known-result 证据，单 record 上限 16 MiB；outstanding 结果按 key 分页，每页至多 64 条。retain 事务验证当前 ACTIVE owner epoch、结果 origin ACL，以及精确 task generation/attempt；prepare rejection 可在尚无外拨 attempt 时保留结果。outstanding evidence 会阻止 recovery/retry、转成 unknown 或再次 dispatch；attempt intent 插入及 sent 更新（包括 sent replay）亦受保护。

versioned 大端 bounded `OLYR v1` codec 编解码原始 `TaskKnownResult` 的 claim/intent/completion 与 `CommitBatch` 全 16 字段；运行元数据和待确认 fresh 批次不属于此不可变 journal payload。runner 先确认 journal retain，再安装业务结果；retain/install 未决时缓存 known result 并重试。`install_result` 与对应精确 terminal receipt 同事务提交并标记 installed；没有 standalone ack，既有 terminal receipt 不能确认新安装。解码只恢复证据，不授权用原 `CommitGuard` 直接提交。

未启用 candidate 的 schema 6 路径在重启后仅按当前 epoch 有界扫描 outstanding；只有显式装配的 `TaskResultRevalidator` 读取当前 authority 与完整业务状态并给出可安装 batch 时才尝试安装。没有 callback 时不安装、不用旧 guard、不发外部请求。扫描在没有本地 active slot 时，会先接管解码的原结果证据和完整 fresh 安装命令，再调用安装：UnknownCommit、适配器异常，或事务已提交导致记录从 outstanding 消失，都继续按同一完整命令核对；不再重新调用业务重验证生成另一批命令。handoff 的 `requires_revalidation` 标明原 guard 不得直接安装。journal_confirmed 的本地结果在版本冲突后可进入显式 revalidator，但原 journal payload 与 completion 不会被改写。

`TaskStorageWorker` 默认要求 journal 并在 readiness probe 失败时不进入 running；shutdown 在 storage lane 做有界 flush，失败时 owned report 仍保留 handoff，`take_handoff()` 本身不访问 PostgreSQL。宿主在 join 后可通过 `stop_report_after_join() noexcept` 借用 future 中的原报告，promise 发布失败时借用 worker 保留的报告；join 前返回 null，指针仅在 worker 存活期间有效。此读取不分配、不等待、不转移所有权，也不构成持久交付；promise 发布失败尚无故障注入验收。

纯文本任务组件已通过实际回环 HTTP+PG 验收：同事务受理 receipt/inbox/ready task、严格有界 envelope/result、配置三元组绑定的 HTTP executor、同存储车道 factory 与纯文本 business revalidator。外拨前预分配结果批次，成功取结果后的物化和取消交接不再分配；源 `take_or_abort noexcept` 关闭 publication 时返回已经发表的结果。重验证只允许纯文本结果与唯一完成 fact，并读取当前 owner/ACL/head；不允许凭已知模型输出携带其他业务修改。缺失 usage 不当成零，外部未知不盲重发。此处仅接受组件能力；正式入口现已具备生产模式与显式安全引导（§8.1.27），但宿主需独立持久保存原证据及 exact `pending_install_confirmation`，方可消费 stop report。验证数字及剩余边界见 09。

独立恢复格式 `OLYC v1` 保留完整运行元数据及 exact fresh 安装批次，单帧上限 50,331,904 bytes；`OLYH v1` 包含 store namespace、唯一 handoff ID、来源分区/epoch、collection_error、至多 64 个 known results 和 192 个 unresolved refs，整体上限 64 MiB，SHA-256 覆盖 header 与 payload。完整结构预检先于解码分配。fresh 与原始认证身份/摘要保持一致，journal bytes 与原始 canonical evidence 相等；guard/epoch/版本/时间独立保留。解码不授权安装，标志不是持久确认，超限保留调用方所有权。

`TaskResultInstallationReader` 是当前 ACTIVE epoch 与当前 origin ACL/lifecycle 下的只读权威确认端口：一致事务按 partition→stream→task→journal 锁序核对 immutable evidence、installed 命令/摘要、完整认证终态回执及 task.result。它可确认 epoch 已推进后的原身份/摘要安装，不改写旧 guard，也不证明任意旧 batch 字段逐一相等。missing/outstanding/unproven/error 均不能丢弃待确认记录或启动外拨。编码和确认读取本身不是完整宿主持久交接。

本地 `TaskHandoffSpool` 已实现独占目录、不可变 no-replace 发布、逐项检查 flush/close、exact-ID 幂等重试及有界验证读取。未知发布保持原 ID/bytes，目录内 orphan temp 计入预算且不自动删除。POSIX 使用文件 fsync 和 parent fsync、link/unlink 保守双份预留；Windows 使用 FlushFileBuffers 与 MoveFileExW WRITE_THROUGH，本轮只有 Windows 实际运行，不能扩张为通用断电/HA 保证。格式化 ID 不作数值排序依据。

`TaskStorageHost` 借用报告发布，外置 shutdown slot 保留 worker 和 future；失败重试同一身份，未确认发布不得释放所有权，未解决 slot 销毁为 fail-stop，独立子进程验收。保守核对器有 pending 只做权威确认，无 pending 只回存原 journal，不触发外拨、安装或业务重验证；无 ack/退役资格。正式入口尚未接入；runner 的 candidate 恢复接管与安装前持久候选已在下述显式 opt-in 切片落地，完整宿主恢复接管、未决 claims 收束及文件退役仍未完成。promise 发布失败与 allocation-exception 路径尚未注入。详细测试及跳过项见 09。

**安装候选（0007；组件已验收）**：独立 canonical `OLYB v1` codec 按声明顺序保存 `CommitBatch` 全 16 字段，含完整认证字节；大端编码、整帧（含 header）上限 16 MiB，完整结构预检先于解码分配，编解码均调用 `validate_batch`。编码不认证、不证明 freshness，也不授权安装。

候选引用计算的内存优化已验收：固定 v1 domain/full-key 前缀以栈数组保存，双 span SHA 顺序处理 prefix 与 OLYB，去除包含整批次的拼接副本。原 OLYB 编码缓冲仍有界分配，候选引用格式与摘要算法不变；兼容性由冻结 SHA 向量与旧拼接 oracle 比较，未提供候选时延或吞吐基准结论。

`schema/0007_task_install_candidates.sql` 与 `TaskInstallCandidateStore` 已实现每个完整 `TaskResultKey`（tenant/stream/task/generation/attempt）至多一个 immutable candidate，绑定原始 journal digest、canonical batch bytes/digest 与确定性 candidate ID。完整 scope 在事务中校验；同候选重试幂等，异候选冲突，不替换或删除。runner 先确认原结果 journal retain，再确认 candidate retain，之后才安装；retain/安装未知时保持同一完整 batch/ref 的所有权。`install_candidate` 只加载已持久化 batch，在业务事务内原子关联 candidate installed、journal installed、task terminal 与精确终态 receipt；直接绕过 candidate 的 journal 安装由 schema 栅栏拒绝。

当前 ACTIVE epoch 下按完整结果键扫描 unconfirmed candidates，每页 1..64 条，原 journal 与 batch 合计按 16 MiB 页预算（首个最大行可超页预算，最多 32 MiB）；installed/unconfirmed 仍可扫描，不能因 journal 不再 outstanding 而丢失确认资格。runner 接管已保存的 exact batch，不改写旧 guard、不生成 successor；`confirm_candidate` 在当前 authority/ACL 下核对精确 candidate link、原 journal、task.result 和完整认证终态 receipt，只有 positive confirmation 后才记录 confirmed 并退出未确认索引。缺失、冲突、版本失效、未知或未证明均保留证据并保守阻塞，不构成 negative proof。

`TaskRunnerOptions.candidate_required` 与 `TaskStorageWorkerOptions.require_install_candidates` 都须显式 opt-in，默认 `false`；启用要求 journal、candidate store 与 schema 7，worker 在存储车道先做 readiness probe。`f4b343a` 的已验收基线无 exact-key lookup，候选模式禁用 journal-only 恢复。当前增量已实现并通过定向与完整回归的独立 `TaskInstallCandidateLookup`：一致事务验证当前权限、精确原 journal 与完整认证 origin，仅 outstanding 且可安装时允许 absence；包含 installed/confirmed 候选并保留原 guard。支持此端口的 runner 在无固定 pending 时才能按精确结果采用保存候选或显式业务重验证；首次 fresh 提案明确 retain conflict 可再 lookup 并采用并发 winner，Unknown/异常后的 pending 固定。未实现端口的适配器仍保守阻塞。本片定向 28 个用例/455551 条断言、完整 Release CTest 18/18（94.48 s）通过；详细计数、跳过项及失败修正见 09。尚无 negative resolution、successor candidate、文件 ack/退役或正式 server 装配，不能据此声明完整宿主持久交接或 N2 完成。

本轮 candidate 定向 30 个用例/113962 条断言通过；schema 7 独立 restore fixture 7/7、3.534 s、无 SKIP，包含 pending 1、installed/unconfirmed 1、confirmed 0，全键/全行/schema/sequence 对比及恢复后 immutable/delete/deferred-proof 拒绝、FK 23503 检查通过。修复 5 处旧 PG 夹具的随机分区碰撞后，最终 Release CTest 18/18、93.19 s（PG 32.97 s、fail-stop 0.05 s），Catch2 898 个用例中 897 通过/1 因 OS 符号链接权限跳过，3499336 条断言全部通过，三项专用 PG DSN 显式启用。首轮失败诊断及恢复证据见 09；不覆盖断电或 HA 保证。

schema8 永久安装栅栏已通过定向与全量验收：独立 prevention 端口以 exact candidate ref 与原证据为幂等请求，当前权威事务确认尚未安装后禁止该候选；candidate 与 stream 的行版本屏障及依赖写检查防止旧 RR 快照绕过。scan 排除 prevented，lookup/confirm 返回 `cell.candidate_never_install` 而非 absence；原 journal 与 pending 仍保留。runner 不自动禁止、重派发或释放证据；`0747b2a` 基线中的 prevented 恢复项仍可能占用有界 active 槽。当前进度增量已通过定向与完整回归：仅尚无本地 owner 的新 journal 项先 lookup，明确 never_install 则保留 durable journal 并继续游标，不建槽；其他错误和异常先接管，已有 active/exact pending 不释放。该变化不构成所有权退出。迁移先停写并排空旧写事务、快照与 prepared；不以 DDL 锁替代该前置条件。当前仍无 successor 安装、文件 ack/退役或正式 server 装配；证据提案进度见下一段，不改变前述已提交切片的验收范围。

schema9 新增独立 `TaskInstallSuccessorProposalStore` 与不可变后继提案表，每个完整 result key 至多一条提案，以完整 scope、原 journal digest 与精确前驱引用绑定永久 prevented root。首次 retain 验证当前 ACTIVE epoch、完整四版本 head、完整认证身份/摘要及当前权限；精确 replay 在当前权威校验后保留原 batch、guard、创建 epoch 与时间。lookup 仅在上述关系完整有效时返回 absence，错误不转换为 absence。每次操作独占一个连接 lease，UNKNOWN 保留确定性提案引用供原请求核对。提案只保存证据；没有 head 激活、安装资格、runner 自动提案或旧路径豁免，root 的永久禁止与 schema8 proof 继续成立。编译和运行验收证据见 09；唯一安装资格及精确 successor binding 仍待下一协议增量。

schema10 的显式 successor 激活、精确安装及正向确认组件已验收。每个结果键至多一条 activation，引用不可变 proposal 与 prevented root；首次 installed link 在同一业务事务的第一条 DML 前预绑定，最终依赖 proof 核对 journal/task/完整终态 receipt，原 root 永不补装。旧路径保持禁止，runner 默认不采用，fixed pending 不释放。完整 Release build、联合定向 59/2918633、CTest 18/18（107.41 s）、独立六场景和 source schema10 逻辑恢复通过，完整计数与失败修正见 09。SQL 证明精确关联及最终状态，不独立证明 opaque OLYB 的每项业务效果；任意 direct SQL 的完整业务执行证明与 role isolation 不在此片验收内。

后继恢复前置组件已验收：OLYC v2 在完整 v1 帧后追加固定 96 字节 predecessor/successor 引用，无 binding 仍写原 v1；OLYH v1 承载嵌套 v1/v2 且外层预算不变。独立只读端口提供 exact discovery（proposal-only 为 absence、错误不转 absence）、有界 unconfirmed activation 扫描（包含 installed、排除 confirmed、完整 key cursor）和零 DML 的 exact installation confirmation（不写 confirmed_at）。完整 Release CTest 18/18、958 个用例/9363129 条断言（1 OS 权限跳过），恢复读取组合定向 4/215129（3 个真实 PG、1 个模拟端口）；schema 未变。

`TaskRunnerOptions::successor_recovery` 默认关闭，直接开启要求 journal、候选门禁及同一个 TaskStore 的精确候选查询、后继读取和后继安装端口。存储线程也可用 `require_successor_recovery` 开启，启动前在存储车道检查 schema10、权限和当前 epoch。每轮另读至多一页未确认 activation，独立游标与原扫描共用每页数目上限，只有空页重置游标。先验证全页顺序、完整键、累计字节和批次引用，再按可用槽位接管。新 journal 行遇到永久禁止时，精确发现确认尚无 activation 才可释放临时槽。发现失败会保留原证据并独立重试。已有活动项及固定 root 不被替换。

接管后仅向专用端口传递原 journal 和双引用。确认必须同时匹配完整身份、摘要、终态、结果码和结果字节，且包含提交证据和结果版本。已知安装成功时仅重试确认。其余写入观察仍可通过同绑定正向证明完成，旧 owner 则立即停止本轮。未完成项通过 OLYC v2 交接。恢复不执行 prevent、propose、activate 或再次派发。旧 root 的固定批次退出与交接文件退役仍待独立证明。

OLYC v1 未标明候选模式。核对候选管理的交接记录时，调用方须显式选择 `TaskHandoffReconcileOptions::exact_root_required` 并传入 `TaskInstallCandidateResolutionReader`。通用旧路径只证明命令身份与摘要对应的安装，不能区分结果相同的原批次和后继。严格模式从完整结果键和原待确认批次派生 root 引用，每项最多一次存储调用，缺端口或出错时禁止回退。`root_prevented` 只证明该引用永久禁止，不能用作业务完成、费用释放、重派发、删除文件或释放活动槽的依据。带双引用的后继始终走后继专用只读证明。

`TaskRunner::take_prevented_root` 由调用方在同一存储车道显式调用。启用后继恢复且持有已确认 journal、未安装的原批次时，先核对完整结果键和原批次派生引用，再要求同一存储适配器给出当前权威下的精确永久禁止证明。失败或证明不一致时保留原所有权。成功时移交完整 `TaskKnownResult`，关闭对应执行器发布、清理同键恢复等待并释放活动槽。调用方须保管返回的证据。此操作不触发后继激活、费用释放、业务完成或文件退役。

`TaskStorageHost::request_prevented_root` 接收完整结果键、原批次引用和独立的唯一交接 ID。一次只接受一个未完成的移交。宿主预留一条已知结果和同键未决引用，存储线程在两次 pump 之间执行权威核对，成功后向宿主发布 `retained` 状态。宿主调用 `publish_prevented_root` 把证据写到独立的 OLYH 文件。关停会关闭排队请求、等待执行中的请求完成，join 后先发布待保存的原批次，再发布普通关停快照。任何一步失败都保留尚未发布的证据和 ID，只有两者均确认后才允许释放关停槽。宿主须为每次新移交提供新 ID，内存移交直到文件确认前仍有进程丢失窗口。

已验收边界：外部效果已完成但在 journal retain 前崩溃时，结果证据尚未持久化，该尝试仍可能保持 unknown。生产模型未接线，也没有通用 business revalidator；N2 不因此视为完成。验收数字见 09。

### 6.3 记忆、版本与保留

来源、稳定 MemoryId、revision、结构 schema 和人工覆盖分开表达。内容哈希用于去重与完整性，不能独自承担审阅对象身份。抽取器/词表可版本化，升级保留旧来源和覆盖映射，无法判定的匹配显式待审，不静默丢弃人工劳动。

记忆按归属分区增量构建索引；发布成本与变更及命中分区相关，不每次复制全册。派生重建遵循 §3.3，不能重新调用模型或执行工具；模型输出必须先记录为可重放输入。语义删除、前台隐藏、遗忘排序、审计保留与物理清除分别定义。可追溯不意味着派生条目永久驻留或数据永不清除。专题迁移见 [05-memory.md](05-memory.md)。

### 6.4 时间线、权限与费用

暂停、冻结、单步、调速、注入、撤回、回滚和分叉各有明确状态转移。回滚追加事实、不复用 seq，不声称撤销已经发生的外部效果。分叉引用父流已确认 cutoff 与许可，保留依赖参与 GC。

多维硬额度用事务预留；跨 Cell 消费明确划拨额度，合计不超父限额。旧消费者未隔离、在途未核对前不重复发放占用。降档、订阅撤销和账期切换具有明确生效边界；重启不重置消耗。身份与账本备份不能由一份落后聊天日志替代。

### 6.5 当前固定费用切片（已验收）

`FixedPricingPolicy` 按 command ULID 的时间选择 `[from_ms, until_ms)` 窗口；schedule 须连续覆盖 issuer 签发窗。可信 operation 选择 `append_message`、`change_member` 或窗口可选的 `text_task` 费率，payer 为命令主体；genesis 不收费。费用意图进入请求摘要，以完整 `CommandKey` 加费用意图的 SHA-256 前 16 字节生成 ticket；append/member 在同一业务 batch 中 reserve+settle，与业务变更原子提交。`admit` 可以先 accepted，随后 commit 返回 `quota_exhausted`，这是提交点额度检查，不是 admission quota。历史价格、启用开关或版本变更造成费用意图变化时，同键返回 `identity_conflict`，不重复扣费；不承诺任意改价后仍能重放原结果。

`text_task` 规则存在时，纯文本任务受理在同一事务中写入 accepted receipt、inbox、ready task 与 `reserved` ticket，任务 `ticket_id` 与票据一致；费用字段进入请求摘要，缺少 `text_task` 规则的窗口保持任务不计费且不追加费用字段。fresh 结果安装按终态结算一次：`committed` 全额 `settled`（`actual_amount=reserved_amount`），`denied`/`failed` 等非 committed 终态 `released`；终态回执重放不再次结算。无派发证据的取消或到期收束可原子释放本命令待处理任务名下的 `reserved` 票据，存在 attempt/journal/候选/outbox 或其他费用证据时保持拒绝/保留。结果中的 token usage 缺失仍保持 absent 而不默认为零；该固定规则不按 usage 动态计费。

PostgreSQL settlement 校验 reservation 的 stream 与 partition 归属，拒绝跨流结算；允许同 stream 跨命令结算及不同 payer，锁定 reservation 实际 payer 的账户，不能借用当前命令 actor 的账户。结果安装若任务带自己的 `ticket_id` 且批次未显式结算该票据，则在同一业务事务中预锁实际 payer 账户、在 task 终止前按终态自动结算/释放一次；旧终态回放不触碰票据。account 粒度仍为 tenant/partition/principal/unit，不构成跨分区总额度保证。

实际 app 通过 `OLY_CELL_PRICING_FILE` 加载定价 JSON；不配置时保留旧行为。文件最大 64 KiB，`schema` 为 1，`schedule` 最多 128 个 window，JSON 最大深度 8，未知字段拒绝。每个 window 必须包含 `from_ms`、`until_ms`、`append_message`、`change_member`，可选第五项 `text_task`；每条 rule 包含 ASCII `version`（最长 128）、ASCII `unit`（最长 64）和正数 `cost`。示例见 README。

`f43d596` 已提交结算资源归属校验，`2a88f71` 已提交固定费用服务，`4571e0c` 已提交有界定价文件装配；新增 11 项实际启动检查、parser 2 个测试通过，费用/解析/bootstrap 联合复验 11 个用例、1051 条断言通过。费用切片当轮 Release 全量三项 DSN 均显式设置，CTest 17/17 通过、96.45 s（PG 32.16 s），实际 711 个用例、375934 条断言，无 SKIP。固定任务费用现已覆盖受理预留、结果一次结算及取消/到期释放；可变 usage 计费、外部未知效果对账仍属 N2 未完成项，本切片不改变 N2/N3 整体未完成状态。

## 7. 扩缩、迁移与故障处理

同一 Cell 内换 worker/lane 不搬权威数据，旧 runtime 可丢弃；迟到写由流版本和 owner epoch 拒绝。RPC 复用连接、相关 ID 和有界超时，传输层不自动重放业务命令。

跨 Cell 搬迁采用持久状态机：`COPY → SEAL → VERIFY → ASSIGN → ACTIVATE → CLEANUP`。每阶段绑定迁移 ID 与 epoch，支持查询、重入和恢复：

1. 复制一致基线及增量，包含事实、当前态、ACL、回执、任务、账本和分叉依赖；目标不可写。
2. 源在权威域封口并排空相关事务，封口达到要求的确认级别；同时停止旧派发授权，等待在途许可失效或由出站屏障隔离。已派发或无法证明未派发的尝试随清单转交为 result/unknown，源不能因 RPC 超时自行解封。
3. 目标核对封口前缀与清单，目录 CAS 指派新 epoch 后启用数据写入；陈旧路由在提交点拒绝并刷新。目标外拨还需证明旧派发资格失效，并按 §6.1 完成相应尝试的去重/对账；数据 ACTIVATE 不自动授予重送未知效果的权限。
4. 对账托管额度，满足保留条件后清理源。回切也是新 epoch 的显式迁移；若旧派发者隔离证据不足，仅暂停受影响的效果，不伪造已完成状态。

故障接管与计划搬迁分别验收。接管先隔离旧主，再证明候选覆盖确认集合；控制面不可用时不改变归属，既有归属仅在自身写权仍有效时继续服务。不支持跨区域同流可写双主。备份包含身份、ACL、收据、任务、账本、schema 和加密/凭据恢复所需材料；定期演练恢复，不能以“已复制”替代可恢复证明。

## 8. 版本、功能与运维边界

### 8.1 功能迁移

行为基线包括世界/身份、成员/角色、Canon 版本、时间线/导演、自治/记忆、REST/WS、技能/模型、预算/账本及访客公开切片。切换某域前对其实际支持的行为和权限逐项验收；未实现路线图和实验占位不算既有能力，也不要求全部生态功能齐备才能验证第一个切片。

稳定客户端通过受测适配层或显式接口升级迁移。旧格式保留只读解码/离线转换能力，有退出版本和条件；不长期双写，不永久维护模式 × 能力矩阵。新字段、事件 schema、错误语义和游标均版本化；跨版本以业务语义与持久承诺验收，同版本保留确定性回放。

### 8.1.1 功能架构优先与第一切片决策（2026-12-18）

**投入原则。** 已验证的事务/身份/回执/ACL/费用基础继续保留并冻结；停止在尚未接入产品路径的窄故障窗口上继续扩张状态机。后续提交以“世界—角色/权限—场景/共处—记忆—预算”功能主干为主动线；不变量只为真实产品语义服务，测试预算从故障组合数量转向功能场景、并发冲突与可测量的算法/数据成本。

**冻结清单（不删除已有实现，仅停止扩张）：**

- 不再扩展 `0009–0011` 后继提案/激活/恢复索引、文件退役、陈旧后继退出等窄恢复子协议；相关组件保持默认关闭与保守阻塞。
- 不再扩展 host handoff spool / fail-stop 子进程边角协议与生产任务编排外壳，除非真实部署阻塞。
- 不启动控制命令预留容量 schema；不再扩张受理账户审计/运营外壳。
- 不继续自研 HA/quorum/fencing/跨区域灾备/逻辑恢复新能力；生产 HA 后续复用成熟 PostgreSQL 设施。

**D-WORLD-1：World 是 Cell 原生一等聚合。** `WorldId` 是强类型 ULID；其控制流使用同一 16 字节作为 Cell `stream_id`，分区由既有 `partition_v1(tenant, world_id)` 决定。世界元数据、所有者、版本化角色策略与授权记录是与控制流事实/回执/epoch/ACL 同事务维护的规范化投影；世界命令必须经过既有命令身份、请求摘要、幂等回执和提交点权限校验，不建立独立内存注册表或第二套写入协议。世界控制流保留事件历史与通用 `history`/`receipts` 读面；`world` 端点拥有世界语义，客户端不得把世界控制流当作普通消息流使用。

**D-PERM-1：版本化角色与授权代数。** 产品层以命名角色与授权（grant）管理权限，不直接暴露 Cell 原始 ACL 位。权限是 64 位动作集合：低层 Cell 读位保持 bit0；世界权限使用独立动作位（bit8..），未知位拒绝。世界 owner 隐式拥有全部已定义世界权限；非 owner 的有效权限是活跃且未过期授权的角色策略权限与显式 `extra_permissions` 的并集。角色策略不可变，每次发布产生新 revision；授权固定引用 `(role_name, role_revision)`，角色升级不静默改写已有授权。授权可由 owner 或持有相应权限的成员签发，但被委托权限必须是自己当前有效权限的子集；委托记录父授权、深度与剩余深度，有界 ≤8，子授权过期不得晚于父授权，撤销父授权递归撤销后代。世界始终至少保留一个 owner；最后 owner 保护在数据库约束/触发器与提交事务内同时成立。生命周期复用 `cell::Lifecycle`（active/frozen/archived），转换在提交点校验。

**D-PERM-2：提交点权威。** 世界命令在分区 ACTIVE(epoch)、控制流版本、当前世界权限和回执重放规则下裁决；并发授权/撤销由世界行锁串行化，重放返回原回执而不重复变更或重复撤销。读面要求当前 `read_world` 权限（owner 隐式满足），不在读路径重新计算或激活 actor。世界 ACL 行是有效世界权限的物化镜像，随世界权限变更以同一 `acl_revision` 更新；由于授权可随时间过期，通用 Cell authority/lookup/history/admit/commit/cancel/successor 权限检查对世界控制流按当前数据库时间重新计算活跃授权，不把静态 ACL 镜像当作过期后的权威。世界读面先鉴权再读取/哈希 canon，列表与主体活跃授权读取设有界上界（超出返回 `world.read_limit_exceeded`）。

**D-PARTITION-1：分区映射保持 v1。** 不静默改变既有 `partition_v1(tenant, stream)` 或已提交数据的分区归属；世界控制流直接使用世界 ULID 的 v1 分区。未来把场景/会话子流与所属世界共置、或向子流分区镜像世界策略，必须通过显式映射版本/版本化 ACL 协议选定并单独验收；当前切片不推定跨分区事务或隐式权限继承。

### 8.1.2 F1 世界/角色/权限切片设计

**数据模型（schema 0017）：** `worlds` 保存世界控制流元数据（canon 内容与摘要、schema、生命周期、创建者/时间，主键 `(tenant_id, world_id)`，外键指向控制流 `stream_heads`，`partition_id = partition_v1(tenant_id, world_id)`）；`world_owners` 保存多 owner 集合；`world_roles` 保存不可变角色策略 revision（命名角色、权限位掩码、最大委托深度）；`world_grants` 保存固定引用角色 revision 的授权（主体、显式额外权限、父授权、委托深度、剩余委托深度、签发/到期/撤销时间；主键 `grant_id`）。世界控制流的 `facts` 记录事件化变更（`world.created`、`world.lifecycle.changed`、`world.role.published`、`world.grant.issued`、`world.grant.revoked`、`world.owner.added`、`world.owner.removed`），`oly_cell.acl` 按有效世界权限保存镜像行并随 `acl_revision` 更新。

**权限与委托代数：** 世界权限使用独立动作位：`read_world` bit0、`manage_members` bit8、`manage_roles` bit9、`manage_lifecycle` bit10、`manage_owners` bit11，bit12/13 预留给场景创建/进入；未定义位拒绝。owner 隐式拥有全部已定义世界权限；其他主体权限 = 活跃且未过期授权的 `role.permissions | extra_permissions` 并集。角色策略发布产生递增不可变 revision，授权保存其使用的 `role_revision`，不随角色更新静默变化。非 owner 签发授权时必须持有 `manage_members`，请求权限 ⊆ 当前有效权限，且存在剩余委托深度 >0、覆盖请求权限的授权作为父授权（按剩余深度最大、grant_id 最小确定性选择）；子授权深度 = 父深度+1，剩余深度 = min(角色最大深度, 父剩余-1)，过期时间不得晚于父授权。撤销授权在同一事务递归撤销全部后代授权。数据库触发器同时禁止删除/改写不可变角色、改写/删除授权或恢复已撤销授权、删除最后 owner 及非法生命周期转换；服务层与提交事务再校验。

**提交与锁序：** 世界变更作为世界控制流上的普通 Cell 命令：签发命令身份与规范摘要 → 分区 ACTIVE(epoch) 与流版本 guard → 取得 `stream_heads` 行锁与世界行锁 → 检查当前世界有效权限（owner 短路；非 owner 查询活跃授权并合并角色策略）→ 已存在终态回执直接重放，不重复扣费/不重复变更 → 重新核对生命周期/版本/请求摘要 → 单事务写事件事实、头版本、角色/授权/owner 行、受影响主体的 ACL 镜像、回执与 inbox → COMMIT。角色发布推进 `policy_revision`；授权/owner 变更推进 `acl_revision`；生命周期变更推进 `policy_revision` 与 `state_revision` 并同步控制流生命周期。COMMIT 回复丢失仍按 `UnknownCommit` 保留原命令身份核对。授权/角色/成员读面使用索引 `(tenant, world, principal)` 与 `(tenant, world, role_name, revision DESC)`；配置写按世界行串行化，读面不锁世界行。

**REST 读面（经 CellGateway，鉴权与 scope 复用现有 API 入口）：**
- `POST /v1/cell/worlds`（创建世界 + 控制流/owner/ACL，需要非 nil `world` 与 `command`）
- `GET /v1/cell/worlds`（权限过滤的有界键集列表，仅返回调用者当前可读世界的摘要；无 canon/owners；见 §8.1.40）
- `GET /v1/cell/worlds/{world}`（canon、lifecycle、owners、版本、调用者有效权限）
- `POST /v1/cell/worlds/{world}/roles`（发布不可变角色 revision）
- `GET /v1/cell/worlds/{world}/roles`
- `POST /v1/cell/worlds/{world}/grants`（签发授权，可带 `role_revision`/`expires_at_ms`/`extra_permissions`）
- `GET /v1/cell/worlds/{world}/grants`
- `POST /v1/cell/worlds/{world}/grants/{grant}/revoke`
- `POST /v1/cell/worlds/{world}/owners` 增 owner；`POST /v1/cell/worlds/{world}/owners/{principal}/remove` 移除 owner（最后 owner 拒绝）
- `POST /v1/cell/worlds/{world}/lifecycle`（active/frozen/archived 合法转换）

**验证要求：** 领域模块单测覆盖权限位、角色名校验、生命周期矩阵、授权选择/委托边界、确定性 `GrantId`、事件与结果 codec；真实 PostgreSQL 集成覆盖创建重放、创建摘要冲突、角色 revision、授权/委托防提权、委托深度/过期约束、撤销级联、最后 owner、非法生命周期、ACL 镜像与重启后读回、直接 SQL 触发器保护；HTTP 端到端覆盖相同主流程与权限拒绝。测试不需要重复既有底层故障注入矩阵。

### 8.1.3 F2 场景、共处与在场架构决策（2026-12-19）

**D-SCENE-1：场景与所属世界共置，不新建跨分区事务。** `Scene` 属于唯一 `World`，使用强类型 `SceneId` ULID；F2 把场景规范化表放在所属世界的分区 `partition_v1(tenant_id, world_id)` 中（显式场景共置协议 v1），不把场景伪装成独立 Cell 流，也不假定跨分区事务。低频控制面（创建/更新/生命周期/访客能力签发与撤销）作为世界控制流命令，复用既有命令身份、请求摘要、幂等回执、分区 `ACTIVE(epoch)` 与 `UnknownCommit` 语义，并写世界事实日志。高频数据面（进入/离开/心跳/场景消息）直接操作场景行：先取得并校验世界分区 `ACTIVE(epoch)`，心跳只更新在场租约行，不写事实流、不推进世界流头，过期通过数据库时间与过期索引判定；场景消息在场景行锁下分配每场景递增 `seq` 并插入消息行，不争用世界流头。后续若把场景独立成 Cell 流或搬迁分区，必须新增显式映射版本，不能静默改变共置协议。

**D-SCENE-2：场景权限、访客隔离与在场租约。** 创建/更新/归档场景与签发/撤销场景访客能力要求当前世界 `perm_create_scene`（owner 隐式满足）；进入需要当前世界 `perm_enter_scene` 或该场景的有效访客能力。访客能力绑定 `(tenant, world, scene, principal)`，权限位限定在场景动作集合 `view=bit0, enter=bit1, speak=bit2`，带签发者、签发时间、可选到期时间、一次性撤销时间；访客只能读取/进入被授予的单个场景与消息，不能列出其他场景或管理员读面。在场租约绑定 `(tenant, world, scene, principal)` 与单调 `generation`、`last_heartbeat_ms`、`expires_at_ms`；进入创建/恢复租约（受场景容量约束），心跳要求租约未过期且可携带期望代次，代次不匹配返回冲突，成功仅原子递增代次/更新过期时间并记录最近一次心跳命令身份/摘要，不写事实或回执；同一命令同摘要重放返回原在场结果而不推进代次。过期租约在读面视为不在场，心跳拒绝，重新进入可建立新租约。参与者离开删除租约并标记离开。

**D-SCENE-3：数据模型、版本化编解码与有界读面。** schema 0018 新增 `scenes`、`scene_participants`、`scene_presence`、`scene_visitor_grants`、`scene_messages` 及外键/分区绑定/不可变与截断守卫、TTL 与消息索引。世界事件与命令效果为场景控制面新增 `scene_created`、`scene_updated`、`scene_lifecycle_changed`、`scene_visitor_granted`、`scene_visitor_revoked`；为保持已持久化 F1 帧兼容，旧世界事件/效果仍编码为 OLYW v1，新场景种类使用 v2 帧并由解码器同时支持 v1/v2。场景消息 ID 与访客能力 ID 由完整 `CommandKey` 域分离 SHA-256 前 16 字节确定性派生；消息保存命令身份/摘要，同键同摘要重放返回原消息，异摘要冲突；每场景 `(scene, seq)` 唯一、消息正文 ≤16 KiB 且不可变。读面先鉴权后有界查询：场景/参与者/在场列表与消息页最多 1024/256 条（消息页另限 256 KiB），超限 fail closed；心跳与消息发送的事务均校验所属世界分区 ACTIVE owner epoch。

**REST 面（经 CellGateway/CellService，沿用 scope 门禁）：** 控制面 `POST /v1/cell/worlds/{world}/scenes`、`GET /v1/cell/worlds/{world}/scenes`、`GET /v1/cell/worlds/{world}/scenes/{scene}`、`POST /v1/cell/worlds/{world}/scenes/{scene}/update|lifecycle`、`POST|GET /v1/cell/worlds/{world}/scenes/{scene}/visitors`、`POST /v1/cell/worlds/{world}/scenes/{scene}/visitors/{grant}/revoke`；数据面 `POST /v1/cell/worlds/{world}/scenes/{scene}/enter|leave|heartbeat|messages`、`GET .../participants|presence|messages`。读使用 read scope，控制写使用 admin scope，进入/心跳/发言使用 reply scope。

**验证要求：** 领域单测覆盖 Scene/VisitorGrant/Message 强类型与校验、确定性 ID、场景权限位；真实 PostgreSQL 覆盖世界命令创建/重放/更新/生命周期/访客能力签发撤销及重启读回，进入/离开/容量、双连接并发心跳代次冲突、TTL 过期后读面隐藏与心跳拒绝/重新进入、访客单场景隔离与撤销/到期、每场景消息序号/同键重放/异摘要冲突/分页边界，以及心跳与场景消息不改变世界控制流事实数；HTTP 端到端覆盖控制面/数据面主要流程与 scope/访客拒绝；新增迁移 18 的兼容脚本与运行角色测试保持通过。

**验收记录（2026-12-19）：** schema 0018 在全新专用回环测试库应用；`[scene]` 13 个用例/2,709 条断言通过（领域、真实 PostgreSQL、真实 HTTP+PG），`[world]` 19 个用例/5,050 条断言回归通过；运行角色脚本 7/7（含真实 PG 角色与 LOGIN 继承测试），逻辑恢复脚本 9/9（真实演练验证迁移 1–18 与 5 张空场景表）。验收证据见 [09](09-continuous-development.md)；场景实时广播/WS 订阅扇出、跨 Cell 搬迁、审核与清理、端到端性能基准仍属后续工作，本切片不改变 N2–N5 未完成状态。

### 8.1.4 F3 记忆作用域与检索架构决策（2026-12-19）

**D-MEM-1：显式作用域与零泄露边界。** 新持久记忆主线使用完整强类型 `MemoryScope(tenant, world, owner, persona, session)`；`owner` 是发起交互的已认证主体，`persona` 是交互对象，`session` 是候选来源/查看分支的溯源位点。隐私硬边界为精确 `(tenant, world, owner, persona)`，任何查询、读取、审阅、重建与 explain 都先按该边界及可见会话范围过滤再评分；世界管理员、其他 owner、同 persona 的其他主体以及同世界旁支都不能通过列表/召回/explain 获得内容，不继承世界角色或 Cell ACL 的宽权限。稳定 `MemoryId` 在完整 scope 内寻址，同一 ID 在不同 scope 中互不冲突。旧 `memory::Store/View` 与反射路径保留为兼容只读/离线迁移输入，不作为新记忆的第二可写权威；旧路径退网按 N3/N5 进行。

**D-MEM-2：稳定身份、候选修订与独立覆盖。** `MemoryId` 与内容哈希、旧 32 字节指纹和旧截断 16 字节 ID 完全分离；内容变更通过显式候选 revision 追加，绝不因内容变化自动铸造新身份。候选 revision 不可变，保存 `kind`、UTF-8 正文（≤64 KiB）、可选版本化结构 v1（`lexicon_version` + subject/predicate/object/object_type，谓词允许 v1 词表外显式扩展）、有效时间 `[valid_from, valid_to)`、观测时间、置信度、初始重要度、可选衰减半衰期、来源 `source_seq` 与 inducer 版本。人工覆盖写入独立不可变 overlay 历史并维护当前 head 折叠状态：记录 `overlay_revision`、所依据的 `base_candidate_revision`、操作者、命令与操作（`accept/edit/merge/delete/pin_importance/restore`）；新候选 revision 不静默清除或重写既有覆盖，覆盖保留其 based-on revision 并在 explain 中同时报告两套 revision。覆盖更新使用候选/覆盖双期望值 CAS，过期或冲突显式拒绝；删除/合并隐藏可被恢复，合并目标必须存在于同一完整 scope。旧全 32 字节指纹映射持久保存并强制与 `(MemoryId, candidate_revision)` 一对一：精确匹配才可解析，两个前 16 字节相同的完整指纹互不干扰，未知指纹显式失败，冲突绑定拒绝且不改写原映射；旧 `memory.reviewed` 覆盖迁移先精确解析旧指纹再走版本化审阅，不重写旧事件、不按前缀猜测目标。

**D-MEM-3：谱系切点感知的召回下沉。** 记忆可见性不是召回后的二次过滤，而是索引候选枚举的硬条件。未提供谱系时只允许与查询 scope 完全相同 `session` 的记录；提供纯 `lineage::Lineage` 时要求 viewer 已登记，并以 `replay_chain(viewer.session)` 的 `(session, [from_seq,to_seq])` 段校验候选的完整 `(scope.session, source_seq)`。因此分叉前共享的祖先记忆可见，分叉位点之后父会话新增的记忆不可见，兄弟/旁支、父看不到子、其他 owner/world/persona 均零泄露。F3 切片把该判定下沉到纯召回引擎与 PG 投影查询（SQL 以可见段限制 session 与 source_seq）；持久分叉/时间线恢复仍属 F5，HTTP 运行时默认只按精确 session 隔离，待 F5 接入持久谱系后再开放祖先链召回，不采用客户端可控的可见会话列表。

**D-MEM-4：结构化时态、确定性评分与同源 explain。** 查询硬过滤包括完整 scope、谱系段、`state=active`、可选 `valid_at_ms` 有效区间覆盖、`as_of_ms` 观测上界及 subject/predicate/object 精确结构条件，全部先于评分并计入统计。文本索引由确定性分词产生（ASCII 字母数字词 + 非 ASCII UTF-8 码点 unigram/bigram），结构另建 subject/object 实体倒排与 predicate 倒排，并保留有效/观测时间与 scope 索引。评分使用版本化 Q16.16 五信号确定性和：词法覆盖 19661、有效重要度 26214、观测最近度 6554、置信度 6554、结构信号 6553（权重和 65536）；覆盖置顶重要度绕过分衰减，候选重要度按可配置半衰期和查询 `reference_time_ms` 衰减，最近度按 `recency_window_ms` 计算。排序按 total 降序、`MemoryId` 字节序、来源 session、revision 确定性打破平局；候选数和结果数分别有界（默认 256/10，最大 1024/64）。`recall` 与 `explain` 调用同一内部求值路径并读取同一索引版本/水位，explain 返回相同命中、分值分解、匹配词、可见谱系段、过滤计数与投影水位；陈旧投影不得绕过当前 head 的隐藏/合并状态，投影与权威范围水位不一致时显式返回不可用并要求重建，重建只从权威表重建且不调用模型或外部效果。

**D-MEM-5：schema 0019 权威/投影分层与命令接入。** `oly_cell` 新增权威表 `memory_scopes`（每完整 scope 的单调 watermark）、不可变 `memory_revisions`、`memory_overlays`、`memory_legacy_bindings`、`memory_commands`，以及可变权威指针 `memory_heads`（最新候选/覆盖 revision、依据候选 revision 与折叠状态）；可重建派生投影为 `memory_search_docs`、`memory_search_terms`、`memory_entities`、`memory_predicates`、`memory_index_meta`。全部身份列使用既有 `oly_cell.id16` 域，保持与 Cell/世界/场景同一 16 字节完整 ID 约定，不引入第二套 UUID 身份。写入在单事务内锁 scope 行与 memory head 行，校验签名命令身份与完整请求摘要，写不可变 candidate/overlay/legacy 行、推进 `memory_heads` 与水位，并仅对受影响 memory 更新文档/词项/实体/谓词倒排（按变更而非全册复制），同时写入幂等命令回执；同命令同摘要重放原结果，异摘要冲突，COMMIT 回复丢失保留 `UnknownCommit` 身份核对，不把未知提交当失败。写/审阅走 `CellService` 签发身份并经 `ScopedMemoryStore` 端口落 PostgreSQL；读面/召回/explain 需要当前 owner 身份，HTTP 写使用 reply scope、读使用 read scope，路径中的 `world` 与 body/query 中 persona/session 共同构成 scope，owner 始终取自认证 principal。新增路由：`POST /v1/cell/worlds/{world}/memories`（创建/追加候选 revision）、`POST /v1/cell/worlds/{world}/memories/{memory}/reviews`、`GET /v1/cell/worlds/{world}/memories/{memory}`、`GET /v1/cell/worlds/{world}/memories/recall`、`GET /v1/cell/worlds/{world}/memories/explain`。旧 `memory.reviewed` 与旧 `S|P|O` 文本仅作为兼容输入解码；`legacy.bind/resolve` 先由可信存储/迁移端口提供，不向普通 HTTP 暴露跨 owner 绑定。

**验证要求：** 纯领域覆盖 scope 隔离、稳定 revision/overlay 折叠与 CAS、旧指纹全 32 字节一对一与冲突不改写、谱系切点/旁支零泄露、结构/有效时间/观测时间/衰减评分、recall/explain 同源、增量更新成本与重建一致性、CJK/ASCII 分词；真实 PostgreSQL 覆盖迁移 0019 应用、命令重放/冲突/回滚、幂等与重启读回、跨 owner/persona/world/session 零泄露、投影增量更新/陈旧显式失败/重建、真实查询延迟与增量写入计数；HTTP 端到端覆盖 candidate/review/read/recall/explain、scope 拒绝与跨主体隔离；运行角色/逻辑恢复脚本兼容迁移 19 并保持定向测试通过。

**验收记录（2026-12-19）：** schema 0019 与 `src/memory_pg` 在真实回环测试库应用/运行；`[memory_scope]` 7 个用例/251 条断言、真实 PostgreSQL 6 个用例/850 条断言、真实 HTTP+PG 1 个用例/186 条断言通过；完整 Release CTest 18/18（159.07 s，无 SKIP）通过；运行角色脚本 7/7、逻辑恢复脚本 9/9（迁移 1–19、11 张记忆表全部核对）通过。验收同时修正两处旧测试基础设施缺口：门禁令牌改为标识符边界匹配（`world_commit(` 不再误报为 `_commit(`），PG 夹具只分配未分配分区（不再复用共享库中遗留的 sealed 分区）。持久谱系/时间线分叉、物理清除与旧事件迁移工具、跨 Cell 搬迁仍属后续工作，本切片不改变 N2–N5 未完成状态。

### 8.1.5 F4 预算会计与治理架构决策（2026-12-19）

**D-BUD-1：账期是显式时间边界，关闭与结转是显式状态机。** 预算以 `(tenant, unit)` 为一个独立账本，`unit` 是该账本的整数计量单位（例如 `credit`、`token`），不同单位永不混账。`BudgetPeriod` 以 `(tenant, unit, period_no)` 定址并保存半开区间 `[starts_at_ms, ends_at_ms)`；状态只允许 `open → closing → closed` 单向迁移：`open` 允许授信/分配/预留，`closing` 只允许结算/释放，`closed` 只读。关闭分两段：`begin_close` 停止新授信/分配/预留；`close` 要求该账期没有任何 `reserved` 在途预留（存在则返回 `budget.reservations_outstanding`，不静默丢弃），并在同一事务内按策略结转：`carryover_policy=carry` 只把根节点自身的未分配未用余额转入已存在且处于 `open` 的下一账期根节点（写 `carry_out`/`carry_in` 两条不可变分录），下一账期缺失时显式失败 `budget.next_period_missing`；`none` 表示剩余额度留在已关闭账期、不再可用。只有根节点自身余额结转，子节点分配是账期内授予，不自动跨期。关闭、降级和撤权都不重置或追溯已结算分录，重启不重置任何消耗。

**D-BUD-2：自顶向下预分配与整数树不变量。** 账本以单根 `tenant` 节点开始，允许的父子种类为 `tenant → {world, principal, partition}` 与 `world → {principal, partition}`；叶子（principal/partition）是热点消费点。对每个节点恒有 `limit = allocated_out + consumed + reserved + available`，四项均非负，且 `allocated_out + consumed + reserved <= limit` 在数据库约束、提交事务和纯领域校验三处同时成立。分配只从父节点可用余额划拨并把子节点 `limit` 增加同一数额（父 `allocated_out` 增加），因此 `Σ 子 limit <= 父 limit` 是构造不变量而非事后校验。回收只移动子节点可用余额（`limit - allocated_out - consumed - reserved`，即 `available`），绝不把已分配、已消费或已预留额度退回父节点；对根节点降级/授信下调不得低于当前 `allocated_out + consumed + reserved`。授信（`budget.grant`）是唯一入账入口，订阅/权益只翻译成该命令与角色授予，F4 不实现订阅生命周期。热点路径只锁目标叶子行并更新其 `reserved/consumed`，父行只在低频分配/回收/关闭时更新，避免租户/世界全局行争用。

**D-BUD-2a：显式根降级。** 权益撤销/降档通过 `budget.downgrade` 命令显式减少根节点 `limit`，只允许回收根节点自身仍可用的额度（已分配、已消费、在途预留部分不可回收，超限返回 `budget.insufficient_available`）；降级不重置消耗、不追溯已结算分录、不删除任何角色或历史，也不会把“没有预算”解释为“无限制”。子节点降级通过 `reclaim` 完成，二者分别写 `downgrade`/`reclaim` 不可变分录。

**D-BUD-3：事务预留、一次结算与并发不超支。** 消费采用 `reserve → settle | release`：预留要求账期 `open`、提交点权限有效且节点 `available >= amount`，在节点行锁内原子增加 `reserved` 并写不可变 `reserve` 分录；结算要求 `0 <= actual <= reserved`，同一事务内 `reserved -= reserved_amount`、`consumed += actual`，一次结清不可重复；释放归还全部 `reserved`。预留行记录命令身份、完整摘要、操作者、创建/更新时间与可选 `expires_at_ms`（过期不自动回收，仍需显式 release/settle 以免误释放已在上游发生的效果）。所有预留/结算都是幂等的：同命令同摘要重放不重复执行效果（`replayed=true`，返回该命令的不可变分录证据与当前权威 head；预算 head 单调推进，因此重放报告的余额/代次是当前值而非历史快照，不回填旧余额），异摘要 `budget.identity_conflict`，COMMIT 回复丢失保留 `budget.commit_unknown` 由原命令核对，绝不把未知当作失败或因后来未见行推定未提交。并发预留由叶子行锁串行化，测试必须以两个真实连接竞争同一节点并断言总消耗不超 `limit`。

**D-BUD-4：不可变分录 + 可变 head 的对账结构。** 每次 head 变化写一条不可变 `budget_entries`：记录节点、分录种类（grant/allocate/reclaim/reserve/release/settle/carry_out/carry_in/downgrade/forfeit，以及边界增量补充的 `transfer_out`/`transfer_in`，见 §8.1.7）、金额、四个非零语义的显式增量（`limit_delta`/`allocated_out_delta`/`consumed_delta`/`reserved_delta`）、变化后的四项快照、命令身份、完整摘要、操作者与时间。分录 ID 由完整 `CommandKey` 域分离 SHA-256 前 16 字节加命令内序号确定性派生；权威表拒绝 `UPDATE`/`DELETE`/`TRUNCATE`。`budget_nodes`/`budget_periods` 是可变的当前权威 head，只能用行锁事务更新。用量读面按 `(tenant, unit, period_no, node)` 有界聚合：返回 head、按种类的分录汇总、扫描条数与 `reconciled`（每个节点 `Σ delta` 与最新快照都必须等于 head；任何不一致返回 false 而不是静默修正）。预算命令身份使用由租户确定性派生的 `budget_control_stream_id` 作为命令键 resource 位；它不是 Cell 流，不写 `stream_heads/facts`，也不要求分区 epoch。幂等回执保存在 `budget_commands`，与业务变更同事务提交。

**D-BUD-5：schema 0020 与资源级角色/授权治理。** 新增权威表 `budget_periods`、`budget_nodes`、不可变 `budget_entries`、`budget_reservations`、幂等 `budget_commands`、`budget_owners`、不可变 `budget_roles`（命名角色 revision）与 `budget_role_grants`（固定引用角色 revision，可带显式额外权限、父授权、深度、到期与一次性撤销）。全部身份列使用既有 `oly_cell.id16`。租户预算权限为 `read=bit0`、`allocate=bit8`、`spend=bit9`、`manage_periods=bit10`、`manage_grants=bit11`、`manage_owners=bit12`，未知/bit62/63 位拒绝，租户 owner 隐式全部已定义权限。角色策略不可变，发布产生 `revision+1`；非 owner 签发授权需当前 `manage_grants`、请求权限 ⊆ 自身有效权限；存在父授权时深度加一、剩余深度有界 ≤8、子到期不得晚于父授权；撤销父授权在同一事务递归撤销全部后代，最后 owner 不可移除。读、授信/分配、预留/结算、账期、授权、owner 变更分别在提交事务内按当前数据库时间重新计算有效权限（授权可过期），不依赖过期后的静态缓存。数据库触发器另做不可变、单向撤销、状态迁移、最后 owner、树总量与截断守卫。

**D-BUD-6：服务与 HTTP 接入。** `budget::BudgetStore` 是持久端口，`PostgresBudgetStore` 用有界连接池、schema 0020 门禁、行锁与 `budget.commit_unknown` 实现；`CellService` 为每个 mutation 签发命令身份并计算规范摘要，`CellGateway` 保持可选虚函数默认 unsupported，`CellServiceGateway` 实现转换。REST 面：`POST|GET /v1/cell/budget/periods`、`GET /v1/cell/budget/periods/{unit}/{period}`、`POST .../begin-close|close`、`POST .../grants`（根授信）、`POST .../allocations`、`POST .../nodes/{node}/reclaim`、`POST .../reserve`、`POST .../reservations/{reservation}/settle|release`、`GET .../nodes`、`GET .../usage`、`GET|POST /v1/cell/budget/roles`、`GET|POST /v1/cell/budget/role-grants`、`POST .../role-grants/{grant}/revoke`、`GET|POST /v1/cell/budget/owners`、`POST .../owners/{principal}/remove`、`GET /v1/cell/budget/permissions`。治理写使用 admin scope，预留/结算/释放使用 reply scope，读使用 read scope；tenant 来自服务令牌装配，actor 来自认证 principal。`OLY_BUDGET_DSN` 为显式 opt-in，未配置时端点 fail closed 为 `budget.unavailable`。

**与既有账务的边界。** F4 是期间/预算树/分区划拨层的新持久权威，**不写入、不改写、不借用** `charge_reservations`（命令级固定费用票据，已验收冻结）、`quota_accounts`、`admission_accounts`、`authority_provisions`，也不同步维护它们的余额；命令级费用与受理额度保持各自权威，F4 预算分录与固定费用票据不双记。分区节点表示显式托管/划拨额度，不是所有分区共同更新的租户总额行；跨 Cell 消费必须先划拨到目标分区节点，合计不超父节点限额。旧 `billing`/`quota` 内存态定位在文档中保持为“订阅→授予翻译器与网关准入近似”，F4 不重造其 `headroom_bps`/原子槽/REST 水位，也不以旧读面回答持久余额。

**验证要求：** 纯领域覆盖单位/角色名校验、权限位、账期状态机、整数溢出与树总量校验、可回收/结转金额、规范摘要与确定性 ID；真实 PostgreSQL 覆盖迁移 0020 应用、授信/分配/回收/降级不变量、配对并发预留不超支、结算一次与重放、关闭前置条件与结转、账期关闭后拒绝新预留、撤权/到期立即失权、委托防提权/级联撤销/最后 owner、重启读回、用量与分录对账、直接 SQL 篡改被触发器拒绝；HTTP 端到端覆盖上述主流程与 scope/权限拒绝；运行角色与逻辑恢复脚本兼容迁移 20 并保持定向测试通过。

**验收记录（2026-12-19）：** schema 0020 已在真实回环测试库应用（8 张权威表、21 个触发器）；纯领域 `[budget]` 19 个用例/884 条断言、真实 PostgreSQL 11 个用例/2421 条断言、真实 HTTP+PG 2 个用例/538 条断言通过，覆盖并发双连接不超支、结算一次与重放、关闭前置条件与跨期结转、撤权立即失权、委托级联撤销、最后 owner、重启读回、用量与分录对账、直接 SQL 篡改被触发器/对账拒绝；运行角色脚本 7/7 与逻辑恢复 9/9（迁移 1–20、8 张预算表空表核对）通过。验收中明确重放语义：预算 head 单调，重放返回原命令不可变分录证据 + 当前 head 且 `replayed=true`。跨 Cell 划拨协议、订阅/权益正式装配、周期报表与性能基准仍属后续工作，本切片不改变 N2–N5 未完成状态。

### 8.1.6 F5 持久时间线与谱系分支架构决策（2026-12-19）

**D-TIME-1：谱系是持久图，作用域为 `(tenant, world)`。** F5 持久化原 `lineage` 纯图的会话节点：`SessionId` 是完整强类型 ULID，节点固定 `(tenant, world, session)`；根节点无父、`fork_offset=0`、`depth=0`，其余节点记录父会话、分叉位点、canon 指针、已提交水位 `committed_seq`、深度与 `sandbox/sealed` 标记。深度上限与纯 `lineage::kMaxDepth` 一致（8）；同一父同一 `(offset)` 可分出多条互不可见分支。分叉位点不得写父的未来：`fork_offset <= parent.committed_seq` 在提交事务内校验；`advance` 只能严格前进——重复当前值的新命令被拒绝（`timeline.watermark_invalid`），只有同命令同摘要重放才幂等，禁止以回滚为名把水位调低。

**D-TIME-2：沙盒、丢弃与回滚是追加式状态转换。** 沙盒分支以 `sandbox=true` 建立，可继续 `advance` 供演练；`discard` 封存该分支及其全部后代（`sealed_at` 一次性写入，行永不删除，封存节点不可再分叉、不可复活、不可继续写入），根节点不可丢弃。回滚不是改写历史：`rollback(source, to_seq)` 从更早的已提交位点追加一条新分支（新 `SessionId`），原线保持原样可审计，需要退役时由调用方显式 `discard`；任何回滚都不复用 seq、不删除事实、不声称撤销已发生的外部效果。封存节点仍可被审计读取（链查询包含封存段），但普通写入与分叉被拒绝。

**D-TIME-3：不可变切点与保留 pin。** `TimelineCutpoint` 固化一条已提交前缀 `[0, cut_seq]`：`(scope, session, cut_seq, canon, schema_version, digest)`，`digest` 由完整元组确定性 SHA-256 派生，切点 ID 由完整 `CommandKey` 域分离派生；切点不可变、不可删除，`cut_seq` 必须 ≤ 当时已提交水位。保留 pin 是追加式证据：`pin` 增加一条未释放 pin，`release` 一次性置 `released_at_ms`，同一命令幂等、异摘要冲突，重复 release 显式冲突；pin 只证明“该前缀仍被保留声明引用”，不删除任何数据，也不替代备份/HA。pin/release 并发必须在真实双连接下验证计数正确且不超发。

**D-TIME-4：分支 checkpoint 与有界重建。** 切点即分支 checkpoint 的元数据锚：分叉引用父切点（`fork_offset` 对应已提交前缀）与 canon，回溯只走祖先链且受深度 8 与有界查询约束，不做全史物化。F5 只持久谱系图、分叉/切点与 canon 指针；会话内容事实仍由既有会话引擎/事件流承载，内容级 checkpoint（把父前缀字节复制进子分支）与跨分区 fork 共置协议属于后续增量，不在本切片伪造。

**D-TIME-5：schema 0021 与命令接入。** 新增权威表 `lineage_sessions`（可变水位/封存 head，fork 来源与身份列不可变）、不可变 `lineage_cutpoints`、`lineage_cut_pins`（单向释放）、幂等 `lineage_commands`；触发器保护根形状、深度/父链/`fork_offset ≤ parent.committed_seq`、水位单调、封存单向与不可复活、切点/pin/回执不可变与截断守卫。命令 `timeline.session.register|advance|fork|discard|rollback`、`timeline.cutpoint.create|pin|release` 均使用 `CommandKey` + 规范摘要 + 幂等回执 + `UnknownCommit` 语义；resource 位使用按 `(tenant, world)` 确定性派生的 timeline 控制资源，不新建 Cell 流。锁序固定为会话行（按 `session` 字节序）→ 切点 → pin → 回执，避免分叉与封存互相死锁。

**D-TIME-6：记忆祖先可见性接入。** `GET .../memories/recall|explain` 增加显式 `include_ancestors`：服务端按 `(tenant, world, session)` 从持久谱系取根→叶祖先链，转换成纯 `lineage::Lineage` 后交给 F3 同源召回/explain。因此分叉切点前共享的祖先记忆可见，切点后父会话新增的记忆、兄弟/旁支与父看不到子保持零泄露；未启用 `include_ancestors` 或未配置时间线存储时行为保持 F3 的精确 session 隔离。谱系读取与召回在同一读取事务/快照内完成，不采用客户端可控的可见 session 列表。

**验证要求：** 纯领域覆盖节点/切点校验、确定性 ID 与切点摘要、根/子形状与深度上限、水位单调、链构造（父链/offset/深度/作用域一致）与 `TimelineSnapshot → lineage::Lineage` 复现 `replay_chain`/`memory_visible`；真实 PostgreSQL 覆盖迁移 0021、注册/fork/advance、越界 offset、深度 8 拒绝、沙盒/丢弃封存整棵子树且根不可丢弃、回滚追加分支且原线不变、重启读回、切点不可变与双连接 pin/release 并发/重复释放冲突、命令重放/异摘要冲突、直接 SQL 篡改被触发器拒绝；HTTP 覆盖 register/advance/fork/sandbox/discard/rollback/checkpoint/pin/release/chain 与 scope 门禁，以及 `include_ancestors` 下“切点前祖先可见、切点后父新增/旁支不可见、无开关时保持精确 session”的记忆端到端用例；脚本与逻辑恢复兼容迁移 21。

**验收记录（2026-12-19）：** schema 0021 在真实回环测试库应用（4 张权威表、9 个触发器）；纯领域 `[timeline]` 36 个用例/599 条断言、真实 PostgreSQL 8 个用例/1657 条断言、真实 HTTP+PG 5 个用例/956 条断言通过，覆盖 fork/advance/sandbox/discard 封存整棵子树、rollback 追加分支且原线不变、切点不可变与双连接 pin/release 并发、重启读回、命令重放/异摘要冲突、直接 SQL 篡改拒绝，以及 `include_ancestors` 下切点前祖先可见、切点后父新增/旁支/跨 owner 零泄露、未配置存储时 fail closed；完整 Release CTest 18/18（174.14 s，无 SKIP）通过；运行角色脚本 7/7 与逻辑恢复 9/9（迁移 1–21、4 张时间线表）通过。验收中把 `advance` 收紧为严格前进（重复当前值的新命令返回 `timeline.watermark_invalid`，只有同命令同摘要重放幂等）。内容级 checkpoint 复制、跨分区 fork 共置协议、持久导演暂停/调速/注入等仍属后续工作，本切片不改变 N2–N5 未完成状态。

### 8.1.7 F4 边界增量：跨子树划拨、预留审计与账期报表（2026-12-20）

**背景与边界。** F4 主切片已提供账期、自顶向下预算树、预留/一次结算、不可变分录与租户治理，但跨分区/Cell 调拨只能先回收到根再重新分配，缺少不经过根、只移动未用额度的显式划拨原语、在途预留审计读面和账期级对账报表；同时旧 `budget_reclaimable` 以 `limit - consumed - reserved` 计算可回收额，忽略节点对子节点的 `allocated_out`，对 world 等中间节点会声称可回收超过可用余额并在更新时以 `node_overcommitted` 失败。本边界增量在不改变账本权威模型、不新建表、不引入第二套写协议的前提下补齐这三项，并修正回收上界。仍不包含跨 Cell 搬迁/导入导出协议、订阅/权益正式装配、预留到期后台收束或端到端性能基准。

**D-BUD-7：不相交非根子树间的托管划拨。** 新命令 `budget.transfer`（`allocated` 同类权限，要求账期 `open`）在同一 `(tenant, unit, period_no)` 预算树内把 `amount` 的**未用额度**从 `source_node` 移到 `target_node`：两端均非根、互不相同，且任一端不是另一端的祖先（服务端在已锁定节点上用递归 CTE 校验父子链，拒绝任何重叠子树）。源端 `limit` 减 `amount`，目标端 `limit` 加 `amount`；父节点不同时源父 `allocated_out` 减、目标父 `allocated_out` 加同一数额（源父校验源端可用额，目标父校验自身 `available >= amount`）；父节点相同时父行净变化为零，不更新父行。两端点的 `allocated_out`/`consumed`/`reserved` 永不移动。提交事务按 `node_id` 字节序一次性锁定涉及的至多四个节点，沿用固定锁序避免与 allocate/reclaim 死锁；摘要绑定方向（`source_node` 与 `target_node` 分列，交换即不同命令）。每次实际变化写一条不可变分录：两端点分别写 `transfer_out`（`limit_delta = -amount`）与 `transfer_in`（`limit_delta = +amount`），父节点不同时再写源父 `transfer_out`（`allocated_out_delta = -amount`）与目标父 `transfer_in`（`allocated_out_delta = +amount`），命令内序号固定为 0..3；同命令同摘要重放返回当前 head 与原分录证据并 `replayed=true`，异摘要 `budget.identity_conflict`，COMMIT 回复丢失仍保留 `budget.commit_unknown` → `cell::UnknownCommit` 由原命令核对。

**D-BUD-8：schema 0022 与兼容性。** 新增 `schema/0022_budget_transfer.sql`（仅新增迁移，不改写 0001–0021）：把 `budget_entries.kind` 约束扩展为包含 `transfer_out`/`transfer_in`（原十种保持有效），并新增 `budget_reservations_audit(tenant_id, unit, period_no, reservation_id)` 索引支撑按账期键集审计。不新增表或权限种类；运行角色脚本继续沿用既有 8 张预算表授权（分录表仍只读+插入），要求迁移 22；逻辑恢复预期迁移 1–22 与同一组 8 张预算表。`PostgresBudgetStore` 打开门禁提升为要求迁移 22（`0022_budget_transfer`）。

**D-BUD-9：预留审计读面与账期核对报表。** `GET /v1/cell/budget/periods/{unit}/{period}/reservations`（read scope，要求预算 `read` 权限）按 `reservation_id` 键序返回预留行，支持可选 `state`（reserved/settled/released）、`node` 过滤及 `limit`（1..256）+ `after_reservation` 独占游标与 `truncated`；非法状态、空游标或越界页返回 400。`GET .../report`（read scope）在单个事务快照内返回账期状态/修订、节点数、各 head 合计（`limit_total`/`allocated_total`/`consumed_total`/`reserved_total`/`available_total`）、按种类分录汇总、扫描分录数与 `reconciled`；聚合求和经 SQL 溢出守卫，超 int64 返回 `budget.amount_overflow` 而非截断。`reconciled=true` 同时要求（a）会计分录四种增量合计等于 head 合计，且（b）每个节点的增量合计与最新快照都等于其当前 head；两个节点以相反方向被直接 SQL 篡改使总账一致时仍报告 `reconciled=false`。缺失账期返回 `budget.period_not_found`。新增路由写操作沿用 admin、读沿用 read；未装配预算存储时 fail closed 为 `budget.unavailable`。

**D-BUD-10：回收上界修正为节点可用余额。** `budget_reclaimable` 改为返回 `available = limit - allocated_out - consumed - reserved`，使中间节点（如已向下分配的 world）的回收上限不再覆盖其子节点已占用额度；域校验、提交事务与数据库总和不变量三处一致。该修正只收紧此前会被 `node_overcommitted` 拒绝的越界请求，不改变合法回收的结果。

**验证要求：** 纯领域覆盖划拨摘要/方向/端点/金额敏感性与形状校验、预算分录新词汇、预留审计/报表请求校验、可用余额与含子节点分配的回收上界；真实 PostgreSQL 覆盖迁移 0022 与新索引/门禁、同父与跨父划拨（4 条分录、父行净额）、重放/异摘要冲突、根/同节点/祖先-后代/目标父可用不足/源端仅消费与预留锁定的拒绝、非 owner 无 `allocate` 权限拒绝、划拨后 usage 与 report 对账、父节点回收越界与合法回收、预留审计过滤/键集分页/截断、报表汇总与反向篡改仍不 reconcile、缺失账期；HTTP 覆盖 `transfers`/`reservations`/`report` 路由、scope 与预算权限门禁、错误映射、未装配时 fail closed；脚本兼容迁移 22；运行角色脚本与逻辑恢复回归通过。

**验收记录（2026-12-20）：** schema 0022 在真实回环测试库应用（约束扩宽 + 审计索引，无新表）；纯领域 `[budget]` 19 个用例/973 条断言通过；真实 PostgreSQL `[integration][cell_pg][budget]` 13 个用例/3105 条断言通过；真实 HTTP+PG `[integration][api][cell][budget]` 3 个用例/823 条断言通过；运行角色脚本 7/7（真实 PG，要求迁移 22）与逻辑恢复 9/9（迁移 1–22、8 张预算表空表核对）通过；完整 Release CTest 18/18（316.90 s）通过，仅保留既有 1 个 OS 符号链接权限跳过。本切片不改变 N2–N5 未完成状态。

### 8.1.8 持久导演控制面（2026-12-20）

**背景与边界。** F5 已持久化会话谱系，但导演控制（暂停自治、恢复运行、单步推进、倍率调整、显式注入与召回标记）仍只在旧会话引擎内存在瞬态路径，无法跨重启审计或与持久会话谱系共置。本切片在不新建 Cell 流、不改变会话事实流与既有时间线协议的前提下，为持久会话增加权威导演状态、不可变注入/召回记录与幂等命令回执，接入 `CellService`/`Gateway`/HTTP 与 `OLY_DIRECTOR_DSN` 显式装配。导演控制面只记录权威控制状态与注入/召回标记，不自行驱动外部模型或执行效果；运行时执行器消费该状态、会话级全局暂停/多会话批处理与注入转记忆属于后续工作。

**D-DIR-1：持久导演状态与规范化默认读。** 导演作用域固定为 `(tenant, world, session)`，绑定既有 `lineage_sessions` 会话行（不存在 `director.session_not_found`，世界不存在 `director.world_not_found`）；tombstone/封存会话拒绝全部导演写入（`director.session_sealed`），但已提交状态、注入、召回与命令重放仍可审计读取。模式取值 `running` / `paused_autonomy` / `paused_full`：仅 `paused_*` 可 `step`（`n` 为 1..16，否则 `director.not_paused`/`director.invalid_request`），`paused_autonomy → paused_full` 允许升级、`paused_full → paused_autonomy` 非法（`director.state_conflict`），`resume` 只能回到 `running`；倍率使用 Q16.16 定点，范围 `[0.25, 16]`（16384..1048576），默认 1.0（65536）。为避免未配置会话意外触发自治模型调用与费用，未初始化会话的规范默认模式为 `paused_autonomy`；读面返回 `initialized=false`、`revision=0`、倍率 65536、计数器为零、时间戳为 null 且不物化行。只有显式、授权且持久提交的 `resume` 命令才转为 `running`；注入、调速和读取不会隐式启用自治。既有持久化 running 状态不作迁移改写。首次实际写入才建行（`revision=1`）。所有计数器/修订号有 signed int64 上界，溢出返回 `director.amount_overflow` / `director.revision_exhausted` 而不是回绕。

**D-DIR-2：不可变注入与召回标记。** 注入按每会话 `injection_seq` 从 1 递增，正文 UTF-8 且不超过 16 KiB，拒绝 NUL/C0 控制字符（TAB/LF/CR 除外）与 DEL、过长或非法 UTF-8；种类为 `narration`（默认）或 `ambient`。召回按 `(scope, session, target_seq)` 唯一标记已存在的前缀位置：`target_seq` 必须 ≥1 且 ≤当前会话 `committed_seq`（否则 `director.target_not_committed`），重复目标返回 `director.already_recalled`；`reason` 可空、非空时仅可打印 ASCII（0x20..0x7e）且 ≤256 字节。注入与召回都是不可变追加数据，不删除事实、不修改会话水位、不回退序号；读面按键集分页（`limit` 1..256、默认 64、`after_seq` 独占游标）并返回 `truncated`。

**D-DIR-3：schema 0023、权限与契约。** 新增 `schema/0023_director.sql`（只新增迁移，要求迁移 22）：`director_states`（每会话可变 head，主键 `(tenant, world, session)`，FK `lineage_sessions ON DELETE RESTRICT`）、不可变 `director_injections`、`director_recalls` 与幂等 `director_commands`（含结果种类/ID）；触发器保护状态行删除拒绝、身份/创建时间不可变、`revision = old + 1`、更新时间单调、模式合法迁移、计数器不回退、会话存在且未封存、召回目标已提交，以及三张追加表 UPDATE/DELETE/TRUNCATE 拒绝。世界权限模型新增 `perm_director = 1 << 14`（owner 隐式全权；非 owner 由有效授权联合固定角色 revision 计算）：导演读面要求 `perm_read_world`，写面要求 `perm_director`，世界 `frozen`/`archived` 拒绝导演写（`director.lifecycle_denied`）但保留读取。六个写命令 `director.pause`/`resume`/`step`/`set_rate`/`inject`/`recall` 复用 `CommandKey` + 规范摘要 + 幂等回执 + `UnknownCommit`：resource 位使用按 `(tenant, world)` 域分离派生的 `director_control_resource`（非 Cell 流，不写流头/事实/ACL 镜像）；注入/召回 ID 由完整 `CommandKey` 域分离 SHA-256 前 16 字节确定性派生；同命令同摘要重放返回当前 head 与原证据并 `replayed=true`，异摘要 `director.identity_conflict`，COMMIT 无确定回复返回 `director.commit_unknown` 并由服务层映射 `cell::UnknownCommit`。事务内固定锁序为世界行 `FOR SHARE` → 命令回执查询 → 会话行 `FOR UPDATE` → 状态/注入/召回写入 → 回执插入，保证同一会话的写入与封存/分叉串行化。HTTP 面在 `/v1/cell/worlds/{world}/timeline/sessions/{session}/director[...]` 下提供 `GET` 状态/`injections`/`recalls`（read scope）与 `POST pause|resume|step|rate|inject|recall`（admin scope，事务内再校验世界权限），成功返回 `timeline_command_response` 形状（首次 201、重放 200）；`OLY_DIRECTOR_DSN`（及 `OLY_DIRECTOR_POOL_SIZE` 1..16，默认 4）为显式 opt-in，未配置时服务层/Gateway fail closed 为 `director.unavailable`/`cell.unsupported`。

**D-DIR-4：验证要求与验收记录。** 纯领域覆盖边界值/Q16.16、注入文本 UTF-8 安全编码与召回 reason、确定性 ID 与六类规范摘要敏感性、请求校验（含 digest 不符 `director.identity_conflict`、nil 字段/非法动作/参数）、状态/行结构校验、模式单调状态机、step/rate/计数器及 int64 上界溢出；真实 PostgreSQL 覆盖迁移 0023 门禁（迁移行、4 表、10 触发器）、未初始化默认读不物化、缺会话/世界/无权限、完整 pause/resume/step/rate 生命周期与重放/冲突/跨会话 identity conflict、注入/召回不可变与重放/重复目标/未来目标/分页截断、世界授权（read / read+director / 过期）与撤销即时生效、冻结/归档拒写可读、封存分支拒写但状态/注入/召回可审计读与重放、重启读回、直接 SQL 篡改（更新/删除/TRUNCATE 追加表与命令表、状态行删除/非法迁移/revision 跳变/时间回退/计数器回退/缺失会话/过量目标）被触发器拒绝、双连接并发注入与步进按会话行锁串行化且总计数/修订单调；HTTP+PG 覆盖默认读、scope 与权限拒绝、参数/错误映射（400/403/404/409/503）、分页、动态授权撤销、封存会话六种写全 409、重启读回与重放、冻结/归档及未装配 fail closed 且 scope 检查先于可用性。

**验收记录（2026-12-20）：** schema 0023 在真实回环测试库应用（4 张权威表、10 个触发器）；纯领域 `[director]` 9 个用例/419 条断言、真实 PostgreSQL `[integration][cell_pg][director]` 7 个用例/1811 条断言、真实 HTTP+PG `[integration][api][cell][director]` 4 个用例/987 条断言通过；运行角色脚本 7/7（真实 PG，要求迁移 23，4 张导演表默认仅 SELECT/INSERT/UPDATE、无 DELETE/TRUNCATE，注入/召回/命令表仅 SELECT/INSERT，可审计读/重放）与逻辑恢复 9/9（迁移 1–23、4 张导演表空表核对）通过；完整 Release CTest 18/18（320.56 s）通过。尚未覆盖：导演状态的运行时消费/执行器、世界级或多会话批量暂停、注入转记忆、召回对模型输出的实时影响、导演命令订阅推送与性能基准；本切片不改变 N2–N5 未完成状态。

### 8.1.9 F4++ 订阅/权益装配：订阅意图账本与预算根授信翻译（2026-12-20）

**背景与边界。** F4 已有唯一入账入口 `budget.grant` 与显式降级 `budget.downgrade`，但订阅/权益生命周期仍停留在旧 `billing` 内存态翻译器，无法跨重启审计、不能与租户预算治理共用权限，也没有把商业变更幂等翻译为根授信的持久证据。本切片增加租户级订阅意图账本与翻译对账面：订阅命令只写自己的权威表并追加待翻译意图，对账步骤再把每条意图翻译为现有预算根授信/降级命令。预算账本仍是唯一额度权威，不新建第二套写协议、不双记账；不实现支付/开票/按用量计价、角色授予翻译或跨租户合并订阅。订阅命令与翻译应用都需要调用方具备预算 `manage_periods`（读需要预算 `read`），翻译出的预算命令以原订阅命令操作者身份提交，预算事务内会再次校验该操作者的当前权限。

**D-ENT-1：订阅头与生命周期。** 订阅按 `(tenant, unit, subscriber)` 唯一，`subscription_id` 由首次 `subscribe` 的完整 `CommandKey` 域分离 SHA-256 前 16 字节派生并在重新订阅时保持不变。`EntitlementSubscription` 保存 `plan`（小写 ASCII `[a-z][a-z0-9_.-]{0,63}`）、`grant_amount`（正整数）、账期号 `period_no`（正 bigint）、状态 `active`/`cancelled`、商业修订 `revision`（每次接受的变更 +1）、连续已应用前缀 `applied_revision` 与创建/更新时间。四个命令：`entitlement.subscribe`（无订阅时创建 active rev1；已取消时复用同一 `subscription_id` 重新激活并替换 plan/amount/period；已 active 的不同命令返回 `entitlement.subscription_exists`）、`entitlement.upgrade`（active 且新额度严格大于当前值，翻译为差额 `grant`）、`entitlement.downgrade`（active 且新额度严格小于当前值且 ≥1，翻译为差额 `downgrade`）、`entitlement.cancel`（active→cancelled 终态，翻译为全额 `downgrade`，保留最后 plan/amount/period）。非 active 上的升级/降级/再次取消返回 `entitlement.subscription_state_conflict`；方向错误返回 `entitlement.amount_not_greater`/`amount_not_smaller`。

**D-ENT-2：不可变翻译意图、确定性预算命令与有序对账。** 每次订阅变更在同一事务内写：订阅头（或插入）、一条待翻译 `EntitlementTranslation`（`revision` = 新头部修订、动作 `grant`/`downgrade`、正金额、`period_no`、操作者=命令 principal、原命令 ID 与摘要、确定性 `budget_command`）与不可变命令回执。同命令同摘要重放返回当前订阅头 + 原翻译行并 `replayed=true`，异摘要/异动作/异操作者 `entitlement.identity_conflict`；COMMIT 无确定回复返回 `entitlement.commit_unknown` 并由服务层映射 `cell::UnknownCommit`。`budget_command` 由翻译 ID + 动作 + 原命令域分离派生（时间戳高 6 字节沿用原命令，随机 10 字节由 `oly.entitlement.budget-command.v1` 哈希得到），预算命令作用域为 `budget_control_stream_id(tenant)`，动作为 `budget.grant`/`budget.downgrade`，principal 为记录的操作者；`grant` 的 `source_ref` 为 `entitlement:<subscription-ulid>:<revision>`。翻译状态 `pending → applied | blocked`，`blocked → pending` 可重置，`applied` 终态；`applied` 必须带 `budget_entry_id` 与 `applied_at_ms` 并把 `applied_revision` 精确推进一格（数据库触发器要求应用修订 = 当前 `applied_revision+1`，拒绝跳序/倒序/无证据推进）。对账步骤 `apply` 不是 `CommandKey` 命令，其效果按翻译逐条幂等：`prepare` 每个订阅只选出最早未应用的一条（按 `translation_id` 升序，`limit` 1..32，`retry_blocked=true` 把 blocked 重置为 pending），服务层逐条签发确定性预算命令并调用 `BudgetStore::grant_budget`/`downgrade_budget`；成功则记录 applied 证据；确定拒绝（如 `budget.permission_denied`、`budget.insufficient_available`、账期非 open）把翻译记为 blocked 并保存机器错误码；预算 COMMIT 不确定（`budget.commit_unknown`）不标记失败而保持 pending 并报告 `unknown`；预算已成功但记录完成失败/不确定同样保持可重试，下次以同一预算命令重放而不重复入账。锁序固定为订阅行 `FOR UPDATE` → 翻译行 `FOR UPDATE` → 插入；`prepare` 只锁所选翻译行，并发 prepare/complete 由幂等预算命令与终态检查收敛（同一应用证据只有一个 `replayed=false`）。

**D-ENT-3：schema 0024、权限复用与 HTTP 装配。** 新增 `schema/0024_entitlement.sql`（只新增，要求迁移 23）：`entitlement_subscriptions`（头，唯一 `(tenant, subscription)` 与 `(tenant, unit, subscriber)`，含 applied_revision 约束与单位/订阅列表索引）、`entitlement_translations`（每订阅每修订一条，唯一 `(tenant, subscription_id, revision)` 与 `budget_command_id`，状态形状 CHECK 约束 `budget_entry`/`error_code`/`applied_at` 与状态一致）、不可变 `entitlement_commands`（幂等回执）；6 个触发器保护订阅身份列不可变、合法状态迁移、商业修订 +1、进度只能按序因已应用翻译 +1、翻译身份列不可变与终态 applied 不可改写、blocked/pending 重置、只追加回执以及三表截断守卫。权限不另建角色表，而是通过公开 `BudgetStore::effective_permissions` 复用租户预算治理：读订阅/翻译要求预算 `read`，订阅写与翻译 apply 要求预算 `manage_periods`（owner 隐式全权）。HTTP 面在 `/v1/cell/entitlement` 下：`POST|GET subscriptions`、`GET subscriptions/{subscription}`、`POST subscriptions/{subscription}/upgrade|downgrade|cancel`、`GET subscriptions/{subscription}/translations`、`GET translations?status=&limit=&after_translation=`、`POST translations/apply`（body 可选 `limit`、`retry_blocked`）；写与 apply 用 admin scope，读用 read scope；命令响应 `{state,replayed,tenant,effect:{subscription,translation}}`（新建/变更 201、重放 200），读响应 `{tenant,state:"ok",subscription}` 或分页 `truncated`，apply 响应 `{tenant,state:"reconciled",applied,blocked,unknown,truncated,items}`。错误映射：`entitlement.invalid*` 400、`permission_denied` 403、`subscription_not_found`/`translation_not_found` 404、`identity_conflict`/`subscription_exists`/`subscription_state_conflict`/方向错误/`state_conflict`/触发器约束类 409、`unavailable`/`schema_upgrade_required`/存储与 `commit_unknown` 503。`OLY_ENTITLEMENT_DSN` 与 `OLY_ENTITLEMENT_POOL_SIZE`（1..16，默认 4）显式 opt-in；服务层要求 entitlement 与 budget 两个存储同时存在，否则 fail closed 为 `entitlement.unavailable`，无内存回退。

**D-ENT-4：验证要求与验收记录。** 纯领域覆盖词汇/边界、订阅/翻译/预算命令确定性派生与敏感性、四类规范摘要字段敏感性、请求/行形状校验、生命周期迁移表；真实 PostgreSQL 覆盖迁移 0024 门禁与 3 表/6 触发器、完整订阅生命周期、重放/异摘要冲突/跨动作冲突、翻译排序与 blocked/retry_blocked、键集分页、并发完成与并发升级/降级按订阅行串行化、直接 SQL 篡改（删除/身份改写/跳修订/非法状态/未应用推进/跳序应用/回执改写/TRUNCATE）被触发器拒绝；HTTP+PG 覆盖完整翻译入账与预算对账（grant→upgrade→downgrade→cancel→reactivate 根 limit 与 usage `reconciled`）、重放/冲突、预算治理权限复用与撤销后 blocked/恢复后 retry、scope 门禁、输入校验与错误映射、分页及未装配 fail closed。

**验收记录（2026-12-20）：** schema 0024 在真实回环测试库应用（3 张权威表、6 个触发器、迁移行 24）；纯领域 `[entitlement]` 8 个用例/329 条断言、真实 PostgreSQL `[integration][cell_pg][entitlement]` 5 个用例/1101 条断言、真实 HTTP+PG `[integration][api][cell][entitlement]` 3 个用例/647 条断言通过；运行角色脚本 7/7（真实 PG，要求迁移 24，订阅/翻译表 SELECT/INSERT/UPDATE 无 DELETE，命令回执仅 SELECT/INSERT，三表均无 DELETE/TRUNCATE）与逻辑恢复 9/9（迁移 1–24、3 张权益表空表核对）通过；完整 Release CTest 18/18（325.26 s）通过。尚未覆盖：角色授予随订阅自动翻译、支付/发票/退款与按量计价、跨租户合并订阅、后台自动对账调度与订阅实时推送；本切片不改变 N2–N5 未完成状态。

### 8.1.10 F4+++ 订阅角色授予自动翻译：双账本对账（2026-12-20）

**背景与边界。** F4++ 已把订阅生命周期幂等翻译为预算根授信/降级，但订阅携带的世界角色绑定仍无持久翻译证据，取消/重新激活时世界授权无法随订阅意图自动授予与撤销。本切片增加第二条不可变角色翻译账本，把订阅变更翻译为既有世界 `grant.issue`/`grant.revoke` 命令；`WorldStore` 仍是唯一角色权威，不新建第二套授权写协议、不双记账、不新建 Cell 流。预算翻译与角色翻译在同一 `apply` 中逐条对账并分别报告，不合并账、不共享顺序；不实现支付/开票/按量计价、跨租户合并订阅、角色翻译到期或委托链展开。

**D-ENT-5：角色绑定、角色翻译账本与确定性世界授权。** 订阅头可选携带 `EntitlementRoleBinding{world:WorldId, role_name}`（两列同时非空或同时为空），首次 `subscribe` 携带绑定产生 `grant_role` 翻译，`upgrade`/`downgrade` 绑定不变则不追加，`cancel` 追加引用原 grant ID 的 `revoke_role`，取消后重新激活携带新绑定产生新的 `grant_role`。角色翻译 ID 由 `(subscription, revision, action)` 域分离 SHA-256 派生；世界 `GrantId` 由 `oly.entitlement.role-grant-id.v1` 对角色翻译 ID 哈希取前 16 字节得到，保证同一意图重放/重试收敛到同一世界授权。`schema/0025_entitlement_roles.sql` 只新增（要求迁移 24），在订阅表加两列、新增 `entitlement_role_translations`（唯一 grant ID、状态/证据 CHECK、状态与修订索引）与 2 个触发器（身份列不可变、状态单向、进度按序、拒绝 DELETE/TRUNCATE）；至此权益体系 4 表/8 触发器。角色翻译与预算翻译共用订阅修订号，各自独立推进已应用前缀。

**D-ENT-6：双账本对账、世界命令收敛与 HTTP 装配。** `apply` 在预算账本之后追加角色账本：`prepare_role_translations` 每订阅只选最早未应用的一条（按 ID 升序、`limit` 1..32、`retry_blocked` 重置 blocked，且要求同订阅更早修订均已 applied）；服务层用确定性 `grant_id` 签发世界 `grant.issue`/`grant.revoke`，每次重试新铸命令身份、效果靠确定性 grant ID 收敛，不依赖陈旧命令键；成功记 applied，确定拒绝记 blocked 并保存机器错误码（`world.no_delegation_authority`、`world.role_not_found`、`cell.permission_denied` 等），世界 COMMIT 不确定保持 pending 报 `unknown`，`grant_exists`/`grant_already_revoked` 幂等收敛为 applied。应用角色命令的 actor 是订阅记录的原操作者，世界事务内按该操作者校验当前世界权限；以委托方式签发 grant 要求角色 `max_delegation_depth>=1`（世界测试同构模式）。`IssueWorldGrantRequest` 增加可选显式 `grant_id`。HTTP 新增 `GET .../subscriptions/{subscription}/role-translations` 与 `GET /v1/cell/entitlement/role-translations`（read scope，键集分页），`apply` 响应新增 `role_items`（`kind=role`、动作/world/角色/grant ID/状态/错误码）；复用 `OLY_ENTITLEMENT_DSN`，无新增 DSN。

**验收记录（2026-12-20）：** schema 0025 在真实回环测试库应用（订阅加 2 列、1 张新表、2 个触发器、迁移行 25）；纯领域 `[entitlement]` 10 个用例/472 条断言、真实 PostgreSQL 8 个用例/1836 条断言、真实 HTTP+PG 4 个用例/1071 条断言通过；gate 自扫 7 个用例/4118 条断言通过（apply 的 `id_mutex` 按登记制补登为世界/场景服务同构的 ID 工厂短串行化）；运行角色脚本 7/7（要求迁移 25）与逻辑恢复 9/9（迁移 1–25、4 张权益表空表核对）通过；完整 Release CTest 17/18（334.36 s，唯一失败分片 `oly.shard.0` 单独重跑 60 用例/1800 断言全通过，为并行 flaky）。尚未覆盖：支付/发票/退款与按量计价、跨租户合并订阅、后台自动对账调度、角色翻译到期/委托链展开与订阅实时推送；本切片不改变 N2–N5 未完成状态。

### 8.1.11 F5++ 导演运行时推进账本：控制面到运行时消费（2026-12-20）

**背景与边界。** F5+ 已持久化导演控制面（状态、注入、召回与幂等命令），但导演状态尚未转化为任何可供运行时消费的确定性输出——暂停/单步/倍率/注入/召回只停留在权威记录层。本切片为持久会话增加不可变的推进意图账本（turn ledger）：每次有界 tick 把当前导演状态折叠成一条推进意图记录（自治推进量、Q16.16 累加余数、注入/召回可见水位），由后续运行时执行器消费并驱动模型。turn 只追加证据：**不修改时间线 committed_seq、不删除事实、不消费注入/召回**（水位是可见证据快照，真实消费仍由执行器在带外完成）。复用 `OLY_DIRECTOR_DSN`，无新增 DSN；不实现外部模型调用或多会话批量暂停。

**D-DIR-5：确定性推进决策与不可变账本。** tick 的量化输入是 1..16 个拍（由调用方拍泵持有时间，账本只持有确定性累加），`rate_q16` 是 Q16.16 每拍推进倍率（0.25..16）；纯决策函数 `decide_director_turn(mode, rate, accumulator, ticks)` 在 running 模式按 `(accumulator + rate*ticks) / 65536` 得整步、余数 [0,65536) 跨 tick 精确携带，单 tick 整步硬上限 16（超限饱和裁剪，避免一次停顿铸造无界意图）；paused_autonomy/paused_full 不产生自治推进且保持余数不变（手动 step 是独立控制命令，不混入自治账本）。账本适配器有意采用每 tick 独立决策（前序余数固定 0，余数仅作审计快照、不跨 tick 携带），保持无状态可重放。turn 行含确定性 `DirectorTurnId`（域分离 SHA-256）、签名命令身份与规范摘要、模式/倍率快照、ticks/turns/累加器、注入/召回水位、actor 与数据库权威时间；状态守卫禁止 paused 快照授予自治推进，身份列/不可变与截断触发器保护追加语义。

**D-DIR-6：幂等回执、读面与 HTTP 装配。** 独立的 `director_turn_commands` 回执表（不改写 0023 的 result_kind 约束）保证同命令同摘要重放返回原 turn 并 `replayed=true`，异摘要 `director.identity_conflict`，COMMIT 无确定回复映射 `cell::UnknownCommit`。锁序固定为世界 `FOR SHARE` → 世界 `perm_director` → 回执查重 → 会话 `FOR SHARE` → 导演状态 `FOR UPDATE` → turn 与回执插入；封存会话拒写，冻结/归档世界拒写可读，读需 `perm_read_world` 且 `get_turn` 返回会话最新 turn（无 turn 时 `director.turn_not_found`）。schema `0026_director_runtime` 只新增（要求迁移 25）：`director_turns` 与 `director_turn_commands` 两表、状态守卫/不可变/截断触发器。HTTP 在 `.../timeline/sessions/{session}/director` 下新增 `POST tick`（admin，body `ticks` 1..16 与 `command`，201 新建/200 重放，`effect.turn`）、`GET turn`（最新）、`GET turns?limit=&after_seq=`（read scope 键集分页）；turn JSON 暴露 `rate`/`rate_q16`/`ticks`/`turns`/`accumulator`/水位与证据字段。

**验收记录（2026-12-20）：** schema 0026 在真实回环测试库应用（2 张新表、5 个触发器、迁移行 26）；纯领域 `[director]` 13 个用例/485 条断言、真实 PostgreSQL 8 个用例/2184 条断言、真实 HTTP+PG 5 个用例/1278 条断言通过，覆盖 Q16.16 半数累加/倍率饱和/paused 零推进、tick 幂等重放/异摘要冲突/键集分页、直接 SQL 篡改与截断拒绝、权限门禁与 scope 校验；gate 自扫 7 个用例/4118 条断言通过；运行角色脚本 7/7（要求迁移 26）与逻辑恢复 9/9（迁移 1–26、2 张新表空表核对）通过；完整 Release CTest 18/18（300.75 s）通过。尚未覆盖：运行时执行器真正消费 turn 并驱动模型、注入转记忆、召回对模型输出的实时影响、多会话批量暂停、turn 消费水位推进与性能基准；本切片不改变 N2–N5 未完成状态。

### 8.1.12 F5+++ 导演消费游标与按注入召回（2026-12-21）

**背景与边界。** F5++ 已产出不可变推进意图（turn），F5+ 已持久注入与以已提交时间线位置为目标的召回；但运行时执行器没有"消费到哪里"的权威水位，也没有办法把召回绑定到某条注入（注入不是时间线位置）。本切片为每个 `(tenant, world, session)` 增加可变消费游标与两类不可变证据：`ack` 把 turn/注入水位严格向前推进并留下回执，`pending` 在一个快照内返回水位之后的未消费 turn 与未召回注入，`injections/{seq}/recall` 把召回绑定到一条具体注入并立即从 pending 隐藏。游标只前进、不越过账本、不修改时间线 `committed_seq`、不删事实、不把读取当作消费；执行器真正驱动模型与外部调用不在本切片范围，复用 `OLY_DIRECTOR_DSN` 无新增 DSN。

**D-DIR-7：有界水位、幂等 ack 与独立回执。** 游标 `director_cursors` 以 `(tenant, world, session)` 主键，`turn_seq`/`injection_seq` 起始 0（未初始化以 (0,0,0) 规范默认读，读取绝不物化行），首次 ack 才插入 revision 1；触发器要求会话存在且未封存、修订严格 +1、时间不回退、两个水位不得回退且至少一个前进、目标不越过账本最新序号（`director.cursor_beyond_ledger`），并拒绝 `DELETE`/`TRUNCATE`。ack 的规范摘要绑定作用域、会话、主体与具名水位（缺省与显式 0 不同；命令 nonce 不进摘要），至少具名一个水位否则 `director.invalid_ack`；同命令同摘要重放返回原生效水位与 `replayed=true` 且不二次推进，异摘要 `director.identity_conflict`。回执写入独立 `director_cursor_commands`（不改写 0023/0026 历史约束），回执查重先于封存检查，因此封存会话仍可重放旧命令，但新写一律 `director.session_sealed`；冻结/归档世界拒写可读（`director.lifecycle_denied`），读需 `perm_read_world`、写需 `perm_director`。锁序为世界 `FOR SHARE` → 权限 → 回执查重 → 会话 `FOR UPDATE` → 游标行 → 回执插入（提交前在锁下二次查重），COMMIT 不确定映射 `cell::UnknownCommit`。

**D-DIR-8：单快照 pending、按注入召回与 HTTP 装配。** `pending` 在会话 `FOR SHARE` 下取游标与两份列表的同一快照；列表严格位于游标之后、升序、由同一 `limit`（1..256）界定并各自给出 `turns_truncated`/`injections_truncated`，可选锚点 `after_turn_seq`/`after_injection_seq` 不得低于游标（`director.invalid_cursor`），因此已消费与已召回项不会重新出现。`director_injection_recalls` 以 `(tenant, world, session, injection_seq)` 唯一、`recall_id` 唯一，要求目标注入已存在（`director.injection_not_found`）、不可重复召回（`director.injection_already_recalled`）、reason ≤256 可打印 ASCII；追加式不可变，召回立即生效于 pending（无论是否已消费）。schema `0027_director_consumption` 只新增（要求迁移 26）：3 表、7 触发器（游标守卫、召回目标存在/未封存、追加式不可变、三表截断守卫），使 `PostgresDirectorStore::open` 门禁提升到迁移 27。HTTP 在 `.../director` 下新增 `GET cursor`、`GET pending?limit=&after_turn_seq=&after_injection_seq=`（read scope + `perm_read_world`）与 `POST ack`（admin + `perm_director`，body `{command, turn_seq?, injection_seq?}`，201 新建/200 重放，`state=acked`，`effect.cursor` + `effect.ack`）、`POST injections/{injection_seq}/recall`（admin，body `{command, reason?}`，201/200，`state=recalled`，`effect.recall`）；错误映射与 0023/0026 一致。

**验收记录（2026-12-21）：** schema 0027 在真实回环测试库应用（3 张新表、7 个触发器、迁移行 27）；纯领域 `[director]` 17 个用例/725 条断言、真实 PostgreSQL 8 个用例/2349 条断言、真实 HTTP+PG 6 个用例/1692 条断言通过，覆盖游标默认读不物化、严格前进/越界/回退拒绝、ack 重放与异摘要冲突、轮询快照分页与锚点下界、召回即时隐藏与重复召回、封存/冻结/权限/scope 门禁；gate 自扫 7 个用例/4118 条断言通过；脚本侧 `provision_postgres_runtime_role`/`verify_postgres_logical_backup`/`build` 单元测试 44 例（4 例需真实 PG 跳过）；完整 Release CTest 18/18（274.30 s，`oly.pg` 181.49 s）通过。同时修复测试夹具：世界夹具此前随机 WorldId 可能撞上共享库里历史 sealed 分区（`cell_pg_fixture.hpp` 断言 `"sealed" == "active"`）；现统一抽取未分配分区，并去掉分区表逐行计分断言（共享库已累积数千分区）。尚未覆盖：真正执行 turn 驱动模型、注入转记忆、多会话批量控制与消费水位性能基准；不改变 N2–N5 未完成状态。

### 8.1.13 F2+ 场景消息实时订阅（2026-12-22）

**背景与边界。** F2 已有场景控制面与数据面、每场景递增 `seq` 的消息日志与有界 REST 消息页；WS 只有 `subscribe_cell` 与旧会话流。本切片在既有 `/v1/stream` WS 上新增 `subscribe_scene` / `unsubscribe_scene`：与 REST 消息页共用同一授权读函数（`list_scene_messages`，同一 reader 校验、排序与 256 条 / 256 KiB 上界），先补发（`since_seq` 之后按 seq 升序）→ `sync` → 实时；每次投递都重新授权，访客能力/世界授权的撤销或按数据库时间到期在下一条消息投递时即以流内 `error`（`scene.permission_denied` 等）终结订阅，不等待显式通知。不新增迁移、不新增 DSN；跨 Cell 扇出、消息审核与清理、端到端性能基准不在本切片范围。

**D-SCENE-4：纯投递状态与有界背压。** `src/scene/subscription.hpp` 的 `SceneMessageFeed` 是纯状态机：保存授权游标 `cursor`、已交付连接的最新 `released_seq`、已交给连接但尚未写出 socket 的帧记账（`released`/`observe_written(connection frames_written)`），缓冲中的消息 + 在途未写帧合计不得超过一页 REST 上界（256 条 / 256 KiB）。`offer(page)` 要求页严格接续游标、seq 严格递增、同场景键、消息身份/时间/正文边界合法且 `upper_seq` 一致，否则终态 `invalid`；越界终态 `overflow` 且不接收本页任何一条（游标与已交付水位保持不变，客户端从 `released_seq` 续订无损重取）。不静默丢弃任何已入队帧。帧号以连接出站队列的单调入队计数对齐，FIFO 写出保证 `observe_written` 只释放真正离开队列的配额。

**D-SCENE-5：WS 协议、授权重检与慢消费者终态。** `subscribe_scene` 首查 read scope（`insufficient_scope`），再校验与 `subscribe_cell` 同形的场景键（`bad_stream`）、租户必须等于已配置 Cell 租户（`cell_unavailable`）、`since_seq` 为 0..int64 上界（`bad_cursor`）；单连接最多 `max_scene_subscriptions_per_connection = 64` 个场景订阅（超出 `scene.subscription_limit`），同场景重订阅替换旧订阅。先挂扇出再读第一页：提交期间的场景消息置 `pending`，sync 后补读，不在快照与实时之间漏消息。首条未命中/无权限返回带 `stream` 的流内 `error`（`scene.not_found`/`world.not_found`/`scene.permission_denied`）且无 catch-up/sync，与 REST 页一致。每订阅一个串行 drain 协程：上一页全部写出前不读下一页；出站队列触顶时等待队列空间；自上次帧写出起超过 500ms 墙钟预算（按 `steady_clock` 度量，不按 1ms tick 计数——Windows 定时器粒度约 15ms 会把 tick 预算拉长数倍）则以终态 `resync`（`{op:"resync", stream, to_seq, reason:"slow_consumer"}`）结束并解除订阅；缓冲越界 `reason:"buffer_exceeded"`；存储 `cell_busy` 有界重试，其余错误以流内 `error` 结束。`sync` 帧为 `{op:"sync", stream, from_seq: since_seq+1, to_seq: cursor}`。`unsubscribe_scene` 与连接关闭释放订阅与扇出索引，不依赖在场租约。

**验收记录（2026-12-22）：** 无 schema 迁移；纯领域 `[scene]` 10 个用例/597 条断言、真实 PostgreSQL `[integration][cell_pg][scene]` 5 个用例/1312 条断言、真实 HTTP+PG `[integration][api][cell][scene]` 9 个用例/3321 条断言通过，覆盖补发/实时顺序与同帧字段、同命令重放去重、续传游标与 head 对齐、访客/世界授权撤销与按数据库时间到期在下一条投递终结、每场景扇出与每连接 64 上限、重订阅替换、慢消费者停滞 `resync` 与从最后 seq 续订、缓冲越界、取消订阅与连接关闭释放、订阅不依赖在场租约；gate 自扫 7 个用例/4148 条断言通过；完整 Release CTest 18/18（290.72 s，`oly.pg` 195.34 s）通过。尚未覆盖：跨 Cell 扇出、消息审核/清理、订阅指标与容量基准；不改变 N2–N5 未完成状态。

### 8.1.14 F5++++ 导演注入转记忆：不可变翻译账本与幂等物化（2026-12-22）

**背景与边界。** F5+ 的持久注入正文只存在于导演证据表，F3 记忆作用域与检索无法消费；运行时导演叙事/环境消息与记忆系统割裂。本切片在提交注入的同一事务为每条注入追加一条不可变身份翻译行，再由显式 `apply` 经既有 F3 `memory.revision.put` 权威把 pending 翻译物化为注入主体的 episode 候选 revision（`owner = persona = 注入操作者`，`session = 注入所在会话`）。导演账本不直接写记忆表，不新建第二记忆权威，不改写注入/时间线 `committed_seq`/事实，不消费注入/召回，不新增后台调度或模型调用（后台对账 worker 已由 §8.1.39 补上，独立显式装配）；复用 `OLY_DIRECTOR_DSN` 与既有 `OLY_MEMORY_DSN`（需两者都已装配），无新增环境变量。

**D-DIR-9：确定性身份、同事务翻译账本与 schema 0028。** 每条已提交注入按 `(tenant, world, session, injection_seq)` 唯一对应一条 `director_memory_translations`（同时 `(tenant, memory_id)` 唯一），在注入插入事务内以 pending 落盘，重放注入不追加第二行。身份完全确定：`translation_id = SHA-256("oly.director.memory-translation-id.v1" || injection_id)` 前 16 字节；`memory_id = SHA-256("oly.director.memory-id.v1" || translation_id)` 前 16 字节；`memory_command` 取原注入命令前 6 字节 ULID 时间戳前缀，再接 `SHA-256("oly.director.memory-command-id.v1" || translation_id || injection_command)` 前 10 字节，因此同一注入的重试/重放收敛到同一记忆命令、保留原命令时间窗且不借用其他命令身份。状态只允许 `pending → applied | blocked` 与 `blocked → pending（重试）| applied`；`applied` 为终态并记录 `candidate_revision` 与 `applied_at_ms`，`blocked` 记录有界机器错误码（`^[a-z0-9_.]{1,96}$`），身份列/证据列不可改写、时间单调、行不可删除、表不可截断，CHECK 约束钉住各状态证据形状。schema `0028_director_memory` 只新增（要求迁移 27）：1 张表/2 个触发器（行守卫 + 截断守卫），`PostgresDirectorStore::open` 门禁提升到迁移 28（10 张导演表检查）；0023–0027 表结构与约束不改写。

**D-DIR-10：有序对账、失败语义、读面与 HTTP 装配。** `prepare_memory_translations` 在租户范围按 `translation_id` 升序 (=哈希序，不是注入序) 取有界批次（`limit` 1..32），只选择 active 世界且操作者在该世界按 DB 当前时间持有 `perm_director` 的行（冻结/归档世界与无权限操作者不入选而非报错），联表取注入正文并 `FOR UPDATE` 翻译行；`retry_blocked` 将 blocked 重置为 pending 并清错误证据。`complete_memory_translation` 以行锁核对并记录 applied/blocked：同证据重放返回 `replayed=true`，异证据返回 `director.state_conflict`，applied 拒绝再改。服务层 `apply` 对每条工作项构造 `MemoryScope{tenant, world, owner, owner, session}` 与 `MemoryRevisionInput{kind=episode, content=注入正文, valid_from/observed=注入 created_at_ms, confidence=1.0, importance=0.5, decay_half_life_ms=0, source_seq=injection_seq, inducer_version="director.inject.v1"}`，用确定性 `memory_command` 签发 Cell 身份、经既有摘要与校验调用记忆存储 `put_revision(expected_revision=0)`：成功记录候选 revision 为 applied；`memory.commit_unknown` 保持 pending 并在响应计 `unknown`；确定拒绝（含身份/修订冲突、非法内容等）折叠为合规机器错误码记 blocked；完成回执写失败同样报 `unknown` 留待重试。已 applied 的行不再入选，因此重复 `apply` / `retry_blocked` 不重写记忆；记忆命令重放由 F3 既有幂等语义保证不重复建 revision。读面 `list_memory_translations`（read scope + 世界 `perm_read_world`、会话必须存在）支持 `status` 过滤与 `after_translation` 键集分页（`limit` 1..256）。HTTP 新增 `POST /v1/cell/director/memory-translations/apply`（admin scope，可选 body `limit` 1..32 / `retry_blocked` 布尔，响应 `{tenant,state:"reconciled",applied,blocked,unknown,truncated,items}`）与 `GET /v1/cell/worlds/{world}/timeline/sessions/{session}/director/memory-translations?status=&limit=&after_translation=`（read scope，响应 `{tenant,world,translations,truncated}`）；未装配导演存储为 `director.unavailable`，未装配记忆存储或 memory 失败映射见 `status_for`（`memory.unavailable` 503 等）。

**验收记录（2026-12-22）：** schema 0028 在真实回环测试库应用（1 张新表、2 个触发器、迁移行 28，导演表共 10 张）；纯领域 `[director]` 19 个用例/823 条断言、真实 PostgreSQL `[integration][cell_pg][director]` 9 个用例/2748 条断言、真实 HTTP+PG `[integration][api][cell][director]` 8 个用例/2287 条断言通过，覆盖翻译行校验/身份确定性/派生敏感性、注入同事务 pending 与重放不重复、状态过滤与键集分页、权限/冻结世界/操作者过滤、applied 幂等与冲突/blocked 重试重置、直接 SQL 篡改/删除/截断拒绝、真实 HTTP apply→F3 记忆读回与召回、隐私 scope 隔离、重复 apply 不重复物化、冻结世界拒写、scope/输入校验与缺记忆存储 fail closed；gate 自扫 7 个用例/4148 条断言通过；运行角色脚本 7/7（要求迁移 28，`director_memory_translations` SELECT/INSERT/UPDATE 无 DELETE/TRUNCATE）与逻辑恢复 9/9（迁移 1–28、新表空表核对）通过；完整 Release CTest **18/18**（179.51 s，`oly.pg` 119.64 s）通过。验收同时修正测试假设：applied 终态拒改探针需用 `WHERE status='applied'`；0028 外键使 `director_injections` 单表 TRUNCATE 先被 FK 拒绝（现有守卫测试改为断言 FK 拒绝，并保留新表截断守卫断言）；逻辑恢复脚本预期空表清单加入新表；HTTP 分页按 `translation_id` 哈希序而非注入序断言。尚未覆盖：后台自动对账调度、模型直接消费导演记忆、注入编辑/撤回、记忆遗忘/合并策略与性能基准；本切片不改变 N2–N5 未完成状态。

### 8.1.15 F5+++++ 世界级批量导演控制：有界原子动作与不可变审计快照（2026-12-22）

**背景与边界。** F5+ 起导演暂停/恢复/步进仅按单会话命令执行；运营或剧本编排要对一组会话同时暂停/恢复/单步时只能发多条请求，既没有跨会话原子性，也没有世界级审计回执。本切片在既有导演控制面之上增加显式批量命令：一个签名命令在一个事务内作用于同一世界显式列出的 1..32 个唯一会话，逐会话仍走既有状态机与确定性命令身份，并留下不可变批次回执和逐会话状态快照。批次不新增时间线/事实/注入/召回/游标语义，不隐式选择"世界全部会话"、不跨世界或跨租户、不做后台重试/撤销/订阅推送；复用 `OLY_DIRECTOR_DSN`，无新增 DSN。

**D-DIR-11：批次回执、逐会话快照与 schema 0029。** `director_batches` 是不可变批次回执：主键 `(tenant_id, batch_id)`、唯一 `(tenant_id, command_id)`，记录 world/actor/action/`mode`（仅 pause）/`step_count`（仅 step，1..16）/规范摘要/`session_count` 1..32/创建时间，CHECK 钉住三类动作形状，外键指向世界。`director_batch_items` 是追加式逐会话结果：主键 `(tenant_id, batch_id, ordinal)`、唯一 `(tenant_id, batch_id, session_id)` 与 `(tenant_id, command_id)`，记录确定性逐会话 `command_id` 与变更后完整导演状态快照（mode/rate_q16/steps/injections/recalls/revision/created/updated 时间）；外键指向批次、世界与会话。触发器共 6 个：批次行守卫拒绝 UPDATE/DELETE；条目行守卫拒绝 UPDATE/DELETE 并校验父批次存在、世界一致、ordinal 小于 session_count、结果 mode 与批次动作一致（pause=mode、resume=running、step 为暂停态且 steps_issued ≥ n）；两表各一个截断守卫；两表各一个 `DEFERRABLE INITIALLY DEFERRED` 完整性约束触发器，在 COMMIT 时强制每批恰有 `session_count` 条有序条目。schema `0029_director_batches` 只新增（要求迁移 28），`PostgresDirectorStore::open` 门禁提升到迁移 29（12 张导演表检查），0023–0028 结构不改写。

**D-DIR-12：规范化摘要、原子事务与读取面。** 动作枚举 `pause/resume/step`，分别签发 `director.batch_pause|resume|step` 命令；`DirectorBatchId = SHA-256("oly.director.batch-id.v1" || CommandKey 字段) 前 16 字节`；逐会话 `command_id` 取批次命令 ULID 前 6 字节时间戳前缀再拼 `SHA-256("oly.director.batch-item-command-id.v1" || batch_id || session) 前 10 字节`。请求摘要把会话集合按 16 字节 ID 升序规范化后作为单一字段计入，因此请求中会话顺序不影响摘要与锁序，重复/空/超过 32/含 nil 会话被拒绝。事务锁序：世界 `FOR SHARE`（必须 active）→ actor `perm_director` → `INSERT ... ON CONFLICT DO NOTHING RETURNING 1` 批次回执；冲突时按 `(tenant, command_id)` 读取已有批次，若 world/actor/action/mode/step_count/digest/session_count 完全一致则返回原批次与条目快照（`replayed=true`），否则 `director.identity_conflict`。新批次按会话 ID 升序逐个 `lock_session FOR UPDATE`→状态行 `FOR UPDATE`，执行既有 `apply_director_pause/resume/step`、持久化新状态并插入条目；任一目标不存在/封存/转换非法/溢出都使整笔事务回滚，不留部分状态或回执。读取需 `perm_read_world`（任意世界生命周期可审计）：`get_batch` 按 ID 返回批次与有序条目（他世界返回 `director.batch_not_found`），`list_batches` 按 `batch_id` 哈希序键集分页（`limit` 1..64，默认 64，`after_batch` 必须非 nil）。HTTP 新增 `POST /v1/cell/worlds/{world}/timeline/director/batches`（admin scope，body `{command, action, sessions, mode?, n?}`，首次 201/重放 200，`state:"batched"`，`effect:{batch,items}`）、`GET .../timeline/director/batches?limit=&after_batch=`（read scope，`{batches,truncated}`）与 `GET .../director/batches/{batch}`（read scope，`{batch,items}`）；缺存储 `director.unavailable`（503），错误映射沿用导演错误族（`batch_not_found` 404、批次不可变/不完整与转换冲突 409、非法输入 400）。

**验收记录（2026-12-22）：** schema 0029 在真实回环测试库应用（2 张新表、6 个触发器、迁移行 29，导演表共 12 张）；纯领域 `[director]` 21 个用例/942 条断言（新增 2 个用例/119 条，覆盖动作词汇、批次/逐会话确定性 ID、排序规范化摘要无关顺序而敏感于动作/mode/n/会话集合/世界/主体/命令、请求与审计行/快照校验）、真实 PostgreSQL `[integration][cell_pg][director]` 10 个用例/3255 条断言、真实 HTTP+PG `[integration][api][cell][director]` 9 个用例/2693 条断言通过，覆盖原子暂停/恢复/单步、失败批次整体回滚、未初始化会话规范默认、精确重放与同命令异请求冲突、封存/未知会话与冻结世界门禁、越权与 scope 门禁、不可变详情快照、批次键集分页、拦截直接 SQL UPDATE/DELETE/TRUNCATE 与延迟完整性（空批次 COMMIT 拒绝）；gate 自扫 7 个用例/4148 条断言通过；运行角色脚本 7/7（要求迁移 29，两张批次表只授 SELECT/INSERT、无 UPDATE/DELETE/TRUNCATE）与逻辑恢复 9/9（迁移 1–29、两张批次表空表核对）通过；完整 Release CTest **18/18**（233.52 s，`oly.pg` 133.22 s）通过。验收中修正的假设：命令摘要字段名必须唯一，故会话集合编码为单一 `sessions` 字段（按规范顺序拼接 16 字节 ID）；`director_batches` 单表 TRUNCATE 先被条目外键拒绝（测试断言外键拒绝，并保留条目表截断守卫断言）；批次按规范化顺序逐目标处理并在失败时整体回滚，因此错误码取决于排序后的首个失败目标（测试以单目标构造未知/封存错误）。尚未覆盖：世界全部会话自动选择/游标、跨世界或跨 Cell 批次、批次撤销或重试调度、批量订阅推送与性能基准；本切片不改变 N2–N5 未完成状态。

### 8.1.16 F4+ 预留到期收束：显式 TTL 租约、到期终态与有界收束 worker（2026-12-22）

**背景与边界。** F4 的预留只有可选 `expires_at_ms` 且明确"过期不自动回收，仍需显式 release/settle 以免误释放已在上游发生的效果"；这保障了未知外部效果安全，却缺少显式 TTL 租约语义、到期终态和后台收束路径。本切片在不改变默认安全语义的前提下增加显式 opt-in 租约：`expiry_policy=manual|lease`，只有 lease 预留（必须带 `expires_at_ms`）在数据库时间达到截止点后可由显式 `budget.expire` 命令终结为 `expired` 并释放在途 `reserved`；manual 预留的 `expires_at_ms` 仍仅作信息字段，永不被收束或自动释放。expiry 只释放预算账本的在途预留，不证明外部效果未发生，不取代结算/释放或业务对账，不实现支付/发票/按量计价、跨 Cell 搬迁或手动过期；不新建第二套账本或后台写协议。

**D-BUD-11：TTL 策略、终态与 schema 0030。** `budget_reservations` 新增 `expiry_policy text NOT NULL DEFAULT 'manual'`（仅 `manual|lease`，CHECK `lease` 必须有 `expires_at_ms`，旧行保持 manual）；预留状态约束扩为 `reserved|settled|released|expired`；`guard_budget_reservation` 替换为将 `expiry_policy` 纳入不可变身份列并允许 `reserved → settled|released|expired` 的一次性终态迁移（终态行冻结、禁止 DELETE）；`budget_entries.kind` 约束扩为包含 `expire`（仍走 0020 快照触发器）；新增 partial index `budget_reservations_lease_due(tenant_id, unit, expires_at_ms, reservation_id) WHERE state='reserved' AND expiry_policy='lease'` 支撑有界到期扫描。`schema/0030_budget_reservation_expiry.sql` 只新增迁移（要求迁移 29，`PostgresBudgetStore::open` 门禁提升到迁移 30，既有 8 张预算表数量不变）；0020–0022 的既有行、回执与 grant 不变。

**D-BUD-12：显式到期命令、权限与不变式。** 以下为一次性显式命令 `budget.expire`：请求仅含 `(tenant, unit, period_no, reservation)`，摘要与 release 同样绑定这些字段但动作/回执独立；服务签发 `budget.expire` 身份，域校验形状与摘要。store 要求当前数据库时间下 actor 持预算 `spend`（与 release 相同），锁序 node `FOR UPDATE` → reservation `FOR UPDATE`；仅 `state=reserved` 可终结（否则 `budget.reservation_conflict`），仅 `expiry_policy=lease` 且带截止点可到期（否则 `budget.reservation_not_expirable`），必须 `expires_at_ms <= now`（否则 `budget.reservation_not_due`），manual 或未到期的 lease 拒绝且不改动任何行。到期在节点行内 `reserved -= amount`、保持 `consumed`/`limit`/`allocated_out` 不变，预留置 `expired`、`settled_amount=NULL`，写一条不可变 `expire` 分录（`amount=reservation.amount`、`reserved_delta=-amount`、快照后值）与幂等回执；同命令同摘要重放返回当前行与原件（`replayed=true`），异摘要 `budget.identity_conflict`，COMMIT 回复丢失保留 `budget.commit_unknown` 由原命令核对（映射 `cell::UnknownCommit`）。`list_due_reservations`（读需 `read`）按 `(expires_at_ms, reservation_id)` 升序扫描 DB 当前到期 lease（`state='reserved' AND expiry_policy='lease' AND expires_at_ms <= now`），`limit` 1..256、`truncated` 有界。预留请求摘要保持兼容：`manual`（默认）不新增字段，原 F4 回执重放摘要不变；只有显式 `lease` 才把 `expiry_policy` 计入规范摘要。

**D-BUD-13：读面、HTTP 与后台收束 worker。** 新增 `GET /v1/cell/budget/due-reservations?unit=&limit=`（read scope，`{tenant,unit,reservations,truncated}`）、`POST /v1/cell/budget/periods/{unit}/{period}/reservations/{reservation}/expire`（admin scope，body 仅 `command`，201/200 `state:"expired"`，`effect:(reservation,node,entry)`；`reservation_not_expirable`/`reservation_not_due`/`reservation_conflict` 409）以及预留响应增加 `expiry_policy`；`reserve` body 接受可选 `expiry_policy`。`app::BudgetExpiryWorker`（header/实现固定在 app 模块）以显式 `(tenant, unit, actor, batch_limit 1..256, interval 1..3600000ms)` 配置，`run_once()` 先查到期 lease，再逐条经 `CellService` 签发新的 `budget.expire` 命令：成功计 expired/replayed，冲突/已不存在/不再到期计 skipped，未知 COMMIT 计 unknown 而不伪造失败，其他确定错误计 failed；扫描失败独立标记，绝不绕过账本权限。后台线程立即扫一次后按间隔唤醒，`stop()` 幂等并 join 在途 tick，tick 串行化且命令 ID 工厂在短临界区生成新命令。`oly-server` 在同时设置 `OLY_BUDGET_EXPIRY_ACTOR`（非 nil principal）与 `OLY_BUDGET_EXPIRY_UNIT` 时装配该 worker（要求 `OLY_BUDGET_DSN`；可选 `OLY_BUDGET_EXPIRY_LIMIT` 默认 32、`OLY_BUDGET_EXPIRY_INTERVAL_MS` 默认 1000），无显式 actor/unit 时保持关闭并 fail closed；线程预算表新增 `budget_worker` 行，停机在 server 停止前先 stop worker。

**验收记录（2026-12-22）：** schema 0030 在真实回环测试库应用（无新表，迁移行 30；新增 partial index/约束替换/守卫触发器替换）；纯领域 `[budget]` 20 个用例/1043 条断言、真实 PostgreSQL `[integration][cell_pg][budget]` 15 个用例/4121 条断言（含到期租约/手工预留拒绝/未到期/越权/重放/冲突/关闭账期到期/使用对账/直接 SQL 篡改/worker 集成）、真实 HTTP+PG `[integration][api][cell][budget]` 4 个用例/1171 条断言通过；gate 自扫 7 个用例/4178 条断言通过（登记 `budget_expiry_worker.cpp` 的单写者收束线程与短锁）；运行角色脚本 7/7（要求迁移 30，预算表授权沿用 0020，无新表）与逻辑恢复 9/9（迁移 1–30）通过；完整 Release CTest **18/18**（160.08 s，`oly.pg` 128.50 s）通过。验收中修正的假设/现象：`manual`（默认）预留摘要不新增字段以保持既有 F4 回执可重放，只有 `lease` 显式改变意图与摘要；租约创建要求截止点在 DB 时间内严格未来，到期测试使用新鲜 DB 时钟加 ≥500ms 截止点与 650ms 等待避免夹具时钟陈旧；到期守卫拒绝改写 `expiry_policy`/终态行；到期扫描使用数据库时间而非进程时间。尚未覆盖：manual 过期、外部未知效果对账、跨 Cell/分区租约、分布式 worker 协调或外部时钟；本切片不改变 N2–N5 未完成状态。

### 8.1.17 F4++ 权益后台自动对账调度：有界周期双账本对账与显式装配（2026-12-22）

**背景与边界。** F4++/F4+++ 的 `apply` 是显式请求触发的对账步骤：订阅变更只追加 pending 预算/角色翻译，调用方必须主动调用 HTTP `apply` 才会推进到预算根授信/降级与世界角色授予/撤销。本切片复用既有后台 worker 模式，为 `apply` 增加固定线程、有界周期调度，使待处理翻译无需外部轮询即可收敛；不新增 schema、不新建第二套写入协议、不改变翻译状态机或权限语义，不做分布式租约/多 worker 抢占、支付/发票/按量计价或订阅实时推送。

**D-ENT-7：有界周期对账 worker 与失败语义。** `app::EntitlementReconcileWorker`（header/实现固定在 app 模块）以显式 `(tenant, actor, batch_limit 1..32, interval 1..3600000ms, retry_blocked)` 配置，每个 tick 在串行临界区调用一次 `CellService::apply_entitlement_translations`：预算翻译沿用确定性预算命令与不可变分录，角色翻译沿用确定性世界 grant ID 与 `grant.issue/revoke`；结果计数直接来自 apply 结果并分别报告 `budget_items`/`role_items`/`applied`/`blocked`/`unknown`/`truncated`；批次准备失败（缺服务、非法选项、权限拒绝或存储错误）置 `failed=true` 与机器 `error_code`，不伪造成功也不绕过预算治理。默认 `retry_blocked=false`，仅处理 pending 行，避免对永久拒绝的 blocked 行每周期重试；显式 `retry_blocked=true` 才把 blocked 重置为 pending 重试。预算 COMMIT/世界 COMMIT 未知保持 pending，并由下一 tick 以同一确定性意图收敛，不在 worker 层盲重发。后台线程启动立即对账一次后按间隔唤醒，`start()` 拒绝重复启动，`stop()` 幂等并 join 在途 tick；线程预算表新增 `entitlement_worker` 行。

**D-ENT-8：`oly-server` 显式 opt-in 装配。** 仅在设置 `OLY_ENTITLEMENT_RECONCILE_ACTOR`（非 nil principal ULID）时启用，要求同时配置 `OLY_ENTITLEMENT_DSN` 与 `OLY_BUDGET_DSN`（预算翻译与世界角色授予分别依赖两个权威存储）以及合法 `OLY_CELL_TENANT`；可选 `OLY_ENTITLEMENT_RECONCILE_LIMIT`（默认 8，即 `default_entitlement_translation_batch`，范围 1..32）、`OLY_ENTITLEMENT_RECONCILE_INTERVAL_MS`（默认 1000，范围 1..3600000）与 `OLY_ENTITLEMENT_RECONCILE_RETRY_BLOCKED`（0/1，默认 0）。只设置任一相关环境变量而缺少 actor、DSN 或值非法均启动失败；构建未包含 worker 的 `oly-server` 遇到这些变量也 fail closed。停机在 server 停止前先 stop worker。

**验收记录（2026-12-22）：** 无 schema 变更（迁移保持 30，门禁不变）；纯领域 `[entitlement]` 11 个用例/484 条断言（新增 worker 选项边界与非法值校验）、真实 PostgreSQL `[integration][cell_pg][entitlement]` 9 个用例/2377 条断言（新增真实 worker tick：预算 1000+300 根授额、角色 grant 应用与缺失角色 blocked、`retry_blocked=false` 跳过/`true` 重试后 grant 生效且 grant ID 与确定性派生一致、取消同 tick 应用 downgrade+revoke、升级应用差额、后台线程收敛新订阅并拒绝重复 start/干净 stop）、真实 HTTP+PG `[integration][api][cell][entitlement]` 4 个用例/1175 条断言（既有路由无回归）通过；gate 自扫 7 个用例/4208 条断言通过（登记 `entitlement_reconcile_worker.cpp` 的固定线程/短锁）；运行角色脚本 7/7 与逻辑恢复 9/9（迁移 1–30）通过；完整 Release CTest **18/18**（146.00 s，`oly.pg` 124.20 s）通过。尚未覆盖：多 worker 租约/抢占、跨租户并行调度、blocked 退避与告警、翻译到期/撤销的独立周期策略、订阅实时推送；本切片不改变 N2–N5 未完成状态。

### 8.1.18 F2++ 场景消息治理：不可变审核事件、保留策略与读时过滤（2026-12-23）

**背景与边界。** F2 场景消息是不可变追加日志，只有发送者/正文/seq 与有界读页，没有授权隐藏或保留期限。本切片在不修改、不删除任何消息事实的前提下增加场景级审核与保留期限：`hide`/`restore` 追加不可变审核事件，场景保留策略以不可变修订追加、由数据库当前时间在读时判定过期；隐藏/过期状态从不写回消息行，审计与证据完整保留。不做内容编辑、硬删除/物理清理、后台清理 worker、申诉工作流、跨 Cell 扇出或跨场景批量审核；不新增后台线程或 DSN。

**D-SCENE-6：审核权限位与读时状态。** 世界权限新增 `perm_moderate_scenes = bit15`（`all_world_permissions` 含 bit15，已定义合法位 8..15；owner 隐式全权，可按既有版本化角色/授权/委托授予与撤销；访客能力不含审核位）。场景域新增 `SceneMessageState(visible/hidden/expired)` 与 `SceneModerationAction(hide/restore)`。消息有效状态按最新审核事件（有则 hidden/visible，否则 visible）与最新保留策略（`retention_ms > 0` 且消息 `created_at_ms + retention_ms <= 数据库当前时间` 则 expired；否则再看审核）在读时计算：审核隐藏优先于保留过期，`retention_ms=0` 关闭保留。普通消息页只返回 `visible`；带 `include_hidden=1` 的读请求额外要求世界 `perm_moderate_scenes`（场景读权限照常先校验），并返回每条消息的 `state`。治理读面（当前策略与审核历史）需场景读权限。

**D-SCENE-7：schema 0031 不可变账本。** `scene_message_moderation_events` 以 `(tenant, world, scene, seq, revision)` 为主键、`(tenant, world, scene, command_id)` 唯一、外键绑定 `scene_messages`（`ON DELETE RESTRICT`），记录 `action=hide|restore`、`reason`（≤200 字节、无控制字符）、actor/command/摘要/时间；`scene_message_retention_policies` 以 `(tenant, world, scene, revision)` 为主键、`(tenant, world, scene, command_id)` 唯一、外键绑定 `scenes`，`retention_ms=0` 或 `100..315360000000`（100ms..10 年）。`guard_scene_governance_immutable` 拒绝两表 UPDATE/DELETE，复用 `guard_scene_truncate` 拒绝 TRUNCATE（共 4 个触发器）。`0031_scene_message_governance.sql` 只新增迁移（要求迁移 30）。写事务按世界分区 guard（`ACTIVE(epoch)`）→场景行 `FOR UPDATE` → 校验 active 场景与权限 → 回执查重/最新修订递增插入；同命令同摘要重放原行 `replayed=true`，异摘要 `scene.identity_conflict`，与当前状态相同的 hide/restore `scene.moderation_conflict`，消息不存在 `scene.message_not_found`；保留策略未配置时读返回 revision 0 规范默认且不物化行；冻结/归档世界或冻结/归档场景拒写（`lifecycle_denied`）但保留已提交治理证据的读与重放。治理操作不写 Cell 事实/流头/回执；每次治理操作事务内检查迁移 31（缺迁移 `scene.schema_upgrade_required`）。

**D-SCENE-8：服务/HTTP 与脚本门禁。** 服务命令 `scene.message.moderate` / `scene.retention.set` 复用 `CommandKey`、规范摘要（操作、场景键、seq/action/reason 或 retention_ms）与幂等结果；查询 `get_scene_retention`、`list_scene_message_moderation`（按 `revision` 键集分页，`limit` 1..64，校验消息存在）。HTTP 新增 `GET /v1/cell/worlds/{world}/scenes/{scene}/governance`（read scope，返回当前保留策略及缺失时的默认 revision 0）、`POST .../scenes/{scene}/retention`（admin scope，body `{command, retention_ms}`，201/200，`state:"retention_set"`）、`POST .../scenes/{scene}/messages/{seq}/moderation`（admin scope，body `{command, action: hide|restore, reason?}`，201/200，`state:"moderated"`）、`GET .../scenes/{scene}/messages/{seq}/moderation?limit=&after_revision=`（read scope，`{scene,world,tenant,seq,moderation,truncated}`）；`GET .../messages` 接受 `include_hidden=0|1`。错误映射：`scene.message_not_found` 404；`scene.moderation_conflict`/`scene.revision_exhausted`/`scene.governance_immutable` 409；输入非法 400；`scene.page_bound_invalid` 413；缺迁移 503 `scene.schema_upgrade_required`。运行角色/逻辑恢复脚本门禁提升到迁移 31，两张治理表仅 SELECT/INSERT（无 UPDATE/DELETE/TRUNCATE）。

**验收记录（2026-12-23）：** schema 0031 在真实回环测试库应用（2 张新表、4 个触发器、迁移行 31）；纯领域 `[scene]~[integration]` 11 个用例/631 条断言（新增治理词汇/边界用例）、真实 PostgreSQL `[integration][cell_pg][scene]` 6 个用例/1801 条断言、真实 HTTP+PG `[integration][api][cell][scene]` 10 个用例/3863 条断言通过，覆盖权限与输入校验、hide 重放/异摘要冲突/重复动作冲突、restore/rehide 修订递增、缺失消息、普通读隐藏与 `include_hidden` 授权返回有效状态、访客无权包含隐藏、审核历史键集分页与权限、保留策略设置/重放/冲突/默认读不物化、数据库时间到期隐藏并显示 `expired`、禁用保留恢复可见、事实行数不变、冻结场景拒写可读、直接 SQL UPDATE/DELETE/TRUNCATE 拒绝；`[world]~[integration]` 10 个用例/2076 条断言（权限位 15 与已知位边界）；gate 自扫 7 个用例/4208 条断言通过；运行角色脚本 7/7（要求迁移 31，两张治理表仅 SELECT/INSERT、拒绝 UPDATE/DELETE/TRUNCATE）与逻辑恢复 9/9（迁移 1–31、两张治理表空表核对）通过；完整 Release CTest 18/18（185.00 s，`oly.pg` 124.71 s）通过。尚未覆盖：跨 Cell 扇出审核传播、申诉/二审、物理清理或归档存储、保留策略按消息/主体细分、审核指标与性能基准；本切片不改变 N2–N5 未完成状态。

### 8.1.19 F5+ 切点与保留 pin 到期：逻辑过期、有界回收与派生索引清理（2026-12-23）

**背景与边界。** F5 的切点不可变、pin 只能显式一次性 release，没有保留期限：长期运行后切点和未释放 pin 只增不减，无法表达“该前缀只保留一段时间”，也没有办法回收已过期 pin 在派生部分索引中的条目。本切片增加可选保留窗口：切点创建与 pin 追加均可带 `retention_ms`（0 表示永久，否则 100 ms..10 年），过期状态由数据库当前时间在读时计算；不删除或改写任何切点事实，过期切点仅从默认列表隐藏，可按 id 读取或显式审计列表查看。新增有界维护命令释放已到期 pin，回收 `lineage_cut_pins` 的不可变行在派生部分索引中的条目；不做自动后台 worker、物理删除/归档、跨作用域保留策略或按消息/主体细分，不引入新 DSN 或新权限位。

**D-TIME-7：可选保留窗口与读时状态。** `lineage_cutpoints` 与 `lineage_cut_pins` 各新增不可变列 `retention_ms bigint NOT NULL DEFAULT 0` 与 `expires_at_ms bigint`，CHECK 约束钉住形状：`retention_ms=0` 时 `expires_at_ms` 必须为 NULL；否则 `expires_at_ms - created_at_ms = retention_ms` 且严格大于创建时间。历史行保持 `retention_ms=0`（永久），旧命令摘要不变：`digest_create_timeline_cutpoint` / `digest_pin_timeline_cutpoint` 仅在 `retention_ms != 0` 时追加该字段，因此既有回执继续精确重放。创建切点时自动追加的首个 pin 共享切点的保留窗口；后续 `pin` 可带自己的窗口。派生 `TimelineCutpointState`：存在未释放且未过期的 pin 为 `pinned`；否则若 `expires_at_ms <= 数据库当前时间` 为 `expired`；否则 `active`。`pin_count` 只计未释放且未过期 pin。`pin` 命令拒绝已过期切点（`timeline.cutpoint_expired` 409），过期不可通过新 pin 复活；`release` 仍可一次性记录未释放 pin 的显式释放（含已过期 pin）。

**D-TIME-8：schema 0032 与派生索引回收。** `0032_timeline_retention.sql` 只新增迁移（要求迁移 31，迁移行 32）：两表各加 `retention_ms`/`expires_at_ms` 与形状 CHECK；替换 `guard_timeline_pin` 把两列纳入不可变身份集合（仅 `released_at_ms` 保留一次性 NULL→时间戳迁移）；新增部分索引 `lineage_cut_pins_due(tenant, world, expires_at_ms, pin_id) WHERE released_at_ms IS NULL AND expires_at_ms IS NOT NULL` 与 `lineage_cutpoints_expiry(tenant, world, expires_at_ms, cut_id) WHERE expires_at_ms IS NOT NULL`。`PostgresTimelineStore::open` 门禁提升到迁移 32（仍为 4 张时间线权威表）。默认列表读时按 pin 活跃性与到期时间过滤 `expired`；`get` 返回过期行的有效状态；`list_cutpoints` 新增 `include_expired`（默认 false，true 返回全部并带 `state`/`retention_ms`/`expires_at_ms`）。有界命令 `timeline.cutpoint.reap`（`limit` 1..256，默认 64，`CommandKey` + 规范摘要 + 幂等回执 `reaped.<released>.<expired>`）：锁取 scope 内 `expires_at_ms <= now` 的未释放 pin（按截止时间、pin_id 升序 `FOR UPDATE`），逐条写入 `released_at_ms = now`（LESS 一行仅一次，pin 行本身保留为不可变证据），使这些条目的部分索引项被回收；随后在相同上限内统计当前已过期且无活跃 pin 的切点数供观测。重放返回原计数并 `replayed=true`，异摘要 `timeline.identity_conflict`；切点行永不被删除或改写。

**D-TIME-9：服务/HTTP 与脚本门禁。** `CreateTimelineCutpointRequest` / `PinTimelineCutpointRequest` 增加 `retention_ms`，`ReapTimelineCutpointsRequest` / `ReapTimelineCutpointsResult` 与 `TimelineReapOutcome` 贯穿 `TimelineStore`/`PostgresTimelineStore`/`CellService`/`CellGateway`/`CellServiceGateway`；`ListTimelineCutpointsRequest` 增加 `include_expired`。HTTP `POST .../timeline/cutpoints` 与 `POST .../cutpoints/{cut}/pins` 接受可选 `retention_ms`（非负整数，非法窗口 400 `timeline.invalid_retention`，时间溢出 409 `timeline.amount_overflow`），`GET .../timeline/cutpoints?include_expired=0|1`，新增 `POST /v1/cell/worlds/{world}/timeline/cutpoints/reap`（admin scope，body `{command, limit?}`，201/200 `state:"reaped"`，`effect:{released_pins, expired_cutpoints}`）；切点 JSON 增加 `retention_ms`/`expires_at_ms`（无到期为 null）/`state`。运行角色/逻辑恢复脚本门禁提升到迁移 32（无新表，时间线四表授权不变），`world_pg_fixture` 迁移列表补 0032。

**验收记录（2026-12-23）：** schema 0032 在真实回环测试库应用（无新表、2 组列/CHECK、pin 守卫替换、2 个部分索引、迁移行 32）；纯领域 `[timeline]~[integration]` 37 个用例/653 条断言（新增状态词汇/边界、保留窗口/摘要兼容与敏感性、reap 请求校验）、真实 PostgreSQL `[integration][cell_pg][timeline]` 9 个用例/2395 条断言、真实 HTTP+PG `[integration][api][cell][timeline]` 6 个用例/1489 条断言通过，覆盖默认关闭保留行为不变、无效窗口拒绝、切点/自动 pin 共享到期、显式 pin 覆盖保护、过期后默认列表隐藏而审计列表完整且带 `state`、过期切点新 pin 拒绝、reap 释放到期 pin/重放/再次调用无重复释放、切点与 pin 行数不变（不删事实）、直接 SQL 改写 retention/expires 拒绝；gate 自扫 7 个用例/4208 条断言通过；运行角色脚本 7/7（要求迁移 32）与逻辑恢复 9/9（迁移 1–32）通过；完整 Release CTest 18/18（192.81 s，`oly.pg` 130.33 s）通过。验收中验证了 `list_cutpoints` 游标与过滤/新增列共存，以及 reap 达到 `released_at_ms` 一次性迁移由触发器校验。尚未覆盖：后台定期回收 worker、按作用域默认保留策略、切点物理删除/归档与根会话保留、按消息或主体细分、跨 Cell 保留协调、容量与性能基准；本切片不改变 N2–N5 未完成状态。

### 8.1.20 F3 遗忘策略：scope 保留规则、读时到期与不可逆 forget（2026-12-23）

**背景与边界。** F3 记忆已有可逆的逻辑隐藏/恢复 overlay，但没有作用域级保留期限，也没有不可逆终止单个记忆的语义；长期运行后过期或敏感记忆无法退出日常召回。本切片增加按完整 `MemoryScope` 版本化的保留策略与显式不可逆 `forget` 标记：保留策略按最新修订与数据库时间在读时让过期记忆退出 `recall`/`explain`（可由新策略恢复可见）；`forget` 是终态并超控保留策略，拒绝后续写入/恢复/合并进入，同时删除派生投影中的内容副本、保留权威行作为不可删除审计证据。不实现后台自动遗忘 worker、物理清除/归档/备份窗口、按 kind/主体/重要度细分策略、遗忘对其他外部副本的传播或向量索引重排。

**D-MEM-4：schema 0033 与 append-only 证据。** `memory_scope_retention_policies` 追加不可变修订：PK `(tenant,world,owner,persona,session,revision)`、唯一 `(...,command_id)`，`retention_ms=0` 或 100..315360000000，记录 actor/command/摘要版本/摘要/时间。`memory_forgets` 每 `(scope,memory)` 唯一终态行：唯一 `(scope,command_id)`、FK→`memory_heads ON DELETE RESTRICT`、空或 ≤200 字节无控制字符 reason、actor/command/摘要/时间。两表行守卫拒绝 UPDATE/DELETE、复用 `guard_memory_truncate` 拒绝 TRUNCATE；`guard_memory_not_forgotten` 挂在 `memory_revisions`/`memory_overlays`/`memory_legacy_bindings` 的 INSERT 与 `memory_heads` 的 INSERT/UPDATE 上，对已遗忘 memory 抛 `memory.forgotten_terminal`。schema `0033_memory_forget` 只新增（要求迁移 32，迁移行 33），`PostgresMemoryStore::open` 门禁提升到迁移 33。

**D-MEM-5：读时保留分类、不可逆终态与幂等。** 新增 `MemoryRetentionState(retained/expired/forgotten)` 与共享 `compute_memory_retention_state`（forgotten 优先；retention>0 且 `recorded_at_ms + retention_ms <= now` 则 expired）；PG 到期判定用 `oly_cell.wall_ms()`，内存参考存储用可注入毫秒时钟。`get` 返回权威记录并附带有效 `retention_state`（过期/遗忘仍仅对同一 scope owner 可审计读取）；`recall`/`explain` 在候选枚举阶段硬过滤 forgotten 与 expired（PG SQL 常数 cutoff + `NOT EXISTS forgets`；内存按未过期/未遗忘索引过滤并累计 `rejected_retention`），`rebuild_scope` 不再把过期/遗忘文档写回投影。`memory.retention.set` 命令同命令同摘要重放原策略、异摘要 `memory.identity_conflict`，否则 revision+1。`memory.forget` 按 scope→head `FOR UPDATE`→按 command 重放（`replayed=true`）/异摘要冲突；已遗忘同 memory 其他命令 `memory.forget_conflict`；缺失 `memory.not_found`；成功插入终态行、删除该 memory 的派生投影四表行、推进 watermark 与 active_docs；此后 put/review/bind/merge 目标均 `memory.forgotten_terminal`。`get_forget` 返回不可变证据（缺失 `memory.forget_not_found`）。

**D-MEM-6：服务、HTTP 与装配。** `ScopedMemoryStore` 增加 `set_retention`/`get_retention`/`forget`/`get_forget`，`InMemoryScopedMemoryStore` 与 `PostgresMemoryStore` 同步实现；`CellService`/`CellGateway`/`CellServiceGateway` 接入并复用 `UnknownCommit` 映射。HTTP 新增 `GET /v1/cell/worlds/{world}/memories/governance?persona=&session=`（read scope，返回 `revision/retention_ms/updated_by/command/updated_at_ms`，未配置为 revision 0 且 `updated_by/command` 为 null）、`POST .../memories/governance/retention`（reply scope，body `{command, persona, session, retention_ms}`，201/200 `state:"retention_set"`）、`POST .../memories/{memory}/forget`（reply scope，body `{command, persona, session, reason?}`，201/200 `state:"forgotten"`）、`GET .../memories/{memory}/forget?...`（read scope，缺失 404）；记忆记录 JSON 增 `retention_state`、统计增 `rejected_retention`；错误映射 `memory.forget_conflict`/`memory.forgotten_terminal`/`memory.forget_immutable`/`memory.retention_policy_immutable` 409、`memory.forget_not_found` 404、`memory.invalid_*` 400。复用 `OLY_MEMORY_DSN`，无新 DSN。

**验收记录（2026-12-23）：** schema 0033 在真实回环测试库应用（2 张新表、6 个触发器、迁移行 33，记忆表共 13 张）；纯领域 `[memory_scope]` 8 个用例/375 条断言、真实 PostgreSQL `[integration][cell_pg][memory]` 7 个用例/1579 条断言、真实 HTTP+PG `[integration][api][cell][memory]` 2 个用例/529 条断言通过，覆盖保留窗口边界与输入校验、默认策略不物化、策略重放/同命令异摘要冲突、到期前后 get/recall/explain/rebuild 状态与统计、策略清除恢复可见、forget 证据/重放/冲突/缺失、遗忘后 get 审计状态且 recall/explain/重建隐藏、put/review/bind/merge 写入拒绝、直接 SQL UPDATE/DELETE/TRUNCATE 与修订/覆盖/绑定/head 复活拒绝；gate 自扫 7 个用例/4208 条断言通过；运行角色脚本 7/7（要求迁移 33，`memory_scope_retention_policies`/`memory_forgets` 仅 SELECT/INSERT、无 UPDATE/DELETE/TRUNCATE）与逻辑恢复 9/9（迁移 1–33、两张新表空表核对）通过；完整 Release CTest 18/18（199.26 s，`oly.pg` 136.80 s）通过。尚未覆盖：后台按保留策略自动转化过期记忆、物理清除与备份窗口、遗忘对派生缓存/外部副本的传播、按 kind/主体/重要度细分保留、向量索引与性能基准；本切片不改变 N2–N5 未完成状态。

### 8.1.21 R1 共享 libpq 存储管道去重（2026-12-23）

**背景与边界。** F3–F5+ 的多个 `*_pg` 适配器各自复制了 libpq 结果 RAII、参数编码、绝对查询期限、行访问器、凭据无关错误映射与有界连接池；这些副本一旦行为漂移，会让提交点期限安全、错误码与等槽语义不一致。本切片把横切管道抽到新共享静态库 `Oly::pg`（`src/pg`），不改变任何适配器的 schema、SQL、锁序、行映射或对外 HTTP 契约。`cell_pg` 的非阻塞握手/能力探测/专属槽池与 Cell 错误分类保留在自身（与传输安全绑定），只复用结果包装与参数编码；`memory_pg` 保持原有错误映射（不提取 policy code、55P03 不折算 timeout、22003 不折算 invalid_input）与无期限重装的 execute 通路。

**共享模块。** `oly/pg/libpq.hpp` + `src/libpq.cpp` 提供：`PgResult` 移动所有权包装；`ok_status`/`tuples_or_command`/`sqlstate_of`；`ErrorProfile{prefix, map_lock_not_available, map_numeric_range, policy_codes}` 与 `sanitized_error(profile, operation, result)`（固定脱敏文案、`<prefix>.<token>` P0001 策略码有界提取、SQLSTATE 分类可配置）；`Params`（文本/空值/整数/无符号/布尔/optional/最大精度 double/hex bytea/强类型 ID/请求摘要/ContentId/16 字节原始数组，全部有序绑定）；`Deadline` 单调绝对预算与 `Sql{conn, deadline, cap, profile}`（每条语句重装 `SET LOCAL statement_timeout` 再执行，耗尽返回 `<prefix>.timeout`）；事务辅助 `execute_simple`/`execute_params`/`begin_transaction`/`rollback_transaction`/`commit_transaction`（COMMIT 无回复或 class 08 返回 `<prefix>.commit_unknown`，确定服务端错误先回滚再返回脱敏错误）；行访问器 `text_at`/`null_at`/`i64_at`/`u64_at`/`bool_at`/`double_at`/`optional_i64_at`/`optional_text_at`/`bytea_at`/`affected_rows`/`id_at<Id>`/`id_bytes_at`/`id_from_bytes<Id>`/`id_bytes_of<Id>`/`digest_at`/`content_id_at`。`oly/pg/pool.hpp` + `src/pool.cpp` 提供 `ConnectionPool`：构造时按 `pool_size` 固定槽位；`open_connection()` 保持两种历史设置语义（lazy 忽略 `SET` 失败且仅正值下发，closeable 严格要求 `statement_timeout`/`lock_timeout` 成功，均设 `client_encoding UTF8`）；`adopt_first` 接收 open 时已校验迁移的连接放入 0 号槽；`Lease` 独占借还且移动即转交；`acquire()` 保留 lazy（槽锁内重连、等槽仅超时唤醒）与 closeable（`closed` 标志、解锁重连并二次检查、谓词唤醒、超时/关闭/打开失败分别返回词汇错误）两种模式，错误码与文案由 `PoolVocabulary` 保持原值；`release()` 在 closeable 模式检查连接健康与事务态、对 INTRANS/INERROR 执行 ROLLBACK、未知或损坏连接丢弃，lazy 仅释放槽位；`close_all()` 关闭全部连接（closeable 另置 closed 并唤醒等待者）。

**适配器接入。** `budget_pg`/`director_pg`/`entitlement_pg`/`memory_pg`/`timeline_pg` 删除本地 `PgResult`/`Params`/`Deadline`/`Sql`/行访问器/池实现，改用 `using pg::...` 与 `constexpr pg::ErrorProfile kErrorProfile{...}`，保留原模块 `sanitized_error`/事务薄包装与 `session()`（显式传入 profile）。`cell_pg` 复用 `PgResult`/`Params`，保留其非阻塞 `PgConn`/socket 超时/实例指纹/能力检查/`Slot` 池与 `pg_error` 映射。CMake 新增 `src/pg`，六个 `*_pg` 目标依赖 `Oly::pg`；`tests/unit/test_pg_pipeline.cpp`（`[pg][pipeline]` 单元 + `[integration][pg][pipeline]` 真实 PG）覆盖参数编码、期限单调、错误分类 profile 差异、池借还/满载/关闭/回滚与设置生效，并在 gate 锁白名单登记共享池。

**验收记录（2026-12-23）：** `[pg][pipeline]` 4 个用例/63 条断言通过（3 个纯单元 + 1 个真实 PG 池/错误分类）；受影响真实 PostgreSQL 全量 `[integration][cell_pg]` 217 个用例/68117 条断言通过（205 passed/12 skipped；跳过项为未设置专用 deadline DSN 的故障注入用例，完整 CTest 显式设置三项 DSN 后无 SKIP）；真实 PG + HTTP 全部回归通过，覆盖所有既有适配器行为；gate 自扫 7 个用例/4268 条断言通过；运行角色脚本 7/7 与逻辑恢复 9/9（迁移 1–33）通过；完整 Release CTest **18/18**（198.61 s，`oly.pg` 135.31 s）通过；全树构建收敛（`scripts/build.py --check`）。行为边界：纯重构不改 schema/HTTP/错误码/摘要；`cell_pg` 连接池与 `memory_pg` 无期限 execute 通路保留原实现；N1 收口与后续切片仍待推进。

### 8.1.22 N1 收口：历史无期限遗留积压的有界排空（2026-12-23）

**背景与边界。** 在执行期限（schema 0016）与受理计量（0012/0014）之前已经受理的命令可能既没有 `execution_deadline_ms`，又没有按条/字节计量：`expire_due_commands` 永远不会选中它们，schema 3 审计只能报告这类遗留积压。本切片新增显式管理命令（迁移 0034）在有界事务内终结无效果证据的历史遗留未完成回执。仅 accepted/running、无执行期限、`NOT admission_metered OR admission_bytes IS NULL`、`accepted_at_ms <= before_ms`、无 `reconciliation_pending`/`audit_hold`/`recovery_hold`，且属于 ACTIVE(epoch) 分区与 active 流的命令会被扫描；有任务/attempt/journal/候选/outbox/费用票据证据的命令只计入跳过，不改写 hold 或状态。不删除回执、事实、任务或账本；不提供后台自动 worker、无证据强制清除、证据自动对账或跨分区批处理。

**D-BACKLOG-1：schema 0034 与幂等命令账本。** `admission_backlog_drain_commands` 以 `(tenant_id, partition_id, command_id)` 为主键，记录摘要版本/摘要、`owner_epoch`、`before_ms`、`retention_ms`、`scan_limit` 及一次完成的结果计数（`scanned/drained/skipped_evidence/skipped/deferred`，`scanned = drained + skipped_evidence + skipped + deferred`、`drained <= scan_limit`、`scanned <= 512`）。行守卫只允许未完成行一次转为 `completed` 并冻结所有请求/审计字段，之后拒绝 UPDATE/DELETE；TRUNCATE 被截断守卫拒绝。命令先以 `ON CONFLICT DO NOTHING` 插入 claim 再扫描，并发重复命令在唯一索引上等待后读取已完成行并返回存储计数；摘要覆盖 tenant/partition/owner_epoch/command/before_ms/retention_ms/limit，同命令异参数 `cell.identity_conflict`。锁序沿用 `partition FOR UPDATE` → stream `FOR UPDATE`（确定键序）→ receipt `FOR UPDATE` → 全局排序 quota accounts → reservation → task/outbox；扫描窗口 `min(512, limit*8)`，候选按 `(accepted_at_ms, tenant_id, principal_id, stream_id, action, command_id)` 排序；`limit` 仅限制本次终态化条数，剩余合格项计 `deferred`。

**D-BACKLOG-2：终结语义、存储与 CLI。** 证据检查复用 `inspect_pending_command`：无阻塞项的命令将无 attempt 的 ready/claimed 任务转 terminal、释放属于该命令待处理任务的 `reserved` 票据、回执置 `state='failed'`/`result_code='legacy_drained'`/`terminal_at_ms`/`retain_until_ms`（保留期地平线溢出则 `cell.invalid_legacy_drain` 整批回滚）、inbox 置 failed，由既有触发器归还受理条数与字节；有证据项计 `skipped_evidence` 且不改任何行；生命周期非 active、并发状态变化或不满足扫描条件的项计 `skipped`。`PostgresCellStore::drain_legacy_backlog` 返回 `LegacyBacklogDrainReport`/`NotCommitted`/`LegacyBacklogDrainUnknown`（COMMIT 无回复保持未知，同命令重试幂等）。`oly-provision` 新增 `schema: 4`（字段 `tenant/partition/command/epoch/before_ms/retention_ms/limit`；`retention_ms` 1..31536000000，`limit` 1..64；`before_ms` 不得晚于数据库当前时间，非法请求 `cell.invalid_legacy_drain`，非 ACTIVE 或 epoch 不符 `cell.stale_owner`，缺分区 `cell.partition_missing`；缺迁移 0034 `cell.schema_upgrade_required`）。输出 `status=drained|replayed|not_committed|unknown`、固定 scope 与 counts（仅 drained/replayed 输出），退出码沿用 0/2/3/4；仅精确重放返回存储计数而不重新扫描。运行角色脚本门禁提升到迁移 34，`admission_backlog_drain_commands` 为管理只读表（仅 SELECT）；逻辑恢复脚本要求迁移 1–34 并核对新表空表。

**验收记录（2026-12-23）：** schema 0034 在真实回环测试库应用（1 张新表、4 个触发器、迁移行 34）；`[unit][app][provision]` 17 个用例/414 条断言（含 schema 4 解析/边界/报告与隐私）；真实 PostgreSQL `[integration][cell_pg][legacy_drain]` 4 个用例/1204 条断言通过，覆盖范围/epoch/before_ms/缺分区校验且失败不留 claim、遗留无期限无计量回执终结（failed/legacy_drained、inbox failed、零事实、审计后 unmetered 归零）、精确重放 stored counts、同命令参数冲突、直接 SQL UPDATE/DELETE/TRUNCATE 拒绝、before_ms 截止与 limit/deferred 分批、重放不重排剩余项、outbox 证据跳过且保留、无证据任务连同任务终态化、计量回执不进入遗留扫描；gate 自扫 7/4268；`scripts/test_provision_cli.py` 进程级覆盖升级前 fail closed、迁移 16–34 后真实 CLI drained/replayed/identity_conflict 与审计前后计数（保留 fixture 库）；运行角色脚本 7/7、逻辑恢复 9/9（迁移 1–34、新表空表核对）；完整 Release CTest **18/18**（238.83 s，`oly.pg` 140.14 s）通过，全树构建收敛。尚未覆盖：后台自动排空、证据阻塞项自动对账、跨分区批处理、超大规模游标与性能基准；N1 的期限收束运营告警与 `oly-server` 就绪装配仍待推进。

### 8.1.23 N1 收口：期限收束运营告警与运行就绪装配（2026-12-23）

**背景与边界。** 后台收敛 worker（`BudgetExpiryWorker`、`EntitlementReconcileWorker`、`TaskStorageWorker` 的期限收束）此前只把失败/未知/待对账计数留在内存结果或被调用方丢弃，运营侧既看不到降级也不会在组件失效时失去就绪；`oly-server` 的 `/v1/health/ready` 也只反映本地生命周期与写租约，无法聚合已装配的后台组件。本切片不新增 schema/迁移/HTTP 写路由，只补齐运营观测与就绪装配。

**D-OPS-1：稳定告警分类与累计诊断。** 新增纯函数 `app::budget_expiry_alert_code`（优先级 `budget.expiry_scan_failed` > `budget.expiry_item_failed` > `budget.expiry_unknown`）、`app::entitlement_reconcile_alert_code`（`entitlement.reconcile_failed` > `entitlement.reconcile_blocked` > `entitlement.reconcile_unknown`）与 `app::task_command_expiry_alert_code`（`cell.command_expiry_rejected` / `cell.command_expiry_unknown`，正常扫描与仅带证据待对账标记不算失败）。`BudgetExpiryWorker`/`EntitlementReconcileWorker` 新增线程安全 `diagnostics()`，返回累计 ticks、各类计数与最后一次结果快照，`degraded()` 只看最后一次扫描/对账的硬失败（`scan_failed`/`failed`），不以待处理工作判定降级；诊断锁与 `tick_mutex` 分离，就绪读取不等在途扫描。`TaskStorageSnapshot` 仍以累计 `commands_expired`/`command_expiries_marked`/`command_expiry_errors` 为准。降级 tick 以 `OLY_LOG_WARN_RATE` 输出固定低基数原因码（不含实体 ID/凭据）：预算 61、任务期限待对账 62、任务期限降级 63、权益 64；`reconciliation_marked>0` 额外告警把带证据命令挂起待显式对账。`oly-task-worker` 存储车道在默认启用期限收束时即产出告警；`oly-server` 服务启动时输出预算/权益 worker 已启用的固定参数日志（不含 principal/凭据）。

**D-OPS-2：`oly-server` 就绪装配。** `api::ServerConfig` 新增 `readiness_probes`（`ReadinessProbe{name, check}`，回调必须非阻塞，异常兜底为 `api.readiness_probe_threw`，缺回调为 `api.readiness_probe_missing`，空原因码归一为 `api.readiness_probe_failed`）。`Server::readiness()` 汇总本地生命周期（`local`：`api.not_started`/`api.stopped`）、写入租约（`write_lease`，原因取自 replica 写阻塞原因，缺省 `api.write_lease_blocked`）与全部探针，输出 `ReadinessReport{ready, live, write_block_reason, components[]}`；`ready()` 仍保持本地语义不变。`GET /v1/health/ready` 返回 `{check, ok, scope, components:[{name, ok, reason?}], write_block_reason?}`，状态码随 `ready` 200/503；`/v1/health/live` 只反映本地生命周期，不因依赖降级而失败。`oly-server` 为已装配的 `budget_expiry_worker`（`running` 且 diagnostics 非降级；否则 `budget.worker_stopped`/`budget.expiry_scan_failed`/`budget.expiry_item_failed`）与 `entitlement_reconcile_worker`（`entitlement.worker_stopped`/`entitlement.reconcile_failed`）注册探针；停机顺序保持 worker 先 stop、readiness 随 `Server::stop` 撤回。

**验收记录（2026-12-23）：** 无 schema/迁移（保持迁移 34）与脚本门禁变化；`[golden][api][lifecycle][health]` 1 个新用例/33 条断言（本地未启动、组件齐全、探针未就绪 503、探针抛异常 503、liveness 独立 200、停机后 `api.stopped`）；`[budget][expiry_worker]` 1 个新用例/14 条断言（告警优先级与未配置服务诊断计数/降级）；`[entitlement][reconcile_worker]` 1 个新用例/11 条断言；`[app][task_storage_worker][expiry]` 新增告警分类用例，整个过滤 6 个用例/127 条断言通过（真实 worker 日志出现期限待对账与降级告警）；真实 PG 两个 worker 回归用例 255/361 条断言通过；`[golden][api][lifecycle]` 2 个用例/132 条断言；gate 自扫 7 个用例/4268 条断言；完整 Release CTest **18/18**（233.01 s，`oly.pg` 135.95 s）通过，全树构建收敛。尚未覆盖：把 worker 诊断计数/告警接入外部 metrics/trace 导出、`oly-task-worker` 独立 readiness 端点与统一服务编排/进程监督、告警外部路由（Webhook/ALERT 通道）、控制命令保留容量、正式双角色部署与连接冒烟。

### 8.1.24 运营观测：有界指标导出与任务入口就绪/指标面（2026-12-23）

**背景与边界。** §8.3 要求 liveness、readiness 与管理诊断分开并暴露低基数运营读数；此前只有限速日志与就绪探针，独立任务 worker 也没有可供编排探活的端点。本切片新增共享指标模块 `src/obs`（`Oly::obs`）、`oly-server` 的 `GET /v1/metrics` 与独立任务入口的运营 HTTP 面（`/health/live`、`/health/ready`、`/metrics`）；不新增 schema/迁移（保持迁移 34）、不改变业务写路径，不提供 OTLP/外部告警路由或延迟直方图。

**D-OBS-1：有界指标登记表。** `obs::MetricRegistry` 在装配期定容家族（默认 256），支持无标签 `Counter`/`Gauge`、抓取时求值的 observed counter/gauge（异常折算为 0，不让一次抓取打垮进程）与固定标签集合的 `LabeledCounter`。标签名/值仅允许有界可见 ASCII（值 1..64 字节），每个标签家族序列上限 1..64，装配期一次 `bind` 得到稳定句柄；热路径零锁、零查找、零动态基数。名称/帮助/标签/容量/回调缺失返回稳定错误码（`obs.metric_*`）；`render_prometheus()` 按指标名排序输出 `# HELP`/`# TYPE`/样本（Prometheus 文本 0.0.4，唯一进程内锁只串行注册与渲染，计数器/读数更新为无锁原子）。约定指标名 `oly_` 前缀、计数器 `_total` 后缀、帮助文本与标签不含实体 ID 或凭据。

**D-OBS-2：`oly-server` 指标面与 worker 诊断。** `api::Server` 内建指标表并通过 `Server::metrics()` 允许装配方在 start 前追加观察者；默认登记 `oly_http_requests_total` 与 `oly_http_responses_total{class="1xx".."5xx"}`（类别预绑定，非法状态归 5xx；experimental/限流早期退出同样计数，响应类别在本次响应完成后可见于下一次抓取）、生命周期/写租约/复制（`oly_server_live|ready|write_blocked`、`oly_replica_lease_remaining_ms|quorum_need|ship_enabled`）、配置/包络修订（`oly_config_revision`、`oly_envelope_revision|applied_revision`）、限流与审计（`oly_rate_admitted_total|limited_total|table_full_total`、`oly_audit_recorded_total`）、回执窗口（committed/pending/tombstones 与 evicted/tombstones_dropped/expired_hits 计数）与归档进度（`oly_tier_enabled|rows`）。`GET /v1/metrics` 与健康诊断采用同一门禁（Bearer + 平台 Owner + admin scope），返回 `text/plain; version=0.0.4; charset=utf-8`，不回显 token/DSN。`oly-server` 为已装配的预算到期/权益对账 worker 追加累计计数与 `*_degraded` 读数，观察者只读取线程安全 `diagnostics()` 快照，不等待在途扫描。

**D-OBS-3：独立任务入口运营面。** `app::TaskWorkerOpsServer`（`src/app/task_worker_ops`）固定单 io 线程、异步 Beast HTTP/1.1、每连接独立超时与最大 8 KiB 头、响应后关闭（无 keep-alive）；路由只读 worker 快照与指标表，不访问数据库。`GET /health/live` 反映本地进程存活；`GET /health/ready` 区分 `worker_lane`（failed/lane_exited → `task_worker.lane_exited`，停机中或 quiesced → `task_worker.stopping`，未运行 → `task_worker.starting`）与 `journal`（`task_worker.journal_unavailable`），二者均就绪才返回 200，否则 503，响应体含 `components`；`GET /metrics` 导出 `oly_task_worker_*` 计数/读数（live/ready/quiesced/lane_exited/journal_available/queued_controls/in_flight/pending_results/pending_recoveries/retained_outstanding 与 pumps/coalesced/controls_rejected/completed/unknown/命令期限收束/日志再验证计数），就绪读数与路由同源。配置组 `OLY_TASK_OPS_PORT`（1..65535）启用，可选 `OLY_TASK_OPS_HOST`（数值 IPv4/IPv6，缺省 `127.0.0.1`）；非回环地址必须显式 `OLY_TASK_OPS_PLAINTEXT_ALLOWED=1`，否则配置拒绝 `task_worker.ops_plaintext_denied`；无端口但设置其余项拒绝 `task_worker.ops_incomplete`。运营面在 worker 启动成功后开始服务、停机收束前因 `g_stop_requested` 立即返回 stopping，worker/slot 析构前停止监听并 join；绑定/非法地址失败退出 1（`task_worker.ops_bind_failed`/`task_worker.ops_metrics_failed`），不输出凭据。

**验收记录（2026-12-23）：** 全树构建收敛；`[obs][metrics]` 4 个用例/75 条断言；`[unit][app][task_worker][ops]` 3 个用例/73 条断言（readiness 矩阵、路由/指标登记、真实回环 HTTP 启动/重启/停止/重复启动拒绝/非回环明文拒绝/非法地址）；`[unit][app][task_worker]` 13 个用例/306 条断言（含新增 ops 配置严格解析与秘密不回显）；`[golden][api][lifecycle][metrics]` 1 个用例/22 条断言（文本格式、请求/响应按类计数、外部指标追加、owner+admin 门禁、不回显 bootstrap）；`[golden][api][lifecycle]` 3 个用例/154 条断言；gate 自扫 7 个用例/4328 条断言；真实 `oly-task-worker` 进程（测试库活动分区 65532）冒烟：`/health/live` 200、`/health/ready` 200、`/metrics` 200（`oly_task_worker_live 1`、`oly_task_worker_ready 1`）、未知路径 404；完整 Release CTest **18/18**（234.63 s，`oly.pg` 136.88 s）。无 schema/迁移（保持迁移 34）与脚本门禁变化，未运行逻辑恢复（沿用迁移 34 证据）。尚未覆盖：外部 metrics/trace 导出协议与告警路由、延迟直方图、跨进程聚合、统一编排/进程监督与正式双角色部署、控制命令保留容量（冻结）。

### 8.1.25 延迟直方图与阶段耗时观测（2026-12-24）

**背景与边界。** §8.3 要求暴露各阶段等待/延迟；上一片已有计数器与快照读数，但缺少分布信息。本切片在 `Oly::obs` 增加固定桶直方图，并把 HTTP 请求、后台收敛 tick 与任务存储泵耗时接入既有 Prometheus 端点；不新增 schema/迁移（保持迁移 34）、不改变业务写路径，不引入外部抓取/OTLP、告警路由或跨进程聚合。

**D-OBS-4：固定桶直方图。** `obs::Histogram` 以微秒为内部观察单位，桶上界在装配期固定（1..16 个，严格递增，`(0, 24h]`），默认 `kDefaultLatencyBucketsMicros` 为 5ms..10s 共 11 桶。热路径无锁：二分定位命中桶后仅对命中桶、总数与总和做原子加；抓取时按桶升序累计。渲染为 Prometheus histogram：`name_bucket{le="<秒>"}`（整数秒不带小数点、小数去尾零，纯整数换算不依赖 locale）、`le="+Inf"`（总计数）、`_sum`（秒）、`_count`。空句柄观察为 no-op；名称不得以保留后缀 `_bucket`/`_sum`/`_count` 结尾（`obs.metric_name_reserved`）；边界/桶数非法返回 `obs.metric_buckets_invalid`。`Histogram` 句柄可复制并共享状态，注册/渲染仍由指标表短锁串行。

**D-OBS-5：阶段耗时接入。** `api::Server` 默认登记 `oly_http_request_duration_seconds`：在 `handle_impl` 入口计时、内层（含 experimental 前置门与限流提前退出）返回后观察微秒耗时，再返回响应；因此本次抓取响应体反映此前已完成的请求，下一次抓取可见本次抓取自身耗时。`BudgetExpiryWorkerOptions`/`EntitlementReconcileWorkerOptions` 增加可选 `on_tick(std::chrono::microseconds)`：在串行 tick 完成后、释放 `tick_mutex` 后调用，回调异常被吞掉，不影响扫描/统计；`oly-server` 在既有 worker 指标块内登记 `oly_budget_expiry_worker_tick_duration_seconds`/`oly_entitlement_reconcile_worker_tick_duration_seconds` 并通过共享原子目标发布句柄，装配方未启用 worker 时无额外指标。`TaskStorageWorkerOptions` 增加可选 `on_pump(std::chrono::microseconds)`：在存储车道每次 `runner->pump` 后以 steady_clock 计时，先更新快照计数再调用回调，异常同样隔离；`oly-task-worker` 在启用运营 HTTP 面时登记 `oly_task_worker_pump_duration_seconds`，句柄由运营状态对象持有并在服务启动失败时仅清空原子目标，避免回调并发观测悬空。

**验收记录（2026-12-24）：** 代码提交 `4bea6d1`。全树构建收敛；`[obs][metrics]` 6 个用例/113 条断言（直方图确定性渲染、边界/保留后缀/容量校验、空句柄与观察累计）；`[golden][api][lifecycle][metrics]` 1 个用例/27 条断言（`oly_http_request_duration_seconds` 文本与跨请求计数递增）；`[golden][api][lifecycle]` 3 个用例/159 条断言；`[budget][expiry_worker]` 1/21 与 `[entitlement][reconcile_worker]` 1/18（tick 观察者时长与异常隔离）；`[app][task_storage_worker]` 25 个用例/910 条断言（含 pump 观察者时长与异常隔离）；真实 PG worker 回归 255/361 条断言；`[unit][app][task_worker][ops]` 3/73、`[unit][app][task_worker]` 13/306；gate 自扫 7 个用例/4328 条断言；真实 `oly-task-worker` 进程（测试库活动分区 65532，`OLY_TASK_OPS_PORT`）冒烟：`/health/ready`/`/health/live`/`/metrics` 均 200，指标文本含 `oly_task_worker_pump_duration_seconds` 的 `_bucket`/`_sum`/`_count`；完整 Release CTest **18/18**（194.82 s，`oly.pg` 132.57 s）。无 schema/迁移与脚本门禁变化，未运行逻辑恢复（沿用迁移 34 证据）；尚未覆盖：外部 Prometheus 抓取/OTLP 导出与告警路由、跨进程聚合、统一编排/进程监督、正式双角色部署与连接冒烟、控制命令保留容量（冻结）。

### 8.1.26 模型任务受理配置接入 `oly-server`（2026-12-24）

**背景与边界。** `CellServiceOptions` 已支持服务端固定的 `text_task_provider`/`text_task_model`/`text_task_config_version`、`max_output_bytes_limit` 与 `text_task_partition`，`POST /v1/cell/streams/{stream}/model-tasks` 也已由真实 PG/HTTP 测试覆盖；但 `server_main::configure_cell` 从未设置这些选项，导致 `oly-server` 即使配置了 `OLY_TEXT_TASK_*` 仍一律返回 `cell.text_task_unconfigured`，且未配置 `OLY_CELL_DSN` 时该组环境变量会被静默忽略。本切片只打通受信任装配与严格配置链，不开放生产模式、不改变 demo 固定身份/示例世界，也不改变宿主持久 handoff 与统一编排待办。

**D-TASK-1：严格配置解析。** 新增 header-only `app::cell_text_task::parse_config(get, receipt_retention_ms)`（`src/app/include/oly/app/cell_text_task_config.hpp`）：五个键 `OLY_TEXT_TASK_PROVIDER`/`MODEL`/`CONFIG_VERSION`/`MAX_OUTPUT_BYTES`/`PARTITION` 全缺省表示未启用（保持旧行为）；任一出现则要求 provider/model/config_version 三者非空且为 1..128 个 `[A-Za-z0-9_.-]` 字符（`cell_text_task.incomplete`/`name_invalid`），可选的 `MAX_OUTPUT_BYTES` 为 1..65536（`cell_text_task.max_output_bytes`）、`PARTITION` 为 0..65535（`cell_text_task.partition`）；启用时 `receipt_retention_ms` 必须为正且不超过 30 天（`cell_text_task.retention`），未启用时不收紧既有 1..365 天范围。错误码稳定且不包含原值。

**D-TASK-2：`oly-server` 装配。** `configured_cell_dsn()` 的关联键列表纳入上述五个键，避免设置文本任务变量却缺 `OLY_CELL_DSN` 时被静默忽略；`configure_cell` 在打开存储前解析并应用 `text_task_*` 与 `max_output_bytes_limit`/`text_task_partition`，非法配置经 `app::startup::reject` 退出 2。装配成功后记录 `cell text task acceptance enabled provider=... model=... config_version=... partition=... max_output_bytes=...`（`partition=any` 表示不限制分区；不输出 DSN/密钥）。与 `oly-task-worker` 联合部署时，运维应把本 `OLY_TEXT_TASK_PARTITION` 与任务 worker 的 `OLY_CELL_PARTITION` 对齐；不设分区时服务端接受任意流的任务，但只有绑定对应分区的 task worker 会执行。

**验收记录（2026-12-24）：** 代码提交 `973993f`。全树构建收敛；`[unit][app][cell_text_task]` 3 个用例/102 条断言（缺省禁用、完整组与可选项、缺项/空值/非法名称/超长名称、输出上限与分区边界、30 天保留期、可选键无核心组拒绝）；gate 自扫 7 个用例/4343 条断言；真实 `oly-server --demo` 进程冒烟：仅设 `OLY_TEXT_TASK_PROVIDER` 无 `OLY_CELL_DSN` 启动退出 2 并报 `OLY_CELL_DSN is required when OLY_TEXT_TASK_PROVIDER is set`；带测试库 `OLY_CELL_DSN` 与完整 `OLY_TEXT_TASK_*`（`MAX_OUTPUT_BYTES=1024`、`PARTITION=7`）启动后 `/v1/health/live` 200、启动日志出现完整启用行且不输出签名密钥、`POST /v1/cell/streams/{stream}/model-tasks` 对不匹配分区返回 `cell.text_task_partition_mismatch` 而非 `cell.text_task_unconfigured`；完整 Release CTest **18/18**（187.65 s，`oly.pg` 124.93 s）。无 schema/迁移与脚本门禁变化，未重跑逻辑恢复（沿用迁移 34 证据）；生产入口模式、宿主持久 handoff 消费、统一编排/进程监督与双角色部署冒烟仍待后续。

### 8.1.27 生产启动模式与显式安全引导（2026-12-24）

**背景与边界。** 此前 `oly-server` 默认拒绝启动，仅 `--demo`/`OLY_DEMO=1` 可运行并安装固定身份、`dev-root`、示例世界与可选 FakeProvider，生产入口一直缺失。本切片让生产模式成为默认入口：不安装示例世界、固定身份或开发令牌，强制显式引导输入并复用现有身份分片、鉴权、健康与指标面；不新增 schema/HTTP 路由，不改变 demo 行为语义。

**D-PROD-1：模式选择。** `parse_options` 默认生产；`--demo`/`OLY_DEMO=1` 选 demo，`--production`/`OLY_DEMO=0` 显式生产；重复选项或冲突组合（`--demo --production`、`--production` 与 `OLY_DEMO=1`、`--demo` 与 `OLY_DEMO=0`）拒绝。

**D-PROD-2：生产前置校验（日志线程、目录与 Server 创建之前）。** 必须 `OLY_CELL_DSN` 非空（PostgreSQL Cell 后端）、`OLY_CELL_BOOTSTRAP` 必须为 0（显式发放，不在生产自动造 owner/issuer）、`OLY_LLM_HOST` 非空（真实 provider，禁用 FakeProvider）、`OLY_PLATFORM_OWNER` 为 26 字符非 nil ULID（`server_bootstrap.platform_owner_missing|invalid`）、`OLY_API_BOOTSTRAP_TOKEN_FILE` 可读且内容为 32..256 个可见 ASCII 字符（可带单个 LF/CRLF；`server_bootstrap.bootstrap_token_*`），错误不回显文件内容；任何失败退出 2 且不创建数据根目录。引导令牌配置为 `ServerConfig::bootstrap_token`，只可用于 `POST /v1/auth/tokens` 兑换初始平台 Owner 人类令牌，本身不是普通 Bearer；生产不设置 `dev-root`，不打印令牌。

**D-PROD-3：身份引导与重启。** `ServerConfig::bootstrap_platform_owner` 与 `platform_owner` 在 `Server::start` 完成身份恢复与共享日志激活后、身份冻结前校验：空身份状态时以人类 User 主体写入一条持久 `AddPrincipal` 身份变更（段模式与共享日志均生效）并发布快照；已有身份/会话状态但不含该 Owner 时以 `identity.platform_owner_missing` fail closed，不把历史状态交给新 Owner；Owner 已存在须为人类主体（`identity.platform_owner_invalid`）。重复启动复用已持久 Owner。

**D-PROD-4：demo 显式 opt-in。** demo 分支保留固定 root/persona、示例世界、`world.txt`、`dev-root`、FakeProvider（无 `OLY_LLM_HOST` 时）与原登录/就绪/指标行为；生产不创建任何 legacy 会话或示例身份，仍装配真实 provider、网关域、计算池、Cell 后端、可选 worker 与健康/指标面。启动日志记录 `mode=production`/`platform_owner=...` 与 `auth=bootstrap-token`（不输出令牌），不打印 `DEMO mode`。

**验收记录（2026-12-24）：** 代码提交 `854bea3`。全树构建收敛；`[unit][startup]` 7 个用例/90 条断言（默认生产、显式 `--production`、冲突/重复/非法选择器）；`[unit][app][server_bootstrap]` 2 个用例/48 条断言（Owner ULID 缺失/非法/有效、令牌长度边界/可见 ASCII/单个 LF/CRLF、文件缺失/不可读）；`[golden][api][lifecycle][bootstrap]` 1 个用例/19 条断言（fresh 引导 Owner、bootstrap token 只能兑换、兑换 token 访问健康/就绪、`dev-root` 401、共享日志激活后引导与重启、既有身份缺 Owner fail closed）；`[golden][api][lifecycle]` 4 个用例/178 条断言；gate 自扫 7 个用例/4358 条断言；真实 `oly-server` 进程冒烟：生产缺 `OLY_CELL_DSN`/`OLY_CELL_BOOTSTRAP=1`/缺 `OLY_LLM_HOST`/缺令牌文件均退出 2 且不创建数据根；完整生产配置默认启动后 `POST /v1/auth/tokens` 兑换 Owner token、live/ready 200、`/v1/metrics` 200、bootstrap token 与 `dev-root` 均 401、无 `world.txt`、同存储重启复用持久 Owner、日志含 `mode=production` 且无令牌/`DEMO mode`；`--demo`/`OLY_DEMO=1` 仍启动并创建 `world.txt`、`dev-root` 可访问 live；完整 Release CTest **18/18**（197.59 s，`oly.pg` 134.61 s）。无 schema/迁移（保持 34）与脚本门禁变化，未重跑逻辑恢复（沿用迁移 34 证据）；尚未覆盖：正式双角色部署与连接冒烟、统一编排/进程监督、宿主持久 handoff 消费、外部 metrics/trace/告警路由、凭据过期/撤销持久化与外部身份映射。

### 8.1.28 API 凭据持久化、过期与撤销（2026-12-24）

**背景与边界。** 此前 `api::Auth` 是进程内明文 token 表：`POST /v1/auth/tokens` 签发的凭据重启即失效，无 TTL、无撤销、无运维读面，生产只能反复依赖静态 bootstrap token。本切片把凭据表改为 SHA-256 摘要索引并增加可选文件快照、绝对 TTL、Owner 列表/撤销、自撤销与生命周期指标；不新增 schema/迁移（保持 34），不改变 `dev-root`、bootstrap 令牌兑换与访客令牌语义。

**D-AUTH-1：摘要索引与生命周期模型。** `Auth` 以 `SHA-256(token)`（32 字节 `ContentId`）为键，内存与磁盘均不保存 Bearer 明文；`Credential` 增加 `created_at_ms`、可选 `expires_at_ms`/`revoked_at_ms` 与 `revoked()/expired(now)/active(now)`；`records()/replace_records()` 提供完整快照读/原子替换，`stats(now)` 返回 total/active/expired/revoked（撤销优先于过期）。既有 `register_token`/`register_service_token` 兼容为无到期、未撤销记录。`ServerConfig` 增加 `credentials_file`、`api_token_ttl_ms`（Server 默认 0；`server_main` 默认 24 小时、允许 0..30 天）、`api_credential_capacity`（默认 4096，上限 65536）与可注入 `wall_clock_ms`；`Server::api_epoch_ms()` 为凭据墙钟，`credential_stats()` 供指标读取。

**D-AUTH-2：持久快照。** `api::load_credential_file`/`save_credential_file`（`src/api/src/credential_store.cpp`）读写 `{"version":1,"credentials":[{digest,principal,kind,scopes,created_at_ms,expires_at_ms,revoked_at_ms}]}`：摘要 64 位 hex 唯一、kind/scopes/时间戳/非 nil principal 严格校验，16 MiB 与 65536 条上限；损坏/不可读/超限 fail closed（`api.credentials_corrupt|unreadable|too_large`）。保存按摘要升序确定性输出，写临时文件→`_commit`/`fsync`→`MoveFileExW(REPLACE_EXISTING)`/POSIX rename 原子替换并清理临时文件（`api.credentials_write_failed`，失败不破坏旧文件）。`Server::create` 在 `credentials_file` 非空时加载；缺失则预写空快照（启动即发现不可写路径）；每次签发/撤销在 `credential_mu_` 下先持久提交再替换内存表，失败返回 500 `auth.credential_persist_failed` 且内存不变；达到容量先清理过期/撤销记录，活跃记录永不驱逐，仍满返回 429 `auth.credential_capacity`。`server_main` 在两种模式都把快照固定为 `<root>/credentials.v1.json` 并记录配置行。

**D-AUTH-3：HTTP 生命周期。** `POST /v1/auth/tokens` 与 `/v1/auth/service-tokens` 接受可选 `ttl_ms`（0..30 天，0 表示不过期；缺省用配置 TTL；非整数/负数/越界返回 400 `validation_failed`），响应保留 `token` 并增加 `digest/kind/scopes/created_at_ms/expires_at_ms/revoked_at_ms/state`；`POST /v1/auth/revoke` 以当前 Bearer 自撤销（含低权限服务令牌）；`GET /v1/auth/tokens`（Owner 人类令牌）按摘要列元数据、永不回显明文；`POST /v1/auth/tokens/{digest}/revoke`（Owner 人类令牌）按摘要幂等撤销（`already_revoked`，坏摘要 400，未知 404 `auth.token_not_found`）。所有鉴权入口（HTTP 路由、WS 订阅、限流/审计前置判读）只接受 `active(now)` 凭据，过期/撤销统一返回 401；新增观测 gauge `oly_api_credentials`/`_active`/`_expired`/`_revoked`。

**验收记录（2026-12-24）：** 代码提交 `c253ef0`。全树构建收敛；`[api][auth][credentials]` 3 个用例/88 条断言（摘要确定性、原子替换、损坏/重复拒绝、上限与父路径失败保护）；`[api][auth]` 9 个用例/257 条断言（摘要索引、生命周期统计与替换）；`[golden][api][lifecycle][auth]` 1 个用例/97 条断言（TTL 过期、列表脱敏、Owner 撤销与幂等、自撤销、非 Owner 403、重启存活、损坏快照 fail closed、容量清理与 429）；`[golden][api][lifecycle]` 5 个用例/275 条断言；gate 自扫 7 个用例/4388 条断言（登记凭据快照低频持久写）；真实 `oly-server --demo` 重启冒烟：签发 token 落盘仅含摘要不含明文、重启后 `/v1/me` 仍 200 且列表可见、指标含 `oly_api_credentials`；完整 Release CTest **18/18**（200.54 s，`oly.pg` 137.73 s）。无 schema/迁移（保持 34）与脚本门禁变化，未重跑逻辑恢复（沿用迁移 34 证据）；外部身份映射（OIDC/IdP 登录与主体绑定）仍待后续。

### 8.1.29 外部身份映射与断言兑换（2026-12-24）

**背景与边界。** 此前只有 Owner/引导令牌签发本服务令牌，没有外部 IdP 登录与主体绑定面；人类主体也只能由平台 Owner 引导产生。本切片新增外部身份映射目录、持久快照、受信任 issuer 的 HS256 紧凑 JWS 断言校验、一次性 `jti` 防重放、匿名断言兑换路由与 Owner 管理路由，并提供自动发放人类主体的路径；不新增 schema/迁移（保持 34），不改动既有 Bearer 凭据/dev-root/引导令牌语义。实现采用对称密钥断言（HS256）与静态受信任 issuer 配置：OIDC discovery/JWKS 自动抓取、非对称 RS256/ES256 与授权码交换由前置 IdP 适配层负责产出断言，不在本切片伪装完成。

**D-EXTID-1：密码与编码原语。** `oly::hmac_sha256`（`hash.hpp`，RFC 2104，密钥 >64 字节先 SHA-256，常量时间比较由调用方完成）与无填充 base64url `to_base64url`/`from_base64url`（`bytes.hpp`，严格解码：拒绝填充 `=`、非字母表字符、长度 mod 4 == 1 与非零尾随位；同一字节串只有一种规范文本）。

**D-EXTID-2：绑定目录与持久快照。** `api::ExternalIdentityDirectory`（`src/api/src/external_identity.cpp`）：`ExternalIdentity{issuer,subject,principal,bound_at_ms}`；issuer 1..256 可见 ASCII、subject 1..255 可见 ASCII、principal 非 nil；`(issuer, subject)` 至多绑定一个主体，同一映射对同一主体幂等（保留首次 `bound_at_ms`），改绑另一主体返回 `external_identity.conflict`；一个主体可绑定多个 issuer；容量 65536；读侧原子 `shared_ptr` 快照无锁，写侧 COW + CAS 发布。`load_external_identity_file`/`save_external_identity_file` 读写版本 1 JSON `{version, identities:[{issuer,subject,principal,bound_at_ms}]}`，按 `(issuer,subject)` 升序确定性输出，严格校验字段/字符/主体系/唯一性，16 MiB 与 65536 条上限，损坏/不可读/超限 fail closed（`external_identity.corrupt|unreadable|too_large|write_failed`）；保存采用临时文件→`_commit`/`fsync`→`MoveFileExW(REPLACE_EXISTING)`/POSIX rename 原子替换并清理临时文件。`ServerConfig` 增加 `external_identities_file`，`Server::create` 加载快照、缺失时预写空快照（启动即发现不可写路径），失败不启动。

**D-EXTID-3：受信任 issuer 与断言校验。** `ExternalIssuer{issuer, audience, secret}`：issuer/audience 1..256 可见 ASCII，secret 32..64 字节，最多 32 个且 issuer 唯一（`external_issuer.*` 错误，不回显密钥）。`load_external_issuer_file` 读取版本 1 `{version, issuers:[{issuer,audience,secret_hex}]}`（字段集合必须精确，`secret_hex` 64..128 位 hex）；`server_main` 在任何日志线程、目录或 Server 之前解析 `OLY_AUTH_EXTERNAL_ISSUERS_FILE`，非法退出 2 且不创建数据根。`verify_external_assertion` 校验紧凑 JWS（≤8192 字节、恰好三段、各段有界、严格 base64url）：header 必须 `alg=HS256`、可选 `typ`（大小写不敏感 `JWT`）、出现 `crit` 拒绝；按 `iss` 查找受信任 issuer 后以 HMAC-SHA256 常量时间校验签名；claims 要求 `sub` 合法、`aud` 为字符串或字符串数组且包含配置 audience、`exp` 必填整数且 `now < exp` 同时距当前不超过 24 小时、可选 `nbf`（5 秒宽容）与 `iat`（不得超前 60 秒且 `exp > iat`、生命周期 ≤24 小时）、`jti` 为 1..128 可见 ASCII。失败码稳定：`external_assertion.malformed|issuer_unknown|signature_invalid|expired|not_yet_valid|audience_mismatch|claims_invalid`。`ExternalReplayCache` 按 `(issuer, jti)` 记录至 `exp`，先清理已过期项，容量满（65536）拒绝新断言而不驱逐未过期记录（`external_assertion.replay|replay_capacity`）；缓存为进程内，重启窗口由断言短 TTL 约束。

**D-EXTID-4：HTTP 路由与装配。** 匿名 `POST /v1/auth/external/exchange` 接收 `{assertion, ttl_ms?}`：未配置受信任 issuer 返回 503 `auth.external_unconfigured`；校验失败 401；未绑定 403 `auth.external_identity_unmapped`；绑定主体尚未物化 409 `auth.external_identity_pending`；非人类主体 403 `auth.external_identity_invalid`；重放 401 `external_assertion.replay`、重放表满 429；成功后经与 `/v1/auth/tokens` 相同的持久提交/容量/默认 TTL 路径签发普通用户令牌，响应含 `token`、凭据生命周期字段、`issuer`、`subject`。Owner 人类令牌管理面：`POST /v1/auth/external/identities`（`principal_id` 省略时自动发放人类 User 主体，主体属主为操作者；经身份分片异步物化，返回 202 `state=provisioning` 与 `principal_created=true`，物化前兑换返回 409 pending；显式指定须为已存在 User，返回 200 `state=bound`；重复同请求 200 幂等；冲突 409）、`GET /v1/auth/external/identities`（排序列表与计数）、`POST /v1/auth/external/identities/revoke`（解除绑定，未知 404；既有令牌仍按原 TTL/撤销生效，运维应同时撤销其摘要）。`server_main` 两模式固定 `<root>/external_identities.v1.json`，记录绑定文件/受信任 issuer 数/兑换启用状态但不输出密钥。新增指标 `oly_api_external_identities`（绑定数）、`oly_auth_external_exchange_succeeded_total` 与 `_rejected_total`；gate 登记新文件的重放台账短锁与快照低频 `fsync`/`_commit`。

**验收记录（2026-12-24）：** 代码提交 `608d851`。全树构建收敛；`[api][external_identity]` 5 个用例/188 条断言（目录幂等/冲突/撤销/字符校验/容量、快照确定性/损坏/重复拒绝、issuer 配置严格解析与不回显密钥、JWT 签名/算法/type/crit/aud/时间/claim 边界、重放缓存清理与容量）；`[core][hash]` 7 个用例/874 条断言（含 RFC 4231 HMAC-SHA256 向量与 base64url 规范解码）；`[golden][api][lifecycle][external_identity]` 1 个用例/91 条断言（Owner 门禁/服务令牌拒绝、显式与自动发放绑定、冲突/校验码、未映射/坏签名/受众/过期/重放拒绝、TTL 覆盖、默认 TTL 与到期、重启后绑定与已恢复主体及令牌继续可用、撤销、未配置 503、损坏快照 fail closed、非法 issuer 配置拒绝）；`[golden][api][lifecycle]` 6 个用例/366 条断言（含既有配置/健康/引导/指标/凭据面）；gate 自扫 7 个用例/4418 条断言；真实 `oly-server --demo` 进程冒烟：非法 issuer 文件退出 2 且不建数据根，绑定→兑换→`/v1/me`→jti 重放拒绝→指标计数，重启后持久令牌与新 jti 兑换成功、绑定仍可列且落盘快照不含密钥；完整 Release CTest **18/18**（195.60 s，`oly.pg` 132.88 s）。无 schema/迁移（保持 34）与脚本门禁变化，未重跑逻辑恢复（沿用迁移 34 证据）；尚未覆盖：OIDC discovery/JWKS、RS256/ES256、多实例共享重放表、外部身份按 issuer 分页/审计导出与正式双角色部署/统一编排仍待后续。

### 8.1.30 正式双角色部署与连接冒烟（2026-12-24）

**背景与边界。** 运行角色脚本此前只验证权限矩阵，从未让 `oly-server`/`oly-task-worker` 真正以受限运行角色连接 PostgreSQL 并跑通写路径；管理员 DSN 的测试掩盖了行锁需要 `UPDATE` 权限的问题。本切片新增迁移 0035 与真实双进程部署冒烟脚本，使“管理角色迁移/发放 → 运行角色发组 + 独立 LOGIN 成员 → 两个生产进程 + 回环模型 provider → 文本任务闭环与重启”成为可重复验收路径；不新增表，不改变业务协议、写路径语义与 N2–N5 边界。

**D-DEPLOY-1：行锁能力与最小权限。** PostgreSQL 对 `FOR SHARE`/`FOR UPDATE` 行锁子句要求表级（至少一列）`UPDATE` 权限；`kPartitionLockSql` 与 `lock_commit_scope`/`check_receipt_issue_window`/候选与后继守卫触发器函数都需要对 `partitions` 或 `identity_issuers` 取共享行锁。`0035_partition_share_lock` 不放开管理表 DML：新增 `SECURITY DEFINER`、`SET search_path = pg_catalog`、`REVOKE ALL FROM PUBLIC` 的 `oly_cell.partition_share_lock(integer) RETURNS TABLE(cell_id, owner_epoch, phase)` 执行同一 `FOR SHARE` 并返回既有三列；`kPartitionLockSql` 改调该函数，事务级行锁与管理员 `FOR UPDATE` 换主/封存仍互斥。同一迁移仅以 `ALTER FUNCTION ... SECURITY DEFINER SET search_path = pg_catalog, oly_cell` 调整 5 个既有固定函数属性，函数体、NOWAIT 锁序与抛错语义不变；`partitions`/`identity_issuers` 仍保持无 INSERT/UPDATE/DELETE 授权，运行角色集成测试继续证明 `UPDATE` 被拒并在允许清单验证函数可执行。

**D-DEPLOY-2：双角色部署冒烟。** `scripts/test_two_role_deployment.py`（可选环境 `OLY_DEPLOY_SMOKE_DSN`、`OLY_DEPLOY_SMOKE_PG_BIN`、`OLY_DEPLOY_SMOKE_BIN_DIR`）：辅助单测覆盖项目 v1 ULID 文本位序与 `partition_v1` FNV-1a 向量；进程测试在全新 UUID 库以管理角色迁移 1..35、`oly-provision` 发放分区/签发者、运行角色脚本创建组角色并另建两个仅继承该组的 LOGIN，启动回环 OpenAI 兼容桩与生产模式 `oly-server`/`oly-task-worker`，验证 live/ready（健康端点按既有契约使用 Owner+admin 凭据）、bootstrap 兑换、`/v1/metrics`、建流、文本任务受理→执行→`committed` receipt（`model-text-ok`）→`model.text.completed` 事实、上游恰一次请求；随后同根同 DSN 重启验证旧令牌/引导兑换/回执/历史持久；日志不含引导令牌或签名密钥，结束时清理临时库与角色。脚本门禁、逻辑恢复与发放 CLI 夹具期望同步到迁移 35。

**验收记录（2026-12-24）：** 代码提交 `b6ac348`。全树构建收敛；脚本单测 2/2 与真实进程冒烟通过（3 个用例，5.74 s）；`test_provision_postgres_runtime_role.py` 7/7（含真实 PG，10.36 s）；`test_provision_cli.py` 1/1 真实进程（7.39 s）；`test_verify_postgres_logical_backup.py` 9/9（18.40 s，含真实逻辑恢复演练：归档 487,868 字节、迁移 1–35 与 schema 摘要一致）；完整 Release CTest **18/18**（181.14 s，`oly.pg` 119.63 s）。无新增表；迁移 35 只有新函数与 5 处函数属性调整。尚未覆盖：OS 级进程监督/统一编排/服务发现、跨进程指标聚合与外部告警路由、管理/运行角色口令与 pg_hba 运维、TLS/备份、控制命令保留容量与宿主持久 handoff；OIDC discovery/JWKS 远程抓取与非对称断言当时仍待后续（非对称断言与静态 JWKS 热重载已由 §8.1.31 补齐，远程 discovery 仍未接线）。

### 8.1.31 非对称断言校验与 JWKS 热重载（2026-12-24）

**背景与边界。** §8.1.29 只支持 HS256 共享密钥，真实 OIDC IdP 普遍以 RS256/ES256 与轮换 JWKS 发布断言。本切片在既有受信任 issuer、绑定与兑换面上补齐 RS256/ES256 验签、JWKS 配置（内联或文件）、配置版本 2 与受信任 issuer 文件/引用 JWKS 文件的热重载；不新增出站网络依赖，安全边界仍是显式配置 + fail closed。远程 OIDC discovery/JWKS 自动抓取、授权码交换、多实例共享重放表与绑定快照并发写仍不在本切片内。

**D-EXTID-5：JWKS 公钥集与算法绑定。** `api::ExternalJwks` 为不可变解析结果（头文件仅前向声明），`parse_external_jwks` 解析 RFC 7517 子集：RSA 2048..4096 位（`kty=RSA`、`n`/`e`，指数为奇且 ≥3）映射 RS256；EC P-256（`kty=EC`、`crv=P-256`、`x`/`y` 各 32 字节并通过曲线点校验）映射 ES256；`use` 非 `sig`、`key_ops` 不含 `verify`、`alg` 非 RS256/ES256、非 RSA/EC 类型或其他曲线密钥被跳过；空集、重复 `kid`、畸形/弱 RSA、非法曲线点与未知 `kty` 拒绝（`external_jwks.corrupt|key_invalid|unsupported_key|empty|duplicate_kid`），JWKS 文档上限 256 KiB / 64 键，JWKS 文件上限 1 MiB（`external_jwks.unreadable|too_large`）。`ExternalIssuer` 增加 `jwks`（与 `secret` 恰好二选一，否则 `external_issuer.key_material_invalid`）与 `jwks_file` 来源记录；`validate_external_issuers` 校验二选一与密钥集非空。JWS 校验按 header `alg` 严格分派：共享密钥 issuer 只接受 HS256，JWKS issuer 只接受 RS256/ES256，算法与 issuer 能力不符返回 `external_assertion.algorithm_mismatch`（防止公钥当 HMAC 密钥等算法混淆）；header `kid` 存在时按 `alg` 与 `kid` 选键，缺失时尝试该算法全部公钥；无匹配返回 `external_assertion.key_unknown`；RS256 要求签名长度等于模长，ES256 要求 64 字节 P1363 并转 DER 交 OpenSSL 3 `EVP_DigestVerify` 验签，失败返回 `external_assertion.signature_invalid`。`Oly::api` 显式链接 `OpenSSL::Crypto`，不改变其他模块依赖方向。

**D-EXTID-6：配置版本 2 与热重载。** `load_external_issuer_file` 继续兼容版本 1（仅 HS256，字段集合精确）；版本 2 每个 issuer 在 `issuer`/`audience` 之外恰选 `secret_hex`、内联 `jwks` 或 `jwks_file`（相对配置文件目录解析）之一，字段集合仍须精确；非法结构 `external_issuer.file_corrupt`，JWKS 错误透传 `external_jwks.*`。`ExternalIssuerRing::open(path, min_reload_interval)` 启动时完整解析校验；`current()` 按间隔节流检查配置文件与当前引用的 `jwks_file` 大小/修改时间，变化后重新解析并原子替换不可变快照；新文件损坏或不可读时保留上一份可用快照并累计 `reload_failures`（请求不失败），成功替换累计 `reload_generation`；`reload()` 可显式立即重读。`ServerConfig` 增加 `external_issuer_ring`（优先于 `external_issuers`），`POST /v1/auth/external/exchange` 每次请求读取当前快照；`server_main` 将 `OLY_AUTH_EXTERNAL_ISSUERS_FILE` 装配为 1 秒检查间隔的 ring，非法配置仍在建数据根前退出 2。新增指标 `oly_auth_external_issuer_reloads_total` 与 `oly_auth_external_issuer_reload_failures_total`；`ExternalReplayCache` 语义不变。

**验收记录（2026-12-24）：** 代码提交 `a0fccaf`。全树构建收敛；`[api][external_identity]` 9 个用例/393 条断言（既有目录/快照/配置/HS256/重放 + JWKS 严格解析/过滤/弱键拒绝/重复 kid、RS256/ES256 正反向与 kid 选择、算法混淆拒绝、v2 三来源配置严格校验、ring 秘密轮换/JWKS 文件轮换/损坏保旧快照与失败计数）；`[golden][api][lifecycle][external_identity]` 2 个用例/112 条断言（新增 RS256 ring 兑换：未知 kid、HS256 对非对称 issuer 拒绝、运行中 JWKS 轮换免重启生效旧键失效、reload 指标）；`[golden][api][lifecycle]~[external_identity]` 5/275；gate 自扫 7/4418；真实 `oly-server --demo` 进程冒烟：非法 v2 配置退出 2 且不建数据根，合法 v2 配置启用兑换路由并对畸形断言返回 401 `external_assertion.malformed`；完整 Release CTest **18/18**（177.46 s，`oly.pg` 116.00 s）。无 schema/迁移（保持 35）与脚本门禁变化，未重跑逻辑恢复（沿用迁移 35 证据）；尚未覆盖：远程 OIDC discovery/JWKS 自动抓取与 TLS 出站、授权码交换、多实例共享重放表/绑定快照并发写、外部身份审计导出与按 issuer 分页。

### 8.1.32 统一进程监督入口 oly-supervisor（2026-12-25）

**背景与边界。** §8.1.30 后 `oly-server` 与 `oly-task-worker` 仍需分别启动与守护，运营面缺少一个把双进程作为一组来启停、重启与收尾的入口。本切片新增单节点进程监督入口 `oly-supervisor`：一条命令托管两个子进程，负责启动/停机排序、异常退出指数退避重启、崩溃循环保护、配置拒绝快速失败、每子进程优雅停机宽限与强制终止；不替代 systemd/Windows 服务封装、容器编排或服务发现，不代理业务流量，不新增 schema/迁移（保持 35）、DSN、HTTP 路由或业务指标；`oly-server`/`oly-task-worker` 业务协议不变（仅 Windows 增加 `SIGBREAK` 优雅停机信号适配），两个子进程继续继承父环境（同一节点同一信任域，暂不做按角色差异化环境注入）。本入口只做 OS 进程生命周期监督，不涉及冻结清单中的 handoff spool/fail-stop 任务编排外壳、任务派发或持久恢复协议扩展。

**D-SUP-1：纯策略状态机。** `app::supervisor::Supervisor`（header-only `src/app/include/oly/app/supervisor_policy.hpp`）不依赖 OS/线程/IO，只接收单调毫秒时钟、子进程退出事件与显式调用并返回待执行动作：角色 `worker`/`server`；启动序 worker→server，停机序 server→worker（先停新受理，再停任务执行车道）；一次 tick 至多发出一个 start 或 stop/kill，spawn 在途时阻止后续 start；子进程运行中异常退出（含未请求的退出码 0）按 `base * 2^(failures-1)` 退避并封顶 `max`，连续运行 ≥ `stable_after_ms` 后重置失败计数；连续失败达 `max_consecutive_failures` 视为崩溃循环，转入停机并最终以 1 退出；子进程退出码 2（配置拒绝，沿用两入口约定）不重启、停止另一子进程并以 2 退出（2 优先于运行期失败的 1）；启动失败（spawn 失败）按运行时失败以 1 退出；停机请求幂等且不重置已开始的宽限计时；每子进程优雅停止等待 `shutdown_grace_ms`，超时发出 kill 并最终以 1 退出；强杀后等待 `kill_confirm_ms`（5 s）确认窗口，仍未观察到退出则保守记为已退出并继续收束；停机期间非零退出或强杀均记失败；退避中的 pending 角色在停机时被跳过不重启；`next_deadline_ms` 暴露退避/宽限/强杀确认所需的唤醒时间。

**D-SUP-2：严格配置与入口。** `app::supervisor::parse_config`（header-only `supervisor_config.hpp`，沿用 `startup::parse_unsigned`/`reject` 风格，诊断只含键名与约束不回显值）：`OLY_SUPERVISOR_CHILD_DIR`（可选，缺省为 supervisor 可执行文件所在目录；子进程可执行文件名固定 `oly-server`/`oly-task-worker`，Windows 带 `.exe`）、`OLY_SUPERVISOR_BACKOFF_BASE_MS`（10..60000，默认 250）、`OLY_SUPERVISOR_BACKOFF_MAX_MS`（≥ base，10..600000，默认 30000）、`OLY_SUPERVISOR_STABLE_MS`（100..3600000，默认 10000）、`OLY_SUPERVISOR_GRACE_MS`（100..600000，默认 30000）、`OLY_SUPERVISOR_MAX_FAILURES`（1..64，默认 8）。`oly-supervisor [--demo|--production] [port [root]]` 复用 `startup::parse_options`（新增可选 `program` 名参数，默认仍为 `oly-server`，既有错误文本不变），并始终以显式 `--demo`/`--production` + port + root 启动 `oly-server`、以无参数启动 `oly-task-worker`；启动前校验两个可执行文件均为常规文件，任一缺失以 2 退出且不创建子进程；`--help` 打印用法与环境说明。`oly-server` 与 `oly-task-worker` 在 Windows 注册 `SIGBREAK`（控制台 CTRL_BREAK）到既有停机标志，Linux 仍由 SIGTERM 优雅停机。

**D-SUP-3：OS 生命周期实现。** Windows：入口创建 `Job Object` 并设 `JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE`（supervisor 正常或异常退出时由 OS 回收子进程）；以 `CREATE_NEW_PROCESS_GROUP | CREATE_SUSPENDED` 调 `CreateProcessW`（类 C 命令行参数经标准 Windows 引号转义，环境块继承父进程），入 Job 后 `ResumeThread`；`SetConsoleCtrlHandler` 捕获 Ctrl-C/Break/Close/Logoff/Shutdown 并置事件唤醒单线程等待；优雅停止用 `GenerateConsoleCtrlEvent(CTRL_BREAK_EVENT, child_pid)` 定向子进程组，若因无共享控制台无法送达则回退 `TerminateProcess` 并记失败；宽限到期强杀 `TerminateProcess`。POSIX：`fork` + `setpgid` + `execv`，Linux 子进程 `PR_SET_PDEATHSIG(SIGTERM)`；`sigaction` 自管道唤醒 `poll`，`SIGTERM` 优雅停止、`SIGKILL` 强杀、`waitpid(WNOHANG)` 收集退出。入口为单线程事件循环（不自建线程、不以 sleep 轮询），所有生命周期事件以 `[supervisor]` 前缀写 stderr（`std::cerr` 行缓冲及时可见），不输出环境变量、DSN、令牌或密钥。

**验收记录（2026-12-25）：** 代码提交 `bd309e3`。全树构建收敛；`[unit][app][supervisor]` 10 个用例/236 条断言（配置默认/边界/关系/错误不回显值、启动序与单飞、退避指数与封顶、稳定运行重置、崩溃循环上限与强杀、退避期停机跳过待重启角色、配置拒绝退出码 2 保留且不重启、停机序 server→worker、幂等停止不重置宽限、宽限强杀/5 s 确认/非零退出失败、spawn 失败、迟到 spawn 确认、参数解析使用自身 program 名）；gate 自扫 7 个用例/4463 条断言；`scripts/test_two_role_deployment.py` 3 个用例/7.52 s（在既有真实双角色部署冒烟上新增：`oly-supervisor` 以共享运行角色 DSN 同时托管两进程，硬杀 worker 后自动重启且新文本任务再次 `committed`（上游请求计数 2），Ctrl-Break/POSIX SIGTERM 触发有序停机 server→worker、子进程 0 退出且 supervisor 0 退出，缺配置使 supervisor 退出 2 且仅尝试一次不重启、不创建数据根，缺子进程可执行文件退出 2）；完整 Release CTest **18/18**（203.37 s，`oly.pg` 136.77 s）。无 schema/迁移（保持 35）与脚本门禁变化，未重跑逻辑恢复（沿用迁移 35 证据）；尚未覆盖：systemd/Windows 服务封装、多节点编排与容器滚动升级、服务发现、跨进程指标聚合与外部告警/追踪导出、按角色差异化环境注入、远程 OIDC discovery/授权码交换、宿主持久 handoff 消费。

### 8.1.33 远程 OIDC discovery 与 JWKS 自动刷新（2026-12-25）

**背景与边界。** §8.1.31 的非对称断言只支持本地内联或文件 JWKS，真实 IdP 仍需运维手工导出公钥并落盘。本切片新增有界出站 HTTP(S) GET 客户端 `Oly::net` 与配置版本 3 的 `oidc_discovery_url`：`ExternalIssuerRing` 启动时抓取 discovery 文档与 `jwks_uri` 解析公钥集，运行期由固定单后台线程周期刷新；验签失败（`key_unknown`/`signature_invalid`）可提示尽快刷新并在重试间隔内节流。不改变既有 HS256/本地 JWKS 语义、映射快照、重放表或业务路由，不新增 schema/迁移（保持 35）、DSN；不实现授权码交换、出站代理、mTLS 或自定义 HTTP 方法；仅支持 discovery 文档声明的 RS256/ES256 公钥集（保留既有 `kid` 选择与算法绑定语义）。

**D-NET-1：有界出站 HTTP(S) GET。** 新模块 `src/net`（`Oly::net`，`oly/net/outbound_http.hpp`）提供同步阻塞 `outbound_http_get` 与 `parse_outbound_url`，只允许在装配期或专用后台线程调用。URL 严格解析（≤2048 字符、拒绝 userinfo/空白/控制字符/反斜杠/非法端口，片段丢弃，主机规范小写；`http://` 仅允许 `localhost`/`127.0.0.0/8`/`::1`，其余必须 `https://`）。每个跳有总超时（默认 5 s，覆盖解析/连接/TLS/写/读）、16 KiB 头部上限、可配响应体上限（默认 256 KiB）；TLS 复用 `Oly::rpc::make_client_tls`（系统信任库或显式 CA 文件、SNI 与主机名/证书链校验，不提供跳过校验开关）；最多跟随 2 个重定向，仅允许同源或升级到 https，拒绝 https→http 降级与非回环明文目标；非 2xx 状态原样返回。错误码 `net.http.url_invalid|plaintext_forbidden|dns_failed|connect_failed|tls_failed|timeout|write_failed|read_failed|header_too_large|response_too_large|malformed_response|redirect_invalid|redirect_limit|options_invalid|internal_error`，消息不回显 URL 查询、响应体或密钥。

**D-OIDC-1：discovery 文档校验。** `api::parse_oidc_discovery`（`oly/api/oidc_discovery.hpp`）解析 OIDC Discovery 1.0 的最小子集：文档为 JSON 对象且 ≤64 KiB；`issuer` 必须与配置 issuer 字符串完全一致（不一致 `external_oidc.issuer_mismatch`，防止 issuer mix-up）；`jwks_uri` 必须通过 `net::parse_outbound_url`（非 https 且非回环 → `external_oidc.jwks_uri_invalid`）；可选 `id_token_signing_alg_values_supported` 若存在必须为字符串数组且包含 `RS256` 或 `ES256`（否则 `external_oidc.unsupported_alg`）；其他发现字段忽略。`fetch_oidc_jwks` 依次 GET discovery（响应体 ≤64 KiB）与 `jwks_uri`（≤256 KiB），非 200 返回 `external_oidc.discovery_http_status`/`jwks_http_status`，JWKS 解析沿用 `parse_external_jwks`。

**D-OIDC-2：配置版本 3 与 Ring 刷新。** `load_external_issuer_file` 兼容版本 1/2 并新增版本 3：每项在 `issuer`/`audience` 外恰选 `secret_hex`、`jwks`、`jwks_file` 或 `oidc_discovery_url`（仅版本 3 允许第四种；非法 URL/非回环明文返回 `external_issuer.oidc_discovery_url_invalid`，结构错误 `external_issuer.file_corrupt`）。加载只解析不联网，`ExternalIssuer` 增加 `oidc_discovery_url`；公开 `validate_external_issuers` 仍要求运行期具备 secret 或 JWKS（未解析 discovery 条目 `external_issuer.key_material_invalid`）。`ExternalIssuerRing::open(path, ExternalIssuerRingOptions)` 在启动时同步解析所有 OIDC 条目（失败即 open 失败且不启动线程，`server_main` 退出 2 不建数据根）；`oidc_refresh_interval`（默认 5 min）、`oidc_retry_interval`（默认 5 s）、`oidc_http_timeout`（默认 3 s）与可选 `oidc_ca_file` 严格校验（`external_issuer.options_invalid`）。每个 ring 固定单后台线程（无 OIDC 时闲置等待）：每次刷新成功整体重建不可变快照并累计 `reload_generation` 与 `oidc_refresh_successes`；抓取/解析失败保留上一份可用公钥集并累计 `oidc_refresh_failures`，按 retry 间隔重试；配置重载时相同 `discovery_url` 复用缓存公钥，新/变更的 OIDC issuer 在抓取成功前不进入快照（fail closed）；`reload()` 同步刷新全部条目，失败保留旧快照；`request_refresh()` 非阻塞唤醒并按 `oidc_retry_interval` 节流；析构/停机置停止标志并 join 后台线程（最多等待在途的单次抓取）。`POST /v1/auth/external/exchange` 验签返回 `key_unknown` 或 `signature_invalid` 时调用 `request_refresh()`（静态密钥 ring 无操作），使密钥轮换可在下一次请求前恢复。`server_main` 读取 `OLY_AUTH_EXTERNAL_OIDC_REFRESH_MS`（1000..86400000）、`OLY_AUTH_EXTERNAL_OIDC_RETRY_MS`（100..3600000）、`OLY_AUTH_EXTERNAL_OIDC_CA_FILE`（常规文件 1 B..4 MiB）；任一 OIDC 环境项存在但缺少 `OLY_AUTH_EXTERNAL_ISSUERS_FILE` 时拒绝启动。新增指标 `oly_auth_external_oidc_refreshes_total` 与 `oly_auth_external_oidc_refresh_failures_total`；测试桩 `tests/support/http_test_server.hpp` 提供仅测试用的回环 HTTP/TLS 服务器，gate 为 `external_identity.cpp` 登记 OIDC 刷新固定线程/条件变量/唯一锁。

**验收记录（2026-12-25）：** 代码提交 `e5ef7ed`。全树构建收敛；`[net][http]` 5 个用例/108 条断言（URL 严格解析与回环明文策略、GET 状态/正文/非 2xx、头部与响应体上限、相对/绝对/循环重定向与明文目标拒绝、HTTPS CA 校验与降级拒绝、总超时）；`[api][external_identity]~[golden]` 10 个用例/378 条断言（discovery 严格校验、版本 3 配置严格性、环启动抓取/按需刷新/失败保留/显式 reload/issuer 不匹配拒绝与既有 HS256+JWKS 用例）；`[golden][api][lifecycle][external_identity]` 3 个用例/133 条断言（新增远程 OIDC ring 兑换：轮换后首个请求 401 并触发刷新、下一次请求 200、旧键失效、刷新/失败指标）；`[golden][api][lifecycle]~[external_identity]` 5/275；gate 7/4523；真实 `oly-server --demo` 进程冒烟：OIDC 环境项缺 issuer 文件退出 2、坏 CA 文件退出 2、不可达 discovery 退出 2 且不建数据根，合法版本 3 配置启动并抓取后兑换路由对畸形断言返回 401 `external_assertion.malformed`；完整 Release CTest **18/18**（208.29 s，`oly.pg` 138.10 s）。无 schema/迁移（保持 35）与脚本门禁变化，未重跑逻辑恢复（沿用迁移 35 证据）；尚未覆盖：授权码交换、出站代理/mTLS/自定义 CA 轮换管线、多实例共享重放表与绑定并发写、外部告警/追踪导出。

### 8.1.34 F5++++++ 导演自治执行闭环：检查点、运行时消费与显式失败恢复（2026-12-25）

**背景与边界。** F5+（状态/注入/召回）、F5++（turn 意图账本）、F5+++（消费游标与按注入召回）与 F5++++（注入转记忆）此前只把意图和证据落账，没有任何运行时把 turn 真正消费成一次模型执行并回写时间线与游标；F5++ 明确留下的“运行时执行器真正消费 turn 驱动模型”由此收口。本切片新增持久自治检查点 `director_autonomy_runs`、纯领域契约与有界运行时执行器 `app::AutonomyWorker`，在 `oly-server` 内按显式配置装配（单后台线程），复用既有 `CellService::submit_text_task`/`lookup_text_task_receipt` 文本任务车道（模型调用仍由 `oly-task-worker`/`TaskStorageWorker` 执行并提交 `model.text.completed` 事实）、`tick_director`/`ack_director_cursor` 与 `advance_timeline` 权威，不绕过任何权限、epoch、分区、配额、回执保留或封存规则。worker 本身不内联调用模型 HTTP、不隐式创建 Cell 流、不删除/改写任何账本事实，不实现工具调用循环、多 worker 租约抢占或跨 Cell 调度；不改变 N2–N5 未完成状态。

**D-AUTO-1：流绑定与权限契约。** 一个 F5 时间线会话 `(tenant, world, session)` 被本执行器消费时，绑定到 `StreamKey{tenant, StreamId::from_bytes(session.bytes())}`（即 `StreamId` 16 字节等于会话 ID 16 字节）的既有 Cell 流；绑定不由 worker 自动建流。每轮扫描先经 `list_timeline_nodes`（`state=active`、排除 sealed）按旋转 keyset 游标（`after_session`）有界访问 active 会话（`sessions_per_tick` 1..64），只对导演状态为 `running` 的会话工作；任一 `paused_autonomy`/`paused_full` 立即既不 tick 也不执行已授予但未消费的 turn，恢复 `running` 后从原游标与检查点继续。执行 actor 在流上须持读权限（`lookup_text_task_receipt` 与可选历史上下文读）与写权限（`submit_text_task`），在目标世界上须持 `perm_director`（tick/ack/save 检查点）与 `perm_read_world`（时间线/导演读）；actor 是流 ACL 与角色权限的真实主体，不设绕过通道。属于本执行器扫描范围但流不存在、流生命周期非 active、actor 无流 ACL 或流分区与 `text_task_partition` 不一致的会话按**会话不适用跳过**（`skipped` 计数），不写任务、不 ack 游标、不使服务端进入 not-ready——单个纯谱系分支或跨分区会话不会拖垮整个进程的就绪面；世界/存储级扫描失败才置 `scan_failed` 并使 readiness 组件 `autonomy_worker` 失败。

**D-AUTO-2：乐观 CAS 检查点与幂等命令身份。** `director_autonomy_runs` 每 `(tenant, world, session)` 至多一行，外键引用 `lineage_sessions ON DELETE RESTRICT`；revision 0 的无行规范默认读（idle、`none`、`step_attempts=0`、无时间戳）绝不物化行，首次写入为 revision 1。写只经 `save_autonomy_run(expected_revision, next)` 乐观 CAS：`expected_revision=0` 仅允许 INSERT，非零仅更新 `revision` 等于期望值且递增 1 的行，身份列/`created_at_ms` 不可变、`updated_at_ms` 不回退（保留旧值若大于 DB now），冲突返回 `director.autonomy_conflict`，COMMIT 不确定返回 `director.commit_unknown`（worker 计 unknown 并下轮重读收敛，绝不把不确定提交当失败）。`step_state` 三态：`none`（尚无预留命令，`step_attempts` 记录当前步已消耗的模型失败次数，范围 0..8）、`submitted`（已持久化非 nil `step_command`、无错误码，必须先观察/重放同命令任务）、`failed`（达到尝试预算上限后的驻留态，保留 `step_command`、`step_attempts>0` 与 ≤64 字符可打印 ASCII 机器错误码）。保存前 store 校验 `next.ledger_scope` 与请求作用域一致（CellService 入口也以命令 scope/session 归一化嵌入字段），并锁序世界 `FOR SHARE`（mutation）→ `perm_director` → 会话 `FOR UPDATE`（串行化封存）→ 运行行 `FOR UPDATE`。SQL 守卫与 CHECK 拒绝 `failed` 无命令/零尝试/空错误、非 `idle` 缺活动 turn、`active_step >= active_turn_turns` 及一切 DELETE/TRUNCATE；表上只允许 SELECT/INSERT/UPDATE（运行角色无 DELETE/TRUNCATE）。读检查点要求 `perm_read_world`、写要求 `perm_director`，封存会话拒新写但可读，冻结/归档世界拒写可读。

`tick`/`ack`/`advance` 使用域分离确定性命令 ID：前 6 字节为显式时间戳（ULID 时间前缀），后 10 字节为 SHA-256（域字符串 + tenant/world/session + 显式参数 u64 大端）前 10 字节；时间戳越出 ULID 48 位返回 nil 并在 worker 侧计失败不提交。`tick` 命令由 `(expected_turn_seq=最新 turn seq+1, 上一 turn 或会话创建时间戳)` 决定——重复 sweep、并发执行器或响应丢失重试映射到同一命令，由既有 `director_turn_commands` 回执精确重放同一 turn（`replayed=true` 不新增 turn）；游标 `ack` 命令由 `(turn_seq, injection_target, turn_created_at_ms)` 决定，且发送时**总是同时具名** `turn_seq` 与 `injection_seq=injection_target`（`max(cursor.injection_seq, turn.injection_watermark)`），使同一确定性命令 ID 永远对应同一规范 ack 摘要，绝不因重试间 `cursor` 变化产生 `director.identity_conflict`。步骤的模型任务命令身份在首次提交前**先经 CAS 持久化**到 `step_command` 再 `submit_text_task`：崩溃/重启/另一执行器接手时先调新增的 `lookup_text_task_receipt`（按 `step_command` 前 6 字节时间戳与同一签名密钥重推确定性 `CommandIdentity`，再查 Cell `lookup` 读权限下的真实回执）观察同一任务：committed→读 `result_version->head` 推进时间线并前进步骤/ack；accepted/running→计 `steps_waiting` 下轮再看；absent→用持久 prompt 规则与同一 `step_command` 提交（重放安全）；expired（旧受理窗关闭且无回执）→CAS 轮换新 `step_command`；`UnknownCommit`→保留 `step_command` 计 unknown 下轮重读，不铸第二个命令。若并发窗口导致 `submit_text_task` 返回 `cell.identity_conflict`（同命令已有不同摘要回执），保留原命令下轮 `lookup` 观察已存在回执，不盲目换命令制造重复模型调用。

**D-AUTO-3：步骤推进、上下文组装与失败不静默消费。** 对一条 `turns`（1..16）意图记录，执行器按 `active_step=0..turns-1` 串行推进（每轮 sweep 每会话至多推进一个步骤完成）：每个已提交步骤先调用 `advance_timeline` 把会话 `committed_seq` 推进到该任务回执 `result_version->head`（`timeline.watermark_invalid` 时重读节点确认是否已被并发推进到 ≥ 目标值；`timeline.session_sealed` 跳过；其余错误保留 `submitted` 下轮以同一确定性 advance 命令重试）。时间线推进确认后才 `finish_step`：未到本 turn 最后一步则 CAS 递增 `active_step`、重置 `step_state=none`/`step_attempts=0`/清空命令与错误；到最后一步则执行 `director.ack` 把游标推进到 `(turn_seq, injection_target)`（游标已覆盖时不重复 ack 只清检查点），再 CAS 回到 idle。游标已越过检查点 turn（外部 ack 或 ack 回包丢失）时 `still_earliest` 判定不成立，直接把检查点收敛为 idle，绝不重跑已消费 turn。`turns=0` 的 turn 意图（若有）不调用模型，直接按游标 ack 消费防止 pending 永久卡住。

步骤 prompt 由纯函数 `build_director_autonomy_prompt` 确定性拼装（≤64 KiB 不截断 UTF-8）：固定指令头 + 最近至多 4 条前序模型输出（`[previous-output] ...`，取自会话流近窗口 `model.text.completed` 事实的 `decode_text_task_result` 输出，best-effort：历史读失败退化为只含注入上下文，绝不阻塞步骤；使同一 turn 后续步骤能看到前面步骤产出的内容）+ 游标 `injection_seq` 之后、`through_injection_seq`（活动 turn 的 `injection_watermark`）之内的未召回 pending 注入（按 seq 升序，`[kind] text`；窗口外忽略、窗口内乱序/重复 seq 拒绝）。prompt 只在提交新 `step_command` 时构造一次，后续观察已有回执不重算摘要。

模型任务到达终态但未提交（`denied`/`cancelled`/`failed`）时：**绝不直接 ack 或跨过失败步**（否则会把注入标记为已消费并静默丢失模型处理）。worker 把 `step_attempts+1` 经 CAS 写回：若小于 `max_step_attempts`（默认 3，范围 1..8）则回到 `none`（清旧命令/错误）并计 `steps_retried`，下一轮以**新铸**命令重试（已 `expired` 的旧身份不再重用）；达到预算则写 `failed`+`step_error`（有界机器码）并计 `steps_failed`，该会话此 turn 进入**驻留（parked）**——后续 sweep 只跳过该步，不 ack 游标、不推进 turn 水位、不重复累加 `steps_failed`。驻留期间告警与指标可见（`autonomy.step_failed` 限频日志、`oly_autonomy_worker_steps_failed_total`、`degraded()` 不因业务步骤驻留而置位，readiness 保持在线以便运维操作）。恢复由显式运维命令完成：`CellService::retry_director_autonomy_run`（HTTP `POST .../director/autonomy/retry`）要求 `expected_revision` 精确匹配且当前 `step_state=failed`（否则 `director.autonomy_conflict`/`director.autonomy_not_failed` 409），在既有 `save_autonomy_run` 的 `perm_director`/active 世界/未封存/CAS 保护下把该步重置为 `none`、`step_attempts=0`、清空命令/错误，**不修改游标或时间线**；下一轮 sweep 由 worker 以全新步骤命令恢复执行。只读 `GET .../director/autonomy`（read scope + `perm_read_world`）返回 `{state:"ok",tenant,world,autonomy:{session,revision,initialized,active,active_turn_id,active_turn_seq,active_turn_created_at_ms,active_turn_turns,active_turn_injection_watermark,active_step,step_attempts,step_state,step_command,step_error,created_at_ms,updated_at_ms}}`；错误经统一 `status_for` 映射（400/403/404/409/503），未装配导演存储返回 503 `director.unavailable`。

**D-AUTO-4：`oly-server` 严格装配、就绪与指标。** 不新增 DSN（复用 `OLY_DIRECTOR_DSN`、`OLY_TIMELINE_DSN`、`OLY_CELL_DSN`）。`server_main` 在显式设置 `OLY_AUTONOMY_ACTOR` 或任一 `OLY_AUTONOMY_*` 选项时启用自治执行器；全部键已加入 `configured_cell_dsn()` 关联表——只设自治变量而未配 `OLY_CELL_DSN` 启动失败退出 2，绝不静默忽略。启用要求：非 nil ULID 的 `OLY_AUTONOMY_ACTOR`（世界权限 actor）与 `OLY_AUTONOMY_WORLD`、非 nil `OLY_CELL_TENANT`、非空 `OLY_DIRECTOR_DSN` 与 `OLY_TIMELINE_DSN`、已配置文本任务受理（`CellService::text_tasks_enabled()`，即 `OLY_TEXT_TASK_PROVIDER/MODEL/CONFIG_VERSION` 完整启用）；可选 `OLY_AUTONOMY_INTERVAL_MS`（默认 5000，1..3600000）、`OLY_AUTONOMY_TICKS`（默认 4，1..16）、`OLY_AUTONOMY_SESSIONS`（默认 8，1..64）、`OLY_AUTONOMY_PENDING_LIMIT`（默认 64，1..256）、`OLY_AUTONOMY_MAX_OUTPUT_BYTES`（默认 2048，1..65536，运行时仍 clamp 到服务端上限）、`OLY_AUTONOMY_MAX_STEP_ATTEMPTS`（默认 3，1..8）。任一非法值或缺依赖立即 `startup::reject` 退出 2；未编译自治 worker 的二进制出现这些变量同样拒绝。启用即 `start()` 后台单线程（立即首轮 sweep 后按间隔条件变量唤醒），停机在 `Server::stop` 前先 `stop()` join；`/v1/health/ready` 增加 `autonomy_worker` 组件探针（线程不在跑→`autonomy.worker_stopped`，上一轮 `scan_failed`/`failed>0`→对应错误码），`/v1/metrics` 导出 `oly_autonomy_worker_{ticks,sessions,beats,beats_replayed,steps_submitted,steps_waiting,steps_committed,steps_retried,steps_failed,turns_acked,unknown,failed,scan_failures}_total`、gauge `oly_autonomy_worker_degraded` 与直方图 `oly_autonomy_worker_tick_duration_seconds`（通过原子目标指针接入 `on_tick` 回调）。`ThreadBudget` 新增独立 `autonomy_worker` 行；同时修正 `server_main` 既有调用把 `budget_worker_threads` 错传到 `task_storage_threads` 形参的位置偏移（显式传 `0 /* task_storage */` 后再传三个 worker 计数），启动日志逐项核对无失配。gate 自扫已按登记制登记 `autonomy_worker.cpp` 的 `std::thread`/`mutex`/`condition_variable`/`lock_guard`/`unique_lock`（扫描串行锁、短统计锁与生命周期锁，统计读取绝不阻塞在途 sweep 的 SQL）。

**schema 0036 与门禁。** `schema/0036_director_autonomy.sql`（要求迁移 35 `0035_partition_share_lock`）新增 `director_autonomy_runs`（1 表）与 2 个守卫触发器；`PostgresDirectorStore::open` 检查 13 张导演表。**schema 0037 默认关闭自治。** `schema/0037_director_autonomy_default_pause.sql` 只将 `director_states.mode` 的数据库列默认值调整为 `paused_autonomy`，不改写任何既有行；规范新状态的领域默认、缺行读取、tick 快照默认均保持一致。`resume` 是唯一转入 `running` 的显式命令。`PostgresDirectorStore::open`、运行角色发放与逻辑备份门禁升至迁移 37，导演表数量与权限集合不变；所有 migration fixtures 应用 0001–0037。

**尚未覆盖/后续。** 当前执行器面向“单模型纯文本步进”闭环：不含工具调用循环/外部副作用工具编排、模型自由文本到时间线新事件的语义解析（模型输出以 `model.text.completed` 事实与回执存在，时间线推进的是 `committed_seq` 确认水位）、跨多 Cell 流的谱系内容 fork（仍沿用 F5 既有边界）、多 worker 租约抢占/跨节点分布式自治协调（多实例同时跑同一世界依赖确定性命令与 CAS 收敛副作用，但无分片租约分工）、自动失败驻留后的策略化退避或按错误码分类重试（当前统一计数退避到下次 sweep）、语义重排/向量召回、跨 scope 混合（同作用域 F3 记忆召回上下文已由 §8.1.37 接入、步骤输出回写同作用域 F3 episode 已由 §8.1.38 接入）、自治指标跨进程聚合与外部告警路由；N2 宿主 handoff/控制命令保留容量冻结与 N4/N5 范围不变。

### 8.1.35 F5+ 新会话自治默认暂停：显式启用保护产品费用与意图

**背景与边界。** F5++++++ 接线后，`AutonomyWorker` 会扫描配置世界里的全部 active 时间线会话。导演状态尚无行时，规范默认原为 `running`，因此只要管理员装配了自治 worker，新建或尚未配置的会话也会自动获得 turn、提交模型任务并可能消耗预算；缺流才会被跳过。这与“启动/装配能力”不应暗含“授权每个现存及未来会话外拨模型”的产品边界不符。修正沿用唯一的导演权威状态机：**新会话默认 `paused_autonomy`；只有当前有权 actor 显式提交 `director.resume` 才进入 `running` 并纳入自治。** 已有持久 running 行原样保留；无新路由、无第二控制状态、无自动建流/时间线/世界的流程，也不改变手动 `step`、pause/resume、turn 与 worker 的既有职责。pause 仍只阻止后续自治步骤，不取消已经持久受理的 Cell 任务；worker 继续核对在途任务，恢复后按原回执/检查点收敛。

**D-AUTO-5：默认、持久化与迁移一致性。** 纯领域 `initial_director_state`、所有缺行读取、`tick` 对缺行状态的快照以及 `DirectorState` 成员默认值统一为 `paused_autonomy`；未初始化 shape 仍是 revision 0、默认 Q16.16 rate、零计数与无时间戳，读取/tick 不物化 `director_states`。唯一从未初始化 paused state 转为 running 的动作是既有 `resume`，继续在世界 active、`perm_director`、会话未封存的原事务内校验，命令摘要/回执/UnknownCommit 语义不变。schema 0037 `0037_director_autonomy_default_pause` 只修改 `director_states.mode` 的数据库列默认值为 `paused_autonomy`，不 UPDATE 任何已有状态；PostgresDirectorStore、运行角色与逻辑备份门禁要求迁移 37，导演表数量和授权不变。schema 0036 及其已提交历史不改写。

**验收（2026-12-26）。** 新会话读到 canonical paused 默认且没有物化状态行；导演暂停、步进、批量控制和已有自治闭环测试显式 resume 后再断言运行；未 resume 的自治执行器 sweep 不产生 task/turn 消费，显式 resume 后原真实 PG + 回环模型闭环继续覆盖、pause/恢复继续保持原行为。迁移/运行角色/逻辑恢复脚本与双角色 fixture 更新为 37；完整验证证据见 [09](09-continuous-development.md#最新验证)。


### 8.1.36 OIDC 授权码登录：PKCE S256、一次性 state/nonce 与有界换 token 专线（2026-12-26）

**背景与边界。** §8.1.33 的远程 OIDC 只覆盖断言兑换与 JWKS 刷新；真实用户仍没有浏览器可用的登录回路。本切片在既有受信任 issuer 配置与 discovery/JWKS 环上补齐 OIDC Authorization Code 流程：`POST /v1/auth/external/authorize` 生成一次性 state/nonce/PKCE verifier 并返回 authorization URL，`POST /v1/auth/external/authorize/complete` 由服务端回环换取 token、校验 ID Token 后按既有 `(issuer, subject)` 绑定签发普通用户令牌。不新建身份/会话权威、不落盘待完成登录或授权码/令牌、不改变断言兑换与凭据生命周期、不引入新 DSN/环境变量/schema。

**D-OIDC-3：配置版本 4 与严格 discovery。** `ExternalIssuer` 增加可选 `oidc_client{client_id 1..256 可见 ASCII, auth_method=client_secret_basic|client_secret_post|none, redirect_uri, client_secret 16..128B}`（机密客户端必须有 secret，`none` 必须为空）与运行期 discovery 端点 `authorization_endpoint`/`token_endpoint`（配置文件不能直接声明，只来自受信任 discovery）；`oidc_client` 只允许版本 4 且只允许 `oidc_discovery_url` 条目（v≤3 或无 discovery 返回 `external_issuer.file_corrupt` / `oidc_client_invalid`）。`parse_oidc_discovery` 现必填 `authorization_endpoint`/`token_endpoint`（同 `jwks_uri` 的 https/回环 http、拒绝片段规则）与 `response_types_supported`（必须含 `code`）；`grant_types_supported`（若声明）必须含 `authorization_code`，`code_challenge_methods_supported`（若声明）必须含 `S256`，`id_token_signing_alg_values_supported`（若声明）必须含 `RS256`/`ES256`，`token_endpoint_auth_methods_supported` 声明值保留供环校验。`fetch_oidc_discovery` 按配置校验认证方式：声明了 auth methods 则必须包含配置项，未声明按 OIDC Discovery 默认仅 `client_secret_basic`，否则 `external_oidc.auth_method_unsupported`。环快照同时携带 JWKS 与端点，刷新/重载成功后与公钥一起原子替换（失败保旧）；运行期 `validate_external_issuers` 要求带 `oidc_client` 的条目已有合法端点（`external_issuer.oidc_endpoints_unavailable`）。

**D-OIDC-4：待完成登录台账与 PKCE。** `api::ExternalLoginLedger` 为进程内有界台账（容量 4096、TTL 10 分钟，仅清理过期项、不驱逐未过期项；容量满 `external_oidc.state_capacity`，重启丢弃在途登录）；`begin` 用 OpenSSL `RAND_bytes` 生成 32B state/nonce/code_verifier（base64url 43 字符），`code_challenge = base64url(SHA-256(verifier))`，百分号编码拼装 authorization URL（保留端点既有 query，`response_type=code&client_id&redirect_uri&scope=openid&state&nonce&code_challenge&code_challenge_method=S256`）；`consume` 单次消费并移出台账（未知/已用 `state_invalid`，到期 `state_expired`），并发消费恰一个成功。台账只有一把短临界区锁，不落盘、不跨网络；state 在进入任何换 token 调用前已消费，失败后必须重新发起登录。

**D-OIDC-5：有界回环换 token 与 ID Token 校验。** `Oly::net::outbound_http_post` 为 `net` 增加有界 POST（请求体/响应体/头部上限、单跳不跟随重定向 3xx 原样返回、总超时、Authorization 头仅允许单行可见 ASCII，`net.http.request_too_large|options_invalid` 等）。`complete_oidc_authorization` 以 `application/x-www-form-urlencoded` 发送 `grant_type=authorization_code&code&redirect_uri&client_id&code_verifier`：`client_secret_basic` 用 `Basic base64(form(id):form(secret))`（RFC 6749 §2.3.1）、`client_secret_post` 放表单字段、`none` 仅 PKCE；POST 到 `token_endpoint`（沿用环的 `oidc_http_timeout` 与 `oidc_ca_file`，响应 ≤64 KiB），要求 200 且 JSON 对象、`token_type`（忽略大小写）为 `Bearer`、非空 `access_token`（仅校验存在，不使用/不落盘/不回显）与非空 ≤16 KiB `id_token`。`verify_oidc_id_token` 只接受 issuer JWKS 公钥的 `RS256`/`ES256`（HS256/none 一律 `algorithm_unsupported`），按 `kid`/算法选键，校验 `iss` 精确、`sub` 合法、`aud` 含 `client_id`（多 aud 必须 `azp==client_id`，`azp` 出现时必须等于 `client_id`）、`nonce` 常量时间等于本次登录 nonce、必填 `iat`/`exp`（`exp>now`、`iat ≤ now+60s`、`exp>iat`）、可选 `nbf` 5s 宽容。`at_hash`/`c_hash` 不校验（ID Token 来自 token endpoint，access_token 不被使用）；不做 token/session 撤销、refresh_token 或 IdP end-session。

**D-OIDC-6：HTTP 面、有界执行域与观测。** `/v1/auth/external/authorize`（body 可空或 `{"issuer"}`；无带 `oidc_client` 的 issuer → 503 `auth.external_unconfigured`，多个可登录 issuer 未指定 → 400，未知 → 400 `external_oidc.issuer_unknown`；200 `{issuer, authorization_url, state, expires_at_ms}`）与 `/v1/auth/external/authorize/complete`（body `{code, state, ttl_ms?}`；200 同 `/exchange` 凭据响应并含 `issuer`/`subject`）在统一协程分发器里于鉴权门槛前匿名路由；凭据签发复用兑换路径（未绑定 403、pending 409、非人类 403、容量 429、持久失败 500）。换 token 的阻塞往返不在 Beast reactor 上执行：`Server::Impl` 新增固定 1 线程 `oidc_io_pool_`（线程预算行 `oidc_io`，仅静态 issuer 配置或环非空时装配，停机在 API 线程与 `cell_io` 之后 join）与 `oidc_offload`（channel 等待、在途 ≤8，超限 503 `external_oidc.busy`）。错误状态：`state_*`/IdP 拒绝/claims/签名 401，`code_invalid` 400，`token_request_failed`/`token_response_invalid`/`id_token_malformed` 502，`jwks_unavailable`/`endpoints_unavailable`/`client_unconfigured`/`unavailable`/`busy` 503；验签 `key_unknown`/`signature_invalid` 触发环 `request_refresh()`。新增指标 `oly_auth_external_login_started_total`/`_succeeded_total`/`_rejected_total` 与 `Server` 访问器；gate 登记 `external_login.cpp` 的 `std::mutex`/`std::lock_guard`。无 schema/迁移（保持 37）、无脚本门禁变化、无新 DSN/环境变量。

**验收（2026-12-26）。** 代码提交 `3ed550d`。全树 Release 构建收敛；定向 `[net][http]` 6/143（新增 POST）、`[api][external_login]` 6/272（PKCE RFC 7636 向量、配置 v4 严格解析、discovery 认证方式约束、台账单次消费/过期/容量/并发、ID Token 全量 claims/算法/密钥矩阵、三种客户端认证的完整 stub 换 token 与错误路径）、`[api][external_identity]` 15/645（含 `[golden][api][lifecycle][external_identity]` 真实 HTTP 授权码登录、state 重放、IdP 拒绝、nonce 篡改、密钥轮换刷新、指标与未配置 503）、`[app][budget]` 1/24、gate 7/4613；完整 Release CTest **18/18**（203.87 s，`oly.pg` 134.00 s，三项 PG DSN 显式启用）；运行角色/逻辑恢复/CLI/双角色部署脚本已在最终构建上重跑通过：运行角色真实 PG 7/7（13.54 s）、逻辑恢复 9/9（21.53 s，迁移 1–37、37 张表与 sequence 核对）、`test_provision_cli.py` 1/1（10.90 s）、双角色部署冒烟 3/3（9.39 s，真实 `oly-server`/`oly-task-worker`/`oly-supervisor` 生产进程）、`test_build.py` 28/28（0.35 s）。尚未覆盖：refresh_token/offline_access 与登录撤销、`at_hash`/`c_hash` 校验、`private_key_jwt`/mTLS 客户端认证、自定义 scope/claim 映射、多实例共享待完成台账。

### 8.1.37 F3→F5 自治步骤记忆召回：同作用域 recall 进入执行器提示词（2026-12-26）

**背景与边界。** F5++++++ 的自治步骤 prompt 此前只携带固定指令、最近前序模型输出与窗口内 pending 注入；F3 已具备完整作用域记忆（含 F5++++ 注入转记忆、手动 episode、保留策略与遗忘），但自治执行器从未消费。本切片把 F3 的 scoped recall 以只读方式接入 `AutonomyWorker` 的新步骤提交路径：仍经 `CellService::recall_memory` 的作用域、时态/衰减、谱系切点与保留/遗忘过滤，不直接访问记忆表、不写回记忆或时间线、不新增 schema/迁移/DSN/锁或 HTTP 路由；不实现语义重排/向量召回、跨 scope 混合或 `include_ancestors` 谱系扩展（同作用域步骤输出回写已由 §8.1.38 补上）。注入消费、游标/turn 水位与失败驻留语义不变。

**D-AUTO-6：作用域召回输入。** 仅在准备提交**新** `step_command` 时（观察/重放既有回执不重算 prompt）调用一次 `recall_memory`：`MemoryScope{tenant, world, owner=actor, persona=actor, session}`（actor 为 `OLY_AUTONOMY_ACTOR`，session 为精确会话分支点，`include_ancestors=false`）；`query` 确定性取自本步同一注入窗口（`seq > cursor.injection_seq` 且 `≤ active_turn_injection_watermark` 的 pending 注入正文按换行拼接，按 UTF-8 整字符截到 F3 上限 4096 字节；无注入时回退最新前序模型输出前缀，无输出则空 query）；`reference_time_ms = active_turn_created_at_ms`；`limit = memory_recall_limit`（0..8，默认 4；0 关闭召回）。召回沿用 F3 既有评分顺序，取前 `limit` 条非空 `hit.content`。

**D-AUTO-7：提示词布局与有界截断。** 纯函数 `build_director_autonomy_prompt` 新增可选 `recalled_memories` 参数：在固定指令行之后、前序输出与注入之前按召回顺序逐条追加 `\n[memory] <content>`，最多 `max_director_autonomy_memories = 8` 条且总长 ≤64 KiB；空 body 或单条超过 64 KiB 返回 `director.invalid_autonomy_prompt`，条数/字节预算溢出只置 `memories_truncated` 并停止记忆段（不影响后续前序输出/注入段），正文绝不切割且 UTF-8 保持合法；`AutonomyPrompt` 新增 `memories_included`/`memories_truncated`。无记忆时 prompt 与旧形式逐字节一致。

**D-AUTO-8：失败隔离、配置与观测。** `AutonomyWorkerOptions::memory_recall_limit` 默认 4，>8 在 `validate_autonomy_worker_options` 返回 `autonomy.invalid_options`；`OLY_AUTONOMY_RECALL_LIMIT`（0..8，默认 4）经 `size_from_env` 解析，已纳入 `configured_cell_dsn()` 关联键清单（只设自治变量缺 `OLY_CELL_DSN` 仍拒绝）与无自治 worker 构建的拒绝分支，启用日志记录 `recall_limit`。未配置记忆存储（`memory.unavailable`）静默跳过、不计数；其他召回错误只累加 `recall_failures` 并以限频告警（67）可见，步骤仍以无记忆 prompt 继续，不消耗 `step_attempts`、不改变 `failed` 驻留与 `degraded()`（仍只看 `scan_failed`/`failed>0`）。`AutonomyTickResult`/诊断快照新增 `steps_with_memory`（仅首次非重放 `submit_text_task` 成功且 prompt 含 ≥1 记忆块时累加）与 `recall_failures`；`/v1/metrics` 新增 `oly_autonomy_worker_steps_with_memory_total`、`oly_autonomy_worker_recall_failures_total`。

**验收（2026-12-26，`fb1c7b8`）。** 纯领域新增 prompt 记忆布局用例（记忆块顺序/无记忆逐字节兼容/空与超大拒绝/8 条上限/18 KiB UTF-8 三条整块且第四条不切字符）；真实 PG + 回环模型 golden 用例分三阶段验证：`memory_recall_limit=0` 关闭时 prompt 无 `[memory]` 且 `steps_with_memory=0`/`recall_failures=0`；启用 4 时 prompt 含本 scope 记忆且不含其他 session 的跨分支记忆、`steps_with_memory=1`、`recall_failures=0`；召回持续失败的存储下 `recall_failures=1`、prompt 无 `[memory]`、步骤仍 committed 且不置降级；`[autonomy][worker]` 覆盖选项边界 0..8。定向：`[director][autonomy]` 12/1632、`[autonomy][worker]` 1/5、`[integration][cell_pg][autonomy][golden]` 4/1350、`[gate]` 7/4613；完整 Release CTest **18/18**（227.35 s，`oly.pg` 121.27 s，三项 PG DSN 显式指向专用回环库）；全树 Release build 收敛；最终构建上重跑脚本门禁：运行角色 7/7（11.71 s）、逻辑恢复 9/9（21.37 s，迁移 1–37）、`test_provision_cli.py` 1/1（10.74 s）、双角色部署冒烟 3/3（11.65 s）、`test_build.py` 28/28（0.43 s）。无 schema/迁移（保持迁移 37）、无新 DSN、无新锁登记。

### 8.1.38 F5 自治步输出回写 F3 记忆：确定性命名的同作用域 episode（2026-12-26）

**背景与边界。** §8.1.37 只把 F3 作用域记忆读入自治步骤提示词；模型步骤提交后的输出此前仅作为 `model.text.completed` 事实留在会话事实流，既不进入 F3 记忆，也无法被下一步召回或跨回合继承。本切片在 `AutonomyWorker` 已提交步骤的回执路径上，把输出以确定性身份写回同作用域 episode 记忆，形成“注入/前序输出 → 步骤执行 → 输出落记忆 → 后续步骤/会话召回”的闭环。复用既有 `CellService::put_memory_revision` 权威、作用域隔离、摘要幂等回执与 `UnknownCommit` 语义；不新建第二套记忆权威、不改变 F3 作用域私有规则、不新增 schema/迁移/DSN/HTTP 路由或锁登记（保持迁移 37）；不引入语义摘要/抽取、向量化或跨 scope 写入。

**D-AUTO-9：写入身份、内容与时机。** 当步骤回执为 `committed` 且带 `result_version` 时，在执行 `advance_timeline` 与 `finish_step`/ack 之前调用一次写回：从同一回执的 `result` 载荷解码 `TextTaskResult` 取 `output`；空输出或解码失败计为确定性拒绝并放行步骤。写入 `MemoryScope{tenant, world, owner=actor, persona=actor, session}`（与召回精确同域），`MemoryKind::episode`，`expected_revision=0`，`valid_from_ms=observed_at_ms=active_turn_created_at_ms`，`confidence=1.0`、`importance=0.5`、`decay_half_life_ms=0`、`source_seq=active_turn_seq`、`inducer_version="director.autonomy.step.v1"`。`MemoryId` 由领域分隔 SHA-256（`oly.director.autonomy.memory-id.v1` + tenant/world/session/actor/turn_seq/step_index）前 16 字节派生；命令 `CommandId` 以 `active_turn_created_at_ms` 为 ULID 时间前缀、后 10 字节为领域分隔摘要（`oly.director.autonomy.memory-command.v1`），与 tick/ack/advance 命令域互不冲突；nil 标识、`turn_seq=0` 或越界、`step_index≥16`、时间戳越界返回 nil/空命令并计确定性拒绝。由于先落记忆、再推进时间线/结束步骤/ack，任何被确认消费的步骤其输出已进入记忆；崩溃或重试在完成前重放同一 `MemoryId`/命令，由 F3 回执幂等收敛为恰好一条记忆，绝不新增第二条或第二次模型调用。

**D-AUTO-10：失败隔离、配置与观测。** `AutonomyWorkerOptions::memory_writeback` 默认开启；`OLY_AUTONOMY_MEMORY_WRITEBACK`（0/1，默认 1）经 `bool_or_default` 解析，纳入 `configured_cell_dsn()` 关联键清单、worker 环境判定与无 worker 构建拒绝分支，启用日志记录 `memory_writeback`。结果分类：`MemoryRevisionResult` 成功（仅首次非重放写入累加 `steps_remembered`，重放只确认不重复计数）；`memory.unavailable`（未配置记忆存储）静默跳过且不计数；确定性拒绝（空/不可解码输出、`memory.invalid_command|scope|identity|memory|revision|kind|content|text|structure|time|confidence|importance|decay|source_seq|inducer|options`、`memory.forgotten_terminal`、`memory.revision_conflict`、`memory.revision_exhausted`、`memory.identity_conflict`）累加 `memory_write_rejections`，步骤照常推进/完成/ack，不阻塞 turn；其他 `NotCommitted`（如 `memory.storage_unavailable`/`memory.storage_corrupt`/`memory.schema_upgrade_required`）与 `UnknownCommit` 累加 `memory_write_failures` 并不推进时间线、不结束步骤、不 ack，步骤保持 `submitted` 与原持久命令等待下轮扫描重试，不消耗 `step_attempts`、不改变 `degraded()`（仍只看 `scan_failed`/`failed>0`），并限频告警（68）。`AutonomyTickResult`/诊断新增 `steps_remembered`、`memory_write_failures`、`memory_write_rejections`；`/v1/metrics` 新增 `oly_autonomy_worker_steps_remembered_total`、`oly_autonomy_worker_memory_write_failures_total`、`oly_autonomy_worker_memory_write_rejections_total`。

**验收（2026-12-26，`7e20552`）。** 纯领域新增步骤记忆标识/命令用例（同输入确定、turn/step/actor/session/tenant 区分、与 tick/ack/advance 域不冲突、非法主体与时间戳返回 nil/空命令、常量在 F3 输入边界内）。真实 PG + 回环模型新增两个 golden 用例：两步骤回合中 step0 输出在 step1 提示词经 `[memory] reply-1` 召回、两条记忆的 scope/kind/content/source_seq/inducer/confidence/importance/revision=1/overlay=0 与跨 session 不可见；暂停后空扫不重写；`memory_writeback=false` 不写记忆；一次性 `memory.storage_unavailable` 时步骤保持 `submitted`、游标不前进且下一轮成功写入一次（`memory_write_failures=1`/`steps_remembered=1`）；`memory.commit_unknown` 模拟已提交但回执丢失时重试同一确定性命令重放确认恰好一条记忆（`candidate_revision=1`、`steps_remembered=0` 不重复计数）；`memory.invalid_content` 确定性拒绝时 `memory_write_rejections=1`、步骤仍 committed/turn ack 且无死循环。`autonomy_worker` 生命周期测试在旧无记忆存储场景保持静默跳过。定向：`[director][autonomy]` 13/1661（纯领域 `[director][autonomy]~[integration]` 8/132）、`[autonomy][worker]` 1/5、`[integration][cell_pg][autonomy][golden]` 6/2090、`[gate]` 7/4613；完整 Release CTest **18/18**（258.69 s，`oly.pg` 149.60 s，三项 PG DSN 显式指向专用回环库）；全树 Release build 收敛（`--check` 通过）；最终构建上重跑脚本门禁：运行角色 7/7（14.53 s）、逻辑恢复 9/9（28.62 s，迁移 1–37）、`test_provision_cli.py` 1/1（13.95 s）、双角色部署冒烟 3/3（15.46 s）、`test_build.py` 28/28（0.62 s）。无 schema/迁移（保持迁移 37）、无新 DSN、无新锁登记。

### 8.1.39 F5++++ 导演注入转记忆后台对账：有界周期 apply worker 与严格装配（2026-12-26）

**背景与边界。** §8.1.14 的注入转记忆只有显式 HTTP `POST /v1/cell/director/memory-translations/apply` 入口：导演注入提交后，若无人定时调用 apply，pending 翻译不会自动物化进 F3 记忆，自治步骤的同作用域召回也就看不到这些注入，产品闭环仍是“人工触发才收账”。本切片沿用 F4++ 权益自动对账的同一装配模式新增 `app::DirectorMemoryReconcileWorker`：固定单后台线程按周期调用既有 `CellService::apply_director_memory_translations`（不新建路由、记忆权威或命令，不改变 apply/翻译表/回执语义），不引入新 schema/迁移/DSN/锁（保持迁移 37），也不替代 HTTP 显式 apply；不做跨租户、后台 tick 抢占或自动启动（无显式 actor 配置保持关闭）。

**D-DIRMEM-1：有界选项与运行契约。** 新头/源 `oly/app/director_memory_reconcile_worker.hpp`/`.cpp`；`DirectorMemoryReconcileWorkerOptions{tenant, actor, batch_limit=default_director_memory_reconcile_batch(8), interval=1000ms, retry_blocked=false, on_tick?}`，校验 tenant/actor 非 nil、`batch_limit` 1..`director::max_director_memory_translation_batch`(32)、`interval` 1..3600000 ms（错误 `director.invalid_options`）。`start()` 拒绝重复启动（`director.memory_worker_started`）、无服务（`director.memory_worker_unavailable`）或线程创建失败（`director.memory_worker_start_failed`）；启动后立即 tick 一次并按 interval 条件变量等待，`stop()` 幂等并 join，`run_once()` 可独立同步调用；所有 tick 由单 mutex 串行化，`diagnostics()` 走独立短统计锁不阻塞在途 SQL。每次 tick 调用 `apply_director_memory_translations({tenant, limit, retry_blocked, actor})`，结果 `items/applied/blocked/unknown/truncated/failed/error_code`；无服务时 failed=`director.unavailable`。累计诊断 `ticks/items/applied/blocked/unknown/failed/truncated_ticks/last`，`degraded()` 只看最近 tick 的 `failed`。

**D-DIRMEM-2：失败、告警与权限边界。** `director_memory_reconcile_alert_code` 按 failed→`director.memory_reconcile_failed`、blocked>0→`director.memory_reconcile_blocked`、unknown>0→`director.memory_reconcile_unknown` 分类，否则 nullptr；非 nominal tick 以限频告警（69）输出固定原因码与 blocked/unknown/failed 计数。blocked/unknown 不置 `degraded()` 也不使就绪失败（与权益对账 worker 对齐）。授权仍由既有 prepare 查询在数据库内完成：actor 仅在其按 DB 当前时间持有 `perm_director` 的 active 世界中看到待处理翻译，无权限/冻结/归档世界不入选且不报错；确定性拒绝由 apply 记为 blocked + 机器错误码，`memory.commit_unknown` 或 complete 证据记录不确定保持 pending 计 unknown，下轮以同一确定性 memory 命令幂等收敛，不铸第二命令。

**D-DIRMEM-3：`oly-server` 严格装配、就绪、指标与线程预算。** 环境变量 `OLY_DIRECTOR_MEMORY_RECONCILE_ACTOR`（非 nil principal ULID，设置即启用；任一同前缀变量存在均视为 any-worker-env，缺 actor 拒绝）、`OLY_DIRECTOR_MEMORY_RECONCILE_LIMIT`（默认 8，1..32）、`OLY_DIRECTOR_MEMORY_RECONCILE_INTERVAL_MS`（默认 1000，1..3600000）、`OLY_DIRECTOR_MEMORY_RECONCILE_RETRY_BLOCKED`（0/1，默认 0）。启用要求 CellService 已装配且同时设置 `OLY_DIRECTOR_DSN` 与 `OLY_MEMORY_DSN`，任一缺失/actor 非法/选项越界均 startup reject 退出 2；四键加入 `configured_cell_dsn()` 关联键表（未配 `OLY_CELL_DSN` 单独设置任一键同样拒绝），无该 worker 构建的 `#else` 分支按任一同前缀变量拒绝。启用日志 `director memory reconcile worker enabled limit={} interval_ms={} retry_blocked={}`。`/v1/health/ready` 新增 `director_memory_reconcile_worker` 探针：线程未运行→`director.memory_worker_stopped`，上一轮 failed→`director.memory_reconcile_failed`。`/v1/metrics` 导出 observed counters `oly_director_memory_reconcile_worker_{ticks,items,applied,blocked,unknown,failed,truncated_ticks}_total`、gauge `oly_director_memory_reconcile_worker_degraded` 与直方图 `oly_director_memory_reconcile_worker_tick_duration_seconds`（原子目标指针 on_tick）。`ThreadBudget` 新增 `director_memory_worker` 行并接入 `standard`/`check` 与两处启动断言实参；停机在 `Server::stop` 前 `stop()` join。gate 自扫按登记制登记新源文件的 thread/mutex/condition_variable/lock_guard/unique_lock。

**验收（2026-12-26，`998d17e`）。** 新增 `tests/unit/test_director_memory_reconcile_worker.cpp` 5 用例/886 断言：选项边界、未配置服务启动/失败语义、告警分类、诊断与观察者异常隔离；真实 PG 下应用一条注入翻译为同作用域 episode（revision=1/overlay=0/content/kind/source_seq/inducer 校验）、重复 tick 不重写、无 `perm_director` actor 空批且不泄记忆、`batch_limit=1` 两注入分两批且 `truncated` 仅首批；脚本化内存存储注入 `memory.invalid_content` 记 blocked（`error_code=memory.invalid_content`）且默认 `retry_blocked=false` 不重试、`retry_blocked=true` 重置后应用；一次性 `memory.commit_unknown` 保持 pending 计 unknown 且无记忆、下一 tick 同命令收敛 applied 且仅 revision=1；后台线程启动/二次 start `director.memory_worker_started`/注入后自动收敛/stop。定向：新用例 5/886、`[director]` 58/10244、`[gate]` 7/4643；完整 Release CTest **18/18**（250.36 s，`oly.pg` 140.00 s，三项 PG DSN 显式指向专用回环库）；全树 Release build 收敛（`--check` 通过）；最终构建上脚本门禁：运行角色 7/7（14.22 s）、逻辑恢复 9/9（24.62 s，迁移 1–37）、`test_provision_cli.py` 1/1（11.90 s）、双角色部署冒烟 3/3（12.63 s）、`test_build.py` 28/28（0.61 s）；真实 `oly-server --demo` 进程仅设 `OLY_DIRECTOR_MEMORY_RECONCILE_ACTOR` 且缺 `OLY_CELL_DSN` 时退出 2 并报 `OLY_CELL_DSN is required when OLY_DIRECTOR_MEMORY_RECONCILE_ACTOR is set`。无 schema/迁移（保持迁移 37）、无新 DSN、无新 HTTP 路由。

### 8.1.40 F1+ 世界列表读面：权限过滤的有界键集分页（2026-12-26）

**背景与边界。** F1 此前只有按 ID 的 `GET /v1/cell/worlds/{world}`、roles 与 grants 读面；客户端未持有 world ID（或重启后仅持有普通用户凭据）时无法发现其可读世界，创建响应是唯一来源。本切片补齐 `GET /v1/cell/worlds`：在调用者租户内按 `world_id` 升序键集分页返回调用者当前拥有 `perm_read_world` 的世界摘要；不可读世界直接省略（不泄露存在性、不返回 403），owner 隐式拥有全部世界权限，非 owner 由未撤销且未过期的活跃固定角色 revision 授权 OR 合并出有效权限。列表项有意不含 `canon`/owners/ACL 证据，避免大字段放大，详情仍由单世界读面提供。复用 0017 既有表与索引，不新增 schema/迁移（保持迁移 37）、DSN、权限位或路由前缀；不改变单世界读、命令、回执、ACL 与生命周期语义，不做跨租户或全文搜索。

**D-WORLD-LIST-1：领域类型与端口。** `world.hpp` 新增 `WorldSummary{key, canon_schema, canon_digest, lifecycle, created_at, created_by, version, reader_permissions}`、`WorldPage{worlds, truncated}` 与 `default_world_list_limit=64`/`max_world_list_limit=256`；`world/store.hpp` 新增 `WorldListRequest{tenant, reader, limit, after_world?}` 与 `WorldStore::list_worlds`；`cell_svc` 新增 `ListWorldsRequest` 与 `CellService::list_worlds`（服务层先校验非 nil tenant/reader、limit 1..256、after_world 非 nil，非法返回 `world.invalid_command` 400）；API 新增 `CellWorldListRequest{tenant, reader, limit, after_world?}` 与 `CellGateway::list_worlds`（默认 `cell.unsupported` fail closed），`CellServiceGateway` 转换并转发。

**D-WORLD-LIST-2：单快照权限过滤与损坏校验。** `PostgresCellStore::list_worlds` 在 `require_world_schema` 与数据库 `wall_ms()` 的只读事务内执行单条 SQL：`worlds JOIN stream_heads`，`LEFT JOIN LATERAL` 计算非 owner 有效权限 `bit_or(role.permissions | grant.extra_permissions)`（固定 `role_revision`、`revoked_at_ms IS NULL`、`expires_at_ms IS NULL OR > now`），owner 短路为 `all_world_permissions`；外层按 `(effective & perm_read_world) = perm_read_world` 过滤、`world_id > after_world` 键集、`ORDER BY world_id LIMIT limit+1` 取 `limit` 行并据 lookahead 设置 `truncated`。逐行校验 id/schema/摘要/生命周期/时间/版本、effective 仅含已定义位且包含读权限、`partition_id == partition_v1(tenant, world_id)`，损坏返回 `cell.storage_corrupt`；读取不写行、不激活 actor、不改变 ACL/生命周期。owner 判定与授权过期判定使用与 `read_world_actor_access` 相同的数据库时间语义，过期/撤销授权立即从列表消失。

**D-WORLD-LIST-3：HTTP 契约与错误映射。** `GET /v1/cell/worlds` 要求 read scope（仅 admin scope 的 token 返回 403 `insufficient_scope`）；query `limit` 缺省 64（非整数/0/>256 → 400 `validation_failed`），`after_world` 为可选非 nil ULID（非法或 nil → 400 `validation_failed`）；200 响应 `{tenant, worlds:[{world, canon_schema, canon_digest, lifecycle, created_at_ms, created_by, version, permissions}], truncated}`，不包含 `canon_hex` 或 `owners`；事件版本/权限字段与单世界读面同源，active/frozen/archived 世界只要可读都按 `lifecycle` 如实返回。网关错误沿用统一 `status_for` 映射。

**验收（2026-12-26，`0b45b49`）。** 真实 PG 集成新增 `World PG lists readable worlds with bounded keyset pagination`（同租户三世界：owner 全量排序与字段对照详情、archived 世界按 lifecycle 可见、limit/after_world 三页严格升序与 `truncated` lookahead、outsider 空列表、成员经固定 revision 角色授权仅见被授权世界且 `permissions` 为 `perm_read_world`、撤销后消失、limit/nil 参数拒绝 `world.invalid_command`），并在既有过期授权用例补充到期前后列表可见性断言；HTTP 集成新增 `World PG HTTP lists readable worlds with bounded pages and permission filters`（scope 拒绝、query 校验、响应字段与详情一致且无 canon/owners、after_world 末尾空页、未授权成员/外部者空列表、授予只读角色后仅见该世界、撤销后隐藏）。定向：`[integration][cell_pg][world]` 8/2784、`[integration][api][cell][world]` 3/1126、`[world]` 21/5986、`[gate]` 7/4643；完整 Release CTest **18/18**（254.31 s，`oly.pg` 144.80 s，三项 PG DSN 显式指向专用回环库）；全树 Release build 收敛（`--check` 通过）；最终构建上重跑脚本门禁：运行角色 7/7（14.21 s）、逻辑恢复 9/9（25.17 s，迁移 1–37）、`test_provision_cli.py` 1/1（12.93 s）、双角色部署冒烟 3/3（15.47 s）、`test_build.py` 28/28（0.62 s）。无 schema/迁移（保持迁移 37）、无新 DSN、无新同步原语登记。

### 8.1.41 F3+ 作用域记忆列表读面：精确 scope 的有界键集分页（2026-12-26）

**背景与边界。** F3 此前只有按 `memoryId` 的 `GET .../memories/{memory}`、带 `q` 的 `recall|explain` 与治理读面；没有查询词便无法枚举一个精确 scope 里有哪些记忆（例如自治 worker 回写后的 episode 审阅与遗忘流程只能靠猜词命中）。本切片补齐 `GET /v1/cell/worlds/{world}/memories`：对单个完整 `MemoryScope`（tenant 来自装配、world 来自路径、owner 始终为认证调用者、persona/session 由 query 显式给出）按稳定 `memory_id` 升序键集分页列出记忆摘要；默认仅返回“当前可召回集合”（overlay `effective_state=active` 且保留分类 `retained`），正交的 `kind`、`state`、`retention` 过滤可显式放宽到 `deleted|merged|all` 与 `expired|forgotten|all` 供审阅与审计。每行携带覆盖后的有效内容/重要度、候选与覆盖 revision、有效状态与保留分类；不跨 scope 合并、不改变 recall 打分、不写任何事实或投影，不新增 schema/迁移（保持迁移 37）、DSN、权限位或后台任务。

**D-MEM-7：领域列表请求、校验与共享分类。** `scoped_memory.hpp` 新增 `default_scoped_memory_list_limit=32`、`max_scoped_memory_list_limit=64`（与 recall 的 64 行上界一致，一页内容量不超过一次 recall 响应）、`memory_kind_name`、`MemoryListRequest{scope, kind?, effective_state{active}?, retention_state{retained}?, limit, after_memory?}`（optional 过滤为 nullopt 表示任意）与 `MemoryListPage{memories:vector<MemoryRecordView>, truncated}`；`validate_memory_list_request` 要求完整 scope、limit 1..64、`after_memory` 非 nil、kind/状态枚举合法（`memory.invalid_scope/invalid_kind/invalid_query/invalid_limit/invalid_memory`）。`ScopedMemoryStore` 增加 `list`，`InMemoryScopedMemoryStore` 按 `(scope..., memory_id)` 有序 map 的 `upper_bound` 键集游标迭代并复用同一 `compute_memory_retention_state` 分类；`PostgresMemoryStore::list` 用单条语句（`WITH clock AS (SELECT oly_cell.wall_ms())` 单快照单时钟）把 `memory_heads JOIN memory_revisions` 与 `memory_forgets EXISTS`、最新保留策略聚合并计算 `forgotten/retention_ms/recorded_at_ms/now_ms`，SQL 侧按同一 `compute_memory_retention_state` 语义过滤 `retained/expired/forgotten`，`ORDER BY memory_id ASC LIMIT limit+1` 取 lookahead；返回前用共享函数重算分类并断言与过滤条件一致，不一致返回 `memory.storage_corrupt`。

**D-MEM-8：服务、网关与 HTTP。** `CellService::list_memories`（未装配记忆存储返回 `memory.unavailable` 并先做请求校验）、`CellGateway::list_memories`（默认 `cell.unsupported` fail closed）与 `CellServiceGateway` 转发；HTTP `GET /v1/cell/worlds/{world}/memories` 需 read scope，scope 沿用既有 `memory_scope_from_query`（缺 persona/session 或 nil → 400），query 参数：`limit` 缺省 32（0/>64/非整数 → 400）、`after_memory` 非 nil ULID（非法/nil → 400）、`kind=fact|summary|episode`、`state=active|deleted|merged|all`、`retention=retained|expired|forgotten|all`（其他值 → 400）。200 响应 `{tenant, world, owner, persona, session, state:"ok", memories:[{memory, kind, candidate_revision, overlay_revision, effective_state, retention_state, content, effective_importance, reviewed, observed_at_ms, source_seq, inducer_version}], count, truncated}`，内容为覆盖投影后的有效值；未配置记忆存储 503 `memory.unavailable`；owner 恒等于调用者，跨主体不泄露。

**验收（2026-12-26，`6094173`）。** 纯领域新增 `F3 scope memory listing filters states and paginates by memory id`（兄弟 scope 同 memory id 不泄露、默认 live 集、deleted/merged/expired/forgotten 各过滤与任意组合、`state=all&retention=all` 全量排序、分页 lookahead 与游标跨被过滤行及末页空页、非法限制与枚举）；真实 PG 新增 `F3 PostgreSQL memory listing filters states and paginates within a scope`（保留窗口使最早记录过期其余保持 retained，核对默认与各过滤、覆盖投影、单 scope 隔离、`memory_id` 升序行走与末页、校验错误）；HTTP 新增 `F3 memory HTTP lists exact scope memories with filters and pagination`（read scope 与参数拒绝、默认 live 集与字段、kind/state/retention 过滤、limit/after_memory 行走、review edit 后有效内容投影、跨 session 与跨 owner 隔离）。定向：`[memory_scope]` 9/475、`[integration][cell_pg][memory]` 8/2059、`[integration][api][cell][memory]` 3/966、`[gate]` 7/4643；完整 Release CTest **18/18**（251.92 s，`oly.pg` 140.51 s；三项 PG DSN 显式指向专用回环库）；全树 Release build 收敛（`--check` 通过）；最终构建上重跑脚本门禁：运行角色 7/7（13.62 s）、逻辑恢复 9/9（23.76 s，迁移 1–37）、`test_provision_cli.py` 1/1（11.77 s）、双角色部署冒烟 3/3（12.64 s）、`test_build.py` 28/28（0.48 s）。无 schema/迁移（保持迁移 37）、无新 DSN、无新同步原语登记。尚未覆盖：跨 scope 合并列表、按内容检索分页、批量导出或流式下载、列表级审计事件与性能基准；不改变 N2–N5 未完成状态。

### 8.1.42 列表读面一致收口批处理：世界筛选、场景分页与凭据/外部身份分页过滤（2026-12-26）

**背景与边界。** 连续补齐 F1 世界列表（§8.1.40）、F2 场景读面与认证运维面后，仍有一批零碎但影响产品可用性的列表缺口：世界列表不能按 `lifecycle`/创建者筛选，客户端只能翻页过滤；`GET /v1/cell/worlds/{world}/scenes` 无键集分页/筛选且超过 1024 个场景直接返回 `scene.read_limit_exceeded`；`GET /v1/auth/tokens` 与 `GET /v1/auth/external/identities` 在容量上限（65536）内一次性返回全部记录，缺少分页与状态/issuer 过滤。本批一次收口四个列表读面：复用既有领域/store/service/gateway/HTTP 分层与权限判定，只做读面过滤、键集分页与严格参数校验；不新增 schema/迁移（保持迁移 37）、DSN、权限位、后台任务或同步原语，不改变写入、权限、认证、吊销与既有响应字段语义（仅新增 `truncated`，场景列表由固定上界失败改为分页查询）。

**D-LIST-1：世界列表服务端过滤。** `WorldListRequest`/`ListWorldsRequest`/`CellWorldListRequest` 增加可选 `lifecycle`（`active|frozen|archived`）与 `created_by`（PrincipalId），服务层与 store 对非 nil `created_by` 及既有边界做 fail closed 校验（`world.invalid_command`）。`PostgresCellStore::list_worlds` 仍在单一只读快照与数据库当前时间内计算 owner 全权或活跃固定 revision 授权 OR 合并的有效权限，并在权限过滤子查询内追加 `($8::text IS NULL OR w.lifecycle::text = $8)` 与 `($9::bytea IS NULL OR w.created_by = $9::bytea)`；过滤先于 `world_id` 键集与 `limit+1` lookahead，故分页与 `truncated` 语义只作用于过滤后的可见结果。HTTP `GET /v1/cell/worlds` 新增 query `lifecycle` 与 `created_by`（非 nil ULID；空/超长/非可见 ASCII/非法值均 400 `validation_failed`）。

**D-LIST-2：场景列表有界键集分页与 lifecycle 过滤。** 新增 `default_scene_list_limit=64`、`max_scene_list_limit=1024`（等于既有 `max_scene_list_rows`）与 `scene::ScenePage{scenes, truncated}`；`scene::SceneListRequest{world, reader, limit, after_scene?, lifecycle?}` 取代原 `(world, reader)` 签名，`SceneStore::list_scenes`、`CellService::list_scenes`、`CellGateway::list_scenes` 与 `CellServiceGateway` 统一返回页对象；服务层校验非法请求返回 `cell.invalid_command`。PG 单只读快照 SQL 追加 `($3::bytea IS NULL OR scene_id > $3::bytea)`、`($4::text IS NULL OR lifecycle::text = $4)` 与 `ORDER BY scene_id LIMIT $5`（`limit+1` lookahead），超出上界或游标未严格前进按 `cell.storage_corrupt` fail closed；HTTP `GET /v1/cell/worlds/{world}/scenes` 支持 `limit` 1..1024（缺省 64）、非 nil ULID `after_scene`、`lifecycle`，响应 `{world, scenes, truncated}`。原有超过 1024 场景的硬失败路径改为分页返回，不再以 `scene.read_limit_exceeded` 拒绝合法列表。

**D-LIST-3：凭据运维列表分页与状态过滤。** 新增 `default_credential_list_limit=64`/`max_credential_list_limit=256`；`GET /v1/auth/tokens` 仍仅 Owner 人类令牌，保持永不回显明文与摘要升序，新增 `limit`（1..256）、`after_digest`（64 位十六进制、非 nil SHA-256 摘要，按摘要严格升序键集）与 `state=active|expired|revoked|all`（缺省 `all`；状态复用 `revoked()` 优先于 `expired(now)` 的既有分类）。响应 `{count, tokens, truncated}`，`count` 为当前页行数；非法 limit/state/摘要或空值均 400 `validation_failed`，容量与持久化契约不变。

**D-LIST-4：外部身份管理列表分页与 issuer 过滤。** 新增 `default_external_identity_list_limit=64`/`max_external_identity_list_limit=256`；`GET /v1/auth/external/identities` 仍仅 Owner 人类令牌且不回显密钥，在 `(issuer, subject)` 已排序快照上支持 `limit`（1..256）、`issuer` 精确过滤（合法 issuer 语法）与 `(after_issuer, after_subject)` 键集游标（两半必须同时出现，值分别通过 `valid_external_issuer`/`valid_external_subject`，条目需严格大于游标对）。响应 `{count, identities, truncated}`；非法/缺失游标半或非法值 400 `validation_failed`。

**D-LIST-5：原始查询参数严格解析。** `server.cpp` 新增 `raw_query_param(query, key, max_len)`（不 percent-decode，仅接受 1..max_len 可见 ASCII 0x21..0x7E；出现但为空/超长/含空白或控制字符时返回 present-but-invalid）、`parse_u64_text` 与 `parse_lifecycle_param_text`。新增参数（含 `lifecycle`、`created_by`、`after_scene`、`after_digest`、`state`、`issuer`、`after_issuer`、`after_subject`）均按此 fail closed 返回 400，不再把非法值静默当作缺省；既有 `limit` 整数解析与既有路由行为保持不变。

**验收（2026-12-26，`53b4503`）。** 世界 PG 用例扩展 lifecycle/created_by 过滤组合（archived/active/frozen、按创建者命中/不命中、过滤后分页 lookahead 与游标、nil creator 校验）；世界 HTTP 用例新增非法/空 lifecycle 与非法/零 created_by 400 以及过滤结果断言。场景 PG 用例新增 `Scene PG lists scenes with bounded keyset pages and lifecycle filters`（四场景含 frozen/archived、limit 1/2 行走与末页空页、lifecycle 过滤与过滤后分页、权限拒绝、非法请求 `cell.invalid_command`），原列表断言适配页对象；场景 HTTP 用例新增 `Scene PG HTTP lists scenes with bounded keyset pages and lifecycle filters`（非法 limit/after_scene/lifecycle 400、分页与过滤组合、scope 与 outsider 拒绝）。认证生命周期用例新增凭据 `limit/after_digest/state` 分页/过滤与非法参数 400、以及外部身份 `limit/issuer/(after_issuer,after_subject)` 分页/过滤/游标与非法参数 400。定向：`[integration][cell_pg][world]` 8/2803、`[integration][api][cell][world]` 3/1154、`[integration][cell_pg][scene]` 7/2253、`[integration][api][cell][scene]` 11/4451、`[golden][api][lifecycle]` 10/601、`[gate]` 7/4643；完整 Release CTest **18/18**（213.21 s，`oly.pg` 139.58 s；三项 PG DSN 显式指向专用回环库）；全树 Release build 收敛（`--check` 通过）；最终构建上重跑脚本门禁：运行角色 7/7（12.91 s）、逻辑恢复 9/9（22.29 s，迁移 1–37）、`test_provision_cli.py` 1/1（10.35 s）、双角色部署冒烟 3/3（10.04 s）、`test_build.py` 28/28（0.35 s）。无 schema/迁移（保持迁移 37）、无新 DSN、无新同步原语登记。尚未覆盖：世界角色/授权的有界分页、场景参与者/在场/访客列表分页、跨 scope 合并列表、按名称/内容搜索与性能基准；不改变 N1–N5 未完成状态。

生产入口与 demo/test 装配分开。固定开发令牌、示例世界、假 provider 只能显式启用；凭据验证具有效期、撤销/失效和外部身份映射。需要的 provider 或隔离后端缺失时启动失败或明确关闭能力，不静默伪造成功。功能开关、预算禁用及配置来源可查询，配置非法不静默回默认值。

当前实现（§8.1.27–§8.1.42）：`oly-server` 默认即生产模式，强制显式平台 Owner、引导令牌文件、真实模型 provider 与 Cell PostgreSQL 后端；demo 仅在 `--demo`/`OLY_DEMO=1` 时安装固定身份、示例世界与开发令牌。API 凭据已具备 SHA-256 摘要持久化、TTL 过期、Owner 列表/按摘要撤销与自撤销，重启后仍可解析；外部身份已具备 `(issuer,subject)→人类主体` 持久绑定、Owner 管理/自动发放人类主体、HS256 与 RS256/ES256 断言校验、一次性 jti 重放拒绝、`POST /v1/auth/external/exchange` 兑换普通用户令牌，非对称公钥可来自内联或文件 JWKS 且配置/JWKS 文件支持原子热重载（§8.1.31）；正式双角色部署与连接冒烟已验证（管理角色迁移/发放 + 最少权限运行组角色 + 独立 LOGIN 的 `oly-server`/`oly-task-worker` 进程完成文本任务闭环与重启持久，§8.1.30）；单节点双进程生命周期由 `oly-supervisor` 统一托管（启动序 worker→server、停机序 server→worker、指数退避重启、崩溃循环与配置拒绝 fail-fast、优雅停机宽限与强杀收束，§8.1.32）；远程 OIDC discovery/JWKS 自动抓取与周期刷新已由配置版本 3 与 `ExternalIssuerRing` 接线（§8.1.33）；F5++++++ 导演自治执行闭环已把 turn 意图账本经持久纯文本模型任务与 CAS 检查点接到时间线推进、游标 ack 与失败驻留/显式重试（§8.1.34，显式 `OLY_AUTONOMY_*` 装配），新会话现默认暂停自治，必须显式 `director.resume` 才授权模型任务与预算消耗（§8.1.35）；OIDC 授权码登录（配置版本 4 `oidc_client`、discovery 端点/PKCE/认证方式校验、`POST /v1/auth/external/authorize|complete`、一次性 state+nonce+PKCE S256、有界换 token 与 RS256/ES256 ID Token 校验、`oidc_io` 线程预算与登录指标）已由 §8.1.36 接入；F5++++++ 自治步骤 prompt 已接入同作用域 F3 记忆召回（§8.1.37，`OLY_AUTONOMY_RECALL_LIMIT` 默认 4/0..8，召回失败降级可见但不阻塞步骤）；自治步骤已提交输出在推进时间线/ack 前以确定性身份回写为同作用域 F3 episode 记忆（§8.1.38，`OLY_AUTONOMY_MEMORY_WRITEBACK` 默认开，瞬时写失败保持步骤 pending 不丢输出）；导演注入转记忆已具备按显式 actor 装配的后台自动对账 worker 与 `OLY_DIRECTOR_MEMORY_RECONCILE_*` 严格配置、就绪探针、指标与 `director_memory_worker` 线程预算行（§8.1.39，默认关闭、无新 schema）；F1 世界读面已补齐权限过滤的 `GET /v1/cell/worlds` 有界键集列表（§8.1.40，无 canon/owners、不泄露不可读世界）；F3 记忆读面已补齐精确 scope 的 `GET /v1/cell/worlds/{world}/memories` 有界键集列表（§8.1.41，默认 live 集、kind/state/retention 过滤、不跨 scope）；列表读面批处理补齐世界列表 `lifecycle`/`created_by` 服务端过滤、场景列表有界键集分页与 `lifecycle` 过滤、凭据列表 `limit/after_digest/state` 与外部身份列表 `limit/issuer/(after_issuer,after_subject)` 分页过滤（§8.1.42，无新 schema）；OS 服务封装（systemd/Windows 服务）/服务发现/多节点编排及多实例共享登录台账仍待后续。

配置解析和全量校验先于发布，形成单一不可变 revision。期望修订、发布与各域 applied revision 分开；失败无部分偷偷生效。无法跨域瞬时原子切换时使用显式 prepare/activate 和生效边界，客户端可以查询进度及失败；安全规则在各权威写入点验证版本，不要求唤醒全部休眠世界。审计保留变更摘要与来源，避免泄露凭据。

#### 受控权威发放

`705a036` 的 `provision_authority` 与 `1b1c91f` 的严格 CLI 是 schema5 发放基线，专项验收见 09。受理账户发放沿用同一事务与 CLI，专项验收见 09。[README 发放示例](../README.md#受控权威发放) 使用 JSON schema 1。

- **输入与版本**。必填 `quotas` 按 `(principal, unit)` 唯一，可选 `admission_accounts` 按完整非 nil `principal` 唯一。两组各最多 64 项，可包含同一主体。受理上限 `max_pending` 是非负 int64，零表示不允许新增计量占用。省略受理数组与 `[]` 等价，仍兼容数据库 schema5。非空要求 schema12，即使未开启严格受理模式也要检查迁移 0012 记录、账户保护触发器、回执的布尔列 `admission_metered` 及两个计量触发器。检查发现条件不满足时返回 `cell.schema_upgrade_required`。
- **身份与摘要**。`authority_provisions` 按 `(tenant_id, partition_id, command_id)` 持久记录发放摘要。存储端重新计算 v1 SHA-256 摘要。受理数组为空时编码仍止于费用额度，旧摘要逐字节不变。非空时追加域标识 `oly.authority.admission_accounts.v1`、条数及按完整主体 ID 排序的 `(principal, max_pending)`，保留上限的全部 64 位。任一账户显式指定 `max_pending_bytes` 时，要求 schema14，校验字节列和四个输入触发器。摘要追加 `oly.authority.admission_bytes.v1`、显式项数及按主体排序的 `(principal, max_pending_bytes)`。省略不改变历史摘要，也不要求已存在的账户取消字节限制。显式零值参与摘要和精确核对。重排不影响摘要。摘要比对先于 schema12 检查，因此即使在 schema5 上给旧命令追加受理账户，也优先返回 `cell.identity_conflict`。签发者指纹由实际密钥材料计算，旧 NULL 指纹仍按 `cell.issuer_unverified` 拒绝。
- **原子性与重放**。发放记录、分区归属、签发者、费用账户与受理账户共用一个事务，任一冲突回滚本次全部写入。新命令按 `(tenant_id, partition_id, principal_id)` 创建缺失的受理账户，初始 `pending` 与 `pending_bytes` 为 0。已有账户必须匹配 `max_pending`，显式 `max_pending_bytes` 必须精确匹配，省略则该账户保留原字节上限。同身份同摘要重放仍核对所列账户，缺行不补建。上限不符或重放缺行均返回 `cell.admission_quota_conflict`。新命令和重放均不重置 `pending`、`pending_bytes`、`used_amount` 或 `reserved_amount`。提交结果未知时按原命令、完整请求与原密钥材料核对。

该接口只创建或核对所列账户，不调额、不删除、不解除已有 `retired` 标记、不追溯计量旧回执；解冻或调额必须通过 schema 2 重配。迁移 0015 增加受控在线重配：`oly-provision` 接受 `schema: 2`（`tenant/partition/command/changes`），每项显式给出新限额、字节上限（`null` 为无上限）、`retired` 及三项 `expected_*` 当前值；`admission_account_commands` 与账户更新同事务记录命令摘要，精确重放只返回成功记录而不重查后续变更，同键改参数冲突。新限额不得低于当前 `pending`/`pending_bytes`；`retired` 拒绝新的计量受理但仍归还既有命令的占用，不删除账户或重置计数。数据库触发器 `account_admission` 在插入分支排除退役账户。schema14 增加分区内待处理输入字节预算。数据库在新计量回执上将 `admission_bytes` 初始化为零。每条实际插入的 inbox 和任务记录按 `octet_length(canonical_input)` 与 `octet_length(input)` 分别累加，任务只在来源回执尚未终态时计量。首次终态按已保存的字节数同时释放账户条数和字节。旧回执保留 NULL，只释放原先计入的条数。超额触发 `cell.admission_quota_exhausted`，整个事务回滚。备份恢复时按完整账户键核对两项总量，再从实际输入核对每条未终态回执。schema 3 的 `oly-provision` 只读审计按 `(tenant, partition)` 在单个 SQL 快照内核对账户条数/字节与未终态回执及实际输入字节，并报告 0014 前仅计条数的待处理、未计量历史积压、已超过执行期限的待处理数和三类漂移计数；仅输出聚合值，不输出主体/命令身份，漂移退出码 5，不执行取消或自动收束。迁移 0034 的 `schema: 4` 在显式命令下进行有界遗留无期限积压排空（仅终结无证据命令，见 §8.1.22）。预算不涵盖历史保留、派生任务、结果、索引、WAL 或跨分区总量。`scripts/provision_postgres_runtime_role.py` 可为迁移 37 数据库发放受限 NOLOGIN 运行组角色（全表 SELECT/INSERT/UPDATE、管理表只读、仅 `world_owners` 与 `scene_presence` 允许 DELETE 以支持 owner 移除及场景离开删除在场行，无 DDL/TRUNCATE/REFERENCES/TRIGGER/WITH GRANT OPTION，执行时撤销 PUBLIC schema/表/函数/序列权限）；运行角色另通过 `partition_share_lock`（SECURITY DEFINER）取得分区共享行锁能力，`partitions`/`identity_issuers` 等管理表仍无 DML 授权。管理操作与迁移仍须独立管理角色；管理角色与运行/登录角色的双角色部署与连接冒烟已由 `scripts/test_two_role_deployment.py` 验证（§8.1.30），生产入口已具备显式安全引导（§8.1.27）；单节点进程监督由 `oly-supervisor` 提供（§8.1.32），OS 服务封装（systemd/Windows 服务）、服务发现与多节点生产部署仍待后续。

schema 0016 为到期命令扫描建立 accepted/running partial index。`CommandExpiryStore::expire_due_commands` 以数据库时钟和有限 limit 收束已过期且无 attempt/journal/候选/outbox 证据的命令：批次先按确定键序锁定 stream/receipt，再按全局排序的 `(tenant, partition, principal, unit)` 预锁全部 quota accounts，逐命令按 reservation→task 锁序检查。无证据时原子将回执与 inbox 置为 `failed`、`result_code=deadline_exceeded`，ready/claimed 且当前 generation/attempt 无 attempt 的任务转 terminal，释放属于该命令待处理任务的 `reserved` 票据并通过正常触发器释放受理条数/字节；有证据命令仅设置 `reconciliation_pending=true` 供显式对账，不伪造终态/GC、不释放票据；生命周期非 active 与 hold 被跳过。重试幂等，COMMIT 丢失以 `CommandExpiryUnknown` 保留未知语义。`TaskStorageWorkerOptions` 的期限收束默认关闭，启用时由存储车道按 `expiry_interval` 节流调用并限制批量；`Unknown`/`NotCommitted` 只计数并重试，不使 worker 假死或失败；`oly-task-worker` 正式入口已默认启用期限收束，运营告警仍需装配。独立 `oly-task-worker` 正式进程提供 strict 环境配置、真实 `HttpLLMProvider`（无 FakeProvider 降级）、单独存储车道的 `TextTaskExecutor`/`TextTaskRevalidator`、journal/candidate/successor 默认要求、默认开启期限收束与有界信号停机；它不输出凭据/异常细节，配置非法退出 2、运行时/停机失败退出 1；可选 `OLY_TASK_SPOOL_DIR` + `OLY_TASK_STORE_NAMESPACE`（及可选 `OLY_TASK_HANDOFF_ID`）组启用 `TaskStorageHost`/`TaskHandoffSpool` 持久停机报告发布，缺项/非法值 fail closed，发布未确认时保留所有权并由 slot fail-stop；其进程启停与重启由 `oly-supervisor` 托管（§8.1.32），该入口不代理其运营 HTTP 面，宿主持久 handoff 消费仍未接线。

### 8.3 服务生命周期与观测

服务具备 `Created → Recovering → Ready → Draining → Stopped` 及 Failed 状态。启动每一步可回滚，部分绑定成功不等于 Ready；重试检查完整状态。停机先撤 readiness、停止新受理，再在期限内收束提交/任务/通知，最后关闭执行域；返回已完成与待恢复工作，不将 writer 排空等价于业务收束。

liveness、readiness 与管理诊断分开，暴露持久级别、写权、恢复状态和降级原因。指标至少包括 offered/admitted/terminal、各阶段等待/延迟、在途字节/额度、拒绝原因、事务/刷盘、复制与确认水位、任务滞后、配置生效、备份年龄和 drain 时长。trace 关联命令、流、任务、迁移及配置修订；不把高基数实体 ID 直接做通用指标标签。当前实现（§8.1.24–§8.1.34）：`oly-server` 暴露 `GET /v1/metrics`（含后台 worker（预算到期、权益对账、自治执行器）诊断计数与降级读数、`oly_http_request_duration_seconds`、worker tick 耗时直方图、`oly_api_credentials*` 凭据生命周期 gauge 与 `oly_api_external_identities`/`oly_auth_external_exchange_*_total`/`oly_auth_external_issuer_reload*_total`/`oly_auth_external_oidc_refresh*_total` 外部身份读数）；`oly-task-worker` 在显式配置 `OLY_TASK_OPS_PORT` 后暴露 `/health/live`、`/health/ready` 与 `/metrics`（含 `oly_task_worker_pump_duration_seconds`）。正式双角色部署冒烟（§8.1.30）验证两进程在同一受限运行角色与共享 PostgreSQL 上完成文本任务闭环及重启持久；`oly-supervisor`（§8.1.32）托管两进程的启动序、异常重启、崩溃循环与有序优雅停机（server→worker），但两次级进程仍各自暴露健康/就绪/指标；指标/Liveness/Readiness 之外的外部抓取聚合、追踪导出与告警路由仍待接线。

### 8.4 逻辑恢复边界（已验证）

`7df20d6` 已提交只读 exported snapshot + custom dump + UUID 新库恢复工具，校验全部行、完整 PK、行数/hash、schema 与 sequence；migration 1–5 的 14 张非空表及独立 sequence fixture 已验证，证据见 09、操作见 README。运行前停止写入与 DDL；不覆盖 HA/PITR、外部 keyring、ownership/role grants 或 cluster-global 对象，不完成 N4/N5。

## 9. 验证、容量与发布顺序

### 9.1 契约到验收

| 契约 | 必须能击穿错误实现的验收 |
|---|---|
| C-ID / C-AUTH | 哈希/前缀碰撞不混淆实体；权限/额度并发变化不能越过提交检查；撤权屏障后无旧许可新披露 |
| C-COMMIT / C-RECEIPT | 受理、写入、提交、回复各边界退出/断连；同键同摘要复用、异摘要拒绝；未知可核对；过期跨重启不重新计时或重执行；身份到期不清理未收束工作；累计命令超过旧 4096 上限仍可工作 |
| C-RECOVER | 长历史、损坏缓存、缺归档、超预算、schema 升级；合法基线加有限尾部恢复，前台不全史物化；GC 后仍能恢复所有保留承诺 |
| C-RUN / C-BUDGET | 驱逐不丢唤醒；固定活跃数增加休眠总量不增加每轮全表工作；磁盘降速后 RSS/在途字节到预算平台；热流/后台/控制工作有公平性 |
| C-EFFECT | 派发前后退出、迟到结果、取消与重复投递；无幂等能力不盲重送，票据只结算一次，unknown 可追踪 |
| C-READ | min_seq 未追平/重建/超保留时不得伪造成功；补发与实时切换、通知丢失、慢消费者、历史超保留；游标不越过尚未发送数据，不伪造完整历史 |
| C-MOVE | 目标半导入、回复丢失、源封口后退出、陈旧路由、旧主复活、旧 worker 继续外拨；每阶段重试可收束，旧 epoch 成功提交为零，迁移不盲重送未知效果 |
| C-OPS / C-EVOLVE | 启动任一步失败不报告 Ready；非法混合配置零部分发布；停机限时且工作可恢复；备份恢复和离线迁移核对业务语义 |

发布检查缺少测试框架或测试未注册必须失败；不能以无测试成功构建作为验收。静态扫描可检查依赖和危险调用位置，不以文件名、锁名白名单或 include 文本宣称实际接线。测试覆盖真实异步生产路径；模型/故障测试与小规模实现验证互补，不只保留同步替身。

### 9.2 规模与选型测量

1k / 10k / 100k 目录梯度分别控制活跃比例、历史长度、到达率、订阅、负载、倾斜和 provider 延迟。使用开放环，记录 offered/admitted/committed/projected、终态守恒、p50/p99/p99.9、拒绝率、CPU、内存、句柄、在途字节与恢复耗时。报告硬件、构建、连接复用和持久级别；相同正确性等级下比较，不能用丢弃或弱同步换数字。

首条消息链路以 1 KiB 载荷、模型旁路、复用连接、开放环 1,000 命令/s 为**初始实验配置**，确认 p99 ≤ 50 ms 为待验证参考目标；在可持续报价下核对全部受理终态和无持续队列增长。正式门槛从重复 Release 基线冻结，不将参考数值作为现有 SLA。增加休眠量不得引入每世界专属常开句柄或全表调度；长历史、扇出、慢磁盘和恢复干扰独立测量。

生产存储首个候选为 PostgreSQL 17+，验证完整事务、查询、恢复、维护和 HA 成本。原生分区日志仅在相同功能/故障模型下实测有收益，且有维护责任与退出方案时成为替换候选；不同时发展三套生产写协议。不预先规定 io_uring、无锁算法、固定核亲和或多进程一定更快。

### 9.3 发布依赖

按 [当前路线图](08-development-roadmap.md) 的 N0–N5 推进：契约/schema → 单 Cell 事务切片 → 查询/冷热执行/任务 → 记忆与业务迁移 → HA/跨 Cell → 旧路径退出。第一切片只需覆盖创建世界、成员、消息、回执、历史分页和 WS 续传，不等待所有生态功能。

旧数据转换在隔离目录离线执行，按完整身份、逐流事实、ACL、回执、任务、账本和人工覆盖校验。切换先封旧写权，再启新权威；不让新旧双方同时执行外部效果。回切尊重新系统已确认事实，不能直接换回旧二进制并丢掉新增状态。删除旧模式须有可核对的迁移结果和保留范围。

## 10. 决策状态与变更规则

| 项目 | 本次决定 | 当前证据与尚需实现或验证 |
|---|---|---|
| 权威与执行 | 分区事务、稳定虚拟分区、可驱逐执行缓存 | N0 已完成；N1 CellService/HTTP/WS 纵向切片已验收；dispatch/runner、scoped recovery slot 预留与持久恢复已提交，`e569a84` 已提交独立 TaskStorageWorker 与 owned handoff；生产模型任务接线、冷热执行/驱逐与公平性仍待做，N2 整体未完成 |
| 存储 | PostgreSQL 为首个生产候选；原生布局退出多套生产协议竞争 | 真实事务、genesis、TaskStore、逐查询 deadline 与固定事务连接池已验收；`e5143c9` 启动 pool/query 配置编译及 24 项实际启动边界通过；query 与等槽独立计时，不保证整笔事务期限；同语义基准、容量与最终选型待验证 |
| HA | 复用成熟存储/HA；停止扩张现有自研 quorum | 确认级别、证据方式、fencing 与接管演练未完成；当前适配器仅声明 `local_flush`，N4 未完成 |
| 回执与任务 | 持久有效期身份、窗口索引和可恢复外部任务 | `9bc3b62` 已提交 0002/0003、intent/sent/unknown 与 runner，`8cc9398` 补齐 scoped recovery slot；`f98744d` 已提交恢复扫描、epoch recovery 和 0004 索引，当前 epoch 可发现旧 owner claim。recover 校验完整 scope/attempt/generation、ACTIVE epoch 与 DB clock；runner 本地过期 active 轮询与持久扫描交替优先，共享 `max_recoveries_per_pump`，每 pump 至多 1 次 scan 加预算次数 recover，保护 `pending_result`，terminal 取消后移除 active。定向 26 个用例/2632 条断言通过，含 scope 与真实 PG 扫描前/后并发恢复；`0bf7db9` 的 0006 结果持久化/业务再验证已提交验收，0007 immutable candidate、安装原子关联及 positive 确认组件已验收（见 §6.2），默认关闭。精确 lookup 与 journal-only 恢复已由 `8ef6df3` 验收，永久安装栅栏已由 `0747b2a` 验收；仅不支持 lookup 的适配器继续保守阻塞，successor 仍缺；unknown 对账、费用结算与旧回执生命周期迁移仍待做 |
| N1 对外装配 | REST 创建流、消息、成员 ACL 变更、历史/权威/回执查询；WS `subscribe_cell` 按 `since` 补发→`sync`→实时 | fake 与真实 PostgreSQL HTTP/WS 的创建、重放、成员管理、撤权、分页、完整回执和重启续传已验证，含 read-bit、确认重放通知与大消息订阅回归；定向 40 个用例、35178 条断言通过；`705a036` 已提交 0005 原子发放，`1b1c91f` CLI 已编译验收；最小权限运行组角色发放脚本已通过真实 PostgreSQL 权限/拒绝测试，双角色部署与连接冒烟已由 §8.1.30（`b6ac348`）验收；生产部署和跨 Cell 路由仍待完成或验证 |
| 固定费用 / Quota 提交点 | 可信 operation 定价、费用摘要、完整命令 ticket，append/member 同 batch reserve+settle，纯文本任务可选 `text_task` 固定费用一次结算 | `f43d596` 已提交结算资源归属校验，`2a88f71` 已提交固定费用服务，`4571e0c` 已提交有界定价文件装配；genesis 不收费，未配置保留旧行为。`text_task` 在受理事务中预留 ticket，结果安装按终态结算/释放一次，无证据取消/到期收束释放本命令任务票据，有证据或 unknown 保留；回执重放不重复结算。commit 可在 admit accepted 后 quota_exhausted，不构成 admission quota；历史改价/开关/版本造成费用意图变化时同键 identity_conflict。account 为 tenant/partition/principal/unit；可变 token usage 计费、跨分区托管/划拨与外部未知效果对账仍待做 |
| 记忆与审阅 | 稳定身份、版本化人工覆盖与增量派生 | `52b441a` 已提交 scoped MemoryId 注册/legacy 映射，`89f8db4` 修复注册异常原子性（10 个用例/484 条断言）；`c0536b0` 已提交版本化审阅（11/638），两组件 21/1122。两者未接入旧 Store/View/runtime，不鉴权、不签名、不提交持久事实；N3 未完成 |
| 兼容 | 受测接口版本和离线转换；不长期双写 | 数据歧义处理、迁移工具和旧路径退出仍待做，N5 未完成 |

本批提交与验收证据统一见 [09 最新验证](09-continuous-development.md#最新验证)，不据局部通过扩大生产能力或阶段完成声明。 具体启用条件与历史证据见 09；通过不扩大生产装配、容量或 HA 保证。

契约调整需写明被替代编号、业务原因、故障/资源影响、schema/API 迁移和验收变化。性能实现可替换，持久承诺不能静默降低。待验证项在冻结前保持显式，不能用文档中的设计名称宣称实现已完成。
