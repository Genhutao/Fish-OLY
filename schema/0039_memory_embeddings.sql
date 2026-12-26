-- Candidate migration 0039_memory_embeddings, PostgreSQL 17+.
--
-- Append-only model output journal for dense memory embeddings. Once an embedding
-- vector is produced outside the write transaction (by MemoryEmbeddingWorker via an
-- external embedding provider), the vector itself is persisted here as a replayable
-- model output bound to (candidate_revision, overlay_revision, content_digest,
-- model_id, model_version). Recall and derived rebuilds read ONLY recorded vectors and
-- never call a model during rebuild (07 §3.3, §8.1.4). Vectors are packed IEEE-754
-- float32 little-endian bytes with exact byte length = dimensions * 4.
-- Triggers: immutable rows (no UPDATE/DELETE), no TRUNCATE, and forgotten memories can
-- never receive new embedding records (reuses 0033 guard_memory_not_forgotten).
-- Derived tables/memory_forgets interactions stay authority-first; additive only.
BEGIN;

DO $$ BEGIN
    IF NOT EXISTS (SELECT 1 FROM oly_cell.schema_migrations WHERE version=38
                   AND candidate='0038_memory_shares') THEN
        RAISE EXCEPTION 'memory embeddings requires migration 0038';
    END IF;
END $$;

CREATE TABLE oly_cell.memory_embedding_records (
    tenant_id oly_cell.id16 NOT NULL,
    world_id oly_cell.id16 NOT NULL,
    owner_id oly_cell.id16 NOT NULL,
    persona_id oly_cell.id16 NOT NULL,
    session_id oly_cell.id16 NOT NULL,
    memory_id oly_cell.id16 NOT NULL,
    candidate_revision bigint NOT NULL CHECK (candidate_revision > 0),
    overlay_revision bigint NOT NULL CHECK (overlay_revision >= 0),
    content_digest oly_cell.digest32 NOT NULL,
    model_id text COLLATE "C" NOT NULL
        CHECK (octet_length(model_id) BETWEEN 1 AND 128),
    model_version text COLLATE "C" NOT NULL
        CHECK (octet_length(model_version) BETWEEN 1 AND 64),
    dimensions integer NOT NULL CHECK (dimensions BETWEEN 8 AND 4096),
    vector bytea NOT NULL CHECK (octet_length(vector) = dimensions * 4),
    created_at_ms bigint NOT NULL CHECK (created_at_ms >= 0),
    PRIMARY KEY (tenant_id, world_id, owner_id, persona_id, session_id, memory_id,
                 candidate_revision, overlay_revision, model_id, model_version)
);

CREATE INDEX memory_embedding_model_scope
    ON oly_cell.memory_embedding_records(model_id, model_version, tenant_id,
                                         world_id, owner_id, persona_id, session_id);

CREATE FUNCTION oly_cell.guard_memory_embedding_immutable() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    RAISE EXCEPTION 'memory.embedding_immutable';
END $$;
CREATE TRIGGER memory_embedding_immutable
    BEFORE UPDATE OR DELETE ON oly_cell.memory_embedding_records
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_memory_embedding_immutable();
CREATE TRIGGER memory_embedding_no_truncate
    BEFORE TRUNCATE ON oly_cell.memory_embedding_records
    FOR EACH STATEMENT EXECUTE FUNCTION oly_cell.guard_memory_truncate();
CREATE TRIGGER memory_embedding_not_forgotten
    BEFORE INSERT ON oly_cell.memory_embedding_records
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_memory_not_forgotten();

INSERT INTO oly_cell.schema_migrations(version, candidate)
VALUES (39, '0039_memory_embeddings');
COMMIT;
