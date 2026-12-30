package commerce

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"io"
	"log/slog"
	"math"
	"mime"
	"net/http"
	"strconv"
	"strings"
	"unicode/utf8"
)

var (
	errUnauthenticated = errors.New("missing billing identity")
	errAdminOnly       = errors.New("administrator required")
	errTooLarge        = errors.New("body too large")
	errContentType     = errors.New("invalid content type")
)

type endpoint func(*http.Request, string) (any, error)

// Handler owns /v1/billing/ and /v1/admin/billing/. The enclosing HTTP server
// checks browser origin and CSRF and must allow POST /v1/billing/webhook to
// reach this handler without a session. No account data comes from headers.
func (s *Service) Handler(identity func(*http.Request) (userID string, admin bool)) http.Handler {
	mux := http.NewServeMux()
	register := func(pattern string, handle endpoint) {
		mux.HandleFunc(pattern, func(w http.ResponseWriter, r *http.Request) {
			w.Header().Set("Content-Type", "application/json; charset=utf-8")
			w.Header().Set("Cache-Control", "no-store")
			w.Header().Set("X-Content-Type-Options", "nosniff")
			var uid string
			if pattern != "POST /v1/billing/webhook" {
				var admin bool
				if identity != nil {
					uid, admin = identity(r)
				}
				if !valid(uid, 128) {
					writeError(w, r, errUnauthenticated)
					return
				}
				if strings.Contains(pattern, "/v1/admin/") && !admin {
					writeError(w, r, errAdminOnly)
					return
				}
			}
			r.Body = http.MaxBytesReader(w, r.Body, 8<<10)
			value, err := handle(r, uid)
			if err != nil {
				writeError(w, r, err)
				return
			}
			_ = json.NewEncoder(w).Encode(value)
		})
	}
	register("GET /v1/billing/summary", func(r *http.Request, uid string) (any, error) {
		return s.Summary(r.Context(), uid)
	})
	register("GET /v1/billing/usage", func(r *http.Request, uid string) (any, error) {
		cursor, limit, err := pagination(r)
		if err != nil {
			return nil, err
		}
		return s.usage(r.Context(), uid, cursor, limit)
	})
	register("GET /v1/billing/orders", func(r *http.Request, uid string) (any, error) {
		cursor, limit, err := pagination(r)
		if err != nil {
			return nil, err
		}
		return s.orders(r.Context(), uid, cursor, limit)
	})
	register("GET /v1/billing/orders/{id}", func(r *http.Request, uid string) (any, error) {
		return s.order(r.Context(), uid, r.PathValue("id"))
	})
	register("POST /v1/billing/orders", func(r *http.Request, uid string) (any, error) {
		var body struct {
			PlanID string `json:"planId"`
		}
		if err := readJSON(r, &body, nil); err != nil {
			return nil, err
		}
		return s.createOrder(r.Context(), uid, r.Header.Get("Idempotency-Key"), body.PlanID)
	})
	register("POST /v1/billing/webhook", func(r *http.Request, _ string) (any, error) {
		var p notification
		err := readJSON(r, &p, func(payload []byte) error {
			return s.verifyWebhook(r.Header.Get("X-OLY-Timestamp"), r.Header.Get("X-OLY-Signature"), payload)
		})
		if err != nil {
			return nil, err
		}
		if err = s.applyNotification(r.Context(), p); err != nil {
			return nil, err
		}
		return map[string]bool{"ok": true}, nil
	})
	register("GET /v1/admin/billing/overview", func(r *http.Request, _ string) (any, error) {
		return s.overview(r.Context())
	})
	register("GET /v1/admin/billing/orders", func(r *http.Request, _ string) (any, error) {
		cursor, limit, err := pagination(r)
		if err != nil {
			return nil, err
		}
		review := r.URL.Query().Get("review")
		if review != "" && review != "true" && review != "false" {
			return nil, ErrInvalid
		}
		return s.adminOrders(r.Context(), r.URL.Query().Get("q"), review == "true", cursor, limit)
	})
	register("POST /v1/admin/billing/reviews/{id}/resolve", func(r *http.Request, uid string) (any, error) {
		var body reviewInput
		id, err := strconv.ParseInt(r.PathValue("id"), 10, 64)
		if err != nil || id < 1 {
			return nil, ErrInvalid
		}
		if err = readJSON(r, &body, nil); err != nil {
			return nil, err
		}
		return true, s.resolveReview(r.Context(), uid, r.Header.Get("Idempotency-Key"), id, body)
	})
	register("GET /v1/admin/billing/grants", func(r *http.Request, _ string) (any, error) {
		cursor, limit, err := pagination(r)
		if err != nil {
			return nil, err
		}
		return s.grants(r.Context(), r.URL.Query().Get("userId"), cursor, limit)
	})
	register("POST /v1/admin/billing/grants", func(r *http.Request, uid string) (any, error) {
		var g grantRequest
		if err := readJSON(r, &g, nil); err != nil {
			return nil, err
		}
		return s.grant(r.Context(), uid, r.Header.Get("Idempotency-Key"), g)
	})
	register("POST /v1/admin/billing/grants/{id}/revoke", func(r *http.Request, uid string) (any, error) {
		var body revokeInput
		id, err := strconv.ParseInt(r.PathValue("id"), 10, 64)
		if err != nil || id < 1 {
			return nil, ErrInvalid
		}
		if err = readJSON(r, &body, nil); err != nil {
			return nil, err
		}
		return true, s.revokeGrant(r.Context(), uid, r.Header.Get("Idempotency-Key"), id, body)
	})
	return mux
}

func validKey(key string) bool {
	if len(key) < 8 || len(key) > 128 {
		return false
	}
	for _, c := range key {
		if !(c >= 'a' && c <= 'z' || c >= 'A' && c <= 'Z' || c >= '0' && c <= '9' || strings.ContainsRune("._:-", c)) {
			return false
		}
	}
	return true
}

func pagination(r *http.Request) (int64, int, error) {
	cursor, limit := int64(math.MaxInt64), 20
	q := r.URL.Query()
	var err error
	if q.Has("cursor") {
		cursor, err = strconv.ParseInt(q.Get("cursor"), 10, 64)
		if err != nil || cursor < 1 {
			return 0, 0, ErrInvalid
		}
	}
	if q.Has("limit") {
		limit, err = strconv.Atoi(q.Get("limit"))
		if err != nil || limit < 1 || limit > 100 {
			return 0, 0, ErrInvalid
		}
	}
	return cursor, limit, nil
}

func readJSON(r *http.Request, dst any, authenticate func([]byte) error) error {
	content, _, err := mime.ParseMediaType(r.Header.Get("Content-Type"))
	if err != nil || content != "application/json" {
		return errContentType
	}
	raw, err := io.ReadAll(r.Body)
	if err != nil {
		var tooLarge *http.MaxBytesError
		if errors.As(err, &tooLarge) {
			return errTooLarge
		}
		return ErrInvalid
	}
	if authenticate != nil {
		if err := authenticate(raw); err != nil {
			return err
		}
	}
	if !utf8.Valid(raw) {
		return ErrInvalid
	}
	dec := json.NewDecoder(bytes.NewReader(raw))
	dec.DisallowUnknownFields()
	if dec.Decode(dst) != nil || dec.Decode(new(any)) != io.EOF {
		return ErrInvalid
	}
	return nil
}

func writeError(w http.ResponseWriter, r *http.Request, err error) {
	status, code, message := http.StatusInternalServerError, "billing_error", "账单服务暂时不可用，请稍后重试"
	switch {
	case errors.Is(err, errUnauthenticated):
		status, code, message = 401, "unauthorized", "请先登录"
	case errors.Is(err, errAdminOnly):
		status, code, message = 403, "forbidden", "需要管理员权限"
	case errors.Is(err, errForbidden):
		status, code, message = 403, "invalid_signature", "无法验证支付通知"
	case errors.Is(err, ErrInvalid):
		status, code, message = 400, "invalid_request", "请检查参数和幂等键"
	case errors.Is(err, errContentType):
		status, code, message = 415, "invalid_content_type", "请使用 application/json"
	case errors.Is(err, errTooLarge):
		status, code, message = 413, "payload_too_large", "请求内容超过限制"
	case errors.Is(err, ErrNotFound):
		status, code, message = 404, "not_found", "记录不存在"
	case errors.Is(err, ErrConflict):
		status, code, message = 409, "conflict", "请求与已有记录不符"
	case errors.Is(err, errChangedTerm):
		status, code, message = 409, "term_changed", "权益已到期或之后发生变动，无法安全撤销。请刷新记录核对。"
	case errors.Is(err, errRevoked):
		status, code, message = 409, "grant_revoked", "该笔发放已撤销，请刷新记录核对。"
	case errors.Is(err, errReview):
		status, code, message = 409, "review_changed", "订单已处理或操作与当前状态不符，请刷新后核对。"
	case errors.Is(err, errInactive):
		status, code, message = 409, "account_inactive", "账号当前不可用，无法发放权益或创建订单。"
	case errors.Is(err, errAwaitingPayment):
		status, code, message = 409, "payment_required", "请先确认原订单付款结果。"
	case errors.Is(err, errOrderLimit):
		status, code, message = 429, "order_limit", "24 小时内创建订单过多，请稍后再试"
	case errors.Is(err, errUnavailable):
		status, code, message = 503, "checkout_disabled", "暂未开放在线支付"
	case errors.Is(err, context.Canceled), errors.Is(err, context.DeadlineExceeded):
		status, code, message = 503, "timeout", "请求已中断，请稍后重试"
	default:
		slog.Error("billing request failed", "route", r.Pattern, "error", err)
	}
	w.WriteHeader(status)
	_ = json.NewEncoder(w).Encode(map[string]string{"code": code, "message": message})
}
