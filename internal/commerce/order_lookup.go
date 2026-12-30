package commerce

import (
	"context"
	"database/sql"
	"strings"
	"time"
)

// Administrative queries deliberately omit checkout links, browser keys,
// user profile details, and message text. One order can have a payment
// exception and, later, a separate exception when a refund arrives.
type adminOrder struct {
	Order            Order          `json:"order"`
	UserID           string         `json:"userId"`
	AccountStatus    string         `json:"accountStatus"`
	DurationDays     int            `json:"durationDays"`
	TransactionID    string         `json:"transactionId,omitempty"`
	ReceivedAt       *time.Time     `json:"receivedAt,omitempty"`
	RefundID         string         `json:"refundId,omitempty"`
	RefundReceivedAt *time.Time     `json:"refundReceivedAt,omitempty"`
	Adjustment       string         `json:"adjustment,omitempty"`
	TermExpiresAt    *time.Time     `json:"termExpiresAt,omitempty"`
	CurrentExpiry    *time.Time     `json:"currentExpiry,omitempty"`
	Reviews          []reviewRecord `json:"reviews"`
}

type reviewRecord struct {
	ID         int64      `json:"id"`
	Category   string     `json:"category"`
	Reason     string     `json:"reason"`
	CreatedAt  time.Time  `json:"createdAt"`
	Action     string     `json:"action,omitempty"`
	Note       string     `json:"note,omitempty"`
	ResolvedAt *time.Time `json:"resolvedAt,omitempty"`
	ResolvedBy string     `json:"resolvedBy,omitempty"`
}

func (s *Service) adminOrders(ctx context.Context, q string, reviewOnly bool, cursor int64, limit int) (Page[adminOrder], error) {
	page := Page[adminOrder]{Items: make([]adminOrder, 0, limit)}
	if q != "" && !valid(q, 128) {
		return page, ErrInvalid
	}
	query := `SELECT o.id,o.order_id,o.plan_id,o.amount_fen,o.currency,o.created_at,o.expires_at,o.paid_at,
		o.duration_days,o.user_id,coalesce(u.status,'deleted'),coalesce(o.transaction_id,''),o.received_at,
		coalesce(f.refund_id,''),f.refunded_at,f.received_at,coalesce(f.adjustment,''),t.expires_at,e.expires_at,
		EXISTS(SELECT 1 FROM billing_reviews v WHERE v.order_id=o.order_id AND v.action IS NULL)
		FROM billing_orders o LEFT JOIN users u ON u.id=o.user_id
		LEFT JOIN billing_refunds f ON f.order_id=o.order_id
		LEFT JOIN billing_terms t ON t.source='order' AND t.reference=o.order_id
		LEFT JOIN billing_entitlements e ON e.user_id=o.user_id WHERE o.id<?`
	args := []any{cursor}
	if q != "" {
		query += ` AND (o.order_id=? OR o.user_id=? OR o.transaction_id=?
			OR o.order_id=(SELECT order_id FROM billing_refunds WHERE refund_id=?))`
		args = append(args, q, q, q, q)
	}
	if reviewOnly {
		query += ` AND o.order_id IN (SELECT order_id FROM billing_reviews WHERE action IS NULL)`
	}
	err := s.transaction(ctx, func(tx *sql.Tx) error {
		now := s.now()
		rows, err := tx.QueryContext(ctx, query+" ORDER BY o.id DESC LIMIT ?", append(args, limit+1)...)
		if err != nil {
			return err
		}
		defer rows.Close()
		var last int64
		ids := make([]any, 0, limit)
		indices := make(map[string]int, limit)
		for rows.Next() {
			if len(page.Items) == limit {
				page.NextCursor = last
				break
			}
			entry := adminOrder{Reviews: []reviewRecord{}}
			o := &entry.Order
			var start, end int64
			var paid, received, refunded, refundReceived, term, current sql.NullInt64
			var reviewing bool
			err = rows.Scan(&last, &o.ID, &o.PlanID, &o.AmountFen, &o.Currency, &start, &end, &paid, &entry.DurationDays,
				&entry.UserID, &entry.AccountStatus, &entry.TransactionID, &received, &entry.RefundID, &refunded,
				&refundReceived, &entry.Adjustment, &term, &current, &reviewing)
			if err != nil {
				return err
			}
			o.setStatus(start, end, paid, refunded, reviewing, now)
			entry.ReceivedAt, entry.RefundReceivedAt = optionalTime(received), optionalTime(refundReceived)
			entry.TermExpiresAt = optionalTime(term)
			if current.Int64 > now.Unix() {
				entry.CurrentExpiry = optionalTime(current)
			}
			ids = append(ids, o.ID)
			indices[o.ID] = len(page.Items)
			page.Items = append(page.Items, entry)
		}
		if err = rows.Close(); err != nil {
			return err
		}
		if err = rows.Err(); err != nil || len(ids) == 0 {
			return err
		}
		// Fetch the page's history with one bounded query in the same snapshot.
		params := strings.TrimSuffix(strings.Repeat("?,", len(ids)), ",")
		reviews, err := tx.QueryContext(ctx, `SELECT order_id,id,category,reason,created_at,coalesce(action,''),
			coalesce(note,''),resolved_at,coalesce(resolved_by,'')
			FROM billing_reviews WHERE order_id IN (`+params+`) ORDER BY id`, ids...)
		if err != nil {
			return err
		}
		defer reviews.Close()
		for reviews.Next() {
			var v reviewRecord
			var id string
			var created int64
			var resolved sql.NullInt64
			if err = reviews.Scan(&id, &v.ID, &v.Category, &v.Reason, &created, &v.Action, &v.Note, &resolved, &v.ResolvedBy); err != nil {
				return err
			}
			v.CreatedAt, v.ResolvedAt = timestamp(created), optionalTime(resolved)
			entry := &page.Items[indices[id]]
			entry.Reviews = append(entry.Reviews, v)
		}
		return reviews.Err()
	})
	return page, err
}
