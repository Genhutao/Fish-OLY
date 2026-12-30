package commerce

import (
	"context"
	"database/sql"
	"errors"
	"time"
)

// Payment and refund notifications share the same authenticated adapter and
// HTTP endpoint. Neither an admin button nor an end-user call can issue money.
type notification struct {
	payment
	RefundID   string     `json:"refundId,omitempty"`
	RefundedAt *time.Time `json:"refundedAt,omitempty"`
}

func (s *Service) applyNotification(ctx context.Context, n notification) error {
	if n.Status == "paid" && n.RefundID == "" && n.RefundedAt == nil {
		return s.acceptPayment(ctx, n.payment)
	}
	if n.Status != "refunded" || !valid(n.RefundID, 128) || n.RefundedAt == nil ||
		!valid(n.OrderID, 128) || !valid(n.TransactionID, 128) || n.PaidAt.IsZero() ||
		n.AmountFen <= 0 || n.Currency != "CNY" ||
		n.RefundedAt.Before(n.PaidAt) || n.RefundedAt.Unix() > s.now().Unix()+300 {
		return ErrInvalid
	}
	return s.billingChange(ctx, func(tx *sql.Tx, changed func(string)) error {
		now := s.now().Unix()
		var user, currency string
		var transaction sql.NullString
		var paid sql.NullInt64
		var amount int
		err := tx.QueryRowContext(ctx, `SELECT user_id,transaction_id,paid_at,amount_fen,currency
			FROM billing_orders WHERE order_id=?`, n.OrderID).Scan(&user, &transaction, &paid, &amount, &currency)
		if errors.Is(err, sql.ErrNoRows) {
			return ErrNotFound
		}
		if err != nil {
			return err
		}
		if !transaction.Valid {
			// Require the original signed payment result before accepting a
			// refund. The adapter can redeliver these events in order.
			return errAwaitingPayment
		}
		if n.TransactionID != transaction.String || paid.Int64 != n.PaidAt.Unix() || n.AmountFen != amount || n.Currency != currency {
			return ErrConflict
		}
		var orderID, refundID string
		var at int64
		err = tx.QueryRowContext(ctx, `SELECT order_id,refund_id,refunded_at FROM billing_refunds
			WHERE order_id=? OR refund_id=?`, n.OrderID, n.RefundID).Scan(&orderID, &refundID, &at)
		if err == nil {
			if orderID != n.OrderID || refundID != n.RefundID || at != n.RefundedAt.Unix() {
				return ErrConflict
			}
			return nil
		}
		if !errors.Is(err, sql.ErrNoRows) {
			return err
		}
		// A held payment was never delivered. Close its review without
		// changing any unrelated subscription.
		result, err := tx.ExecContext(ctx, `UPDATE billing_reviews SET action='refunded',resolved_by=?,
			resolved_at=?,note='渠道确认全额退款，未发放此订单权益'
			WHERE order_id=? AND category='payment' AND action IS NULL`, adapterActor, now, n.OrderID)
		if err != nil {
			return err
		}
		closed, err := result.RowsAffected()
		if err != nil {
			return err
		}
		adjustment := "not_granted"
		if closed == 0 {
			adjustment, _, err = removeUnused(ctx, tx, user, "order", n.OrderID, now)
			if err != nil {
				return err
			}
			if adjustment == "legacy_balance" || adjustment == "later_changes" {
				if err = openReview(ctx, tx, n.OrderID, "refund", adjustment, now); err != nil {
					return err
				}
				adjustment = "review"
			}
		}
		if _, err = tx.ExecContext(ctx, `INSERT INTO billing_refunds
			(order_id,refund_id,amount_fen,refunded_at,received_at,adjustment) VALUES(?,?,?,?,?,?)`,
			n.OrderID, n.RefundID, amount, n.RefundedAt.Unix(), now, adjustment); err != nil {
			return err
		}
		changed(user)
		return audit(ctx, tx, adapterActor, "billing.refund", n.OrderID, now)
	})
}

func openReview(ctx context.Context, tx *sql.Tx, order, category, reason string, now int64) error {
	_, err := tx.ExecContext(ctx, `INSERT INTO billing_reviews(order_id,category,reason,created_at) VALUES(?,?,?,?)`,
		order, category, reason, now)
	return err
}

type reviewInput struct {
	Action string `json:"action"`
	Reason string `json:"reason"`
}

// Only the paid-but-held case may create an entitlement. A reviewed refund
// may be acknowledged without disturbing subsequent paid time. The review
// ID is immutable so a stale page cannot act on a later case for this order.
func (s *Service) resolveReview(ctx context.Context, admin, key string, id int64, request reviewInput) error {
	if !validKey(key) || id < 1 || !valid(request.Reason, 512) || (request.Action != "fulfill" && request.Action != "preserve") {
		return ErrInvalid
	}
	return s.billingChange(ctx, func(tx *sql.Tx, changed func(string)) error {
		if err := requireAdmin(ctx, tx, admin); err != nil {
			return err
		}
		var oldID int64
		var previous reviewInput
		err := tx.QueryRowContext(ctx, `SELECT id,action,note FROM billing_reviews WHERE resolved_by=? AND idempotency_key=?`,
			admin, key).Scan(&oldID, &previous.Action, &previous.Reason)
		if err == nil {
			if oldID != id || previous != request {
				return ErrConflict
			}
			return nil
		}
		if !errors.Is(err, sql.ErrNoRows) {
			return err
		}
		var order, user, category string
		var resolved, refunded bool
		var days int
		err = tx.QueryRowContext(ctx, `SELECT v.order_id,o.user_id,v.category,v.action IS NOT NULL,
			EXISTS(SELECT 1 FROM billing_refunds f WHERE f.order_id=o.order_id),o.duration_days
			FROM billing_reviews v JOIN billing_orders o ON o.order_id=v.order_id
			WHERE v.id=? AND o.paid_at IS NOT NULL`, id).Scan(&order, &user, &category, &resolved, &refunded, &days)
		if errors.Is(err, sql.ErrNoRows) {
			return ErrNotFound
		}
		if err != nil {
			return err
		}
		if resolved {
			return errReview
		}
		now := s.now().Unix()
		switch request.Action {
		case "fulfill":
			if category != "payment" || refunded {
				return errReview
			}
			active, err := activeAccount(ctx, tx, user)
			if err != nil {
				return err
			}
			if !active {
				return errInactive
			}
			if err = addOrderTerm(ctx, tx, user, order, days, now); err != nil {
				return err
			}
			changed(user)
		case "preserve":
			if category != "refund" || !refunded {
				return errReview
			}
		}
		result, err := tx.ExecContext(ctx, `UPDATE billing_reviews SET action=?,note=?,resolved_by=?,resolved_at=?,idempotency_key=?
			WHERE id=? AND action IS NULL`, request.Action, request.Reason, admin, now, key, id)
		if err != nil {
			return err
		}
		if count, err := result.RowsAffected(); err != nil {
			return err
		} else if count != 1 {
			return errReview
		}
		return audit(ctx, tx, admin, "billing."+request.Action, order, now)
	})
}
