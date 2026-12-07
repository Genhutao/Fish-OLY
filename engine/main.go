package main

import (
	"context"
	"embed"
	"errors"
	"flag"
	"fmt"
	"io/fs"
	"log"
	"net/http"
	"os"
	"os/signal"
	"path/filepath"
	"strings"
	"syscall"
	"time"

	"oly/engine/eval"
	"oly/engine/memory"
	"oly/engine/runtime"
	"oly/engine/world"
)

// version 由构建脚本用 -ldflags "-X main.version=..." 注入，默认 dev。
var version = "dev"

// bootTime 供 health 报运行时长。
var bootTime = time.Now()

//go:embed web/admin
var webFS embed.FS

func main() {
	addr := flag.String("addr", "127.0.0.1:8787", "监听地址")
	data := flag.String("data", "data", "数据目录（每个用户一个子目录）")
	web := flag.String("web", "", "客户端构建产物目录（默认自动找）")
	tickStep := flag.Duration("tick-step", time.Minute, "1 tick = 多长真实时间（演示可设 1s）")
	autoTick := flag.Bool("auto-tick", true, "开调度协程（false 只手动推进）")
	mcpMode := flag.Bool("mcp", false, "以 MCP stdio 服务运行（stdin/stdout JSON-RPC，供 dsh 等 agent 调用）")
	evalDir := flag.String("eval", "", "跑 P0 评测集后退出（传 dataset 目录）")
	calibrate := flag.Bool("calibrate", false, "配合 -eval 扫 nearSim")
	flag.Parse()

	if *evalDir != "" {
		runEval(*evalDir, *calibrate)
		return
	}

	absData, err := filepath.Abs(*data)
	if err != nil {
		log.Fatalf("数据目录路径不合法: %v", err)
	}
	*data = absData // 之后无论从哪个工作目录启动，都读写同一个数据目录
	ensureDir(*data)
	reg := newUserRegistry(*data)
	reg.EnsureDefault()

	// MCP stdio 模式：不监听 HTTP、不跑备份循环，stdout 只走 JSON-RPC 协议。
	if *mcpMode {
		sets := loadServerSettings(filepath.Join(*data, "server.json"), *autoTick)
		sc := world.NewScheduler(*data, *tickStep)
		sets.apply(sc)
		client := runtime.NewClient(*data)
		pm := newPluginManager(*data)
		defer pm.Close()
		ms := newMCPServer(*data, sc, reg, runtimeClient{c: client, plugins: pm}, version)
		log.Printf("OLY 世界引擎 %s · MCP stdio · data=%s · DSH 插件=%s", version, *data, pluginBootLabel(pm))
		go pm.Prewarm()
		err := ms.Serve(os.Stdin, os.Stdout)
		sc.Shutdown()
		if err != nil {
			log.Fatalf("MCP 退出: %v", err)
		}
		return
	}

	// server 设置：server.json 缺失时以 -auto-tick 作自动刷新的首次默认值落盘。
	sets := loadServerSettings(filepath.Join(*data, "server.json"), *autoTick)
	sc := world.NewScheduler(*data, *tickStep)
	sets.apply(sc)

	client := runtime.NewClient(*data)
	pm := newPluginManager(*data)
	defer pm.Close()
	sc.SetGenerator(runtimeClient{c: client, plugins: pm})
	st := sets.Get()
	log.Printf("model=%s · tick-step=%s · 自动刷新=%v(%ds, 单次限%d tick) · 备份=%v(%dh×%d轮) · 每日事件上限=%d",
		client.Label(), *tickStep, st.AutoRefresh.Enabled, st.AutoRefresh.IntervalSec, st.AutoRefresh.MaxTicks,
		st.Backup.Enabled, st.Backup.Hours, st.Backup.Keep, st.DailyEventCap)

	// 迁移：旧单世界数据在 data/ 根上（events.jsonl），搬到 default/ 下。
	migrateLegacyWorld(*data)

	auth, bootstrapped, err := newAdminStore(*data)
	if err != nil {
		log.Fatalf("初始化管理台账号失败: %v", err)
	}
	if bootstrapped {
		if _, err := reg.Create("admin"); err != nil {
			log.Fatalf("创建默认管理员用户失败: %v", err)
		}
		log.Printf("默认管理员：admin / admin（首次登录必须修改密码）")
	}

	s := &server{
		sc: sc, gen: runtimeClient{c: client, plugins: pm}, reg: reg, data: *data,
		settings: sets, auth: auth, plugins: pm,
		stopBackup: make(chan struct{}), backupDone: make(chan struct{}),
		closing: make(chan struct{}),
	}
	mux := http.NewServeMux()
	s.register(mux)
	go s.backupLoop()
	go pm.Prewarm()
	log.Printf("DSH 插件兼容层: %s", pluginBootLabel(pm))

	// 管理台永远走内嵌副本：client/dist 存在时也不能被 SPA 回落盖掉。
	sub, err := fs.Sub(webFS, "web/admin")
	if err != nil {
		log.Fatalf("内嵌管理台损坏: %v", err)
	}
	mux.Handle("/admin/", http.StripPrefix("/admin/", http.FileServer(http.FS(sub))))
	mux.HandleFunc("/admin", func(w http.ResponseWriter, r *http.Request) {
		http.Redirect(w, r, "/admin/", http.StatusTemporaryRedirect)
	})

	webDir := resolveWeb(*web)
	if webDir != "" {
		mux.Handle("/", spa(webDir))
		log.Printf("前端: %s（管理台: /admin/）", webDir)
	} else {
		mux.HandleFunc("/", func(w http.ResponseWriter, r *http.Request) {
			if r.URL.Path == "/" {
				http.Redirect(w, r, "/admin/", http.StatusTemporaryRedirect)
				return
			}
			http.NotFound(w, r)
		})
		log.Printf("前端: 内嵌管理台（client/dist 还没构建）")
	}

	log.Printf("OLY 世界引擎 %s（多用户） → http://%s · data=%s", version, *addr, *data)
	srv := &http.Server{
		Addr:              *addr,
		Handler:           withCORS(withRecovery(s.withAdminAuth(withBodyLimit(mux, 8<<20)))),
		ReadHeaderTimeout: 10 * time.Second,
		IdleTimeout:       120 * time.Second,
	}

	// SIGINT / SIGTERM：先停接收请求，再停后台协程，最后关事件日志。
	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()
	srv.RegisterOnShutdown(func() { close(s.closing) }) // SSE 长连接主动退出
	shutdownDone := make(chan struct{})
	go func() {
		defer close(shutdownDone)
		<-ctx.Done()
		log.Printf("收到退出信号，停止接收新请求…")
		// 用户对话最长 45s，给足宽限；SSE 由 closing 信号立即断开。
		shutCtx, cancel := context.WithTimeout(context.Background(), 50*time.Second)
		defer cancel()
		if err := srv.Shutdown(shutCtx); err != nil {
			log.Printf("HTTP 收尾超时，强制断开: %v", err)
			_ = srv.Close()
		}
	}()

	if err := srv.ListenAndServe(); err != nil && !errors.Is(err, http.ErrServerClosed) {
		log.Fatal(err)
	}
	<-shutdownDone // 等 Shutdown 真正返回，别让进程提前退出掐断在途请求
	if s.stopBackground() {
		sc.Shutdown()
	} else {
		log.Printf("后台备份未结束，跳过关闭事件日志（进程退出兜底）")
	}
	log.Printf("已退出")
}

// migrateLegacyWorld 把 v1 单世界布局（data/events.jsonl）搬进 default 用户目录。
func migrateLegacyWorld(data string) {
	old := filepath.Join(data, "events.jsonl")
	newDir := filepath.Join(data, "default")
	if _, err := os.Stat(old); err != nil {
		return
	}
	if _, err := os.Stat(filepath.Join(newDir, "events.jsonl")); err == nil {
		return // 已经迁移过
	}
	if err := os.MkdirAll(newDir, 0o755); err != nil {
		return
	}
	for _, name := range []string{"events.jsonl", "memory.json"} {
		if err := os.Rename(filepath.Join(data, name), filepath.Join(newDir, name)); err != nil {
			log.Printf("迁移 %s 失败: %v", name, err)
		}
	}
	log.Printf("旧世界数据已迁移到 %s", newDir)
}

// resolveWeb 依次尝试显式路径、当前目录、可执行文件旁边。
func resolveWeb(explicit string) string {
	cands := []string{}
	if explicit != "" {
		cands = append(cands, explicit)
	}
	cands = append(cands, "client/dist", "../client/dist")
	if exe, err := os.Executable(); err == nil {
		base := filepath.Dir(exe)
		cands = append(cands, filepath.Join(base, "client", "dist"), filepath.Join(base, "..", "client", "dist"))
	}
	for _, c := range cands {
		if _, err := os.Stat(filepath.Join(c, "index.html")); err == nil {
			return c
		}
	}
	return ""
}

// spa 提供静态文件，并让未知路径回落到 index.html。
func spa(dir string) http.Handler {
	files := http.FileServer(http.Dir(dir))
	index := filepath.Join(dir, "index.html")
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if strings.HasPrefix(r.URL.Path, "/api/") {
			http.NotFound(w, r)
			return
		}
		clean := filepath.Clean("/" + r.URL.Path)
		full := filepath.Join(dir, clean)
		if rel, err := filepath.Rel(dir, full); err != nil || strings.HasPrefix(rel, "..") {
			http.NotFound(w, r)
			return
		}
		if st, err := os.Stat(full); err != nil || st.IsDir() {
			http.ServeFile(w, r, index)
			return
		}
		files.ServeHTTP(w, r)
	})
}

// runEval 是记忆内核的回归闸门：重建 60 条事实，跑 120 题。
func runEval(dir string, sweep bool) {
	facts, qs, err := eval.Load(dir)
	if err != nil {
		log.Fatalf("读取评测集失败: %v", err)
	}
	if sweep {
		for ns := 0.40; ns <= 0.701; ns += 0.02 {
			st := memory.NewStore()
			st.NearSim = ns
			eval.Seed(st, facts)
			rep := eval.Run(st, qs, 30, 5)
			fmt.Printf("nearSim=%.2f  %s  slots=%d\n", ns, rep, st.Stats().Slots)
		}
		return
	}
	st := memory.NewStore()
	eval.Seed(st, facts)
	rep := eval.Run(st, qs, 30, 5)
	fmt.Println(rep)
	fmt.Println(fmtStats(st.Stats()))
	for i, m := range rep.Misses {
		if i >= 8 {
			break
		}
		fmt.Println("  miss:", m)
	}
}

// ── 小工具 ───────────────────────────────────────────────────────────────

func ensureDir(p string) { _ = os.MkdirAll(p, 0o755) }

func fmtStats(st memory.Stats) string {
	return fmt.Sprintf("memory: {slots %d members %d active %d forgotten %d}",
		st.Slots, st.Members, st.Active, st.Forgotten)
}
