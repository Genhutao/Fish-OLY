-- Candidate migration 0033_memory_forget, PostgreSQL 17+.
-- F3 scoped memory retention and irreversible forget policy. Retention policy
-- revisions are append-only per exact MemoryScope; a memory whose latest
-- candidate revision is older than the active retention window exits recall
-- while its authority rows stay intact. An explicit forget row is an
-- irreversible terminal marker: frozen authority rows remain as audit evidence
-- without being rewritten or deleted, derived projection rows are removed and
-- all later writes to the memory are rejected. Additive only: existing memory
-- authority, heads, receipts and projections keep their shape and content.
BEGIN;
DO $$ BEGIN
    IF NOT EXISTS (SELECT 1 FROM oly_cell.schema_migrations WHERE version=32
                   AND candidate='0032_timeline_retention') THEN
        RAISE EXCEPTION 'memory forget requires migration 32';
    END IF;
END $$;

-- Immutable scope retention policy revisions. retention_ms 0 disables automatic
-- expiry; otherwise 100ms..10y bounds how long the latest candidate revision
-- stays in daily context after its recorded_at_ms (judged by database time).
-- The latest revision is authoritative; earlier revisions stay as audit history.
CREATE TABLE oly_cell.memory_scope_retention_policies (
    tenant_id oly_cell.id16 NOT NULL,
    world_id oly_cell.id16 NOT NULL,
    owner_id oly_cell.id16 NOT NULL,
    persona_id oly_cell.id16 NOT NULL,
    session_id oly_cell.id16 NOT NULL,
    revision bigint NOT NULL CHECK (revision > 0),
    retention_ms bigint NOT NULL
        CHECK (retention_ms = 0 OR retention_ms BETWEEN 100 AND 315360000000),
    actor_id oly_cell.id16 NOT NULL,
    command_id oly_cell.id16 NOT NULL,
    digest_version integer NOT NULL CHECK (digest_version > 0),
    digest_hash oly_cell.digest32 NOT NULL,
    created_at_ms bigint NOT NULL CHECK (created_at_ms >= 0),
    PRIMARY KEY (tenant_id, world_id, owner_id, persona_id, session_id, revision),
    UNIQUE (tenant_id, world_id, owner_id, persona_id, session_id, command_id)
);

-- Irreversible forget marker per (scope, memory). One row per memory is terminal:
-- command_id is unique within the scope so the same command retries replay the
-- original evidence, and the foreign key binds it to the existing head so a
-- forgotten memory can never disappear from authority history.
CREATE TABLE oly_cell.memory_forgets (
    tenant_id oly_cell.id16 NOT NULL,
    world_id oly_cell.id16 NOT NULL,
    owner_id oly_cell.id16 NOT NULL,
    persona_id oly_cell.id16 NOT NULL,
    session_id oly_cell.id16 NOT NULL,
    memory_id oly_cell.id16 NOT NULL,
    reason text COLLATE "C" NOT NULL DEFAULT ''
        CHECK (octet_length(reason) <= 200 AND reason !~ '[[:cntrl:]]'),
    actor_id oly_cell.id16 NOT NULL,
    command_id oly_cell.id16 NOT NULL,
    digest_version integer NOT NULL CHECK (digest_version > 0),
    digest_hash oly_cell.digest32 NOT NULL,
    forgotten_at_ms bigint NOT NULL CHECK (forgotten_at_ms >= 0),
    PRIMARY KEY (tenant_id, world_id, owner_id, persona_id, session_id, memory_id),
    UNIQUE (tenant_id, world_id, owner_id, persona_id, session_id, command_id),
    FOREIGN KEY (tenant_id, world_id, owner_id, persona_id, session_id, memory_id)
        REFERENCES oly_cell.memory_heads
            (tenant_id, world_id, owner_id, persona_id, session_id, memory_id)
        ON DELETE RESTRICT
);

-- Policy revisions and forget markers are append-only evidence: never updated
-- or deleted. TRUNCATE bypasses row triggers and is rejected through the
-- existing F3 memory guard.
CREATE FUNCTION oly_cell.guard_memory_forget_immutable() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    RAISE EXCEPTION 'memory.forget_immutable';
END $$;
CREATE TRIGGER memory_forgets_immutable
    BEFORE UPDATE OR DELETE ON oly_cell.memory_forgets
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_memory_forget_immutable();
CREATE TRIGGER memory_forgets_no_truncate
    BEFORE TRUNCATE ON oly_cell.memory_forgets
    FOR EACH STATEMENT EXECUTE FUNCTION oly_cell.guard_memory_truncate();

CREATE FUNCTION oly_cell.guard_memory_retention_policy_immutable() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    RAISE EXCEPTION 'memory.retention_policy_immutable';
END $$;
CREATE TRIGGER memory_scope_retention_policies_immutable
    BEFORE UPDATE OR DELETE ON oly_cell.memory_scope_retention_policies
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_memory_retention_policy_immutable();
CREATE TRIGGER memory_scope_retention_policies_no_truncate
    BEFORE TRUNCATE ON oly_cell.memory_scope_retention_policies
    FOR EACH STATEMENT EXECUTE FUNCTION oly_cell.guard_memory_truncate();

-- A forgotten memory is terminal: candidate revisions, overlay operations,
-- legacy bindings and head pointers can never be inserted or advanced again.
-- This backstops the store even under direct SQL.
CREATE FUNCTION oly_cell.guard_memory_not_forgotten() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    IF EXISTS (SELECT 1 FROM oly_cell.memory_forgets f
                WHERE f.tenant_id = NEW.tenant_id
                  AND f.world_id = NEW.world_id
                  AND f.owner_id = NEW.owner_id
                  AND f.persona_id = NEW.persona_id
                  AND f.session_id = NEW.session_id
                  AND f.memory_id = NEW.memory_id) THEN
        RAISE EXCEPTION 'memory.forgotten_terminal';
    END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER memory_revisions_not_forgotten
    BEFORE INSERT ON oly_cell.memory_revisions
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_memory_not_forgotten();
CREATE TRIGGER memory_overlays_not_forgotten
    BEFORE INSERT ON oly_cell.memory_overlays
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_memory_not_forgotten();
CREATE TRIGGER memory_legacy_bindings_not_forgotten
    BEFORE INSERT ON oly_cell.memory_legacy_bindings
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_memory_not_forgotten();
CREATE TRIGGER memory_heads_not_forgotten
    BEFORE INSERT OR UPDATE ON oly_cell.memory_heads
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_memory_not_forgotten();

INSERT INTO oly_cell.schema_migrations(version, candidate)
VALUES (33, '0033_memory_forget');
COMMIT;
