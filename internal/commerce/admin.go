package commerce

import (
	"context"
	"database/sql"
	"errors"
	"strconv"
	"time"
)

type grantRequest struct {
	UserID string `json:"userId"`
	Days   int    `json:"days"`
	Reason string `json:"reason"`
}

type grantReceipt struct {
	UserID    string    `json:"userId"`
	ExpiresAt time.Time `json:"expiresAt"`
}

type grantRecord struct {
	ID      int64  `json:"id"`
	AdminID string `json:"adminId"`
	grantRequest
	CreatedAt      time.Time  `json:"createdAt"`
	ExpiresAt      time.Time  `json:"expiresAt"`
	RevokeState    string     `json:"revokeState"`
	RevokedAt      *time.Time `json:"revokedAt,omitempty"`
	RevokedBy      string     `json:"revokedBy,omitempty"`
	RevokeReason   string     `json:"revokeReason,omitempty"`
	AdjustedExpiry *time.Time `json:"adjustedExpiry,omitempty"`
}

func (s *Service) grants(ctx context.Context, userID string, cursor int64, limit int) (Page[grantRecord], error) {
	p := Page[grantRecord]{Items: make([]grantRecord, 0, limit)}
	query := `SELECT g.id,g.admin_id,g.user_id,g.days,g.reason,g.created_at,g.expires_at,
        CASE WHEN r.grant_id IS NOT NULL THEN 'revoked'
             WHEN g.expires_at<=? THEN 'expired'
             WHEN t.id IS NULL THEN 'legacy'
             WHEN t.id=(SELECT id FROM billing_terms WHERE user_id=g.user_id ORDER BY id DESC LIMIT 1)
                AND e.expires_at=g.expires_at AND t.expires_at=e.expires_at THEN 'available'
             ELSE 'changed' END, r.created_at,coalesce(r.admin_id,''),coalesce(r.reason,''),r.expires_at
        FROM billing_grants g
        LEFT JOIN billing_terms t ON t.source='grant' AND t.reference=CAST(g.id AS TEXT) AND t.user_id=g.user_id
        LEFT JOIN billing_entitlements e ON e.user_id=g.user_id
        LEFT JOIN billing_revocations r ON r.grant_id=g.id
        WHERE g.id<?`
	args := []any{s.now().Unix(), cursor}
	if userID != "" {
		if !valid(userID, 128) {
			return p, ErrInvalid
		}
		query += " AND g.user_id=?"
		args = append(args, userID)
	}
	rows, err := s.db.QueryContext(ctx, query+" ORDER BY g.id DESC LIMIT ?", append(args, limit+1)...)
	if err != nil {
		return p, err
	}
	defer rows.Close()
	for rows.Next() {
		if len(p.Items) == limit {
			p.NextCursor = p.Items[limit-1].ID
			break
		}
		var record grantRecord
		var created, expires int64
		var revoked, adjusted sql.NullInt64
		if err := rows.Scan(&record.ID, &record.AdminID, &record.UserID, &record.Days, &record.Reason, &created, &expires,
			&record.RevokeState, &revoked, &record.RevokedBy, &record.RevokeReason, &adjusted); err != nil {
			return p, err
		}
		record.CreatedAt, record.ExpiresAt = timestamp(created), timestamp(expires)
		record.RevokedAt, record.AdjustedExpiry = optionalTime(revoked), optionalTime(adjusted)
		p.Items = append(p.Items, record)
	}
	return p, rows.Err()
}

type Overview struct {
	ActivePlus          int   `json:"activePlus"`
	RequestsToday       int   `json:"requestsToday"`
	TokensInToday       int64 `json:"tokensInToday"`
	TokensOutToday      int64 `json:"tokensOutToday"`
	PaidOrdersToday     int   `json:"paidOrdersToday"`
	RevenueFenToday     int64 `json:"revenueFenToday"`
	RefundedOrdersToday int   `json:"refundedOrdersToday"`
	RefundedFenToday    int64 `json:"refundedFenToday"`
	NetFenToday         int64 `json:"netFenToday"`
	OpenReviews         int   `json:"openReviews"`
}

func (s *Service) overview(ctx context.Context) (Overview, error) {
	var out Overview
	err := s.transaction(ctx, func(tx *sql.Tx) error {
		now := s.now()
		start := dayStart(now).Unix()
		end := start + 86400
		if err := tx.QueryRowContext(ctx, `SELECT COUNT(*) FROM billing_entitlements b
            JOIN users u ON u.id=b.user_id WHERE b.expires_at>? AND u.status='active'`,
			now.Unix()).Scan(&out.ActivePlus); err != nil {
			return err
		}
		if err := tx.QueryRowContext(ctx, `SELECT COUNT(*),COALESCE(SUM(tokens_in),0),COALESCE(SUM(tokens_out),0)
            FROM billing_usage WHERE started_at>=? AND started_at<? AND settled_at IS NOT NULL`, start, end).
			Scan(&out.RequestsToday, &out.TokensInToday, &out.TokensOutToday); err != nil {
			return err
		}
		if err := tx.QueryRowContext(ctx, `SELECT COUNT(*),COALESCE(SUM(amount_fen),0) FROM billing_orders
            WHERE paid_at>=? AND paid_at<?`, start, end).Scan(&out.PaidOrdersToday, &out.RevenueFenToday); err != nil {
			return err
		}
		if err := tx.QueryRowContext(ctx, `SELECT COUNT(*),COALESCE(SUM(amount_fen),0) FROM billing_refunds
            WHERE refunded_at>=? AND refunded_at<?`, start, end).Scan(&out.RefundedOrdersToday, &out.RefundedFenToday); err != nil {
			return err
		}
		out.NetFenToday = out.RevenueFenToday - out.RefundedFenToday
		return tx.QueryRowContext(ctx, "SELECT COUNT(*) FROM billing_reviews WHERE action IS NULL").Scan(&out.OpenReviews)
	})
	return out, err
}

func (s *Service) grant(ctx context.Context, adminID, key string, g grantRequest) (grantReceipt, error) {
	if !validKey(key) || !valid(g.UserID, 128) || !valid(g.Reason, 512) || g.Days < 1 || g.Days > 366 {
		return grantReceipt{}, ErrInvalid
	}
	var out grantReceipt
	err := s.billingChange(ctx, func(tx *sql.Tx, changed func(string)) error {
		now := s.now().Unix()
		if err := requireAdmin(ctx, tx, adminID); err != nil {
			return err
		}

		var original grantRequest
		var expiry int64
		var revoked bool
		err := tx.QueryRowContext(ctx, `SELECT user_id,days,reason,expires_at,
            EXISTS(SELECT 1 FROM billing_revocations WHERE grant_id=billing_grants.id) FROM billing_grants
            WHERE admin_id=? AND idempotency_key=?`, adminID, key).
			Scan(&original.UserID, &original.Days, &original.Reason, &expiry, &revoked)
		if err == nil {
			if g != original {
				return ErrConflict
			}
			if revoked {
				return errRevoked
			}
			out = grantReceipt{g.UserID, timestamp(expiry)}
			return nil
		}
		if !errors.Is(err, sql.ErrNoRows) {
			return err
		}
		ok, err := activeAccount(ctx, tx, g.UserID)
		if err != nil {
			return err
		}
		if !ok {
			return ErrNotFound
		}
		expiresAt, err := extend(ctx, tx, g.UserID, g.Days, now)
		if err != nil {
			return err
		}
		var grantID int64
		err = tx.QueryRowContext(ctx, `INSERT INTO billing_grants
            (admin_id,idempotency_key,user_id,days,reason,created_at,expires_at) VALUES (?,?,?,?,?,?,?) RETURNING id`,
			adminID, key, g.UserID, g.Days, g.Reason, now, expiresAt.Unix()).Scan(&grantID)
		if err != nil {
			return err
		}
		if err = recordTerm(ctx, tx, g.UserID, "grant", strconv.FormatInt(grantID, 10), expiresAt.Unix()-int64(g.Days)*86400, expiresAt.Unix(), now); err != nil {
			return err
		}
		changed(g.UserID)
		if err = audit(ctx, tx, adminID, "billing.grant", g.UserID, now); err != nil {
			return err
		}
		out = grantReceipt{g.UserID, expiresAt}
		return nil
	})
	return out, err
}
