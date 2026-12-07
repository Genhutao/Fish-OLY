package main

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"log"
	"net/http"
	"runtime/debug"
	"strings"
	"sync"
	"time"

	"oly/engine/runtime"
	"oly/engine/world"
)

// runtimeClient 把 runtime.Client 包成 world.Generator。
// plugins 非空时，用户对话会先跑 DSH 插件的 agent/pre-step（记忆注入）
// 并把插件注册的工具交给模型网关。
type runtimeClient struct {
	c       *runtime.Client
	plugins *pluginManager
}

func (g runtimeClient) Reply(ctx context.Context, req world.GenerateRequest) (string, bool, error) {
	r := runtime.ReplyRequest{
		UserID:  req.UserID,
		Persona: req.Persona, Room: req.Room, System: req.System,
		MemBlock: req.MemBlock, History: req.History, UserText: req.UserText,
	}
	if g.plugins != nil && !req.Autonomous {
		prep, err := g.plugins.Prepare(ctx, req.UserID, req.Persona.ID, req.UserText)
		if err != nil {
			log.Printf("DSH 插件预处理失败（本轮降级为不使用插件）: %v", err)
		} else if !prep.Rejected {
			if len(prep.Sections) > 0 {
				parts := make([]string, 0, len(prep.Sections))
				for _, sec := range prep.Sections {
					if strings.TrimSpace(sec.Text) != "" {
						parts = append(parts, sec.Text)
					}
				}
				if len(parts) > 0 {
					if strings.TrimSpace(r.System) != "" {
						r.System += "\n\n"
					}
					r.System += strings.Join(parts, "\n\n")
				}
			}
			r.ExtraUser = prep.Injected
			if tools := g.plugins.ToolSpecs(); len(tools) > 0 {
				r.Tools = make([]runtime.ToolSpec, 0, len(tools))
				for _, t := range tools {
					r.Tools = append(r.Tools, runtime.ToolSpec{
						Name: t.Name, Description: t.Description, Parameters: t.Parameters,
					})
				}
				r.RunTool = g.plugins.RunTool
			}
		}
	}
	return g.c.Reply(ctx, r)
}
func (g runtimeClient) Label() string              { return g.c.Label() }
func (g runtimeClient) Real() bool                 { return g.c.Real() }
func (g runtimeClient) LabelFor(uid string) string { return g.c.LabelFor(uid) }
func (g runtimeClient) RealFor(uid string) bool    { return g.c.RealFor(uid) }

// server 挂所有路由。世界按用户隔离，路由都带 {uid}。
type server struct {
	sc         *world.Scheduler
	gen        runtimeClient
	reg        *userRegistry
	data       string
	settings   *settingsStore // server 设置（nil = 测试里未接设置页）
	auth       *adminStore    // 管理台账号体系（nil = 测试/嵌入场景不启用鉴权）
	plugins    *pluginManager // DSH 插件兼容层（nil = 测试/未启用）
	stopBackup chan struct{}  // 备份循环停机信号（main 里起循环才需要）
	backupDone chan struct{}  // 备份循环退出信号（main 里起循环才需要）
	closing    chan struct{}  // 收到停机信号后关闭，SSE 据此主动断开
	stopOnce   sync.Once      // close(stopBackup) 幂等
	backupMu   sync.Mutex     // 手动/自动备份串行化
}

// stopBackground 通知备份循环退出并等它收尾。返回 false 表示备份还在写数据，
// 调用方不能再关事件日志（交给进程退出兜底，避免写到一半的目录被截断）。
func (s *server) stopBackground() bool {
	if s.stopBackup != nil {
		s.stopOnce.Do(func() { close(s.stopBackup) })
	}
	if s.backupDone == nil {
		return true
	}
	select {
	case <-s.backupDone:
		return true
	case <-time.After(60 * time.Second):
		log.Printf("等待备份循环退出超时，跳过关闭事件日志")
		return false
	}
}

// runtimeClient / userRegistry 由 main.go 提供（见 main.go）。

func (s *server) register(mux *http.ServeMux) {
	// 用户管理
	mux.HandleFunc("GET /api/v1/users", s.users)
	mux.HandleFunc("POST /api/v1/users", s.createUser)

	// 每用户世界
	mux.HandleFunc("GET /api/v1/users/{uid}/state", s.state)
	mux.HandleFunc("GET /api/v1/users/{uid}/stream", s.stream)
	mux.HandleFunc("POST /api/v1/users/{uid}/tick", s.tick)
	mux.HandleFunc("POST /api/v1/users/{uid}/chat", s.chat)
	mux.HandleFunc("POST /api/v1/users/{uid}/scenes/{sid}/messages", s.sceneChat)
	mux.HandleFunc("GET /api/v1/users/{uid}/memory/search", s.search)
	mux.HandleFunc("POST /api/v1/users/{uid}/memory/forget", s.forget)
	mux.HandleFunc("POST /api/v1/users/{uid}/memory/revive", s.revive)
	mux.HandleFunc("POST /api/v1/users/{uid}/memory/consolidate", s.consolidate)

	// 人设卡库与每用户模型配置
	s.registerCardRoutes(mux)
	s.registerModelRoutes(mux)
	s.registerVisitRoutes(mux)

	// 管理面（web/admin）与 DSH 插件管理
	s.registerAdminAuthRoutes(mux)
	s.registerAdminRoutes(mux)
	s.registerPluginRoutes(mux)

	// 旧单世界别名 → 默认用户（迁移期兼容）
	mux.HandleFunc("GET /api/v1/state", s.legacyState)
	mux.HandleFunc("GET /api/v1/stream", s.legacyStream)
	mux.HandleFunc("POST /api/v1/tick", s.legacyTick)
	mux.HandleFunc("POST /api/v1/chat", s.legacyChat)
	mux.HandleFunc("GET /api/v1/health", s.health)
	mux.HandleFunc("GET /api/health", s.health)
}

var errUserNotFound = errors.New("用户不存在")

// world 只对真实存在的用户取世界。World 是懒建的，乱传 uid 会凭空播种，所以
// 普通 API 先过注册表；建用户（POST /users）自己负责先把目录建出来。
func (s *server) world(r *http.Request) (*world.UserWorld, error) {
	uid := r.PathValue("uid")
	if !s.reg.Has(uid) {
		return nil, errUserNotFound
	}
	return s.sc.World(uid)
}

func (s *server) defaultWorld() *world.UserWorld {
	w, _ := s.sc.World(s.reg.Default())
	return w
}

// ── 用户 ─────────────────────────────────────────────────────────────────

func (s *server) users(w http.ResponseWriter, r *http.Request) {
	type uv struct {
		ID    string `json:"id"`
		Tick  int    `json:"tick"`
		Day   int    `json:"day"`
		Model string `json:"model"`
	}
	out := []uv{}
	for _, uid := range s.reg.List() {
		u, err := s.sc.World(uid)
		if err != nil {
			continue
		}
		model := ""
		if u.Gen != nil {
			model = u.Gen.LabelFor(uid)
		}
		out = append(out, uv{ID: uid, Tick: u.St.Tick, Day: u.Day(), Model: model})
	}
	writeJSON(w, map[string]any{"users": out, "default": s.reg.Default()})
}

func (s *server) createUser(w http.ResponseWriter, r *http.Request) {
	var req struct {
		Name string `json:"name"`
	}
	if err := json.NewDecoder(r.Body).Decode(&req); err != nil || strings.TrimSpace(req.Name) == "" {
		writeError(w, http.StatusBadRequest, "bad request")
		return
	}
	uid, err := s.reg.Create(strings.TrimSpace(req.Name))
	if err != nil {
		writeError(w, http.StatusBadRequest, err.Error())
		return
	}
	s.sc.UnblockWorld(uid) // 同名用户被删过时解除禁入，允许重新播种
	if _, err := s.sc.World(uid); err != nil {
		writeError(w, http.StatusInternalServerError, err.Error())
		return
	}
	writeJSON(w, map[string]any{"ok": true, "id": uid})
}

// ── 读 ───────────────────────────────────────────────────────────────────

func (s *server) health(w http.ResponseWriter, r *http.Request) {
	writeJSON(w, map[string]any{
		"ok": true, "service": "oly-engine", "version": version, "model": s.gen.Label(),
		"users": len(s.reg.List()), "uptimeSec": int(time.Since(bootTime).Seconds()),
		"time": time.Now().Format(time.RFC3339),
	})
}

func (s *server) state(w http.ResponseWriter, r *http.Request) {
	u, err := s.world(r)
	if err != nil {
		writeError(w, http.StatusNotFound, err.Error())
		return
	}
	writeJSON(w, u.View())
}

// ── 写 ───────────────────────────────────────────────────────────────────

func (s *server) tick(w http.ResponseWriter, r *http.Request) {
	u, err := s.world(r)
	if err != nil {
		writeError(w, http.StatusNotFound, err.Error())
		return
	}
	u.TickOnce()
	writeJSON(w, u.View())
}

func (s *server) chat(w http.ResponseWriter, r *http.Request) {
	var req struct {
		PersonaID string `json:"personaId"`
		Text      string `json:"text"`
	}
	if err := json.NewDecoder(r.Body).Decode(&req); err != nil || strings.TrimSpace(req.Text) == "" {
		writeError(w, http.StatusBadRequest, "bad request")
		return
	}
	u, err := s.world(r)
	if err != nil {
		writeError(w, http.StatusNotFound, err.Error())
		return
	}
	ctx, cancel := context.WithTimeout(r.Context(), 45*time.Second)
	defer cancel()

	res := u.DMChat(ctx, req.PersonaID, req.Text)
	status := http.StatusOK
	if res.Error != "" {
		status = http.StatusBadGateway
	}
	writeJSONStatus(w, status, map[string]any{"result": res, "view": u.View()})
}

func (s *server) sceneChat(w http.ResponseWriter, r *http.Request) {
	var req struct {
		Text string `json:"text"`
	}
	if err := json.NewDecoder(r.Body).Decode(&req); err != nil || strings.TrimSpace(req.Text) == "" {
		writeError(w, http.StatusBadRequest, "bad request")
		return
	}
	u, err := s.world(r)
	if err != nil {
		writeError(w, http.StatusNotFound, err.Error())
		return
	}
	ctx, cancel := context.WithTimeout(r.Context(), 45*time.Second)
	defer cancel()

	res := u.SceneChat(ctx, r.PathValue("sid"), req.Text)
	status := http.StatusOK
	if res.Error != "" {
		status = http.StatusBadGateway
	}
	writeJSONStatus(w, status, map[string]any{"result": res, "view": u.View()})
}

// ── 记忆 ─────────────────────────────────────────────────────────────────

func (s *server) search(w http.ResponseWriter, r *http.Request) {
	u, err := s.world(r)
	if err != nil {
		writeError(w, http.StatusNotFound, err.Error())
		return
	}
	q := r.URL.Query().Get("q")
	pid := r.URL.Query().Get("personaId")
	k := 6
	fmt.Sscanf(r.URL.Query().Get("k"), "%d", &k)
	if pid == "" {
		if pids := u.St.OrderPersonaIDs(); len(pids) > 0 {
			pid = pids[0]
		}
	}
	writeJSON(w, map[string]any{"query": q, "personaId": pid, "hits": u.SearchMemory(pid, q, k)})
}

func (s *server) forget(w http.ResponseWriter, r *http.Request) {
	var req struct {
		MemberID string `json:"memberId"`
	}
	if err := json.NewDecoder(r.Body).Decode(&req); err != nil {
		writeError(w, http.StatusBadRequest, "bad request")
		return
	}
	u, err := s.world(r)
	if err != nil {
		writeError(w, http.StatusNotFound, err.Error())
		return
	}
	if err := u.Forget(req.MemberID); err != nil {
		writeError(w, http.StatusBadRequest, err.Error())
		return
	}
	writeJSON(w, map[string]any{"ok": true, "view": u.View()})
}

func (s *server) revive(w http.ResponseWriter, r *http.Request) {
	var req struct {
		MemberID string `json:"memberId"`
	}
	if err := json.NewDecoder(r.Body).Decode(&req); err != nil {
		writeError(w, http.StatusBadRequest, "bad request")
		return
	}
	u, err := s.world(r)
	if err != nil {
		writeError(w, http.StatusNotFound, err.Error())
		return
	}
	if err := u.Revive(req.MemberID); err != nil {
		writeError(w, http.StatusBadRequest, err.Error())
		return
	}
	writeJSON(w, map[string]any{"ok": true, "view": u.View()})
}

func (s *server) consolidate(w http.ResponseWriter, r *http.Request) {
	u, err := s.world(r)
	if err != nil {
		writeError(w, http.StatusNotFound, err.Error())
		return
	}
	reps := u.Consolidate()
	total := world.TotalConsolidate(reps)
	writeJSON(w, map[string]any{"report": total, "view": u.View()})
}

// ── SSE ──────────────────────────────────────────────────────────────────

func (s *server) stream(w http.ResponseWriter, r *http.Request) {
	u, err := s.world(r)
	if err != nil {
		writeError(w, http.StatusNotFound, err.Error())
		return
	}
	fl, ok := w.(http.Flusher)
	if !ok {
		writeError(w, http.StatusInternalServerError, "streaming unsupported")
		return
	}
	w.Header().Set("Content-Type", "text/event-stream")
	w.Header().Set("Cache-Control", "no-cache")
	w.Header().Set("Connection", "keep-alive")

	last := ""
	lastWrite := time.Now()
	send := func() bool {
		v := u.View()
		sig := fmt.Sprintf("%d/%d/%d/%d/%d/%v/%d/%d", v.Tick, v.Events, v.MessageCount, len(v.Sessions), len(v.Memory), v.Dormant, len(v.Cards), len(v.Visits))
		if sig == last {
			return true
		}
		last = sig
		raw, err := json.Marshal(v)
		if err != nil {
			return false
		}
		if _, err := fmt.Fprintf(w, "event: state\ndata: %s\n\n", raw); err != nil {
			return false
		}
		fl.Flush()
		lastWrite = time.Now()
		return true
	}

	if !send() {
		return
	}
	t := time.NewTicker(time.Second)
	defer t.Stop()
	for {
		select {
		case <-r.Context().Done():
			return
		case <-s.closing:
			return
		case <-t.C:
			if !send() {
				return
			}
			// 注释心跳：防止代理/客户端把长时间无状态的连接当死连接掐掉。
			if time.Since(lastWrite) >= 15*time.Second {
				if _, err := fmt.Fprint(w, ": ping\n\n"); err != nil {
					return
				}
				fl.Flush()
				lastWrite = time.Now()
			}
		}
	}
}

// ── 旧单世界别名 ──────────────────────────────────────────────────────────

func (s *server) legacyState(w http.ResponseWriter, r *http.Request) {
	writeJSON(w, s.defaultWorld().View())
}

func (s *server) legacyStream(w http.ResponseWriter, r *http.Request) {
	r.SetPathValue("uid", s.reg.Default())
	s.stream(w, r)
}

func (s *server) legacyTick(w http.ResponseWriter, r *http.Request) {
	r.SetPathValue("uid", s.reg.Default())
	s.tick(w, r)
}

func (s *server) legacyChat(w http.ResponseWriter, r *http.Request) {
	r.SetPathValue("uid", s.reg.Default())
	s.chat(w, r)
}

// ── 工具 ─────────────────────────────────────────────────────────────────

func writeJSON(w http.ResponseWriter, v any) {
	w.Header().Set("Content-Type", "application/json; charset=utf-8")
	_ = json.NewEncoder(w).Encode(v)
}

// writeJSONStatus 先写头再写 JSON（有些成功响应需要非 200 状态，如模型失败的 502）。
func writeJSONStatus(w http.ResponseWriter, status int, v any) {
	w.Header().Set("Content-Type", "application/json; charset=utf-8")
	w.WriteHeader(status)
	_ = json.NewEncoder(w).Encode(v)
}

// writeError 统一错误封套：{"error":"..."}。客户端与管理台都按 data.error 取文案。
func writeError(w http.ResponseWriter, status int, msg string) {
	writeErrorCode(w, status, "", msg)
}

// writeErrorCode 额外带一个机器可读 code（如 login_required / password_change_required）。
func writeErrorCode(w http.ResponseWriter, status int, code, msg string) {
	w.Header().Set("Content-Type", "application/json; charset=utf-8")
	w.Header().Set("X-Content-Type-Options", "nosniff")
	w.WriteHeader(status)
	body := map[string]string{"error": msg}
	if code != "" {
		body["code"] = code
	}
	_ = json.NewEncoder(w).Encode(body)
}

// withRecovery 兜住 handler panic：日志带堆栈，客户端拿 JSON 500 而不是断连接。
func withRecovery(next http.Handler) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		defer func() {
			if v := recover(); v != nil {
				if v == http.ErrAbortHandler { // 标准库约定的静默中断，继续抛
					panic(v)
				}
				log.Printf("panic %s %s: %v\n%s", r.Method, r.URL.Path, v, debug.Stack())
				writeError(w, http.StatusInternalServerError, "服务器内部错误")
			}
		}()
		next.ServeHTTP(w, r)
	})
}

// withBodyLimit 限制请求体大小（卡片导入 8MB 足够；防止超大 body 吃内存）。
func withBodyLimit(next http.Handler, n int64) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if r.ContentLength > n {
			writeError(w, http.StatusRequestEntityTooLarge, "请求体过大")
			return
		}
		if r.Body != nil {
			r.Body = http.MaxBytesReader(w, r.Body, n)
		}
		next.ServeHTTP(w, r)
	})
}

func withCORS(h http.Handler) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Access-Control-Allow-Origin", "*")
		w.Header().Set("Access-Control-Allow-Headers", "Content-Type, X-Admin-Session, Authorization")
		w.Header().Set("Access-Control-Allow-Methods", "GET, POST, PATCH, DELETE, OPTIONS")
		if r.Method == http.MethodOptions {
			w.WriteHeader(http.StatusNoContent)
			return
		}
		h.ServeHTTP(w, r)
	})
}
