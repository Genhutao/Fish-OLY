package main

import (
	"encoding/json"
	"fmt"
	"net/http"
	"strings"
	"testing"
)

func TestArchivedMessageSearch(t *testing.T) {
	h := setup(t, "", config{})
	c, a := h.register(t, "reader")
	other, b := h.register(t, "another")
	tx, err := h.db.Begin()
	if err != nil {
		t.Fatal(err)
	}
	defer tx.Rollback()
	stmt, err := tx.Prepare("INSERT INTO messages(user_id,conversation_id,message_id,body) VALUES(?,?,?,?)")
	if err != nil {
		t.Fatal(err)
	}
	defer stmt.Close()
	add := func(uid, id, conversation, text string) {
		t.Helper()
		raw, _ := json.Marshal(ChatMessage{ID: id, Role: "assistant", Content: text})
		if _, err := stmt.Exec(uid, conversation, id, raw); err != nil {
			t.Fatal(err)
		}
	}
	// The oldest hit is intentionally more than two scan blocks away.
	for i := 0; i < 528; i++ {
		content := "普通消息"
		if i == 0 || i >= 525 {
			content = "风过柳梢 ABC %_ 🐟"
		}
		add(a.ID, fmt.Sprint(i), "seed-1", content)
	}
	add(a.ID, "another-thread", "seed-2", "风过柳梢 ABC")
	add(b.ID, "other-user", "seed-1", "风过柳梢 ABC")
	if err = tx.Commit(); err != nil {
		t.Fatal(err)
	}
	const path = "/v1/conversations/seed-1/search"
	search := func(c *http.Cookie, q string, before int64, limit int) []ChatMessage {
		body, _ := json.Marshal(messageSearch{Query: q, BeforeSeq: before, Limit: limit})
		return as[[]ChatMessage](t, h.call(c, "POST", path, string(body), ""))
	}
	hits := search(c, "  柳梢 aBc ", 0, 2)
	if len(hits) != 2 || hits[0].ID != "527" || hits[1].ID != "526" || hits[0].Seq <= hits[1].Seq {
		t.Fatalf("bad first page %+v", hits)
	}
	page := search(c, "%_", hits[1].Seq, 2)
	if len(page) != 2 || page[0].ID != "525" || page[1].ID != "0" {
		t.Fatalf("bad page %+v", page)
	}
	if len(search(c, "🐟", 0, 0)) != 4 || len(search(c, "不存在", 0, 0)) != 0 {
		t.Fatal("invalid literal search")
	}
	if data := search(other, "柳梢", 0, 0); len(data) != 1 || data[0].ID != "other-user" {
		t.Fatal("cross-account search")
	}
	for _, bad := range []string{`{"query":" "}`, `{"query":"x","limit":51}`, `{"query":"x","beforeSeq":-1}`, `{"query":"` + strings.Repeat("文", 81) + `"}`} {
		expect(t, h.call(c, "POST", path, bad, ""), 422)
	}
	expect(t, h.call(nil, "POST", path, `{"query":"x"}`, ""), 401)
	expect(t, h.call(c, "POST", "/v1/conversations/unknown/search", `{"query":"x"}`, ""), 404)
	var markers int
	if err = h.db.QueryRow("SELECT count(*) FROM read_markers").Scan(&markers); err != nil || markers != 0 {
		t.Fatal("search changed read status")
	}
	expect(t, h.call(c, "DELETE", "/v1/conversations/seed-1/messages", "", ""), 200)
	if len(search(c, "柳梢", 0, 0)) != 0 {
		t.Fatal("deleted message still searchable")
	}
}

func TestEventHubPrivateAndBroadcast(t *testing.T) {
	var hub eventHub
	a, closeA := hub.subscribe("a")
	defer closeA()
	b, closeB := hub.subscribe("b")
	defer closeB()
	hub.notify("a", "recovery", 0)
	if len(a) != 1 || len(b) != 0 {
		t.Fatal("private event sent to wrong account")
	}
	hub.notify("", "announcements", 0)
	if len(a) != 2 || len(b) != 1 {
		t.Fatal("broadcast not delivered")
	}
	for i := range 32 {
		hub.notify("a", "chat", int64(i))
	}
	var last change
	for len(a) > 0 {
		last = <-a
	}
	if last.Scope != "all" || last.Seq != 31 || len(b) != 1 {
		t.Fatalf("overflow: %+v", last)
	}
}
