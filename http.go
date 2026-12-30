package main

import (
	"bytes"
	"context"
	"crypto/sha256"
	"database/sql"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"log"
	"mime"
	"net"
	"net/http"
	"net/netip"
	"strconv"
	"strings"
	"time"
	"unicode/utf8"

	"github.com/google/uuid"
	"oly-persona/internal/commerce"
)

type config struct {
	TrustedProxy                                           netip.Prefix
	DisableFeed                                            bool
	Endpoint, Key, Model, GithubToken, WebRoot, SiteOrigin string
	SecureCookie, ClosedRegistration                       bool
	Commerce                                               commerce.Config
}
type server struct {
	db        *sql.DB
	config    config
	commerce  *commerce.Service
	locks     accountLocks
	events    eventHub
	rates     limiter
	authSlots chan struct{}
}

type failure struct {
	Status  int    `json:"-"`
	Code    string `json:"code"`
	Message string `json:"message"`
}

func (f *failure) Error() string                     { return f.Message }
func fail(status int, code, message string) *failure { return &failure{status, code, message} }

var invalid = fail(400, "invalid_request", "请求参数不正确")
var unauthorized = fail(401, "unauthorized", "登录已过期，请重新登录")
var forbidden = fail(403, "forbidden", "没有此操作的权限")
var missing = fail(404, "not_found", "找不到这条记录")
var tooFast = fail(429, "too_many_requests", "操作太频繁，请稍后重试")
var duplicate = fail(409, "idempotency_conflict", "请求编号已使用，请刷新后重新发送")

func failureOf(err error) *failure {
	var f *failure
	var tooBig *http.MaxBytesError
	switch {
	case errors.As(err, &f):
		return f
	case errors.Is(err, context.Canceled), errors.Is(err, context.DeadlineExceeded):
		return fail(408, "timeout", "请求中断或超时，请稍后重试")
	case errors.As(err, &tooBig):
		return fail(413, "too_large", "内容过长")
	case errors.Is(err, commerce.ErrQuota):
		return fail(429, "quota_exceeded", "今日额度已用完，可在账号页查看重置时间或升级套餐")
	case errors.Is(err, commerce.ErrExpired):
		return fail(409, "expired", "处理时间过长，请重试")
	case errors.Is(err, commerce.ErrConflict), errors.Is(err, commerce.ErrSettled):
		return duplicate
	case errors.Is(err, commerce.ErrPending), errors.Is(err, errBusy):
		return fail(409, "pending", "相同请求正在处理，请稍后重试")
	case errors.Is(err, sql.ErrNoRows):
		return missing
	}
	log.Printf("request failed (%T): %v", err, err)
	return fail(500, "internal_error", "暂时无法完成，请稍后再试")
}
func respond(w http.ResponseWriter, code int, value any) {
	w.Header().Set("Content-Type", "application/json; charset=utf-8")
	w.WriteHeader(code)
	_ = json.NewEncoder(w).Encode(value)
}
func reject(w http.ResponseWriter, err error) { f := failureOf(err); respond(w, f.Status, f) }
func decode[T any](raw []byte) (T, error) {
	var v T
	d := json.NewDecoder(bytes.NewReader(raw))
	d.DisallowUnknownFields()
	if !utf8.Valid(raw) || len(bytes.TrimSpace(raw)) == 0 || bytes.TrimSpace(raw)[0] != '{' || d.Decode(&v) != nil || d.Decode(new(any)) != io.EOF {
		return v, invalid
	}
	return v, nil
}
func read[T any](r *http.Request) (T, error) {
	body, err := io.ReadAll(r.Body)
	if err != nil {
		var v T
		return v, err
	}
	return decode[T](body)
}
func newServer(db *sql.DB, c config) (*server, error) {
	s := &server{db: db, config: c, authSlots: make(chan struct{}, 6)}
	c.Commerce.Notify = func(uid string) {
		if uid != "" {
			s.events.notify(uid, "billing", 0)
		}
	}
	bill, err := commerce.New(db, c.Commerce)
	if err != nil {
		return nil, err
	}
	s.commerce = bill
	return s, nil
}

func (s *server) handler() http.Handler {
	mux := http.NewServeMux()
	mux.HandleFunc("GET /healthz", func(w http.ResponseWriter, r *http.Request) {
		if s.db.PingContext(r.Context()) != nil {
			respond(w, 503, map[string]bool{"ok": false})
			return
		}
		respond(w, 200, map[string]bool{"ok": true})
	})
	mux.HandleFunc("GET /v1/stream", s.stream)
	s.authRoutes(mux)
	s.recoveryRoutes(mux)
	s.adminRoutes(mux)
	s.feedRoutes(mux)
	s.worldRoutes(mux)
	bill := s.commerce.Handler(func(r *http.Request) (string, bool) { u := actor(r); return u.ID, u.Admin })
	mux.Handle("/v1/billing/", bill)
	mux.Handle("/v1/admin/billing/", bill)
	mux.HandleFunc("/v1/", func(w http.ResponseWriter, r *http.Request) { reject(w, missing) })
	if s.config.WebRoot != "" {
		mux.HandleFunc("/", serveAssets(s.config.WebRoot))
	}
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		h := w.Header()
		h.Set("X-Content-Type-Options", "nosniff")
		h.Set("Referrer-Policy", "no-referrer")
		h.Set("X-Frame-Options", "DENY")
		h.Set("Content-Security-Policy", "default-src 'self'; base-uri 'none'; form-action 'self'; frame-ancestors 'none'; object-src 'none'; style-src 'self' 'unsafe-inline'; img-src 'self' data:; media-src 'self' blob:; connect-src 'self'")
		h.Set("Cache-Control", "no-store")
		h.Set("X-Server-Time", time.Now().UTC().Format(time.RFC3339Nano))
		if !strings.HasPrefix(r.URL.Path, "/v1/") {
			mux.ServeHTTP(w, r)
			return
		}
		path := r.URL.Path
		if r.URL.EscapedPath() != path || strings.Contains(path, "//") || strings.Contains(path, "/./") || strings.Contains(path, "/../") {
			reject(w, invalid)
			return
		}
		webhook := path == "/v1/billing/webhook" && r.Method == "POST"
		if !webhook && r.Method != "GET" && r.Method != "HEAD" {
			origin := r.Header.Get("Origin")
			site := s.config.SiteOrigin
			if site == "" {
				scheme := "http"
				if r.TLS != nil {
					scheme = "https"
				}
				site = scheme + "://" + r.Host
			}
			if (origin != "" && origin != site) || r.Header.Get("Sec-Fetch-Site") == "cross-site" || r.Header.Get("X-OLY-Client") != "web" {
				reject(w, forbidden)
				return
			}
			if r.Method != "DELETE" {
				media, _, _ := mime.ParseMediaType(r.Header.Get("Content-Type"))
				if media != "application/json" {
					reject(w, fail(415, "content_type", "请使用 JSON 请求"))
					return
				}
			}
		}
		r.Body = http.MaxBytesReader(w, r.Body, 128<<10)
		if !webhook && path != "/v1/auth/login" && path != "/v1/auth/register" && path != "/v1/auth/options" && path != "/v1/auth/reset" {
			u, err := s.authenticate(r)
			if err != nil {
				reject(w, err)
				return
			}
			// A second tab can replace the shared cookie while this tab is
			// editing. The header is a precondition, never an identity source.
			if expected := r.Header.Get("X-OLY-Account"); expected != "" && expected != u.ID {
				reject(w, fail(409, "account_changed", "当前登录账号已变化，请重新登录"))
				return
			}
			if strings.HasPrefix(path, "/v1/admin/") && !u.Admin {
				reject(w, forbidden)
				return
			}
			if !s.rates.allow("api/"+u.ID, 360, time.Minute) {
				reject(w, tooFast)
				return
			}
			r = r.WithContext(context.WithValue(r.Context(), actorKey{}, u))
		}
		mux.ServeHTTP(w, r)
	})
}

type apiHandler func(http.ResponseWriter, *http.Request) (any, error)

func route(m *http.ServeMux, pattern string, fn apiHandler) {
	m.HandleFunc(pattern, func(w http.ResponseWriter, r *http.Request) {
		data, err := fn(w, r)
		if err != nil {
			reject(w, err)
			return
		}
		respond(w, 200, data)
	})
}

type operation struct {
	*world
	*http.Request
	raw []byte
}
type worldFunc func(*operation) (any, error)

func input[T any](fn func(*operation, T) (any, error)) worldFunc {
	return func(o *operation) (any, error) {
		arg, err := decode[T](o.raw)
		if err != nil {
			return nil, err
		}
		return fn(o, arg)
	}
}
func (o *operation) id() string { return o.PathValue("id") }
func worldResult(v any, err error) (any, error) {
	if err == nil {
		return v, nil
	}
	var f *failure
	if errors.As(err, &f) {
		return nil, err
	}
	if strings.Contains(err.Error(), "not found") {
		return nil, missing
	}
	return nil, fail(422, "validation", err.Error())
}

// Only a matching fingerprint may replay a successful model request. Any
// state, messages, quota settlement and replay receipt commit together.
func (s *server) worldHandler(scope, kind string, fn worldFunc) http.HandlerFunc {
	return func(w http.ResponseWriter, r *http.Request) {
		response := &streamWriter{w: w}
		value, err := s.run(response, r, scope, kind, fn)
		if response.started {
			if err != nil {
				_ = response.send("error", failureOf(err))
			} else {
				_ = response.send("done", value)
			}
			return
		}
		if err != nil {
			reject(w, err)
			return
		}
		respond(w, 200, value)
	}
}

func (s *server) run(response *streamWriter, r *http.Request, scope, kind string, fn worldFunc) (any, error) {
	ctx, cancel := context.WithTimeout(r.Context(), 100*time.Second)
	defer cancel()
	u := actor(r)
	uid := u.ID
	isWrite := scope != ""
	var raw []byte
	if isWrite {
		var err error
		raw, err = io.ReadAll(r.Body)
		if err != nil {
			return nil, err
		}
		unlock, e := s.locks.lock(ctx, uid, true)
		if e != nil {
			return nil, e
		}
		defer unlock()
	}
	var id string
	var digest [32]byte
	reserved := false
	if kind != "" {
		id = r.Header.Get("Idempotency-Key")
		parsed, e := uuid.Parse(id)
		if e != nil || parsed == uuid.Nil {
			return nil, fail(400, "idempotency_required", "请提供有效的消息编号")
		}
		id = parsed.String()
		digest = sha256.Sum256(append([]byte(r.URL.Path+"\x00"), raw...))
		var old, data []byte
		err := s.db.QueryRowContext(ctx, "SELECT fingerprint,response FROM receipts WHERE user_id=? AND request_id=?", uid, id).Scan(&old, &data)
		if err == nil {
			if !bytes.Equal(old, digest[:]) {
				return nil, duplicate
			}
			response.w.Header().Set("Idempotent-Replay", "true")
			return json.RawMessage(data), nil
		}
		if !errors.Is(err, sql.ErrNoRows) {
			return nil, err
		}
	}
	state, err := s.load(ctx, uid)
	if err != nil {
		return nil, err
	}
	response.w.Header().Set("X-Seq", strconv.FormatInt(state.seq, 10))
	op := &operation{world: state, Request: r.WithContext(ctx), raw: raw}
	if kind != "" {
		model := state.settings.Model
		if !state.settings.ModelReady {
			model = "mock"
		}
		if err = s.commerce.Reserve(ctx, uid, id, kind, model); err != nil {
			return nil, err
		}
		reserved = true
		defer func() {
			if reserved {
				release, stop := context.WithTimeout(context.Background(), 5*time.Second)
				defer stop()
				if err := s.commerce.Release(release, uid, id); err != nil {
					log.Printf("release quota: %v", err)
				}
			}
		}()
		if strings.Contains(r.Header.Get("Accept"), "text/event-stream") {
			state.onDelta = func(part string) error { return response.send("delta", part) }
		}
	}
	value, err := fn(op)
	if err != nil || !isWrite {
		return value, err
	}
	tx, err := s.db.BeginTx(ctx, nil)
	if err != nil {
		return nil, err
	}
	defer tx.Rollback()
	if err = stillActive(ctx, tx, u); err != nil {
		return nil, err
	}
	if err = state.save(ctx, tx); err != nil {
		return nil, err
	}
	if reserved {
		if err = s.commerce.SettleTx(ctx, tx, uid, id, state.tokensIn, state.tokensOut); err != nil {
			return nil, err
		}
		output, e := json.Marshal(value)
		if e != nil {
			return nil, e
		}
		if _, err = tx.ExecContext(ctx, "INSERT INTO receipts(user_id,request_id,resource_id,fingerprint,response,created_at) VALUES(?,?,?,?,?,unixepoch())", uid, id, op.id(), digest[:], output); err != nil {
			return nil, err
		}
	}
	if err = tx.Commit(); err != nil {
		return nil, err
	}
	reserved = false
	response.w.Header().Set("X-Seq", strconv.FormatInt(state.seq, 10))
	s.events.notify(uid, scope, state.seq)
	return value, nil
}

func (s *server) clientIP(r *http.Request) string {
	host, _, err := net.SplitHostPort(r.RemoteAddr)
	if err != nil {
		return r.RemoteAddr
	}
	// Accept only an explicitly trusted proxy's single, overwritten address.
	// Never trust forwarded headers sent directly by the client.
	peer, e := netip.ParseAddr(host)
	if e == nil && s.config.TrustedProxy.IsValid() && s.config.TrustedProxy.Contains(peer.Unmap()) {
		if ip, err := netip.ParseAddr(strings.TrimSpace(r.Header.Get("X-Real-IP"))); err == nil {
			return ip.Unmap().String()
		}
	}
	return host
}
func (s *server) check() error {
	if s.config.Model == "" || len(s.config.Model) > 256 {
		return fmt.Errorf("invalid model")
	}
	return nil
}
