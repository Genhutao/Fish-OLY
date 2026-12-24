-- Candidate migration 0036_director_autonomy, PostgreSQL 17+.
--
-- F5++++++ autonomy executor run state: one mutable head per (tenant, world, session)
-- that records which immutable turn intent the runtime executor is currently working
-- through, which bounded step of that turn is active and the fresh command identity it
-- reserved for the step's pure-text model task. The receipt for that command (fact,
-- terminal state, committed stream head) stays in the Cell authority; this row only
-- holds the executor's optimistic CAS checkpoint so a restart resumes the same step
-- with the same command instead of minting a second model request.
--
-- Atomicity and bounds:
--   * the head is only written through optimistic revision CAS (revision = previous + 1);
--     identity columns and created_at are immutable and DELETE/TRUNCATE are rejected;
--   * an idle head has no active turn and no step fields; an active head binds one turn
--     (1..16 granted turns), an active step strictly below that count, and a step shape
--     consistent with its state ('none' has no command yet and counts failed attempts so
--     far; 'submitted' has a reserved command and no error; 'failed' has both a command,
--     a positive attempt count and a bounded printable error code, and parks the turn);
--   * the head never mutates timeline committed_seq, turns, cursors or facts.
-- Additive only: migrations 0001-0035 and existing rows are untouched.
BEGIN;

DO $migration$
BEGIN
    IF NOT EXISTS (SELECT 1 FROM oly_cell.schema_migrations WHERE version = 35) THEN
        RAISE EXCEPTION 'director autonomy requires migration 35';
    END IF;
END $migration$;

CREATE TABLE oly_cell.director_autonomy_runs (
    tenant_id oly_cell.id16 NOT NULL,
    world_id oly_cell.id16 NOT NULL,
    session_id oly_cell.id16 NOT NULL,
    active_turn_id oly_cell.id16,
    active_turn_seq bigint NOT NULL DEFAULT 0 CHECK (active_turn_seq >= 0),
    active_turn_created_at_ms bigint NOT NULL DEFAULT 0 CHECK (active_turn_created_at_ms >= 0),
    active_turn_turns integer NOT NULL DEFAULT 0 CHECK (active_turn_turns BETWEEN 0 AND 16),
    active_turn_injection_watermark bigint NOT NULL DEFAULT 0
        CHECK (active_turn_injection_watermark >= 0),
    active_step integer NOT NULL DEFAULT 0 CHECK (active_step BETWEEN 0 AND 16),
    step_attempts integer NOT NULL DEFAULT 0 CHECK (step_attempts BETWEEN 0 AND 8),
    step_state text COLLATE "C" NOT NULL DEFAULT 'none'
        CHECK (step_state IN ('none', 'submitted', 'failed')),
    step_command oly_cell.id16,
    step_error text COLLATE "C" NOT NULL DEFAULT ''
        CHECK (octet_length(step_error) <= 128 AND step_error ~ '^[ -~]*$'),
    revision bigint NOT NULL DEFAULT 1 CHECK (revision > 0),
    created_at_ms bigint NOT NULL CHECK (created_at_ms >= 0),
    updated_at_ms bigint NOT NULL CHECK (updated_at_ms >= created_at_ms),
    PRIMARY KEY (tenant_id, world_id, session_id),
    FOREIGN KEY (tenant_id, world_id, session_id)
        REFERENCES oly_cell.lineage_sessions(tenant_id, world_id, session_id)
        ON DELETE RESTRICT,
    CHECK (
        (active_turn_id IS NULL
         AND active_turn_seq = 0
         AND active_turn_created_at_ms = 0
         AND active_turn_turns = 0
         AND active_turn_injection_watermark = 0
         AND active_step = 0
         AND step_attempts = 0
         AND step_state = 'none'
         AND step_command IS NULL
         AND step_error = '')
        OR
        (active_turn_id IS NOT NULL
         AND active_turn_seq > 0
         AND active_turn_turns BETWEEN 1 AND 16
         AND active_step < active_turn_turns
         AND ((step_state = 'none' AND step_command IS NULL AND step_error = '')
              OR (step_state = 'submitted' AND step_command IS NOT NULL AND step_error = '')
              OR (step_state = 'failed' AND step_attempts > 0
                  AND step_command IS NOT NULL AND step_error <> '')))
    )
);
COMMENT ON TABLE oly_cell.director_autonomy_runs IS
    'F5++++++ mutable autonomy executor checkpoint per director session: the active turn '
    'intent, bounded step progress and reserved step command identity of one runtime '
    'executor pass. Optimistic revision CAS; never deletes or truncates.';

CREATE FUNCTION oly_cell.guard_director_autonomy_run() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    IF TG_OP = 'DELETE' THEN
        RAISE EXCEPTION 'director.autonomy_delete_denied';
    END IF;
    IF NEW.tenant_id <> OLD.tenant_id OR NEW.world_id <> OLD.world_id OR
       NEW.session_id <> OLD.session_id OR NEW.created_at_ms <> OLD.created_at_ms THEN
        RAISE EXCEPTION 'director.autonomy_identity_immutable';
    END IF;
    IF NEW.revision <> OLD.revision + 1 THEN
        RAISE EXCEPTION 'director.autonomy_revision_invalid';
    END IF;
    IF NEW.updated_at_ms < OLD.updated_at_ms THEN
        RAISE EXCEPTION 'director.autonomy_time_regressed';
    END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER director_autonomy_runs_guard
    BEFORE UPDATE OR DELETE ON oly_cell.director_autonomy_runs
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_director_autonomy_run();

CREATE FUNCTION oly_cell.guard_director_autonomy_truncate() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    RAISE EXCEPTION 'director.autonomy_truncate_denied';
END $$;
CREATE TRIGGER director_autonomy_runs_no_truncate BEFORE TRUNCATE
    ON oly_cell.director_autonomy_runs
    FOR EACH STATEMENT EXECUTE FUNCTION oly_cell.guard_director_autonomy_truncate();

INSERT INTO oly_cell.schema_migrations(version, candidate)
VALUES (36, '0036_director_autonomy');
COMMIT;
