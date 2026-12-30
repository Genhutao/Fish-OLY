// Package commerce manages per-account request quotas and term-based Plus
// entitlements. Only server-side code can reserve, settle or release usage.
package commerce

import (
	"context"
	"database/sql"
	_ "embed"
	"errors"
	"fmt"
	"net/url"
	"strings"
	"time"
	"unicode"
	"unicode/utf8"
)

var (
	ErrQuota    = errors.New("daily quota exceeded")
	ErrPending  = errors.New("request already reserved")
	ErrSettled  = errors.New("request already settled")
	ErrConflict = errors.New("idempotency conflict")
	ErrExpired  = errors.New("reservation expired")
	ErrNotFound = errors.New("record not found")
	ErrInvalid  = errors.New("invalid billing input")

	errUnavailable = errors.New("checkout disabled")
	errForbidden   = errors.New("invalid webhook signature")
	errOrderLimit  = errors.New("order creation limit exceeded")
)

// Config contains server-side pricing and private payment adapter settings.
// Leave both CheckoutURL and WebhookSecret empty to disable checkout. Zero
// numeric settings select the default catalog.
type Config struct {
	FreeDaily, PlusDaily, PlusAmountFen int
	CheckoutURL, WebhookSecret          string
	ReservationTTL                      time.Duration
	// Notify optionally invalidates an account's billing views after a
	// committed payment, refund or change of entitlement. Calls may overlap.
	Notify func(userID string) `json:"-"`
}

type Plan struct {
	ID           string `json:"id"`
	Name         string `json:"name"`
	DailyLimit   int    `json:"dailyLimit"`
	AmountFen    int    `json:"amountFen"`
	DurationDays int    `json:"durationDays"`
}

type Service struct {
	db         *sql.DB
	now        func() time.Time
	free, plus Plan
	lease      time.Duration
	checkout   *url.URL
	secret     []byte
	notify     func(string)
}

func New(db *sql.DB, cfg Config) (*Service, error) {
	if db == nil {
		return nil, errors.New("commerce: nil database")
	}
	if cfg.FreeDaily == 0 {
		cfg.FreeDaily = 30
	}
	if cfg.PlusDaily == 0 {
		cfg.PlusDaily = 300
	}
	if cfg.PlusAmountFen == 0 {
		cfg.PlusAmountFen = 1990
	}
	if cfg.ReservationTTL == 0 {
		cfg.ReservationTTL = 15 * time.Minute
	}
	if cfg.FreeDaily < 1 || cfg.PlusDaily <= cfg.FreeDaily || cfg.PlusDaily > 1_000_000 ||
		cfg.PlusAmountFen < 1 || cfg.PlusAmountFen > 100_000_000 ||
		cfg.ReservationTTL < time.Second || cfg.ReservationTTL > 24*time.Hour {
		return nil, errors.New("commerce: invalid quota, price or lease duration")
	}
	s := &Service{
		db: db, now: time.Now, lease: cfg.ReservationTTL, notify: cfg.Notify,
		free: Plan{ID: "free", Name: "免费版", DailyLimit: cfg.FreeDaily},
		plus: Plan{ID: "plus", Name: "Plus", DailyLimit: cfg.PlusDaily, AmountFen: cfg.PlusAmountFen, DurationDays: 30},
	}
	if cfg.CheckoutURL != "" || cfg.WebhookSecret != "" {
		u, err := url.Parse(cfg.CheckoutURL)
		if err != nil || u.Scheme != "https" || u.Hostname() == "" || u.User != nil ||
			u.RawQuery != "" || u.ForceQuery || u.Fragment != "" ||
			len(strings.TrimSpace(cfg.WebhookSecret)) < 32 {
			return nil, errors.New("commerce: require an absolute HTTPS checkout URL without credentials, query or fragment and a secret of at least 32 bytes")
		}
		s.checkout, s.secret = u, []byte(cfg.WebhookSecret)
	}
	if err := s.migrate(); err != nil {
		return nil, fmt.Errorf("commerce: migrate: %w", err)
	}
	return s, nil
}

//go:embed 001.sql
var schemaV1 string

//go:embed 002.sql
var schemaV2 string

func (s *Service) migrate() error {
	tx, err := s.db.Begin()
	if err != nil {
		return err
	}
	defer tx.Rollback()
	if _, err = tx.Exec(`CREATE TABLE IF NOT EXISTS billing_migrations(
      version INTEGER PRIMARY KEY, applied_at INTEGER NOT NULL) STRICT`); err != nil {
		return err
	}
	var version int
	if err = tx.QueryRow(`SELECT COALESCE(MAX(version),0) FROM billing_migrations`).Scan(&version); err != nil {
		return err
	}
	migrations := []string{schemaV1, schemaV2}
	if version < 0 || version > len(migrations) {
		return fmt.Errorf("unsupported billing schema %d", version)
	}
	for version < len(migrations) {
		if _, err = tx.Exec(migrations[version]); err != nil {
			return err
		}
		version++
		if _, err = tx.Exec(`INSERT INTO billing_migrations(version, applied_at) VALUES (?,?)`, version, s.now().Unix()); err != nil {
			return err
		}
	}
	return tx.Commit()
}

func (s *Service) transaction(ctx context.Context, work func(*sql.Tx) error) error {
	tx, err := s.db.BeginTx(ctx, nil)
	if err != nil {
		return err
	}
	defer tx.Rollback()
	if err = work(tx); err != nil {
		return err
	}
	return tx.Commit()
}

// Each mutation affects a single account. Do not publish while holding the
// only SQLite connection, and do not publish rollbacks or replayed requests.
func (s *Service) billingChange(ctx context.Context, work func(*sql.Tx, func(string)) error) error {
	var changedID string
	err := s.transaction(ctx, func(tx *sql.Tx) error {
		return work(tx, func(userID string) { changedID = userID })
	})
	if err == nil && changedID != "" && s.notify != nil {
		s.notify(changedID)
	}
	return err
}

func valid(value string, max int) bool {
	return value != "" && len(value) <= max && utf8.ValidString(value) &&
		strings.TrimSpace(value) == value && strings.IndexFunc(value, unicode.IsControl) < 0
}

func dayStart(now time.Time) time.Time {
	return now.UTC().Truncate(24 * time.Hour)
}

func timestamp(sec int64) time.Time { return time.Unix(sec, 0).UTC() }
