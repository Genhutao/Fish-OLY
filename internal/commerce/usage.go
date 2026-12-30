package commerce

import (
	"context"
	"database/sql"
	"errors"
	"time"
)

type Summary struct {
	Plan            Plan       `json:"plan"`
	Plans           []Plan     `json:"plans"`
	ExpiresAt       *time.Time `json:"expiresAt"`
	Used            int        `json:"used"`
	Reserved        int        `json:"reserved"`
	Remaining       int        `json:"remaining"`
	ResetsAt        time.Time  `json:"resetsAt"`
	TokensIn        int64      `json:"tokensIn"`
	TokensOut       int64      `json:"tokensOut"`
	CheckoutEnabled bool       `json:"checkoutEnabled"`
}

type Usage struct {
	ID        int64     `json:"id"`
	Kind      string    `json:"kind"`
	Model     string    `json:"model"`
	TokensIn  int       `json:"tokensIn"`
	TokensOut int       `json:"tokensOut"`
	CreatedAt time.Time `json:"createdAt"`
}

type Page[T any] struct {
	Items      []T   `json:"items"`
	NextCursor int64 `json:"nextCursor,omitempty"`
}

func (s *Service) Summary(ctx context.Context, userID string) (Summary, error) {
	if !valid(userID, 128) {
		return Summary{}, ErrInvalid
	}
	var out Summary
	err := s.transaction(ctx, func(tx *sql.Tx) error {
		var err error
		out, err = s.summary(ctx, tx, userID, s.now())
		return err
	})
	return out, err
}

func (s *Service) summary(ctx context.Context, tx *sql.Tx, userID string, now time.Time) (Summary, error) {
	start := dayStart(now)
	out := Summary{
		Plan: s.free, Plans: []Plan{s.free, s.plus}, CheckoutEnabled: s.checkout != nil,
		ResetsAt: start.Add(24 * time.Hour),
	}
	var expiry int64
	err := tx.QueryRowContext(ctx, `SELECT expires_at FROM billing_entitlements WHERE user_id=? AND expires_at>?`,
		userID, now.Unix()).Scan(&expiry)
	if err == nil {
		at := timestamp(expiry)
		out.Plan, out.ExpiresAt = s.plus, &at
	} else if !errors.Is(err, sql.ErrNoRows) {
		return Summary{}, err
	}
	err = tx.QueryRowContext(ctx, `SELECT COUNT(settled_at),COUNT(*) - COUNT(settled_at),
        COALESCE(SUM(tokens_in),0),COALESCE(SUM(tokens_out),0)
        FROM billing_usage WHERE user_id=? AND started_at>=? AND started_at<?
        AND (settled_at IS NOT NULL OR reserved_until>?)`,
		userID, start.Unix(), out.ResetsAt.Unix(), now.Unix()).Scan(&out.Used, &out.Reserved, &out.TokensIn, &out.TokensOut)
	if err != nil {
		return Summary{}, err
	}
	out.Remaining = max(0, out.Plan.DailyLimit-out.Used-out.Reserved)
	return out, nil
}

// Reserve commits a one-request hold before contacting a provider. Callers
// must not hold a SQL connection while calling Reserve or Release. A debit
// belongs to the UTC day the request began, even if it finishes after midnight.
func (s *Service) Reserve(ctx context.Context, userID, requestID, kind, model string) error {
	if !valid(userID, 128) || !valid(requestID, 256) || !valid(kind, 64) || !valid(model, 256) {
		return ErrInvalid
	}
	return s.transaction(ctx, func(tx *sql.Tx) error {
		now := s.now()
		// Write first to serialize competing quota checks, including requests
		// in other SQLite connections. Keep recent expired IDs for late replies.
		if _, err := tx.ExecContext(ctx, `DELETE FROM billing_usage WHERE user_id=? AND settled_at IS NULL AND reserved_until<=?`,
			userID, now.Add(-24*time.Hour).Unix()); err != nil {
			return err
		}
		var oldKind, oldModel string
		var until int64
		var settled sql.NullInt64
		err := tx.QueryRowContext(ctx, `SELECT kind,model,reserved_until,settled_at FROM billing_usage WHERE user_id=? AND request_id=?`,
			userID, requestID).Scan(&oldKind, &oldModel, &until, &settled)
		if err == nil {
			switch {
			case oldKind != kind || oldModel != model:
				return ErrConflict
			case settled.Valid:
				return ErrSettled
			case until <= now.Unix():
				return ErrExpired
			default:
				return ErrPending
			}
		}
		if !errors.Is(err, sql.ErrNoRows) {
			return err
		}
		summary, err := s.summary(ctx, tx, userID, now)
		if err != nil {
			return err
		}
		if summary.Remaining == 0 {
			return ErrQuota
		}
		_, err = tx.ExecContext(ctx, `INSERT INTO billing_usage
            (user_id,request_id,kind,model,started_at,reserved_until) VALUES (?,?,?,?,?,?)`,
			userID, requestID, kind, model, now.Unix(), now.Add(s.lease).Unix())
		return err
	})
}

// SettleTx debits once, atomically with the persisted response. Pass counts
// reported by the provider. For unmetered providers pass zero for both.
// Only the caller commits the transaction, after checking the returned error.
func (s *Service) SettleTx(ctx context.Context, tx *sql.Tx, userID, requestID string, tokensIn, tokensOut int) error {
	if tx == nil || !valid(userID, 128) || !valid(requestID, 256) ||
		tokensIn < 0 || tokensOut < 0 || tokensIn > 1_000_000_000 || tokensOut > 1_000_000_000 {
		return ErrInvalid
	}
	now := s.now().Unix()
	result, err := tx.ExecContext(ctx, `UPDATE billing_usage SET settled_at=?, tokens_in=?, tokens_out=?
        WHERE user_id=? AND request_id=? AND settled_at IS NULL AND reserved_until>?`,
		now, tokensIn, tokensOut, userID, requestID, now)
	if err != nil {
		return err
	}
	if n, err := result.RowsAffected(); err != nil || n == 1 {
		return err
	}
	var settled sql.NullInt64
	var in, out int
	err = tx.QueryRowContext(ctx, `SELECT settled_at,tokens_in,tokens_out FROM billing_usage WHERE user_id=? AND request_id=?`,
		userID, requestID).Scan(&settled, &in, &out)
	switch {
	case errors.Is(err, sql.ErrNoRows):
		return ErrNotFound
	case err != nil:
		return err
	case !settled.Valid:
		return ErrExpired
	case in != tokensIn || out != tokensOut:
		return ErrConflict
	default:
		return nil
	}
}

// Release is safe to retry. It never undoes committed usage. After a client
// disconnect pass a short independent cleanup context to avoid leaking a hold.
func (s *Service) Release(ctx context.Context, userID, requestID string) error {
	if !valid(userID, 128) || !valid(requestID, 256) {
		return ErrInvalid
	}
	_, err := s.db.ExecContext(ctx, `DELETE FROM billing_usage WHERE user_id=? AND request_id=? AND settled_at IS NULL`,
		userID, requestID)
	return err
}

func (s *Service) usage(ctx context.Context, userID string, cursor int64, limit int) (Page[Usage], error) {
	p := Page[Usage]{Items: make([]Usage, 0, limit)}
	rows, err := s.db.QueryContext(ctx, `SELECT id,kind,model,tokens_in,tokens_out,started_at
        FROM billing_usage WHERE user_id=? AND settled_at IS NOT NULL AND id<?
        ORDER BY id DESC LIMIT ?`, userID, cursor, limit+1)
	if err != nil {
		return p, err
	}
	defer rows.Close()
	for rows.Next() {
		if len(p.Items) == limit {
			p.NextCursor = p.Items[limit-1].ID
			break
		}
		var row Usage
		var start int64
		if err := rows.Scan(&row.ID, &row.Kind, &row.Model, &row.TokensIn, &row.TokensOut, &start); err != nil {
			return p, err
		}
		row.CreatedAt = timestamp(start)
		p.Items = append(p.Items, row)
	}
	return p, rows.Err()
}
