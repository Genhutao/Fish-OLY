package main

// DSH 插件兼容层。
//
// dsh/DeepSeek Harness 插件是 Cordis 风格的 JS/TS 包（name / inject / apply），
// 运行在 Node 里。OLY 用一条 Node 边车进程（pluginhost/host.mjs）承载这些插件，
// 通过换行分隔的 JSON-RPC 调用它们：
//
//   init    加载已启用的插件包
//   prepare 在每次模型调用前跑 agent/pre-step（记忆召回/注入）
//   tool    执行插件注册的工具
//   shutdown
//
// 桥接的 Apple 面：tools / systemPrompt / agents / effect / agent-pre-step。
// 插件目录：data/plugins/（package.json + node_modules + plugins.json）。
// 插件包安装走 npm（--ignore-scripts），Node 边车默认在首次对话/预热时启动。
//
// 插件是任意 JS 代码，等于本机进程权限；管理面 API 受管理台登录保护，只应
// 在可信环境使用。

import (
	"archive/tar"
	"bufio"
	"compress/gzip"
	"context"
	_ "embed"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"log"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"sort"
	"strconv"
	"strings"
	"sync"
	"time"
)

//go:embed pluginhost/host.mjs
var pluginHostSource []byte

const (
	pluginManifestVersion = 1
	pluginHostPingTimeout = 8 * time.Second
	pluginHostInitTimeout = 60 * time.Second
	pluginPrepareTimeout  = 5 * time.Second
	pluginInstallTimeout  = 3 * time.Minute
	pluginMaxSourceLen    = 2048
)

var pluginIDPattern = regexp.MustCompile(`^[a-z0-9._-]{1,64}$`)

// ── 清单 ─────────────────────────────────────────────────────────────────

type pluginRecord struct {
	ID          string          `json:"id"`
	Source      string          `json:"source"`
	Package     string          `json:"package"`
	Version     string          `json:"version,omitempty"`
	Enabled     bool            `json:"enabled"`
	Config      json.RawMessage `json:"config,omitempty"`
	InstalledAt string          `json:"installedAt,omitempty"`
}

type pluginManifest struct {
	Version int            `json:"version"`
	Plugins []pluginRecord `json:"plugins"`
}

// ── 宿主动态信息 ─────────────────────────────────────────────────────────

type pluginPromptSection struct {
	Name  string `json:"name"`
	Order int    `json:"order"`
	Text  string `json:"text"`
}

type pluginToolInfo struct {
	Name        string          `json:"name"`
	Description string          `json:"description"`
	Parameters  json.RawMessage `json:"parameters"`
	PluginID    string          `json:"pluginId"`
}

type hostPluginSummary struct {
	ID           string   `json:"id"`
	Package      string   `json:"package"`
	Name         string   `json:"name"`
	Error        string   `json:"error"`
	Tools        []string `json:"tools"`
	Sections     []string `json:"sections"`
	Hooks        int      `json:"hooks"`
	PrependHooks int      `json:"prependHooks"`
	IgnoredEvent []string `json:"ignoredEvents"`
}

type hostInitResult struct {
	OK      bool                `json:"ok"`
	Node    string              `json:"node"`
	Plugins []hostPluginSummary `json:"plugins"`
	Tools   []pluginToolInfo    `json:"tools"`
}

type hostPrepareResult struct {
	Rejected    bool                  `json:"rejected"`
	Injected    []string              `json:"injected"`
	Sections    []pluginPromptSection `json:"sections"`
	Diagnostics []string              `json:"diagnostics"`
}

type hostToolResult struct {
	OK    bool            `json:"ok"`
	Text  string          `json:"text"`
	Value json.RawMessage `json:"value,omitempty"`
	Error string          `json:"error"`
}

// pluginPrepareResult 是给模型网关用的插件结果。
type pluginPrepareResult struct {
	Injected []string
	Sections []pluginPromptSection
	Rejected bool
}

type pluginView struct {
	ID           string          `json:"id"`
	Package      string          `json:"package"`
	Version      string          `json:"version,omitempty"`
	Source       string          `json:"source"`
	Enabled      bool            `json:"enabled"`
	Config       json.RawMessage `json:"config,omitempty"`
	InstalledAt  string          `json:"installedAt,omitempty"`
	Status       string          `json:"status"` // loaded | disabled | error | stopped
	Error        string          `json:"error,omitempty"`
	Tools        []string        `json:"tools,omitempty"`
	Sections     []string        `json:"sections,omitempty"`
	Hooks        int             `json:"hooks,omitempty"`
	PrependHooks int             `json:"prependHooks,omitempty"`
	IgnoredEvent []string        `json:"ignoredEvents,omitempty"`
}

type pluginList struct {
	Node        string       `json:"node,omitempty"`
	NodeOK      bool         `json:"nodeOk"`
	NodeError   string       `json:"nodeError,omitempty"`
	NodeWarning string       `json:"nodeWarning,omitempty"`
	HostRunning bool         `json:"hostRunning"`
	HostError   string       `json:"hostError,omitempty"`
	HostStderr  string       `json:"hostStderr,omitempty"`
	Plugins     []pluginView `json:"plugins"`
	Tools       []string     `json:"tools"`
}

// ── 管理器 ───────────────────────────────────────────────────────────────

type pluginManager struct {
	dataDir  string
	dir      string
	hostFile string

	nodePath    string
	nodeVersion string
	nodeError   string
	nodeWarning string
	npmPath     string

	mu       sync.Mutex // manifest + 运行态
	manifest pluginManifest
	tools    []pluginToolInfo
	hostInfo map[string]hostPluginSummary
	hostNode string
	hostErr  string
	starting bool

	opMu   sync.Mutex // install/remove/toggle/reload 串行
	hostMu sync.Mutex // 宿主启停串行
	host   *pluginHost

	retryAt time.Time
}

func newPluginManager(dataDir string) *pluginManager {
	m := &pluginManager{
		dataDir:  dataDir,
		dir:      filepath.Join(dataDir, "plugins"),
		hostFile: filepath.Join(dataDir, "plugins", ".host", "host.mjs"),
		hostInfo: map[string]hostPluginSummary{},
	}
	m.nodePath, m.nodeVersion, m.nodeWarning, m.nodeError = detectNode()
	if npm, err := exec.LookPath("npm"); err == nil {
		m.npmPath = npm
	}
	m.loadManifest()
	return m
}

// detectNode 返回 (路径, 版本, 警告, 致命错误)。警告不影响使用。
func detectNode() (string, string, string, string) {
	bin := ""
	if custom := strings.TrimSpace(os.Getenv("OLY_NODE")); custom != "" {
		bin = custom
	} else {
		p, err := exec.LookPath("node")
		if err != nil {
			return "", "", "", "未找到 node（dsh 插件需要 Node.js ≥22.5；可用 OLY_NODE 指定）"
		}
		bin = p
	}
	version, err := nodeVersionOf(bin)
	if err != nil {
		return "", "", "", fmt.Sprintf("node 不可用（%s）: %v", bin, err)
	}
	warning, fatal := nodeVersionCheck(version)
	if fatal != "" {
		return "", version, "", fatal
	}
	return bin, version, warning, ""
}

func nodeVersionOf(bin string) (string, error) {
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()
	out, err := exec.CommandContext(ctx, bin, "--version").Output()
	if err != nil {
		return "", err
	}
	return strings.TrimSpace(string(out)), nil
}

func nodeVersionCheck(version string) (warning, fatal string) {
	v := strings.TrimPrefix(strings.TrimSpace(version), "v")
	parts := strings.SplitN(v, ".", 3)
	major, minor := 0, 0
	if len(parts) > 0 {
		major, _ = strconv.Atoi(parts[0])
	}
	if len(parts) > 1 {
		minor, _ = strconv.Atoi(parts[1])
	}
	if major < 22 || (major == 22 && minor < 5) {
		return "", fmt.Sprintf("Node %s 太旧：插件宿主至少需要 22.5（node:sqlite）；dsh 0.2.x 官方建议 24", version)
	}
	if major < 24 {
		return fmt.Sprintf("Node %s 可用，但 dsh 0.2.x 的 engines 要求 ^24.22；个别插件可能不兼容", version), ""
	}
	return "", ""
}

func (m *pluginManager) loadManifest() {
	raw, err := os.ReadFile(filepath.Join(m.dir, "plugins.json"))
	if err != nil {
		if !errors.Is(err, os.ErrNotExist) {
			log.Printf("插件清单读取失败: %v", err)
		}
		m.manifest = pluginManifest{Version: pluginManifestVersion}
		return
	}
	var mf pluginManifest
	if err := json.Unmarshal(raw, &mf); err != nil {
		log.Printf("插件清单解析失败（忽略）: %v", err)
		m.manifest = pluginManifest{Version: pluginManifestVersion}
		return
	}
	if mf.Version == 0 {
		mf.Version = pluginManifestVersion
	}
	m.manifest = mf
}

func (m *pluginManager) saveManifestLocked() error {
	if err := os.MkdirAll(m.dir, 0o755); err != nil {
		return err
	}
	raw, err := json.MarshalIndent(m.manifest, "", "  ")
	if err != nil {
		return err
	}
	tmp := filepath.Join(m.dir, "plugins.json.tmp")
	if err := os.WriteFile(tmp, raw, 0o600); err != nil {
		return err
	}
	return os.Rename(tmp, filepath.Join(m.dir, "plugins.json"))
}

func (m *pluginManager) enabledRecords() []pluginRecord {
	m.mu.Lock()
	defer m.mu.Unlock()
	out := make([]pluginRecord, 0, len(m.manifest.Plugins))
	for _, p := range m.manifest.Plugins {
		if p.Enabled {
			out = append(out, p)
		}
	}
	return out
}

func (m *pluginManager) hasEnabled() bool {
	m.mu.Lock()
	defer m.mu.Unlock()
	for _, p := range m.manifest.Plugins {
		if p.Enabled {
			return true
		}
	}
	return false
}

// Prewarm 在后台启动宿主，避免第一条对话等 Node 冷启动。
func (m *pluginManager) Prewarm() {
	if !m.hasEnabled() || m.nodePath == "" {
		return
	}
	m.startAsync()
}

// startAsync 在后台拉起宿主；同一时间只有一个启动协程。对话路径永远不等待
// 启动完成——插件没就绪就当这轮没装插件，避免一个启动很慢/卡死的插件拖住聊天。
func (m *pluginManager) startAsync() {
	m.mu.Lock()
	if m.starting || time.Now().Before(m.retryAt) {
		m.mu.Unlock()
		return
	}
	if m.host != nil && !m.host.done() {
		m.mu.Unlock()
		return
	}
	m.starting = true
	m.mu.Unlock()
	go func() {
		defer func() {
			m.mu.Lock()
			m.starting = false
			m.mu.Unlock()
		}()
		ctx, cancel := context.WithTimeout(context.Background(), pluginHostInitTimeout)
		defer cancel()
		if _, err := m.ensureHost(ctx); err != nil {
			log.Printf("DSH 插件宿主启动失败: %v", err)
		}
	}()
}

// ── 宿主生命周期 ─────────────────────────────────────────────────────────

func (m *pluginManager) ensureHost(ctx context.Context) (*pluginHost, error) {
	m.hostMu.Lock()
	defer m.hostMu.Unlock()
	if err := ctx.Err(); err != nil {
		return nil, err
	}

	m.mu.Lock()
	old := m.host
	m.mu.Unlock()
	if old != nil && !old.done() {
		return old, nil
	}
	if old != nil {
		old.stop()
		m.mu.Lock()
		if m.host == old {
			m.host = nil
		}
		m.mu.Unlock()
	}
	if m.nodePath == "" {
		msg := m.nodeError
		if msg == "" {
			msg = "插件宿主不可用：未找到可用的 Node.js"
		}
		m.setHostError(msg)
		return nil, errors.New(msg)
	}
	now := time.Now()
	m.mu.Lock()
	retryAt := m.retryAt
	m.mu.Unlock()
	if now.Before(retryAt) {
		return nil, errors.New(m.hostErrorLocked())
	}
	if err := m.writeHostFile(); err != nil {
		m.setHostError(err.Error())
		return nil, err
	}
	env := append(os.Environ(),
		"DSH_HOME="+filepath.Join(m.dir, ".dsh"),
		"OLY_PLUGIN_HOST=1",
	)
	h, err := startPluginHost(m.nodePath, m.hostFile, m.dir, env)
	if err != nil {
		m.mu.Lock()
		m.retryAt = now.Add(10 * time.Second)
		m.mu.Unlock()
		m.setHostError(err.Error())
		return nil, err
	}
	pingCtx, pingCancel := context.WithTimeout(context.Background(), pluginHostPingTimeout)
	_, pingErr := h.call(pingCtx, "ping", nil)
	pingCancel()
	if pingErr != nil {
		h.stop()
		m.mu.Lock()
		m.retryAt = now.Add(10 * time.Second)
		m.mu.Unlock()
		m.setHostError("插件宿主握手失败: " + pingErr.Error() + stderrSuffix(h))
		return nil, errors.New(m.hostErrorLocked())
	}

	records := m.enabledRecords()
	params := map[string]any{"plugins": pluginHostInput(records)}
	// 初始化用独立超时：第一条对话的 5s prepare 预算不该把正在加载的宿主掐死。
	initCtx, cancel := context.WithTimeout(context.Background(), pluginHostInitTimeout)
	defer cancel()
	raw, err := h.call(initCtx, "init", params)
	if err != nil {
		h.stop()
		m.mu.Lock()
		m.retryAt = now.Add(10 * time.Second)
		m.mu.Unlock()
		m.setHostError("插件加载失败: " + err.Error() + stderrSuffix(h))
		return nil, errors.New(m.hostErrorLocked())
	}
	var init hostInitResult
	if err := json.Unmarshal(raw, &init); err != nil {
		h.stop()
		m.setHostError("插件初始化返回无法解析: " + err.Error())
		return nil, errors.New(m.hostErrorLocked())
	}

	m.mu.Lock()
	m.host = h
	m.tools = append([]pluginToolInfo(nil), init.Tools...)
	m.hostInfo = map[string]hostPluginSummary{}
	for _, p := range init.Plugins {
		m.hostInfo[p.ID] = p
	}
	m.hostNode = init.Node
	m.hostErr = ""
	m.mu.Unlock()
	return h, nil
}

func pluginHostInput(records []pluginRecord) []map[string]any {
	out := make([]map[string]any, 0, len(records))
	for _, p := range records {
		item := map[string]any{"id": p.ID, "package": p.Package}
		if len(p.Config) > 0 {
			item["config"] = p.Config
		}
		out = append(out, item)
	}
	return out
}

func (m *pluginManager) writeHostFile() error {
	if err := os.MkdirAll(filepath.Dir(m.hostFile), 0o755); err != nil {
		return err
	}
	if err := os.MkdirAll(m.dir, 0o755); err != nil {
		return err
	}
	if err := ensurePluginPackageJSON(m.dir); err != nil {
		return err
	}
	return os.WriteFile(m.hostFile, pluginHostSource, 0o644)
}

func ensurePluginPackageJSON(dir string) error {
	p := filepath.Join(dir, "package.json")
	if _, err := os.Stat(p); err == nil {
		return nil
	}
	body := "{\n  \"name\": \"oly-dsh-plugins\",\n  \"private\": true,\n  \"version\": \"0.0.0\",\n  \"type\": \"module\"\n}\n"
	return os.WriteFile(p, []byte(body), 0o644)
}

func (m *pluginManager) setHostError(msg string) {
	m.mu.Lock()
	m.hostErr = msg
	m.mu.Unlock()
}

func (m *pluginManager) hostErrorLocked() string {
	if m.hostErr != "" {
		return m.hostErr
	}
	return "插件宿主不可用"
}

func stderrSuffix(h *pluginHost) string {
	tail := h.stderrTail(1200)
	if tail == "" {
		return ""
	}
	return "；宿主输出: " + tail
}

// ── 对话前钩子 / 工具 ───────────────────────────────────────────────────

func (m *pluginManager) Prepare(ctx context.Context, userID, personaID, text string) (pluginPrepareResult, error) {
	if !m.hasEnabled() {
		return pluginPrepareResult{}, nil
	}
	if m.nodePath == "" {
		// 插件不可用不该影响聊天；管理台插件页会显示具体原因。
		return pluginPrepareResult{}, nil
	}
	m.mu.Lock()
	h := m.host
	m.mu.Unlock()
	if h == nil || h.done() {
		m.startAsync()
		return pluginPrepareResult{}, nil
	}
	cctx, cancel := context.WithTimeout(ctx, pluginPrepareTimeout)
	defer cancel()
	agentID := "oly:" + userID + ":" + personaID
	raw, err := h.call(cctx, "prepare", map[string]any{
		"agentId": agentID, "sessionId": agentID, "text": text, "turn": 1, "step": 1,
	})
	if err != nil {
		if errors.Is(err, context.DeadlineExceeded) {
			m.mu.Lock()
			if m.host == h {
				m.host = nil
			}
			m.mu.Unlock()
			h.stop()
		}
		return pluginPrepareResult{}, err
	}
	var res hostPrepareResult
	if err := json.Unmarshal(raw, &res); err != nil {
		return pluginPrepareResult{}, err
	}
	if len(res.Diagnostics) > 0 {
		log.Printf("插件 pre-step 诊断（%s）: %s", agentID, strings.Join(res.Diagnostics, " | "))
	}
	return pluginPrepareResult{Injected: res.Injected, Sections: res.Sections, Rejected: res.Rejected}, nil
}

func (m *pluginManager) ToolSpecs() []pluginToolInfo {
	m.mu.Lock()
	defer m.mu.Unlock()
	return append([]pluginToolInfo(nil), m.tools...)
}

func (m *pluginManager) RunTool(ctx context.Context, name, argsJSON string) (string, error) {
	m.mu.Lock()
	hasTools := len(m.tools) > 0
	host := m.host
	m.mu.Unlock()
	if !hasTools {
		return "", fmt.Errorf("插件没有注册工具")
	}
	if host == nil || host.done() {
		var err error
		host, err = m.ensureHost(ctx)
		if err != nil {
			return "", err
		}
		if err := ctx.Err(); err != nil {
			return "", err
		}
	}
	var args any
	if strings.TrimSpace(argsJSON) == "" {
		args = map[string]any{}
	} else if err := json.Unmarshal([]byte(argsJSON), &args); err != nil {
		return "", fmt.Errorf("工具参数不是合法 JSON: %w", err)
	}
	raw, err := host.call(ctx, "tool", map[string]any{
		"name": name, "args": args, "agentId": "oly-root", "callId": newToolCallID(),
	})
	if err != nil {
		if errors.Is(err, context.DeadlineExceeded) {
			m.mu.Lock()
			if m.host == host {
				m.host = nil
			}
			m.mu.Unlock()
			host.stop()
		}
		return "", err
	}
	var res hostToolResult
	if err := json.Unmarshal(raw, &res); err != nil {
		return "", err
	}
	if !res.OK {
		if res.Error == "" {
			res.Error = "工具调用失败"
		}
		return "", errors.New(res.Error)
	}
	return res.Text, nil
}

// ── 管理动作 ─────────────────────────────────────────────────────────────

func (m *pluginManager) List() pluginList {
	m.mu.Lock()
	defer m.mu.Unlock()
	out := pluginList{
		Node:        m.nodeVersion,
		NodeOK:      m.nodePath != "" && m.nodeError == "",
		NodeError:   m.nodeError,
		NodeWarning: m.nodeWarning,
		HostRunning: m.host != nil && !m.host.done(),
		HostError:   m.hostErr,
		Plugins:     []pluginView{},
		Tools:       []string{},
	}
	if out.HostRunning {
		for _, t := range m.tools {
			out.Tools = append(out.Tools, t.Name)
		}
	}
	sort.Strings(out.Tools)
	for _, rec := range m.manifest.Plugins {
		v := pluginView{
			ID: rec.ID, Package: rec.Package, Version: rec.Version, Source: rec.Source,
			Enabled: rec.Enabled, Config: rec.Config, InstalledAt: rec.InstalledAt,
			Status: "stopped",
		}
		if !rec.Enabled {
			v.Status = "disabled"
		}
		if sum, ok := m.hostInfo[rec.ID]; ok {
			v.Tools = sum.Tools
			v.Sections = sum.Sections
			v.Hooks = sum.Hooks
			v.PrependHooks = sum.PrependHooks
			v.IgnoredEvent = sum.IgnoredEvent
			if sum.Error != "" {
				v.Status = "error"
				v.Error = sum.Error
			} else if rec.Enabled && out.HostRunning {
				v.Status = "loaded"
			}
		} else if rec.Enabled && out.HostRunning {
			v.Status = "error"
			if v.Error == "" {
				v.Error = "宿主没有返回该插件（可能已被移除）"
			}
		}
		out.Plugins = append(out.Plugins, v)
	}
	return out
}

func (m *pluginManager) Install(ctx context.Context, source string, config json.RawMessage) (pluginView, error) {
	m.opMu.Lock()
	defer m.opMu.Unlock()

	source = strings.TrimSpace(source)
	if source == "" {
		return pluginView{}, errors.New("插件来源不能为空（npm 包名 / 本地目录 / .tgz / link:路径）")
	}
	if len(source) > pluginMaxSourceLen {
		return pluginView{}, errors.New("插件来源太长")
	}
	if strings.ContainsAny(source, "\x00\r\n") {
		return pluginView{}, errors.New("插件来源包含非法字符")
	}
	if m.npmPath == "" {
		return pluginView{}, errors.New("未找到 npm，无法安装插件")
	}
	if err := m.writeHostFile(); err != nil {
		return pluginView{}, err
	}

	expected := expectedPackageName(source)
	before := packageNamesInNodeModules(filepath.Join(m.dir, "node_modules"))
	cmdCtx, cancel := context.WithTimeout(ctx, pluginInstallTimeout)
	defer cancel()
	installArg := source
	if strings.HasPrefix(installArg, "link:") {
		// npm 不认 link: 协议（那是 pnpm/dsh 的写法）；给 npm 一个本地路径，
		// 它同样会用 symlink 装进 node_modules。
		installArg = strings.TrimPrefix(installArg, "link:")
	}
	args := []string{
		"install", "--prefix", m.dir,
		"--no-audit", "--no-fund", "--ignore-scripts", "--save-exact", "--save-prod",
		installArg,
	}
	out, err := runCommand(cmdCtx, m.npmPath, args...)
	if err != nil {
		return pluginView{}, fmt.Errorf("npm 安装失败: %v\n%s", err, clipText(out, 4000))
	}

	pkg, err := resolveInstalledPackage(m.dir, expected, before)
	if err != nil {
		return pluginView{}, err
	}
	rec := pluginRecord{
		Source:      source,
		Package:     pkg.Name,
		Version:     pkg.Version,
		Enabled:     true,
		Config:      normalizePluginConfig(config),
		InstalledAt: time.Now().Format(time.RFC3339),
	}

	m.mu.Lock()
	prev := cloneManifest(m.manifest)
	found := -1
	for i, p := range m.manifest.Plugins {
		if p.Package == pkg.Name {
			found = i
			break
		}
	}
	if found >= 0 {
		rec.ID = m.manifest.Plugins[found].ID
		if m.manifest.Plugins[found].Config != nil && len(rec.Config) == 0 {
			rec.Config = m.manifest.Plugins[found].Config
		}
		if m.manifest.Plugins[found].InstalledAt != "" {
			// keep the original install time on reinstall
			rec.InstalledAt = m.manifest.Plugins[found].InstalledAt
		}
		m.manifest.Plugins[found] = rec
	} else {
		rec.ID = m.pickPluginIDLocked(pkg.Name)
		m.manifest.Plugins = append(m.manifest.Plugins, rec)
	}
	if err := m.saveManifestLocked(); err != nil {
		m.manifest = prev
		m.mu.Unlock()
		return pluginView{}, err
	}
	m.mu.Unlock()

	if err := m.reloadLocked(ctx); err != nil {
		// 插件已装上但没加载成功：保留记录，状态里带错误，方便改配置或卸载。
		log.Printf("插件 %s 安装后加载失败: %v", rec.Package, err)
	}
	for _, v := range m.List().Plugins {
		if v.ID == rec.ID {
			return v, nil
		}
	}
	return pluginView{ID: rec.ID, Package: rec.Package, Version: rec.Version, Source: rec.Source,
		Enabled: rec.Enabled, Config: rec.Config, InstalledAt: rec.InstalledAt, Status: "error",
		Error: m.hostErrorSnapshot()}, nil
}

func (m *pluginManager) Update(ctx context.Context, id string, enabled *bool, config json.RawMessage, resetConfig bool) (pluginView, error) {
	m.opMu.Lock()
	defer m.opMu.Unlock()
	if !pluginIDPattern.MatchString(id) {
		return pluginView{}, errors.New("插件 id 不合法")
	}
	m.mu.Lock()
	idx := -1
	for i, p := range m.manifest.Plugins {
		if p.ID == id {
			idx = i
			break
		}
	}
	if idx < 0 {
		m.mu.Unlock()
		return pluginView{}, errors.New("插件不存在")
	}
	prev := cloneManifest(m.manifest)
	if enabled != nil {
		m.manifest.Plugins[idx].Enabled = *enabled
	}
	if resetConfig {
		m.manifest.Plugins[idx].Config = nil
	} else if config != nil {
		m.manifest.Plugins[idx].Config = normalizePluginConfig(config)
	}
	if err := m.saveManifestLocked(); err != nil {
		m.manifest = prev
		m.mu.Unlock()
		return pluginView{}, err
	}
	m.mu.Unlock()
	if err := m.reloadLocked(ctx); err != nil {
		log.Printf("插件 %s 重新加载失败: %v", id, err)
	}
	for _, v := range m.List().Plugins {
		if v.ID == id {
			return v, nil
		}
	}
	return pluginView{}, errors.New("插件不存在")
}

func (m *pluginManager) Remove(ctx context.Context, id string) error {
	m.opMu.Lock()
	defer m.opMu.Unlock()
	if !pluginIDPattern.MatchString(id) {
		return errors.New("插件 id 不合法")
	}
	m.mu.Lock()
	idx := -1
	for i, p := range m.manifest.Plugins {
		if p.ID == id {
			idx = i
			break
		}
	}
	if idx < 0 {
		m.mu.Unlock()
		return errors.New("插件不存在")
	}
	pkg := m.manifest.Plugins[idx].Package
	prev := cloneManifest(m.manifest)
	m.manifest.Plugins = append(m.manifest.Plugins[:idx], m.manifest.Plugins[idx+1:]...)
	if err := m.saveManifestLocked(); err != nil {
		m.manifest = prev
		m.mu.Unlock()
		return err
	}
	m.mu.Unlock()

	if m.npmPath != "" && pkg != "" {
		cctx, cancel := context.WithTimeout(ctx, pluginInstallTimeout)
		defer cancel()
		if out, err := runCommand(cctx, m.npmPath, "remove", "--prefix", m.dir, "--no-audit", "--no-fund", "--ignore-scripts", pkg); err != nil {
			log.Printf("插件 %s 的 npm 包移除失败（清单已删）: %v %s", pkg, err, clipText(out, 800))
		}
	}
	return m.reloadLocked(ctx)
}

func (m *pluginManager) Reload(ctx context.Context) error {
	m.opMu.Lock()
	defer m.opMu.Unlock()
	return m.reloadLocked(ctx)
}

func (m *pluginManager) reloadLocked(ctx context.Context) error {
	m.hostMu.Lock()
	m.mu.Lock()
	old := m.host
	m.host = nil
	m.tools = nil
	m.hostInfo = map[string]hostPluginSummary{}
	m.hostErr = ""
	m.mu.Unlock()
	m.hostMu.Unlock()
	if old != nil {
		old.stop()
	}
	if !m.hasEnabled() {
		return nil
	}
	_, err := m.ensureHost(ctx)
	return err
}

func (m *pluginManager) Close() {
	m.hostMu.Lock()
	defer m.hostMu.Unlock()
	m.mu.Lock()
	old := m.host
	m.host = nil
	m.mu.Unlock()
	if old != nil {
		old.stop()
	}
}

func (m *pluginManager) hostErrorSnapshot() string {
	m.mu.Lock()
	defer m.mu.Unlock()
	return m.hostErr
}

// ── 安装辅助 ─────────────────────────────────────────────────────────────

type installedPackage struct {
	Name    string
	Version string
}

func expectedPackageName(source string) string {
	s := source
	for _, prefix := range []string{"link:", "file:"} {
		if strings.HasPrefix(s, prefix) {
			s = strings.TrimPrefix(s, prefix)
			if info, err := os.Stat(s); err == nil {
				if info.IsDir() {
					if pkg, err := readPackageJSON(filepath.Join(s, "package.json")); err == nil {
						return pkg.Name
					}
				}
			}
			return ""
		}
	}
	if info, err := os.Stat(s); err == nil && info.IsDir() {
		if pkg, err := readPackageJSON(filepath.Join(s, "package.json")); err == nil {
			return pkg.Name
		}
		return ""
	}
	if strings.HasSuffix(strings.ToLower(s), ".tgz") || strings.HasSuffix(strings.ToLower(s), ".tar.gz") {
		if name, err := packageNameFromTarball(s); err == nil {
			return name
		}
		return ""
	}
	return parseNpmPackageName(s)
}

func parseNpmPackageName(spec string) string {
	s := strings.TrimSpace(spec)
	if s == "" {
		return ""
	}
	if strings.HasPrefix(s, "@") {
		slash := strings.Index(s, "/")
		if slash <= 1 {
			return ""
		}
		rest := s[slash+1:]
		if at := strings.Index(rest, "@"); at >= 0 {
			rest = rest[:at]
		}
		name := s[:slash+1] + rest
		if validPackageName(name) {
			return name
		}
		return ""
	}
	name := s
	if at := strings.Index(name, "@"); at > 0 {
		name = name[:at]
	}
	if validPackageName(name) {
		return name
	}
	return ""
}

func validPackageName(name string) bool {
	if name == "" || len(name) > 214 {
		return false
	}
	if strings.HasPrefix(name, "@") {
		// 作用域包：只能有一个 /，拆开的两段都不能为空。
		rest := strings.TrimPrefix(name, "@")
		if strings.ContainsAny(rest, "\\ \t:") || strings.Count(rest, "/") != 1 {
			return false
		}
		scope, pkg, _ := strings.Cut(rest, "/")
		if scope == "" || pkg == "" {
			return false
		}
	} else if strings.ContainsAny(name, "\\ \t:/") {
		return false
	}
	if strings.HasPrefix(name, ".") || strings.HasSuffix(name, ".") {
		return false
	}
	return true
}

func readPackageJSON(path string) (installedPackage, error) {
	raw, err := os.ReadFile(path)
	if err != nil {
		return installedPackage{}, err
	}
	var pkg struct {
		Name    string `json:"name"`
		Version string `json:"version"`
	}
	if err := json.Unmarshal(raw, &pkg); err != nil {
		return installedPackage{}, err
	}
	if strings.TrimSpace(pkg.Name) == "" {
		return installedPackage{}, errors.New("package.json 缺少 name")
	}
	return installedPackage{Name: pkg.Name, Version: pkg.Version}, nil
}

func packageNameFromTarball(path string) (string, error) {
	f, err := os.Open(path)
	if err != nil {
		return "", err
	}
	defer f.Close()
	gz, err := gzip.NewReader(f)
	if err != nil {
		return "", err
	}
	defer gz.Close()
	tr := tar.NewReader(gz)
	for {
		hdr, err := tr.Next()
		if errors.Is(err, io.EOF) {
			break
		}
		if err != nil {
			return "", err
		}
		clean := filepath.ToSlash(hdr.Name)
		if clean == "package/package.json" || strings.HasSuffix(clean, "/package.json") {
			raw, err := io.ReadAll(io.LimitReader(tr, 1<<20))
			if err != nil {
				return "", err
			}
			var pkg struct {
				Name string `json:"name"`
			}
			if err := json.Unmarshal(raw, &pkg); err != nil {
				return "", err
			}
			if pkg.Name != "" {
				return pkg.Name, nil
			}
		}
	}
	return "", errors.New("tarball 里没有 package.json")
}

func resolveInstalledPackage(dir, expected string, before map[string]bool) (installedPackage, error) {
	nm := filepath.Join(dir, "node_modules")
	if expected != "" && validPackageName(expected) {
		if pkg, err := readPackageJSON(filepath.Join(nm, filepath.FromSlash(expected), "package.json")); err == nil {
			return pkg, nil
		}
	}
	found := installedPackagesIn(nm)
	if expected != "" {
		if pkg, ok := found[expected]; ok {
			return pkg, nil
		}
	}
	added := make([]installedPackage, 0, 1)
	for name, pkg := range found {
		if !before[name] {
			added = append(added, pkg)
		}
	}
	if len(added) == 1 {
		return added[0], nil
	}
	if len(found) == 1 {
		for _, pkg := range found {
			return pkg, nil
		}
	}
	return installedPackage{}, fmt.Errorf("安装后无法确定插件包（node_modules 里有 %d 个候选）", len(found))
}

func packageNamesInNodeModules(nm string) map[string]bool {
	pkgs := installedPackagesIn(nm)
	out := make(map[string]bool, len(pkgs))
	for name := range pkgs {
		out[name] = true
	}
	return out
}

func installedPackagesIn(nm string) map[string]installedPackage {
	out := map[string]installedPackage{}
	entries, err := os.ReadDir(nm)
	if err != nil {
		return out
	}
	for _, e := range entries {
		if strings.HasPrefix(e.Name(), ".") {
			continue
		}
		if strings.HasPrefix(e.Name(), "@") {
			scoped, err := os.ReadDir(filepath.Join(nm, e.Name()))
			if err != nil {
				continue
			}
			for _, s := range scoped {
				if !s.IsDir() {
					continue
				}
				name := e.Name() + "/" + s.Name()
				if pkg, err := readPackageJSON(filepath.Join(nm, e.Name(), s.Name(), "package.json")); err == nil {
					out[name] = pkg
				}
			}
			continue
		}
		if !e.IsDir() {
			continue
		}
		if pkg, err := readPackageJSON(filepath.Join(nm, e.Name(), "package.json")); err == nil {
			out[e.Name()] = pkg
		}
	}
	return out
}

func (m *pluginManager) pickPluginIDLocked(pkg string) string {
	id := sanitizePluginID(pkg)
	existing := map[string]bool{}
	for _, p := range m.manifest.Plugins {
		existing[p.ID] = true
	}
	if !existing[id] {
		return id
	}
	for i := 2; i < 1000; i++ {
		candidate := fmt.Sprintf("%s-%d", id, i)
		if !existing[candidate] {
			return candidate
		}
	}
	return id + "-x"
}

func sanitizePluginID(s string) string {
	s = strings.ToLower(strings.TrimSpace(s))
	var b strings.Builder
	for _, r := range s {
		switch {
		case r >= 'a' && r <= 'z', r >= '0' && r <= '9', r == '-', r == '_', r == '.':
			b.WriteRune(r)
		default:
			b.WriteByte('-')
		}
	}
	out := strings.Trim(b.String(), "-._")
	if out == "" {
		out = "plugin"
	}
	if len(out) > 64 {
		out = out[:64]
	}
	return out
}

func normalizePluginConfig(raw json.RawMessage) json.RawMessage {
	if len(raw) == 0 {
		return nil
	}
	var v any
	if err := json.Unmarshal(raw, &v); err != nil {
		return raw
	}
	if v == nil {
		return nil
	}
	if _, ok := v.(map[string]any); !ok {
		return raw
	}
	compact, err := json.Marshal(v)
	if err != nil {
		return raw
	}
	return compact
}

func cloneManifest(m pluginManifest) pluginManifest {
	out := pluginManifest{Version: m.Version, Plugins: make([]pluginRecord, len(m.Plugins))}
	copy(out.Plugins, m.Plugins)
	return out
}

// ── 宿主客户端 ───────────────────────────────────────────────────────────

type hostResponse struct {
	ID     int64           `json:"id"`
	OK     bool            `json:"ok"`
	Result json.RawMessage `json:"result"`
	Error  string          `json:"error"`
}

type pluginHost struct {
	cmd    *exec.Cmd
	stdin  io.WriteCloser
	doneCh chan struct{}
	err    error
	stderr *tailBuffer

	writeMu sync.Mutex
	pendMu  sync.Mutex
	pending map[int64]chan hostResponse
	nextID  int64
}

func startPluginHost(node, hostFile, workDir string, env []string) (*pluginHost, error) {
	cmd := exec.Command(node, hostFile)
	cmd.Dir = workDir
	cmd.Env = env
	stdin, err := cmd.StdinPipe()
	if err != nil {
		return nil, err
	}
	stdout, err := cmd.StdoutPipe()
	if err != nil {
		return nil, err
	}
	stderrPipe, err := cmd.StderrPipe()
	if err != nil {
		return nil, err
	}
	h := &pluginHost{
		cmd: cmd, stdin: stdin, doneCh: make(chan struct{}),
		stderr: newTailBuffer(32 * 1024), pending: map[int64]chan hostResponse{},
	}
	if err := cmd.Start(); err != nil {
		return nil, err
	}
	go h.readLoop(stdout)
	go h.stderrLoop(stderrPipe)
	go func() {
		h.err = cmd.Wait()
		close(h.doneCh)
		h.failPending(fmt.Errorf("插件宿主已退出: %v", h.err))
	}()
	return h, nil
}

func (h *pluginHost) done() bool {
	select {
	case <-h.doneCh:
		return true
	default:
		return false
	}
}

func (h *pluginHost) readLoop(r io.Reader) {
	sc := bufio.NewScanner(r)
	sc.Buffer(make([]byte, 64*1024), 8*1024*1024)
	for sc.Scan() {
		line := strings.TrimSpace(sc.Text())
		if line == "" {
			continue
		}
		var resp hostResponse
		if err := json.Unmarshal([]byte(line), &resp); err != nil {
			continue
		}
		h.pendMu.Lock()
		ch := h.pending[resp.ID]
		delete(h.pending, resp.ID)
		h.pendMu.Unlock()
		if ch != nil {
			ch <- resp
		}
	}
}

func (h *pluginHost) stderrLoop(r io.Reader) {
	sc := bufio.NewScanner(r)
	sc.Buffer(make([]byte, 64*1024), 256*1024)
	for sc.Scan() {
		line := sc.Text()
		h.stderr.WriteString(line + "\n")
		if strings.Contains(line, "SQLite is an experimental feature") ||
			strings.Contains(line, "node --trace-warnings") {
			continue
		}
		log.Printf("[plugin-host] %s", line)
	}
}

func (h *pluginHost) failPending(err error) {
	h.pendMu.Lock()
	pending := h.pending
	h.pending = map[int64]chan hostResponse{}
	h.pendMu.Unlock()
	for _, ch := range pending {
		close(ch)
	}
	_ = err
}

func (h *pluginHost) call(ctx context.Context, method string, params any) (json.RawMessage, error) {
	if h.done() {
		return nil, errors.New("插件宿主未运行")
	}
	h.pendMu.Lock()
	id := h.nextID
	h.nextID++
	ch := make(chan hostResponse, 1)
	h.pending[id] = ch
	h.pendMu.Unlock()
	defer func() {
		h.pendMu.Lock()
		delete(h.pending, id)
		h.pendMu.Unlock()
	}()

	body, err := json.Marshal(map[string]any{"id": id, "method": method, "params": params})
	if err != nil {
		return nil, err
	}
	h.writeMu.Lock()
	_, err = h.stdin.Write(append(body, '\n'))
	h.writeMu.Unlock()
	if err != nil {
		return nil, err
	}
	select {
	case resp, ok := <-ch:
		if !ok {
			return nil, errors.New("插件宿主已退出")
		}
		if !resp.OK {
			if resp.Error == "" {
				resp.Error = "插件宿主返回错误"
			}
			return nil, errors.New(resp.Error)
		}
		return resp.Result, nil
	case <-ctx.Done():
		return nil, ctx.Err()
	case <-h.doneCh:
		return nil, fmt.Errorf("插件宿主已退出: %v", h.err)
	}
}

func (h *pluginHost) stop() {
	if h.done() {
		return
	}
	ctx, cancel := context.WithTimeout(context.Background(), 2*time.Second)
	_, _ = h.call(ctx, "shutdown", nil)
	cancel()
	_ = h.stdin.Close()
	select {
	case <-h.doneCh:
	case <-time.After(3 * time.Second):
		if h.cmd.Process != nil {
			_ = h.cmd.Process.Kill()
		}
		<-h.doneCh
	}
}

func (h *pluginHost) stderrTail(max int) string {
	return h.stderr.Tail(max)
}

// ── 小工具 ───────────────────────────────────────────────────────────────

func runCommand(ctx context.Context, bin string, args ...string) (string, error) {
	cmd := exec.CommandContext(ctx, bin, args...)
	cmd.Env = append(os.Environ(), "npm_config_update_notifier=false")
	var buf strings.Builder
	cmd.Stdout = &buf
	cmd.Stderr = &buf
	err := cmd.Run()
	return buf.String(), err
}

func clipText(s string, max int) string {
	if len(s) <= max {
		return s
	}
	return s[:max] + "…"
}

func newToolCallID() string {
	return fmt.Sprintf("oly-%d", time.Now().UnixNano())
}

func pluginBootLabel(m *pluginManager) string {
	if m == nil {
		return "未接入"
	}
	list := m.List()
	enabled := 0
	for _, p := range list.Plugins {
		if p.Enabled {
			enabled++
		}
	}
	if !list.NodeOK {
		msg := list.NodeError
		if msg == "" {
			msg = "Node 不可用"
		}
		return msg
	}
	label := fmt.Sprintf("Node %s · 已装 %d · 启用 %d", list.Node, len(list.Plugins), enabled)
	if list.NodeWarning != "" {
		label += "（" + list.NodeWarning + "）"
	}
	return label
}

type tailBuffer struct {
	mu  sync.Mutex
	buf []byte
	max int
}

func newTailBuffer(max int) *tailBuffer { return &tailBuffer{max: max} }

func (t *tailBuffer) WriteString(s string) {
	t.mu.Lock()
	defer t.mu.Unlock()
	t.buf = append(t.buf, s...)
	if len(t.buf) > t.max {
		t.buf = t.buf[len(t.buf)-t.max:]
	}
}

func (t *tailBuffer) Tail(max int) string {
	t.mu.Lock()
	defer t.mu.Unlock()
	if max > len(t.buf) {
		max = len(t.buf)
	}
	if max <= 0 {
		return ""
	}
	return strings.TrimSpace(string(t.buf[len(t.buf)-max:]))
}
