-- Candidate migration 0026_director_runtime, PostgreSQL 17+.
--
-- F5++ runtime turn ledger over the persistent director control plane. A director turn is
-- an immutable, deterministic intent snapshot produced when a bounded tick observes the
-- director state: it records how many autonomous beats the runtime should advance, the
-- carried Q16.16 fraction and the injection/recall watermarks visible at decision time.
-- Turns never mutate the timeline committed_seq or any fact; a separate runtime executor
-- consumes them. This migration ONLY ADDS objects and requires migration 25.
BEGIN;

DO $migration$
BEGIN
    IF NOT EXISTS (SELECT 1 FROM oly_cell.schema_migrations WHERE version = 25) THEN
        RAISE EXCEPTION 'director runtime requires migration 25';
    END IF;
END $migration$;

-- Immutable per-session turn ledger. `turn_seq` is a monotone per-session ordinal; the
-- deterministic turn_id is unique per tenant so a signed command maps to one row. CHECK
-- constraints keep every bounded field in range without trusting the adapter.
CREATE TABLE oly_cell.director_turns (
    tenant_id oly_cell.id16 NOT NULL,
    world_id oly_cell.id16 NOT NULL,
    session_id oly_cell.id16 NOT NULL,
    turn_seq bigint NOT NULL CHECK (turn_seq > 0 AND turn_seq <= 9223372036854775807),
    turn_id oly_cell.id16 NOT NULL,
    mode text COLLATE "C" NOT NULL
        CHECK (mode IN ('running', 'paused_autonomy', 'paused_full')),
    rate_q16 integer NOT NULL CHECK (rate_q16 BETWEEN 16384 AND 1048576),
    ticks integer NOT NULL CHECK (ticks BETWEEN 1 AND 16),
    turns integer NOT NULL CHECK (turns BETWEEN 0 AND 16),
    accumulator bigint NOT NULL CHECK (accumulator >= 0 AND accumulator < 65536),
    injection_watermark bigint NOT NULL CHECK (injection_watermark >= 0),
    recall_watermark bigint NOT NULL CHECK (recall_watermark >= 0),
    actor_id oly_cell.id16 NOT NULL,
    command_id oly_cell.id16 NOT NULL,
    request_digest oly_cell.digest32 NOT NULL,
    created_at_ms bigint NOT NULL CHECK (created_at_ms >= 0),
    PRIMARY KEY (tenant_id, world_id, session_id, turn_seq),
    UNIQUE (tenant_id, turn_id),
    FOREIGN KEY (tenant_id, world_id, session_id)
        REFERENCES oly_cell.lineage_sessions(tenant_id, world_id, session_id)
        ON DELETE RESTRICT
);
COMMENT ON TABLE oly_cell.director_turns IS
    'Immutable runtime turn intent ledger per director session. A tick appends one row '
    'with the bounded autonomy grant and watermark snapshot; UPDATE/DELETE/TRUNCATE are '
    'rejected and the timeline committed_seq is never modified.';

-- A paused decision must never grant autonomous turns.
CREATE FUNCTION oly_cell.guard_director_turn_state() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    IF TG_OP = 'DELETE' THEN
        RAISE EXCEPTION 'director.turn_delete_denied';
    END IF;
    IF NEW.mode <> 'running' AND NEW.turns <> 0 THEN
        RAISE EXCEPTION 'director.turn_paused_grant_invalid';
    END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER director_turns_state_guard
    BEFORE INSERT OR UPDATE OR DELETE ON oly_cell.director_turns
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_director_turn_state();

-- Idempotent command receipts for tick. Separate from director_commands (0023) so the
-- historical result_kind constraint is never rewritten; result_id is the turn_id.
CREATE TABLE oly_cell.director_turn_commands (
    tenant_id oly_cell.id16 NOT NULL,
    command_id oly_cell.id16 NOT NULL,
    world_id oly_cell.id16 NOT NULL,
    session_id oly_cell.id16 NOT NULL,
    actor_id oly_cell.id16 NOT NULL,
    action text COLLATE "C" NOT NULL CHECK (length(action) > 0),
    request_digest oly_cell.digest32 NOT NULL,
    turn_id oly_cell.id16 NOT NULL,
    turn_seq bigint NOT NULL CHECK (turn_seq > 0),
    created_at_ms bigint NOT NULL CHECK (created_at_ms >= 0),
    PRIMARY KEY (tenant_id, command_id),
    FOREIGN KEY (tenant_id, world_id, session_id)
        REFERENCES oly_cell.lineage_sessions(tenant_id, world_id, session_id)
        ON DELETE RESTRICT
);
COMMENT ON TABLE oly_cell.director_turn_commands IS
    'Immutable idempotent director tick receipts (tenant, command) -> committed turn id '
    'and sequence. UPDATE/DELETE/TRUNCATE are rejected.';

CREATE FUNCTION oly_cell.guard_director_turn_append_only() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    IF TG_TABLE_NAME = 'director_turns' THEN
        RAISE EXCEPTION 'director.turn_immutable';
    END IF;
    RAISE EXCEPTION 'director.turn_command_immutable';
END $$;
CREATE TRIGGER director_turns_immutable
    BEFORE UPDATE OR DELETE ON oly_cell.director_turns
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_director_turn_append_only();
CREATE TRIGGER director_turn_commands_immutable
    BEFORE UPDATE OR DELETE ON oly_cell.director_turn_commands
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_director_turn_append_only();

CREATE FUNCTION oly_cell.guard_director_turn_truncate() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    RAISE EXCEPTION 'director.turn_truncate_denied';
END $$;
CREATE TRIGGER director_turns_no_truncate BEFORE TRUNCATE
    ON oly_cell.director_turns
    FOR EACH STATEMENT EXECUTE FUNCTION oly_cell.guard_director_turn_truncate();
CREATE TRIGGER director_turn_commands_no_truncate BEFORE TRUNCATE
    ON oly_cell.director_turn_commands
    FOR EACH STATEMENT EXECUTE FUNCTION oly_cell.guard_director_turn_truncate();

INSERT INTO oly_cell.schema_migrations(version, candidate)
VALUES (26, '0026_director_runtime');
COMMIT;
