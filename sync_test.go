package main

import (
	"bufio"
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"
	"time"
)

func TestOldTabCannotChangeNewAccount(t *testing.T) {
	h := setup(t, "", config{})
	_, old := h.register(t, "oldtab")
	c, current := h.register(t, "newtab")
	edit := func(expected string) *httptest.ResponseRecorder {
		r := httptest.NewRequest("PATCH", "/v1/auth/me", strings.NewReader(`{"name":"changed"}`))
		r.AddCookie(c)
		r.Header.Set("Content-Type", "application/json")
		r.Header.Set("X-OLY-Client", "web")
		r.Header.Set("X-OLY-Account", expected)
		w := httptest.NewRecorder()
		h.h.ServeHTTP(w, r)
		return w
	}
	if !strings.Contains(expect(t, edit(old.ID), 409), "account_changed") {
		t.Fatal("identity precondition missing")
	}
	if got := as[account](t, h.call(c, "GET", "/v1/auth/me", "", "")); got.Name != current.Name {
		t.Fatal("wrong user's account edited")
	}
	if got := as[account](t, edit(current.ID)); got.Name != "changed" {
		t.Fatal("valid update not applied")
	}
}

// Use the real HTTP transport to verify flushing, session invalidation and
// subscription cleanup without a browser or a third-party provider.
func TestLiveSyncAndLogout(t *testing.T) {
	h := setup(t, "", config{})
	c, u := h.register(t, "stream")
	ts := httptest.NewServer(h.h)
	defer ts.Close()
	client := ts.Client()
	client.Timeout = 30 * time.Second
	r, err := http.NewRequest("GET", ts.URL+"/v1/stream", nil)
	if err != nil {
		t.Fatal(err)
	}
	r.AddCookie(c)
	resp, err := client.Do(r)
	if err != nil {
		t.Fatal(err)
	}
	defer resp.Body.Close()
	if resp.StatusCode != 200 || resp.Header.Get("Content-Type") != "text/event-stream; charset=utf-8" {
		t.Fatalf("invalid SSE response: %d", resp.StatusCode)
	}
	scan := bufio.NewScanner(resp.Body)
	event := func(want string) string {
		t.Helper()
		for scan.Scan() {
			line := scan.Text()
			if line == "event: ping" {
				scan.Scan()
				continue
			}
			if line == "" {
				continue
			}
			if line != "event: "+want || !scan.Scan() {
				t.Fatalf("expected %s, got %s", want, line)
			}
			return strings.TrimPrefix(scan.Text(), "data: ")
		}
		t.Fatalf("closed stream %v", scan.Err())
		return ""
	}
	syncScope := func(scope string) change {
		t.Helper()
		var got change
		if err = json.Unmarshal([]byte(event("sync")), &got); err != nil || got.Scope != scope {
			t.Fatalf("expected %s: %+v %v", scope, got, err)
		}
		return got
	}
	start := syncScope("all")
	expect(t, h.call(c, "POST", "/v1/favorites/toggle", `{"emoji":"🌙"}`, ""), 200)
	if change := syncScope("favorites"); change.Seq <= start.Seq {
		t.Fatal("stale update")
	}
	expect(t, h.call(c, "POST", "/v1/auth/logout", "", ""), 200)
	if event("expired") != "true" {
		t.Fatal("no device revocation")
	}
	for scan.Scan() {
	}
	if err = scan.Err(); err != nil {
		t.Fatal(err)
	}
	h.events.Lock()
	defer h.events.Unlock()
	if len(h.events.streams[u.ID]) != 0 {
		t.Fatal("leaked subscription")
	}
}
