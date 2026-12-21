-- Candidate migration 0028_director_memory, PostgreSQL 17+.
--
-- F5++++ director injection -> F3 memory materialization ledger. Every committed
-- director injection is an immutable episode of the session; this migration records
-- one immutable-identity translation row per injection in the same transaction that
-- inserts the injection. The row names the deterministic memory id and deterministic
-- memory command id that reconcile the injection into a scoped F3 memory candidate
-- revision. Reconciliation (`apply`) is not a Cell command: it walks pending rows in
-- translation-id order, issues the deterministic memory command through the existing
-- memory authority and records applied/blocked evidence. Memory remains the single
-- candidate authority; this ledger never writes memory rows itself and never mutates
-- the injection, timeline head or facts.
--
-- Status only moves pending -> applied | blocked and blocked -> pending (retry) |
-- applied. Applied is terminal. Identity columns are immutable; DELETE and TRUNCATE
-- are rejected. `director_injections` (0023) and every earlier migration are
-- untouched. Additive only; requires migration 27.
BEGIN;

DO $migration$
BEGIN
    IF NOT EXISTS (SELECT 1 FROM oly_cell.schema_migrations WHERE version = 27
                   AND candidate = '0027_director_consumption') THEN
        RAISE EXCEPTION 'director memory requires migration 27';
    END IF;
END $migration$;

CREATE TABLE oly_cell.director_memory_translations (
    tenant_id oly_cell.id16 NOT NULL,
    world_id oly_cell.id16 NOT NULL,
    session_id oly_cell.id16 NOT NULL,
    injection_seq bigint NOT NULL CHECK (injection_seq > 0),
    translation_id oly_cell.id16 NOT NULL,
    injection_id oly_cell.id16 NOT NULL,
    memory_id oly_cell.id16 NOT NULL,
    owner_id oly_cell.id16 NOT NULL,
    kind text COLLATE "C" NOT NULL CHECK (kind IN ('narration', 'ambient')),
    command_id oly_cell.id16 NOT NULL,
    request_digest oly_cell.digest32 NOT NULL,
    memory_command_id oly_cell.id16 NOT NULL,
    status text COLLATE "C" NOT NULL DEFAULT 'pending'
        CHECK (status IN ('pending', 'applied', 'blocked')),
    candidate_revision bigint
        CHECK (candidate_revision IS NULL OR candidate_revision > 0),
    error_code text COLLATE "C",
    created_at_ms bigint NOT NULL CHECK (created_at_ms >= 0),
    updated_at_ms bigint NOT NULL CHECK (updated_at_ms >= created_at_ms),
    applied_at_ms bigint,
    PRIMARY KEY (tenant_id, translation_id),
    UNIQUE (tenant_id, world_id, session_id, injection_seq),
    UNIQUE (tenant_id, memory_id),
    FOREIGN KEY (tenant_id, world_id, session_id, injection_seq)
        REFERENCES oly_cell.director_injections(tenant_id, world_id, session_id,
                                               injection_seq)
        ON DELETE RESTRICT,
    FOREIGN KEY (tenant_id, world_id, session_id)
        REFERENCES oly_cell.lineage_sessions(tenant_id, world_id, session_id)
        ON DELETE RESTRICT,
    CHECK (
        (status = 'pending' AND candidate_revision IS NULL AND error_code IS NULL
            AND applied_at_ms IS NULL)
        OR (status = 'applied' AND candidate_revision IS NOT NULL AND error_code IS NULL
            AND applied_at_ms IS NOT NULL AND applied_at_ms >= created_at_ms
            AND applied_at_ms <= updated_at_ms)
        OR (status = 'blocked' AND candidate_revision IS NULL AND error_code IS NOT NULL
            AND error_code ~ '^[a-z0-9_.]{1,96}$' AND applied_at_ms IS NULL)
    )
);
COMMENT ON TABLE oly_cell.director_memory_translations IS
    'Injection -> memory materialization ledger: one immutable-identity row per '
    'committed director injection with deterministic memory id and memory command id. '
    'Status is pending/applied/blocked (applied terminal, blocked retryable); evidence '
    'columns only advance through legal guards; rows are never deleted or truncated.';
CREATE INDEX director_memory_translations_status_idx
    ON oly_cell.director_memory_translations (tenant_id, status, translation_id);
CREATE INDEX director_memory_translations_session_idx
    ON oly_cell.director_memory_translations (tenant_id, world_id, session_id,
                                              translation_id);

-- Row guard: pending-only inserts, immutable identity/evidence columns, legal
-- transitions, monotone timestamps and no DELETE. The CHECK constraint already pins
-- the per-status evidence shape; the trigger pins the transitions and rejects any
-- rewrite of an applied row.
CREATE FUNCTION oly_cell.guard_director_memory_translation() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    IF TG_OP = 'DELETE' THEN
        RAISE EXCEPTION 'director.memory_translation_delete_denied';
    END IF;
    IF TG_OP = 'INSERT' THEN
        IF NEW.status <> 'pending' THEN
            RAISE EXCEPTION 'director.memory_translation_initial_invalid';
        END IF;
        RETURN NEW;
    END IF;
    IF (NEW.tenant_id, NEW.world_id, NEW.session_id, NEW.injection_seq,
        NEW.translation_id, NEW.injection_id, NEW.memory_id, NEW.owner_id,
        NEW.kind, NEW.command_id, NEW.request_digest, NEW.memory_command_id,
        NEW.created_at_ms)
       IS DISTINCT FROM
       (OLD.tenant_id, OLD.world_id, OLD.session_id, OLD.injection_seq,
        OLD.translation_id, OLD.injection_id, OLD.memory_id, OLD.owner_id,
        OLD.kind, OLD.command_id, OLD.request_digest, OLD.memory_command_id,
        OLD.created_at_ms) THEN
        RAISE EXCEPTION 'director.memory_translation_immutable';
    END IF;
    IF OLD.status = 'applied' THEN
        RAISE EXCEPTION 'director.memory_translation_applied_terminal';
    END IF;
    IF NEW.updated_at_ms < OLD.updated_at_ms THEN
        RAISE EXCEPTION 'director.memory_translation_timestamp_invalid';
    END IF;
    IF NOT ((OLD.status = 'pending' AND NEW.status IN ('applied', 'blocked'))
            OR (OLD.status = 'blocked' AND NEW.status IN ('pending', 'applied'))) THEN
        RAISE EXCEPTION 'director.memory_translation_transition_invalid';
    END IF;
    IF NEW.status = 'pending'
       AND (NEW.error_code IS NOT NULL OR NEW.candidate_revision IS NOT NULL
            OR NEW.applied_at_ms IS NOT NULL) THEN
        RAISE EXCEPTION 'director.memory_translation_transition_invalid';
    END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER director_memory_translations_guard
    BEFORE INSERT OR UPDATE OR DELETE ON oly_cell.director_memory_translations
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_director_memory_translation();

-- TRUNCATE bypasses row triggers, so the new table gets a statement guard.
CREATE FUNCTION oly_cell.guard_director_memory_truncate() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    RAISE EXCEPTION 'director.memory_translation_truncate_denied';
END $$;
CREATE TRIGGER director_memory_translations_no_truncate
    BEFORE TRUNCATE ON oly_cell.director_memory_translations
    FOR EACH STATEMENT EXECUTE FUNCTION oly_cell.guard_director_memory_truncate();

INSERT INTO oly_cell.schema_migrations(version, candidate)
VALUES (28, '0028_director_memory');
COMMIT;
