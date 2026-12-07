package main

import (
	"bytes"
	"encoding/json"
	"strings"
	"testing"
	"time"

	"oly/engine/runtime"
	"oly/engine/world"
)

func newMCPTestServer(t *testing.T) *mcpServer {
	t.Helper()
	dir := t.TempDir()
	// 清掉外部环境里的真实 Key，保证测试全程走 mock（不联网）。
	t.Setenv("OLY_API_KEY", "")
	t.Setenv("OLY_ENDPOINT", "")
	t.Setenv("OLY_MODEL", "")

	sc := world.NewScheduler(dir, time.Hour)
	sc.SetAutoRefresh(false, time.Hour, 0) // 手动推进，避免后台协程干扰 tick 断言
	reg := newUserRegistry(dir)
	reg.EnsureDefault()
	t.Cleanup(sc.Shutdown)

	return newMCPServer(dir, sc, reg, runtimeClient{c: runtime.NewClient(dir)}, "test-version")
}

func runMCP(t *testing.T, m *mcpServer, lines ...string) []map[string]any {
	t.Helper()
	var out bytes.Buffer
	in := strings.NewReader(strings.Join(lines, "\n") + "\n")
	if err := m.Serve(in, &out); err != nil {
		t.Fatalf("Serve 返回错误: %v", err)
	}
	text := strings.TrimSpace(out.String())
	if text == "" {
		return nil
	}
	msgs := []map[string]any{}
	for _, line := range strings.Split(text, "\n") {
		if strings.TrimSpace(line) == "" {
			continue
		}
		var v map[string]any
		if err := json.Unmarshal([]byte(line), &v); err != nil {
			t.Fatalf("stdout 行不是合法 JSON: %v\n%s", err, line)
		}
		msgs = append(msgs, v)
	}
	return msgs
}

func mcpResponsesByID(t *testing.T, msgs []map[string]any) map[float64]map[string]any {
	t.Helper()
	out := map[float64]map[string]any{}
	for _, msg := range msgs {
		id, ok := msg["id"].(float64)
		if !ok {
			continue
		}
		out[id] = msg
	}
	return out
}

func mcpToolText(t *testing.T, resp map[string]any) string {
	t.Helper()
	if resp == nil {
		t.Fatal("缺少响应")
	}
	result, ok := resp["result"].(map[string]any)
	if !ok {
		t.Fatalf("响应缺少 result: %v", resp)
	}
	content, ok := result["content"].([]any)
	if !ok || len(content) == 0 {
		t.Fatalf("响应缺少 content: %v", result)
	}
	first, ok := content[0].(map[string]any)
	if !ok || first["type"] != "text" {
		t.Fatalf("content 格式不对: %v", content)
	}
	text, _ := first["text"].(string)
	if text == "" {
		t.Fatalf("content[0].text 为空: %v", first)
	}
	return text
}

func mcpToolJSON(t *testing.T, resp map[string]any) map[string]any {
	t.Helper()
	var out map[string]any
	if err := json.Unmarshal([]byte(mcpToolText(t, resp)), &out); err != nil {
		t.Fatalf("工具文本不是合法 JSON: %v", err)
	}
	return out
}

func mcpIsError(t *testing.T, resp map[string]any) bool {
	t.Helper()
	if resp == nil {
		t.Fatal("缺少响应")
	}
	result, _ := resp["result"].(map[string]any)
	isErr, _ := result["isError"].(bool)
	return isErr
}

func TestMCPInitialize(t *testing.T) {
	m := newMCPTestServer(t)
	msgs := runMCP(t, m,
		`{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-06-18","capabilities":{},"clientInfo":{"name":"dsh","version":"0"}}}`,
		`{"jsonrpc":"2.0","method":"notifications/initialized","params":{}}`,
	)
	if len(msgs) != 1 {
		t.Fatalf("notifications/initialized 不应产生输出，实际得到 %d 条", len(msgs))
	}
	result, ok := msgs[0]["result"].(map[string]any)
	if !ok {
		t.Fatalf("initialize 缺少 result: %v", msgs[0])
	}
	if got := result["protocolVersion"]; got != "2025-06-18" {
		t.Fatalf("protocolVersion 应原样回显，得到 %v", got)
	}
	info, ok := result["serverInfo"].(map[string]any)
	if !ok {
		t.Fatalf("缺少 serverInfo: %v", result)
	}
	if info["name"] != "oly-engine" {
		t.Fatalf("serverInfo.name = %v", info["name"])
	}
	if info["version"] != "test-version" {
		t.Fatalf("serverInfo.version = %v", info["version"])
	}
	caps, ok := result["capabilities"].(map[string]any)
	if !ok {
		t.Fatalf("缺少 capabilities: %v", result)
	}
	if _, ok := caps["tools"]; !ok {
		t.Fatalf("capabilities.tools 缺失: %v", caps)
	}

	// 客户端没给 protocolVersion 时用协议默认值。
	msgs = runMCP(t, m, `{"jsonrpc":"2.0","id":2,"method":"initialize","params":{}}`)
	result, _ = msgs[0]["result"].(map[string]any)
	if got := result["protocolVersion"]; got != defaultMCPProtocolVersion {
		t.Fatalf("默认 protocolVersion = %v，期望 %s", got, defaultMCPProtocolVersion)
	}
}

func TestMCPToolsList(t *testing.T) {
	m := newMCPTestServer(t)
	msgs := runMCP(t, m, `{"jsonrpc":"2.0","id":1,"method":"tools/list"}`)
	result, ok := msgs[0]["result"].(map[string]any)
	if !ok {
		t.Fatalf("tools/list 缺少 result: %v", msgs[0])
	}
	tools, ok := result["tools"].([]any)
	if !ok {
		t.Fatalf("tools 不是数组: %v", result)
	}
	if len(tools) != 8 {
		t.Fatalf("工具数量 = %d，期望 8", len(tools))
	}
	want := map[string]bool{
		"oly_list_users": true, "oly_get_state": true, "oly_create_user": true,
		"oly_tick": true, "oly_chat": true, "oly_search_memory": true,
		"oly_list_cards": true, "oly_adopt_card": true,
	}
	for _, raw := range tools {
		tool, ok := raw.(map[string]any)
		if !ok {
			t.Fatalf("工具定义不是对象: %v", raw)
		}
		name, _ := tool["name"].(string)
		if !want[name] {
			t.Errorf("多出/未知工具: %q", name)
			continue
		}
		delete(want, name)
		if desc, _ := tool["description"].(string); desc == "" {
			t.Errorf("工具 %s 缺少 description", name)
		}
		schema, ok := tool["inputSchema"].(map[string]any)
		if !ok || schema["type"] != "object" {
			t.Errorf("工具 %s 的 inputSchema 不是 object: %v", name, tool["inputSchema"])
		}
	}
	for name := range want {
		t.Errorf("缺少工具: %s", name)
	}
}

func TestMCPCreateUserAndGetState(t *testing.T) {
	m := newMCPTestServer(t)
	msgs := runMCP(t, m,
		`{"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"oly_create_user","arguments":{"name":"张三"}}}`,
		`{"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"oly_get_state","arguments":{"uid":"张三"}}}`,
	)
	byID := mcpResponsesByID(t, msgs)

	created := mcpToolJSON(t, byID[1])
	if created["ok"] != true {
		t.Fatalf("create_user 失败: %v", created)
	}
	if created["id"] != "张三" {
		t.Fatalf("中文 uid 被改写: %v", created["id"])
	}

	state := mcpToolJSON(t, byID[2])
	if state["id"] != "张三" {
		t.Fatalf("get_state.id = %v，期望 张三", state["id"])
	}
	personas, _ := state["personas"].([]any)
	if len(personas) == 0 {
		t.Fatalf("get_state 没有 personas: %v", state)
	}
	if _, ok := state["log"]; ok {
		t.Fatal("get_state 不应返回完整的 View().Log 事件流")
	}
	if _, ok := state["memory"].(map[string]any); !ok {
		t.Fatalf("get_state 缺少 memory 统计: %v", state)
	}
	messages, _ := state["messages"].([]any)
	if len(messages) == 0 {
		t.Fatalf("get_state 缺少最近消息: %v", state)
	}
	if clock, _ := state["clock"].(string); clock == "" {
		t.Fatalf("get_state 缺少 clock: %v", state)
	}
}

func TestMCPGetStateUnknownUser(t *testing.T) {
	m := newMCPTestServer(t)
	msgs := runMCP(t, m,
		`{"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"oly_get_state","arguments":{"uid":"no-such-user"}}}`,
	)
	byID := mcpResponsesByID(t, msgs)
	if !mcpIsError(t, byID[1]) {
		t.Fatalf("未知用户应返回 isError=true: %v", byID[1])
	}
	if text := mcpToolText(t, byID[1]); !strings.Contains(text, "用户不存在") {
		t.Fatalf("错误文本应包含 用户不存在，得到 %s", text)
	}
	// World 是懒建的：如果误调了 sc.World，目录会被播出来，Has 就会变 true。
	if m.reg.Has("no-such-user") {
		t.Fatal("未知用户被凭空播种了")
	}
}

func TestMCPTick(t *testing.T) {
	m := newMCPTestServer(t)
	msgs := runMCP(t, m,
		`{"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"oly_tick","arguments":{"uid":"default","steps":3}}}`,
	)
	out := mcpToolJSON(t, mcpResponsesByID(t, msgs)[1])
	if out["ok"] != true {
		t.Fatalf("tick 失败: %v", out)
	}
	if out["tick"] != float64(3) {
		t.Fatalf("tick = %v，期望 3", out["tick"])
	}
	if out["day"] != float64(0) {
		t.Fatalf("day = %v，期望 0", out["day"])
	}
	if clock, _ := out["clock"].(string); clock == "" {
		t.Fatalf("clock 为空: %v", out)
	}
}

func TestMCPListUsersJSON(t *testing.T) {
	m := newMCPTestServer(t)
	msgs := runMCP(t, m,
		`{"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"oly_list_users","arguments":{}}}`,
	)
	out := mcpToolJSON(t, mcpResponsesByID(t, msgs)[1])
	if out["default"] != "default" {
		t.Fatalf("default = %v", out["default"])
	}
	users, ok := out["users"].([]any)
	if !ok || len(users) == 0 {
		t.Fatalf("users 缺失: %v", out)
	}
	first, _ := users[0].(map[string]any)
	if first["id"] != "default" {
		t.Fatalf("首个用户 = %v", first["id"])
	}
	if _, ok := first["model"]; !ok {
		t.Fatalf("用户项缺少 model: %v", first)
	}
}

func TestMCPProtocolErrors(t *testing.T) {
	m := newMCPTestServer(t)
	msgs := runMCP(t, m,
		`{"jsonrpc":"2.0","id":11,"method":"no/such/method"}`,
		`{"jsonrpc":"2.0","id":12,"method":"tools/call","params":{"name":"oly_get_state","arguments":[1,2]}}`,
		`{"jsonrpc":"2.0","id":13,"method":"initialize","params":"not-an-object"}`,
		`{"jsonrpc":"2.0","id":14,"method":`,
	)
	byID := mcpResponsesByID(t, msgs)
	want := map[float64]float64{
		11: -32601,
		12: -32602,
		13: -32602,
		14: -32700,
	}
	for id, code := range want {
		resp := byID[id]
		if resp == nil {
			t.Fatalf("缺少 id=%v 的响应", id)
		}
		if _, ok := resp["result"]; ok {
			t.Errorf("id=%v 错误响应不应带 result: %v", id, resp)
		}
		errObj, ok := resp["error"].(map[string]any)
		if !ok {
			t.Fatalf("id=%v 缺少 error: %v", id, resp)
		}
		if errObj["code"] != code {
			t.Errorf("id=%v error.code = %v，期望 %v", id, errObj["code"], code)
		}
	}
}
