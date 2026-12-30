package commerce

import (
	"context"
	"database/sql"
	"errors"
	"strconv"
	"time"
)

var (
	errChangedTerm     = errors.New("grant is not the latest attributable term")
	errRevoked         = errors.New("grant already revoked")
	errInactive        = errors.New("account is not active")
	errReview          = errors.New("review is no longer actionable")
	errAwaitingPayment = errors.New("refund received before matching payment")
)

const adapterActor = "payment-adapter"

func requireAdmin(ctx context.Context, tx *sql.Tx, id string) error {
	var ok bool
	if err := tx.QueryRowContext(ctx, `SELECT EXISTS(SELECT 1 FROM users
		WHERE id=? AND status='active' AND admin=1)`, id).Scan(&ok); err != nil {
		return err
	}
	if !ok {
		return errAdminOnly
	}
	return nil
}

func activeAccount(ctx context.Context, tx *sql.Tx, id string) (bool, error) {
	var ok bool
	err := tx.QueryRowContext(ctx, `SELECT EXISTS(SELECT 1 FROM users WHERE id=? AND status='active')`, id).Scan(&ok)
	return ok, err
}

func audit(ctx context.Context, tx *sql.Tx, actor, action, target string, at int64) error {
	_, err := tx.ExecContext(ctx, `INSERT INTO audit(actor,action,target,created_at) VALUES (?,?,?,?)`, actor, action, target, at)
	return err
}

func recordTerm(ctx context.Context, tx *sql.Tx, user, source, ref string, from, until, at int64) error {
	_, err := tx.ExecContext(ctx, `INSERT INTO billing_terms
		(user_id,source,reference,starts_at,expires_at,created_at) VALUES (?,?,?,?,?,?)`, user, source, ref, from, until, at)
	return err
}

func addOrderTerm(ctx context.Context, tx *sql.Tx, user, id string, days int, now int64) error {
	expiry, err := extend(ctx, tx, user, days, now)
	if err != nil {
		return err
	}
	return recordTerm(ctx, tx, user, "order", id, expiry.Unix()-int64(days)*86400, expiry.Unix(), now)
}

// A matching expiry alone is insufficient. A later change may have restored
// that exact timestamp. Only undo the current, provable tail of the ledger.
// Existing paid time before this term and already elapsed time are protected.
func removeUnused(ctx context.Context, tx *sql.Tx, user, source, ref string, now int64) (string, int64, error) {
	var start, end, current, id, latest int64
	err := tx.QueryRowContext(ctx, `SELECT t.starts_at,t.expires_at,e.expires_at,t.id,
		(SELECT id FROM billing_terms WHERE user_id=t.user_id ORDER BY id DESC LIMIT 1)
		FROM billing_terms t JOIN billing_entitlements e ON e.user_id=t.user_id
		WHERE t.user_id=? AND t.source=? AND t.reference=?`, user, source, ref).
		Scan(&start, &end, &current, &id, &latest)
	if errors.Is(err, sql.ErrNoRows) {
		return "legacy_balance", 0, nil
	}
	if err != nil {
		return "", 0, err
	}
	if end <= now {
		return "expired", current, nil
	}
	if latest != id || current != end || start >= end {
		return "later_changes", current, nil
	}
	until := max(now, start)
	result, err := tx.ExecContext(ctx, `UPDATE billing_entitlements SET expires_at=? WHERE user_id=? AND expires_at=?`,
		until, user, end)
	if err != nil {
		return "", 0, err
	}
	if changed, err := result.RowsAffected(); err != nil || changed != 1 {
		return "later_changes", current, err
	}
	action := "refund"
	if source == "grant" {
		action = "revoke"
	}
	return "removed", until, recordTerm(ctx, tx, user, action, ref, end, until, now)
}

type revokeInput struct {
	Reason string `json:"reason"`
}

func (s *Service) revokeGrant(ctx context.Context, admin, key string, grantID int64, request revokeInput) error {
	if !validKey(key) || grantID < 1 || !valid(request.Reason, 512) {
		return ErrInvalid
	}
	return s.billingChange(ctx, func(tx *sql.Tx, changed func(string)) error {
		if err := requireAdmin(ctx, tx, admin); err != nil {
			return err
		}
		var originalID int64
		var note string
		err := tx.QueryRowContext(ctx, `SELECT grant_id,reason FROM billing_revocations
			WHERE admin_id=? AND idempotency_key=?`, admin, key).Scan(&originalID, &note)
		if err == nil {
			if originalID != grantID || note != request.Reason {
				return ErrConflict
			}
			return nil
		}
		if !errors.Is(err, sql.ErrNoRows) {
			return err
		}
		var user string
		var revoked bool
		err = tx.QueryRowContext(ctx, `SELECT user_id,EXISTS(SELECT 1 FROM billing_revocations WHERE grant_id=g.id)
			FROM billing_grants g WHERE g.id=?`, grantID).Scan(&user, &revoked)
		if errors.Is(err, sql.ErrNoRows) {
			return ErrNotFound
		}
		if err != nil {
			return err
		}
		if revoked {
			return errRevoked
		}
		now := s.now().Unix()
		ref := strconv.FormatInt(grantID, 10)
		state, expiry, err := removeUnused(ctx, tx, user, "grant", ref, now)
		if err != nil {
			return err
		}
		if state != "removed" {
			return errChangedTerm
		}
		_, err = tx.ExecContext(ctx, `INSERT INTO billing_revocations
			(grant_id,admin_id,idempotency_key,reason,created_at,expires_at) VALUES (?,?,?,?,?,?)`,
			grantID, admin, key, request.Reason, now, expiry)
		if err != nil {
			return err
		}
		changed(user)
		return audit(ctx, tx, admin, "billing.revoke", "grant/"+ref, now)
	})
}

func optionalTime(v sql.NullInt64) *time.Time {
	if !v.Valid {
		return nil
	}
	t := timestamp(v.Int64)
	return &t
}
