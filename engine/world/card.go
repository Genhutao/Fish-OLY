package world

// 人设卡（Card）：角色的「设定层」，Persona 是它在这个世界里的「运行态」。
//
// 对齐调研结论（2026-11-29）：
//   - 酒馆（SillyTavern）V2/V3 卡是事实标准：description / personality / scenario /
//     first_mes / mes_example / alternate_greetings / character_book，PNG 内嵌 JSON。
//   - 国产 App（猫箱/星野/Talkie/筑梦岛…）全是表单制：名称/头像/设定/性格/与用户的
//     关系/开场白/示例对话/世界观/说话风格——字段是酒馆卡的子集变体。
// 所以 OLY 卡以酒馆卡为兼容目标，另加两个 OLY 特有字段：Anchor（核心锚点）与
// Speech（说话风格单列，不混在 description 里）。
//
// 不变量照旧：卡的一切变化先写事件（card.created / card.updated / card.deleted），
// 内存里 Cards 只是投影；Persona 收养卡时拍快照（设定的世界史不被卡编辑改写），
// 要跟进用 SyncCard 显式同步。

import (
	"crypto/rand"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"strings"
	"time"
)

// LoreEntry 是世界书条目。constant（常驻蓝灯）条目直接进设定；
// 其余条目在收养时落进该角色的记忆库（F 层），靠 VSA 语义召回——
// 这是 OLY 对酒馆「关键词触发」的替代：语义检索天然覆盖关键词命中。
type LoreEntry struct {
	ID       string   `json:"id,omitempty"`
	Keys     []string `json:"keys,omitempty"`     // 触发关键词（导出回环用；记忆里拼进正文）
	Content  string   `json:"content"`            // 条目内容
	Name     string   `json:"name,omitempty"`     // 条目名（酒馆 comment/name）
	Priority int      `json:"priority,omitempty"` // 插入优先级
	Constant bool     `json:"constant,omitempty"` // 常驻设定（不进记忆，直接进提示词）
}

// Card 是一张人设卡。字段分三组：身份元数据 / 设定正文 / 开场与示例。
type Card struct {
	ID      string         `json:"id"`
	Name    string         `json:"name"`
	Avatar  string         `json:"avatar,omitempty"` // emoji 或图片 URL
	Tags    []string       `json:"tags,omitempty"`
	Creator string         `json:"creator,omitempty"` // 卡作者署名
	Version string         `json:"version,omitempty"` // 卡版本（酒馆 character_version）
	Notes   string         `json:"notes,omitempty"`   // 创作备注（不进提示词）
	Source  string         `json:"source,omitempty"`  // oly | st-v1 | st-v2 | st-v3 | st-png | form
	Ext     map[string]any `json:"ext,omitempty"`     // 原格式保留字段（导出时尽量回带）

	// 设定正文（提示词装配顺序见 board.go）
	Description string `json:"description,omitempty"` // 人设描述：身份/背景/外貌
	Personality string `json:"personality,omitempty"` // 性格
	Anchor      string `json:"anchor,omitempty"`      // 核心锚点（OLY：任何情况下不可违背）
	Speech      string `json:"speech,omitempty"`      // 说话风格
	Scenario    string `json:"scenario,omitempty"`    // 世界观/常驻场景设定

	// 开场与示例
	FirstMes     string      `json:"firstMes,omitempty"`     // 开场白（主）
	AltGreetings []string    `json:"altGreetings,omitempty"` // 备用开场白
	MesExample   string      `json:"mesExample,omitempty"`   // 对话示例（<START> 分段，宏保留）
	SystemPrompt string      `json:"systemPrompt,omitempty"` // 酒馆 system_prompt（前置，不覆盖 OLY 装配）
	PostHistory  string      `json:"postHistory,omitempty"`  // 酒馆 post_history_instructions（深度约束）
	Book         []LoreEntry `json:"book,omitempty"`         // 世界书

	CreatedAt time.Time `json:"createdAt,omitempty"`
	UpdatedAt time.Time `json:"updatedAt,omitempty"`
}

// Greetings 返回开场白全集（主 + 备用），越界索引返回空。
func (c *Card) Greetings() []string {
	out := []string{}
	if c.FirstMes != "" {
		out = append(out, c.FirstMes)
	}
	out = append(out, c.AltGreetings...)
	return out
}

// Greeting 取第 i 条开场白（0 = 主开场白）。
func (c *Card) Greeting(i int) string {
	gs := c.Greetings()
	if i < 0 || i >= len(gs) {
		return ""
	}
	return gs[i]
}

// ── 状态投影 ──────────────────────────────────────────────────────────────

// CardOrd 卡片 id（注册顺序）。Cards / CardOrd 都由事件重放重建。
// UserState 上的字段，这里给读写入口。

func cardFromEvent(e Event) (*Card, bool) {
	var c Card
	raw, err := json.Marshal(e.Data["card"])
	if err != nil || json.Unmarshal(raw, &c) != nil || c.ID == "" {
		return nil, false
	}
	return &c, true
}

func applyCardEvent(s *UserState, e Event) {
	switch e.Type {
	case "card.created", "card.updated":
		c, ok := cardFromEvent(e)
		if !ok {
			return
		}
		if _, exists := s.Cards[c.ID]; !exists {
			s.CardOrd = append(s.CardOrd, c.ID)
		}
		s.Cards[c.ID] = c
	case "card.deleted":
		id := strOf(e, "id")
		delete(s.Cards, id)
		for i, x := range s.CardOrd {
			if x == id {
				s.CardOrd = append(s.CardOrd[:i], s.CardOrd[i+1:]...)
				break
			}
		}
	}
}

// OrderCardIDs 返回卡 id（注册顺序）。
func (s *UserState) OrderCardIDs() []string {
	return append([]string(nil), s.CardOrd...)
}

// CardOf 取一张卡（副本）。
func (s *UserState) CardOf(id string) *Card {
	c := s.Cards[id]
	if c == nil {
		return nil
	}
	cp := *c
	return &cp
}

// ── 世界层操作（全部串行在 u.mu 上）───────────────────────────────────────

// SaveCard 创建或更新一张卡并落事件。id 为空 = 新建（这里分配 id）。
func (u *UserWorld) SaveCard(c *Card) (*Card, error) {
	u.mu.Lock()
	defer u.mu.Unlock()
	return u.saveCardLocked(c)
}

func (u *UserWorld) saveCardLocked(c *Card) (*Card, error) {
	c.Name = strings.TrimSpace(c.Name)
	if c.Name == "" {
		return nil, fmt.Errorf("卡片必须有名字")
	}
	now := time.Now()
	if c.ID == "" {
		c.ID = "card-" + randHex(6)
		c.CreatedAt = now
		if c.Source == "" {
			c.Source = "oly"
		}
	} else if u.St.CardOf(c.ID) == nil {
		return nil, fmt.Errorf("卡片不存在: %s", c.ID)
	} else {
		c.CreatedAt = u.St.CardOf(c.ID).CreatedAt
	}
	c.UpdatedAt = now
	// 新建走 created、更新走 updated；重放端两者同路。
	typ := "card.updated"
	if !c.CreatedAt.Before(now) {
		typ = "card.created"
	}
	u.append(Event{Type: typ, Data: map[string]any{"id": c.ID, "card": cardToAny(c)}})
	out := u.St.CardOf(c.ID)
	return out, nil
}

// DeleteCard 删一张卡（墓碑事件）。已收养的角色不受影响（快照已落到 persona 上）。
func (u *UserWorld) DeleteCard(id string) error {
	u.mu.Lock()
	defer u.mu.Unlock()
	if u.St.CardOf(id) == nil {
		return fmt.Errorf("卡片不存在: %s", id)
	}
	u.append(Event{Type: "card.deleted", Data: map[string]any{"id": id}})
	return nil
}

// AdoptCard 把卡收养成世界里的角色：
//  1. persona.created（设定的完整快照落进 persona，带 cardId 溯源）
//  2. 开场白写成 dm 房间的第一条消息（猫箱/星野/酒馆同款体验）
//  3. 世界书非常驻条目写进该角色记忆库 F 层（refs 带 card: 前缀）
//
// 返回新角色 id。
func (u *UserWorld) AdoptCard(cardID, sceneID string, greetingIdx int) (string, error) {
	u.mu.Lock()
	defer u.mu.Unlock()

	c := u.St.CardOf(cardID)
	if c == nil {
		return "", fmt.Errorf("卡片不存在: %s", cardID)
	}
	if sceneID == "" {
		if ids := u.St.SceneIDs(); len(ids) > 0 {
			sceneID = ids[0]
		}
	} else if u.St.Scene(sceneID) == nil {
		return "", fmt.Errorf("场景不存在: %s", sceneID)
	}

	pid := "p-" + randHex(6)
	// 快照字段全部进 persona：卡之后被删/改，角色按收养时的设定继续生活。
	u.append(Event{Type: "persona.created", Actor: pid, Data: map[string]any{
		"name": c.Name, "avatar": c.Avatar,
		"anchor": c.Anchor, "personality": c.Personality,
		"description": c.Description, "speech": c.Speech, "scenario": c.Scenario,
		"mesExample": c.MesExample, "systemPre": c.SystemPrompt, "postHistory": c.PostHistory,
		"cardId": c.ID,
		"scene":  sceneID, "mood": "neutral", "energy": float64(60),
		"affection": float64(0), "activity": "刚走进这里",
	}})

	// 开场白：写进单聊房间，作为角色说的第一句话。
	if g := c.Greeting(greetingIdx); g != "" {
		u.append(Event{Type: "message.created", Room: "dm:" + pid, Actor: pid,
			Text: expandMacros(g, c.Name),
			Data: map[string]any{"id": "greet-" + pid, "name": c.Name, "greeting": true}})
	}

	// 世界书 → 记忆（常驻条目留在卡里进提示词，不占记忆）。
	for _, en := range c.Book {
		if en.Constant || strings.TrimSpace(en.Content) == "" {
			continue
		}
		text := en.Content
		if len(en.Keys) > 0 {
			text = strings.Join(en.Keys, "、") + "：" + en.Content
		}
		// 世界书是既定事实，直写 VSA（收养后必须立刻可召回，不进暂存）。
		u.rememberForNow(pid, "F", text, u.Day()+1, 3.5, []string{"card:" + c.ID})
	}
	return pid, nil
}

// SyncCard 把卡的当前设定重新快照进所有由它收养的角色（覆盖设定字段，不动运行态）。
func (u *UserWorld) SyncCard(cardID string) (int, error) {
	u.mu.Lock()
	defer u.mu.Unlock()
	c := u.St.CardOf(cardID)
	if c == nil {
		return 0, fmt.Errorf("卡片不存在: %s", cardID)
	}
	n := 0
	for _, pid := range u.St.OrderPersonaIDs() {
		p := u.St.Persona(pid)
		if p == nil || p.CardID != cardID {
			continue
		}
		u.append(Event{Type: "persona.cardSync", Actor: pid, Data: map[string]any{
			"cardId": c.ID, "name": c.Name, "avatar": c.Avatar,
			"anchor": c.Anchor, "personality": c.Personality,
			"description": c.Description, "speech": c.Speech, "scenario": c.Scenario,
			"mesExample": c.MesExample, "systemPre": c.SystemPrompt, "postHistory": c.PostHistory,
		}})
		n++
	}
	return n, nil
}

// ListCards 返回全部卡（注册顺序）。
func (u *UserWorld) ListCards() []Card {
	out := []Card{}
	for _, id := range u.St.OrderCardIDs() {
		if c := u.St.CardOf(id); c != nil {
			out = append(out, *c)
		}
	}
	return out
}

// cardToAny 把卡转成 map 存进事件（重放端 cardFromEvent 再还原）。
func cardToAny(c *Card) map[string]any {
	raw, _ := json.Marshal(c)
	var m map[string]any
	_ = json.Unmarshal(raw, &m)
	return m
}

// randHex 造 n 字节hex。只在「事件写入前」用一次；重放读事件里的 id，不再随机。
func randHex(n int) string {
	b := make([]byte, n)
	if _, err := rand.Read(b); err != nil {
		return fmt.Sprintf("%d", time.Now().UnixNano())
	}
	return hex.EncodeToString(b)
}

// expandMacros 把酒馆宏换成 OLY 语境：{{char}} → 角色名，{{user}} → 你。
// OLY 全程第二人称对话，没有「用户角色名」概念，统一用「你」。
func expandMacros(s, charName string) string {
	if charName == "" {
		charName = "角色"
	}
	r := strings.NewReplacer(
		"{{char}}", charName, "{{Char}}", charName, "{{CHAR}}", charName,
		"{{user}}", "你", "{{User}}", "你", "{{USER}}", "你",
		"<BOT>", charName, "<USER>", "你",
	)
	return r.Replace(s)
}
