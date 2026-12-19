-- Candidate migration 0024_entitlement, PostgreSQL 17+.
--
-- Persistent subscription/entitlement intent ledger translating commercial lifecycle
-- into the existing tenant budget authority. Authority is split into:
--   * `entitlement_subscriptions` mutable per-(tenant, subscription) head keyed by the
--     ledger unit and subscriber. Re-subscribing after cancellation reactivates the same
--     row; `revision` counts commercial transitions and `applied_revision` is the length
--     of the contiguous applied translation prefix.
--   * `entitlement_translations` one row per commercial revision: immutable identity and
--     an explicit status ('pending' -> 'applied' | 'blocked'; blocked may reset to
--     pending for retry). Applied rows carry the budget entry id; blocked rows carry a
--     bounded machine error code. Identities never change and applied is terminal.
--   * `entitlement_commands` immutable idempotent command receipts. Same command + same
--     digest replays the committed subscription/translation; different digest conflicts.
-- The entitlement ledger never mutates budget rows. A separate reconciler issues a
-- deterministic budget command per translation (root grant/downgrade) so retries and
-- ambiguous COMMITs replay the same budget command at most once.
-- Triggers backstop direct SQL: subscription identity immutability, monotone revisions,
-- legal lifecycle transitions, progress only through an applied translation in order,
-- translation identity immutability, status shape and ordering, append-only command
-- receipts, no DELETE on subscriptions/translations and a TRUNCATE guard on all tables.
-- Additive only: migrations 0001-0023 and existing rows are untouched.
BEGIN;
DO $$ BEGIN
    IF NOT EXISTS (SELECT 1 FROM oly_cell.schema_migrations WHERE version=23
                   AND candidate='0023_director') THEN
        RAISE EXCEPTION 'entitlement requires migration 23';
    END IF;
END $$;

CREATE TABLE oly_cell.entitlement_subscriptions (
    tenant_id oly_cell.id16 NOT NULL,
    subscription_id oly_cell.id16 NOT NULL,
    unit text COLLATE "C" NOT NULL
        CHECK (unit ~ '^[a-z0-9][a-z0-9_.-]{0,63}$'),
    subscriber_id oly_cell.id16 NOT NULL,
    plan_id text COLLATE "C" NOT NULL
        CHECK (plan_id ~ '^[a-z][a-z0-9_.-]{0,63}$'),
    grant_amount bigint NOT NULL CHECK (grant_amount > 0),
    period_no bigint NOT NULL CHECK (period_no > 0),
    state text COLLATE "C" NOT NULL CHECK (state IN ('active', 'cancelled')),
    revision bigint NOT NULL CHECK (revision > 0),
    applied_revision bigint NOT NULL DEFAULT 0
        CHECK (applied_revision >= 0 AND applied_revision <= revision),
    created_at_ms bigint NOT NULL CHECK (created_at_ms >= 0),
    updated_at_ms bigint NOT NULL CHECK (updated_at_ms >= created_at_ms),
    PRIMARY KEY (tenant_id, subscription_id),
    UNIQUE (tenant_id, unit, subscriber_id)
);
COMMENT ON TABLE oly_cell.entitlement_subscriptions IS
    'Mutable subscription head per (tenant, unit, subscriber): plan/amount/period/state '
    'with monotone commercial revision and contiguous applied_revision; rows are never '
    'deleted and cancellation keeps last active values.';
CREATE INDEX entitlement_subscriptions_unit_idx
    ON oly_cell.entitlement_subscriptions (tenant_id, unit, subscription_id);

CREATE TABLE oly_cell.entitlement_translations (
    tenant_id oly_cell.id16 NOT NULL,
    translation_id oly_cell.id16 NOT NULL,
    unit text COLLATE "C" NOT NULL
        CHECK (unit ~ '^[a-z0-9][a-z0-9_.-]{0,63}$'),
    subscription_id oly_cell.id16 NOT NULL,
    revision bigint NOT NULL CHECK (revision > 0),
    action text COLLATE "C" NOT NULL CHECK (action IN ('grant', 'downgrade')),
    amount bigint NOT NULL CHECK (amount > 0),
    period_no bigint NOT NULL CHECK (period_no > 0),
    actor_id oly_cell.id16 NOT NULL,
    command_id oly_cell.id16 NOT NULL,
    request_digest oly_cell.digest32 NOT NULL,
    budget_command_id oly_cell.id16 NOT NULL,
    status text COLLATE "C" NOT NULL DEFAULT 'pending'
        CHECK (status IN ('pending', 'applied', 'blocked')),
    budget_entry_id oly_cell.id16,
    error_code text COLLATE "C",
    created_at_ms bigint NOT NULL CHECK (created_at_ms >= 0),
    updated_at_ms bigint NOT NULL CHECK (updated_at_ms >= created_at_ms),
    applied_at_ms bigint,
    PRIMARY KEY (tenant_id, translation_id),
    UNIQUE (tenant_id, subscription_id, revision),
    UNIQUE (tenant_id, budget_command_id),
    FOREIGN KEY (tenant_id, subscription_id)
        REFERENCES oly_cell.entitlement_subscriptions(tenant_id, subscription_id)
        ON DELETE RESTRICT,
    CHECK (
        (status = 'pending' AND budget_entry_id IS NULL AND error_code IS NULL
            AND applied_at_ms IS NULL)
        OR (status = 'applied' AND budget_entry_id IS NOT NULL AND error_code IS NULL
            AND applied_at_ms IS NOT NULL AND applied_at_ms >= created_at_ms
            AND applied_at_ms <= updated_at_ms)
        OR (status = 'blocked' AND budget_entry_id IS NULL AND error_code IS NOT NULL
            AND error_code ~ '^[a-z0-9_.]{1,96}$' AND applied_at_ms IS NULL)
    )
);
COMMENT ON TABLE oly_cell.entitlement_translations IS
    'Translation intent/evidence keyed by subscription revision: immutable identity and '
    'budget command id; status-only progress (pending/blocked/applied). Applied is '
    'terminal; blocked may be reset to pending for retry.';
CREATE INDEX entitlement_translations_status_idx
    ON oly_cell.entitlement_translations (tenant_id, status, translation_id);

CREATE TABLE oly_cell.entitlement_commands (
    tenant_id oly_cell.id16 NOT NULL,
    command_id oly_cell.id16 NOT NULL,
    actor_id oly_cell.id16 NOT NULL,
    action text COLLATE "C" NOT NULL
        CHECK (action IN ('entitlement.subscribe', 'entitlement.upgrade',
                          'entitlement.downgrade', 'entitlement.cancel')),
    request_digest oly_cell.digest32 NOT NULL,
    subscription_id oly_cell.id16 NOT NULL,
    translation_id oly_cell.id16 NOT NULL,
    created_at_ms bigint NOT NULL CHECK (created_at_ms >= 0),
    PRIMARY KEY (tenant_id, command_id),
    FOREIGN KEY (tenant_id, subscription_id)
        REFERENCES oly_cell.entitlement_subscriptions(tenant_id, subscription_id)
        ON DELETE RESTRICT
);
COMMENT ON TABLE oly_cell.entitlement_commands IS
    'Immutable idempotent entitlement command receipts: (tenant, command) -> committed '
    'subscription and translation. UPDATE/DELETE/TRUNCATE are rejected.';

-- Subscription guard: identity immutability, monotone revision, legal lifecycle and
-- progress only through the next applied translation.
CREATE FUNCTION oly_cell.guard_entitlement_subscription() RETURNS trigger
LANGUAGE plpgsql AS $$
DECLARE
    translation_status text;
BEGIN
    IF TG_OP = 'DELETE' THEN
        RAISE EXCEPTION 'entitlement.subscription_delete_denied';
    END IF;
    IF TG_OP = 'INSERT' THEN
        IF NEW.state <> 'active' OR NEW.revision <> 1 OR NEW.applied_revision <> 0 THEN
            RAISE EXCEPTION 'entitlement.subscription_initial_invalid';
        END IF;
        RETURN NEW;
    END IF;
    IF (NEW.tenant_id, NEW.subscription_id, NEW.unit, NEW.subscriber_id, NEW.created_at_ms)
       IS DISTINCT FROM
       (OLD.tenant_id, OLD.subscription_id, OLD.unit, OLD.subscriber_id, OLD.created_at_ms) THEN
        RAISE EXCEPTION 'entitlement.subscription_immutable';
    END IF;
    IF NEW.revision = OLD.revision THEN
        IF NEW.applied_revision <> OLD.applied_revision + 1
           OR NEW.applied_revision > NEW.revision
           OR (NEW.plan_id, NEW.grant_amount, NEW.period_no, NEW.state, NEW.updated_at_ms)
              IS DISTINCT FROM
              (OLD.plan_id, OLD.grant_amount, OLD.period_no, OLD.state, OLD.updated_at_ms) THEN
            RAISE EXCEPTION 'entitlement.subscription_progress_invalid';
        END IF;
        SELECT t.status INTO translation_status
            FROM oly_cell.entitlement_translations t
            WHERE t.tenant_id = NEW.tenant_id
              AND t.subscription_id = NEW.subscription_id
              AND t.revision = NEW.applied_revision;
        IF NOT FOUND OR translation_status <> 'applied' THEN
            RAISE EXCEPTION 'entitlement.subscription_progress_invalid';
        END IF;
        RETURN NEW;
    END IF;
    IF NEW.revision <> OLD.revision + 1 THEN
        RAISE EXCEPTION 'entitlement.subscription_revision_invalid';
    END IF;
    IF NEW.applied_revision <> OLD.applied_revision THEN
        RAISE EXCEPTION 'entitlement.subscription_progress_invalid';
    END IF;
    IF NEW.updated_at_ms < OLD.updated_at_ms THEN
        RAISE EXCEPTION 'entitlement.subscription_timestamp_invalid';
    END IF;
    IF NOT ((OLD.state = 'active' AND NEW.state IN ('active', 'cancelled'))
            OR (OLD.state = 'cancelled' AND NEW.state = 'active')) THEN
        RAISE EXCEPTION 'entitlement.subscription_transition_invalid';
    END IF;
    IF NEW.state = 'cancelled'
       AND (NEW.plan_id, NEW.grant_amount, NEW.period_no)
           IS DISTINCT FROM (OLD.plan_id, OLD.grant_amount, OLD.period_no) THEN
        RAISE EXCEPTION 'entitlement.subscription_immutable';
    END IF;
    IF OLD.state = 'active' AND NEW.state = 'active'
       AND (NEW.grant_amount = OLD.grant_amount OR NEW.period_no <> OLD.period_no) THEN
        RAISE EXCEPTION 'entitlement.subscription_immutable';
    END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER entitlement_subscriptions_guard
    BEFORE INSERT OR UPDATE OR DELETE ON oly_cell.entitlement_subscriptions
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_entitlement_subscription();

-- Translation guard: immutable identity, additive status machine with ordering check.
CREATE FUNCTION oly_cell.guard_entitlement_translation() RETURNS trigger
LANGUAGE plpgsql AS $$
DECLARE
    sub_revision bigint;
    sub_applied bigint;
    sub_unit text;
BEGIN
    IF TG_OP = 'DELETE' THEN
        RAISE EXCEPTION 'entitlement.translation_delete_denied';
    END IF;
    IF TG_OP = 'INSERT' THEN
        IF NEW.status <> 'pending' OR NEW.budget_entry_id IS NOT NULL
           OR NEW.error_code IS NOT NULL OR NEW.applied_at_ms IS NOT NULL THEN
            RAISE EXCEPTION 'entitlement.translation_initial_invalid';
        END IF;
        SELECT s.revision, s.unit INTO sub_revision, sub_unit
            FROM oly_cell.entitlement_subscriptions s
            WHERE s.tenant_id = NEW.tenant_id
              AND s.subscription_id = NEW.subscription_id;
        IF NOT FOUND THEN
            RAISE EXCEPTION 'entitlement.subscription_not_found';
        END IF;
        IF NEW.revision <> sub_revision OR NEW.unit <> sub_unit THEN
            RAISE EXCEPTION 'entitlement.translation_state_conflict';
        END IF;
        RETURN NEW;
    END IF;
    IF (NEW.tenant_id, NEW.translation_id, NEW.unit, NEW.subscription_id, NEW.revision,
        NEW.action, NEW.amount, NEW.period_no, NEW.actor_id, NEW.command_id,
        NEW.request_digest, NEW.budget_command_id, NEW.created_at_ms)
       IS DISTINCT FROM
       (OLD.tenant_id, OLD.translation_id, OLD.unit, OLD.subscription_id, OLD.revision,
        OLD.action, OLD.amount, OLD.period_no, OLD.actor_id, OLD.command_id,
        OLD.request_digest, OLD.budget_command_id, OLD.created_at_ms) THEN
        RAISE EXCEPTION 'entitlement.translation_immutable';
    END IF;
    IF OLD.status = 'applied' THEN
        RAISE EXCEPTION 'entitlement.translation_immutable';
    END IF;
    IF NEW.updated_at_ms < OLD.updated_at_ms THEN
        RAISE EXCEPTION 'entitlement.translation_timestamp_invalid';
    END IF;
    IF NEW.status = 'pending' THEN
        IF OLD.status <> 'blocked' OR NEW.error_code IS NOT NULL
           OR NEW.budget_entry_id IS NOT NULL OR NEW.applied_at_ms IS NOT NULL THEN
            RAISE EXCEPTION 'entitlement.translation_transition_invalid';
        END IF;
        RETURN NEW;
    END IF;
    IF NEW.status = 'applied' THEN
        SELECT s.revision, s.applied_revision INTO sub_revision, sub_applied
            FROM oly_cell.entitlement_subscriptions s
            WHERE s.tenant_id = NEW.tenant_id
              AND s.subscription_id = NEW.subscription_id
            FOR SHARE;
        IF NOT FOUND THEN
            RAISE EXCEPTION 'entitlement.subscription_not_found';
        END IF;
        IF NEW.revision <> sub_applied + 1 OR NEW.revision > sub_revision THEN
            RAISE EXCEPTION 'entitlement.translation_order_invalid';
        END IF;
        RETURN NEW;
    END IF;
    IF NEW.status = 'blocked' AND OLD.status = 'pending' THEN
        RETURN NEW;
    END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER entitlement_translations_guard
    BEFORE INSERT OR UPDATE OR DELETE ON oly_cell.entitlement_translations
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_entitlement_translation();

-- Append-only command receipts.
CREATE FUNCTION oly_cell.guard_entitlement_append_only() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    RAISE EXCEPTION 'entitlement.command_immutable';
END $$;
CREATE TRIGGER entitlement_commands_immutable
    BEFORE UPDATE OR DELETE ON oly_cell.entitlement_commands
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_entitlement_append_only();

-- TRUNCATE bypasses row triggers, so every entitlement table gets a statement guard.
CREATE FUNCTION oly_cell.guard_entitlement_truncate() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    RAISE EXCEPTION 'entitlement.truncate_denied';
END $$;
CREATE TRIGGER entitlement_subscriptions_no_truncate BEFORE TRUNCATE
    ON oly_cell.entitlement_subscriptions
    FOR EACH STATEMENT EXECUTE FUNCTION oly_cell.guard_entitlement_truncate();
CREATE TRIGGER entitlement_translations_no_truncate BEFORE TRUNCATE
    ON oly_cell.entitlement_translations
    FOR EACH STATEMENT EXECUTE FUNCTION oly_cell.guard_entitlement_truncate();
CREATE TRIGGER entitlement_commands_no_truncate BEFORE TRUNCATE
    ON oly_cell.entitlement_commands
    FOR EACH STATEMENT EXECUTE FUNCTION oly_cell.guard_entitlement_truncate();

INSERT INTO oly_cell.schema_migrations(version, candidate)
VALUES (24, '0024_entitlement');
COMMIT;
