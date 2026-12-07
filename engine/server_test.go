package main

// 服务端基础不变量：未知用户不播种、Unicode 用户名可建可读、错误统一 JSON 封套、
// health 带版本、panic 兜底成 500 而不是断连接。

import (
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"net/url"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func serve(t *testing.T, mux http.Handler, method, path, body string) *httptest.ResponseRecorder {
	t.Helper()
	var req *http.Request
	if body != "" {
		req = httptest.NewRequest(method, path, strings.NewReader(body))
	} else {
		req = httptest.NewRequest(method, path, nil)
	}
	rec := httptest.NewRecorder()
	mux.ServeHTTP(rec, req)
	return rec
}

func errorOf(t *testing.T, rec *httptest.ResponseRecorder) string {
	t.Helper()
	if ct := rec.Header().Get("Content-Type"); !strings.Contains(ct, "application/json") {
		t.Fatalf("错误响应不是 JSON（Content-Type=%q）: %s", ct, rec.Body.String())
	}
	var body struct {
		Error string `json:"error"`
	}
	if err := json.Unmarshal(rec.Body.Bytes(), &body); err != nil {
		t.Fatalf("错误响应不是合法 JSON: %s", rec.Body.String())
	}
	if body.Error == "" {
		t.Fatalf("错误响应缺 error 文案: %s", rec.Body.String())
	}
	return body.Error
}

func TestUnknownUserDoesNotSeedWorld(t *testing.T) {
	s, mux := newAdminTestServer(t)

	for _, path := range []string{
		"/api/v1/users/ghost/state",
		"/api/v1/users/ghost/cards",
		"/api/v1/users/ghost/memory/search?q=x",
	} {
		rec := serve(t, mux, "GET", path, "")
		if rec.Code != http.StatusNotFound {
			t.Fatalf("%s → %d，期望 404", path, rec.Code)
		}
		if got := errorOf(t, rec); got != "用户不存在" {
			t.Fatalf("%s 错误文案=%q", path, got)
		}
	}
	if _, err := os.Stat(filepath.Join(s.data, "ghost")); !os.IsNotExist(err) {
		t.Fatalf("未知用户被凭空创建了目录: %v", err)
	}

	// 写接口同样不能靠乱传 uid 播种世界。
	rec := serve(t, mux, "POST", "/api/v1/users/ghost/chat", `{"personaId":"p","text":"hi"}`)
	if rec.Code != http.StatusNotFound {
		t.Fatalf("POST ghost/chat → %d，期望 404", rec.Code)
	}
	if _, err := os.Stat(filepath.Join(s.data, "ghost")); !os.IsNotExist(err) {
		t.Fatal("POST 之后未知用户目录出现了")
	}
}

func TestUnicodeUserCreateAndState(t *testing.T) {
	_, mux := newAdminTestServer(t)

	rec := serve(t, mux, "POST", "/api/v1/users", `{"name":"张三"}`)
	if rec.Code != http.StatusOK {
		t.Fatalf("创建中文用户失败: %d %s", rec.Code, rec.Body.String())
	}
	var created struct {
		ID string `json:"id"`
	}
	if err := json.Unmarshal(rec.Body.Bytes(), &created); err != nil || created.ID != "张三" {
		t.Fatalf("返回 uid=%q err=%v", created.ID, err)
	}

	rec = serve(t, mux, "GET", "/api/v1/users/"+url.PathEscape(created.ID)+"/state", "")
	if rec.Code != http.StatusOK {
		t.Fatalf("读取中文用户世界失败: %d %s", rec.Code, rec.Body.String())
	}
	var view struct {
		ID       string `json:"id"`
		Personas []any  `json:"personas"`
	}
	if err := json.Unmarshal(rec.Body.Bytes(), &view); err != nil {
		t.Fatal(err)
	}
	if view.ID != "张三" || len(view.Personas) == 0 {
		t.Fatalf("世界快照不对: id=%q personas=%d", view.ID, len(view.Personas))
	}
}

func TestBadRequestUsesJSONEnvelope(t *testing.T) {
	_, mux := newAdminTestServer(t)
	rec := serve(t, mux, "POST", "/api/v1/users/default/chat", `{"personaId":`)
	if rec.Code != http.StatusBadRequest {
		t.Fatalf("坏 JSON → %d，期望 400", rec.Code)
	}
	errorOf(t, rec)
}

func TestHealthHasVersion(t *testing.T) {
	_, mux := newAdminTestServer(t)
	rec := serve(t, mux, "GET", "/api/v1/health", "")
	if rec.Code != http.StatusOK {
		t.Fatalf("health → %d", rec.Code)
	}
	var body map[string]any
	if err := json.Unmarshal(rec.Body.Bytes(), &body); err != nil {
		t.Fatal(err)
	}
	if body["ok"] != true || body["service"] != "oly-engine" || body["version"] != version {
		t.Fatalf("health 字段不对: %v", body)
	}
	if _, ok := body["uptimeSec"]; !ok {
		t.Fatal("health 缺 uptimeSec")
	}
}

func TestRecoveryWrapsPanicAsJSON(t *testing.T) {
	mux := http.NewServeMux()
	mux.HandleFunc("GET /boom", func(http.ResponseWriter, *http.Request) { panic("boom") })
	h := withRecovery(mux)

	rec := httptest.NewRecorder()
	h.ServeHTTP(rec, httptest.NewRequest("GET", "/boom", nil))
	if rec.Code != http.StatusInternalServerError {
		t.Fatalf("panic → %d，期望 500", rec.Code)
	}
	errorOf(t, rec)
}

func TestBodyLimitRejectsOversize(t *testing.T) {
	mux := http.NewServeMux()
	mux.HandleFunc("POST /echo", func(w http.ResponseWriter, r *http.Request) {
		t.Fatal("超限请求不应进入 handler")
	})
	h := withBodyLimit(mux, 4)
	req := httptest.NewRequest("POST", "/echo", strings.NewReader("0123456789"))
	rec := httptest.NewRecorder()
	h.ServeHTTP(rec, req)
	if rec.Code != http.StatusRequestEntityTooLarge {
		t.Fatalf("超限 body → %d，期望 413", rec.Code)
	}
	errorOf(t, rec)
}
