-- Candidate migration 0040_memory_contexts, PostgreSQL 17+.
--
-- RMContext immutable pinned recall context ledger. Two cooperating tables:
--   oly_cell.memory_contexts       immutable context header (binding_key unique per
--                                  tenant/world) with finite expiry timestamp.
--   oly_cell.memory_context_items  immutable pinned item rows (candidate_revision,
--                                  overlay_revision, share_grant_id and exact pinned
--                                  effective content) in deterministic ordinal order.
-- Triggers: UPDATE is always rejected (memory.context_immutable); DELETE is allowed
-- ONLY after expires_at_ms <= oly_cell.wall_ms() (garbage collection of expired
-- contexts, never arbitrary erasure of a live context); TRUNCATE is rejected.
-- Foreign key prevents orphan items; application GC deletes expired items first and
-- then the expired header inside one transaction.
BEGIN;

DO $$ BEGIN
    IF NOT EXISTS (SELECT 1 FROM oly_cell.schema_migrations WHERE version=39
                   AND candidate='0039_memory_embeddings') THEN
        RAISE EXCEPTION 'memory contexts requires migration 0039';
    END IF;
END $$;

CREATE TABLE oly_cell.memory_contexts (
    tenant_id oly_cell.id16 NOT NULL,
    world_id oly_cell.id16 NOT NULL,
    context_id oly_cell.id16 NOT NULL,
    binding_key bytea NOT NULL CHECK (octet_length(binding_key) = 32),
    policy_digest bytea NOT NULL CHECK (octet_length(policy_digest) = 32),
    context_digest bytea NOT NULL CHECK (octet_length(context_digest) = 32),
    session_id oly_cell.id16 NOT NULL,
    turn_seq bigint NOT NULL CHECK (turn_seq >= 0),
    requester_id oly_cell.id16 NOT NULL,
    recall_mode smallint NOT NULL CHECK (recall_mode BETWEEN 1 AND 3),
    origin smallint NOT NULL CHECK (origin BETWEEN 1 AND 2),
    policy_label text COLLATE "C" NOT NULL
        CHECK (octet_length(policy_label) <= 96),
    query_text text NOT NULL CHECK (octet_length(query_text) <= 16384),
    item_count integer NOT NULL CHECK (item_count BETWEEN 0 AND 64),
    created_at_ms bigint NOT NULL CHECK (created_at_ms >= 0),
    expires_at_ms bigint NOT NULL CHECK (expires_at_ms > created_at_ms),
    PRIMARY KEY (tenant_id, world_id, context_id),
    UNIQUE (tenant_id, world_id, binding_key)
);

CREATE INDEX memory_contexts_expiry_gc
    ON oly_cell.memory_contexts(tenant_id, expires_at_ms);

CREATE TABLE oly_cell.memory_context_items (
    tenant_id oly_cell.id16 NOT NULL,
    world_id oly_cell.id16 NOT NULL,
    context_id oly_cell.id16 NOT NULL,
    ordinal integer NOT NULL CHECK (ordinal BETWEEN 0 AND 63),
    owner_id oly_cell.id16 NOT NULL,
    persona_id oly_cell.id16 NOT NULL,
    session_id oly_cell.id16 NOT NULL,
    memory_id oly_cell.id16 NOT NULL,
    candidate_revision bigint NOT NULL CHECK (candidate_revision > 0),
    overlay_revision bigint NOT NULL CHECK (overlay_revision >= 0),
    share_grant_id oly_cell.id16 NULL,
    content text NOT NULL CHECK (octet_length(content) BETWEEN 1 AND 65536),
    score_total_q16 bigint NOT NULL,
    score_base_total_q16 bigint NOT NULL,
    score_vector_q16 bigint NOT NULL,
    score_rrf_q16 bigint NOT NULL,
    expires_at_ms bigint NOT NULL,
    PRIMARY KEY (tenant_id, world_id, context_id, ordinal),
    FOREIGN KEY (tenant_id, world_id, context_id)
        REFERENCES oly_cell.memory_contexts(tenant_id, world_id, context_id)
);

CREATE INDEX memory_context_items_memory
    ON oly_cell.memory_context_items(tenant_id, world_id, owner_id, persona_id,
                                     session_id, memory_id);

CREATE FUNCTION oly_cell.guard_memory_context_immutable() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    RAISE EXCEPTION 'memory.context_immutable';
END $$;

CREATE FUNCTION oly_cell.guard_memory_context_delete() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    IF OLD.expires_at_ms > oly_cell.wall_ms() THEN
        RAISE EXCEPTION 'memory.context_immutable';
    END IF;
    RETURN OLD;
END $$;

CREATE TRIGGER memory_contexts_immutable
    BEFORE UPDATE ON oly_cell.memory_contexts
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_memory_context_immutable();
CREATE TRIGGER memory_contexts_expired_delete_only
    BEFORE DELETE ON oly_cell.memory_contexts
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_memory_context_delete();
CREATE TRIGGER memory_contexts_no_truncate
    BEFORE TRUNCATE ON oly_cell.memory_contexts
    FOR EACH STATEMENT EXECUTE FUNCTION oly_cell.guard_memory_truncate();

CREATE TRIGGER memory_context_items_immutable
    BEFORE UPDATE ON oly_cell.memory_context_items
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_memory_context_immutable();
CREATE TRIGGER memory_context_items_expired_delete_only
    BEFORE DELETE ON oly_cell.memory_context_items
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_memory_context_delete();
CREATE TRIGGER memory_context_items_no_truncate
    BEFORE TRUNCATE ON oly_cell.memory_context_items
    FOR EACH STATEMENT EXECUTE FUNCTION oly_cell.guard_memory_truncate();

INSERT INTO oly_cell.schema_migrations(version, candidate)
VALUES (40, '0040_memory_contexts');
COMMIT;
