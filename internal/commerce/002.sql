-- Term IDs order changes even when two extensions share the same UTC second.
-- V1 only retained the final expiry. Never guess the provenance of that balance.
CREATE TABLE billing_terms (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    user_id TEXT NOT NULL,
    source TEXT NOT NULL CHECK(source IN ('grant','order','revoke','refund')),
    reference TEXT NOT NULL,
    starts_at INTEGER NOT NULL,
    expires_at INTEGER NOT NULL,
    created_at INTEGER NOT NULL,
    UNIQUE(source,reference)
) STRICT;
CREATE INDEX billing_terms_latest ON billing_terms(user_id,id DESC);

CREATE TABLE billing_revocations (
    grant_id INTEGER PRIMARY KEY REFERENCES billing_grants(id),
    admin_id TEXT NOT NULL,
    idempotency_key TEXT NOT NULL,
    reason TEXT NOT NULL,
    created_at INTEGER NOT NULL,
    expires_at INTEGER NOT NULL,
    UNIQUE(admin_id,idempotency_key)
) STRICT;

-- Only full, confirmed refunds are supported. The original transaction and
-- price snapshot remain on the order for gross receipts and reconciliation.
CREATE TABLE billing_refunds (
    order_id TEXT PRIMARY KEY REFERENCES billing_orders(order_id),
    refund_id TEXT NOT NULL UNIQUE,
    amount_fen INTEGER NOT NULL CHECK(amount_fen>0),
    refunded_at INTEGER NOT NULL,
    received_at INTEGER NOT NULL,
    adjustment TEXT NOT NULL CHECK(adjustment IN ('removed','expired','not_granted','review'))
) STRICT;
CREATE INDEX billing_refunds_day ON billing_refunds(refunded_at);

CREATE TABLE billing_reviews (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    order_id TEXT NOT NULL REFERENCES billing_orders(order_id),
    category TEXT NOT NULL CHECK(category IN ('payment','refund')),
    reason TEXT NOT NULL CHECK(reason IN ('inactive_account','outside_window','legacy_balance','later_changes')),
    created_at INTEGER NOT NULL,
    action TEXT CHECK(action IN ('fulfill','preserve','refunded')),
    resolved_by TEXT,
    resolved_at INTEGER,
    note TEXT,
    idempotency_key TEXT,
    UNIQUE(order_id,category),
    UNIQUE(resolved_by,idempotency_key),
    CHECK((action IS NULL AND resolved_by IS NULL AND resolved_at IS NULL AND note IS NULL AND idempotency_key IS NULL)
      OR (action IS NOT NULL AND resolved_by IS NOT NULL AND resolved_at IS NOT NULL AND note IS NOT NULL
          AND (action='refunded' OR idempotency_key IS NOT NULL)))
) STRICT;
CREATE UNIQUE INDEX billing_review_open ON billing_reviews(order_id) WHERE action IS NULL;
