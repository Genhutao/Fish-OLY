package main

// 管理面端点的 httptest 走查：建用户 → 直建/直改角色 → 写记忆 → 全局检索 /
// 槽浏览 / 撤回恢复 / 巩固 → 统计与系统端点 → 删用户（进 .trash）。

import (
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"net/url"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"oly/engine/runtime"
	"oly/engine/world"
)

func newAdminTestServer(t *testing.T) (s *server, mux *http.ServeMux) {
	t.Helper()
	dir, err := os.MkdirTemp("", "oly-admin-*")
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { os.RemoveAll(dir) })

	reg := newUserRegistry(dir)
	reg.EnsureDefault()
	sc := world.NewScheduler(dir, time.Hour) // tick 步长拉长，测试里手动推进
	gen := runtimeClient{c: runtime.NewClient(dir)}
	sc.SetGenerator(gen)
	sets := loadServerSettings(filepath.Join(dir, "server.json"), true)
	sets.apply(sc)
	s = &server{sc: sc, gen: gen, reg: reg, data: dir, settings: sets, stopBackup: make(chan struct{})}
	mux = http.NewServeMux()
	s.register(mux)
	t.Cleanup(sc.Shutdown)
	return s, mux
}

func doJSON(t *testing.T, mux *http.ServeMux, method, path, body string, want int) map[string]any {
	t.Helper()
	var req *http.Request
	if body != "" {
		req = httptest.NewRequest(method, path, strings.NewReader(body))
	} else {
		req = httptest.NewRequest(method, path, nil)
	}
	rec := httptest.NewRecorder()
	mux.ServeHTTP(rec, req)
	if rec.Code != want {
		t.Fatalf("%s %s → %d (want %d): %.180s", method, path, rec.Code, want, rec.Body.String())
	}
	out := map[string]any{}
	if rec.Body.Len() > 0 && rec.Code < 400 {
		if err := json.Unmarshal(rec.Body.Bytes(), &out); err != nil {
			t.Fatalf("%s %s 返回不是 JSON: %s", method, path, rec.Body.String())
		}
	}
	return out
}

func TestAdminEndpoints(t *testing.T) {
	s, mux := newAdminTestServer(t)
	ovDataDir := ""

	// 建用户
	doJSON(t, mux, "POST", "/api/v1/users", `{"name":"alice"}`, http.StatusOK)

	// 总览：default + alice
	ov := doJSON(t, mux, "GET", "/api/admin/overview", "", http.StatusOK)
	ovDataDir = ov["server"].(map[string]any)["dataDir"].(string)
	if ov["totals"].(map[string]any)["users"].(float64) != 2 {
		t.Fatalf("总览用户数不对: %v", ov["totals"])
	}
	if len(ov["users"].([]any)) != 2 {
		t.Fatal("总览缺用户行")
	}
	if len(ov["recent"].([]any)) == 0 {
		t.Fatal("总览没有最近事件")
	}

	// 系统：进程/宿主/磁盘都有数
	sys := doJSON(t, mux, "GET", "/api/admin/system", "", http.StatusOK)
	proc := sys["proc"].(map[string]any)
	if proc["pid"].(float64) <= 0 || proc["goroutines"].(float64) <= 0 {
		t.Fatalf("进程信息缺失: %v", proc)
	}
	host := sys["host"].(map[string]any)
	if host["os"].(string) == "" || host["memTotal"].(float64) == 0 {
		t.Fatalf("宿主信息缺失: %v", host)
	}
	if sys["disk"].(map[string]any)["totalBytes"].(float64) <= 0 {
		t.Fatal("磁盘信息缺失")
	}

	// 统计：种子事件已进日志，直方图非空
	st := doJSON(t, mux, "GET", "/api/admin/stats", "", http.StatusOK)
	if st["eventTotal"].(float64) == 0 || len(st["eventTypes"].(map[string]any)) == 0 {
		t.Fatalf("事件直方图为空: %v", st["eventTypes"])
	}

	// 直建角色
	pc := doJSON(t, mux, "POST", "/api/admin/users/default/personas",
		`{"name":"测试角色","avatar":"🐍","anchor":"锚点X","personality":"性格X"}`, http.StatusOK)
	pid := pc["persona"].(map[string]any)["id"].(string)
	if !strings.HasPrefix(pid, "p-") {
		t.Fatalf("角色 id 形状不对: %s", pid)
	}

	// 直改角色：名字变、锚点变、心情不变（persona.updated 只动设定层）
	doJSON(t, mux, "PATCH", "/api/admin/users/default/personas/"+pid,
		`{"name":"改名了","avatar":"🦎"}`, http.StatusOK)
	ps := doJSON(t, mux, "GET", "/api/admin/personas", "", http.StatusOK)
	found := false
	for _, raw := range ps["personas"].([]any) {
		p := raw.(map[string]any)
		if p["pid"] == pid {
			found = true
			if p["name"] != "改名了" || p["avatar"] != "🦎" || p["mood"] == "" {
				t.Fatalf("角色改完状态不对: %v", p)
			}
		}
	}
	if !found {
		t.Fatal("跨用户角色清单里没有新角色")
	}
	doJSON(t, mux, "PATCH", "/api/admin/users/default/personas/p-nope", `{"name":"x"}`, http.StatusBadRequest)

	// 聊天一轮（mock 生成器）：记忆先写暂存库，备份时才提交进 VSA
	doJSON(t, mux, "POST", "/api/v1/users/default/chat",
		`{"personaId":"p-chizuru","text":"我妈明天要做手术，我心里发慌"}`, http.StatusOK)

	// 暂存可见：文件落了、视图里 pending ≥ 1，槽表里还没有
	if _, err := os.Stat(filepath.Join(s.data, "default", "memory-pending.jsonl")); err != nil {
		t.Fatal("聊天后暂存文件不存在")
	}
	detView := doJSON(t, mux, "GET", "/api/admin/users/default", "", http.StatusOK)
	mem, _ := detView["view"].(map[string]any)["memory"].(map[string]any)
	if pz, _ := mem["p-chizuru"].(map[string]any)["pending"].(float64); pz < 1 {
		t.Fatalf("视图里没有暂存计数: %v", mem)
	}

	// 备份一轮：先提交暂存记忆（进 VSA + 落事件），再快照
	doJSON(t, mux, "POST", "/api/admin/backups", `{}`, http.StatusOK)

	// 全局记忆浏览（提交后槽表里该有成员了）
	slots := doJSON(t, mux, "GET", "/api/admin/memory/slots?uid=default", "", http.StatusOK)
	members := 0
	var firstMember string
	for _, raw := range slots["personas"].([]any) {
		b := raw.(map[string]any)
		members += int(b["members"].(float64))
		for _, sr := range toAnySlice(b["slotsList"]) {
			slot := sr.(map[string]any)
			for _, mr := range toAnySlice(slot["members"]) {
				m := mr.(map[string]any)
				if firstMember == "" && m["state"] == "active" {
					firstMember = m["id"].(string)
				}
			}
		}
	}
	if members == 0 || firstMember == "" {
		t.Fatal("聊了一轮但没有记忆成员")
	}

	// 撤回 → 状态变 forgotten → 恢复回来
	doJSON(t, mux, "POST", "/api/admin/memory/forget",
		`{"uid":"default","memberId":"`+firstMember+`"}`, http.StatusOK)
	forgetten := doJSON(t, mux, "GET", "/api/admin/memory/slots?uid=default", "", http.StatusOK)
	still := false
	for _, raw := range toAnySlice(forgetten["personas"]) {
		for _, sr := range toAnySlice(raw.(map[string]any)["slotsList"]) {
			for _, mr := range toAnySlice(sr.(map[string]any)["members"]) {
				if mr.(map[string]any)["id"] == firstMember {
					if mr.(map[string]any)["state"] != "forgotten" {
						t.Fatal("撤回后状态没变")
					}
					still = true
				}
			}
		}
	}
	if !still {
		t.Fatal("撤回的成员找不到了")
	}
	doJSON(t, mux, "POST", "/api/admin/memory/revive",
		`{"uid":"default","memberId":"`+firstMember+`"}`, http.StatusOK)
	doJSON(t, mux, "POST", "/api/admin/memory/forget", `{"uid":"default"}`, http.StatusBadRequest)

	// 全局检索（跨用户）
	search := doJSON(t, mux, "GET", "/api/admin/memory/search?q="+url.QueryEscape("我妈手术")+"&k=6", "", http.StatusOK)
	if search["hits"] == nil {
		t.Fatal("检索返回缺 hits")
	}

	// 巩固
	doJSON(t, mux, "POST", "/api/admin/memory/consolidate", `{"uid":"default"}`, http.StatusOK)
	doJSON(t, mux, "POST", "/api/admin/memory/consolidate", `{"uid":"all"}`, http.StatusOK)

	// 用户详情
	det := doJSON(t, mux, "GET", "/api/admin/users/default", "", http.StatusOK)
	if det["view"] == nil || det["dataBytes"].(float64) <= 0 {
		t.Fatal("用户详情缺数据")
	}

	// 删用户：目录搬进 .trash，列表里消失
	doJSON(t, mux, "DELETE", "/api/admin/users/alice", "", http.StatusOK)
	dataDir := filepath.Join(ovDataDir, "alice")
	if _, err := os.Stat(dataDir); !os.IsNotExist(err) {
		t.Fatal("删完用户目录还在原地")
	}
	users := doJSON(t, mux, "GET", "/api/v1/users", "", http.StatusOK)
	for _, raw := range users["users"].([]any) {
		if raw.(map[string]any)["id"] == "alice" {
			t.Fatal("删完还在用户列表里")
		}
	}
	doJSON(t, mux, "DELETE", "/api/admin/users/default", "", http.StatusBadRequest)
	doJSON(t, mux, "DELETE", "/api/admin/users/ghost", "", http.StatusNotFound)
}

func toAnySlice(v any) []any {
	if s, ok := v.([]any); ok {
		return s
	}
	return nil
}
