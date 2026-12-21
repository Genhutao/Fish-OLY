-- Candidate migration 0027_director_consumption, PostgreSQL 17+.
--
-- F5+++ director consumption cursor. The runtime executor consumes two append-only
-- ledgers per session: director turns (0026) and director injections (0023). It records
-- how far it got in one mutable cursor row: `turn_seq` is the last consumed turn,
-- `injection_seq` the last delivered injection (both start at 0, i.e. nothing consumed).
-- The cursor only ever moves forward, never past the ledgers, and every accepted ack
-- writes an immutable receipt holding the effect that command established, so a retry
-- of the same command replays instead of advancing the cursor twice. Nothing here
-- mutates the timeline committed_seq, deletes a fact or consumes an injection.
--
-- `director_injection_recalls` binds a recall to one injection. F5+ recalls are marks on
-- committed timeline prefix positions; injections are not timeline positions, so a
-- position recall can never identify an injection. This table is the explicit binding:
-- a recalled injection is excluded from pending delivery whether or not it was consumed.
--
-- This migration ONLY ADDS objects and requires migration 26. The 0023/0026 tables,
-- constraints and triggers are not modified.
BEGIN;

DO $migration$
BEGIN
    IF NOT EXISTS (SELECT 1 FROM oly_cell.schema_migrations WHERE version = 26) THEN
        RAISE EXCEPTION 'director consumption requires migration 26';
    END IF;
END $migration$;

-- Mutable per-session consumption head. A session without a row is canonically at
-- (0, 0) with revision 0; reads never materialize it and the first ack inserts
-- revision 1. Watermarks never decrease and never exceed the ledgers' latest sequence.
CREATE TABLE oly_cell.director_cursors (
    tenant_id oly_cell.id16 NOT NULL,
    world_id oly_cell.id16 NOT NULL,
    session_id oly_cell.id16 NOT NULL,
    turn_seq bigint NOT NULL DEFAULT 0 CHECK (turn_seq >= 0),
    injection_seq bigint NOT NULL DEFAULT 0 CHECK (injection_seq >= 0),
    revision bigint NOT NULL DEFAULT 1 CHECK (revision > 0),
    created_at_ms bigint NOT NULL CHECK (created_at_ms >= 0),
    updated_at_ms bigint NOT NULL CHECK (updated_at_ms >= created_at_ms),
    PRIMARY KEY (tenant_id, world_id, session_id),
    FOREIGN KEY (tenant_id, world_id, session_id)
        REFERENCES oly_cell.lineage_sessions(tenant_id, world_id, session_id)
        ON DELETE RESTRICT
);
COMMENT ON TABLE oly_cell.director_cursors IS
    'Mutable director consumption head per timeline session: last consumed turn and last '
    'delivered injection sequence, revisioned monotonically. First ack creates revision 1; '
    'watermarks never rewind or pass the ledgers; sealed sessions reject writes; rows are '
    'never deleted.';

-- Cursor guard: session existence/seal, strict forward motion inside the ledgers and
-- monotone revision. Direct SQL can never rewind a watermark, skip a revision or
-- acknowledge a turn/injection that does not exist.
CREATE FUNCTION oly_cell.guard_director_cursor() RETURNS trigger
LANGUAGE plpgsql AS $$
DECLARE
    node oly_cell.lineage_sessions%ROWTYPE;
    latest_turn bigint;
    latest_injection bigint;
BEGIN
    IF TG_OP = 'DELETE' THEN
        RAISE EXCEPTION 'director.cursor_delete_denied';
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
            RAISE EXCEPTION 'director.cursor_revision_invalid';
        END IF;
    ELSE
        IF (NEW.tenant_id, NEW.world_id, NEW.session_id, NEW.created_at_ms)
           IS DISTINCT FROM
           (OLD.tenant_id, OLD.world_id, OLD.session_id, OLD.created_at_ms) THEN
            RAISE EXCEPTION 'director.cursor_immutable';
        END IF;
        IF NEW.revision <> OLD.revision + 1 THEN
            RAISE EXCEPTION 'director.cursor_revision_invalid';
        END IF;
        IF NEW.updated_at_ms < OLD.updated_at_ms THEN
            RAISE EXCEPTION 'director.cursor_timestamp_invalid';
        END IF;
        IF NEW.turn_seq < OLD.turn_seq OR NEW.injection_seq < OLD.injection_seq THEN
            RAISE EXCEPTION 'director.cursor_rewind';
        END IF;
        IF NEW.turn_seq = OLD.turn_seq AND NEW.injection_seq = OLD.injection_seq THEN
            RAISE EXCEPTION 'director.cursor_not_advanced';
        END IF;
    END IF;
    SELECT COALESCE(MAX(t.turn_seq), 0) INTO latest_turn
        FROM oly_cell.director_turns t
        WHERE t.tenant_id = NEW.tenant_id
          AND t.world_id = NEW.world_id
          AND t.session_id = NEW.session_id;
    SELECT COALESCE(MAX(i.injection_seq), 0) INTO latest_injection
        FROM oly_cell.director_injections i
        WHERE i.tenant_id = NEW.tenant_id
          AND i.world_id = NEW.world_id
          AND i.session_id = NEW.session_id;
    IF NEW.turn_seq > latest_turn OR NEW.injection_seq > latest_injection THEN
        RAISE EXCEPTION 'director.cursor_beyond_ledger';
    END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER director_cursors_guard
    BEFORE INSERT OR UPDATE OR DELETE ON oly_cell.director_cursors
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_director_cursor();

-- Immutable idempotent ack receipts. Separate from director_commands (0023) and
-- director_turn_commands (0026) so neither historical constraint is rewritten. The row
-- carries the effect the command established: the resulting watermarks and the cursor
-- revision right after that ack.
CREATE TABLE oly_cell.director_cursor_commands (
    tenant_id oly_cell.id16 NOT NULL,
    command_id oly_cell.id16 NOT NULL,
    world_id oly_cell.id16 NOT NULL,
    session_id oly_cell.id16 NOT NULL,
    actor_id oly_cell.id16 NOT NULL,
    action text COLLATE "C" NOT NULL CHECK (action = 'director.ack'),
    request_digest oly_cell.digest32 NOT NULL,
    turn_seq bigint NOT NULL CHECK (turn_seq >= 0),
    injection_seq bigint NOT NULL CHECK (injection_seq >= 0),
    cursor_revision bigint NOT NULL CHECK (cursor_revision > 0),
    created_at_ms bigint NOT NULL CHECK (created_at_ms >= 0),
    PRIMARY KEY (tenant_id, command_id),
    FOREIGN KEY (tenant_id, world_id, session_id)
        REFERENCES oly_cell.lineage_sessions(tenant_id, world_id, session_id)
        ON DELETE RESTRICT
);
COMMENT ON TABLE oly_cell.director_cursor_commands IS
    'Immutable idempotent director ack receipts (tenant, command) -> the watermarks and '
    'cursor revision that ack established. UPDATE/DELETE/TRUNCATE are rejected.';

-- Explicit recall binding for one injection. One injection is recalled at most once and
-- must exist (enforced by the insert guard: a foreign key onto the 0023 table is
-- deliberately avoided so nothing is added to that historical table). The recall takes
-- effect on delivery immediately: a pending read never returns a recalled injection.
CREATE TABLE oly_cell.director_injection_recalls (
    tenant_id oly_cell.id16 NOT NULL,
    world_id oly_cell.id16 NOT NULL,
    session_id oly_cell.id16 NOT NULL,
    injection_seq bigint NOT NULL CHECK (injection_seq > 0),
    recall_id oly_cell.id16 NOT NULL,
    reason text COLLATE "C" NOT NULL DEFAULT ''
        CHECK (octet_length(reason) <= 256 AND reason ~ '^[ -~]*$'),
    actor_id oly_cell.id16 NOT NULL,
    command_id oly_cell.id16 NOT NULL,
    request_digest oly_cell.digest32 NOT NULL,
    created_at_ms bigint NOT NULL CHECK (created_at_ms >= 0),
    PRIMARY KEY (tenant_id, world_id, session_id, injection_seq),
    UNIQUE (tenant_id, world_id, recall_id),
    FOREIGN KEY (tenant_id, world_id, session_id)
        REFERENCES oly_cell.lineage_sessions(tenant_id, world_id, session_id)
        ON DELETE RESTRICT
);
COMMENT ON TABLE oly_cell.director_injection_recalls IS
    'Immutable director recalls bound to one injection. Pending reads exclude a recalled '
    'injection whether or not it was consumed; UPDATE/DELETE/TRUNCATE are rejected and '
    'inserts on sealed sessions or for missing injections are rejected.';

-- Injection recall insert guard: the session must exist and stay unsealed, and the
-- targeted injection must exist in that same session. Injections are immutable, so the
-- existence probe can never race a deletion.
CREATE FUNCTION oly_cell.guard_director_injection_recall_insert() RETURNS trigger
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
    IF NOT EXISTS (SELECT 1 FROM oly_cell.director_injections i
        WHERE i.tenant_id = NEW.tenant_id
          AND i.world_id = NEW.world_id
          AND i.session_id = NEW.session_id
          AND i.injection_seq = NEW.injection_seq) THEN
        RAISE EXCEPTION 'director.injection_not_found';
    END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER director_injection_recalls_insert_guard
    BEFORE INSERT ON oly_cell.director_injection_recalls
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_director_injection_recall_insert();

-- Append-only evidence: injection recalls and ack receipts ----------------------------
CREATE FUNCTION oly_cell.guard_director_consumption_append_only() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    IF TG_TABLE_NAME = 'director_injection_recalls' THEN
        RAISE EXCEPTION 'director.injection_recall_immutable';
    END IF;
    RAISE EXCEPTION 'director.cursor_command_immutable';
END $$;
CREATE TRIGGER director_injection_recalls_immutable
    BEFORE UPDATE OR DELETE ON oly_cell.director_injection_recalls
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_director_consumption_append_only();
CREATE TRIGGER director_cursor_commands_immutable
    BEFORE UPDATE OR DELETE ON oly_cell.director_cursor_commands
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_director_consumption_append_only();

-- TRUNCATE bypasses row triggers, so every new table gets a statement guard -----------
CREATE FUNCTION oly_cell.guard_director_consumption_truncate() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    RAISE EXCEPTION 'director.cursor_truncate_denied';
END $$;
CREATE TRIGGER director_cursors_no_truncate BEFORE TRUNCATE
    ON oly_cell.director_cursors
    FOR EACH STATEMENT EXECUTE FUNCTION oly_cell.guard_director_consumption_truncate();
CREATE TRIGGER director_cursor_commands_no_truncate BEFORE TRUNCATE
    ON oly_cell.director_cursor_commands
    FOR EACH STATEMENT EXECUTE FUNCTION oly_cell.guard_director_consumption_truncate();
CREATE TRIGGER director_injection_recalls_no_truncate BEFORE TRUNCATE
    ON oly_cell.director_injection_recalls
    FOR EACH STATEMENT EXECUTE FUNCTION oly_cell.guard_director_consumption_truncate();

INSERT INTO oly_cell.schema_migrations(version, candidate)
VALUES (27, '0027_director_consumption');
COMMIT;
