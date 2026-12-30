package main

import (
	"context"
	"encoding/json"
	"fmt"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"runtime"
	"slices"
	"strconv"
	"testing"
	"time"

	"github.com/google/uuid"
	"oly-persona/internal/commerce"
)

// Opt-in longevity regression. No external model, network or billing credentials.
// For example: OLY_SOAK=45m go test . -run '^TestSoak$' -timeout 55m -v
func TestSoak(t *testing.T) {
	if os.Getenv("OLY_SOAK") == "" {
		t.Skip("set OLY_SOAK for the local endurance suite")
	}
	duration, err := time.ParseDuration(os.Getenv("OLY_SOAK"))
	if err != nil || duration < time.Second {
		t.Fatal("invalid OLY_SOAK duration")
	}
	dbfile := filepath.Join(t.TempDir(), "soak.db")
	cfg := config{Commerce: commerce.Config{FreeDaily: 100000, PlusDaily: 200000}}
	h := setup(t, dbfile, cfg)
	var sessions []*http.Cookie
	var users []account
	for i := 0; i < 4; i++ {
		c, u := h.register(t, fmt.Sprintf("soak%d", i))
		sessions = append(sessions, c)
		users = append(users, u)
		expect(t, h.call(c, "PUT", "/v1/roam/running", `{"running":true}`, ""), 200)
	}
	start := time.Now()
	nextReport := start.Add(time.Minute)
	nextReload := start.Add(5 * time.Minute)
	var calls, turns, reloads int
	var samples []int64
	counts := make([]int, len(users))
	report := func() {
		var m runtime.MemStats
		runtime.ReadMemStats(&m)
		slices.Sort(samples)
		var p95 int64
		if len(samples) > 0 {
			p95 = samples[(len(samples)-1)*95/100]
		}
		bytes := int64(0)
		for _, suffix := range []string{"", "-wal", "-shm"} {
			if st, e := os.Stat(dbfile + suffix); e == nil {
				bytes += st.Size()
			}
		}
		t.Logf("elapsed=%s http=%d turns=%d reopen=%d p95=%.2fms heap=%.1fMiB go=%d storage=%.1fMiB",
			time.Since(start).Round(time.Second), calls, turns, reloads, float64(p95)/1000,
			float64(m.HeapAlloc)/(1<<20), runtime.NumGoroutine(), float64(bytes)/(1<<20))
		samples = samples[:0]
	}
	for time.Since(start) < duration {
		round := time.Now()
		idx := turns % len(sessions)
		c := sessions[idx]
		call := func(method, url, body, key string) *httptest.ResponseRecorder {
			before := time.Now()
			resp := h.call(c, method, url, body, key)
			samples = append(samples, time.Since(before).Microseconds())
			calls++
			expect(t, resp, 200)
			return resp
		}
		prompt := fmt.Sprintf("第 %d 次看月亮，账号 %s 在哪里？", turns, users[idx].Name)
		id := uuid.NewString()
		payload, _ := json.Marshal(messageInput{Message: prompt})
		chat := func() ChatMessage {
			return as[ChatMessage](t, call("POST", "/v1/personas/seed-1/chat", string(payload), id))
		}
		reply := chat()
		if chat().ID != reply.ID {
			t.Fatal("replay changed the response")
		}
		counts[idx]++
		list := as[[]conversationPreview](t, call("GET", "/v1/conversations", "", ""))
		if len(list) != 2 || list[0].Last == nil || list[0].Last.ID != reply.ID || list[0].Unread != 1 {
			t.Fatalf("unexpected preview: %+v", list)
		}
		seq := list[0].Last.Seq
		call("PUT", "/v1/conversations/seed-1/read", `{"seq":`+strconv.FormatInt(seq, 10)+"}", "")
		history := as[[]ChatMessage](t, call("GET", "/v1/conversations/seed-1/messages?limit=2", "", ""))
		if len(history) != 2 || history[0].Content != prompt || history[1].ID != reply.ID {
			t.Fatal("incorrect history")
		}
		summary := as[commerce.Summary](t, call("GET", "/v1/billing/summary", "", ""))
		if summary.Reserved != 0 || summary.Used != counts[idx] {
			t.Fatalf("unexpected billing for %d: %+v", idx, summary)
		}
		if err = h.advance(context.Background(), round.Unix()); err != nil {
			t.Fatal(err)
		}
		if turns%5 == 0 {
			call("GET", "/v1/roam", "", "")
			call("GET", "/v1/rooms", "", "")
		}
		turns++
		if time.Now().After(nextReport) {
			report()
			nextReport = nextReport.Add(time.Minute)
		}
		if time.Now().After(nextReload) {
			if err = h.db.Close(); err != nil {
				t.Fatal(err)
			}
			h = setup(t, dbfile, cfg)
			reloads++
			for _, c := range sessions {
				expect(t, h.call(c, "GET", "/v1/auth/me", "", ""), 200)
			}
			nextReload = nextReload.Add(5 * time.Minute)
		}
		if left := min(time.Second-time.Since(round), duration-time.Since(start)); left > 0 {
			time.Sleep(left)
		}
	}
	for i, u := range users {
		var n int
		if err = h.db.QueryRow("SELECT count(*) FROM messages WHERE user_id=? AND conversation_id='seed-1'", u.ID).Scan(&n); err != nil || n != 2*counts[i] {
			t.Fatalf("user %d missing history: %d / %d, err=%v", i, n, counts[i], err)
		}
	}
	var result string
	if err = h.db.QueryRow("PRAGMA quick_check").Scan(&result); err != nil || result != "ok" {
		t.Fatalf("integrity check: %s, %v", result, err)
	}
	report()
}
