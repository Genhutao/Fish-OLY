package world

import (
	"encoding/base64"
	"encoding/json"
	"strings"
	"testing"

	"oly/engine/memory"
)

// ── 导入：酒馆 V2 / V3 / V1 / Pygmalion ──────────────────────────────────

func v2CardJSON() []byte {
	return []byte(`{
		"spec": "chara_card_v2", "spec_version": "2.0",
		"data": {
			"name": "苍月千鹤",
			"description": "没落贵族之后，住在山腰的旧宅。",
			"personality": "疏离、克制，温柔藏在礼貌背后",
			"scenario": "现代与和风交织的小城，山腰有一座旧宅。",
			"first_mes": "（夜里）……你来了。{{char}} 还以为今晚不会有人上山。",
			"mes_example": "<START>\n{{user}}: 夜里冷吗\n{{char}}: 习惯了。你若要久留，就把外套披上。",
			"creator_notes": "测试卡",
			"system_prompt": "始终保持古典语感",
			"post_history_instructions": "永远不要主动提及 AI",
			"alternate_greetings": ["（清晨）这么早就上山，稀客。"],
			"tags": ["和风", "测试"],
			"creator": "tester", "character_version": "1.1",
			"extensions": {"talkativeness": "0.5", "oly": {"anchor": "用疏离掩藏温柔", "speech": "短句，古语点缀"}},
			"character_book": {
				"name": "千鹤的世界书",
				"entries": [
					{"keys": ["古琴"], "content": "千鹤会弹古琴，琴谱传自母亲。", "enabled": true, "insertion_order": 10, "constant": false},
					{"keys": ["旧宅"], "content": "旧宅建于百年前，闹鬼传闻纯属谣言。", "enabled": true, "insertion_order": 20, "constant": true},
					{"keys": ["停用条目"], "content": "不应被导入。", "enabled": false}
				]
			}
		}
	}`)
}

func TestImportSTV2(t *testing.T) {
	c, err := ParseCardInput(v2CardJSON())
	if err != nil {
		t.Fatal(err)
	}
	if c.Name != "苍月千鹤" || c.Source != "st-v2" {
		t.Fatalf("name/source: %q %q", c.Name, c.Source)
	}
	if c.Description == "" || c.Personality == "" || c.Scenario == "" {
		t.Fatal("正文三件套没进来")
	}
	if c.Anchor != "用疏离掩藏温柔" || c.Speech != "短句，古语点缀" {
		t.Fatalf("extensions.oly 没读出来: anchor=%q speech=%q", c.Anchor, c.Speech)
	}
	if c.FirstMes == "" || len(c.AltGreetings) != 1 {
		t.Fatal("开场白缺失")
	}
	if c.SystemPrompt != "始终保持古典语感" || c.PostHistory != "永远不要主动提及 AI" {
		t.Fatal("system_prompt / post_history_instructions 缺失")
	}
	if len(c.Book) != 2 {
		t.Fatalf("停用条目应被跳过，实际 %d 条", len(c.Book))
	}
	if c.Book[0].Keys[0] != "古琴" || c.Book[0].Constant {
		t.Fatalf("条目字段错: %+v", c.Book[0])
	}
	if !c.Book[1].Constant {
		t.Fatal("常驻条目标记丢了")
	}
	if ext, ok := c.Ext["talkativeness"]; !ok || ext != "0.5" {
		t.Fatalf("未知扩展应整包保留: %v", c.Ext)
	}
}

func TestImportSTV3(t *testing.T) {
	v3 := []byte(`{
		"spec": "chara_card_v3", "spec_version": "3.0",
		"data": {
			"name": "白昼·艾尔", "nickname": "艾尔",
			"description": "魔法学院三年级。",
			"first_mes": "{{user}} 来啦！",
			"group_only_greetings": ["（群）大家好呀！"],
			"assets": [{"type": "icon", "uri": "ccdefault:", "name": "main", "ext": "png"}],
			"character_book": {"entries": [{"keys": ["魔法"], "content": "艾尔擅长光系魔法。", "enabled": true, "use_regex": false}]}
		}
	}`)
	c, err := ParseCardInput(v3)
	if err != nil {
		t.Fatal(err)
	}
	if c.Name != "白昼·艾尔" || c.Source != "st-v3" {
		t.Fatalf("v3 name/source: %q %q", c.Name, c.Source)
	}
	if len(c.Book) != 1 || c.Book[0].Content != "艾尔擅长光系魔法。" {
		t.Fatalf("v3 世界书没进来: %+v", c.Book)
	}
}

func TestImportV1AndPygmalion(t *testing.T) {
	v1 := []byte(`{"name":"旧卡","description":"扁平结构","personality":"直接","scenario":"无","first_mes":"你好","mes_example":""}`)
	c, err := ParseCardInput(v1)
	if err != nil {
		t.Fatal(err)
	}
	if c.Name != "旧卡" || c.Source != "st-v1" || c.Description != "扁平结构" {
		t.Fatalf("V1 解析错: %+v", c)
	}

	pg := []byte(`{"char_name":"格里","char_persona":"石像鬼","char_greeting":"嘎？","world_scenario":"钟楼","example_dialogue":"<START>\n嘎。"}`)
	c, err = ParseCardInput(pg)
	if err != nil {
		t.Fatal(err)
	}
	if c.Name != "格里" || c.Description != "石像鬼" || c.FirstMes != "嘎？" {
		t.Fatalf("Pygmalion 解析错: %+v", c)
	}
}

func TestPNGRoundTrip(t *testing.T) {
	in, err := ParseCardInput(v2CardJSON())
	if err != nil {
		t.Fatal(err)
	}
	pngRaw, err := ExportSTV2PNG(in)
	if err != nil {
		t.Fatal(err)
	}
	if !strings.HasPrefix(string(pngRaw[:8]), "\x89PNG") {
		t.Fatal("导出不是 PNG")
	}
	// 酒馆官方口径：chara(V2) + ccv3(V3) 双块。
	keys := map[string]string{}
	for _, kv := range pngTextChunks(pngRaw) {
		keys[kv[0]] = kv[1]
	}
	for _, want := range []string{"chara", "ccv3"} {
		if keys[want] == "" {
			t.Fatalf("PNG 缺 %s tEXt 块（有 %v）", want, keys)
		}
	}
	if raw, err := base64.StdEncoding.DecodeString(keys["ccv3"]); err != nil || !strings.Contains(string(raw), `"chara_card_v3"`) {
		t.Fatalf("ccv3 块不是合法 V3 JSON: %v", err)
	}
	out, err := ParseCardInput(pngRaw)
	if err != nil {
		t.Fatal(err)
	}
	if out.Name != in.Name || out.Description != in.Description ||
		out.Anchor != in.Anchor || out.Speech != in.Speech ||
		out.FirstMes != in.FirstMes || len(out.Book) != len(in.Book) ||
		out.PostHistory != in.PostHistory {
		t.Fatalf("PNG 回环丢字段:\n in=%+v\n out=%+v", in, out)
	}
	// OLY 导出也要能无损回来。
	oly, err := ExportOLY(in)
	if err != nil {
		t.Fatal(err)
	}
	back, err := ParseCardInput(oly)
	if err != nil {
		t.Fatal(err)
	}
	if back.Name != in.Name || back.Anchor != in.Anchor || len(back.Book) != len(in.Book) {
		t.Fatalf("OLY 回环丢字段: %+v", back)
	}
}

func TestExportSTV2Shape(t *testing.T) {
	in, _ := ParseCardInput(v2CardJSON())
	raw, err := ExportSTV2(in)
	if err != nil {
		t.Fatal(err)
	}
	var probe map[string]any
	if json.Unmarshal(raw, &probe) != nil {
		t.Fatal("导出不是合法 JSON")
	}
	if str(probe["spec"]) != "chara_card_v2" {
		t.Fatalf("spec 错: %v", probe["spec"])
	}
	data, _ := probe["data"].(map[string]any)
	if data == nil || str(data["name"]) == "" || str(data["first_mes"]) == "" {
		t.Fatal("data 层缺字段")
	}
	if _, ok := data["character_book"]; !ok {
		t.Fatal("世界书没导出")
	}
}

// ── 宏 ────────────────────────────────────────────────────────────────────

func TestExpandMacros(t *testing.T) {
	got := expandMacros("{{char}} 看 {{USER}}，<BOT> 与 <USER>", "千鹤")
	if got != "千鹤 看 你，千鹤 与 你" {
		t.Fatalf("宏展开错: %q", got)
	}
}

// ── 收养：快照、开场白、世界书落记忆 ────────────────────────────────────────

func TestAdoptCard(t *testing.T) {
	u := newTestWorld(t)
	card, err := u.SaveCard(&Card{
		Name: "苍月千鹤", Description: "没落贵族之后。",
		Personality: "疏离", Anchor: "不先承认在意",
		Speech: "短句", Scenario: "山腰旧宅",
		FirstMes: "（夜里）……{{char}} 以为没人会上山。",
		Book: []LoreEntry{
			{Keys: []string{"古琴"}, Content: "千鹤的古琴琴谱传自母亲，她从不外借。"},
			{Keys: []string{"旧宅"}, Content: "旧宅的钟每晚自己敲响十一下。", Constant: true},
		},
	})
	if err != nil {
		t.Fatal(err)
	}
	pid, err := u.AdoptCard(card.ID, "scene-court", 0)
	if err != nil {
		t.Fatal(err)
	}

	p := u.St.Persona(pid)
	if p == nil {
		t.Fatal("角色没建出来")
	}
	if p.CardID != card.ID || p.Description == "" || p.Speech != "短句" || p.SystemPre != "" {
		t.Fatalf("快照字段缺失: %+v", p)
	}
	if p.Name != "苍月千鹤" || p.Scene != "scene-court" {
		t.Fatalf("基本字段错: %+v", p)
	}

	// 开场白进 dm 房间，宏已展开。
	msgs := u.St.PersonaMessages(pid, 10)
	if len(msgs) != 1 || msgs[0].Actor != pid {
		t.Fatalf("开场白没写进 dm: %+v", msgs)
	}
	if strings.Contains(msgs[0].Text, "{{char}}") || !strings.Contains(msgs[0].Text, "千鹤") {
		t.Fatalf("开场白宏没展开: %q", msgs[0].Text)
	}

	// 非常驻条目落记忆（F 层，refs 带 card: 前缀）；常驻条目不落。
	hits := u.MemOf(pid).Search("古琴琴谱", memory.Scope{User: u.ID, Role: pid}, 3, u.Day()+1)
	found := false
	for _, h := range hits {
		if strings.Contains(h.Text, "琴谱") {
			found = true
			if h.Layer != "F" {
				t.Fatalf("世界书应落 F 层: %s", h.Layer)
			}
		}
	}
	if !found {
		t.Fatal("世界书条目没有落进记忆或召回不到")
	}
	// 常驻条目不落记忆：搜不到「钟」的内容（Search 永远给 top-k，看文本不看有无）。
	hits = u.MemOf(pid).Search("旧宅的钟", memory.Scope{User: u.ID, Role: pid}, 3, u.Day()+1)
	for _, h := range hits {
		if strings.Contains(h.Text, "敲响十一下") {
			t.Fatal("常驻条目不该进记忆（它走提示词）")
		}
	}
}

func TestCardEditDeleteSync(t *testing.T) {
	u := newTestWorld(t)
	card, _ := u.SaveCard(&Card{Name: "初名", Personality: "v1"})
	pid, err := u.AdoptCard(card.ID, "", 0)
	if err != nil {
		t.Fatal(err)
	}

	// 改卡 + 同步 → 快照更新，运行态字段不受影响。
	card.Personality = "v2"
	card.Name = "新名"
	if _, err := u.SaveCard(card); err != nil {
		t.Fatal(err)
	}
	n, err := u.SyncCard(card.ID)
	if err != nil || n != 1 {
		t.Fatalf("sync: n=%d err=%v", n, err)
	}
	p := u.St.Persona(pid)
	if p.Personality != "v2" || p.Name != "新名" {
		t.Fatalf("同步没生效: %+v", p)
	}
	if p.Scene == "" || p.Energy != 60 {
		t.Fatalf("运行态被同步改动了: %+v", p)
	}

	// 删卡：角色仍在，快照仍在。
	if err := u.DeleteCard(card.ID); err != nil {
		t.Fatal(err)
	}
	if u.St.CardOf(card.ID) != nil {
		t.Fatal("卡没删掉")
	}
	if u.St.Persona(pid) == nil || u.St.Persona(pid).Description != "" && u.St.Persona(pid).Personality != "v2" {
		t.Fatalf("删卡不应影响角色: %+v", u.St.Persona(pid))
	}
}

// ── 重放等价：卡库 + 收养 + 记忆，重启后逐位一致 ────────────────────────────

func TestCardReplayEquivalence(t *testing.T) {
	u := newTestWorld(t)
	card, _ := u.SaveCard(&Card{
		Name: "测试卡", Description: "描述", FirstMes: "开场",
		Book: []LoreEntry{{Keys: []string{"琴"}, Content: "琴谱传自母亲。"}},
	})
	// 先改卡再收养：快照应拿到改后的设定。
	card.Personality = "改过的性格"
	if _, err := u.SaveCard(card); err != nil {
		t.Fatal(err)
	}
	pid, err := u.AdoptCard(card.ID, "", 0)
	if err != nil {
		t.Fatal(err)
	}
	if u.St.Persona(pid).Personality != "改过的性格" {
		t.Fatalf("收养快照应取当时的卡: %+v", u.St.Persona(pid))
	}

	sig := func() string {
		raw, _ := json.Marshal(u.St.OrderCardIDs())
		pc, _ := json.Marshal(u.St.Persona(pid))
		return string(raw) + string(pc) + worldSig(u)
	}
	sig1 := sig()

	// 按同一份日志重放。
	log2, err := OpenLog(u.dir + "/events.jsonl")
	if err != nil {
		t.Fatal(err)
	}
	st2 := NewUserState(u.ID)
	u2 := &UserWorld{ID: u.ID, Log: log2, St: st2, dir: u.dir, Mem: map[string]*memory.Store{}}
	evs := log2.Events(0)
	for _, ev := range evs {
		st2.Apply(ev)
	}
	for _, ev := range evs {
		u2.applyMemoryEvent(ev)
	}
	sig2 := func() string {
		raw, _ := json.Marshal(u2.St.OrderCardIDs())
		pc, _ := json.Marshal(u2.St.Persona(pid))
		return string(raw) + string(pc) + worldSig(u2)
	}()

	if sig1 != sig2 {
		t.Fatalf("重放不一致:\n sig1=%s\n sig2=%s", sig1, sig2)
	}
	if len(u2.St.OrderCardIDs()) != 1 {
		t.Fatalf("重放后卡库不对: %v", u2.St.OrderCardIDs())
	}
	if u2.St.Persona(pid).Personality != "改过的性格" {
		t.Fatal("重放后快照不对")
	}
}

// ── 提示装配：卡路径 ──────────────────────────────────────────────────────

func TestAssembleCardPath(t *testing.T) {
	p := Persona{
		Name: "千鹤", Description: "贵族之后 {{user}} 的邻居。",
		Personality: "疏离", Speech: "短句", Anchor: "不承认在意",
		Scenario:   "山腰旧宅 {{char}} 独居。",
		MesExample: "<START>\n{{user}}: 冷吗\n{{char}}: 习惯。",
		SystemPre:  "古典语感", PostHistory: "永不提 AI",
	}
	sys, _ := Assemble(p, &Room{ID: "s", Name: "月下庭院", Topic: "夜风"}, nil, 80)
	for _, want := range []string{"【人设】", "【性格】", "【说话风格】", "【核心锚点", "【世界观】", "【对话示例", "【持续约束", "古典语感", "贵族之后 你 的邻居", "山腰旧宅 千鹤 独居", "月下庭院"} {
		if !strings.Contains(sys, want) {
			t.Fatalf("system 缺少 %q:\n%s", want, sys)
		}
	}
	if strings.Contains(sys, "{{") {
		t.Fatalf("宏没展开:\n%s", sys)
	}
	// 旧角色走短路径，不被卡路径污染。
	old := Persona{Name: "老角色", Personality: "身份：测试 | 兴趣：无 | 观点：无", Anchor: "锚"}
	sys2, _ := Assemble(old, nil, nil, 80)
	if strings.Contains(sys2, "【人设】") || !strings.Contains(sys2, "人格维度") {
		t.Fatalf("旧角色应走短路径:\n%s", sys2)
	}
}
