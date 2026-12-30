-- Store immutable purchase terms on each order. Changing the catalog only
-- affects new orders. All times are UNIX seconds and all prices are fen.
CREATE TABLE billing_entitlements (
    user_id TEXT PRIMARY KEY,
    expires_at INTEGER NOT NULL
) STRICT;
CREATE INDEX billing_entitlement_expiry ON billing_entitlements(expires_at);

CREATE TABLE billing_usage (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    user_id TEXT NOT NULL,
    request_id TEXT NOT NULL,
    kind TEXT NOT NULL,
    model TEXT NOT NULL,
    started_at INTEGER NOT NULL,
    reserved_until INTEGER NOT NULL,
    settled_at INTEGER,
    tokens_in INTEGER NOT NULL DEFAULT 0 CHECK(tokens_in >= 0),
    tokens_out INTEGER NOT NULL DEFAULT 0 CHECK(tokens_out >= 0),
    UNIQUE(user_id, request_id)
) STRICT;
CREATE INDEX billing_usage_day ON billing_usage(user_id, started_at);
CREATE INDEX billing_usage_overview ON billing_usage(started_at) WHERE settled_at IS NOT NULL;
CREATE INDEX billing_usage_history ON billing_usage(user_id, id DESC) WHERE settled_at IS NOT NULL;
CREATE INDEX billing_expired ON billing_usage(user_id, reserved_until) WHERE settled_at IS NULL;

CREATE TABLE billing_orders (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    order_id TEXT NOT NULL UNIQUE,
    user_id TEXT NOT NULL,
    idempotency_key TEXT NOT NULL,
    plan_id TEXT NOT NULL,
    amount_fen INTEGER NOT NULL CHECK(amount_fen > 0),
    currency TEXT NOT NULL CHECK(currency = 'CNY'),
    duration_days INTEGER NOT NULL CHECK(duration_days > 0),
    created_at INTEGER NOT NULL,
    expires_at INTEGER NOT NULL,
    transaction_id TEXT UNIQUE,
    paid_at INTEGER,
    received_at INTEGER,
    CHECK ((transaction_id IS NULL AND paid_at IS NULL AND received_at IS NULL)
        OR (transaction_id IS NOT NULL AND paid_at IS NOT NULL AND received_at IS NOT NULL)),
    UNIQUE(user_id, idempotency_key)
) STRICT;
CREATE INDEX billing_order_history ON billing_orders(user_id, id DESC);
CREATE INDEX billing_order_rate ON billing_orders(user_id, created_at);
CREATE INDEX billing_order_payments ON billing_orders(paid_at) WHERE paid_at IS NOT NULL;

CREATE TABLE billing_grants (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    admin_id TEXT NOT NULL,
    idempotency_key TEXT NOT NULL,
    user_id TEXT NOT NULL,
    days INTEGER NOT NULL CHECK(days BETWEEN 1 AND 366),
    reason TEXT NOT NULL,
    created_at INTEGER NOT NULL,
    expires_at INTEGER NOT NULL,
    UNIQUE(admin_id, idempotency_key)
) STRICT;
CREATE INDEX billing_grant_history ON billing_grants(user_id, id DESC);
