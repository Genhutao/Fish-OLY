package main

// DSH 插件兼容层：清单/来源解析单测 + 真 Node 宿主集成测试（本地 fixture 插件）。

import (
	"context"
	"encoding/json"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"sync"
	"testing"
	"time"
)

func TestPluginSpecHelpers(t *testing.T) {
	if got := sanitizePluginID("@scope/My-Plugin"); got != "scope-my-plugin" {
		t.Fatalf("scope id = %q", got)
	}
	if got := sanitizePluginID("  "); got != "plugin" {
		t.Fatalf("empty id = %q", got)
	}
	cases := map[string]string{
		"dsh-plugin-vsa-memory":       "dsh-plugin-vsa-memory",
		"dsh-plugin-vsa-memory@0.1.0": "dsh-plugin-vsa-memory",
		"@scope/name":                 "@scope/name",
		"@scope/name@1.2.3":           "@scope/name",
		"link:/tmp/foo":               "",
		"./local-dir":                 "",
	}
	for spec, want := range cases {
		if got := parseNpmPackageName(spec); got != want {
			t.Fatalf("parseNpmPackageName(%q) = %q，期望 %q", spec, got, want)
		}
	}
}

func TestPluginConfigValidation(t *testing.T) {
	if cfg, err := pluginConfigOrNil(nil); err != nil || cfg != nil {
		t.Fatalf("nil config: %v %v", cfg, err)
	}
	if cfg, err := pluginConfigOrNil(json.RawMessage(`null`)); err != nil || cfg != nil {
		t.Fatalf("null config: %v %v", cfg, err)
	}
	if _, err := pluginConfigOrNil(json.RawMessage(`[1,2]`)); err == nil {
		t.Fatal("数组 config 应被拒绝")
	}
	if _, err := pluginConfigOrNil(json.RawMessage(`"x"`)); err == nil {
		t.Fatal("字符串 config 应被拒绝")
	}
	cfg, err := pluginConfigOrNil(json.RawMessage(`{"dbPath":"x"}`))
	if err != nil || !strings.Contains(string(cfg), "dbPath") {
		t.Fatalf("对象 config 应通过: %s %v", cfg, err)
	}
}

func TestPluginAdminAPIWithoutManager(t *testing.T) {
	_, mux := newAdminTestServer(t)
	rec := serve(t, mux, "GET", "/api/admin/plugins", "")
	if rec.Code != 503 {
		t.Fatalf("未接插件管理器应 503，实际 %d: %s", rec.Code, rec.Body.String())
	}
	errorOf(t, rec)
}

func TestPluginManagerFixtureLifecycle(t *testing.T) {
	if testing.Short() {
		t.Skip("安装插件需要 npm，-short 跳过")
	}
	if _, err := exec.LookPath("node"); err != nil {
		t.Skip("本机没有 node，跳过真宿主测试")
	}
	if _, err := exec.LookPath("npm"); err != nil {
		t.Skip("本机没有 npm，跳过插件安装测试")
	}

	dir := t.TempDir()
	pm := newPluginManager(dir)
	t.Cleanup(pm.Close)
	if pm.nodePath == "" {
		t.Skipf("node 不可用: %s", pm.nodeError)
	}
	if pm.npmPath == "" {
		t.Skip("npm 不可用")
	}

	ctx, cancel := context.WithTimeout(context.Background(), 3*time.Minute)
	defer cancel()
	src, err := filepath.Abs(filepath.Join("pluginhost", "testdata", "demo-plugin"))
	if err != nil {
		t.Fatal(err)
	}
	view, err := pm.Install(ctx, src, json.RawMessage(`{"prefix":"测试"}`))
	if err != nil {
		t.Fatalf("安装 fixture 插件失败: %v", err)
	}
	if view.Status != "loaded" {
		t.Fatalf("安装后状态 = %s（error=%s）", view.Status, view.Error)
	}
	if !contains(view.Tools, "demo_echo") {
		t.Fatalf("工具列表里没有 demo_echo: %v", view.Tools)
	}

	list := pm.List()
	if !list.NodeOK || !list.HostRunning {
		t.Fatalf("宿主状态不对: %+v", list)
	}

	res, err := pm.Prepare(ctx, "default", "p1", "ping 一下")
	if err != nil {
		t.Fatalf("prepare 失败: %v", err)
	}
	if len(res.Injected) != 1 || !strings.Contains(res.Injected[0], "插件注入") {
		t.Fatalf("pre-step 注入不对: %+v", res)
	}
	if len(res.Sections) != 1 || !strings.Contains(res.Sections[0].Text, "测试已加载") {
		t.Fatalf("系统提示 section 不对: %+v", res.Sections)
	}

	quiet, err := pm.Prepare(ctx, "default", "p1", "没有关键词")
	if err != nil {
		t.Fatalf("prepare（无匹配）失败: %v", err)
	}
	if len(quiet.Injected) != 0 {
		t.Fatalf("未命中不该注入: %+v", quiet)
	}

	specs := pm.ToolSpecs()
	if len(specs) != 1 || specs[0].Name != "demo_echo" {
		t.Fatalf("工具注册不对: %+v", specs)
	}
	text, err := pm.RunTool(ctx, "demo_echo", `{"text":"hi"}`)
	if err != nil {
		t.Fatalf("工具执行失败: %v", err)
	}
	if text != "echo: hi" {
		t.Fatalf("工具返回 = %q", text)
	}

	// 并发对话不能互相踩宿主状态（宿主内部串行，Go 这一侧也要安全）。
	var wg sync.WaitGroup
	errs := make(chan error, 8)
	for i := 0; i < 8; i++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			_, err := pm.Prepare(ctx, "default", "p1", "ping")
			errs <- err
		}()
	}
	wg.Wait()
	close(errs)
	for err := range errs {
		if err != nil {
			t.Fatalf("并发 prepare 失败: %v", err)
		}
	}

	// 改配置 → 宿主重载后 section 文本跟着变。
	enabled := true
	view, err = pm.Update(ctx, view.ID, &enabled, json.RawMessage(`{"prefix":"改过"}`), false)
	if err != nil {
		t.Fatalf("更新配置失败: %v", err)
	}
	if view.Status != "loaded" {
		t.Fatalf("更新后状态不对: %+v", view)
	}
	after, err := pm.Prepare(ctx, "default", "p1", "没有关键词")
	if err != nil {
		t.Fatalf("更新后 prepare 失败: %v", err)
	}
	if len(after.Sections) != 1 || !strings.Contains(after.Sections[0].Text, "改过") {
		t.Fatalf("更新后的 section 文本没变: %+v", after.Sections)
	}

	// 停用 → prepare 不再经过插件。
	off := false
	if _, err := pm.Update(ctx, view.ID, &off, nil, false); err != nil {
		t.Fatalf("停用失败: %v", err)
	}
	res, err = pm.Prepare(ctx, "default", "p1", "ping 一下")
	if err != nil || len(res.Injected) != 0 {
		t.Fatalf("停用后仍注入了: %+v %v", res, err)
	}

	// 重新启用并卸载。
	if _, err := pm.Update(ctx, view.ID, &enabled, nil, false); err != nil {
		t.Fatalf("重新启用失败: %v", err)
	}
	if err := pm.Remove(ctx, view.ID); err != nil {
		t.Fatalf("卸载失败: %v", err)
	}
	if got := len(pm.List().Plugins); got != 0 {
		t.Fatalf("卸载后仍有 %d 个插件", got)
	}

	// 清单落盘可重载（空清单）。
	pm2 := newPluginManager(dir)
	defer pm2.Close()
	if got := len(pm2.List().Plugins); got != 0 {
		t.Fatalf("重启后清单不空: %d", got)
	}
}

func TestPluginAdminAPIWithManager(t *testing.T) {
	s, mux := newAdminTestServer(t)
	s.plugins = newPluginManager(t.TempDir())
	t.Cleanup(s.plugins.Close)

	rec := serve(t, mux, "GET", "/api/admin/plugins", "")
	if rec.Code != 200 {
		t.Fatalf("插件列表 → %d: %s", rec.Code, rec.Body.String())
	}
	var body struct {
		NodeOK bool `json:"nodeOk"`
	}
	if err := json.Unmarshal(rec.Body.Bytes(), &body); err != nil {
		t.Fatal(err)
	}

	rec = serve(t, mux, "POST", "/api/admin/plugins", `{"source":""}`)
	if rec.Code != 400 {
		t.Fatalf("空来源应 400，实际 %d", rec.Code)
	}
	rec = serve(t, mux, "PATCH", "/api/admin/plugins/nope", `{"enabled":false}`)
	if rec.Code != 400 {
		t.Fatalf("不存在的插件应 400，实际 %d", rec.Code)
	}
	rec = serve(t, mux, "DELETE", "/api/admin/plugins/nope", "")
	if rec.Code != 400 {
		t.Fatalf("删不存在的插件应 400，实际 %d", rec.Code)
	}
}

func contains(list []string, want string) bool {
	for _, s := range list {
		if s == want {
			return true
		}
	}
	return false
}

// TestPluginManagerRealDSHPlugin 用真实 dsh 插件冒烟（默认跳过）：
//
//	OLY_TEST_DSH_PLUGIN=/path/to/dsh-plugin go test -run TestPluginManagerRealDSHPlugin -v .
func TestPluginManagerRealDSHPlugin(t *testing.T) {
	src := strings.TrimSpace(os.Getenv("OLY_TEST_DSH_PLUGIN"))
	if src == "" {
		t.Skip("设置 OLY_TEST_DSH_PLUGIN=<dsh 插件目录> 才跑真插件冒烟")
	}
	if testing.Short() {
		t.Skip("-short 跳过")
	}
	dir := t.TempDir()
	pm := newPluginManager(dir)
	t.Cleanup(pm.Close)
	if pm.nodePath == "" || pm.npmPath == "" {
		t.Skipf("node/npm 不可用: %s", pm.nodeError)
	}
	ctx, cancel := context.WithTimeout(context.Background(), 3*time.Minute)
	defer cancel()

	cfg, _ := json.Marshal(map[string]any{"dbPath": filepath.Join(dir, "plugin-memory.sqlite")})
	view, err := pm.Install(ctx, "link:"+src, cfg)
	if err != nil {
		t.Fatalf("安装真插件失败: %v", err)
	}
	if view.Status != "loaded" {
		t.Fatalf("插件状态 %s: %s", view.Status, view.Error)
	}
	if len(view.Tools) == 0 {
		t.Fatalf("真插件没有注册工具: %+v", view)
	}
	if _, err := pm.Prepare(ctx, "default", "p1", "我女朋友叫小雨，在上海做设计，我们下周末要去看展。"); err != nil {
		t.Fatalf("写入记忆失败: %v", err)
	}
	res, err := pm.Prepare(ctx, "default", "p1", "我女朋友叫什么名字？")
	if err != nil {
		t.Fatalf("召回失败: %v", err)
	}
	joined := strings.Join(res.Injected, "\n")
	if !strings.Contains(joined, "小雨") {
		t.Fatalf("真插件没有召回写入的记忆: %+v", res.Injected)
	}
	if text, err := pm.RunTool(ctx, "memory_search", `{"query":"女朋友 名字","k":3}`); err != nil || !strings.Contains(text, "小雨") {
		t.Fatalf("真插件工具检索失败: %q %v", text, err)
	}
}
