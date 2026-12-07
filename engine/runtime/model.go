package runtime

import (
	"bytes"
	"context"
	"encoding/json"
	"fmt"
	"io"
	"net/http"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"time"

	"oly/engine/world"
)

// ToolSpec 是 DSH 插件注册给模型的一件工具（OpenAI tools 形状）。
type ToolSpec struct {
	Name        string
	Description string
	Parameters  json.RawMessage
}

// ToolHandler 执行一次插件工具调用，返回给模型看的文本。
type ToolHandler func(ctx context.Context, name, argsJSON string) (string, error)

// ReplyRequest 是一次生成的输入。记忆块单独给，放在最后一条用户消息里。
type ReplyRequest struct {
	UserID   string // 用户世界 id：决定用哪份模型配置（空 = 全局默认）
	Persona  world.Persona
	Room     *world.Room
	System   string
	MemBlock string
	History  []world.Message
	UserText string

	// DSH 插件兼容层：ExtraUser 是 pre-step 注入的消息（紧贴用户发言之后），
	// Tools/RunTool 是插件注册的工具。任何一项为空都走普通单轮对话。
	ExtraUser []string
	Tools     []ToolSpec
	RunTool   ToolHandler
}

// Client 是 OpenAI 兼容客户端。没有 Key 时退化为 mock，但 mock 必须打标记。
type Client struct {
	Endpoint string
	Key      string
	Model    string
	HTTP     *http.Client

	dataDir string
	mu      sync.RWMutex
	users   map[string]userModelCache
}

// UserModelConfig 是每用户模型配置（data/<uid>/model.json）。
// 字段名与全局 data/settings.json 保持一致，方便同一套表单复用。
type UserModelConfig struct {
	APIEndpoint string `json:"apiEndpoint,omitempty"`
	APIKey      string `json:"apiKey,omitempty"`
	Model       string `json:"model,omitempty"`
}

type userModelCache struct {
	cfg    UserModelConfig
	mod    time.Time
	size   int64
	exists bool
}

// NewClient 依次读环境变量、dataDir/settings.json、默认值。
func NewClient(dataDir string) *Client {
	c := &Client{
		Endpoint: "https://api.deepseek.com/v1",
		Model:    "deepseek-chat",
		HTTP:     &http.Client{Timeout: 40 * time.Second},
		dataDir:  dataDir,
		users:    map[string]userModelCache{},
	}
	if p := filepath.Join(dataDir, "settings.json"); p != "" {
		if raw, err := os.ReadFile(p); err == nil {
			var s struct {
				Endpoint string `json:"apiEndpoint"`
				Key      string `json:"apiKey"`
				Model    string `json:"model"`
			}
			if json.Unmarshal(raw, &s) == nil {
				if s.Endpoint != "" {
					c.Endpoint = s.Endpoint
				}
				if s.Model != "" {
					c.Model = s.Model
				}
				c.Key = s.Key
			}
		}
	}
	if v := os.Getenv("OLY_ENDPOINT"); v != "" {
		c.Endpoint = v
	}
	if v := os.Getenv("OLY_MODEL"); v != "" {
		c.Model = v
	}
	if v := os.Getenv("OLY_API_KEY"); v != "" {
		c.Key = v
	}
	return c
}

// Label 给顶栏显示全局默认链路。
func (c *Client) Label() string {
	if c.Key == "" {
		return "mock"
	}
	return c.Model
}

// Real 报告全局默认链路是否有真实模型可用。
func (c *Client) Real() bool { return c.Key != "" }

// LabelFor 给某个用户世界显示实际模型名（每用户配置可覆盖全局）。
func (c *Client) LabelFor(uid string) string {
	cfg, _ := c.effective(uid)
	if cfg.APIKey == "" {
		return "mock"
	}
	return cfg.Model
}

// RealFor 报告某个用户世界是否有真实模型可用（无 Key 时自主发言降级模板）。
func (c *Client) RealFor(uid string) bool {
	cfg, _ := c.effective(uid)
	return cfg.APIKey != ""
}

// EffectiveModel 是给 API 展示的脱敏视图（永远不返回 Key 本体）。
type EffectiveModel struct {
	Endpoint   string `json:"apiEndpoint"`
	Model      string `json:"model"`
	HasKey     bool   `json:"hasKey"`
	KeyHint    string `json:"keyHint,omitempty"`
	Customized bool   `json:"customized"`
}

// EffectiveFor 返回某用户实际生效的模型配置（脱敏）。
func (c *Client) EffectiveFor(uid string) EffectiveModel {
	cfg, custom := c.effective(uid)
	return EffectiveModel{
		Endpoint: cfg.APIEndpoint, Model: cfg.Model,
		HasKey: cfg.APIKey != "", KeyHint: keyHint(cfg.APIKey), Customized: custom,
	}
}

func keyHint(key string) string {
	if len(key) <= 4 {
		if key == "" {
			return ""
		}
		return "****"
	}
	return "****" + key[len(key)-4:]
}

// effective 合并全局默认与每用户覆盖：用户文件里的非空字段优先。
func (c *Client) effective(uid string) (UserModelConfig, bool) {
	cfg := UserModelConfig{APIEndpoint: c.Endpoint, APIKey: c.Key, Model: c.Model}
	over, ok := c.userConfig(uid)
	if over.APIEndpoint != "" {
		cfg.APIEndpoint = over.APIEndpoint
	}
	if over.APIKey != "" {
		cfg.APIKey = over.APIKey
	}
	if over.Model != "" {
		cfg.Model = over.Model
	}
	return cfg, ok
}

// userConfig 读 data/<uid>/model.json，按 mtime+size 缓存；文件不存在返回 ok=false。
func (c *Client) userConfig(uid string) (UserModelConfig, bool) {
	if uid == "" || c.dataDir == "" {
		return UserModelConfig{}, false
	}
	path := filepath.Join(c.dataDir, uid, "model.json")
	st, err := os.Stat(path)
	if err != nil {
		c.mu.Lock()
		delete(c.users, uid) // 文件删了，别让旧缓存继续生效
		c.mu.Unlock()
		return UserModelConfig{}, false
	}
	c.mu.RLock()
	cached, hit := c.users[uid]
	c.mu.RUnlock()
	if hit && cached.exists && cached.size == st.Size() && cached.mod.Equal(st.ModTime()) {
		return cached.cfg, true
	}
	raw, err := os.ReadFile(path)
	if err != nil {
		return UserModelConfig{}, false
	}
	var cfg UserModelConfig
	if err := json.Unmarshal(raw, &cfg); err != nil {
		return UserModelConfig{}, false // 坏文件按未配置处理，别拖垮聊天
	}
	c.mu.Lock()
	c.users[uid] = userModelCache{cfg: cfg, mod: st.ModTime(), size: st.Size(), exists: true}
	c.mu.Unlock()
	return cfg, true
}

// InvalidateUser 清掉某用户的配置缓存（保存/删除后调用）。
func (c *Client) InvalidateUser(uid string) {
	c.mu.Lock()
	delete(c.users, uid)
	c.mu.Unlock()
}

// UserModelPath 返回每用户模型配置文件路径。
func UserModelPath(dataDir, uid string) string {
	return filepath.Join(dataDir, uid, "model.json")
}

// LoadUserModel 读每用户模型配置；文件不存在返回 ok=false。
func LoadUserModel(dataDir, uid string) (UserModelConfig, bool, error) {
	raw, err := os.ReadFile(UserModelPath(dataDir, uid))
	if os.IsNotExist(err) {
		return UserModelConfig{}, false, nil
	}
	if err != nil {
		return UserModelConfig{}, false, err
	}
	var cfg UserModelConfig
	if err := json.Unmarshal(raw, &cfg); err != nil {
		return UserModelConfig{}, false, fmt.Errorf("model.json 不是合法 JSON: %w", err)
	}
	return cfg, true, nil
}

// SaveUserModel 原子写每用户模型配置（0600，Key 不落成世界可读）。
func SaveUserModel(dataDir, uid string, cfg UserModelConfig) error {
	dir := filepath.Join(dataDir, uid)
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return err
	}
	raw, err := json.MarshalIndent(cfg, "", "  ")
	if err != nil {
		return err
	}
	tmp, err := os.CreateTemp(dir, ".model-*.tmp")
	if err != nil {
		return err
	}
	name := tmp.Name()
	defer os.Remove(name)
	if err := tmp.Chmod(0o600); err != nil {
		tmp.Close()
		return err
	}
	if _, err := tmp.Write(raw); err != nil {
		tmp.Close()
		return err
	}
	if err := tmp.Sync(); err != nil {
		tmp.Close()
		return err
	}
	if err := tmp.Close(); err != nil {
		return err
	}
	return os.Rename(name, UserModelPath(dataDir, uid))
}

// DeleteUserModel 删除每用户模型配置（回退全局默认）。
func DeleteUserModel(dataDir, uid string) error {
	err := os.Remove(UserModelPath(dataDir, uid))
	if os.IsNotExist(err) {
		return nil
	}
	return err
}

type chatMsg struct {
	Role       string         `json:"role"`
	Content    string         `json:"content"`
	ToolCalls  []chatToolCall `json:"tool_calls,omitempty"`
	ToolCallID string         `json:"tool_call_id,omitempty"`
}

type chatToolCall struct {
	ID       string `json:"id"`
	Type     string `json:"type"`
	Function struct {
		Name      string `json:"name"`
		Arguments string `json:"arguments"`
	} `json:"function"`
}

type modelReply struct {
	Content   string
	ToolCalls []chatToolCall
}

// Reply 调一次模型。失败必须显式返回错误，不许静默降级成模板。
// 插件工具走标准 OpenAI tools 循环：模型要工具 → 宿主执行 → 结果回填，最多 5 轮。
func (c *Client) Reply(ctx context.Context, req ReplyRequest) (string, bool, error) {
	cfg, _ := c.effective(req.UserID)
	if cfg.APIKey == "" {
		return mockReply(req), true, nil
	}

	msgs := []chatMsg{{Role: "system", Content: req.System}}
	for _, m := range req.History {
		role := "user"
		if m.Actor != "user" && m.Actor != "" {
			role = "assistant"
		}
		msgs = append(msgs, chatMsg{Role: role, Content: m.Text})
	}
	user := req.UserText
	if req.MemBlock != "" {
		user = req.MemBlock + "\n\n" + user
	}
	msgs = append(msgs, chatMsg{Role: "user", Content: user})
	for _, extra := range req.ExtraUser {
		if strings.TrimSpace(extra) != "" {
			msgs = append(msgs, chatMsg{Role: "user", Content: extra})
		}
	}

	tools := openAITools(req.Tools)
	for round := 0; ; round++ {
		out, err := c.doChat(ctx, cfg, msgs, tools)
		if err != nil {
			return "", false, err
		}
		if len(out.ToolCalls) == 0 {
			return strings.TrimSpace(out.Content), false, nil
		}
		if req.RunTool == nil || round >= 4 {
			// 模型要工具但宿主不可用：有正文就交正文，否则显式报错。
			if strings.TrimSpace(out.Content) != "" {
				return strings.TrimSpace(out.Content), false, nil
			}
			return "", false, fmt.Errorf("模型请求调用工具，但当前没有可执行的插件工具")
		}
		msgs = append(msgs, chatMsg{Role: "assistant", ToolCalls: out.ToolCalls})
		for _, call := range out.ToolCalls {
			text, terr := req.RunTool(ctx, call.Function.Name, call.Function.Arguments)
			if terr != nil {
				text = "工具调用失败：" + terr.Error()
			}
			if strings.TrimSpace(text) == "" {
				text = "（工具没有返回内容）"
			}
			msgs = append(msgs, chatMsg{Role: "tool", Content: text, ToolCallID: call.ID})
		}
	}
}

func openAITools(specs []ToolSpec) []map[string]any {
	out := make([]map[string]any, 0, len(specs))
	for _, spec := range specs {
		if spec.Name == "" {
			continue
		}
		params := spec.Parameters
		if len(params) == 0 || !json.Valid(params) {
			params = json.RawMessage(`{"type":"object","properties":{}}`)
		}
		out = append(out, map[string]any{
			"type": "function",
			"function": map[string]any{
				"name":        spec.Name,
				"description": spec.Description,
				"parameters":  params,
			},
		})
	}
	return out
}

func (c *Client) doChat(ctx context.Context, cfg UserModelConfig, msgs []chatMsg, tools []map[string]any) (modelReply, error) {
	body := map[string]any{
		"model":       cfg.Model,
		"messages":    msgs,
		"max_tokens":  800,
		"temperature": 0.85,
	}
	if len(tools) > 0 {
		body["tools"] = tools
		body["tool_choice"] = "auto"
		body["max_tokens"] = 1200
	}
	rawBody, _ := json.Marshal(body)
	endpoint := strings.TrimRight(cfg.APIEndpoint, "/") + "/chat/completions"
	httpReq, err := http.NewRequestWithContext(ctx, "POST", endpoint, bytes.NewReader(rawBody))
	if err != nil {
		return modelReply{}, err
	}
	httpReq.Header.Set("Content-Type", "application/json")
	httpReq.Header.Set("Authorization", "Bearer "+cfg.APIKey)

	resp, err := c.HTTP.Do(httpReq)
	if err != nil {
		return modelReply{}, fmt.Errorf("模型请求失败（%s）：%w", endpoint, err)
	}
	defer resp.Body.Close()
	raw, _ := io.ReadAll(resp.Body)

	var parsed struct {
		Choices []struct {
			Message struct {
				Content   string         `json:"content"`
				ToolCalls []chatToolCall `json:"tool_calls"`
			} `json:"message"`
		} `json:"choices"`
		Error *struct {
			Message string `json:"message"`
		} `json:"error"`
	}
	if err := json.Unmarshal(raw, &parsed); err != nil {
		return modelReply{}, fmt.Errorf("接口返回无法解析：%s", strings.TrimSpace(string(raw)))
	}
	if parsed.Error != nil {
		return modelReply{}, fmt.Errorf("接口错误：%s", parsed.Error.Message)
	}
	if len(parsed.Choices) == 0 {
		return modelReply{}, fmt.Errorf("接口没有返回 choices")
	}
	return modelReply{
		Content:   parsed.Choices[0].Message.Content,
		ToolCalls: parsed.Choices[0].Message.ToolCalls,
	}, nil
}

// mockReply 不编造“真实模型”的体验，但会用上检索到的记忆，
// 这样没有 Key 的时候也能看见「紧贴发言的第二人称记忆」在起作用。
func mockReply(req ReplyRequest) string {
	name := req.Persona.Name
	line := pick(req.Persona.ID)
	if req.MemBlock != "" {
		first := firstBullet(req.MemBlock)
		if first != "" {
			return fmt.Sprintf("*%s 顿了顿* 你之前说过「%s」……这件事我记着。\n%s", name, first, line)
		}
	}
	return fmt.Sprintf("*%s 抬眼看你* %s", name, line)
}

func firstBullet(block string) string {
	for _, l := range strings.Split(block, "\n") {
		l = strings.TrimSpace(strings.TrimPrefix(strings.TrimSpace(l), "·"))
		l = strings.TrimSpace(strings.TrimPrefix(l, "你提过："))
		if l != "" && !strings.Contains(l, "我记得的事") {
			return l
		}
	}
	return ""
}

var mockLines = map[string][]string{
	"seed-1": {"月亮今晚很安静。你有什么话，就说吧。", "……我听着。别急。", "风有点凉，站过来些。"},
	"seed-2": {"欸，你来得正好！我刚想找人说话。", "今天学院的浮空灯又坏了两盏，笑死。", "你说的这个，我还真没想过。"},
}

func pick(id string) string {
	lines := mockLines[id]
	if len(lines) == 0 {
		return "嗯，我在听。"
	}
	return lines[int(time.Now().UnixNano())%len(lines)]
}
