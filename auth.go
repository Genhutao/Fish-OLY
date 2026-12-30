package main

import (
	"context"
	"crypto/rand"
	"crypto/sha256"
	"database/sql"
	"encoding/base64"
	"errors"
	"net/http"
	"net/mail"
	"strings"
	"sync"
	"time"
	"unicode"
	"unicode/utf8"

	"github.com/google/uuid"
	"golang.org/x/crypto/bcrypt"
)

// Bound the number of in-memory rate buckets even when clients change address.
type window struct {
	until time.Time
	count int
}
type limiter struct {
	mu   sync.Mutex
	data map[string]window
}

func (l *limiter) allow(key string, limit int, period time.Duration) bool {
	l.mu.Lock()
	defer l.mu.Unlock()
	if l.data == nil {
		l.data = map[string]window{}
	}
	now := time.Now()
	w, ok := l.data[key]
	if !ok && len(l.data) >= 50000 {
		for k, v := range l.data {
			if !now.Before(v.until) {
				delete(l.data, k)
			}
		}
		if len(l.data) >= 50000 {
			return false
		}
	}
	if !now.Before(w.until) {
		w = window{until: now.Add(period)}
	}
	if w.count >= limit {
		return false
	}
	w.count++
	l.data[key] = w
	return true
}

type account struct {
	ID      string `json:"id"`
	Name    string `json:"name"`
	Email   string `json:"email"`
	Admin   bool   `json:"admin"`
	Session string `json:"-"`
}
type actorKey struct{}

func actor(r *http.Request) account {
	u, _ := r.Context().Value(actorKey{}).(account)
	return u
}
func (s *server) cookie(token string, ttl int) *http.Cookie {
	name := "oly_session"
	if s.config.SecureCookie {
		name = "__Host-oly_session"
	}
	return &http.Cookie{Name: name, Value: token, Path: "/", HttpOnly: true, Secure: s.config.SecureCookie, SameSite: http.SameSiteLaxMode, MaxAge: ttl}
}
func (s *server) authenticate(r *http.Request) (account, error) {
	var u account
	c, err := r.Cookie(s.cookie("", 0).Name)
	if err != nil || len(c.Value) != 43 {
		return u, unauthorized
	}
	hash := sha256.Sum256([]byte(c.Value))
	var seen int64
	ctx := r.Context()
	err = s.db.QueryRowContext(ctx, `SELECT u.id,u.name,u.email,u.admin,s.id,s.seen_at FROM sessions s
   JOIN users u ON u.id=s.user_id WHERE s.token_hash=? AND s.expires_at>unixepoch() AND u.status='active'`, hash[:]).Scan(&u.ID, &u.Name, &u.Email, &u.Admin, &u.Session, &seen)
	if errors.Is(err, sql.ErrNoRows) {
		return account{}, unauthorized
	}
	if err != nil {
		return account{}, err
	}
	if time.Now().Unix()-seen >= 60 {
		if _, err = s.db.ExecContext(ctx, "UPDATE sessions SET seen_at=unixepoch() WHERE id=?", u.Session); err != nil {
			return account{}, err
		}
		if _, err = s.db.ExecContext(ctx, "UPDATE users SET last_seen=unixepoch() WHERE id=?", u.ID); err != nil {
			return account{}, err
		}
	}
	return u, nil
}

func stillActive(ctx context.Context, tx *sql.Tx, u account) error {
	var ok bool
	err := tx.QueryRowContext(ctx, `SELECT EXISTS(SELECT 1 FROM sessions s JOIN users u ON u.id=s.user_id WHERE s.id=? AND s.user_id=? AND s.expires_at>unixepoch() AND u.status='active')`, u.Session, u.ID).Scan(&ok)
	if err != nil {
		return err
	}
	if !ok {
		return unauthorized
	}
	return nil
}

const sessionTTL = 30 * 24 * 60 * 60

func (s *server) session(ctx context.Context, tx *sql.Tx, id, agent string) (*http.Cookie, error) {
	var random [32]byte
	if _, err := rand.Read(random[:]); err != nil {
		return nil, err
	}
	token := base64.RawURLEncoding.EncodeToString(random[:])
	digest := sha256.Sum256([]byte(token))
	now := time.Now().Unix()
	if _, err := tx.ExecContext(ctx, `DELETE FROM sessions WHERE user_id=? AND id NOT IN
 (SELECT id FROM sessions WHERE user_id=? ORDER BY seen_at DESC,id LIMIT 9)`, id, id); err != nil {
		return nil, err
	}
	if _, err := tx.ExecContext(ctx, `INSERT INTO sessions(id,user_id,agent,token_hash,issued_at,seen_at,expires_at) VALUES(?,?,?,?,?,?,?)`, uuid.NewString(), id, truncate(agent, 240), digest[:], now, now, now+sessionTTL); err != nil {
		return nil, err
	}
	return s.cookie(token, sessionTTL), nil
}

func writeAudit(ctx context.Context, tx *sql.Tx, actor, action, target string) error {
	_, err := tx.ExecContext(ctx, "INSERT INTO audit(actor,action,target,created_at) VALUES(?,?,?,unixepoch())", actor, action, target)
	return err
}
func validName(s string) bool {
	return strings.TrimSpace(s) != "" && utf8.RuneCountInString(s) <= 40 && strings.IndexFunc(s, unicode.IsControl) < 0
}
func validPassword(p string) bool {
	return utf8.RuneCountInString(p) >= 10 && len(p) <= 72 && strings.TrimSpace(p) != ""
}

var passwordRule = fail(422, "weak_password", "密码至少 10 个字符，UTF-8 编码不超过 72 字节")
var wrongCredentials = fail(401, "bad_credentials", "邮箱或密码有误，或账号已停用")
var dummyHash = func() []byte {
	hash, err := bcrypt.GenerateFromPassword([]byte(uuid.NewString()), bcrypt.DefaultCost)
	if err != nil {
		panic(err)
	}
	return hash
}()

func (s *server) credentials(register bool) apiHandler {
	return func(w http.ResponseWriter, r *http.Request) (any, error) {
		if register && s.config.ClosedRegistration {
			return nil, fail(403, "closed", "当前暂停新账号注册")
		}
		if !s.rates.allow("auth/"+s.clientIP(r), 30, time.Minute) {
			return nil, tooFast
		}
		select {
		case s.authSlots <- struct{}{}:
			defer func() { <-s.authSlots }()
		default:
			return nil, tooFast
		}
		p, err := read[struct{ Name, Email, Password string }](r)
		if err != nil {
			return nil, err
		}
		p.Email = strings.ToLower(strings.TrimSpace(p.Email))
		p.Name = strings.TrimSpace(p.Name)
		addr, err := mail.ParseAddress(p.Email)
		if len(p.Email) > 254 || err != nil || addr.Address != p.Email || !strings.Contains(p.Email, "@") {
			return nil, fail(422, "bad_email", "请输入有效的邮箱地址")
		}
		if !s.rates.allow("email/"+p.Email, 12, time.Minute) {
			return nil, tooFast
		}
		ctx := r.Context()
		u := account{ID: uuid.NewString(), Email: p.Email, Name: p.Name}
		var hash []byte
		var state *world
		action := "login"
		if register {
			if !validName(p.Name) {
				return nil, fail(422, "invalid_name", "昵称需为 1 至 40 个字符")
			}
			if !validPassword(p.Password) {
				return nil, passwordRule
			}
			hash, err = bcrypt.GenerateFromPassword([]byte(p.Password), bcrypt.DefaultCost)
			if err != nil {
				return nil, err
			}
			state = &world{App: NewApp(), uid: u.ID}
			s.configure(state.App)
			action = "register"
		} else {
			err = s.db.QueryRowContext(ctx, "SELECT id,name,password_hash,admin FROM users WHERE email=? AND status='active'", p.Email).Scan(&u.ID, &u.Name, &hash, &u.Admin)
			if errors.Is(err, sql.ErrNoRows) {
				hash = dummyHash
			} else if err != nil {
				return nil, err
			}
			if len(p.Password) > 72 || bcrypt.CompareHashAndPassword(hash, []byte(p.Password)) != nil || err != nil {
				return nil, wrongCredentials
			}
		}
		tx, err := s.db.BeginTx(ctx, nil)
		if err != nil {
			return nil, err
		}
		defer tx.Rollback()
		if register {
			result, e := tx.ExecContext(ctx, `INSERT INTO users(id,email,name,password_hash,created_at,last_seen) VALUES(?,?,?,?,unixepoch(),unixepoch()) ON CONFLICT(email) DO NOTHING`, u.ID, u.Email, u.Name, hash)
			if e != nil {
				return nil, e
			}
			if count, _ := result.RowsAffected(); count == 0 {
				return nil, fail(409, "unavailable", "该邮箱已注册，请直接登录")
			}
			if err = state.save(ctx, tx); err != nil {
				return nil, err
			}
		} else {
			res, e := tx.ExecContext(ctx, "UPDATE users SET last_seen=unixepoch() WHERE id=? AND status='active' AND password_hash=?", u.ID, hash)
			if e != nil {
				return nil, e
			}
			if count, _ := res.RowsAffected(); count != 1 {
				return nil, wrongCredentials
			}
		}
		cookie, err := s.session(ctx, tx, u.ID, r.UserAgent())
		if err != nil {
			return nil, err
		}
		if err = writeAudit(ctx, tx, u.ID, action, u.ID); err != nil {
			return nil, err
		}
		if err = tx.Commit(); err != nil {
			return nil, err
		}
		http.SetCookie(w, cookie)
		if !register {
			s.events.notify(u.ID, "sessions", 0)
		}
		return u, nil
	}
}

type device struct {
	ID      string `json:"id"`
	Agent   string `json:"agent"`
	Created int64  `json:"createdAt"`
	Seen    int64  `json:"lastSeen"`
	Current bool   `json:"current"`
}

func (s *server) authRoutes(m *http.ServeMux) {
	route(m, "GET /v1/auth/options", func(w http.ResponseWriter, r *http.Request) (any, error) {
		return map[string]bool{"registration": !s.config.ClosedRegistration}, nil
	})
	route(m, "POST /v1/auth/register", s.credentials(true))
	route(m, "POST /v1/auth/login", s.credentials(false))
	route(m, "GET /v1/auth/me", func(w http.ResponseWriter, r *http.Request) (any, error) { return actor(r), nil })
	route(m, "PATCH /v1/auth/me", func(w http.ResponseWriter, r *http.Request) (any, error) {
		p, err := read[struct{ Name string }](r)
		if err != nil {
			return nil, err
		}
		p.Name = strings.TrimSpace(p.Name)
		if !validName(p.Name) {
			return nil, invalid
		}
		u := actor(r)
		if _, err = s.db.ExecContext(r.Context(), "UPDATE users SET name=? WHERE id=? AND status='active'", p.Name, u.ID); err != nil {
			return nil, err
		}
		u.Name = p.Name
		s.events.notify(u.ID, "account", 0)
		return u, nil
	})
	route(m, "POST /v1/auth/logout", func(w http.ResponseWriter, r *http.Request) (any, error) {
		u := actor(r)
		if _, err := s.db.ExecContext(r.Context(), "DELETE FROM sessions WHERE id=? AND user_id=?", u.Session, u.ID); err != nil {
			return nil, err
		}
		http.SetCookie(w, s.cookie("", -1))
		s.events.notify(u.ID, "sessions", 0)
		return true, nil
	})
	route(m, "GET /v1/auth/sessions", func(w http.ResponseWriter, r *http.Request) (any, error) {
		u := actor(r)
		rows, err := s.db.QueryContext(r.Context(), "SELECT id,agent,issued_at,seen_at FROM sessions WHERE user_id=? AND expires_at>unixepoch() ORDER BY seen_at DESC", u.ID)
		if err != nil {
			return nil, err
		}
		defer rows.Close()
		devices := []device{}
		for rows.Next() {
			var d device
			if err = rows.Scan(&d.ID, &d.Agent, &d.Created, &d.Seen); err != nil {
				return nil, err
			}
			d.Current = d.ID == u.Session
			devices = append(devices, d)
		}
		return devices, rows.Err()
	})
	route(m, "DELETE /v1/auth/sessions/{id}", func(w http.ResponseWriter, r *http.Request) (any, error) {
		u := actor(r)
		id := r.PathValue("id")
		if id == u.Session {
			return nil, invalid
		}
		res, err := s.db.ExecContext(r.Context(), "DELETE FROM sessions WHERE user_id=? AND id=?", u.ID, id)
		if err != nil {
			return nil, err
		}
		if n, _ := res.RowsAffected(); n == 0 {
			return nil, missing
		}
		s.events.notify(u.ID, "sessions", 0)
		return true, nil
	})
	route(m, "POST /v1/auth/password", s.accountChange(false))
	route(m, "DELETE /v1/auth/me", s.accountChange(true))
}

func (s *server) accountChange(remove bool) apiHandler {
	return func(w http.ResponseWriter, r *http.Request) (any, error) {
		u := actor(r)
		if !s.rates.allow("password/"+u.ID, 6, time.Minute) {
			return nil, tooFast
		}
		if remove && u.Admin {
			return nil, fail(403, "admin_account", "请先由运维撤销管理员身份")
		}
		p, err := read[struct{ Password, Next string }](r)
		if err != nil {
			return nil, err
		}
		if !remove && (!validPassword(p.Next) || p.Password == p.Next) {
			return nil, passwordRule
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
		if !remove {
			hash, err = bcrypt.GenerateFromPassword([]byte(p.Next), bcrypt.DefaultCost)
			if err != nil {
				return nil, err
			}
		}
		tx, err := s.db.BeginTx(ctx, nil)
		if err != nil {
			return nil, err
		}
		defer tx.Rollback()
		if err = stillActive(ctx, tx, u); err != nil {
			return nil, err
		}
		if _, err = tx.ExecContext(ctx, "DELETE FROM sessions WHERE user_id=?", u.ID); err != nil {
			return nil, err
		}
		cookie := s.cookie("", -1)
		action := "password.change"
		if remove {
			if err := erasePublicData(ctx, tx, u.ID); err != nil {
				return nil, err
			}
			for _, table := range []string{"messages", "worlds", "receipts"} {
				if _, err = tx.ExecContext(ctx, "DELETE FROM "+table+" WHERE user_id=?", u.ID); err != nil {
					return nil, err
				}
			}
			result, err := tx.ExecContext(ctx, "UPDATE users SET email=id,name='',password_hash=x'',status='deleted' WHERE id=? AND admin=0", u.ID)
			if err != nil {
				return nil, err
			}
			if n, _ := result.RowsAffected(); n != 1 {
				return nil, forbidden
			}
			action = "account.delete"
		} else {
			if _, err = tx.ExecContext(ctx, "UPDATE users SET password_hash=? WHERE id=?", hash, u.ID); err != nil {
				return nil, err
			}
			cookie, err = s.session(ctx, tx, u.ID, r.UserAgent())
			if err != nil {
				return nil, err
			}
		}
		if err = writeAudit(ctx, tx, u.ID, action, u.ID); err != nil {
			return nil, err
		}
		if err = tx.Commit(); err != nil {
			return nil, err
		}
		http.SetCookie(w, cookie)
		s.events.notify(u.ID, "sessions", 0)
		if remove {
			s.events.notify("", "feed", 0)
		}
		return true, nil
	}
}
