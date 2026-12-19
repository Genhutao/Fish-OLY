-- Candidate migration 0023_director, PostgreSQL 17+.
--
-- Persistent director control plane over F5 timeline sessions. Authority is split into:
--   * `director_states` mutable per-(tenant, world, session) head. A session without a
--     row is canonically running at the default rate with zero counters and revision 0;
--     the first mutation inserts revision 1. Mode transitions only allow running ->
--     paused_autonomy|paused_full, paused_autonomy -> paused_full, and any paused mode
--     -> running. Rate is fixed-point Q16.16 in [16384, 1048576] (0.25..16). Counters
--     and revision are monotone; writes on a sealed session are rejected.
--   * `director_injections` immutable narration/ambient directives with a per-session
--     1-based sequence and bounded UTF-8 body (<= 16384 bytes).
--   * `director_recalls` immutable mark-only retractions keyed by (scope, session,
--     target_seq); target_seq must already be committed by the timeline head and a
--     target can be recalled at most once. Recalls never delete facts or rewind seq.
--   * `director_commands` immutable idempotent command receipts; a same-command/
--     same-digest retry replays the committed outcome without repeating effects.
-- Triggers backstop direct SQL: immutable rows/receipts, append-only tables, monotone
-- state revision/counters, legal mode transitions, sealed-session write rejection,
-- committed recall targets and a TRUNCATE guard on every table. Additive only:
-- migrations 0001-0022 and existing rows are untouched.
BEGIN;
DO $$ BEGIN
    IF NOT EXISTS (SELECT 1 FROM oly_cell.schema_migrations WHERE version=22
                   AND candidate='0022_budget_transfer') THEN
        RAISE EXCEPTION 'director requires migration 22';
    END IF;
END $$;

CREATE TABLE oly_cell.director_states (
    tenant_id oly_cell.id16 NOT NULL,
    world_id oly_cell.id16 NOT NULL,
    session_id oly_cell.id16 NOT NULL,
    mode text COLLATE "C" NOT NULL DEFAULT 'running'
        CHECK (mode IN ('running', 'paused_autonomy', 'paused_full')),
    rate_q16 integer NOT NULL DEFAULT 65536 CHECK (rate_q16 BETWEEN 16384 AND 1048576),
    steps_issued bigint NOT NULL DEFAULT 0 CHECK (steps_issued >= 0),
    injections_total bigint NOT NULL DEFAULT 0 CHECK (injections_total >= 0),
    recalls_total bigint NOT NULL DEFAULT 0 CHECK (recalls_total >= 0),
    revision bigint NOT NULL DEFAULT 1 CHECK (revision > 0),
    created_at_ms bigint NOT NULL CHECK (created_at_ms >= 0),
    updated_at_ms bigint NOT NULL CHECK (updated_at_ms >= created_at_ms),
    PRIMARY KEY (tenant_id, world_id, session_id),
    FOREIGN KEY (tenant_id, world_id, session_id)
        REFERENCES oly_cell.lineage_sessions(tenant_id, world_id, session_id)
        ON DELETE RESTRICT
);
COMMENT ON TABLE oly_cell.director_states IS
    'Persistent director head per timeline session: mode/rate/cumulative counters '
    'revisioned monotonically; first mutation creates revision 1; sealed sessions reject '
    'all writes and rows are never deleted.';

CREATE TABLE oly_cell.director_injections (
    tenant_id oly_cell.id16 NOT NULL,
    world_id oly_cell.id16 NOT NULL,
    session_id oly_cell.id16 NOT NULL,
    injection_seq bigint NOT NULL CHECK (injection_seq > 0),
    injection_id oly_cell.id16 NOT NULL,
    kind text COLLATE "C" NOT NULL CHECK (kind IN ('narration', 'ambient')),
    body text COLLATE "C" NOT NULL
        CHECK (octet_length(body) BETWEEN 1 AND 16384),
    actor_id oly_cell.id16 NOT NULL,
    command_id oly_cell.id16 NOT NULL,
    request_digest oly_cell.digest32 NOT NULL,
    created_at_ms bigint NOT NULL CHECK (created_at_ms >= 0),
    PRIMARY KEY (tenant_id, world_id, session_id, injection_seq),
    UNIQUE (tenant_id, world_id, injection_id),
    FOREIGN KEY (tenant_id, world_id, session_id)
        REFERENCES oly_cell.lineage_sessions(tenant_id, world_id, session_id)
        ON DELETE RESTRICT
);
COMMENT ON TABLE oly_cell.director_injections IS
    'Immutable director narration/ambient injections ordered by per-session seq. '
    'UPDATE/DELETE/TRUNCATE are rejected; inserts on sealed sessions are rejected.';

CREATE TABLE oly_cell.director_recalls (
    tenant_id oly_cell.id16 NOT NULL,
    world_id oly_cell.id16 NOT NULL,
    session_id oly_cell.id16 NOT NULL,
    target_seq bigint NOT NULL CHECK (target_seq >= 0),
    recall_id oly_cell.id16 NOT NULL,
    reason text COLLATE "C" NOT NULL DEFAULT ''
        CHECK (octet_length(reason) <= 256 AND reason ~ '^[ -~]*$'),
    actor_id oly_cell.id16 NOT NULL,
    command_id oly_cell.id16 NOT NULL,
    request_digest oly_cell.digest32 NOT NULL,
    created_at_ms bigint NOT NULL CHECK (created_at_ms >= 0),
    PRIMARY KEY (tenant_id, world_id, session_id, target_seq),
    UNIQUE (tenant_id, world_id, recall_id),
    FOREIGN KEY (tenant_id, world_id, session_id)
        REFERENCES oly_cell.lineage_sessions(tenant_id, world_id, session_id)
        ON DELETE RESTRICT
);
COMMENT ON TABLE oly_cell.director_recalls IS
    'Immutable mark-only director recalls keyed by committed target sequence. A target '
    'is recalled once; facts are never deleted or rewound.';

CREATE TABLE oly_cell.director_commands (
    tenant_id oly_cell.id16 NOT NULL,
    command_id oly_cell.id16 NOT NULL,
    world_id oly_cell.id16 NOT NULL,
    session_id oly_cell.id16 NOT NULL,
    actor_id oly_cell.id16 NOT NULL,
    action text COLLATE "C" NOT NULL CHECK (length(action) > 0),
    request_digest oly_cell.digest32 NOT NULL,
    result_kind text COLLATE "C" NOT NULL
        CHECK (result_kind IN ('state', 'injection', 'recall')),
    result_id oly_cell.id16,
    created_at_ms bigint NOT NULL CHECK (created_at_ms >= 0),
    PRIMARY KEY (tenant_id, command_id),
    CHECK ((result_kind = 'state' AND result_id IS NULL)
        OR (result_kind IN ('injection', 'recall') AND result_id IS NOT NULL)),
    FOREIGN KEY (tenant_id, world_id, session_id)
        REFERENCES oly_cell.lineage_sessions(tenant_id, world_id, session_id)
        ON DELETE RESTRICT
);
COMMENT ON TABLE oly_cell.director_commands IS
    'Immutable idempotent director command receipts (tenant, command) -> committed '
    'outcome kind/id. UPDATE/DELETE/TRUNCATE are rejected.';

-- Director state guard: session existence/active seal, revision monotonicity, legal
-- mode transitions and monotone counters. Direct SQL can never jump revisions, rewind
-- counters or de-escalate paused_full back to paused_autonomy.
CREATE FUNCTION oly_cell.guard_director_state() RETURNS trigger
LANGUAGE plpgsql AS $$
DECLARE
    node oly_cell.lineage_sessions%ROWTYPE;
BEGIN
    IF TG_OP = 'DELETE' THEN
        RAISE EXCEPTION 'director.state_delete_denied';
    END IF;
    SELECT * INTO node FROM oly_cell.lineage_sessions
        WHERE tenant_id = NEW.tenant_id
          AND world_id = NEW.world_id
          AND session_id = NEW.session_id;
    IF NOT FOUND THEN
        RAISE EXCEPTION 'director.session_not_found';
    END IF;
    IF node.sealed_at_ms IS NOT NULL THEN
        RAISE EXCEPTION 'director.session_sealed';
    END IF;
    IF TG_OP = 'INSERT' THEN
        IF NEW.revision <> 1 THEN
            RAISE EXCEPTION 'director.state_revision_invalid';
        END IF;
        RETURN NEW;
    END IF;
    IF (NEW.tenant_id, NEW.world_id, NEW.session_id, NEW.created_at_ms)
       IS DISTINCT FROM
       (OLD.tenant_id, OLD.world_id, OLD.session_id, OLD.created_at_ms) THEN
        RAISE EXCEPTION 'director.state_immutable';
    END IF;
    IF NEW.revision <> OLD.revision + 1 THEN
        RAISE EXCEPTION 'director.state_revision_invalid';
    END IF;
    IF NEW.updated_at_ms < OLD.updated_at_ms THEN
        RAISE EXCEPTION 'director.state_timestamp_invalid';
    END IF;
    IF NEW.mode IS DISTINCT FROM OLD.mode AND NOT (
        (OLD.mode = 'running' AND NEW.mode IN ('paused_autonomy', 'paused_full'))
        OR (OLD.mode = 'paused_autonomy' AND NEW.mode IN ('paused_full', 'running'))
        OR (OLD.mode = 'paused_full' AND NEW.mode = 'running')) THEN
        RAISE EXCEPTION 'director.state_transition_invalid';
    END IF;
    IF NEW.steps_issued < OLD.steps_issued
       OR NEW.injections_total < OLD.injections_total
       OR NEW.recalls_total < OLD.recalls_total THEN
        RAISE EXCEPTION 'director.state_counter_invalid';
    END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER director_states_guard
    BEFORE INSERT OR UPDATE OR DELETE ON oly_cell.director_states
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_director_state();

-- Injection insert guard: session must exist and stay unsealed ---------------------
CREATE FUNCTION oly_cell.guard_director_injection_insert() RETURNS trigger
LANGUAGE plpgsql AS $$
DECLARE
    node oly_cell.lineage_sessions%ROWTYPE;
BEGIN
    SELECT * INTO node FROM oly_cell.lineage_sessions
        WHERE tenant_id = NEW.tenant_id
          AND world_id = NEW.world_id
          AND session_id = NEW.session_id;
    IF NOT FOUND THEN
        RAISE EXCEPTION 'director.session_not_found';
    END IF;
    IF node.sealed_at_ms IS NOT NULL THEN
        RAISE EXCEPTION 'director.session_sealed';
    END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER director_injections_insert_guard
    BEFORE INSERT ON oly_cell.director_injections
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_director_injection_insert();

-- Recall insert guard: session unsealed and target already committed ---------------
CREATE FUNCTION oly_cell.guard_director_recall_insert() RETURNS trigger
LANGUAGE plpgsql AS $$
DECLARE
    node oly_cell.lineage_sessions%ROWTYPE;
BEGIN
    SELECT * INTO node FROM oly_cell.lineage_sessions
        WHERE tenant_id = NEW.tenant_id
          AND world_id = NEW.world_id
          AND session_id = NEW.session_id;
    IF NOT FOUND THEN
        RAISE EXCEPTION 'director.session_not_found';
    END IF;
    IF node.sealed_at_ms IS NOT NULL THEN
        RAISE EXCEPTION 'director.session_sealed';
    END IF;
    IF NEW.target_seq > node.committed_seq THEN
        RAISE EXCEPTION 'director.target_not_committed';
    END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER director_recalls_insert_guard
    BEFORE INSERT ON oly_cell.director_recalls
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_director_recall_insert();

-- Append-only evidence tables: injections, recalls and command receipts -------------
CREATE FUNCTION oly_cell.guard_director_append_only() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    IF TG_TABLE_NAME = 'director_injections' THEN
        RAISE EXCEPTION 'director.injection_immutable';
    ELSIF TG_TABLE_NAME = 'director_recalls' THEN
        RAISE EXCEPTION 'director.recall_immutable';
    END IF;
    RAISE EXCEPTION 'director.command_immutable';
END $$;
CREATE TRIGGER director_injections_immutable
    BEFORE UPDATE OR DELETE ON oly_cell.director_injections
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_director_append_only();
CREATE TRIGGER director_recalls_immutable
    BEFORE UPDATE OR DELETE ON oly_cell.director_recalls
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_director_append_only();
CREATE TRIGGER director_commands_immutable
    BEFORE UPDATE OR DELETE ON oly_cell.director_commands
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_director_append_only();

-- TRUNCATE bypasses row triggers, so every director table gets a statement guard ------
CREATE FUNCTION oly_cell.guard_director_truncate() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    RAISE EXCEPTION 'director.truncate_denied';
END $$;
CREATE TRIGGER director_states_no_truncate BEFORE TRUNCATE
    ON oly_cell.director_states
    FOR EACH STATEMENT EXECUTE FUNCTION oly_cell.guard_director_truncate();
CREATE TRIGGER director_injections_no_truncate BEFORE TRUNCATE
    ON oly_cell.director_injections
    FOR EACH STATEMENT EXECUTE FUNCTION oly_cell.guard_director_truncate();
CREATE TRIGGER director_recalls_no_truncate BEFORE TRUNCATE
    ON oly_cell.director_recalls
    FOR EACH STATEMENT EXECUTE FUNCTION oly_cell.guard_director_truncate();
CREATE TRIGGER director_commands_no_truncate BEFORE TRUNCATE
    ON oly_cell.director_commands
    FOR EACH STATEMENT EXECUTE FUNCTION oly_cell.guard_director_truncate();

INSERT INTO oly_cell.schema_migrations(version, candidate)
VALUES (23, '0023_director');
COMMIT;
