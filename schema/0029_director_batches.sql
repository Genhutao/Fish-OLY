-- Candidate migration 0029_director_batches, PostgreSQL 17+.
--
-- F5+++++ world-level batch director control. One signed batch command applies the
-- same bounded control action (pause / resume / step) to an explicit, unique, sorted
-- set of at most 32 sessions of one world inside a single transaction. Every target
-- session still mutates its existing director head with the existing state machine and
-- receives a deterministic per-session command id; the batch itself keeps one immutable
-- receipt plus one immutable per-session outcome row (full post-mutation state snapshot)
-- for audit and exact replay. World lifecycle/perm_director, session existence/seals,
-- state-transition legality and a failed COMMIT semantics stay authoritative in the
-- existing store transaction. The batch tables never mutate injections, recalls,
-- turns, cursors, memory translations or timeline heads.
--
-- `director_batches` is an immutable receipt keyed by (tenant, command); a replayed
-- command returns the original batch and item snapshots. `director_batch_items` is
-- append-only, one row per canonical ordinal (0..session_count-1); DELETE/UPDATE and
-- TRUNCATE are rejected, and deferred completeness triggers require the committed batch
-- to have exactly session_count items. Additive only; requires migration 28.
BEGIN;

DO $migration$
BEGIN
    IF NOT EXISTS (SELECT 1 FROM oly_cell.schema_migrations WHERE version = 28
                   AND candidate = '0028_director_memory') THEN
        RAISE EXCEPTION 'director batches require migration 28';
    END IF;
END $migration$;

CREATE TABLE oly_cell.director_batches (
    tenant_id oly_cell.id16 NOT NULL,
    batch_id oly_cell.id16 NOT NULL,
    world_id oly_cell.id16 NOT NULL,
    actor_id oly_cell.id16 NOT NULL,
    action text COLLATE "C" NOT NULL
        CHECK (action IN ('pause', 'resume', 'step')),
    mode text COLLATE "C",
    step_count integer,
    command_id oly_cell.id16 NOT NULL,
    request_digest oly_cell.digest32 NOT NULL,
    session_count integer NOT NULL CHECK (session_count BETWEEN 1 AND 32),
    created_at_ms bigint NOT NULL CHECK (created_at_ms >= 0),
    PRIMARY KEY (tenant_id, batch_id),
    UNIQUE (tenant_id, command_id),
    FOREIGN KEY (tenant_id, world_id)
        REFERENCES oly_cell.worlds(tenant_id, world_id) ON DELETE RESTRICT,
    CHECK (
        (action = 'pause' AND mode IN ('paused_autonomy', 'paused_full')
            AND step_count IS NULL)
        OR (action = 'resume' AND mode IS NULL AND step_count IS NULL)
        OR (action = 'step' AND mode IS NULL
            AND step_count BETWEEN 1 AND 16)
    )
);
COMMENT ON TABLE oly_cell.director_batches IS
    'Immutable world-level director batch command receipts: one bounded action over an '
    'explicit sorted session set, deterministic batch_id, canonical request digest and '
    'session_count. UPDATE/DELETE/TRUNCATE are rejected.';

CREATE TABLE oly_cell.director_batch_items (
    tenant_id oly_cell.id16 NOT NULL,
    batch_id oly_cell.id16 NOT NULL,
    ordinal integer NOT NULL CHECK (ordinal >= 0),
    world_id oly_cell.id16 NOT NULL,
    session_id oly_cell.id16 NOT NULL,
    command_id oly_cell.id16 NOT NULL,
    mode text COLLATE "C" NOT NULL
        CHECK (mode IN ('running', 'paused_autonomy', 'paused_full')),
    rate_q16 integer NOT NULL CHECK (rate_q16 BETWEEN 16384 AND 1048576),
    steps_issued bigint NOT NULL CHECK (steps_issued >= 0),
    injections_total bigint NOT NULL CHECK (injections_total >= 0),
    recalls_total bigint NOT NULL CHECK (recalls_total >= 0),
    revision bigint NOT NULL CHECK (revision > 0),
    created_at_ms bigint NOT NULL CHECK (created_at_ms >= 0),
    updated_at_ms bigint NOT NULL CHECK (updated_at_ms >= created_at_ms),
    PRIMARY KEY (tenant_id, batch_id, ordinal),
    UNIQUE (tenant_id, batch_id, session_id),
    UNIQUE (tenant_id, command_id),
    FOREIGN KEY (tenant_id, batch_id)
        REFERENCES oly_cell.director_batches(tenant_id, batch_id) ON DELETE RESTRICT,
    FOREIGN KEY (tenant_id, world_id)
        REFERENCES oly_cell.worlds(tenant_id, world_id) ON DELETE RESTRICT,
    FOREIGN KEY (tenant_id, world_id, session_id)
        REFERENCES oly_cell.lineage_sessions(tenant_id, world_id, session_id)
        ON DELETE RESTRICT
);
COMMENT ON TABLE oly_cell.director_batch_items IS
    'Immutable per-session batch outcomes ordered by canonical ordinal: deterministic '
    'per-session command id plus the full post-mutation director state snapshot. '
    'UPDATE/DELETE/TRUNCATE are rejected and deferred guards require every batch to '
    'commit exactly session_count items.';
CREATE INDEX director_batches_world_idx
    ON oly_cell.director_batches (tenant_id, world_id, batch_id);

-- Batch row guard: insert-only receipt with shaped action fields. UPDATE/DELETE are
-- rejected; the deferred completeness trigger verifies item cardinality at COMMIT.
CREATE FUNCTION oly_cell.guard_director_batch() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    IF TG_OP = 'DELETE' THEN
        RAISE EXCEPTION 'director.batch_delete_denied';
    END IF;
    IF TG_OP = 'UPDATE' THEN
        RAISE EXCEPTION 'director.batch_immutable';
    END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER director_batches_guard
    BEFORE INSERT OR UPDATE OR DELETE ON oly_cell.director_batches
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_director_batch();

-- Item guard: append-only outcome row; its parent batch must exist in the same world,
-- the ordinal must fit the batch bound and the post-mutation mode must be consistent
-- with the batch action.
CREATE FUNCTION oly_cell.guard_director_batch_item() RETURNS trigger
LANGUAGE plpgsql AS $$
DECLARE
    b_action text;
    b_mode text;
    b_step integer;
    b_world oly_cell.id16;
    b_count integer;
BEGIN
    IF TG_OP = 'DELETE' THEN
        RAISE EXCEPTION 'director.batch_item_delete_denied';
    END IF;
    IF TG_OP = 'UPDATE' THEN
        RAISE EXCEPTION 'director.batch_item_immutable';
    END IF;
    SELECT action, mode, step_count, world_id, session_count
      INTO b_action, b_mode, b_step, b_world, b_count
      FROM oly_cell.director_batches
     WHERE tenant_id = NEW.tenant_id AND batch_id = NEW.batch_id;
    IF NOT FOUND THEN
        RAISE EXCEPTION 'director.batch_incomplete';
    END IF;
    IF b_world <> NEW.world_id OR NEW.ordinal >= b_count THEN
        RAISE EXCEPTION 'director.batch_item_invalid';
    END IF;
    IF b_action = 'pause' AND NEW.mode IS DISTINCT FROM b_mode THEN
        RAISE EXCEPTION 'director.batch_item_invalid';
    END IF;
    IF b_action = 'resume' AND NEW.mode <> 'running' THEN
        RAISE EXCEPTION 'director.batch_item_invalid';
    END IF;
    IF b_action = 'step' AND (NEW.mode NOT IN ('paused_autonomy', 'paused_full')
                              OR NEW.steps_issued < b_step) THEN
        RAISE EXCEPTION 'director.batch_item_invalid';
    END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER director_batch_items_guard
    BEFORE INSERT OR UPDATE OR DELETE ON oly_cell.director_batch_items
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_director_batch_item();

-- Deferred completeness: at COMMIT a batch must carry exactly session_count items.
-- Declared on both tables so an empty batch and a short item list are both rejected.
CREATE FUNCTION oly_cell.guard_director_batch_complete() RETURNS trigger
LANGUAGE plpgsql AS $$
DECLARE
    expected integer;
    actual integer;
BEGIN
    IF TG_TABLE_NAME = 'director_batches' THEN
        SELECT count(*) INTO actual FROM oly_cell.director_batch_items
         WHERE tenant_id = NEW.tenant_id AND batch_id = NEW.batch_id;
        IF actual <> NEW.session_count THEN
            RAISE EXCEPTION 'director.batch_incomplete';
        END IF;
    ELSE
        SELECT session_count INTO expected FROM oly_cell.director_batches
         WHERE tenant_id = NEW.tenant_id AND batch_id = NEW.batch_id;
        IF NOT FOUND THEN
            RAISE EXCEPTION 'director.batch_incomplete';
        END IF;
        SELECT count(*) INTO actual FROM oly_cell.director_batch_items
         WHERE tenant_id = NEW.tenant_id AND batch_id = NEW.batch_id;
        IF actual <> expected THEN
            RAISE EXCEPTION 'director.batch_incomplete';
        END IF;
    END IF;
    RETURN NULL;
END $$;
CREATE CONSTRAINT TRIGGER director_batches_complete
    AFTER INSERT ON oly_cell.director_batches
    DEFERRABLE INITIALLY DEFERRED
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_director_batch_complete();
CREATE CONSTRAINT TRIGGER director_batch_items_complete
    AFTER INSERT ON oly_cell.director_batch_items
    DEFERRABLE INITIALLY DEFERRED
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_director_batch_complete();

-- TRUNCATE bypasses row triggers, so both tables get a statement guard.
CREATE FUNCTION oly_cell.guard_director_batch_truncate() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    IF TG_TABLE_NAME = 'director_batches' THEN
        RAISE EXCEPTION 'director.batch_truncate_denied';
    END IF;
    RAISE EXCEPTION 'director.batch_item_truncate_denied';
END $$;
CREATE TRIGGER director_batches_no_truncate
    BEFORE TRUNCATE ON oly_cell.director_batches
    FOR EACH STATEMENT EXECUTE FUNCTION oly_cell.guard_director_batch_truncate();
CREATE TRIGGER director_batch_items_no_truncate
    BEFORE TRUNCATE ON oly_cell.director_batch_items
    FOR EACH STATEMENT EXECUTE FUNCTION oly_cell.guard_director_batch_truncate();

INSERT INTO oly_cell.schema_migrations(version, candidate)
VALUES (29, '0029_director_batches');
COMMIT;
