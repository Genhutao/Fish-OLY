package main

// 管理台账号体系：默认 admin/admin、首登强制改密、root 分配区域、管理员=普通用户+权限。

import (
	"encoding/json"
	"io"
	"net/http"
	"net/http/cookiejar"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func TestAdminStoreBootstrapAndPassword(t *testing.T) {
	dir := t.TempDir()
	a, boot, err := newAdminStore(dir)
	if err != nil {
		t.Fatal(err)
	}
	if !boot {
		t.Fatal("首次启动应创建默认 admin")
	}
	if st, err := os.Stat(filepath.Join(dir, "accounts.json")); err != nil || st.Mode().Perm() != 0o600 {
		t.Fatalf("accounts.json 权限不对: %v %v", err, st)
	}
	if _, _, err := a.Login("admin", "wrong"); err == nil {
		t.Fatal("错误密码登录成功")
	}
	token, view, err := a.Login("admin", "admin")
	if err != nil {
		t.Fatal(err)
	}
	if view.Role != adminRoleRoot || !view.MustChangePassword || token == "" {
		t.Fatalf("默认管理员会话不对: %+v", view)
	}
	if _, ok := a.Session(token); !ok {
		t.Fatal("会话取不到")
	}
	if err := validatePassword("123"); err == nil {
		t.Fatal("短密码应被拒绝")
	}
	updated, err := a.ChangePassword("admin", "admin", "admin123")
	if err != nil {
		t.Fatal(err)
	}
	if updated.MustChangePassword {
		t.Fatal("改密后仍标记首次登录")
	}
	if _, _, err := a.Login("admin", "admin"); err == nil {
		t.Fatal("旧密码还能登录")
	}
	if _, _, err := a.Login("admin", "admin123"); err != nil {
		t.Fatal("新密码登录失败")
	}

	// 重启后账号仍在，不再重新 bootstrap。
	a2, boot, err := newAdminStore(dir)
	if err != nil || boot {
		t.Fatalf("重启 bootstrap 状态不对: boot=%v err=%v", boot, err)
	}
	if _, _, err := a2.Login("admin", "admin123"); err != nil {
		t.Fatal("重启后新密码登录失败")
	}
}

func TestAdminStoreScopesAndLastRoot(t *testing.T) {
	a, _, err := newAdminStore(t.TempDir())
	if err != nil {
		t.Fatal(err)
	}
	if !a.Can("admin", "memory") || !a.Can("admin", scopeAdmins) {
		t.Fatal("root 应拥有全部区域")
	}
	if _, err := a.SetAdmin("bob", adminRoleAdmin, []string{"memory", "visits"}, "bobpass1"); err != nil {
		t.Fatal(err)
	}
	if !a.Can("bob", "memory") || !a.Can("bob", "visits") {
		t.Fatal("分配的区域没生效")
	}
	if a.Can("bob", "backups") || a.Can("bob", scopeAdmins) {
		t.Fatal("未分配的区域不应有权限")
	}
	if _, err := a.SetAdmin("bob", adminRoleAdmin, []string{"no-such"}, ""); err == nil {
		t.Fatal("未知区域应被拒绝")
	}
	// 最后一个 root 不能被降级/撤销。
	if _, err := a.SetAdmin("admin", adminRoleAdmin, []string{"memory"}, ""); err == nil {
		t.Fatal("最后一个 root 被降级了")
	}
	if _, err := a.SetAdmin("admin", "none", nil, ""); err == nil {
		t.Fatal("最后一个 root 被撤销了")
	}
	// 再设一个 root 后可以降级旧 root。
	if _, err := a.SetAdmin("carol", adminRoleRoot, nil, "carolpass"); err != nil {
		t.Fatal(err)
	}
	if _, err := a.SetAdmin("admin", adminRoleAdmin, []string{"memory"}, ""); err != nil {
		t.Fatalf("有第二个 root 后仍不能降级: %v", err)
	}
	if !a.IsRoot("carol") || a.IsRoot("admin") {
		t.Fatal("root 身份变更不对")
	}
}

// authTestEnv 建一个启用账号体系的管理台 HTTP 服务（带 Cookie Jar）。
func authTestEnv(t *testing.T) (*server, *httptest.Server, *http.Client) {
	t.Helper()
	s, _ := newAdminTestServer(t)
	a, boot, err := newAdminStore(s.data)
	if err != nil {
		t.Fatal(err)
	}
	s.auth = a
	if boot {
		if _, err := s.reg.Create("admin"); err != nil {
			t.Fatal(err)
		}
	}
	mux := http.NewServeMux()
	s.register(mux)
	srv := httptest.NewServer(withRecovery(withBodyLimit(s.withAdminAuth(mux), 8<<20)))
	t.Cleanup(srv.Close)
	jar, _ := cookiejar.New(nil)
	return s, srv, &http.Client{Jar: jar}
}

func authDo(t *testing.T, c *http.Client, method, url, body string) (int, map[string]any) {
	t.Helper()
	var rd io.Reader
	if body != "" {
		rd = strings.NewReader(body)
	}
	req, err := http.NewRequest(method, url, rd)
	if err != nil {
		t.Fatal(err)
	}
	if body != "" {
		req.Header.Set("Content-Type", "application/json")
	}
	resp, err := c.Do(req)
	if err != nil {
		t.Fatal(err)
	}
	defer resp.Body.Close()
	raw, _ := io.ReadAll(resp.Body)
	out := map[string]any{}
	if len(raw) > 0 {
		_ = json.Unmarshal(raw, &out)
	}
	return resp.StatusCode, out
}

func TestAdminAuthFlowAndRBAC(t *testing.T) {
	_, srv, c := authTestEnv(t)
	base := srv.URL

	if code, _ := authDo(t, c, "GET", base+"/api/admin/overview", ""); code != 401 {
		t.Fatalf("未登录 → %d，期望 401", code)
	}
	if code, _ := authDo(t, c, "POST", base+"/api/admin/login", `{"username":"admin","password":"wrong"}`); code != 401 {
		t.Fatalf("错密码 → %d", code)
	}
	code, data := authDo(t, c, "POST", base+"/api/admin/login", `{"username":"admin","password":"admin"}`)
	if code != 200 || data["admin"].(map[string]any)["mustChangePassword"] != true {
		t.Fatalf("默认管理员登录不对: %d %v", code, data)
	}
	// 首登未改密：除改密/会话/登出外全部 403。
	code, data = authDo(t, c, "GET", base+"/api/admin/overview", "")
	if code != 403 || data["code"] != "password_change_required" {
		t.Fatalf("首登未改密应被拦: %d %v", code, data)
	}
	if code, _ := authDo(t, c, "POST", base+"/api/admin/password", `{"oldPassword":"admin","newPassword":"admin123"}`); code != 200 {
		t.Fatalf("改密失败: %d", code)
	}
	if code, _ := authDo(t, c, "GET", base+"/api/admin/overview", ""); code != 200 {
		t.Fatalf("改密后总览 → %d", code)
	}

	// 管理员也是普通用户：先建 bob，再由 root 授权。
	if code, _ := authDo(t, c, "POST", base+"/api/v1/users", `{"name":"bob"}`); code != 200 {
		t.Fatal("建普通用户失败")
	}
	code, data = authDo(t, c, "PUT", base+"/api/admin/users/bob/admin",
		`{"role":"admin","scopes":["memory"],"password":"bobpass1"}`)
	if code != 200 || data["admin"].(map[string]any)["role"] != "admin" {
		t.Fatalf("授予管理员失败: %d %v", code, data)
	}

	// 用户列表里能看到 bob 的管理员徽标。
	code, ov := authDo(t, c, "GET", base+"/api/admin/overview", "")
	if code != 200 {
		t.Fatalf("总览 → %d", code)
	}
	bobRow := map[string]any{}
	for _, x := range ov["users"].([]any) {
		u := x.(map[string]any)
		if u["id"] == "bob" {
			bobRow = u
		}
	}
	if bobRow["admin"] != true || bobRow["role"] != "admin" {
		t.Fatalf("用户列表没有管理员徽标: %v", bobRow)
	}

	// bob 用独立会话登录 → 首登改密 → 只能进记忆区域。
	jar, _ := cookiejar.New(nil)
	bob := &http.Client{Jar: jar}
	code, data = authDo(t, bob, "POST", base+"/api/admin/login", `{"username":"bob","password":"bobpass1"}`)
	if code != 200 || data["admin"].(map[string]any)["mustChangePassword"] != true {
		t.Fatalf("bob 登录失败: %d %v", code, data)
	}
	if code, _ := authDo(t, bob, "POST", base+"/api/admin/password", `{"oldPassword":"bobpass1","newPassword":"bobpass2"}`); code != 200 {
		t.Fatal("bob 改密失败")
	}
	if code, _ := authDo(t, bob, "GET", base+"/api/admin/memory/search?q=x", ""); code != 200 {
		t.Fatalf("bob 记忆区域 → %d", code)
	}
	for _, path := range []string{"/api/admin/overview", "/api/admin/users", "/api/admin/settings", "/api/admin/admins"} {
		code, data := authDo(t, bob, "GET", base+path, "")
		if code != 403 {
			t.Fatalf("bob 访问 %s → %d，期望 403", path, code)
		}
		if data["code"] != nil && data["code"] != "forbidden_scope" && data["code"] != "root_only" {
			t.Fatalf("%s 错误 code 不对: %v", path, data)
		}
	}
	if code, _ := authDo(t, bob, "PUT", base+"/api/admin/users/default/admin",
		`{"role":"admin","scopes":["memory"]}`); code != 403 {
		t.Fatalf("非 root 分配权限 → %d", code)
	}

	// root 撤销 bob 的管理员身份，bob 会话立即失效。
	code, data = authDo(t, c, "GET", base+"/api/admin/admins", "")
	if code != 200 || len(data["admins"].([]any)) < 2 {
		t.Fatalf("管理员列表不对: %d %v", code, data)
	}
	if code, _ := authDo(t, c, "PUT", base+"/api/admin/users/bob/admin", `{"role":"none"}`); code != 200 {
		t.Fatalf("撤销 bob 失败: %d", code)
	}
	if code, _ := authDo(t, c, "GET", base+"/api/admin/users/default", ""); code != 200 {
		t.Fatalf("root 用户详情 → %d", code)
	}
	if code, _ := authDo(t, bob, "GET", base+"/api/admin/session", ""); code != 401 {
		t.Fatalf("撤销后 bob 会话仍有效: %d", code)
	}
	// 登出后 root 会话也失效。
	if code, _ := authDo(t, c, "POST", base+"/api/admin/logout", ""); code != 200 {
		t.Fatalf("登出失败: %d", code)
	}
	if code, _ := authDo(t, c, "GET", base+"/api/admin/session", ""); code != 401 {
		t.Fatalf("登出后仍能取会话: %d", code)
	}
}

func TestRequiredAdminScopePaths(t *testing.T) {
	cases := map[string]string{
		"/api/admin/overview":           "overview",
		"/api/admin/users":              "users",
		"/api/admin/users/admin":        "users", // 查看默认管理员这个用户
		"/api/admin/users/bob":          "users",
		"/api/admin/users/bob/admin":    scopeAdmins, // 给 bob 授权
		"/api/admin/users/bob/personas": "personas",
		"/api/admin/users/bob/visits":   "visits",
		"/api/admin/users/bob/model":    "users",
		"/api/admin/personas":           "personas",
		"/api/admin/memory/search":      "memory",
		"/api/admin/stats":              "stats",
		"/api/admin/system":             "system",
		"/api/admin/backups":            "backups",
		"/api/admin/settings":           "settings",
		"/api/admin/admins":             scopeAdmins,
		"/api/v1/users/bob/model":       "users",
	}
	for path, want := range cases {
		if got := requiredAdminScope(path); got != want {
			t.Errorf("%s → %q，期望 %q", path, got, want)
		}
	}
}

func TestRequiredAdminScopePlugins(t *testing.T) {
	if got := requiredAdminScope("/api/admin/plugins"); got != "plugins" {
		t.Fatalf("插件区域映射错误: %q", got)
	}
}
