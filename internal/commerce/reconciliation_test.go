package commerce

import (
	"encoding/json"
	"fmt"
	"net/http/httptest"
	"slices"
	"strconv"
	"strings"
	"sync"
	"testing"
	"time"
)

const adminOrdersPath = "/v1/admin/billing/orders"
const grantsPath = "/v1/admin/billing/grants"

func signedEvent(s *Service, n notification) *httptest.ResponseRecorder {
	body, _ := json.Marshal(n)
	ts := strconv.FormatInt(s.now().Unix(), 10)
	return request(s, "", "POST", "/v1/billing/webhook", string(body), map[string]string{
		"X-OLY-Timestamp": ts, "X-OLY-Signature": sign("webhook\n" + ts + "\n" + string(body)),
	})
}

func paidEvent(o Order, tx string) payment {
	return payment{o.ID, tx, "paid", o.AmountFen, o.Currency, o.CreatedAt}
}

func refundFor(p payment, id string, at time.Time) notification {
	p.Status = "refunded"
	return notification{payment: p, RefundID: id, RefundedAt: &at}
}

func findOrder(t *testing.T, s *Service, q string) adminOrder {
	t.Helper()
	p := mustJSON[Page[adminOrder]](t, request(s, "ops", "GET", adminOrdersPath+"?q="+q, "", nil), 200)
	if len(p.Items) != 1 || p.Items[0].Order.CheckoutURL != "" {
		t.Fatalf("unsafe or missing order %+v", p)
	}
	return p.Items[0]
}

func assertAudit(t *testing.T, s *Service, action string, want int) {
	t.Helper()
	var count int
	checkErr(t, s.db.QueryRow("SELECT COUNT(*) FROM audit WHERE action=?", action).Scan(&count), nil)
	if count != want {
		t.Fatalf("%s audit count=%d, want %d", action, count, want)
	}
}

func TestOrderLookupAndGrantCorrection(t *testing.T) {
	s := paymentService(t)
	ctx := t.Context()
	paid := paidEvent(create(t, s, "alice", "alice-paid"), "provider-alice")
	create(t, s, "bob", "bob-open-01")
	mustJSON[any](t, webhook(s, paid, testNow), 200)
	for _, q := range []string{"alice", paid.OrderID, paid.TransactionID} {
		info := findOrder(t, s, q)
		if info.UserID != "alice" || info.TransactionID != paid.TransactionID || info.ReceivedAt == nil ||
			info.Order.Status != "paid" || info.CurrentExpiry == nil || info.TermExpiresAt == nil || len(info.Reviews) > 0 {
			t.Fatalf("incorrect lookup: %+v", info)
		}
	}
	pending := findOrder(t, s, "bob")
	if pending.Order.Status != "pending" || pending.UserID != "bob" {
		t.Fatalf("pending: %+v", pending)
	}
	page := mustJSON[Page[adminOrder]](t, request(s, "ops", "GET", adminOrdersPath+"?limit=1", "", nil), 200)
	if len(page.Items) != 1 || page.Items[0].UserID != "bob" || page.NextCursor == 0 {
		t.Fatalf("first page %+v", page)
	}
	page = mustJSON[Page[adminOrder]](t, request(s, "ops", "GET", fmt.Sprintf("%s?limit=1&cursor=%d", adminOrdersPath, page.NextCursor), "", nil), 200)
	if len(page.Items) != 1 || page.Items[0].UserID != "alice" || page.NextCursor != 0 {
		t.Fatalf("second page %+v", page)
	}
	_, err := s.grant(ctx, "ops", "bob-grant", grantRequest{"bob", 2, "测试"})
	checkErr(t, err, nil)
	g := grantRequest{"alice", 7, "服务中断"}
	_, err = s.grant(ctx, "ops", "alice-grant", g)
	checkErr(t, err, nil)
	const history = "/v1/admin/billing/grants?userId=alice"
	records := mustJSON[Page[grantRecord]](t, request(s, "ops", "GET", history, "", nil), 200)
	if len(records.Items) != 1 || records.Items[0].RevokeState != "available" {
		t.Fatalf("wrong grant %+v", records)
	}
	path := fmt.Sprintf("%s/%d/revoke", grantsPath, records.Items[0].ID)
	const reason = `{"reason":"补偿账号录入错误"}`
	for i := 0; i < 2; i++ {
		mustJSON[bool](t, request(s, "ops", "POST", path, reason, key("reverse-001")), 200)
	}
	mustJSON[any](t, request(s, "ops", "POST", path, `{"reason":"改变事由"}`, key("reverse-001")), 409)
	mustJSON[any](t, request(s, "ops", "POST", path, reason, key("reverse-002")), 409)
	_, err = s.grant(ctx, "ops", "alice-grant", g)
	checkErr(t, err, errRevoked)
	originalExpiry := testNow.AddDate(0, 0, 30)
	if v := summaryFor(t, s, "alice"); v.ExpiresAt == nil || !v.ExpiresAt.Equal(originalExpiry) {
		t.Fatalf("paid time lost: %+v", v)
	}
	records = mustJSON[Page[grantRecord]](t, request(s, "ops", "GET", history, "", nil), 200)
	got := records.Items[0]
	if got.RevokeState != "revoked" || got.RevokedAt == nil || got.RevokedBy != "ops" || got.RevokeReason != "补偿账号录入错误" ||
		got.AdjustedExpiry == nil || !got.AdjustedExpiry.Equal(originalExpiry) {
		t.Fatalf("incomplete revocation audit: %+v", got)
	}
	assertAudit(t, s, "billing.revoke", 1)
}

func TestGrantReversalNeverConsumesSubsequentTime(t *testing.T) {
	s := paymentService(t)
	ctx := t.Context()
	_, err := s.grant(ctx, "ops", "grant-001", grantRequest{"alice", 3, "维护"})
	checkErr(t, err, nil)
	p := paidEvent(create(t, s, "alice", "payment-alice"), "payment-1")
	mustJSON[any](t, webhook(s, p, testNow), 200)
	input := revokeInput{"录入有误"}
	checkErr(t, s.revokeGrant(ctx, "ops", "revoke-001", 1, input), errChangedTerm)
	if got := summaryFor(t, s, "alice"); got.ExpiresAt == nil || !got.ExpiresAt.Equal(testNow.AddDate(0, 0, 33)) {
		t.Fatalf("lost renewal: %+v", got)
	}
	// A refund restores the original timestamp, but the original grant is
	// still not the latest change. Timestamp equality must never suffice.
	mustJSON[any](t, signedEvent(s, refundFor(p, "refund-1", testNow)), 200)
	checkErr(t, s.revokeGrant(ctx, "ops", "revoke-001", 1, input), errChangedTerm)
	_, err = s.grant(ctx, "ops", "grant-002", grantRequest{"bob", 5, "补偿"})
	checkErr(t, err, nil)
	s.now = func() time.Time { return testNow.Add(36 * time.Hour) }
	checkErr(t, s.revokeGrant(ctx, "ops", "revoke-002", 2, input), nil)
	if got := summaryFor(t, s, "bob"); got.Plan.ID != "free" {
		t.Fatal("unused term not removed")
	}
	var end int64
	checkErr(t, s.db.QueryRow("SELECT expires_at FROM billing_entitlements WHERE user_id='bob'").Scan(&end), nil)
	if end != s.now().Unix() {
		t.Fatalf("rewrote elapsed service: %d", end)
	}
}

func TestSignedFullRefundValidationAndDeduplication(t *testing.T) {
	s := paymentService(t)
	p := paidEvent(create(t, s, "alice", "purchase-a"), "provider-1")
	f := refundFor(p, "refund-A", testNow)
	body, _ := json.Marshal(f)
	mustJSON[any](t, request(s, "", "POST", "/v1/billing/webhook", string(body), nil), 403)
	mustJSON[any](t, signedEvent(s, f), 409) // payment has not been confirmed
	mustJSON[any](t, webhook(s, p, testNow), 200)
	for _, tc := range []struct {
		mutate func(*notification)
		status int
	}{
		{func(n *notification) { n.Status = "paid" }, 400},
		{func(n *notification) { n.RefundID = "" }, 400},
		{func(n *notification) { n.RefundedAt = nil }, 400},
		{func(n *notification) { at := testNow.Add(-time.Minute); n.RefundedAt = &at }, 400},
		{func(n *notification) { at := testNow.Add(301 * time.Second); n.RefundedAt = &at }, 400},
		{func(n *notification) { n.OrderID = "absent" }, 404},
		{func(n *notification) { n.PaidAt = testNow.Add(-time.Second) }, 409},
		{func(n *notification) { n.TransactionID = "unknown" }, 409},
		{func(n *notification) { n.AmountFen-- }, 409},
		{func(n *notification) { n.Currency = "USD" }, 400},
	} {
		bad := f
		tc.mutate(&bad)
		mustJSON[any](t, signedEvent(s, bad), tc.status)
	}
	if summaryFor(t, s, "alice").Plan.ID != "plus" {
		t.Fatal("invalid refund applied")
	}
	var wg sync.WaitGroup
	for i := 0; i < 8; i++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			if result := signedEvent(s, f); result.Code != 200 {
				t.Errorf("concurrent refund: %s", result.Body.String())
			}
		}()
	}
	wg.Wait()
	mustJSON[any](t, webhook(s, p, testNow), 200)
	if summaryFor(t, s, "alice").Plan.ID != "free" {
		t.Fatal("refund did not end unused term or payment replay reactivated it")
	}
	info := findOrder(t, s, f.RefundID)
	if info.Adjustment != "removed" || info.Order.RefundedAt == nil || info.Order.Status != "refunded" || info.RefundReceivedAt == nil {
		t.Fatalf("wrong refund receipt: %+v", info)
	}
	customer := request(s, "alice", "GET", "/v1/billing/orders/"+p.OrderID, "", nil)
	v := mustJSON[Order](t, customer, 200)
	if v.Status != "refunded" || v.RefundedAt == nil || strings.Contains(customer.Body.String(), f.RefundID) ||
		strings.Contains(customer.Body.String(), p.TransactionID) || v.CheckoutURL != "" {
		t.Fatal("wrong customer refund view")
	}
	assertAudit(t, s, "billing.refund", 1)
	o, err := s.overview(t.Context())
	checkErr(t, err, nil)
	if o.NetFenToday != 0 || o.RefundedFenToday != int64(p.AmountFen) || o.RevenueFenToday != int64(p.AmountFen) ||
		o.RefundedOrdersToday != 1 || o.OpenReviews != 0 {
		t.Fatalf("wrong refund stats: %+v", o)
	}
	mustJSON[any](t, signedEvent(s, refundFor(p, "changed", testNow)), 409)
	second := paidEvent(create(t, s, "bob", "purchase-b"), "provider-2")
	mustJSON[any](t, webhook(s, second, testNow), 200)
	mustJSON[any](t, signedEvent(s, refundFor(second, f.RefundID, testNow)), 409)
	if summaryFor(t, s, "bob").Plan.ID != "plus" {
		t.Fatal("reused refund changed another account")
	}
}

func TestBillingHoldsAndReviewActions(t *testing.T) {
	s := paymentService(t)
	ctx := t.Context()
	alice := paidEvent(create(t, s, "alice", "held-alice"), "held-tx-1")
	bob := paidEvent(create(t, s, "bob", "held-bob"), "held-tx-2")
	_, err := s.db.Exec("UPDATE users SET status='suspended' WHERE id='alice'")
	checkErr(t, err, nil)
	mustJSON[any](t, webhook(s, alice, testNow), 200)
	bob.PaidAt = testNow.Add(30 * time.Minute)
	s.now = func() time.Time { return bob.PaidAt.Add(time.Minute) }
	for i := 0; i < 2; i++ {
		mustJSON[any](t, webhook(s, bob, s.now()), 200)
	}
	aliceOrder, bobOrder := findOrder(t, s, "alice"), findOrder(t, s, "bob")
	if aliceOrder.Order.Status != "review" || aliceOrder.Reviews[0].Reason != "inactive_account" ||
		bobOrder.Reviews[0].Reason != "outside_window" || summaryFor(t, s, "alice").Plan.ID != "free" || summaryFor(t, s, "bob").Plan.ID != "free" {
		t.Fatalf("held charge was not quarantined: %+v %+v", aliceOrder, bobOrder)
	}
	assertAudit(t, s, "billing.hold", 2)
	if got := mustJSON[Page[adminOrder]](t, request(s, "ops", "GET", adminOrdersPath+"?review=true", "", nil), 200); len(got.Items) != 2 {
		t.Fatal("pending review filter")
	}
	const note = `{"action":"fulfill","reason":"已核对原支付流水"}`
	path := fmt.Sprintf("/v1/admin/billing/reviews/%d/resolve", aliceOrder.Reviews[0].ID)
	mustJSON[any](t, request(s, "ops", "POST", path, note, key("resolve-01")), 409)
	_, err = s.db.Exec("UPDATE users SET status='active' WHERE id='alice'")
	checkErr(t, err, nil)
	for i := 0; i < 2; i++ {
		mustJSON[bool](t, request(s, "ops", "POST", path, note, key("resolve-01")), 200)
	}
	mustJSON[any](t, request(s, "ops", "POST", path, note, key("resolve-02")), 409)
	mustJSON[any](t, request(s, "ops", "POST", path, strings.Replace(note, "流水", "金额", 1), key("resolve-01")), 409)
	assertAudit(t, s, "billing.fulfill", 1)
	mustJSON[any](t, webhook(s, alice, s.now()), 200)
	if got := summaryFor(t, s, "alice"); got.ExpiresAt == nil || !got.ExpiresAt.Equal(s.now().AddDate(0, 0, 30)) {
		t.Fatalf("wrong corrected term %+v", got)
	}
	id := bobOrder.Reviews[0].ID
	checkErr(t, s.resolveReview(ctx, "ops", "resolve-03", id, reviewInput{"preserve", "未退款"}), errReview)
	mustJSON[any](t, signedEvent(s, refundFor(bob, "refund-held", s.now())), 200)
	checkErr(t, s.resolveReview(ctx, "ops", "resolve-04", id, reviewInput{"fulfill", "旧页面"}), errReview)
	if v := findOrder(t, s, "bob"); v.Order.Status != "refunded" || v.Adjustment != "not_granted" || v.Reviews[0].Action != "refunded" {
		t.Fatalf("unfulfilled refund: %+v", v)
	}
	stats, err := s.overview(ctx)
	checkErr(t, err, nil)
	if stats.OpenReviews != 0 {
		t.Fatalf("forgot reviews: %+v", stats)
	}
}

func TestRefundPreservesRenewalAndReviewHistory(t *testing.T) {
	s := paymentService(t)
	ctx := t.Context()
	first := paidEvent(create(t, s, "alice", "payment-01"), "original")
	second := paidEvent(create(t, s, "alice", "payment-02"), "renewal")
	for _, p := range []payment{first, second} {
		mustJSON[any](t, webhook(s, p, testNow), 200)
	}
	s.now = func() time.Time { return testNow.AddDate(0, 0, 1) }
	f := refundFor(first, "refunded-original", s.now())
	mustJSON[any](t, signedEvent(s, f), 200)
	o := findOrder(t, s, first.OrderID)
	if o.Adjustment != "review" || len(o.Reviews) != 1 || o.Reviews[0].Reason != "later_changes" || o.Order.Status != "refunded" {
		t.Fatalf("missing refund review: %+v", o)
	}
	stats, err := s.overview(ctx)
	checkErr(t, err, nil)
	if stats.NetFenToday != -1990 || stats.RefundedFenToday != 1990 || stats.OpenReviews != 1 || stats.PaidOrdersToday != 0 {
		t.Fatalf("cross-day refund: %+v", stats)
	}
	caseID := o.Reviews[0].ID
	checkErr(t, s.resolveReview(ctx, "ops", "review-01", caseID, reviewInput{"fulfill", "无效"}), errReview)
	for i := 0; i < 2; i++ {
		checkErr(t, s.resolveReview(ctx, "ops", "review-01", caseID, reviewInput{"preserve", "已有续购"}), nil)
	}
	mustJSON[any](t, signedEvent(s, f), 200)
	if got := summaryFor(t, s, "alice"); got.ExpiresAt == nil || !got.ExpiresAt.Equal(testNow.AddDate(0, 0, 60)) {
		t.Fatalf("removed later time: %+v", got)
	}
	v := findOrder(t, s, first.OrderID).Reviews[0]
	if v.Action != "preserve" || v.ResolvedAt == nil || v.ResolvedBy != "ops" || v.Note != "已有续购" {
		t.Fatalf("missing resolution: %+v", v)
	}
	assertAudit(t, s, "billing.preserve", 1)
}

func TestUpgradeNeverGuessesLegacyEntitlements(t *testing.T) {
	db := openDB(t, ":memory:")
	_, err := db.Exec(`CREATE TABLE users(id TEXT PRIMARY KEY,status TEXT,admin INTEGER);
		INSERT INTO users VALUES ('ops','active',1),('alice','active',0);
		CREATE TABLE audit(actor TEXT,action TEXT,target TEXT,created_at INTEGER);
		CREATE TABLE billing_migrations(version INTEGER PRIMARY KEY, applied_at INTEGER NOT NULL);
		INSERT INTO billing_migrations VALUES (1,0);` + schemaV1)
	checkErr(t, err, nil)
	until := testNow.AddDate(0, 0, 31).Unix()
	_, err = db.Exec(`INSERT INTO billing_grants(admin_id,idempotency_key,user_id,days,reason,created_at,expires_at)
		VALUES('ops','grant-old','alice',1,'旧版补偿',?,?)`, testNow.Unix(), until)
	checkErr(t, err, nil)
	_, err = db.Exec(`INSERT INTO billing_entitlements VALUES ('alice',?)`, until)
	checkErr(t, err, nil)
	_, err = db.Exec(`INSERT INTO billing_orders(order_id,user_id,idempotency_key,plan_id,amount_fen,currency,duration_days,
		created_at,expires_at,transaction_id,paid_at,received_at) VALUES ('old','alice','old-key','plus',1990,'CNY',30,?,?,
		'old-payment',?,?)`, testNow.Unix(), testNow.Add(30*time.Minute).Unix(), testNow.Unix(), testNow.Unix())
	checkErr(t, err, nil)
	cfg := Config{WebhookSecret: testSecret, CheckoutURL: testCheckout}
	for i := 0; i < 2; i++ {
		s, err := New(db, cfg)
		checkErr(t, err, nil)
		s.now = func() time.Time { return testNow }
		g := mustJSON[Page[grantRecord]](t, request(s, "ops", "GET", grantsPath, "", nil), 200)
		if len(g.Items) != 1 || g.Items[0].RevokeState != "legacy" {
			t.Fatal("unsafe legacy grant")
		}
		checkErr(t, s.revokeGrant(t.Context(), "ops", "legacy-cancel", 1, revokeInput{"旧单"}), errChangedTerm)
		n := refundFor(payment{"old", "old-payment", "paid", 1990, "CNY", testNow}, "old-refund", testNow)
		mustJSON[any](t, signedEvent(s, n), 200)
		if got := findOrder(t, s, "old"); len(got.Reviews) != 1 || got.Reviews[0].Reason != "legacy_balance" {
			t.Fatalf("legacy review: %+v", got)
		}
		if expiry := summaryFor(t, s, "alice").ExpiresAt; expiry == nil || expiry.Unix() != until {
			t.Fatal("legacy account lost entitlement")
		}
	}
}

func TestBillingSupportGuardsAndAtomicRollback(t *testing.T) {
	s := paymentService(t)
	ctx := t.Context()
	grant := grantRequest{"bob", 5, "维护"}
	_, err := s.grant(ctx, "ops", "grant-001", grant)
	checkErr(t, err, nil)
	payment := paidEvent(create(t, s, "alice", "buy-alice"), "paid-before-failure")
	mustJSON[any](t, webhook(s, payment, testNow), 200)
	for _, c := range []struct {
		uid, method, path, body string
		want                    int
	}{
		{"alice", "GET", adminOrdersPath, "", 403},
		{"ops", "GET", adminOrdersPath + "?review=bad", "", 400},
		{"ops", "GET", adminOrdersPath + "?q=" + strings.Repeat("x", 129), "", 400},
		{"ops", "GET", grantsPath + "?userId=" + strings.Repeat("x", 129), "", 400},
		{"alice", "POST", grantsPath + "/1/revoke", `{"reason":"x"}`, 403},
		{"alice", "POST", "/v1/admin/billing/reviews/1/resolve", `{"action":"fulfill","reason":"x"}`, 403},
		{"ops", "POST", grantsPath + "/1/revoke", `{"reason":" "}`, 400},
		{"ops", "POST", grantsPath + "/1/revoke", `{"reason":"x","days":1}`, 400},
		{"ops", "POST", grantsPath + "/999/revoke", `{"reason":"x"}`, 404},
		{"ops", "POST", "/v1/admin/billing/reviews/1/resolve", `{"action":"refund","reason":"x"}`, 400},
		{"ops", "POST", "/v1/admin/billing/reviews/1/resolve", `{"action":"preserve","reason":"x"}`, 404},
	} {
		mustJSON[any](t, request(s, c.uid, c.method, c.path, c.body, key("support-001")), c.want)
	}
	_, err = s.db.Exec(`CREATE TRIGGER abort_support BEFORE INSERT ON audit BEGIN SELECT RAISE(FAIL,'test failure'); END`)
	checkErr(t, err, nil)
	f := refundFor(payment, "rollback-test", testNow)
	mustJSON[any](t, signedEvent(s, f), 500)
	mustJSON[any](t, request(s, "ops", "POST", grantsPath+"/1/revoke", `{"reason":"x"}`, key("support-001")), 500)
	if summaryFor(t, s, "alice").Plan.ID != "plus" || summaryFor(t, s, "bob").Plan.ID != "plus" ||
		findOrder(t, s, "alice").Order.Status != "paid" {
		t.Fatal("mutation survived failed audit")
	}
	_, err = s.db.Exec("UPDATE users SET admin=0 WHERE id='ops'")
	checkErr(t, err, nil)
	checkErr(t, s.revokeGrant(ctx, "ops", "support-001", 1, revokeInput{"x"}), errAdminOnly)
	checkErr(t, s.resolveReview(ctx, "ops", "support-001", 1, reviewInput{"fulfill", "x"}), errAdminOnly)
}

func TestBillingNotificationsOnlyForCommittedChanges(t *testing.T) {
	var s *Service
	var notices []string
	s = testService(t, Config{WebhookSecret: testSecret, CheckoutURL: testCheckout, Notify: func(user string) {
		if s.db.Stats().InUse != 0 {
			t.Fatal("billing callback must run after releasing the SQL connection")
		}
		// The same query an SSE subscriber issues must see the committed plan.
		notices = append(notices, user+":"+summaryFor(t, s, user).Plan.ID)
	}})
	ctx := t.Context()
	p := paidEvent(create(t, s, "alice", "notify-pay-a"), "notification-a")
	held := paidEvent(create(t, s, "bob", "notify-pay-b"), "notification-b")
	_ = findOrder(t, s, "alice")
	checkErr(t, s.Reserve(ctx, "alice", "hold", "chat", "mock"), nil)
	checkErr(t, settle(s, ctx, "alice", "hold", 1, 1), nil)
	if len(notices) != 0 {
		t.Fatalf("read, order creation or quota use produced events: %v", notices)
	}
	for i := 0; i < 2; i++ {
		mustJSON[any](t, webhook(s, p, s.now()), 200)
	}
	for i := 0; i < 2; i++ {
		mustJSON[any](t, signedEvent(s, refundFor(p, "notice-refund", s.now())), 200)
	}
	for i := 0; i < 2; i++ {
		_, err := s.grant(ctx, "ops", "notify-grant", grantRequest{"bob", 3, "维护补偿"})
		checkErr(t, err, nil)
	}
	for i := 0; i < 2; i++ {
		checkErr(t, s.revokeGrant(ctx, "ops", "notify-revoke", 1, revokeInput{"账号错误"}), nil)
	}
	held.PaidAt = testNow.Add(30 * time.Minute)
	s.now = func() time.Time { return held.PaidAt }
	for i := 0; i < 2; i++ {
		mustJSON[any](t, webhook(s, held, s.now()), 200)
	}
	caseID := findOrder(t, s, "bob").Reviews[0].ID
	for i := 0; i < 2; i++ {
		checkErr(t, s.resolveReview(ctx, "ops", "notify-fulfill", caseID, reviewInput{"fulfill", "用户确认订阅"}), nil)
	}
	renewal := paidEvent(create(t, s, "bob", "notify-renew"), "notification-renew")
	mustJSON[any](t, webhook(s, renewal, s.now()), 200)
	mustJSON[any](t, signedEvent(s, refundFor(held, "notify-renew-refund", s.now())), 200)
	info := findOrder(t, s, held.OrderID)
	if len(info.Reviews) != 2 || info.Reviews[0].Action != "fulfill" || info.Reviews[1].Category != "refund" {
		t.Fatalf("missing two-stage review trail: %+v", info)
	}
	checkErr(t, s.resolveReview(ctx, "ops", "notify-preserve", info.Reviews[1].ID, reviewInput{"preserve", "保留后续续购"}), nil)
	_, err := s.db.Exec(`CREATE TRIGGER abort_grant BEFORE INSERT ON audit BEGIN SELECT RAISE(FAIL,'test error'); END`)
	checkErr(t, err, nil)
	if _, err = s.grant(ctx, "ops", "notify-failed", grantRequest{"alice", 1, "测试失败"}); err == nil {
		t.Fatal("expected audit failure")
	}
	expected := []string{"alice:plus", "alice:free", "bob:plus", "bob:free", "bob:free", "bob:plus", "bob:plus", "bob:plus"}
	if !slices.Equal(notices, expected) {
		t.Fatalf("got notifications %v, want %v", notices, expected)
	}
}
