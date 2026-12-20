-- Candidate migration 0025_entitlement_roles, PostgreSQL 17+.
--
-- Subscription-driven world role projection. A subscription may bind one world role
-- (`role_world_id`, `role_name`, both NULL or both set) that its subscriber holds while
-- the subscription is active. The binding carries no permission bits: the named world
-- role policy stays authoritative in `world_roles`. Activation (subscribe or
-- reactivation) appends one immutable-identity `grant_role` translation with a
-- deterministic grant id; cancellation appends one `revoke_role` translation referencing
-- the grant of the latest `grant_role` translation. The entitlement ledger never mutates
-- world rows: the reconciler issues world grant/revoke commands with fresh command keys
-- per attempt, converging on the deterministic grant id, so retries and ambiguous
-- COMMITs remain at-most-once in effect.
--
-- Additive only: migrations 0001-0024 and existing entitlement rows are untouched;
-- existing subscriptions keep NULL role columns and produce no role translations.
BEGIN;
DO $$ BEGIN
    IF NOT EXISTS (SELECT 1 FROM oly_cell.schema_migrations WHERE version=24
                   AND candidate='0024_entitlement') THEN
        RAISE EXCEPTION 'entitlement roles require migration 24';
    END IF;
END $$;

ALTER TABLE oly_cell.entitlement_subscriptions
    ADD COLUMN role_world_id oly_cell.id16,
    ADD COLUMN role_name text COLLATE "C";
ALTER TABLE oly_cell.entitlement_subscriptions
    ADD CONSTRAINT entitlement_subscriptions_role_binding_check CHECK (
        (role_world_id IS NULL AND role_name IS NULL)
        OR (role_world_id IS NOT NULL AND role_name IS NOT NULL
            AND role_name ~ '^[a-z][a-z0-9_.-]{0,63}$' AND role_name <> 'owner')
    );
COMMENT ON COLUMN oly_cell.entitlement_subscriptions.role_world_id IS
    'Optional bound world for the subscription role entitlement; NULL with role_name.';
COMMENT ON COLUMN oly_cell.entitlement_subscriptions.role_name IS
    'Optional bound world role name (not reserved owner); NULL with role_world_id.';

-- Subscription guard (replaced): same identity/revision/progress rules plus binding
-- immutability across upgrade/downgrade/cancel; only reactivation (cancelled -> active)
-- may set, replace or clear the role binding.
CREATE OR REPLACE FUNCTION oly_cell.guard_entitlement_subscription() RETURNS trigger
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
        IF (NEW.role_world_id, NEW.role_name)
           IS DISTINCT FROM (OLD.role_world_id, OLD.role_name) THEN
            RAISE EXCEPTION 'entitlement.subscription_immutable';
        END IF;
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
    IF NEW.state = 'cancelled'
       AND (NEW.role_world_id, NEW.role_name)
           IS DISTINCT FROM (OLD.role_world_id, OLD.role_name) THEN
        RAISE EXCEPTION 'entitlement.subscription_immutable';
    END IF;
    IF OLD.state = 'active' AND NEW.state = 'active'
       AND (NEW.role_world_id, NEW.role_name)
           IS DISTINCT FROM (OLD.role_world_id, OLD.role_name) THEN
        RAISE EXCEPTION 'entitlement.subscription_immutable';
    END IF;
    RETURN NEW;
END $$;

CREATE TABLE oly_cell.entitlement_role_translations (
    tenant_id oly_cell.id16 NOT NULL,
    role_translation_id oly_cell.id16 NOT NULL,
    unit text COLLATE "C" NOT NULL
        CHECK (unit ~ '^[a-z0-9][a-z0-9_.-]{0,63}$'),
    subscription_id oly_cell.id16 NOT NULL,
    revision bigint NOT NULL CHECK (revision > 0),
    action text COLLATE "C" NOT NULL CHECK (action IN ('grant_role', 'revoke_role')),
    world_id oly_cell.id16 NOT NULL,
    role_name text COLLATE "C" NOT NULL
        CHECK (role_name ~ '^[a-z][a-z0-9_.-]{0,63}$' AND role_name <> 'owner'),
    principal_id oly_cell.id16 NOT NULL,
    grant_id oly_cell.id16 NOT NULL,
    actor_id oly_cell.id16 NOT NULL,
    command_id oly_cell.id16 NOT NULL,
    request_digest oly_cell.digest32 NOT NULL,
    status text COLLATE "C" NOT NULL DEFAULT 'pending'
        CHECK (status IN ('pending', 'applied', 'blocked')),
    error_code text COLLATE "C",
    created_at_ms bigint NOT NULL CHECK (created_at_ms >= 0),
    updated_at_ms bigint NOT NULL CHECK (updated_at_ms >= created_at_ms),
    applied_at_ms bigint,
    PRIMARY KEY (tenant_id, role_translation_id),
    UNIQUE (tenant_id, subscription_id, revision),
    FOREIGN KEY (tenant_id, subscription_id)
        REFERENCES oly_cell.entitlement_subscriptions(tenant_id, subscription_id)
        ON DELETE RESTRICT,
    CHECK (
        (status = 'pending' AND error_code IS NULL AND applied_at_ms IS NULL)
        OR (status = 'applied' AND error_code IS NULL AND applied_at_ms IS NOT NULL
            AND applied_at_ms >= created_at_ms AND applied_at_ms <= updated_at_ms)
        OR (status = 'blocked' AND error_code IS NOT NULL
            AND error_code ~ '^[a-z0-9_.]{1,96}$' AND applied_at_ms IS NULL)
    )
);
COMMENT ON TABLE oly_cell.entitlement_role_translations IS
    'Role projection ledger keyed by subscription commercial revision: immutable identity, '
    'deterministic world grant id and status-only progress (pending/blocked/applied). '
    'Applied is terminal; blocked may reset to pending for retry. No DELETE/TRUNCATE.';
CREATE UNIQUE INDEX entitlement_role_translations_grant_uniq
    ON oly_cell.entitlement_role_translations (tenant_id, grant_id)
    WHERE action = 'grant_role';
CREATE INDEX entitlement_role_translations_status_idx
    ON oly_cell.entitlement_role_translations (tenant_id, status, role_translation_id);

-- Role translation guard: identity immutability, state/ordering consistency at insert,
-- monotone status machine with ordered application (a revoke waits for its grant and a
-- later activation waits for the prior revoke), no DELETE.
CREATE FUNCTION oly_cell.guard_entitlement_role_translation() RETURNS trigger
LANGUAGE plpgsql AS $$
DECLARE
    sub_revision bigint;
    sub_unit text;
    sub_state text;
    sub_subscriber oly_cell.id16;
    sub_world oly_cell.id16;
    sub_role text;
    latest_grant oly_cell.id16;
    latest_world oly_cell.id16;
    latest_role text;
BEGIN
    IF TG_OP = 'DELETE' THEN
        RAISE EXCEPTION 'entitlement.role_translation_delete_denied';
    END IF;
    IF TG_OP = 'INSERT' THEN
        IF NEW.status <> 'pending' OR NEW.error_code IS NOT NULL
           OR NEW.applied_at_ms IS NOT NULL THEN
            RAISE EXCEPTION 'entitlement.role_translation_initial_invalid';
        END IF;
        SELECT s.revision, s.unit, s.state, s.subscriber_id, s.role_world_id, s.role_name
            INTO sub_revision, sub_unit, sub_state, sub_subscriber, sub_world, sub_role
            FROM oly_cell.entitlement_subscriptions s
            WHERE s.tenant_id = NEW.tenant_id
              AND s.subscription_id = NEW.subscription_id;
        IF NOT FOUND THEN
            RAISE EXCEPTION 'entitlement.subscription_not_found';
        END IF;
        IF NEW.revision <> sub_revision OR NEW.unit <> sub_unit
           OR NEW.principal_id <> sub_subscriber
           OR sub_world IS NULL OR NEW.world_id <> sub_world
           OR NEW.role_name <> sub_role THEN
            RAISE EXCEPTION 'entitlement.role_translation_state_conflict';
        END IF;
        IF NEW.action = 'grant_role' THEN
            IF sub_state <> 'active' THEN
                RAISE EXCEPTION 'entitlement.role_translation_state_conflict';
            END IF;
            RETURN NEW;
        END IF;
        IF sub_state <> 'cancelled' THEN
            RAISE EXCEPTION 'entitlement.role_translation_state_conflict';
        END IF;
        SELECT t.grant_id, t.world_id, t.role_name
            INTO latest_grant, latest_world, latest_role
            FROM oly_cell.entitlement_role_translations t
            WHERE t.tenant_id = NEW.tenant_id
              AND t.subscription_id = NEW.subscription_id
              AND t.action = 'grant_role'
            ORDER BY t.revision DESC LIMIT 1;
        IF NOT FOUND OR NEW.grant_id <> latest_grant
           OR NEW.world_id <> latest_world OR NEW.role_name <> latest_role THEN
            RAISE EXCEPTION 'entitlement.role_translation_state_conflict';
        END IF;
        RETURN NEW;
    END IF;
    IF (NEW.tenant_id, NEW.role_translation_id, NEW.unit, NEW.subscription_id, NEW.revision,
        NEW.action, NEW.world_id, NEW.role_name, NEW.principal_id, NEW.grant_id,
        NEW.actor_id, NEW.command_id, NEW.request_digest, NEW.created_at_ms)
       IS DISTINCT FROM
       (OLD.tenant_id, OLD.role_translation_id, OLD.unit, OLD.subscription_id, OLD.revision,
        OLD.action, OLD.world_id, OLD.role_name, OLD.principal_id, OLD.grant_id,
        OLD.actor_id, OLD.command_id, OLD.request_digest, OLD.created_at_ms) THEN
        RAISE EXCEPTION 'entitlement.role_translation_immutable';
    END IF;
    IF OLD.status = 'applied' THEN
        RAISE EXCEPTION 'entitlement.role_translation_immutable';
    END IF;
    IF NEW.updated_at_ms < OLD.updated_at_ms THEN
        RAISE EXCEPTION 'entitlement.role_translation_timestamp_invalid';
    END IF;
    IF NEW.status = 'pending' THEN
        IF OLD.status <> 'blocked' OR NEW.error_code IS NOT NULL
           OR NEW.applied_at_ms IS NOT NULL THEN
            RAISE EXCEPTION 'entitlement.role_translation_transition_invalid';
        END IF;
        RETURN NEW;
    END IF;
    IF NEW.status = 'applied' THEN
        IF EXISTS (
            SELECT 1 FROM oly_cell.entitlement_role_translations t
            WHERE t.tenant_id = NEW.tenant_id
              AND t.subscription_id = NEW.subscription_id
              AND t.revision < NEW.revision
              AND t.status <> 'applied') THEN
            RAISE EXCEPTION 'entitlement.role_translation_order_invalid';
        END IF;
        RETURN NEW;
    END IF;
    IF NEW.status = 'blocked' AND OLD.status = 'pending' THEN
        RETURN NEW;
    END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER entitlement_role_translations_guard
    BEFORE INSERT OR UPDATE OR DELETE ON oly_cell.entitlement_role_translations
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_entitlement_role_translation();

-- TRUNCATE bypasses row triggers, so the role projection table gets a statement guard.
CREATE FUNCTION oly_cell.guard_entitlement_role_truncate() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    RAISE EXCEPTION 'entitlement.truncate_denied';
END $$;
CREATE TRIGGER entitlement_role_translations_no_truncate BEFORE TRUNCATE
    ON oly_cell.entitlement_role_translations
    FOR EACH STATEMENT EXECUTE FUNCTION oly_cell.guard_entitlement_role_truncate();

INSERT INTO oly_cell.schema_migrations(version, candidate)
VALUES (25, '0025_entitlement_roles');
COMMIT;
