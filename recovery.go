package main

import (
	"crypto/rand"
	"crypto/sha256"
	"database/sql"
	"encoding/base32"
	"errors"
	"net/http"
	"strings"
	"time"

	"golang.org/x/crypto/bcrypt"
)

var invalidRecovery = fail(422, "invalid_recovery", "邮箱或恢复码有误，或此恢复码已失效")

type recoveryInfo struct {
	Active    bool  `json:"active"`
	CreatedAt int64 `json:"createdAt"`
}
type recoveryCode struct {
	Code      string `json:"code"`
	CreatedAt int64  `json:"createdAt"`
}

func (s *server) recoveryRoutes(m *http.ServeMux) {
	route(m, "GET /v1/auth/recovery", func(w http.ResponseWriter, r *http.Request) (any, error) {
		var info recoveryInfo
		err := s.db.QueryRowContext(r.Context(), "SELECT created_at FROM recovery_codes WHERE user_id=?", actor(r).ID).Scan(&info.CreatedAt)
		if errors.Is(err, sql.ErrNoRows) {
			return info, nil
		}
		info.Active = err == nil
		return info, err
	})
	route(m, "POST /v1/auth/recovery", s.rotateRecovery)
	route(m, "DELETE /v1/auth/recovery", s.rotateRecovery)
	route(m, "POST /v1/auth/reset", s.recoverAccount)
}

func (s *server) rotateRecovery(w http.ResponseWriter, r *http.Request) (any, error) {
	u := actor(r)
	if !s.rates.allow("password/"+u.ID, 6, time.Minute) {
		return nil, tooFast
	}
	p, err := read[struct{ Password string }](r)
	if err != nil {
		return nil, err
	}
	ctx := r.Context()
	unlock, err := s.locks.lock(ctx, u.ID, true)
	if err != nil {
		return nil, err
	}
	defer unlock()
	select {
	case s.authSlots <- struct{}{}:
		defer func() { <-s.authSlots }()
	default:
		return nil, tooFast
	}
	var hash []byte
	if err = s.db.QueryRowContext(ctx, "SELECT password_hash FROM users WHERE id=?", u.ID).Scan(&hash); err != nil {
		return nil, err
	}
	if len(p.Password) > 72 || bcrypt.CompareHashAndPassword(hash, []byte(p.Password)) != nil {
		return nil, fail(403, "bad_password", "当前密码不正确")
	}
	tx, err := s.db.BeginTx(ctx, nil)
	if err != nil {
		return nil, err
	}
	defer tx.Rollback()
	if err = stillActive(ctx, tx, u); err != nil {
		return nil, err
	}
	action := "recovery.revoke"
	var result any = true
	if r.Method == http.MethodPost {
		// Twenty random bytes encode to exactly eight groups of four characters.
		var seed [20]byte
		if _, err = rand.Read(seed[:]); err != nil {
			return nil, err
		}
		code := base32.StdEncoding.EncodeToString(seed[:])
		digest := sha256.Sum256([]byte(code))
		now := time.Now().Unix()
		if _, err = tx.ExecContext(ctx, `INSERT INTO recovery_codes(user_id,digest,created_at) VALUES(?,?,?)
  ON CONFLICT(user_id) DO UPDATE SET digest=excluded.digest,created_at=excluded.created_at`, u.ID, digest[:], now); err != nil {
			return nil, err
		}
		var groups []string
		for i := 0; i < len(code); i += 4 {
			groups = append(groups, code[i:i+4])
		}
		result = recoveryCode{Code: strings.Join(groups, "-"), CreatedAt: now}
		action = "recovery.issue"
	} else if _, err = tx.ExecContext(ctx, "DELETE FROM recovery_codes WHERE user_id=?", u.ID); err != nil {
		return nil, err
	}
	if err = writeAudit(ctx, tx, u.ID, action, u.ID); err != nil {
		return nil, err
	}
	if err = tx.Commit(); err != nil {
		return nil, err
	}
	s.events.notify(u.ID, "recovery", 0)
	return result, nil
}

func (s *server) recoverAccount(w http.ResponseWriter, r *http.Request) (any, error) {
	if !s.rates.allow("reset/"+s.clientIP(r), 18, time.Minute) {
		return nil, tooFast
	}
	p, err := read[struct{ Email, Code, Next string }](r)
	if err != nil {
		return nil, err
	}
	if !validPassword(p.Next) {
		return nil, passwordRule
	}
	email := strings.ToLower(strings.TrimSpace(p.Email))
	if email == "" || len(email) > 254 || len(p.Code) > 96 {
		return nil, invalidRecovery
	}
	if !s.rates.allow("reset-email/"+email, 8, time.Minute) {
		return nil, tooFast
	}
	code := strings.ToUpper(strings.NewReplacer("-", "", " ", "").Replace(strings.TrimSpace(p.Code)))
	if len(code) != 32 {
		return nil, invalidRecovery
	}
	digest := sha256.Sum256([]byte(code))
	ctx := r.Context()
	var id string
	err = s.db.QueryRowContext(ctx, `SELECT u.id FROM users u JOIN recovery_codes c ON u.id=c.user_id
 WHERE u.email=? AND u.status='active' AND c.digest=?`, email, digest[:]).Scan(&id)
	if errors.Is(err, sql.ErrNoRows) {
		return nil, invalidRecovery
	}
	if err != nil {
		return nil, err
	}
	unlock, err := s.locks.lock(ctx, id, true)
	if err != nil {
		return nil, err
	}
	defer unlock()
	select {
	case s.authSlots <- struct{}{}:
		defer func() { <-s.authSlots }()
	default:
		return nil, tooFast
	}
	next, err := bcrypt.GenerateFromPassword([]byte(p.Next), bcrypt.DefaultCost)
	if err != nil {
		return nil, err
	}
	tx, err := s.db.BeginTx(ctx, nil)
	if err != nil {
		return nil, err
	}
	defer tx.Rollback()
	// Recheck and atomically consume the exact code after hashing. A concurrent
	// revoke, password change or second reset must never restore a spent code.
	res, err := tx.ExecContext(ctx, `UPDATE users SET password_hash=? WHERE id=? AND email=? AND status='active'
 AND EXISTS (SELECT 1 FROM recovery_codes WHERE user_id=? AND digest=?)`, next, id, email, id, digest[:])
	if err != nil {
		return nil, err
	}
	if n, _ := res.RowsAffected(); n != 1 {
		return nil, invalidRecovery
	}
	if _, err = tx.ExecContext(ctx, "DELETE FROM sessions WHERE user_id=?", id); err != nil {
		return nil, err
	}
	if err = writeAudit(ctx, tx, id, "password.reset", id); err != nil {
		return nil, err
	}
	if err = tx.Commit(); err != nil {
		return nil, err
	}
	s.events.notify(id, "sessions", 0)
	return true, nil
}
