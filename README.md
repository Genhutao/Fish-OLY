# OLY Persona · Fish-OLY

一个可以跨设备继续对话、管理原创角色和共同演绎故事的应用。Go 服务端保存每个账号的角色、聊天、记忆、剧情、动态、设置和订阅。浏览器、Windows、Linux 与 Android 客户端使用同一套界面和接口。

![月下庭院登录页](docs/screenshots/login.png)

## 从这里开始

已有构建产物时，只需在**服务器所在的机器**运行一个 `olyd`。服务默认仅在本机监听，首次启动在当前工作目录创建 `data/oly.db`。打开 [本机站点](http://127.0.0.1:8787) 创建账号。打开原生客户端前请确认站点可用。

| 用途 | Windows x64 | Linux x64 |
| --- | --- | --- |
| 运行含界面的服务端 | `.\bin\server\windows-amd64\olyd.exe` | `./bin/server/linux-amd64/olyd` |
| 显示客户端 | `.\bin\oly-persona.exe` | `./bin/oly-persona` 或安装 `bin/oly-persona_0.2.0_amd64.deb` |
| 连接另一台服务器 | `.\bin\oly-persona.exe -server https://oly.example.org` | `./bin/oly-persona -server https://oly.example.org` |

Android 调试包是 `bin/oly-persona-debug.apk`，默认访问设备自身的回环地址。USB 调试时在电脑运行 `adb reverse tcp:8787 tcp:8787`，再运行 `adb install -r bin/oly-persona-debug.apk`。正式客户端应指向已经部署的 HTTPS 站点。[各平台依赖、配址、构建与签名](docs/客户端构建与验证.md)

没有配置模型密钥时，页面标注演示模式，服务器返回示例回复。真实模型、GitHub 令牌和收款参数只在服务器上配置。项目不附带付费服务凭据。请先在独立测试数据库中完成验证。

## 从源码构建

仓库不跟踪编译产物。服务端需要 Go 1.26 或更新版本。前端使用 Node.js 22 和 pnpm 9.15.9。构建脚本会安装锁定的前端依赖、检查类型、构建页面，并将产物嵌入 Go 二进制。

**Windows PowerShell**

```powershell
.\scripts\server.ps1 -Target windows
.\bin\server\windows-amd64\olyd.exe
```

**Linux**

```bash
bash scripts/server.sh linux amd64
./bin/server/linux-amd64/olyd
```

两个脚本均可交叉编译。`-ReuseWeb` 或 `OLY_REUSE_WEB=1` 使用已生成的 `frontend/dist`，仅用于确认前端产物没有过期的情况。仓库根目录的 `build.ps1`、`build.sh` 用于生成各平台客户端。

完成两种服务端、三个客户端和 Debian 包的构建后，在仓库根目录运行 `python scripts/release.py --source` 可生成本地分发包和 `bin/release/SHA256SUMS.txt`。该选项将当前 Git 工作树中未忽略的项目源码一起打包，包括尚未提交的文件。分发前请核对清单。Windows 与 Linux 包均含独立的服务端和桌面客户端。Linux 在虚拟机中遇到渲染问题时可试用 `./oly-persona-software`。

## 能做什么

| 区域 | 主要操作 |
| --- | --- |
| 对话 | 角色单聊、表情和贴纸、多人群聊与剧本房间、流式回复、服务端历史搜索与上下文、跨端已读同步 |
| 角色 | 手动创建或模型提取、七维人格、记忆召回、编辑快照和回滚、技能与预设装配 |
| 世界 | 自动漫游、日记、场景状态、剧情分支和页内桌宠。服务器负责推进角色状态 |
| 社区 | 默认展示私人动态。另行发布到社区广场才对其他登录账号可见，支持点赞、评论、举报和管理审核 |
| 账号 | 修改资料、登录设备、一次性恢复码、数据导出、注销、额度与订阅订单 |
| 运营 | 账号检索和停用、站内公告、权益发放、计量、订单及审计。管理员必须由服务器运维人员授权 |

![桌面对话界面](docs/screenshots/chat.png)

## 运行边界

- 服务端独占业务状态。客户端仅保留交互需要的临时状态、静态资源缓存和 HttpOnly 会话。刷新会丢失未提交的草稿。用户主动导出的文件会保存在其选择的位置。
- 默认使用单个 Go 进程和本机 SQLite。消息按账号及会话归档。角色世界保留有限的对话上下文，冷历史按游标分页加载。多个服务进程不能共用一份数据库。
- 免费额度为每天 30 次，Plus 为每天 300 次。默认示例价格为 19.90 元人民币购买 30 天，额度每天 UTC 00:00 刷新。可按运营计划调整。模型示例也会经过额度结算，搜索和浏览不占额度。
- 没有配置支付适配器时不会开放在线支付。真实收款需要商户、渠道适配器及联调。版本不含实时音视频通话、设备麦克风采集和自动邮件找回。
- 旧版 Wails 的本机配置不会自动上传。请重新注册并在服务器配置模型。根目录 `p1` 至 `p8` 截图和早期架构草案仅供历史对照。

## 开发与验证

开发时打开两个终端，在仓库根目录运行 `go run .`，在 `frontend` 目录运行 `pnpm install --frozen-lockfile` 和 `pnpm run dev`。Vite 将 API 代理到本机 8787 端口。生产模式直接由服务端提供同源页面和 API。

```bash
go mod verify
go vet ./...
go test -count=1 ./...
cd frontend
pnpm install --frozen-lockfile
pnpm run schema
pnpm run typecheck
pnpm run build
pnpm exec playwright install chromium
OLY_E2E_BINARY=../bin/server/linux-amd64/olyd pnpm run test:e2e
```

最后一条命令适用于已构建 Linux 服务端的环境。Windows 下在 `frontend` 目录先设置 `$env:OLY_E2E_BINARY = (Resolve-Path ..\bin\server\windows-amd64\olyd.exe).Path`，再运行 `pnpm run test:e2e`。未提供该变量时，浏览器套件会跳过独立支付回调场景。

Playwright 默认启动隔离服务，使用测试账号和示例回复。`OLY_E2E_URL` 只接受回环测试地址，禁止指向含正式用户的数据库。持续回归可在仓库根目录运行 `OLY_SOAK=45m go test . -run '^TestSoak$' -timeout 55m -count=1 -v`。

## 文档

- [部署、HTTPS、管理员、备份及故障排查](docs/部署与运维.md)
- [计费规则和支付适配器](docs/计费与支付接入.md)
- [HTTP 契约与跨端同步](docs/接口契约与同步.md) · [OpenAPI](api/openapi.yaml)
- [桌面和 Android 构建](docs/客户端构建与验证.md)
- [接手记录](HANDOFF.md) · [本地验收记录](docs/验收报告.md)
