package runtime

import (
	"context"
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"testing"

	"oly/engine/world"
)

func TestUserModelOverridesAndFallback(t *testing.T) {
	dir := t.TempDir()
	if err := os.WriteFile(filepath.Join(dir, "settings.json"),
		[]byte(`{"apiEndpoint":"https://global.example/v1","apiKey":"global-key","model":"global-model"}`), 0o644); err != nil {
		t.Fatal(err)
	}
	t.Setenv("OLY_API_KEY", "") // 让 settings.json 的 key 生效（空环境变量不覆盖）
	t.Setenv("OLY_ENDPOINT", "")
	t.Setenv("OLY_MODEL", "")

	c := NewClient(dir)
	if got := c.LabelFor("u1"); got != "global-model" {
		t.Fatalf("未配置用户时应显示全局模型: %q", got)
	}
	if !c.RealFor("u1") {
		t.Fatal("全局有 key，用户应视为真实模型可用")
	}

	// 只覆盖模型名：key / endpoint 继续继承全局。
	if err := SaveUserModel(dir, "u1", UserModelConfig{Model: "user-model"}); err != nil {
		t.Fatal(err)
	}
	c.InvalidateUser("u1")
	eff := c.EffectiveFor("u1")
	if eff.Model != "user-model" || eff.Endpoint != "https://global.example/v1" || !eff.HasKey || !eff.Customized {
		t.Fatalf("用户覆盖合并错误: %+v", eff)
	}
	if eff.KeyHint != "****-key" {
		t.Fatalf("Key 掩码不对: %q", eff.KeyHint)
	}
	raw, _ := json.Marshal(eff)
	if strings.Contains(string(raw), "global-key") {
		t.Fatalf("脱敏视图泄露了 Key: %s", raw)
	}

	// 完整覆盖：endpoint/model/key 都用自己的。
	if err := SaveUserModel(dir, "u1", UserModelConfig{
		APIEndpoint: "http://127.0.0.1:9999/v1", APIKey: "sk-user-1234", Model: "local",
	}); err != nil {
		t.Fatal(err)
	}
	c.InvalidateUser("u1")
	eff = c.EffectiveFor("u1")
	if eff.Endpoint != "http://127.0.0.1:9999/v1" || eff.Model != "local" || eff.KeyHint != "****1234" {
		t.Fatalf("完整覆盖错误: %+v", eff)
	}

	// 删除后回退全局。
	if err := DeleteUserModel(dir, "u1"); err != nil {
		t.Fatal(err)
	}
	c.InvalidateUser("u1")
	if got := c.LabelFor("u1"); got != "global-model" {
		t.Fatalf("删除用户配置后应回退全局: %q", got)
	}

	// Key 文件必须 0600。
	if err := SaveUserModel(dir, "u2", UserModelConfig{APIKey: "sk-secret"}); err != nil {
		t.Fatal(err)
	}
	st, err := os.Stat(UserModelPath(dir, "u2"))
	if err != nil {
		t.Fatal(err)
	}
	if st.Mode().Perm() != 0o600 {
		t.Fatalf("model.json 权限 %o，期望 600", st.Mode().Perm())
	}
}

func TestUserModelBadFileFallsBack(t *testing.T) {
	dir := t.TempDir()
	if err := os.MkdirAll(filepath.Join(dir, "u1"), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(dir, "u1", "model.json"), []byte("{broken"), 0o600); err != nil {
		t.Fatal(err)
	}
	c := NewClient(dir)
	if got := c.LabelFor("u1"); got != "mock" {
		t.Fatalf("坏配置文件应按未配置处理（mock），实际 %q", got)
	}
	if _, ok, err := LoadUserModel(dir, "u1"); err == nil || ok {
		t.Fatalf("LoadUserModel 应报坏文件错误: ok=%v err=%v", ok, err)
	}
}

func TestReplyPluginInjectionAndToolLoop(t *testing.T) {
	t.Setenv("OLY_API_KEY", "")
	t.Setenv("OLY_ENDPOINT", "")
	t.Setenv("OLY_MODEL", "")

	var mu sync.Mutex
	var bodies []map[string]any
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		var body map[string]any
		_ = json.NewDecoder(r.Body).Decode(&body)
		mu.Lock()
		bodies = append(bodies, body)
		round := len(bodies)
		mu.Unlock()
		w.Header().Set("Content-Type", "application/json")
		if round == 1 {
			_, _ = w.Write([]byte(`{"choices":[{"message":{"content":"","tool_calls":[{"id":"call_1","type":"function","function":{"name":"demo_echo","arguments":"{\"text\":\"hi\"}"}}]}}]}`))
			return
		}
		_, _ = w.Write([]byte(`{"choices":[{"message":{"content":"工具说 echo: hi"}}]}`))
	}))
	defer srv.Close()

	dir := t.TempDir()
	if err := os.WriteFile(filepath.Join(dir, "settings.json"),
		[]byte(`{"apiEndpoint":"`+srv.URL+`","apiKey":"test-key","model":"test-model"}`), 0o644); err != nil {
		t.Fatal(err)
	}
	c := NewClient(dir)
	reply, mock, err := c.Reply(context.Background(), ReplyRequest{
		UserID:    "u1",
		Persona:   world.Persona{ID: "p1", Name: "测试"},
		System:    "系统提示",
		UserText:  "帮我回显 hi",
		ExtraUser: []string{"【插件注入】紧贴用户发言"},
		Tools: []ToolSpec{{
			Name: "demo_echo", Description: "回显",
			Parameters: json.RawMessage(`{"type":"object","properties":{"text":{"type":"string"}}}`),
		}},
		RunTool: func(ctx context.Context, name, argsJSON string) (string, error) {
			if name != "demo_echo" || !strings.Contains(argsJSON, "hi") {
				t.Fatalf("工具调用参数不对: %s %s", name, argsJSON)
			}
			return "echo: hi", nil
		},
	})
	if err != nil {
		t.Fatal(err)
	}
	if mock || reply != "工具说 echo: hi" {
		t.Fatalf("工具循环结果不对: reply=%q mock=%v", reply, mock)
	}
	mu.Lock()
	defer mu.Unlock()
	if len(bodies) != 2 {
		t.Fatalf("应请求模型两次（工具调用 + 最终回答），实际 %d", len(bodies))
	}
	first := bodies[0]
	if first["tools"] == nil {
		t.Fatal("第一轮请求没有带 tools")
	}
	msgs := first["messages"].([]any)
	foundExtra := false
	for _, m := range msgs {
		mm := m.(map[string]any)
		if mm["role"] == "user" && strings.Contains(asStr(mm["content"]), "插件注入") {
			foundExtra = true
		}
	}
	if !foundExtra {
		t.Fatal("插件注入消息没有进入模型请求")
	}
	second := bodies[1]
	foundToolResult := false
	for _, m := range second["messages"].([]any) {
		mm := m.(map[string]any)
		if mm["role"] == "tool" && mm["tool_call_id"] == "call_1" && mm["content"] == "echo: hi" {
			foundToolResult = true
		}
	}
	if !foundToolResult {
		t.Fatal("工具返回结果没有进入第二轮请求")
	}
}

func asStr(v any) string {
	s, _ := v.(string)
	return s
}
