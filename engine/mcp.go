package main

// MCP（Model Context Protocol）stdio 服务端。
//
// 传输：换行分隔的 JSON-RPC 2.0，一行一条消息，UTF-8。
// stdout 只写协议消息（日志一律走 stderr / log 包），每个响应整行一次写出。
// 工具只复用引擎已有能力：用户注册表、调度器、UserWorld 的聊天 / 记忆 / 卡库接口。

import (
	"bufio"
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"io"
	"log"
	"strings"
	"sync"
	"time"

	"oly/engine/world"
)

const (
	defaultMCPProtocolVersion = "2024-11-05"
	maxMCPLineBytes           = 1 << 20
)

// ── JSON-RPC 2.0 ─────────────────────────────────────────────────────────

type mcpRPCRequest struct {
	JSONRPC string          `json:"jsonrpc"`
	ID      json.RawMessage `json:"id"`
	Method  string          `json:"method"`
	Params  json.RawMessage `json:"params"`
}

type mcpRPCError struct {
	Code    int    `json:"code"`
	Message string `json:"message"`
}

type mcpRPCResponse struct {
	JSONRPC string          `json:"jsonrpc"`
	ID      json.RawMessage `json:"id"`
	Result  any             `json:"result,omitempty"`
	Error   *mcpRPCError    `json:"error,omitempty"`
}

// mcpServer 是 stdio 上的一次会话。Serve 逐行处理，写 stdout 时加锁串行。
type mcpServer struct {
	data    string
	sc      *world.Scheduler
	reg     *userRegistry
	gen     runtimeClient
	version string

	mu  sync.Mutex
	out io.Writer
}

func newMCPServer(dataDir string, sc *world.Scheduler, reg *userRegistry, gen runtimeClient, version string) *mcpServer {
	m := &mcpServer{data: dataDir, sc: sc, reg: reg, gen: gen, version: version}
	// 世界懒建，生成器必须在建世界前挂上（main 已挂时这里只是幂等重设）。
	if sc != nil && gen.c != nil {
		sc.SetGenerator(gen)
	}
	return m
}

// Serve 从 in 逐行读 JSON-RPC，把响应写进 out。stdin EOF 视为正常退出。
func (m *mcpServer) Serve(in io.Reader, out io.Writer) error {
	m.mu.Lock()
	m.out = out
	m.mu.Unlock()

	br := bufio.NewReaderSize(in, 64*1024)
	for {
		line, tooLong, err := readMCPLine(br, maxMCPLineBytes)
		if tooLong {
			log.Printf("mcp: 输入行超过 %d 字节，已丢弃", maxMCPLineBytes)
			if werr := m.respondError(nil, -32700, "parse error: line too long"); werr != nil {
				return werr
			}
		} else if len(bytes.TrimSpace(line)) > 0 {
			if herr := m.handleLine(line); herr != nil {
				return herr
			}
		}
		if err != nil {
			if errors.Is(err, io.EOF) {
				return nil
			}
			return err
		}
	}
}

// readMCPLine 读一整行（不含换行）；超过 limit 的行走完但丢弃，并报告 tooLong。
func readMCPLine(r *bufio.Reader, limit int) (line []byte, tooLong bool, err error) {
	for {
		frag, isPrefix, rerr := r.ReadLine()
		if rerr != nil {
			return line, tooLong, rerr
		}
		if !tooLong {
			if len(line)+len(frag) > limit {
				line = nil
				tooLong = true
			} else {
				line = append(line, frag...)
			}
		}
		if !isPrefix {
			return line, tooLong, nil
		}
	}
}

func (m *mcpServer) handleLine(line []byte) error {
	line = bytes.TrimSpace(line)
	if len(line) == 0 {
		return nil
	}
	if !json.Valid(line) {
		return m.respondError(extractMCPID(line), -32700, "parse error")
	}
	var req mcpRPCRequest
	if err := json.Unmarshal(line, &req); err != nil {
		return m.respondError(extractMCPID(line), -32700, "parse error")
	}
	return m.handleRequest(&req)
}

func (m *mcpServer) handleRequest(req *mcpRPCRequest) error {
	hasID := len(req.ID) > 0

	switch req.Method {
	case "initialize":
		version := defaultMCPProtocolVersion
		if len(req.Params) > 0 {
			var p struct {
				ProtocolVersion string `json:"protocolVersion"`
			}
			if err := json.Unmarshal(req.Params, &p); err != nil {
				if hasID {
					return m.respondError(req.ID, -32602, "invalid params")
				}
				return nil
			}
			if p.ProtocolVersion != "" {
				version = p.ProtocolVersion
			}
		}
		if !hasID {
			return nil
		}
		return m.respond(req.ID, mcpInitializeResult{
			ProtocolVersion: version,
			Capabilities:    mcpCapabilities{},
			ServerInfo:      mcpServerInfo{Name: "oly-engine", Version: m.version},
		})
	case "notifications/initialized", "notifications/cancelled":
		return nil
	case "ping":
		if !hasID {
			return nil
		}
		return m.respond(req.ID, struct{}{})
	case "tools/list":
		if !hasID {
			return nil
		}
		return m.respond(req.ID, mcpToolsListResult{Tools: mcpToolDefs()})
	case "tools/call":
		if len(req.Params) == 0 || string(bytes.TrimSpace(req.Params)) == "null" {
			if hasID {
				return m.respondError(req.ID, -32602, "invalid params")
			}
			return nil
		}
		var call struct {
			Name      string          `json:"name"`
			Arguments json.RawMessage `json:"arguments"`
		}
		if err := json.Unmarshal(req.Params, &call); err != nil {
			if hasID {
				return m.respondError(req.ID, -32602, "invalid params")
			}
			return nil
		}
		res, rerr := m.callTool(call.Name, call.Arguments)
		if rerr != nil {
			if hasID {
				return m.respondError(req.ID, rerr.Code, rerr.Message)
			}
			return nil
		}
		if !hasID {
			return nil
		}
		return m.respond(req.ID, res)
	default:
		if !hasID {
			return nil
		}
		return m.respondError(req.ID, -32601, "method not found")
	}
}

// extractMCPID 尽量从非法 JSON 里取出顶层 id（-32700 响应需要回带）。
func extractMCPID(line []byte) json.RawMessage {
	dec := json.NewDecoder(bytes.NewReader(line))
	dec.UseNumber()
	depth := 0
	expectID := false
	for {
		tok, err := dec.Token()
		if err != nil {
			return nil
		}
		if expectID {
			if _, ok := tok.(json.Delim); ok {
				return nil
			}
			raw, err := json.Marshal(tok)
			if err != nil {
				return nil
			}
			return raw
		}
		switch t := tok.(type) {
		case json.Delim:
			switch t {
			case '{':
				depth++
			case '}':
				depth--
			}
		case string:
			if depth == 1 && t == "id" {
				expectID = true
			}
		}
	}
}

func (m *mcpServer) respond(id json.RawMessage, result any) error {
	return m.write(mcpRPCResponse{JSONRPC: "2.0", ID: id, Result: result})
}

func (m *mcpServer) respondError(id json.RawMessage, code int, message string) error {
	return m.write(mcpRPCResponse{JSONRPC: "2.0", ID: id, Error: &mcpRPCError{Code: code, Message: message}})
}

func (m *mcpServer) write(resp mcpRPCResponse) error {
	raw, err := json.Marshal(resp)
	if err != nil {
		return err
	}
	raw = append(raw, '\n')

	m.mu.Lock()
	defer m.mu.Unlock()
	if m.out == nil {
		return errors.New("mcp: 输出未初始化")
	}
	_, err = m.out.Write(raw)
	return err
}

// ── 协议结果类型 ─────────────────────────────────────────────────────────

type mcpServerInfo struct {
	Name    string `json:"name"`
	Version string `json:"version"`
}

type mcpCapabilities struct {
	Tools struct{} `json:"tools"`
}

type mcpInitializeResult struct {
	ProtocolVersion string          `json:"protocolVersion"`
	Capabilities    mcpCapabilities `json:"capabilities"`
	ServerInfo      mcpServerInfo   `json:"serverInfo"`
}

type mcpTool struct {
	Name        string         `json:"name"`
	Description string         `json:"description"`
	InputSchema map[string]any `json:"inputSchema"`
}

type mcpToolsListResult struct {
	Tools []mcpTool `json:"tools"`
}

type mcpContent struct {
	Type string `json:"type"`
	Text string `json:"text"`
}

type mcpToolResult struct {
	Content []mcpContent `json:"content"`
	IsError bool         `json:"isError,omitempty"`
}

func mcpJSONResult(v any) mcpToolResult {
	raw, err := json.MarshalIndent(v, "", "  ")
	if err != nil {
		return mcpToolError("序列化失败: " + err.Error())
	}
	return mcpToolResult{Content: []mcpContent{{Type: "text", Text: string(raw)}}}
}

func mcpToolError(msg string) mcpToolResult {
	raw, _ := json.MarshalIndent(map[string]string{"error": msg}, "", "  ")
	return mcpToolResult{Content: []mcpContent{{Type: "text", Text: string(raw)}}, IsError: true}
}

// ── 工具定义 ─────────────────────────────────────────────────────────────

func mcpObject(props map[string]any, required ...string) map[string]any {
	schema := map[string]any{"type": "object", "properties": props}
	if len(required) > 0 {
		schema["required"] = required
	}
	return schema
}

func mcpString(desc string) map[string]any {
	return map[string]any{"type": "string", "description": desc}
}

func mcpInt(desc string, def, min, max int) map[string]any {
	return map[string]any{
		"type": "integer", "description": desc,
		"default": def, "minimum": min, "maximum": max,
	}
}

func mcpToolDefs() []mcpTool {
	return []mcpTool{
		{
			Name:        "oly_list_users",
			Description: "列出全部用户世界（id、tick、天数、消息数、当前模型）。",
			InputSchema: mcpObject(map[string]any{}),
		},
		{
			Name:        "oly_get_state",
			Description: "读取用户世界的紧凑快照：状态、角色、场景、卡库摘要、会话、记忆统计与最近 10 条消息。",
			InputSchema: mcpObject(map[string]any{
				"uid": mcpString("用户 id"),
			}, "uid"),
		},
		{
			Name:        "oly_create_user",
			Description: "新建（或复用同名）用户世界并返回 id，支持中文名。",
			InputSchema: mcpObject(map[string]any{
				"name": mcpString("用户名字"),
			}, "name"),
		},
		{
			Name:        "oly_tick",
			Description: "手动推进用户世界 N 个 tick（1 tick = 1 分钟，默认 1，最多 60）。",
			InputSchema: mcpObject(map[string]any{
				"uid":   mcpString("用户 id"),
				"steps": mcpInt("推进的 tick 数", 1, 1, 60),
			}, "uid"),
		},
		{
			Name:        "oly_chat",
			Description: "与指定角色单聊，返回回复、是否 mock、记忆写入动作与召回摘要。",
			InputSchema: mcpObject(map[string]any{
				"uid":       mcpString("用户 id"),
				"personaId": mcpString("角色 id"),
				"text":      mcpString("要对角色说的话"),
			}, "uid", "personaId", "text"),
		},
		{
			Name:        "oly_search_memory",
			Description: "在指定角色的记忆库中检索（已提交 VSA + 暂存条目）。",
			InputSchema: mcpObject(map[string]any{
				"uid":       mcpString("用户 id"),
				"personaId": mcpString("角色 id"),
				"query":     mcpString("检索文本"),
				"k":         mcpInt("返回条数", 6, 1, 30),
			}, "uid", "personaId", "query"),
		},
		{
			Name:        "oly_list_cards",
			Description: "列出用户卡库中的卡（id、名称、来源）。",
			InputSchema: mcpObject(map[string]any{
				"uid": mcpString("用户 id"),
			}, "uid"),
		},
		{
			Name:        "oly_adopt_card",
			Description: "把人设卡收养成世界里的角色，可指定场景与开场白序号。",
			InputSchema: mcpObject(map[string]any{
				"uid":           mcpString("用户 id"),
				"cardId":        mcpString("卡 id"),
				"sceneId":       mcpString("目标场景 id（空 = 第一个场景）"),
				"greetingIndex": mcpInt("开场白序号（0 = 主开场白）", 0, 0, 1000),
			}, "uid", "cardId"),
		},
	}
}

// ── 工具参数 ─────────────────────────────────────────────────────────────

type mcpUserArg struct {
	UID string `json:"uid"`
}

type mcpCreateUserArg struct {
	Name string `json:"name"`
}

type mcpTickArg struct {
	UID   string `json:"uid"`
	Steps int    `json:"steps"`
}

type mcpChatArg struct {
	UID       string `json:"uid"`
	PersonaID string `json:"personaId"`
	Text      string `json:"text"`
}

type mcpSearchArg struct {
	UID       string `json:"uid"`
	PersonaID string `json:"personaId"`
	Query     string `json:"query"`
	K         int    `json:"k"`
}

type mcpAdoptArg struct {
	UID           string `json:"uid"`
	CardID        string `json:"cardId"`
	SceneID       string `json:"sceneId"`
	GreetingIndex int    `json:"greetingIndex"`
}

// ── 工具结果类型（字段名稳定，全部走 MarshalIndent）──────────────────────

type mcpUserItem struct {
	ID       string `json:"id"`
	Tick     int    `json:"tick"`
	Day      int    `json:"day"`
	Messages int    `json:"messages"`
	Model    string `json:"model"`
}

type mcpUserList struct {
	Default string        `json:"default"`
	Users   []mcpUserItem `json:"users"`
}

type mcpPersonaInfo struct {
	ID        string  `json:"id"`
	Name      string  `json:"name"`
	Scene     string  `json:"scene"`
	Mood      string  `json:"mood"`
	Energy    float64 `json:"energy"`
	Affection float64 `json:"affection"`
}

type mcpSceneInfo struct {
	ID        string   `json:"id"`
	Name      string   `json:"name"`
	Capacity  int      `json:"capacity"`
	Occupants []string `json:"occupants,omitempty"`
}

type mcpCardRef struct {
	ID   string `json:"id"`
	Name string `json:"name"`
}

type mcpCardSummary struct {
	Count int          `json:"count"`
	Items []mcpCardRef `json:"items"`
}

type mcpSessionInfo struct {
	ID      string   `json:"id"`
	SceneID string   `json:"sceneId"`
	Status  string   `json:"status"`
	Parts   []string `json:"parts"`
}

type mcpMemoryInfo struct {
	Slots   int `json:"slots"`
	Members int `json:"members"`
	Active  int `json:"active"`
	Pending int `json:"pending"`
}

type mcpMessageInfo struct {
	ID    string    `json:"id"`
	Room  string    `json:"room"`
	Actor string    `json:"actor"`
	Name  string    `json:"name"`
	Text  string    `json:"text"`
	At    time.Time `json:"at"`
}

type mcpStateResult struct {
	ID           string                   `json:"id"`
	Tick         int                      `json:"tick"`
	Day          int                      `json:"day"`
	Clock        string                   `json:"clock"`
	Model        string                   `json:"model"`
	Budget       world.BudgetView         `json:"budget"`
	Dormant      bool                     `json:"dormant"`
	Personas     []mcpPersonaInfo         `json:"personas"`
	Scenes       []mcpSceneInfo           `json:"scenes"`
	Cards        mcpCardSummary           `json:"cards"`
	Sessions     []mcpSessionInfo         `json:"sessions"`
	Memory       map[string]mcpMemoryInfo `json:"memory"`
	MessageCount int                      `json:"messageCount"`
	Messages     []mcpMessageInfo         `json:"messages"`
}

type mcpCreateResult struct {
	OK bool   `json:"ok"`
	ID string `json:"id"`
}

type mcpTickResult struct {
	OK    bool   `json:"ok"`
	Tick  int    `json:"tick"`
	Day   int    `json:"day"`
	Clock string `json:"clock"`
}

type mcpChatHit struct {
	Text    string  `json:"text"`
	Score   float64 `json:"score"`
	Pending bool    `json:"pending,omitempty"`
}

type mcpChatResult struct {
	Reply    string       `json:"reply"`
	Mock     bool         `json:"mock"`
	Remember string       `json:"remember"`
	Hits     []mcpChatHit `json:"hits"`
}

type mcpSearchHit struct {
	Text    string  `json:"text"`
	Layer   string  `json:"layer"`
	Score   float64 `json:"score"`
	Pending bool    `json:"pending"`
}

type mcpSearchResult struct {
	Query     string         `json:"query"`
	PersonaID string         `json:"personaId"`
	Hits      []mcpSearchHit `json:"hits"`
}

type mcpCardInfo struct {
	ID     string `json:"id"`
	Name   string `json:"name"`
	Source string `json:"source"`
}

type mcpCardsResult struct {
	Cards []mcpCardInfo `json:"cards"`
}

type mcpAdoptResult struct {
	OK        bool   `json:"ok"`
	PersonaID string `json:"personaId"`
}

// ── 工具分发 ─────────────────────────────────────────────────────────────

func (m *mcpServer) callTool(name string, args json.RawMessage) (mcpToolResult, *mcpRPCError) {
	if len(args) == 0 || string(bytes.TrimSpace(args)) == "null" {
		args = json.RawMessage("{}")
	}
	invalid := &mcpRPCError{Code: -32602, Message: "invalid params"}

	switch name {
	case "oly_list_users":
		var a struct{}
		if err := json.Unmarshal(args, &a); err != nil {
			return mcpToolResult{}, invalid
		}
		return m.listUsers(), nil
	case "oly_get_state":
		var a mcpUserArg
		if err := json.Unmarshal(args, &a); err != nil {
			return mcpToolResult{}, invalid
		}
		return m.getState(a.UID), nil
	case "oly_create_user":
		var a mcpCreateUserArg
		if err := json.Unmarshal(args, &a); err != nil {
			return mcpToolResult{}, invalid
		}
		return m.createUser(a), nil
	case "oly_tick":
		var a mcpTickArg
		if err := json.Unmarshal(args, &a); err != nil {
			return mcpToolResult{}, invalid
		}
		return m.tick(a), nil
	case "oly_chat":
		var a mcpChatArg
		if err := json.Unmarshal(args, &a); err != nil {
			return mcpToolResult{}, invalid
		}
		return m.chat(a), nil
	case "oly_search_memory":
		var a mcpSearchArg
		if err := json.Unmarshal(args, &a); err != nil {
			return mcpToolResult{}, invalid
		}
		return m.searchMemory(a), nil
	case "oly_list_cards":
		var a mcpUserArg
		if err := json.Unmarshal(args, &a); err != nil {
			return mcpToolResult{}, invalid
		}
		return m.listCards(a.UID), nil
	case "oly_adopt_card":
		var a mcpAdoptArg
		if err := json.Unmarshal(args, &a); err != nil {
			return mcpToolResult{}, invalid
		}
		return m.adoptCard(a), nil
	default:
		return mcpToolError("未知工具: " + name), nil
	}
}

// userWorld 只对注册表里真实存在的用户取世界，避免给未知 uid 凭空播种。
func (m *mcpServer) userWorld(uid string) (*world.UserWorld, error) {
	if !m.reg.Has(uid) {
		return nil, errUserNotFound
	}
	return m.sc.World(uid)
}

func (m *mcpServer) listUsers() mcpToolResult {
	out := mcpUserList{Default: m.reg.Default(), Users: []mcpUserItem{}}
	for _, uid := range m.reg.List() {
		u, err := m.sc.World(uid)
		if err != nil {
			continue
		}
		model := ""
		if u.Gen != nil {
			model = u.Gen.LabelFor(uid)
		} else if m.gen.c != nil {
			model = m.gen.Label()
		}
		out.Users = append(out.Users, mcpUserItem{
			ID: uid, Tick: u.St.Tick, Day: u.Day(),
			Messages: len(u.RecentMessages()), Model: model,
		})
	}
	return mcpJSONResult(out)
}

func (m *mcpServer) getState(uid string) mcpToolResult {
	u, err := m.userWorld(uid)
	if err != nil {
		return mcpToolError(err.Error())
	}
	v := u.View()
	out := mcpStateResult{
		ID: v.ID, Tick: v.Tick, Day: v.Day, Clock: v.Clock, Model: v.Model,
		Budget: v.Budget, Dormant: v.Dormant,
		Personas:     make([]mcpPersonaInfo, 0, len(v.Personas)),
		Scenes:       make([]mcpSceneInfo, 0, len(v.Scenes)),
		Cards:        mcpCardSummary{Items: make([]mcpCardRef, 0, len(v.Cards))},
		Sessions:     make([]mcpSessionInfo, 0, len(v.Sessions)),
		Memory:       make(map[string]mcpMemoryInfo, len(v.Memory)),
		MessageCount: v.MessageCount,
	}
	for _, p := range v.Personas {
		out.Personas = append(out.Personas, mcpPersonaInfo{
			ID: p.ID, Name: p.Name, Scene: p.Scene, Mood: p.Mood,
			Energy: p.Energy, Affection: p.Affection,
		})
	}
	for _, s := range v.Scenes {
		out.Scenes = append(out.Scenes, mcpSceneInfo{
			ID: s.ID, Name: s.Name, Capacity: s.Capacity, Occupants: s.Here,
		})
	}
	for _, c := range v.Cards {
		out.Cards.Items = append(out.Cards.Items, mcpCardRef{ID: c.ID, Name: c.Name})
	}
	out.Cards.Count = len(out.Cards.Items)
	for _, s := range v.Sessions {
		parts := make([]string, 0, len(s.Parts))
		for _, p := range s.Parts {
			parts = append(parts, p.PersonaID)
		}
		out.Sessions = append(out.Sessions, mcpSessionInfo{
			ID: s.ID, SceneID: s.SceneID, Status: s.Status, Parts: parts,
		})
	}
	for pid, st := range v.Memory {
		out.Memory[pid] = mcpMemoryInfo{
			Slots: st.Slots, Members: st.Members, Active: st.Active, Pending: st.Pending,
		}
	}
	recent := u.RecentMessages()
	if len(recent) > 10 {
		recent = recent[len(recent)-10:]
	}
	out.Messages = make([]mcpMessageInfo, 0, len(recent))
	for _, msg := range recent {
		out.Messages = append(out.Messages, mcpMessageInfo{
			ID: msg.ID, Room: msg.Room, Actor: msg.Actor,
			Name: msg.Name, Text: msg.Text, At: msg.At,
		})
	}
	return mcpJSONResult(out)
}

func (m *mcpServer) createUser(a mcpCreateUserArg) mcpToolResult {
	if strings.TrimSpace(a.Name) == "" {
		return mcpToolError("name 不能为空")
	}
	uid, err := m.reg.Create(a.Name)
	if err != nil {
		return mcpToolError(err.Error())
	}
	m.sc.UnblockWorld(uid)
	if _, err := m.sc.World(uid); err != nil {
		return mcpToolError(err.Error())
	}
	return mcpJSONResult(mcpCreateResult{OK: true, ID: uid})
}

func (m *mcpServer) tick(a mcpTickArg) mcpToolResult {
	u, err := m.userWorld(a.UID)
	if err != nil {
		return mcpToolError(err.Error())
	}
	steps := a.Steps
	if steps < 1 {
		steps = 1
	}
	if steps > 60 {
		steps = 60
	}
	for i := 0; i < steps; i++ {
		u.TickOnce()
	}
	tick := u.St.Tick
	return mcpJSONResult(mcpTickResult{
		OK: true, Tick: tick,
		Day:   world.DayOf(tick),
		Clock: world.Clock(world.TickOfDay(tick)),
	})
}

func (m *mcpServer) chat(a mcpChatArg) mcpToolResult {
	u, err := m.userWorld(a.UID)
	if err != nil {
		return mcpToolError(err.Error())
	}
	if strings.TrimSpace(a.Text) == "" {
		return mcpToolError("text 不能为空")
	}
	ctx, cancel := context.WithTimeout(context.Background(), 45*time.Second)
	defer cancel()

	res := u.DMChat(ctx, a.PersonaID, a.Text)
	if res.Error != "" {
		return mcpToolError(res.Error)
	}
	out := mcpChatResult{
		Reply: res.Reply, Mock: res.Mock, Remember: res.Remember,
		Hits: make([]mcpChatHit, 0, 3),
	}
	for i, h := range res.Hits {
		if i >= 3 {
			break
		}
		out.Hits = append(out.Hits, mcpChatHit{Text: h.Text, Score: h.Score, Pending: h.Pending})
	}
	return mcpJSONResult(out)
}

func (m *mcpServer) searchMemory(a mcpSearchArg) mcpToolResult {
	u, err := m.userWorld(a.UID)
	if err != nil {
		return mcpToolError(err.Error())
	}
	if strings.TrimSpace(a.Query) == "" {
		return mcpToolError("query 不能为空")
	}
	k := a.K
	if k < 1 {
		k = 6
	}
	if k > 30 {
		k = 30
	}
	hits := u.SearchMemory(a.PersonaID, a.Query, k)
	out := mcpSearchResult{
		Query: a.Query, PersonaID: a.PersonaID,
		Hits: make([]mcpSearchHit, 0, len(hits)),
	}
	for _, h := range hits {
		out.Hits = append(out.Hits, mcpSearchHit{
			Text: h.Text, Layer: h.Layer, Score: h.Score, Pending: h.Pending,
		})
	}
	return mcpJSONResult(out)
}

func (m *mcpServer) listCards(uid string) mcpToolResult {
	u, err := m.userWorld(uid)
	if err != nil {
		return mcpToolError(err.Error())
	}
	v := u.View()
	out := mcpCardsResult{Cards: make([]mcpCardInfo, 0, len(v.Cards))}
	for _, c := range v.Cards {
		out.Cards = append(out.Cards, mcpCardInfo{ID: c.ID, Name: c.Name, Source: c.Source})
	}
	return mcpJSONResult(out)
}

func (m *mcpServer) adoptCard(a mcpAdoptArg) mcpToolResult {
	u, err := m.userWorld(a.UID)
	if err != nil {
		return mcpToolError(err.Error())
	}
	pid, err := u.AdoptCard(a.CardID, a.SceneID, a.GreetingIndex)
	if err != nil {
		return mcpToolError(err.Error())
	}
	return mcpJSONResult(mcpAdoptResult{OK: true, PersonaID: pid})
}
