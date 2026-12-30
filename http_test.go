package main

import (
	"bytes"
	"encoding/json"
	"fmt"
	"io"
	"net/http"
	"net/http/httptest"
	"path/filepath"
	"strings"
	"sync"
	"sync/atomic"
	"testing"

	"github.com/google/uuid"
	"oly-persona/internal/commerce"
)

type harness struct {
	*server
	h http.Handler
}

func setup(t *testing.T, dbfile string, c config) *harness {
	t.Helper()
	if dbfile == "" {
		dbfile = filepath.Join(t.TempDir(), "test.db")
	}
	db, err := openDB(dbfile)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { db.Close() })
	if c.Model == "" {
		c.Model = "test-model"
	}
	s, err := newServer(db, c)
	if err != nil {
		t.Fatal(err)
	}
	return &harness{s, s.handler()}
}
func (h *harness) call(cookie *http.Cookie, method, url, body, key string) *httptest.ResponseRecorder {
	r := httptest.NewRequest(method, url, strings.NewReader(body))
	r.Header.Set("Content-Type", "application/json")
	r.Header.Set("X-OLY-Client", "web")
	if cookie != nil {
		r.AddCookie(cookie)
	}
	if key != "" {
		r.Header.Set("Idempotency-Key", key)
	}
	w := httptest.NewRecorder()
	h.h.ServeHTTP(w, r)
	return w
}
func expect(t *testing.T, w *httptest.ResponseRecorder, code int) string {
	t.Helper()
	if w.Code != code {
		t.Fatalf("expected HTTP %d, got %d: %.300s", code, w.Code, w.Body.String())
	}
	return w.Body.String()
}
func as[T any](t *testing.T, w *httptest.ResponseRecorder) T {
	t.Helper()
	var v T
	expect(t, w, 200)
	if err := json.Unmarshal(w.Body.Bytes(), &v); err != nil {
		t.Fatalf("bad JSON: %.300s, %v", w.Body.String(), err)
	}
	return v
}

const testPass = "A-long-test-password-123"

func (h *harness) register(t *testing.T, name string) (*http.Cookie, account) {
	t.Helper()
	w := h.call(nil, "POST", "/v1/auth/register", fmt.Sprintf(`{"name":"%s","email":"%s@example.org","password":"%s"}`, name, name, testPass), "")
	a := as[account](t, w)
	c := w.Result().Cookies()[0]
	if !c.HttpOnly || c.SameSite != http.SameSiteLaxMode || strings.Contains(w.Body.String(), testPass) || a.Admin {
		t.Fatal("invalid registration response")
	}
	return c, a
}

func TestWorldIsolationAndRestart(t *testing.T) {
	file := filepath.Join(t.TempDir(), "oly.db")
	c := config{WebRoot: t.TempDir(), GithubToken: "do-not-expose"}
	h := setup(t, file, c)
	expect(t, h.call(nil, "GET", "/v1/personas", "", ""), 401)
	alice, u := h.register(t, "alice")
	bob, _ := h.register(t, "bob")
	p := as[Persona](t, h.call(alice, "POST", "/v1/personas", `{"name":"新角色","affection":10}`, ""))
	if p.Affection != 0 {
		t.Fatal("derived state trusted from client")
	}
	expect(t, h.call(bob, "GET", "/v1/personas/"+p.ID, "", ""), 404)
	expect(t, h.call(bob, "POST", "/v1/personas/"+p.ID+"/memories", `{"content":"跨账号写入"}`, ""), 404)
	expect(t, h.call(alice, "POST", "/v1/favorites/toggle", `{"emoji":"🐠"}`, ""), 200)
	expect(t, h.call(alice, "POST", "/v1/personas/"+p.ID+"/chat", `{"message":"月光照在湖面，记下这句话。"}`, uuid.NewString()), 200)
	expect(t, h.call(alice, "PUT", "/v1/settings", `{"apiKey":"should-not-be-accepted"}`, ""), 400)
	if err := h.db.Close(); err != nil {
		t.Fatal(err)
	}
	h = setup(t, file, c)
	if me := as[account](t, h.call(alice, "GET", "/v1/auth/me", "", "")); me.ID != u.ID {
		t.Fatal("session did not survive restart")
	}
	if list := as[[]Persona](t, h.call(alice, "GET", "/v1/personas", "", "")); len(list) != 3 {
		t.Fatal("lost personas")
	}
	if list := as[[]Persona](t, h.call(bob, "GET", "/v1/personas", "", "")); len(list) != 2 {
		t.Fatal("other account changed")
	}
	if hist := as[[]ChatMessage](t, h.call(alice, "GET", "/v1/conversations/"+p.ID+"/messages", "", "")); len(hist) != 2 || hist[0].Seq >= hist[1].Seq {
		t.Fatal("lost message history")
	}
	if f := as[[]string](t, h.call(alice, "GET", "/v1/favorites", "", "")); len(f) != 1 {
		t.Fatal("lost favorites")
	}
	if f := as[[]string](t, h.call(bob, "GET", "/v1/favorites", "", "")); len(f) != 0 {
		t.Fatal("favorites leaked")
	}
	preview := as[[]conversationPreview](t, h.call(alice, "GET", "/v1/conversations", "", ""))
	if len(preview) != 3 || preview[0].PersonaID != p.ID || preview[0].Last == nil {
		t.Fatal("preview query failed")
	}
	data := expect(t, h.call(alice, "GET", "/v1/auth/export", "", ""), 200)
	if !json.Valid([]byte(data)) || strings.Contains(data, "do-not-expose") || !strings.Contains(data, "记下这句话") {
		t.Fatal("incorrect export")
	}
	expect(t, h.call(alice, "DELETE", "/v1/personas/"+p.ID, "", ""), 200)
	expect(t, h.call(alice, "GET", "/v1/conversations/"+p.ID+"/messages", "", ""), 404)
}

func TestConcurrentReplayAndQuota(t *testing.T) {
	h := setup(t, "", config{Commerce: commerce.Config{FreeDaily: 1}})
	c, _ := h.register(t, "chat")
	id := uuid.NewString()
	path := "/v1/personas/seed-1/chat"
	const n = 8
	results := make([]*httptest.ResponseRecorder, n)
	var wg sync.WaitGroup
	for i := range results {
		wg.Add(1)
		go func() { defer wg.Done(); results[i] = h.call(c, "POST", path, `{"message":"hello"}`, id) }()
	}
	wg.Wait()
	first := as[ChatMessage](t, results[0])
	for _, result := range results {
		if reply := as[ChatMessage](t, result); reply.ID != first.ID {
			t.Fatal("different replay response")
		}
	}
	expect(t, h.call(c, "POST", path, `{"message":"changed"}`, id), 409)
	expect(t, h.call(c, "POST", path, `{"message":"another"}`, uuid.NewString()), 429)
	hist := as[[]ChatMessage](t, h.call(c, "GET", "/v1/conversations/seed-1/messages", "", ""))
	if len(hist) != 2 {
		t.Fatalf("expected one pair, got %d messages", len(hist))
	}
	usage := as[commerce.Summary](t, h.call(c, "GET", "/v1/billing/summary", "", ""))
	if usage.Used != 1 || usage.Remaining != 0 || usage.Reserved != 0 {
		t.Fatalf("bad usage %+v", usage)
	}
}
func TestStreamAndFailureAtomicity(t *testing.T) {
	var attempt atomic.Int32
	mock := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		payload, _ := io.ReadAll(r.Body)
		if r.Header.Get("Authorization") != "Bearer private" || !bytes.Contains(payload, []byte(`"stream":true`)) {
			t.Error("missing provider options")
		}
		w.Header().Set("Content-Type", "text/event-stream")
		fmt.Fprint(w, "data: {\"choices\":[{\"delta\":{\"content\":\"月亮\"}}],\"usage\":{\"prompt_tokens\":22,\"completion_tokens\":1}}\n\n")
		if attempt.Add(1) == 1 {
			return
		}
		fmt.Fprint(w, "data: {\"choices\":[{\"delta\":{\"content\":\"你好\"}}],\"usage\":{\"prompt_tokens\":22,\"completion_tokens\":2}}\n\ndata: [DONE]\n\n")
	}))
	defer mock.Close()
	h := setup(t, "", config{Endpoint: mock.URL, Key: "private"})
	c, _ := h.register(t, "stream")
	settings := expect(t, h.call(c, "GET", "/v1/settings", "", ""), 200)
	if strings.Contains(settings, "private") || strings.Contains(settings, mock.URL) || strings.Contains(settings, "apiKey") {
		t.Fatal("credentials leaked")
	}
	id := uuid.NewString()
	send := func() string {
		r := httptest.NewRequest("POST", "/v1/personas/seed-1/chat", strings.NewReader(`{"message":"你好"}`))
		r.AddCookie(c)
		r.Header.Set("Content-Type", "application/json")
		r.Header.Set("Accept", "text/event-stream")
		r.Header.Set("X-OLY-Client", "web")
		r.Header.Set("Idempotency-Key", id)
		w := httptest.NewRecorder()
		h.h.ServeHTTP(w, r)
		return expect(t, w, 200)
	}
	if body := send(); !strings.Contains(body, "event: error") || strings.Contains(body, "event: done") {
		t.Fatal(body)
	}
	if usage := as[commerce.Summary](t, h.call(c, "GET", "/v1/billing/summary", "", "")); usage.Used != 0 || usage.Reserved != 0 {
		t.Fatal("charged for partial result")
	}
	if len(as[[]ChatMessage](t, h.call(c, "GET", "/v1/conversations/seed-1/messages", "", ""))) != 0 {
		t.Fatal("partial history persisted")
	}
	if body := send(); !strings.Contains(body, "event: done") || !strings.Contains(body, "月亮你好") {
		t.Fatal(body)
	}
	if usage := as[commerce.Summary](t, h.call(c, "GET", "/v1/billing/summary", "", "")); usage.Used != 1 || usage.TokensIn != 22 || usage.TokensOut != 2 {
		t.Fatalf("incorrect token settlement %+v", usage)
	}
}
