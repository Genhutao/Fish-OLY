package commerce

import (
	"context"
	"crypto/hmac"
	"crypto/sha256"
	"database/sql"
	"encoding/hex"
	"errors"
	"net/url"
	"strconv"
	"time"

	"github.com/google/uuid"
)

type Order struct {
	ID          string     `json:"id"`
	PlanID      string     `json:"planId"`
	AmountFen   int        `json:"amountFen"`
	Currency    string     `json:"currency"`
	Status      string     `json:"status"`
	CreatedAt   time.Time  `json:"createdAt"`
	ExpiresAt   time.Time  `json:"expiresAt"`
	PaidAt      *time.Time `json:"paidAt"`
	RefundedAt  *time.Time `json:"refundedAt,omitempty"`
	CheckoutURL string     `json:"checkoutUrl,omitempty"`
}

type payment struct {
	OrderID       string    `json:"orderId"`
	TransactionID string    `json:"transactionId"`
	Status        string    `json:"status"`
	AmountFen     int       `json:"amountFen"`
	Currency      string    `json:"currency"`
	PaidAt        time.Time `json:"paidAt"`
}

const orderFields = `SELECT id,order_id,plan_id,amount_fen,currency,created_at,expires_at,paid_at,
    (SELECT refunded_at FROM billing_refunds f WHERE f.order_id=billing_orders.order_id),
    EXISTS(SELECT 1 FROM billing_reviews v WHERE v.order_id=billing_orders.order_id AND v.action IS NULL)
    FROM billing_orders `

// Checkout and webhook signatures have separate domains. No secret, account
// identity or balance is put in the external payment adapter's URL.
func (s *Service) mac(data string) []byte {
	h := hmac.New(sha256.New, s.secret)
	h.Write([]byte(data))
	return h.Sum(nil)
}

func (s *Service) checkoutURL(o Order) string {
	u := *s.checkout
	q := url.Values{
		"order_id":   {o.ID},
		"amount_fen": {strconv.Itoa(o.AmountFen)},
		"currency":   {o.Currency},
		"expires_at": {strconv.FormatInt(o.ExpiresAt.Unix(), 10)},
	}
	q.Set("signature", hex.EncodeToString(s.mac("checkout\n"+q.Encode())))
	u.RawQuery = q.Encode()
	return u.String()
}

func (s *Service) verifyWebhook(ts, signature string, body []byte) error {
	if s.checkout == nil {
		return errUnavailable
	}
	sec, err := strconv.ParseInt(ts, 10, 64)
	now := s.now().Unix()
	if err != nil || sec < now-300 || sec > now+300 || len(signature) != sha256.Size*2 {
		return errForbidden
	}
	sig, err := hex.DecodeString(signature)
	if err != nil || !hmac.Equal(sig, s.mac("webhook\n"+ts+"\n"+string(body))) {
		return errForbidden
	}
	return nil
}

type scanner interface{ Scan(...any) error }

func (s *Service) scanOrder(row scanner, now time.Time) (Order, int64, error) {
	var o Order
	var id, start, end int64
	var paid, refunded sql.NullInt64
	var reviewing bool
	err := row.Scan(&id, &o.ID, &o.PlanID, &o.AmountFen, &o.Currency, &start, &end, &paid, &refunded, &reviewing)
	if errors.Is(err, sql.ErrNoRows) {
		return o, 0, ErrNotFound
	}
	if err != nil {
		return o, 0, err
	}
	o.setStatus(start, end, paid, refunded, reviewing, now)
	if o.Status == "pending" && s.checkout != nil {
		o.CheckoutURL = s.checkoutURL(o)
	}
	return o, id, nil
}

func (o *Order) setStatus(start, end int64, paid, refunded sql.NullInt64, reviewing bool, now time.Time) {
	o.CreatedAt, o.ExpiresAt = timestamp(start), timestamp(end)
	o.PaidAt, o.RefundedAt = optionalTime(paid), optionalTime(refunded)
	switch {
	case refunded.Valid:
		o.Status = "refunded"
	case reviewing:
		o.Status = "review"
	case paid.Valid:
		o.Status = "paid"
	case now.Unix() >= end:
		o.Status = "expired"
	default:
		o.Status = "pending"
	}
}

func (s *Service) createOrder(ctx context.Context, userID, key, planID string) (Order, error) {
	if s.checkout == nil {
		return Order{}, errUnavailable
	}
	if planID != s.plus.ID || !validKey(key) {
		return Order{}, ErrInvalid
	}
	var o Order
	err := s.transaction(ctx, func(tx *sql.Tx) error {
		now := s.now()
		ok, err := activeAccount(ctx, tx, userID)
		if err != nil {
			return err
		}
		if !ok {
			return errInactive
		}
		// Bound abandoned checkouts per account. A retry can always retrieve
		// its original order, including after expiry or a catalog price change.
		_, err = tx.ExecContext(ctx, `INSERT INTO billing_orders
            (order_id,user_id,idempotency_key,plan_id,amount_fen,currency,duration_days,created_at,expires_at)
            SELECT ?,?,?,?,?,'CNY',?,?,?
            WHERE (SELECT COUNT(*) FROM billing_orders WHERE user_id=? AND created_at>=?) < 20
            ON CONFLICT(user_id,idempotency_key) DO NOTHING`,
			uuid.NewString(), userID, key, s.plus.ID, s.plus.AmountFen, s.plus.DurationDays, now.Unix(), now.Add(30*time.Minute).Unix(),
			userID, now.Add(-24*time.Hour).Unix())
		if err != nil {
			return err
		}
		o, _, err = s.scanOrder(tx.QueryRowContext(ctx, orderFields+`WHERE user_id=? AND idempotency_key=?`, userID, key), now)
		if errors.Is(err, ErrNotFound) {
			return errOrderLimit
		}
		if err == nil && o.PlanID != planID {
			return ErrConflict
		}
		return err
	})
	return o, err
}

func (s *Service) order(ctx context.Context, userID, id string) (Order, error) {
	o, _, err := s.scanOrder(s.db.QueryRowContext(ctx, orderFields+`WHERE user_id=? AND order_id=?`, userID, id), s.now())
	return o, err
}

func (s *Service) orders(ctx context.Context, userID string, cursor int64, limit int) (Page[Order], error) {
	p := Page[Order]{Items: make([]Order, 0, limit)}
	rows, err := s.db.QueryContext(ctx, orderFields+`WHERE user_id=? AND id<? ORDER BY id DESC LIMIT ?`, userID, cursor, limit+1)
	if err != nil {
		return p, err
	}
	defer rows.Close()
	now := s.now()
	var lastID int64
	for rows.Next() {
		if len(p.Items) == limit {
			p.NextCursor = lastID
			break
		}
		o, id, err := s.scanOrder(rows, now)
		if err != nil {
			return p, err
		}
		lastID = id
		p.Items = append(p.Items, o)
	}
	return p, rows.Err()
}

// acceptPayment is only called after authentication of the exact HTTP body.
// A delayed notification is valid if payment happened within the order window.
// A confirmed late charge or inactive owner requires review before fulfillment.
func (s *Service) acceptPayment(ctx context.Context, p payment) error {
	if !valid(p.OrderID, 128) || !valid(p.TransactionID, 128) ||
		p.Status != "paid" || p.AmountFen <= 0 || p.Currency != "CNY" || p.PaidAt.IsZero() ||
		p.PaidAt.Unix() > s.now().Unix()+300 {
		return ErrInvalid
	}
	return s.billingChange(ctx, func(tx *sql.Tx, markChanged func(string)) error {
		now := s.now().Unix()
		result, err := tx.ExecContext(ctx, `UPDATE billing_orders SET transaction_id=?,paid_at=?,received_at=?
            WHERE order_id=? AND transaction_id IS NULL AND currency=? AND amount_fen=? AND created_at<=?
            AND NOT EXISTS (SELECT 1 FROM billing_orders WHERE transaction_id=?)`,
			p.TransactionID, p.PaidAt.Unix(), now, p.OrderID, p.Currency, p.AmountFen, p.PaidAt.Unix(), p.TransactionID)
		if err != nil {
			return err
		}
		changed, err := result.RowsAffected()
		if err != nil {
			return err
		}
		var userID, currency string
		var txID sql.NullString
		var paidAt sql.NullInt64
		var days, amount int
		var expires int64
		err = tx.QueryRowContext(ctx, `SELECT user_id,duration_days,amount_fen,currency,transaction_id,paid_at,expires_at
            FROM billing_orders WHERE order_id=?`, p.OrderID).Scan(&userID, &days, &amount, &currency, &txID, &paidAt, &expires)
		if errors.Is(err, sql.ErrNoRows) {
			return ErrNotFound
		}
		if err != nil {
			return err
		}
		if changed == 0 {
			if !txID.Valid || txID.String != p.TransactionID || amount != p.AmountFen || currency != p.Currency ||
				!paidAt.Valid || paidAt.Int64 != p.PaidAt.Unix() {
				return ErrConflict
			}
			return nil
		}
		markChanged(userID)
		active, err := activeAccount(ctx, tx, userID)
		if err != nil {
			return err
		}
		if !active || p.PaidAt.Unix() >= expires {
			reason := "inactive_account"
			if p.PaidAt.Unix() >= expires {
				reason = "outside_window"
			}
			if err = openReview(ctx, tx, p.OrderID, "payment", reason, now); err != nil {
				return err
			}
			return audit(ctx, tx, adapterActor, "billing.hold", p.OrderID, now)
		}
		return addOrderTerm(ctx, tx, userID, p.OrderID, days, now)
	})
}

func extend(ctx context.Context, tx *sql.Tx, userID string, days int, now int64) (time.Time, error) {
	var until int64
	length := int64(days) * 86400
	err := tx.QueryRowContext(ctx, `INSERT INTO billing_entitlements(user_id,expires_at) VALUES (?,?)
        ON CONFLICT(user_id) DO UPDATE SET expires_at=MAX(expires_at,?)+?
        RETURNING expires_at`, userID, now+length, now, length).Scan(&until)
	if err != nil {
		return time.Time{}, err
	}
	// The result must fit the RFC 3339 representation sent to the client.
	if timestamp(until).Year() > 9999 {
		return time.Time{}, ErrConflict
	}
	return timestamp(until), nil
}
