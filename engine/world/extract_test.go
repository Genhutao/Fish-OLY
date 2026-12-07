package world

import (
	"context"
	"strings"
	"testing"
)

func TestExtractMemoryCandidates(t *testing.T) {
	cands := extractMemoryCandidates("我叫李雷，最喜欢在晚上听雨。我不喜欢香菜，我答应明天去看她。")
	byText := map[string]string{}
	for _, c := range cands {
		byText[c.Text] = c.Layer
	}
	want := map[string]string{
		"用户的名字是李雷。":  "F",
		"用户喜欢在晚上听雨。": "R",
		"用户不喜欢香菜。":   "R",
		"用户答应明天去看她。": "K",
	}
	for text, layer := range want {
		if byText[text] != layer {
			t.Errorf("缺少/层错: %q → %q（实际 %v）", text, layer, byText)
		}
	}

	if got := extractMemoryCandidates("你好呀"); got != nil {
		t.Fatalf("寒暄不该抽事实: %v", got)
	}
	// 第三人称 + 省略主语不能算到用户头上。
	if got := extractMemoryCandidates("他喜欢猫，讨厌狗"); got != nil {
		t.Fatalf("第三人称被误抽: %v", got)
	}
	if got := extractMemoryCandidates("我喜欢，但说不上为什么"); len(got) != 0 {
		t.Fatalf("空捕获不该成事实: %v", got)
	}
}

func TestExtractDeduplicates(t *testing.T) {
	u := newTestWorld(t)
	pid := u.St.OrderPersonaIDs()[0]
	cands := extractMemoryCandidates("我喜欢在夜里听雨。")
	if len(cands) != 1 {
		t.Fatal("测试事实没抽出来")
	}
	u.mu.Lock()
	first := u.addExtracted(pid, cands[0], []string{"chat"})
	second := u.addExtracted(pid, cands[0], []string{"chat"})
	pendingCount := 0
	for _, p := range u.pending {
		if p.PersonaID == pid && strings.Contains(p.Text, "夜里听雨") {
			pendingCount++
		}
	}
	u.mu.Unlock()
	if !first || second {
		t.Fatalf("去重逻辑不对: first=%v second=%v", first, second)
	}
	if pendingCount != 1 {
		t.Fatalf("重复事实写了 %d 条", pendingCount)
	}
}

type extractTestGen struct{}

func (extractTestGen) Reply(context.Context, GenerateRequest) (string, bool, error) {
	return "嗯，我记着了。", true, nil
}
func (extractTestGen) LabelFor(string) string { return "mock" }
func (extractTestGen) RealFor(string) bool    { return false }

func TestDMChatUsesExtractedFacts(t *testing.T) {
	u := newTestWorld(t)
	u.Gen = extractTestGen{}
	pid := u.St.OrderPersonaIDs()[0]
	res := u.DMChat(context.Background(), pid, "我叫李雷，我喜欢听雨。")
	if res.Error != "" {
		t.Fatal(res.Error)
	}
	if res.Remember != "pending" {
		t.Fatalf("抽取事实后应报 pending，实际 %q", res.Remember)
	}
	foundName, foundLike := false, false
	for _, p := range u.pending {
		if p.PersonaID != pid {
			continue
		}
		if strings.Contains(p.Text, "名字是李雷") {
			foundName = true
		}
		if strings.Contains(p.Text, "喜欢听雨") {
			foundLike = true
		}
	}
	if !foundName || !foundLike {
		t.Fatalf("暂存里没有结构化事实: %+v", u.pending)
	}
}

func TestPairSessionSummaryMemory(t *testing.T) {
	u := newTestWorld(t)
	u.ensurePlans(1)
	g, h := u.St.OrderPersonaIDs()[0], u.St.OrderPersonaIDs()[1]
	sess := &Session{
		ID: "sess-summary", Day: 1, SceneID: "scene-court", Kind: "pair",
		Start: 600, End: 660,
		Parts:  []Participant{{PersonaID: g, Role: "host"}, {PersonaID: h, Role: "guest"}},
		Status: "active", NextTick: 600,
	}
	u.St.Sessions[sess.ID] = sess
	u.append(Event{Type: "message.created", Room: "scene-court", Actor: g,
		Text: "今晚的月色很好。", Data: map[string]any{"id": "sum-1", "name": "苍月千鹤", "session": sess.ID}})
	u.append(Event{Type: "message.created", Room: "scene-court", Actor: h,
		Text: "是啊，适合聊点轻松的事。", Data: map[string]any{"id": "sum-2", "name": "白昼·艾尔", "session": sess.ID}})
	u.closeSession(sess, false)

	found := false
	for _, p := range u.pending {
		if p.Layer == "E" && strings.Contains(p.Text, "聊到：") && strings.Contains(p.Text, "月色") {
			found = true
		}
	}
	if !found {
		t.Fatalf("会话收尾没有写摘要记忆: %+v", u.pending)
	}
}
