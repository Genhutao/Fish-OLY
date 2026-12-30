package main

import (
	"context"
	"encoding/json"
	"fmt"
	"net/http/httptest"
	"net/netip"
	"path/filepath"
	"testing"
	"time"

	"github.com/google/uuid"
)

func TestConversationIndexUpgradeAndWipe(t *testing.T) {
	file := filepath.Join(t.TempDir(), "upgrade.db")
	h := setup(t, file, config{})
	c, u := h.register(t, "upgrade")
	groups := as[[]Group](t, h.call(c, "GET", "/v1/rooms", "", ""))
	only := ""
	for _, g := range groups {
		if len(g.MemberIDs) == 1 {
			only = g.ID
		}
	}
	if only == "" {
		t.Fatal("missing single-member room")
	}
	route := "/v1/rooms/" + only + "/say"
	expect(t, h.call(c, "POST", route, `{"message":"月下测试"}`, uuid.NewString()), 200)
	if _, err := h.db.Exec("DROP TABLE conversation_index;DROP TABLE server_migrations"); err != nil {
		t.Fatal(err)
	}
	h.db.Close()
	h = setup(t, file, config{})
	if got := as[[]conversationPreview](t, h.call(c, "GET", "/v1/conversations", "", "")); len(got) != 2 {
		t.Fatal("persona list was not migrated")
	}
	hist := as[[]ChatMessage](t, h.call(c, "GET", "/v1/conversations/"+only+"/messages", "", ""))
	if len(hist) < 2 {
		t.Fatal("history lost")
	}
	read := func(n int64) {
		expect(t, h.call(c, "PUT", "/v1/conversations/"+only+"/read", fmt.Sprintf(`{"seq":%d}`, n), ""), 200)
	}
	read(hist[len(hist)-1].Seq)
	read(hist[0].Seq)
	var current int64
	if err := h.db.QueryRow("SELECT seq FROM read_markers WHERE user_id=? AND conversation_id=?", u.ID, only).Scan(&current); err != nil || current != hist[len(hist)-1].Seq {
		t.Fatal("non-monotonic read position")
	}
	expect(t, h.call(c, "DELETE", "/v1/personas/seed-2", "", ""), 200)
	expect(t, h.call(c, "GET", "/v1/conversations/"+only+"/messages", "", ""), 404)
	for _, table := range []string{"messages", "conversation_index", "read_markers", "receipts"} {
		col := "conversation_id"
		if table == "receipts" {
			col = "resource_id"
		}
		var n int
		if err := h.db.QueryRow("SELECT count(*) FROM "+table+" WHERE user_id=? AND "+col+"=?", u.ID, only).Scan(&n); err != nil || n != 0 {
			t.Errorf("room data survived: %s n=%d err=%v", table, n, err)
		}
	}
}

func TestNoAutonomousRoomsWhenOffline(t *testing.T) {
	h := setup(t, "", config{})
	c, u := h.register(t, "away")
	expect(t, h.call(c, "PUT", "/v1/roam/running", `{"running":true}`, ""), 200)
	var before, after int
	count := func(v *int) {
		if err := h.db.QueryRow("SELECT count(*) FROM messages").Scan(v); err != nil {
			t.Fatal(err)
		}
	}
	count(&before)
	now := time.Now().Unix()
	for i := 1; i <= 24; i++ {
		if err := h.tickAccount(context.Background(), u.ID, now+int64(i*9), false); err != nil {
			t.Fatal(err)
		}
	}
	count(&after)
	if before != after {
		t.Fatalf("offline generated %d messages", after-before)
	}
	if rs := as[RoamView](t, h.call(c, "GET", "/v1/roam", "", "")); rs.Tick != 24 {
		t.Fatalf("roaming stopped: %d", rs.Tick)
	}
}

func TestStaleSettingsRejected(t *testing.T) {
	h := setup(t, "", config{})
	c, _ := h.register(t, "prefs")
	settings := as[AppSettings](t, h.call(c, "GET", "/v1/settings", "", ""))
	settings.Theme = "light"
	settings.Model = "wrong-model"
	body, _ := json.Marshal(settings)
	changed := as[AppSettings](t, h.call(c, "PUT", "/v1/settings", string(body), ""))
	if changed.Revision != settings.Revision+1 || changed.Model == "wrong-model" || changed.Theme != "light" {
		t.Fatal("bad settings revision or model override")
	}
	expect(t, h.call(c, "PUT", "/v1/settings", string(body), ""), 409)
}

func TestTrustedAddress(t *testing.T) {
	s := server{}
	r := httptest.NewRequest("POST", "/", nil)
	r.RemoteAddr = "127.0.0.1:1234"
	r.Header.Set("X-Real-IP", "192.0.2.11")
	if s.clientIP(r) != "127.0.0.1" {
		t.Fatal("forwarded headers accepted by default")
	}
	s.config.TrustedProxy = netip.MustParsePrefix("127.0.0.1/32")
	if s.clientIP(r) != "192.0.2.11" {
		t.Fatal("missing proxied client address")
	}
	r.Header.Set("X-Real-IP", "192.0.2.11, 192.0.2.12")
	if s.clientIP(r) != "127.0.0.1" {
		t.Fatal("accepted ambiguous proxy address")
	}
}
