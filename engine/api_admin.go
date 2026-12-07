package main

// api_admin.go — 服务端管理面 API（给 web/admin 控制台用）。
//
//   GET    /api/admin/overview                        总览：服务器摘要 + 用户行 + 最近事件
//   GET    /api/admin/system                          进程 / 宿主 / 磁盘 / 数据目录占用
//   GET    /api/admin/stats                           全局统计（事件直方图走文件扫描缓存）
//   GET    /api/admin/users/{uid}                     用户详情（世界快照 + 数据占用）
//   DELETE /api/admin/users/{uid}                     删用户（数据搬进 data/.trash/，可捞回）
//   GET    /api/admin/personas                        跨用户角色清单
//   POST   /api/admin/users/{uid}/personas            直建角色
//   PATCH  /api/admin/users/{uid}/personas/{pid}      改角色设定层字段（persona.updated）
//   GET    /api/admin/memory/slots?uid=&personaId=    全局记忆浏览（槽 + 成员，不含向量）
//   GET    /api/admin/memory/search?uid=&q=&k=        全局检索（uid 缺省 = 所有用户）
//   POST   /api/admin/memory/forget                   {uid, memberId}
//   POST   /api/admin/memory/revive                   {uid, memberId}
//   POST   /api/admin/memory/consolidate              {uid}（uid=all 跑全部用户）
//   GET    /api/admin/settings                        server 设置（server.json 视图）
//   PUT    /api/admin/settings                        改设置（校验+落盘+即时生效）
//   GET    /api/admin/backups                         备份列表 + 当前备份配置
//   POST   /api/admin/backups                         手动备份（先提交暂存记忆再快照）
//   POST   /api/admin/backups/{id}/restore            {uid} 回滚该用户到备份点
//   DELETE /api/admin/backups/{id}                    删一轮备份

import (
	"bufio"
	"encoding/json"
	"fmt"
	"log"
	"net/http"
	"os"
	"path/filepath"
	"sort"
	"strings"
	"sync"
	"time"

	"oly/engine/memory"
	"oly/engine/world"
)

// ── 路由注册 ──────────────────────────────────────────────────────────────

func (s *server) registerAdminRoutes(mux *http.ServeMux) {
	mux.HandleFunc("GET /api/admin/overview", s.adminOverview)
	mux.HandleFunc("GET /api/admin/system", s.adminSystem)
	mux.HandleFunc("GET /api/admin/stats", s.adminStats)

	mux.HandleFunc("GET /api/admin/users/{uid}", s.adminUserDetail)
	mux.HandleFunc("DELETE /api/admin/users/{uid}", s.adminUserDelete)
	mux.HandleFunc("POST /api/admin/users/{uid}/personas", s.adminPersonaCreate)
	mux.HandleFunc("PATCH /api/admin/users/{uid}/personas/{pid}", s.adminPersonaUpdate)

	mux.HandleFunc("GET /api/admin/personas", s.adminPersonas)

	mux.HandleFunc("GET /api/admin/memory/slots", s.adminMemSlots)
	mux.HandleFunc("GET /api/admin/memory/search", s.adminMemSearch)
	mux.HandleFunc("POST /api/admin/memory/forget", s.adminMemForget)
	mux.HandleFunc("POST /api/admin/memory/revive", s.adminMemRevive)
	mux.HandleFunc("POST /api/admin/memory/consolidate", s.adminMemConsolidate)

	// 设置与备份
	mux.HandleFunc("GET /api/admin/settings", s.adminSettingsGet)
	mux.HandleFunc("PUT /api/admin/settings", s.adminSettingsPut)
	mux.HandleFunc("GET /api/admin/backups", s.adminBackups)
	mux.HandleFunc("POST /api/admin/backups", s.adminBackupCreate)
	mux.HandleFunc("POST /api/admin/backups/{id}/restore", s.adminBackupRestore)
	mux.HandleFunc("DELETE /api/admin/backups/{id}", s.adminBackupDelete)
}

// existingWorld 只在用户真实存在时才拿世界（World 是懒建的，乱传 uid 会凭空播种）。
func (s *server) existingWorld(uid string) (*world.UserWorld, bool) {
	if uid == "" {
		return nil, false
	}
	for _, id := range s.reg.List() {
		if id == uid {
			w, err := s.sc.World(uid)
			if err != nil {
				return nil, false
			}
			return w, true
		}
	}
	return nil, false
}

func jsonDecode(r *http.Request, v any) error {
	defer r.Body.Close()
	return json.NewDecoder(r.Body).Decode(v)
}

// ── 总览 ─────────────────────────────────────────────────────────────────

type adminUserRow struct {
	ID          string `json:"id"`
	Day         int    `json:"day"`
	Tick        int    `json:"tick"`
	Clock       string `json:"clock"`
	Model       string `json:"model"`
	Dormant     bool   `json:"dormant"`
	Personas    int    `json:"personas"`
	Cards       int    `json:"cards"`
	Scenes      int    `json:"scenes"`
	Events      int64  `json:"events"`
	Messages    int    `json:"messages"`
	MemSlots    int    `json:"memSlots"`
	MemMembers  int    `json:"memMembers"`
	MemActive   int    `json:"memActive"`
	MemForgoten int    `json:"memForgotten"`
	MemPending  int    `json:"memPending"` // 暂存库未提交条数（备份时进 VSA）
	SessActive  int    `json:"sessActive"`
	BudgetUsed  int    `json:"budgetUsed"`
	BudgetLimit int    `json:"budgetLimit"`
	DataBytes   uint64 `json:"dataBytes"`

	Admin              bool     `json:"admin"`
	Role               string   `json:"role,omitempty"`
	Scopes             []string `json:"scopes,omitempty"`
	MustChangePassword bool     `json:"mustChangePassword,omitempty"`
}

func (s *server) adminOverview(w http.ResponseWriter, r *http.Request) {
	sizes := dataSizes(s.data, s.reg.List())
	rows := []adminUserRow{}
	type evRow struct {
		world.Event
		UID string `json:"uid"`
	}
	recent := []evRow{}

	tot := map[string]int{
		"personas": 0, "cards": 0, "scenes": 0, "members": 0, "active": 0, "sessions": 0, "messages": 0,
	}
	for _, uid := range s.reg.List() {
		u, ok := s.existingWorld(uid)
		if !ok {
			continue
		}
		v := u.View()
		row := adminUserRow{
			ID: uid, Day: v.Day, Tick: v.Tick, Clock: v.Clock, Model: v.Model, Dormant: v.Dormant,
			Personas: len(v.Personas), Cards: len(v.Cards), Scenes: len(v.Scenes),
			Events: v.Events, Messages: v.MessageCount,
			BudgetUsed: v.Budget.Used, BudgetLimit: v.Budget.Limit,
			DataBytes: sizes[uid],
		}
		for _, st := range v.Memory {
			row.MemSlots += st.Slots
			row.MemMembers += st.Members
			row.MemActive += st.Active
			row.MemForgoten += st.Forgotten
			row.MemPending += st.Pending
		}
		for _, sess := range v.Sessions {
			if sess.Status == "active" {
				row.SessActive++
			}
		}
		if a := s.adminInfoOf(uid); a != nil {
			row.Admin = true
			row.Role = a.Role
			row.Scopes = a.Scopes
			row.MustChangePassword = a.MustChangePassword
		}
		rows = append(rows, row)
		tot["personas"] += row.Personas
		tot["cards"] += row.Cards
		tot["scenes"] += row.Scenes
		tot["members"] += row.MemMembers
		tot["active"] += row.MemActive
		tot["sessions"] += len(v.Sessions)
		tot["messages"] += row.Messages
		for _, e := range v.Log {
			recent = append(recent, evRow{Event: e, UID: uid})
		}
	}
	sort.Slice(recent, func(i, j int) bool { return recent[i].At.After(recent[j].At) })
	if len(recent) > 18 {
		recent = recent[:18]
	}

	writeJSON(w, map[string]any{
		"server": map[string]any{
			"model": s.gen.Label(), "modelReal": s.gen.Real(),
			"tickStep": s.sc.TickStep.String(), "startedAt": procStart.Format(time.RFC3339),
			"uptimeSec": time.Since(procStart).Seconds(),
			"host":      r.Host, "dataDir": s.data,
		},
		"totals": map[string]any{
			"users": len(rows), "personas": tot["personas"], "cards": tot["cards"],
			"scenes": tot["scenes"], "memoryMembers": tot["members"], "memoryActive": tot["active"],
			"sessions": tot["sessions"], "messages": tot["messages"],
		},
		"users":     rows,
		"recent":    recent,
		"proc":      procInfo(),
		"host":      hostInfo(),
		"generated": time.Now().Format(time.RFC3339),
	})
}

// ── 系统资源 ─────────────────────────────────────────────────────────────

func (s *server) adminSystem(w http.ResponseWriter, r *http.Request) {
	sizes := dataSizes(s.data, s.reg.List())
	var dataTotal uint64
	for _, n := range sizes {
		dataTotal += n
	}
	out := map[string]any{
		"proc": procInfo(),
		"host": hostInfo(),
		"disk": diskInfo(s.data),
		"data": map[string]any{"dir": s.data, "bytes": dataTotal, "perUser": sizes},
		"model": map[string]any{
			"label": s.gen.Label(), "real": s.gen.Real(),
			"tickStep": s.sc.TickStep.String(),
		},
		"users": len(s.reg.List()),
		"time":  time.Now().Format(time.RFC3339),
	}
	if s.settings != nil { // 运行参数摘要（测试直构 server 时可能没接设置页）
		st := s.settings.Get()
		out["settings"] = map[string]any{
			"autoRefresh":   st.AutoRefresh,
			"backup":        st.Backup,
			"dailyEventCap": st.DailyEventCap,
		}
		out["backups"] = len(listBackupIDs(s.data))
	}
	writeJSON(w, out)
}

// ── 全局统计 ─────────────────────────────────────────────────────────────

func (s *server) adminStats(w http.ResponseWriter, r *http.Request) {
	type personaRow struct {
		UID       string `json:"uid"`
		PID       string `json:"pid"`
		Name      string `json:"name"`
		Members   int    `json:"members"`
		Active    int    `json:"active"`
		Forgotten int    `json:"forgotten"`
	}
	personas := []personaRow{}
	memTot := map[string]int{}
	sessByStatus, sessByKind := map[string]int{}, map[string]int{}
	degraded, backfilled := 0, 0
	budget := []map[string]any{}
	msgsByDay := map[string]int{} // 真实时间（St.Messages 是最近 ~600 条窗口）

	for _, uid := range s.reg.List() {
		u, ok := s.existingWorld(uid)
		if !ok {
			continue
		}
		v := u.View()
		for pid, st := range v.Memory {
			name := pid
			for _, p := range v.Personas {
				if p.ID == pid {
					name = p.Name
				}
			}
			personas = append(personas, personaRow{
				UID: uid, PID: pid, Name: name,
				Members: st.Members, Active: st.Active, Forgotten: st.Forgotten,
			})
			memTot["slots"] += st.Slots
			memTot["members"] += st.Members
			memTot["active"] += st.Active
			memTot["forgotten"] += st.Forgotten
			memTot["pending"] += st.Pending
			memTot["writes"] += st.Writes
			memTot["dups"] += st.Dups
			memTot["merges"] += st.Merges
			memTot["appends"] += st.Appends
		}
		for _, sess := range v.Sessions {
			sessByStatus[sess.Status]++
			sessByKind[sess.Kind]++
			if sess.Degraded {
				degraded++
			}
			if sess.Backfilled {
				backfilled++
			}
		}
		budget = append(budget, map[string]any{
			"uid": uid, "used": v.Budget.Used, "limit": v.Budget.Limit, "over": v.Budget.Over,
		})
		day := map[string]int{}
		for _, m := range u.RecentMessages() {
			day[m.At.Format("01-02")]++
		}
		for d, n := range day {
			msgsByDay[d] += n
		}
	}

	scan := scanAllEvents(s.data, s.reg.List())
	days := make([]string, 0, len(msgsByDay))
	for d := range msgsByDay {
		days = append(days, d)
	}
	sort.Strings(days)
	msgsSeries := make([]map[string]any, 0, len(days))
	for _, d := range days {
		msgsSeries = append(msgsSeries, map[string]any{"day": d, "count": msgsByDay[d]})
	}

	sort.Slice(personas, func(i, j int) bool { return personas[i].Members > personas[j].Members })
	if len(personas) > 12 {
		personas = personas[:12]
	}

	writeJSON(w, map[string]any{
		"memory":             memTot,
		"sessionsByStatus":   sessByStatus,
		"sessionsByKind":     sessByKind,
		"degraded":           degraded,
		"backfilled":         backfilled,
		"budget":             budget,
		"messagesPerDay":     msgsSeries,
		"messagesWindowNote": "消息按真实时间聚合，只含各世界内存中最近 ~600 条窗口",
		"eventTypes":         scan.counts,
		"eventTotal":         scan.total,
		"topPersonas":        personas,
	})
}

// ── 用户详情 / 删除 ───────────────────────────────────────────────────────

func (s *server) adminUserDetail(w http.ResponseWriter, r *http.Request) {
	uid := r.PathValue("uid")
	u, ok := s.existingWorld(uid)
	if !ok {
		writeError(w, http.StatusNotFound, "用户不存在")
		return
	}
	writeJSON(w, map[string]any{
		"view":      u.View(),
		"admin":     s.adminInfoOf(uid),
		"dataBytes": dirBytes(filepath.Join(s.data, uid)),
		"tickStep":  s.sc.TickStep.String(),
	})
}

func (s *server) adminUserDelete(w http.ResponseWriter, r *http.Request) {
	uid := r.PathValue("uid")
	if uid == "default" {
		writeError(w, http.StatusBadRequest, "default 是旧别名锚点，不许删")
		return
	}
	if _, ok := s.existingWorld(uid); !ok {
		writeError(w, http.StatusNotFound, "用户不存在")
		return
	}
	if s.auth != nil {
		if a := s.auth.Info(uid); a != nil {
			view, _ := adminFrom(r)
			if !s.auth.IsRoot(view.UID) {
				writeErrorCode(w, http.StatusForbidden, "root_only", "只有 root 管理员能删除管理员账户")
				return
			}
			if err := s.auth.CanRemoveAccount(uid); err != nil {
				writeError(w, http.StatusBadRequest, err.Error())
				return
			}
		}
	}
	s.sc.StopWorld(uid)
	trash := filepath.Join(s.data, ".trash")
	_ = os.MkdirAll(trash, 0o755)
	dst := filepath.Join(trash, uid+"-"+time.Now().Format("20060102-150405"))
	if err := os.Rename(filepath.Join(s.data, uid), dst); err != nil {
		s.sc.UnblockWorld(uid) // 目录还在，别把用户锁死
		writeError(w, http.StatusInternalServerError, "搬数据失败: "+err.Error())
		return
	}
	if s.auth != nil {
		if err := s.auth.RemoveAccount(uid); err != nil {
			log.Printf("删除管理员账号 %s 失败: %v", uid, err)
		}
	}
	rel, _ := filepath.Rel(s.data, dst)
	writeJSON(w, map[string]any{"ok": true, "trash": rel})
}

// ── 角色（跨用户） ────────────────────────────────────────────────────────

func (s *server) adminPersonas(w http.ResponseWriter, r *http.Request) {
	type prow struct {
		UID       string  `json:"uid"`
		PID       string  `json:"pid"`
		Name      string  `json:"name"`
		Avatar    string  `json:"avatar"`
		Mood      string  `json:"mood"`
		SceneName string  `json:"sceneName"`
		Activity  string  `json:"activity"`
		CardID    string  `json:"cardId"`
		Energy    float64 `json:"energy"`
		Affection float64 `json:"affection"`
		LastSpoke int     `json:"lastSpoke"`

		MemMembers   int `json:"memMembers"`
		MemActive    int `json:"memActive"`
		MemForgotten int `json:"memForgotten"`
		MemPending   int `json:"memPending"`
	}
	out := []prow{}
	for _, uid := range s.reg.List() {
		u, ok := s.existingWorld(uid)
		if !ok {
			continue
		}
		v := u.View()
		for _, p := range v.Personas {
			st := v.Memory[p.ID]
			out = append(out, prow{
				UID: uid, PID: p.ID, Name: p.Name, Avatar: p.Avatar, Mood: p.Mood,
				SceneName: p.SceneName, Activity: p.Activity, CardID: p.CardID,
				Energy: p.Energy, Affection: p.Affection, LastSpoke: p.LastSpoke,
				MemMembers: st.Members, MemActive: st.Active, MemForgotten: st.Forgotten,
				MemPending: st.Pending,
			})
		}
	}
	writeJSON(w, map[string]any{"personas": out})
}

func (s *server) adminPersonaCreate(w http.ResponseWriter, r *http.Request) {
	uid := r.PathValue("uid")
	u, ok := s.existingWorld(uid)
	if !ok {
		writeError(w, http.StatusNotFound, "用户不存在")
		return
	}
	var req struct{ Name, Avatar, Anchor, Personality, Scene string }
	if err := jsonDecode(r, &req); err != nil {
		writeError(w, http.StatusBadRequest, "bad request")
		return
	}
	p, err := u.CreatePersona(req.Name, req.Avatar, req.Anchor, req.Personality, req.Scene)
	if err != nil {
		writeError(w, http.StatusBadRequest, err.Error())
		return
	}
	writeJSON(w, map[string]any{"ok": true, "persona": p})
}

func (s *server) adminPersonaUpdate(w http.ResponseWriter, r *http.Request) {
	uid, pid := r.PathValue("uid"), r.PathValue("pid")
	u, ok := s.existingWorld(uid)
	if !ok {
		writeError(w, http.StatusNotFound, "用户不存在")
		return
	}
	var req world.PersonaUpdate
	if err := jsonDecode(r, &req); err != nil {
		writeError(w, http.StatusBadRequest, "bad request")
		return
	}
	p, err := u.UpdatePersona(pid, req)
	if err != nil {
		writeError(w, http.StatusBadRequest, err.Error())
		return
	}
	writeJSON(w, map[string]any{"ok": true, "persona": p})
}

// ── 全局记忆 ─────────────────────────────────────────────────────────────

type adminMemMember struct {
	ID    string   `json:"id"`
	Text  string   `json:"text"`
	Day   int      `json:"day"`
	Imp   float64  `json:"imp"`
	W     float64  `json:"w"`
	State string   `json:"state"`
	User  string   `json:"user,omitempty"`
	Role  string   `json:"role,omitempty"`
	Refs  []string `json:"refs,omitempty"`
}

type adminMemSlot struct {
	ID      string           `json:"id"`
	Layer   string           `json:"layer"`
	Text    string           `json:"text"`
	Hits    int              `json:"hits"`
	Day     int              `json:"day"`
	LastDay int              `json:"lastDay"`
	Imp0    float64          `json:"imp0"`
	Tags    []string         `json:"tags"`
	Members []adminMemMember `json:"members"`
}

func (s *server) adminMemSlots(w http.ResponseWriter, r *http.Request) {
	uid := r.URL.Query().Get("uid")
	pid := r.URL.Query().Get("personaId")
	if uid == "" {
		writeError(w, http.StatusBadRequest, "缺 uid")
		return
	}
	u, ok := s.existingWorld(uid)
	if !ok {
		writeError(w, http.StatusNotFound, "用户不存在")
		return
	}
	v := u.View()
	type pblock struct {
		PersonaID string         `json:"personaId"`
		Name      string         `json:"name"`
		Slots     int            `json:"slots"`
		Members   int            `json:"members"`
		Active    int            `json:"active"`
		Forgotten int            `json:"forgotten"`
		Pending   int            `json:"pending"` // 暂存库未提交条数
		SlotList  []adminMemSlot `json:"slotsList"`
	}
	out := []pblock{}
	names := map[string]string{}
	for _, p := range v.Personas {
		names[p.ID] = p.Name
	}
	pidList := []string{}
	if pid != "" {
		pidList = []string{pid}
	} else {
		pidList = u.St.OrderPersonaIDs()
	}
	for _, id := range pidList {
		st := v.Memory[id]
		b := pblock{PersonaID: id, Name: names[id],
			Slots: st.Slots, Members: st.Members, Active: st.Active, Forgotten: st.Forgotten, Pending: st.Pending}
		for _, sv := range u.SlotsOf(id) {
			ms := make([]adminMemMember, 0, len(sv.Members))
			for _, m := range sv.Members {
				ms = append(ms, adminMemMember{
					ID: m.ID, Text: m.Text, Day: m.Day, Imp: m.Imp, W: m.W,
					State: m.State, User: m.User, Role: m.Role, Refs: m.Refs,
				})
			}
			b.SlotList = append(b.SlotList, adminMemSlot{
				ID: sv.ID, Layer: sv.Layer, Text: sv.Text, Hits: sv.Hits,
				Day: sv.Day, LastDay: sv.LastDay, Imp0: sv.Imp0, Tags: sv.Tags, Members: ms,
			})
		}
		out = append(out, b)
	}
	writeJSON(w, map[string]any{"uid": uid, "personas": out})
}

func (s *server) adminMemSearch(w http.ResponseWriter, r *http.Request) {
	q := r.URL.Query().Get("q")
	if strings.TrimSpace(q) == "" {
		writeError(w, http.StatusBadRequest, "缺 q")
		return
	}
	uid := r.URL.Query().Get("uid")
	pid := r.URL.Query().Get("personaId")
	k := 6
	fmt.Sscanf(r.URL.Query().Get("k"), "%d", &k)

	type hitRow struct {
		UID         string  `json:"uid"`
		PersonaID   string  `json:"personaId"`
		PersonaName string  `json:"personaName"`
		Score       float64 `json:"score"`
		Layer       string  `json:"layer"`
		Text        string  `json:"text"`
	}
	hits := []hitRow{}
	uids := s.reg.List()
	if uid != "" {
		uids = []string{uid}
	}
	for _, id := range uids {
		u, ok := s.existingWorld(id)
		if !ok {
			continue
		}
		v := u.View()
		names := map[string]string{}
		for _, p := range v.Personas {
			names[p.ID] = p.Name
		}
		pids := u.St.OrderPersonaIDs()
		if pid != "" {
			pids = []string{pid}
		}
		for _, p := range pids {
			for _, h := range u.SearchMemory(p, q, k) {
				hits = append(hits, hitRow{
					UID: id, PersonaID: p, PersonaName: names[p],
					Score: h.Score, Layer: h.Layer, Text: h.Text,
				})
			}
		}
	}
	sort.Slice(hits, func(i, j int) bool { return hits[i].Score > hits[j].Score })
	writeJSON(w, map[string]any{"query": q, "hits": hits})
}

func (s *server) adminMemOp(w http.ResponseWriter, r *http.Request, kind string) {
	var req struct{ UID, MemberID string }
	if err := jsonDecode(r, &req); err != nil || strings.TrimSpace(req.MemberID) == "" {
		writeError(w, http.StatusBadRequest, "bad request")
		return
	}
	u, ok := s.existingWorld(req.UID)
	if !ok {
		writeError(w, http.StatusNotFound, "用户不存在")
		return
	}
	var err error
	if kind == "forget" {
		err = u.Forget(req.MemberID)
	} else {
		err = u.Revive(req.MemberID)
	}
	if err != nil {
		writeError(w, http.StatusBadRequest, err.Error())
		return
	}
	writeJSON(w, map[string]any{"ok": true})
}

func (s *server) adminMemForget(w http.ResponseWriter, r *http.Request) { s.adminMemOp(w, r, "forget") }
func (s *server) adminMemRevive(w http.ResponseWriter, r *http.Request) { s.adminMemOp(w, r, "revive") }

func (s *server) adminMemConsolidate(w http.ResponseWriter, r *http.Request) {
	var req struct{ UID string }
	if err := jsonDecode(r, &req); err != nil {
		writeError(w, http.StatusBadRequest, "bad request")
		return
	}
	uids := s.reg.List()
	if req.UID != "" && req.UID != "all" {
		uids = []string{req.UID}
	}
	type crep struct {
		UID    string                   `json:"uid"`
		Report memory.ConsolidateReport `json:"report"`
	}
	out := []crep{}
	for _, uid := range uids {
		u, ok := s.existingWorld(uid)
		if !ok {
			continue
		}
		reps := u.Consolidate()
		out = append(out, crep{UID: uid, Report: world.TotalConsolidate(reps)})
	}
	writeJSON(w, map[string]any{"ok": true, "reports": out})
}

// ── 事件文件扫描（带缓存） ────────────────────────────────────────────────

type evScan struct {
	size   int64
	mtime  time.Time
	counts map[string]int64
	total  int64
}

var (
	evScanMu    sync.Mutex
	evScanCache = map[string]evScan{}
)

// scanEvents 数一个 events.jsonl 里的事件类型（轻解析：只抽 "type":"..."）。
func scanEvents(path string) (map[string]int64, int64, bool) {
	f, err := os.Open(path)
	if err != nil {
		return nil, 0, false
	}
	defer f.Close()
	st, err := f.Stat()
	if err != nil {
		return nil, 0, false
	}

	evScanMu.Lock()
	c, hit := evScanCache[path]
	evScanMu.Unlock()
	if hit && c.size == st.Size() && c.mtime.Equal(st.ModTime()) {
		return c.counts, c.total, true
	}

	counts := map[string]int64{}
	var total int64
	sc := bufio.NewScanner(f)
	sc.Buffer(make([]byte, 1024*1024), 1024*1024)
	for sc.Scan() {
		line := sc.Bytes()
		total++
		if i := strings.Index(string(line), `"type":"`); i >= 0 {
			rest := line[i+8:]
			if j := strings.IndexByte(string(rest), '"'); j >= 0 {
				counts[string(rest[:j])]++
			}
		}
	}
	c = evScan{size: st.Size(), mtime: st.ModTime(), counts: counts, total: total}
	evScanMu.Lock()
	evScanCache[path] = c
	evScanMu.Unlock()
	return counts, total, true
}

type allScan struct {
	counts map[string]int64
	total  int64
}

func scanAllEvents(dataDir string, uids []string) allScan {
	out := allScan{counts: map[string]int64{}}
	for _, uid := range uids {
		counts, total, ok := scanEvents(filepath.Join(dataDir, uid, "events.jsonl"))
		if !ok {
			continue
		}
		out.total += total
		for k, v := range counts {
			out.counts[k] += v
		}
	}
	return out
}

// ── 数据目录占用（2 秒缓存） ──────────────────────────────────────────────

var (
	sizeMu    sync.Mutex
	sizeAt    time.Time
	sizeCache map[string]uint64
)

func dataSizes(dataDir string, uids []string) map[string]uint64 {
	sizeMu.Lock()
	defer sizeMu.Unlock()
	if !sizeAt.IsZero() && time.Since(sizeAt) < 2*time.Second && sizeCache != nil {
		return sizeCache
	}
	out := map[string]uint64{}
	for _, uid := range uids {
		out[uid] = dirBytes(filepath.Join(dataDir, uid))
	}
	sizeAt, sizeCache = time.Now(), out
	return out
}

// ── 设置与备份 ────────────────────────────────────────────────────────────

// adminSettingsGet 返回当前 server 设置（data/server.json 的内存视图）。
func (s *server) adminSettingsGet(w http.ResponseWriter, r *http.Request) {
	if s.settings == nil {
		writeError(w, http.StatusNotImplemented, "设置未接入")
		return
	}
	writeJSON(w, s.settings.Get())
}

// adminSettingsPut 校验 + 落盘 + 即时应用（调度器 atomic 读，不用重启）。
func (s *server) adminSettingsPut(w http.ResponseWriter, r *http.Request) {
	if s.settings == nil {
		writeError(w, http.StatusNotImplemented, "设置未接入")
		return
	}
	var next ServerSettings
	if err := jsonDecode(r, &next); err != nil {
		writeError(w, http.StatusBadRequest, "请求体不是合法 JSON: "+err.Error())
		return
	}
	st, err := s.settings.Update(next)
	if err != nil {
		writeError(w, http.StatusBadRequest, err.Error())
		return
	}
	st.apply(s.sc)
	writeJSON(w, map[string]any{"ok": true, "settings": st})
}

// adminBackups 列出全部备份（meta.json 完整的才算）+ 当前备份配置。
func (s *server) adminBackups(w http.ResponseWriter, r *http.Request) {
	cfg := BackupSettings{}
	if s.settings != nil {
		cfg = s.settings.Get().Backup
	}
	writeJSON(w, map[string]any{"backups": listBackups(s.data), "config": cfg})
}

// adminBackupCreate 手动触发一轮备份（顺带把暂存记忆提交进 VSA）。
func (s *server) adminBackupCreate(w http.ResponseWriter, r *http.Request) {
	keep := 7
	if s.settings != nil {
		keep = s.settings.Get().Backup.Keep
	}
	s.backupMu.Lock()
	id, err := doBackup(s.data, s.sc, s.reg, keep)
	s.backupMu.Unlock()
	if err != nil {
		writeError(w, http.StatusInternalServerError, err.Error())
		return
	}
	log.Printf("手动备份完成: %s", id)
	writeJSON(w, map[string]any{"ok": true, "id": id})
}

// adminBackupRestore 把一个用户回滚到某个备份点（body: {"uid":"..."}）。
func (s *server) adminBackupRestore(w http.ResponseWriter, r *http.Request) {
	var req struct {
		UID string `json:"uid"`
	}
	if err := jsonDecode(r, &req); err != nil {
		writeError(w, http.StatusBadRequest, "请求体不是合法 JSON: "+err.Error())
		return
	}
	s.backupMu.Lock()
	defer s.backupMu.Unlock()
	if err := restoreUser(s.data, s.sc, r.PathValue("id"), req.UID); err != nil {
		writeError(w, http.StatusBadRequest, err.Error())
		return
	}
	writeJSON(w, map[string]any{"ok": true})
}

// adminBackupDelete 删除一轮备份。
func (s *server) adminBackupDelete(w http.ResponseWriter, r *http.Request) {
	if err := deleteBackup(s.data, r.PathValue("id")); err != nil {
		writeError(w, http.StatusBadRequest, err.Error())
		return
	}
	writeJSON(w, map[string]any{"ok": true})
}
