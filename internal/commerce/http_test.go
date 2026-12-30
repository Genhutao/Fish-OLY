package commerce

import (
	"crypto/hmac"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"net/http"
	"net/http/httptest"
	"net/url"
	"strconv"
	"strings"
	"sync"
	"testing"
	"time"
)

func request(s *Service, uid, method, path, body string, headers map[string]string) *httptest.ResponseRecorder {
	rec := httptest.NewRecorder()
	req := httptest.NewRequest(method, path, strings.NewReader(body))
	req.Header.Set("Content-Type", "application/json")
	for k, v := range headers {
		req.Header.Set(k, v)
	}
	handler := s.Handler(func(*http.Request) (string, bool) { return uid, uid == "ops" })
	handler.ServeHTTP(rec, req)
	return rec
}

func mustJSON[T any](t *testing.T, rec *httptest.ResponseRecorder, status int) T {
	t.Helper()
	if rec.Code != status || rec.Header().Get("Cache-Control") != "no-store" {
		t.Fatalf("status %d, want %d, headers %v, response %s", rec.Code, status, rec.Header(), rec.Body.String())
	}
	var v T
	if err := json.Unmarshal(rec.Body.Bytes(), &v); err != nil {
		t.Fatal(err)
	}
	return v
}

func key(k string) map[string]string { return map[string]string{"Idempotency-Key": k} }

func TestBillingHTTPGuards(t *testing.T) {
	s := testService(t, Config{})
	for _, c := range []struct {
		uid, method, path, body string
		headers                 map[string]string
		status                  int
	}{
		{"", "GET", "/v1/billing/summary", "", nil, 401},
		{"", "POST", "/v1/billing/orders", "{}", nil, 401},
		{"alice", "GET", "/v1/admin/billing/overview", "", nil, 403},
		{"alice", "POST", "/v1/admin/billing/grants", "{}", nil, 403},
		{"alice", "GET", "/v1/billing/usage?limit=101", "", nil, 400},
		{"alice", "GET", "/v1/billing/orders?cursor=-1", "", nil, 400},
		{"alice", "POST", "/v1/billing/orders", `{"planId":"plus"}`, key("order-001"), 503},
		{"", "POST", "/v1/billing/webhook", `{}`, nil, 503},
		{"alice", "POST", "/v1/billing/orders", `{"amountFen":1}`, nil, 400},
		{"alice", "POST", "/v1/billing/orders", `{} {}`, nil, 400},
		{"alice", "POST", "/v1/billing/orders", strings.Repeat("a", 8193), nil, 413},
		{"alice", "POST", "/v1/billing/orders", `{}`, map[string]string{"Content-Type": "text/plain"}, 415},
		{"ops", "POST", "/v1/admin/billing/grants", `{"userId":"alice","days":1,"reason":"补偿"}`, nil, 400},
		{"ops", "POST", "/v1/admin/billing/grants", `{"userId":"alice","days":0,"reason":"补偿"}`, key("grant-001"), 400},
		{"ops", "POST", "/v1/admin/billing/grants", `{"userId":"alice","days":1,"reason":"  "}`, key("grant-001"), 400},
		{"ops", "POST", "/v1/admin/billing/grants", `{"userId":"gone","days":1,"reason":"补偿"}`, key("grant-001"), 404},
		{"ops", "POST", "/v1/admin/billing/grants", `{"userId":"blocked","days":1,"reason":"补偿"}`, key("grant-001"), 404},
		{"ops", "POST", "/v1/admin/billing/grants", `{"userId":"nobody","days":1,"reason":"补偿"}`, key("grant-001"), 404},
	} {
		r := request(s, c.uid, c.method, c.path, c.body, c.headers)
		if r.Code != c.status {
			t.Errorf("%s %s: got %d, want %d: %s", c.method, c.path, r.Code, c.status, r.Body.String())
		}
		if strings.Contains(r.Body.String(), testSecret) {
			t.Fatal("leaked secret")
		}
	}
}

func TestUsagePaginationAndOverview(t *testing.T) {
	s := testService(t, Config{})
	ctx := t.Context()
	for i, user := range []string{"alice", "bob", "alice", "alice"} {
		id := fmt.Sprint(i)
		checkErr(t, s.Reserve(ctx, user, id, "chat", "mock"), nil)
		checkErr(t, settle(s, ctx, user, id, 3, i), nil)
	}
	checkErr(t, s.Reserve(ctx, "alice", "pending", "chat", "mock"), nil)
	p := mustJSON[Page[Usage]](t, request(s, "alice", "GET", "/v1/billing/usage?limit=2", "", nil), 200)
	if len(p.Items) != 2 || p.NextCursor == 0 || p.Items[0].TokensOut != 3 || p.Items[1].TokensOut != 2 {
		t.Fatalf("wrong page: %+v", p)
	}
	path := fmt.Sprintf("/v1/billing/usage?limit=2&cursor=%d", p.NextCursor)
	p = mustJSON[Page[Usage]](t, request(s, "alice", "GET", path, "", nil), 200)
	if len(p.Items) != 1 || p.NextCursor != 0 || p.Items[0].TokensOut != 0 {
		t.Fatalf("wrong second page: %+v", p)
	}
	stats := mustJSON[Overview](t, request(s, "ops", "GET", "/v1/admin/billing/overview", "", nil), 200)
	if stats.RequestsToday != 4 || stats.TokensInToday != 12 || stats.TokensOutToday != 6 {
		t.Fatalf("stats: %+v", stats)
	}
}

func TestGrantRenewalAuditAndExpiration(t *testing.T) {
	s := testService(t, Config{FreeDaily: 1, PlusDaily: 2})
	ctx := t.Context()
	checkErr(t, s.Reserve(ctx, "alice", "one", "chat", "mock"), nil)
	checkErr(t, settle(s, ctx, "alice", "one", 1, 0), nil)
	checkErr(t, s.Reserve(ctx, "alice", "two", "chat", "mock"), ErrQuota)
	const path = "/v1/admin/billing/grants"
	const body = `{"userId":"alice","days":3,"reason":"维护补偿"}`
	for _, tc := range []struct {
		k    string
		days int
	}{{"grant-001", 3}, {"grant-001", 3}, {"grant-002", 6}, {"grant-001", 3}} {
		v := mustJSON[grantReceipt](t, request(s, "ops", "POST", path, body, key(tc.k)), 200)
		if v.UserID != "alice" || !v.ExpiresAt.Equal(testNow.AddDate(0, 0, tc.days)) {
			t.Fatalf("bad grant receipt: %+v", v)
		}
	}
	mustJSON[any](t, request(s, "ops", "POST", path, strings.Replace(body, "alice", "bob", 1), key("grant-001")), 409)
	var total int
	checkErr(t, s.db.QueryRow(`SELECT COUNT(*) FROM audit WHERE actor='ops' AND action='billing.grant' AND target='alice'`).Scan(&total), nil)
	if total != 2 {
		t.Fatalf("wrong audit count %d", total)
	}
	mustJSON[any](t, request(s, "alice", "GET", path, "", nil), 403)
	page := mustJSON[Page[grantRecord]](t, request(s, "ops", "GET", path+"?limit=1", "", nil), 200)
	if page.NextCursor == 0 || len(page.Items) != 1 || page.Items[0].UserID != "alice" ||
		page.Items[0].AdminID != "ops" || page.Items[0].Reason != "维护补偿" || page.Items[0].Days != 3 {
		t.Fatalf("bad grant history: %+v", page)
	}
	page = mustJSON[Page[grantRecord]](t, request(s, "ops", "GET", fmt.Sprintf("%s?cursor=%d", path, page.NextCursor), "", nil), 200)
	if page.NextCursor != 0 || len(page.Items) != 1 || !page.Items[0].ExpiresAt.Equal(testNow.AddDate(0, 0, 3)) {
		t.Fatalf("bad second grant page: %+v", page)
	}
	checkErr(t, s.Reserve(ctx, "alice", "two", "chat", "mock"), nil)
	if got := summaryFor(t, s, "alice"); got.Plan.ID != "plus" || got.Remaining != 0 || got.Reserved != 1 || got.Used != 1 {
		t.Fatalf("bad upgraded quotas: %+v", got)
	}
	s.now = func() time.Time { return testNow.AddDate(0, 0, 6) }
	if got := summaryFor(t, s, "alice"); got.Plan.ID != "free" || got.ExpiresAt != nil || got.Remaining != 1 {
		t.Fatalf("failed expiry: %+v", got)
	}
	_, err := s.db.Exec(`UPDATE users SET admin=0 WHERE id='ops'`)
	checkErr(t, err, nil)
	mustJSON[any](t, request(s, "ops", "POST", path, body, key("grant-003")), 403)
}

func TestGrantRollsBackWithAudit(t *testing.T) {
	s := testService(t, Config{})
	_, err := s.db.Exec(`CREATE TRIGGER fail_audit BEFORE INSERT ON audit BEGIN SELECT RAISE(FAIL,'unwritable'); END`)
	checkErr(t, err, nil)
	if _, err := s.grant(t.Context(), "ops", "grant-001", grantRequest{"alice", 15, "补偿"}); err == nil {
		t.Fatal("expected rollback")
	}
	if got := summaryFor(t, s, "alice"); got.Plan.ID != "free" {
		t.Fatalf("unlogged grant: %+v", got)
	}
}

func paymentService(t *testing.T) *Service {
	return testService(t, Config{WebhookSecret: testSecret, CheckoutURL: testCheckout})
}

func create(t *testing.T, s *Service, user, k string) Order {
	t.Helper()
	return mustJSON[Order](t, request(s, user, "POST", "/v1/billing/orders", `{"planId":"plus"}`, key(k)), 200)
}

// Reproduce the external adapter's documented protocol without touching a
// network or sharing the service's signing implementation.
func sign(data string) string {
	h := hmac.New(sha256.New, []byte(testSecret))
	h.Write([]byte(data))
	return hex.EncodeToString(h.Sum(nil))
}

func webhook(s *Service, p payment, at time.Time) *httptest.ResponseRecorder {
	data, _ := json.Marshal(p)
	ts := strconv.FormatInt(at.Unix(), 10)
	return request(s, "", "POST", "/v1/billing/webhook", string(data), map[string]string{
		"X-OLY-Timestamp": ts,
		"X-OLY-Signature": sign("webhook\n" + ts + "\n" + string(data)),
	})
}

func TestCheckoutOwnershipAndPriceSnapshot(t *testing.T) {
	s := paymentService(t)
	order := create(t, s, "alice", "payment-001")
	if order.Status != "pending" || order.AmountFen != 1990 || order.Currency != "CNY" || order.PaidAt != nil {
		t.Fatalf("bad order: %+v", order)
	}
	u, err := url.Parse(order.CheckoutURL)
	checkErr(t, err, nil)
	q := u.Query()
	sig := q.Get("signature")
	q.Del("signature")
	expected := fmt.Sprintf("amount_fen=1990&currency=CNY&expires_at=%d&order_id=%s", testNow.Add(30*time.Minute).Unix(), order.ID)
	if u.Host != "payments.invalid" || q.Encode() != expected || sign("checkout\n"+expected) != sig {
		t.Fatalf("bad checkout link: %s", order.CheckoutURL)
	}
	s.plus.AmountFen = 2500
	if retry := create(t, s, "alice", "payment-001"); retry.ID != order.ID || retry.AmountFen != 1990 {
		t.Fatalf("order changed: %+v", retry)
	}
	if second := create(t, s, "bob", "payment-001"); second.ID == order.ID || second.AmountFen != 2500 {
		t.Fatal("bad key scope")
	}
	path := "/v1/billing/orders/" + order.ID
	mustJSON[any](t, request(s, "bob", "GET", path, "", nil), 404)
	mustJSON[any](t, request(s, "alice", "POST", "/v1/billing/orders", `{"planId":"free"}`, key("new-key-1")), 400)
	mustJSON[any](t, request(s, "alice", "POST", "/v1/billing/orders", `{"planId":"plus","amountFen":1}`, key("new-key-1")), 400)
	s.now = func() time.Time { return testNow.Add(31 * time.Minute) }
	expired := mustJSON[Order](t, request(s, "alice", "GET", path, "", nil), 200)
	if expired.Status != "expired" || expired.CheckoutURL != "" {
		t.Fatalf("expired: %+v", expired)
	}
	notify := payment{order.ID, "tx-1", "paid", 1990, "CNY", testNow.Add(time.Minute)}
	mustJSON[any](t, webhook(s, notify, s.now()), 200)
	paid := mustJSON[Order](t, request(s, "alice", "GET", path, "", nil), 200)
	if paid.Status != "paid" || paid.CheckoutURL != "" || paid.PaidAt == nil {
		t.Fatalf("wrong payment status: %+v", paid)
	}
}

func TestWebhookValidationAndDeduplication(t *testing.T) {
	s := paymentService(t)
	first := create(t, s, "alice", "payment-001")
	second := create(t, s, "alice", "payment-002")
	notify := payment{first.ID, "tx-1", "paid", 1990, "CNY", testNow}
	mustJSON[any](t, request(s, "", "POST", "/v1/billing/webhook", "{}", nil), 403)
	mustJSON[any](t, webhook(s, notify, testNow.Add(-301*time.Second)), 403)
	mustJSON[any](t, webhook(s, notify, testNow.Add(301*time.Second)), 403)
	bad := notify
	bad.AmountFen = 1
	mustJSON[any](t, webhook(s, bad, testNow), 409)
	bad = notify
	bad.Currency = "USD"
	mustJSON[any](t, webhook(s, bad, testNow), 400)
	bad = notify
	bad.Status = "pending"
	mustJSON[any](t, webhook(s, bad, testNow), 400)
	bad = notify
	bad.PaidAt = testNow.Add(-time.Minute)
	mustJSON[any](t, webhook(s, bad, testNow), 409)
	bad = notify
	bad.OrderID = "unknown"
	mustJSON[any](t, webhook(s, bad, testNow), 404)
	if got := summaryFor(t, s, "alice"); got.Plan.ID != "free" {
		t.Fatalf("unauthorized change: %+v", got)
	}
	var wg sync.WaitGroup
	for i := 0; i < 10; i++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			if r := webhook(s, notify, testNow); r.Code != 200 {
				t.Errorf("retry failed: %d %s", r.Code, r.Body.String())
			}
		}()
	}
	wg.Wait()
	bad = notify
	bad.TransactionID = "different"
	mustJSON[any](t, webhook(s, bad, testNow), 409)
	if got := summaryFor(t, s, "alice"); got.ExpiresAt == nil || !got.ExpiresAt.Equal(testNow.AddDate(0, 0, 30)) {
		t.Fatalf("duplicate grant: %+v", got)
	}
	notify.OrderID = second.ID
	mustJSON[any](t, webhook(s, notify, testNow), 409)
	notify.TransactionID = "tx-2"
	mustJSON[any](t, webhook(s, notify, testNow), 200)
	if got := summaryFor(t, s, "alice"); got.ExpiresAt == nil || !got.ExpiresAt.Equal(testNow.AddDate(0, 0, 60)) {
		t.Fatalf("renewal lost: %+v", got)
	}
	stats := mustJSON[Overview](t, request(s, "ops", "GET", "/v1/admin/billing/overview", "", nil), 200)
	if stats.ActivePlus != 1 || stats.PaidOrdersToday != 2 || stats.RevenueFenToday != 3980 {
		t.Fatalf("wrong revenue: %+v", stats)
	}
}

func TestOrderPaginationAndRateLimit(t *testing.T) {
	s := paymentService(t)
	first := create(t, s, "alice", "user-key-0")
	for i := 1; i < 20; i++ {
		create(t, s, "alice", fmt.Sprintf("user-key-%d", i))
	}
	mustJSON[any](t, request(s, "alice", "POST", "/v1/billing/orders", `{"planId":"plus"}`, key("user-key-20")), 429)
	if retry := create(t, s, "alice", "user-key-0"); retry.ID != first.ID {
		t.Fatal("retry lost under rate limit")
	}
	p := mustJSON[Page[Order]](t, request(s, "alice", "GET", "/v1/billing/orders?limit=19", "", nil), 200)
	if len(p.Items) != 19 || p.NextCursor == 0 {
		t.Fatal("wrong first order page")
	}
	path := fmt.Sprintf("/v1/billing/orders?cursor=%d", p.NextCursor)
	p = mustJSON[Page[Order]](t, request(s, "alice", "GET", path, "", nil), 200)
	if len(p.Items) != 1 || p.NextCursor != 0 || p.Items[0].ID != first.ID {
		t.Fatal("wrong second order page")
	}
}
