package main

import (
	"context"
	"encoding/json"
	"net/http/httptest"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"github.com/google/uuid"
)

func TestCreativeWorkflowAcrossRestart(t *testing.T) {
	file := filepath.Join(t.TempDir(), "creator.db")
	h := setup(t, file, config{})
	c, u := h.register(t, "writer")
	call := func(method, path string, body any) *httptest.ResponseRecorder {
		t.Helper()
		raw, err := json.Marshal(body)
		if err != nil {
			t.Fatal(err)
		}
		return h.call(c, method, "/v1/"+path, string(raw), "")
	}
	draft := as[Persona](t, h.call(c, "POST", "/v1/personas/extract", `{"rawText":"流萤 居住在月光下的旅人。"}`, uuid.NewString()))
	if draft.Name != "流萤" {
		t.Fatalf("bad draft: %+v", draft)
	}
	p := as[Persona](t, call("POST", "personas", draft))
	path := "personas/" + p.ID
	p.Name = "流萤二号"
	edit := as[Persona](t, call("PUT", path, p))
	if edit.EvoVersion <= p.EvoVersion {
		t.Fatal("edit did not advance version")
	}
	expect(t, call("PUT", path, p), 409)
	snaps := as[[]MemorySnapshot](t, call("GET", path+"/snapshots", nil))
	if len(snaps) < 1 {
		t.Fatal("no snapshot")
	}
	memory := as[MemoryEntry](t, call("POST", path+"/memories", newMemory{Content: "记得雨夜山上的萤火虫", Important: 0.8, Tags: []string{"雨夜"}}))
	rolled := as[Persona](t, call("POST", path+"/rollback", rollbackInput{SnapshotID: snaps[0].ID}))
	if rolled.Name != "流萤" || rolled.EvoVersion <= edit.EvoVersion {
		t.Fatalf("bad rollback: %+v", rolled)
	}
	hits := as[[]MemoryEntry](t, call("GET", path+"/memories?q=雨夜&topk=1", nil))
	if len(hits) != 1 || hits[0].ID != memory.ID {
		t.Fatal("rollback lost memory")
	}
	skill := as[Skill](t, call("POST", "skills", Skill{Name: "同行", Prompt: "提到同行者的脚印。"}))
	preset := as[Preset](t, call("POST", "presets", Preset{Name: "诗意", Style: "用四行短诗回应。"}))
	preset.Style = "用三行短诗回应。"
	expect(t, call("PUT", "presets/"+preset.ID, preset), 200)
	expect(t, call("POST", path+"/skills", equipSkill{SkillID: skill.ID}), 200)
	expect(t, call("PUT", path+"/preset", equipPreset{PresetID: preset.ID}), 200)
	prompt := as[string](t, call("GET", path+"/prompt", nil))
	if !strings.Contains(prompt, skill.Prompt) || !strings.Contains(prompt, preset.Style) {
		t.Fatal("equipped directives missing")
	}
	story := as[StorySession](t, call("POST", "stories", newStory{Title: "雨夜行旅", PersonaIDs: []string{p.ID, "seed-1"}, UserRole: p.ID}))
	route := "stories/" + story.ID
	expect(t, call("DELETE", path, nil), 422)
	expect(t, call("POST", "stories", newStory{Title: "重复成员", PersonaIDs: []string{p.ID, p.ID}}), 400)
	key := uuid.NewString()
	say := func() StorySession {
		body, _ := json.Marshal(storyLine{PersonaID: p.ID, Message: "出发吧"})
		return as[StorySession](t, h.call(c, "POST", "/v1/"+route+"/say", string(body), key))
	}
	first := say()
	if len(first.Messages) != 2 || first.Messages[1].PersonaID != "seed-1" || !first.Messages[1].Mock {
		t.Fatal("unexpected story cast")
	}
	if err := h.db.Close(); err != nil {
		t.Fatal(err)
	}
	h = setup(t, file, config{})
	if got := say(); len(got.Messages) != 2 || first.Messages[1].ID != got.Messages[1].ID {
		t.Fatal("story replay created additional messages")
	}
	stories := as[[]StorySession](t, call("GET", "stories", nil))
	if len(stories) == 0 {
		t.Fatal("lost story")
	}
	if got := as[StorySession](t, call("GET", route, nil)); len(got.Messages) != 2 {
		t.Fatal("lost messages")
	}
	expect(t, call("GET", "stats", nil), 200)
	expect(t, call("GET", "defaults", nil), 200)
	expect(t, call("GET", "skills", nil), 200)
	expect(t, call("GET", "presets", nil), 200)
	expect(t, call("DELETE", "skills/"+skill.ID, nil), 200)
	expect(t, call("DELETE", "presets/"+preset.ID, nil), 200)
	cleaned := as[Persona](t, call("GET", path, nil))
	if cleaned.PresetID != "" || len(cleaned.SkillIDs) > 0 {
		t.Fatal("dangling references after library deletion")
	}
	expect(t, call("DELETE", path+"/memories/"+memory.ID, nil), 200)
	if got := as[[]MemoryEntry](t, call("GET", path+"/memories", nil)); len(got) > 0 {
		t.Fatal("deleted memory still present")
	}
	expect(t, call("DELETE", route, nil), 200)
	expect(t, call("DELETE", path, nil), 200)
	var n int
	if err := h.db.QueryRow("SELECT count(*) FROM messages WHERE user_id=? AND conversation_id=?", u.ID, story.ID).Scan(&n); err != nil || n != 0 {
		t.Fatal("orphaned story messages")
	}
}

func TestPrivateDiaryAndRoamingScheduler(t *testing.T) {
	h := setup(t, "", config{})
	c, u := h.register(t, "diary")
	call := func(method, path, body string) *httptest.ResponseRecorder {
		return h.call(c, method, "/v1/"+path, body, "")
	}
	post := as[OCPost](t, call("POST", "posts", `{"content":"枫叶落下了","tags":["秋天"]}`))
	path := "posts/" + post.ID
	expect(t, call("POST", path+"/like", "{}"), 200)
	expect(t, call("POST", path+"/comments", `{"content":"我也看见了"}`), 200)
	got := as[[]OCPost](t, call("GET", "posts?tag=秋天", ""))
	if len(got) != 1 || len(got[0].Comments) != 1 || got[0].Comments[0].Author != u.Name {
		t.Fatalf("personal author lost: %+v", got)
	}
	expect(t, call("DELETE", path, ""), 200)
	expect(t, call("PUT", "roam/interval", `{"seconds":2}`), 400)
	expect(t, call("PUT", "roam/interval", `{"seconds":10}`), 200)
	expect(t, call("PUT", "roam/running", `{"running":true}`), 200)
	expect(t, call("PUT", "rooms/live", `{"live":true}`), 200)
	before, err := h.load(context.Background(), u.ID)
	if err != nil {
		t.Fatal(err)
	}
	now := time.Now().Unix() + 30
	if err = h.advance(context.Background(), now); err != nil {
		t.Fatal(err)
	}
	after, err := h.load(context.Background(), u.ID)
	if err != nil {
		t.Fatal(err)
	}
	if after.roamTicks != before.roamTicks+1 || after.groupsTick != before.groupsTick+1 {
		t.Fatalf("unexpected automatic ticks: roam %d -> %d, rooms %d -> %d", before.roamTicks, after.roamTicks, before.groupsTick, after.groupsTick)
	}
	if err = h.advance(context.Background(), now+600); err != nil {
		t.Fatal(err)
	}
	idle, err := h.load(context.Background(), u.ID)
	if err != nil {
		t.Fatal(err)
	}
	if idle.groupsTick != after.groupsTick || idle.roamTicks != after.roamTicks+1 {
		t.Fatal("idle chatter should pause while server roaming continues")
	}
	expect(t, call("POST", "roam/step", "{}"), 200)
}
