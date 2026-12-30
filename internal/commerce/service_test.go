package commerce

import (
	"context"
	"database/sql"
	"errors"
	"fmt"
	"path/filepath"
	"sync"
	"testing"
	"time"

	_ "modernc.org/sqlite"
)

const testSecret = "test-only-generated-random-secret-used-for-offline-tests"
const testCheckout = "https://payments.invalid/oly/checkout"

var testNow = time.Date(2026, 12, 30, 6, 15, 0, 0, time.UTC)

func openDB(t *testing.T, path string) *sql.DB {
	t.Helper()
	db, err := sql.Open("sqlite", path)
	if err != nil {
		t.Fatal(err)
	}
	db.SetMaxOpenConns(1)
	t.Cleanup(func() { db.Close() })
	return db
}

func testService(t *testing.T, cfg Config) *Service {
	t.Helper()
	db := openDB(t, ":memory:")
	_, err := db.Exec(`CREATE TABLE users(id TEXT PRIMARY KEY, status TEXT NOT NULL, admin INTEGER NOT NULL);
        INSERT INTO users VALUES ('alice','active',0),('bob','active',0),('ops','active',1),
            ('gone','deleted',0),('blocked','suspended',0);
        CREATE TABLE audit(actor TEXT, action TEXT, target TEXT, created_at INTEGER);`)
	if err != nil {
		t.Fatal(err)
	}
	s, err := New(db, cfg)
	if err != nil {
		t.Fatal(err)
	}
	s.now = func() time.Time { return testNow }
	return s
}

func checkErr(t *testing.T, err, want error) {
	t.Helper()
	if !errors.Is(err, want) {
		t.Fatalf("got %v, want %v", err, want)
	}
}

func summaryFor(t *testing.T, s *Service, user string) Summary {
	t.Helper()
	summary, err := s.Summary(t.Context(), user)
	if err != nil {
		t.Fatal(err)
	}
	return summary
}

func settle(s *Service, ctx context.Context, user, id string, in, out int) error {
	return s.transaction(ctx, func(tx *sql.Tx) error {
		return s.SettleTx(ctx, tx, user, id, in, out)
	})
}

func TestConfiguration(t *testing.T) {
	db := openDB(t, ":memory:")
	for _, cfg := range []Config{
		{CheckoutURL: testCheckout},
		{WebhookSecret: testSecret},
		{CheckoutURL: testCheckout, WebhookSecret: "short"},
		{CheckoutURL: "http://payments.invalid", WebhookSecret: testSecret},
		{CheckoutURL: testCheckout + "?another=yes", WebhookSecret: testSecret},
		{CheckoutURL: testCheckout + "#frag", WebhookSecret: testSecret},
		{CheckoutURL: "https://u:p@payments.invalid", WebhookSecret: testSecret},
		{PlusAmountFen: -1}, {FreeDaily: 50, PlusDaily: 50}, {FreeDaily: -1},
		{ReservationTTL: -time.Minute},
	} {
		if _, err := New(db, cfg); err == nil {
			t.Fatalf("invalid config accepted: %+v", cfg)
		}
	}
	if _, err := New(nil, Config{}); err == nil {
		t.Fatal("nil db accepted")
	}
}

func TestSchemaPersistenceAndVersionCheck(t *testing.T) {
	path := filepath.Join(t.TempDir(), "billing.sqlite")
	db := openDB(t, path)
	s, err := New(db, Config{})
	checkErr(t, err, nil)
	ctx := t.Context()
	checkErr(t, s.Reserve(ctx, "u", "one", "chat", "unit"), nil)
	checkErr(t, settle(s, ctx, "u", "one", 4, 9), nil)
	checkErr(t, db.Close(), nil)
	db = openDB(t, path)
	s, err = New(db, Config{})
	checkErr(t, err, nil)
	if got := summaryFor(t, s, "u"); got.Used != 1 || got.TokensOut != 9 || got.CheckoutEnabled {
		t.Fatalf("bad restart: %+v", got)
	}
	_, err = db.Exec("INSERT INTO billing_migrations VALUES (3,0)")
	checkErr(t, err, nil)
	if _, err := New(db, Config{}); err == nil {
		t.Fatal("future version accepted")
	}
}

func TestUsageTransactionIsolationAndIdempotency(t *testing.T) {
	s := testService(t, Config{FreeDaily: 2})
	ctx := t.Context()
	checkErr(t, s.Reserve(ctx, "alice", "one", "chat", "unit"), nil)
	checkErr(t, s.Reserve(ctx, "alice", "one", "chat", "unit"), ErrPending)
	checkErr(t, s.Reserve(ctx, "alice", "one", "room", "unit"), ErrConflict)
	checkErr(t, s.Reserve(ctx, "bob", "one", "chat", "unit"), nil)
	checkErr(t, s.Reserve(ctx, "alice", "two", "story", "unit"), nil)
	checkErr(t, s.Reserve(ctx, "alice", "three", "extract", "unit"), ErrQuota)
	checkErr(t, settle(s, ctx, "alice", "missing", 2, 3), ErrNotFound)
	checkErr(t, settle(s, ctx, "alice", "one", -1, 3), ErrInvalid)
	if got := summaryFor(t, s, "alice"); got.Reserved != 2 || got.Remaining != 0 || got.TokensIn != 0 {
		t.Fatalf("bad hold: %+v", got)
	}
	tx, err := s.db.BeginTx(ctx, nil)
	checkErr(t, err, nil)
	checkErr(t, s.SettleTx(ctx, tx, "alice", "one", 16, 8), nil)
	checkErr(t, tx.Rollback(), nil)
	if got := summaryFor(t, s, "alice"); got.Used != 0 || got.Reserved != 2 {
		t.Fatalf("rollback lost: %+v", got)
	}
	checkErr(t, settle(s, ctx, "alice", "one", 16, 8), nil)
	checkErr(t, settle(s, ctx, "alice", "one", 16, 8), nil)
	checkErr(t, settle(s, ctx, "alice", "one", 16, 9), ErrConflict)
	checkErr(t, s.Reserve(ctx, "alice", "one", "chat", "unit"), ErrSettled)
	checkErr(t, s.Release(ctx, "alice", "one"), nil)
	checkErr(t, s.Release(ctx, "alice", "two"), nil)
	checkErr(t, s.Release(ctx, "alice", "two"), nil)
	if got := summaryFor(t, s, "alice"); got.Used != 1 || got.Reserved != 0 || got.Remaining != 1 ||
		got.TokensIn != 16 || got.TokensOut != 8 {
		t.Fatalf("wrong bill: %+v", got)
	}
	if got := summaryFor(t, s, "bob"); got.Used != 0 || got.Reserved != 1 {
		t.Fatalf("cross-account change: %+v", got)
	}
	checkErr(t, s.Reserve(ctx, "alice", "two", "story", "unit"), nil)
}

func TestHoldExpiryAndUTCRollover(t *testing.T) {
	s := testService(t, Config{FreeDaily: 1})
	ctx := t.Context()
	now := time.Date(2026, 12, 30, 23, 30, 0, 0, time.UTC)
	s.now = func() time.Time { return now.In(time.FixedZone("UTC+8", 8*3600)) }
	checkErr(t, s.Reserve(ctx, "alice", "old", "chat", "mock"), nil)
	now = now.Add(15 * time.Minute)
	checkErr(t, settle(s, ctx, "alice", "old", 0, 0), ErrExpired)
	checkErr(t, s.Reserve(ctx, "alice", "old", "chat", "mock"), ErrExpired)
	if got := summaryFor(t, s, "alice"); got.Reserved != 0 || got.Remaining != 1 {
		t.Fatalf("stale hold: %+v", got)
	}
	now = now.Add(14 * time.Minute)
	checkErr(t, s.Reserve(ctx, "alice", "late", "room", "mock"), nil)
	now = now.Add(time.Minute)
	checkErr(t, s.Reserve(ctx, "alice", "next", "room", "mock"), nil)
	checkErr(t, settle(s, ctx, "alice", "late", 3, 4), nil)
	if got := summaryFor(t, s, "alice"); got.Reserved != 1 || got.Used != 0 || got.TokensIn != 0 ||
		!got.ResetsAt.Equal(now.Add(24*time.Hour)) {
		t.Fatalf("wrong day: %+v", got)
	}
}

func TestConcurrentQuota(t *testing.T) {
	s := testService(t, Config{FreeDaily: 7})
	ctx := t.Context()
	var wg sync.WaitGroup
	for i := 0; i < 48; i++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			err := s.Reserve(ctx, "alice", fmt.Sprint(i), "chat", "mock")
			if err != nil && !errors.Is(err, ErrQuota) {
				t.Errorf("reservation: %v", err)
			}
		}()
	}
	wg.Wait()
	if got := summaryFor(t, s, "alice"); got.Reserved != 7 || got.Remaining != 0 {
		t.Fatalf("quota race: %+v", got)
	}
}
