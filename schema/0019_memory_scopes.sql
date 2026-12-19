-- Candidate migration 0019_memory_scopes, PostgreSQL 17+.
--
-- F3 explicit MemoryScope persistence. Every memory row is partitioned by the
-- complete owner/privacy scope (tenant_id, world_id, owner_id, persona_id,
-- session_id) so queries and incremental maintenance stay within one scope and
-- one principal's memories never leak across owners, personas, sessions or
-- branches. Two layers live here:
--   * Authority tables retain immutable candidate revisions, overlay review ops,
--     legacy fingerprint bindings and idempotent command receipts, plus mutable
--     scope watermarks and per-memory heads. These are the durable source of truth.
--   * Projection tables (memory_search_docs/terms/entities/predicates and
--     memory_index_meta) are derived, rebuildable search structures that may be
--     deleted/rebuilt from authority rows without changing memory truth.
-- Triggers backstop direct SQL: authority revisions/overlays/bindings/receipts
-- reject UPDATE/DELETE, heads enforce folded-state consistency and reject DELETE,
-- and authority tables reject TRUNCATE. Additive only: existing rows are untouched.
BEGIN;
DO $$ BEGIN
    IF NOT EXISTS (SELECT 1 FROM oly_cell.schema_migrations WHERE version=18
                   AND candidate='0018_scenes') THEN
        RAISE EXCEPTION 'memory scopes requires migration 0018';
    END IF;
END $$;

-- One mutable watermark row per explicit MemoryScope. next_watermark is the
-- authority upper bound for incremental projection/rebuild cursors; it never
-- carries content or ACL state of its own.
CREATE TABLE oly_cell.memory_scopes (
    tenant_id oly_cell.id16 NOT NULL,
    world_id oly_cell.id16 NOT NULL,
    owner_id oly_cell.id16 NOT NULL,
    persona_id oly_cell.id16 NOT NULL,
    session_id oly_cell.id16 NOT NULL,
    next_watermark bigint NOT NULL DEFAULT 0 CHECK (next_watermark >= 0),
    updated_at_ms bigint NOT NULL DEFAULT 0 CHECK (updated_at_ms >= 0),
    PRIMARY KEY (tenant_id, world_id, owner_id, persona_id, session_id)
);

-- Immutable candidate payload revisions. A revision is unique within its full
-- scope/memory and never rewritten; new content arrives as revision+1. Structured
-- fields are all-or-nothing: schema 0 requires empty structure metadata, schema 1
-- requires a lexicon/subject/predicate/object and object_type 1..3.
CREATE TABLE oly_cell.memory_revisions (
    tenant_id oly_cell.id16 NOT NULL,
    world_id oly_cell.id16 NOT NULL,
    owner_id oly_cell.id16 NOT NULL,
    persona_id oly_cell.id16 NOT NULL,
    session_id oly_cell.id16 NOT NULL,
    memory_id oly_cell.id16 NOT NULL,
    revision bigint NOT NULL CHECK (revision > 0),
    kind smallint NOT NULL CHECK (kind IN (1, 2, 3)),
    content text COLLATE "C" NOT NULL
        CHECK (octet_length(content) BETWEEN 1 AND 65536),
    content_digest bytea NOT NULL CHECK (octet_length(content_digest) = 32),
    structure_schema integer NOT NULL DEFAULT 0 CHECK (structure_schema IN (0, 1)),
    lexicon_version text COLLATE "C" NOT NULL DEFAULT ''
        CHECK (octet_length(lexicon_version) <= 32),
    subject text COLLATE "C" NOT NULL DEFAULT ''
        CHECK (octet_length(subject) <= 256),
    predicate text COLLATE "C" NOT NULL DEFAULT ''
        CHECK (octet_length(predicate) <= 64),
    object_value text COLLATE "C" NOT NULL DEFAULT ''
        CHECK (octet_length(object_value) <= 1024),
    object_type smallint NOT NULL DEFAULT 0 CHECK (object_type IN (0, 1, 2, 3)),
    valid_from_ms bigint NOT NULL DEFAULT 0 CHECK (valid_from_ms >= 0),
    valid_to_ms bigint CHECK (valid_to_ms IS NULL OR valid_to_ms > valid_from_ms),
    observed_at_ms bigint NOT NULL CHECK (observed_at_ms >= 0),
    confidence double precision NOT NULL
        CHECK (confidence = confidence AND confidence >= 0 AND confidence <= 1),
    importance double precision NOT NULL
        CHECK (importance = importance AND importance >= 0 AND importance <= 1),
    decay_half_life_ms bigint NOT NULL DEFAULT 0 CHECK (decay_half_life_ms >= 0),
    source_seq bigint NOT NULL CHECK (source_seq >= 1),
    inducer_version text COLLATE "C" NOT NULL
        CHECK (octet_length(inducer_version) BETWEEN 1 AND 64),
    recorded_at_ms bigint NOT NULL CHECK (recorded_at_ms >= 0),
    PRIMARY KEY (tenant_id, world_id, owner_id, persona_id, session_id,
                 memory_id, revision),
    CHECK (
        (structure_schema = 0
         AND lexicon_version = ''
         AND subject = ''
         AND predicate = ''
         AND object_value = ''
         AND object_type = 0)
        OR
        (structure_schema = 1
         AND octet_length(lexicon_version) >= 1
         AND octet_length(subject) >= 1
         AND octet_length(predicate) >= 1
         AND octet_length(object_value) >= 1
         AND object_type IN (1, 2, 3))
    )
);

-- Immutable review overlay history. Each overlay op pins the exact candidate
-- revision it reviewed; operator_id and command_id preserve the authenticated
-- reviewer and idempotent command identity. Op shape is constrained so an edit
-- carries content, pin_importance carries an importance, merge carries a target,
-- and accept/delete/restore carry no payload.
CREATE TABLE oly_cell.memory_overlays (
    tenant_id oly_cell.id16 NOT NULL,
    world_id oly_cell.id16 NOT NULL,
    owner_id oly_cell.id16 NOT NULL,
    persona_id oly_cell.id16 NOT NULL,
    session_id oly_cell.id16 NOT NULL,
    memory_id oly_cell.id16 NOT NULL,
    overlay_revision bigint NOT NULL CHECK (overlay_revision > 0),
    base_candidate_revision bigint NOT NULL CHECK (base_candidate_revision > 0),
    op text COLLATE "C" NOT NULL
        CHECK (op IN ('accept', 'edit', 'merge', 'delete',
                      'pin_importance', 'restore')),
    operator_id oly_cell.id16 NOT NULL,
    command_id oly_cell.id16 NOT NULL,
    content text COLLATE "C" NOT NULL DEFAULT ''
        CHECK (octet_length(content) <= 65536),
    importance double precision NOT NULL DEFAULT 0
        CHECK (importance = importance AND importance >= 0 AND importance <= 1),
    merge_target oly_cell.id16,
    recorded_at_ms bigint NOT NULL CHECK (recorded_at_ms >= 0),
    PRIMARY KEY (tenant_id, world_id, owner_id, persona_id, session_id,
                 memory_id, overlay_revision),
    FOREIGN KEY (tenant_id, world_id, owner_id, persona_id, session_id,
                 memory_id, base_candidate_revision)
        REFERENCES oly_cell.memory_revisions
            (tenant_id, world_id, owner_id, persona_id, session_id,
             memory_id, revision) ON DELETE RESTRICT,
    CHECK (
        (op = 'edit'
         AND octet_length(content) BETWEEN 1 AND 65536
         AND importance = 0
         AND merge_target IS NULL)
        OR
        (op = 'pin_importance'
         AND content = ''
         AND importance <= 1
         AND merge_target IS NULL)
        OR
        (op = 'merge'
         AND content = ''
         AND importance = 0
         AND merge_target IS NOT NULL)
        OR
        (op IN ('accept', 'delete', 'restore')
         AND content = ''
         AND importance = 0
         AND merge_target IS NULL)
    )
);

-- Mutable authoritative head per memory. latest_revision and
-- latest_overlay_revision are monotonic pointers; the remaining overlay_* fields
-- and effective_state are the folded review state the store writes in the same
-- transaction as the overlay row. The guard trigger checks that the folded state
-- matches the latest overlay row and is internally consistent.
CREATE TABLE oly_cell.memory_heads (
    tenant_id oly_cell.id16 NOT NULL,
    world_id oly_cell.id16 NOT NULL,
    owner_id oly_cell.id16 NOT NULL,
    persona_id oly_cell.id16 NOT NULL,
    session_id oly_cell.id16 NOT NULL,
    memory_id oly_cell.id16 NOT NULL,
    latest_revision bigint NOT NULL CHECK (latest_revision > 0),
    latest_overlay_revision bigint NOT NULL DEFAULT 0
        CHECK (latest_overlay_revision >= 0),
    overlay_base_revision bigint NOT NULL DEFAULT 0
        CHECK (overlay_base_revision >= 0),
    overlay_op text COLLATE "C" NOT NULL DEFAULT ''
        CHECK (overlay_op = ''
               OR overlay_op IN ('accept', 'edit', 'merge', 'delete',
                                 'pin_importance', 'restore')),
    overlay_deleted boolean NOT NULL DEFAULT false,
    overlay_content text COLLATE "C"
        CHECK (overlay_content IS NULL
               OR octet_length(overlay_content) BETWEEN 1 AND 65536),
    overlay_merge_target oly_cell.id16,
    overlay_importance double precision
        CHECK (overlay_importance IS NULL
               OR (overlay_importance = overlay_importance
                   AND overlay_importance >= 0
                   AND overlay_importance <= 1)),
    overlay_operator_id oly_cell.id16,
    effective_state text COLLATE "C" NOT NULL DEFAULT 'active'
        CHECK (effective_state IN ('active', 'deleted', 'merged')),
    updated_at_ms bigint NOT NULL DEFAULT 0 CHECK (updated_at_ms >= 0),
    PRIMARY KEY (tenant_id, world_id, owner_id, persona_id, session_id,
                 memory_id),
    FOREIGN KEY (tenant_id, world_id, owner_id, persona_id, session_id,
                 memory_id, latest_revision)
        REFERENCES oly_cell.memory_revisions
            (tenant_id, world_id, owner_id, persona_id, session_id,
             memory_id, revision) ON DELETE RESTRICT
);

-- Legacy export fingerprints map one old truncated fingerprint to exactly one
-- authoritative (memory_id, candidate_revision) pair; reverse lookup is unique.
-- Bindings are immutable evidence and never silently re-point.
CREATE TABLE oly_cell.memory_legacy_bindings (
    tenant_id oly_cell.id16 NOT NULL,
    world_id oly_cell.id16 NOT NULL,
    owner_id oly_cell.id16 NOT NULL,
    persona_id oly_cell.id16 NOT NULL,
    session_id oly_cell.id16 NOT NULL,
    legacy_fingerprint bytea NOT NULL CHECK (octet_length(legacy_fingerprint) = 32),
    memory_id oly_cell.id16 NOT NULL,
    candidate_revision bigint NOT NULL CHECK (candidate_revision > 0),
    bound_at_ms bigint NOT NULL CHECK (bound_at_ms >= 0),
    PRIMARY KEY (tenant_id, world_id, owner_id, persona_id, session_id,
                 legacy_fingerprint),
    UNIQUE (tenant_id, world_id, owner_id, persona_id, session_id,
            memory_id, candidate_revision),
    FOREIGN KEY (tenant_id, world_id, owner_id, persona_id, session_id,
                 memory_id, candidate_revision)
        REFERENCES oly_cell.memory_revisions
            (tenant_id, world_id, owner_id, persona_id, session_id,
             memory_id, revision) ON DELETE RESTRICT
);

-- Immutable idempotent command receipts scoped to one MemoryScope. The snapshot
-- columns capture the resulting revision/overlay/effective state so same-command
-- same-digest retries can replay without re-reading mutable heads.
CREATE TABLE oly_cell.memory_commands (
    tenant_id oly_cell.id16 NOT NULL,
    world_id oly_cell.id16 NOT NULL,
    owner_id oly_cell.id16 NOT NULL,
    persona_id oly_cell.id16 NOT NULL,
    session_id oly_cell.id16 NOT NULL,
    action text COLLATE "C" NOT NULL
        CHECK (action IN ('memory.revision.put', 'memory.review',
                          'memory.legacy.bind')),
    command_id oly_cell.id16 NOT NULL,
    digest_version integer NOT NULL CHECK (digest_version > 0),
    digest_hash bytea NOT NULL CHECK (octet_length(digest_hash) = 32),
    memory_id oly_cell.id16 NOT NULL,
    candidate_revision bigint NOT NULL CHECK (candidate_revision > 0),
    overlay_revision bigint NOT NULL CHECK (overlay_revision >= 0),
    overlay_base_revision bigint NOT NULL CHECK (overlay_base_revision >= 0),
    overlay_op text COLLATE "C" NOT NULL DEFAULT ''
        CHECK (overlay_op = ''
               OR overlay_op IN ('accept', 'edit', 'merge', 'delete',
                                 'pin_importance', 'restore')),
    overlay_deleted boolean NOT NULL DEFAULT false,
    overlay_edited_content text COLLATE "C"
        CHECK (overlay_edited_content IS NULL
               OR octet_length(overlay_edited_content) BETWEEN 1 AND 65536),
    overlay_merge_target oly_cell.id16,
    overlay_importance double precision
        CHECK (overlay_importance IS NULL
               OR (overlay_importance = overlay_importance
                   AND overlay_importance >= 0
                   AND overlay_importance <= 1)),
    effective_state text COLLATE "C" NOT NULL
        CHECK (effective_state IN ('active', 'deleted', 'merged')),
    recorded_at_ms bigint NOT NULL CHECK (recorded_at_ms >= 0),
    PRIMARY KEY (tenant_id, world_id, owner_id, persona_id, session_id,
                 action, command_id)
);

-- Derived projection tables below are rebuildable from authority rows. They are
-- intentionally mutable (no immutability/truncate guards) and scoped by the same
-- owner privacy key; projection writes must stay inside one scope partition.

-- Effective searchable document per memory. candidate_confidence/candidate_importance
-- retain the selected candidate's values while overlay_importance is the folded
-- review override (NULL when unpinned); the store applies decay/scoring at read time.
CREATE TABLE oly_cell.memory_search_docs (
    tenant_id oly_cell.id16 NOT NULL,
    world_id oly_cell.id16 NOT NULL,
    owner_id oly_cell.id16 NOT NULL,
    persona_id oly_cell.id16 NOT NULL,
    session_id oly_cell.id16 NOT NULL,
    memory_id oly_cell.id16 NOT NULL,
    candidate_revision bigint NOT NULL CHECK (candidate_revision > 0),
    overlay_revision bigint NOT NULL DEFAULT 0 CHECK (overlay_revision >= 0),
    overlay_base_revision bigint NOT NULL DEFAULT 0
        CHECK (overlay_base_revision >= 0),
    state text COLLATE "C" NOT NULL DEFAULT 'active'
        CHECK (state IN ('active', 'deleted', 'merged')),
    content text COLLATE "C" NOT NULL
        CHECK (octet_length(content) BETWEEN 1 AND 65536),
    structure_schema integer NOT NULL DEFAULT 0 CHECK (structure_schema IN (0, 1)),
    lexicon_version text COLLATE "C" NOT NULL DEFAULT ''
        CHECK (octet_length(lexicon_version) <= 32),
    subject text COLLATE "C" NOT NULL DEFAULT ''
        CHECK (octet_length(subject) <= 256),
    predicate text COLLATE "C" NOT NULL DEFAULT ''
        CHECK (octet_length(predicate) <= 64),
    object_value text COLLATE "C" NOT NULL DEFAULT ''
        CHECK (octet_length(object_value) <= 1024),
    object_type smallint NOT NULL DEFAULT 0 CHECK (object_type IN (0, 1, 2, 3)),
    valid_from_ms bigint NOT NULL DEFAULT 0 CHECK (valid_from_ms >= 0),
    valid_to_ms bigint CHECK (valid_to_ms IS NULL OR valid_to_ms > valid_from_ms),
    observed_at_ms bigint NOT NULL CHECK (observed_at_ms >= 0),
    candidate_confidence double precision NOT NULL
        CHECK (candidate_confidence = candidate_confidence
               AND candidate_confidence >= 0 AND candidate_confidence <= 1),
    candidate_importance double precision NOT NULL
        CHECK (candidate_importance = candidate_importance
               AND candidate_importance >= 0 AND candidate_importance <= 1),
    overlay_importance double precision
        CHECK (overlay_importance IS NULL
               OR (overlay_importance = overlay_importance
                   AND overlay_importance >= 0
                   AND overlay_importance <= 1)),
    decay_half_life_ms bigint NOT NULL DEFAULT 0 CHECK (decay_half_life_ms >= 0),
    source_seq bigint NOT NULL CHECK (source_seq >= 1),
    kind smallint NOT NULL CHECK (kind IN (1, 2, 3)),
    inducer_version text COLLATE "C" NOT NULL
        CHECK (octet_length(inducer_version) BETWEEN 1 AND 64),
    index_watermark bigint NOT NULL DEFAULT 0 CHECK (index_watermark >= 0),
    updated_at_ms bigint NOT NULL DEFAULT 0 CHECK (updated_at_ms >= 0),
    PRIMARY KEY (tenant_id, world_id, owner_id, persona_id, session_id,
                 memory_id)
);
CREATE INDEX memory_search_docs_recent
    ON oly_cell.memory_search_docs(tenant_id, world_id, owner_id, persona_id,
                                   session_id, state, observed_at_ms DESC,
                                   memory_id);
CREATE INDEX memory_search_docs_validity
    ON oly_cell.memory_search_docs(tenant_id, world_id, owner_id, persona_id,
                                   session_id, valid_from_ms, valid_to_ms,
                                   memory_id);

-- Inverted term postings for one memory; tf is the bounded term frequency.
CREATE TABLE oly_cell.memory_search_terms (
    tenant_id oly_cell.id16 NOT NULL,
    world_id oly_cell.id16 NOT NULL,
    owner_id oly_cell.id16 NOT NULL,
    persona_id oly_cell.id16 NOT NULL,
    session_id oly_cell.id16 NOT NULL,
    memory_id oly_cell.id16 NOT NULL,
    term text COLLATE "C" NOT NULL
        CHECK (octet_length(term) BETWEEN 1 AND 128),
    tf integer NOT NULL CHECK (tf > 0),
    candidate_revision bigint NOT NULL CHECK (candidate_revision > 0),
    overlay_revision bigint NOT NULL DEFAULT 0 CHECK (overlay_revision >= 0),
    PRIMARY KEY (tenant_id, world_id, owner_id, persona_id, session_id,
                 memory_id, term)
);
CREATE INDEX memory_search_terms_lookup
    ON oly_cell.memory_search_terms(tenant_id, world_id, owner_id, persona_id,
                                    term, session_id, memory_id);

-- Extracted entities per memory; role 1..2 covers subject/object style roles.
CREATE TABLE oly_cell.memory_entities (
    tenant_id oly_cell.id16 NOT NULL,
    world_id oly_cell.id16 NOT NULL,
    owner_id oly_cell.id16 NOT NULL,
    persona_id oly_cell.id16 NOT NULL,
    session_id oly_cell.id16 NOT NULL,
    memory_id oly_cell.id16 NOT NULL,
    role smallint NOT NULL CHECK (role IN (1, 2)),
    value text COLLATE "C" NOT NULL
        CHECK (octet_length(value) BETWEEN 1 AND 1024),
    PRIMARY KEY (tenant_id, world_id, owner_id, persona_id, session_id,
                 memory_id, role, value)
);
CREATE INDEX memory_entities_lookup
    ON oly_cell.memory_entities(tenant_id, world_id, owner_id, persona_id,
                                role, value, session_id, memory_id);

-- Structured lexicon/predicate postings per memory.
CREATE TABLE oly_cell.memory_predicates (
    tenant_id oly_cell.id16 NOT NULL,
    world_id oly_cell.id16 NOT NULL,
    owner_id oly_cell.id16 NOT NULL,
    persona_id oly_cell.id16 NOT NULL,
    session_id oly_cell.id16 NOT NULL,
    memory_id oly_cell.id16 NOT NULL,
    lexicon_version text COLLATE "C" NOT NULL
        CHECK (octet_length(lexicon_version) BETWEEN 1 AND 32),
    predicate text COLLATE "C" NOT NULL
        CHECK (octet_length(predicate) BETWEEN 1 AND 64),
    PRIMARY KEY (tenant_id, world_id, owner_id, persona_id, session_id,
                 memory_id, lexicon_version, predicate)
);
CREATE INDEX memory_predicates_lookup
    ON oly_cell.memory_predicates(tenant_id, world_id, owner_id, persona_id,
                                  lexicon_version, predicate, session_id,
                                  memory_id);
CREATE INDEX memory_predicates_predicate_lookup
    ON oly_cell.memory_predicates(tenant_id, world_id, owner_id, persona_id,
                                  predicate, session_id, memory_id);

-- Per-scope projection metadata and rebuild cursor/accounting.
CREATE TABLE oly_cell.memory_index_meta (
    tenant_id oly_cell.id16 NOT NULL,
    world_id oly_cell.id16 NOT NULL,
    owner_id oly_cell.id16 NOT NULL,
    persona_id oly_cell.id16 NOT NULL,
    session_id oly_cell.id16 NOT NULL,
    index_version integer NOT NULL DEFAULT 1 CHECK (index_version > 0),
    watermark bigint NOT NULL DEFAULT 0 CHECK (watermark >= 0),
    active_docs bigint NOT NULL DEFAULT 0 CHECK (active_docs >= 0),
    updated_at_ms bigint NOT NULL DEFAULT 0 CHECK (updated_at_ms >= 0),
    PRIMARY KEY (tenant_id, world_id, owner_id, persona_id, session_id)
);

-- Authority guards: immutable records reject all in-place mutation.
CREATE FUNCTION oly_cell.guard_memory_revision_immutable() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    RAISE EXCEPTION 'memory.revision_immutable';
END $$;
CREATE TRIGGER memory_revisions_immutable
    BEFORE UPDATE OR DELETE ON oly_cell.memory_revisions
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_memory_revision_immutable();

CREATE FUNCTION oly_cell.guard_memory_overlay_immutable() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    RAISE EXCEPTION 'memory.overlay_immutable';
END $$;
CREATE TRIGGER memory_overlays_immutable
    BEFORE UPDATE OR DELETE ON oly_cell.memory_overlays
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_memory_overlay_immutable();

CREATE FUNCTION oly_cell.guard_memory_legacy_binding_immutable() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    RAISE EXCEPTION 'memory.legacy_binding_immutable';
END $$;
CREATE TRIGGER memory_legacy_bindings_immutable
    BEFORE UPDATE OR DELETE ON oly_cell.memory_legacy_bindings
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_memory_legacy_binding_immutable();

CREATE FUNCTION oly_cell.guard_memory_command_immutable() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    RAISE EXCEPTION 'memory.command_immutable';
END $$;
CREATE TRIGGER memory_commands_immutable
    BEFORE UPDATE OR DELETE ON oly_cell.memory_commands
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_memory_command_immutable();

-- Head rows are mutable pointers, but their key is fixed, revisions only move
-- forward, and folded overlay state must match the referenced overlay row and
-- effective_state. Deletion would lose authority lineage and is rejected.
CREATE FUNCTION oly_cell.guard_memory_head() RETURNS trigger
LANGUAGE plpgsql AS $$
DECLARE
    ov oly_cell.memory_overlays%ROWTYPE;
BEGIN
    IF TG_OP = 'DELETE' THEN
        RAISE EXCEPTION 'memory.head_immutable';
    END IF;
    IF TG_OP = 'UPDATE' THEN
        IF (NEW.tenant_id, NEW.world_id, NEW.owner_id, NEW.persona_id,
            NEW.session_id, NEW.memory_id)
           IS DISTINCT FROM
           (OLD.tenant_id, OLD.world_id, OLD.owner_id, OLD.persona_id,
            OLD.session_id, OLD.memory_id) THEN
            RAISE EXCEPTION 'memory.head_immutable';
        END IF;
        IF NEW.latest_revision < OLD.latest_revision
           OR NEW.latest_overlay_revision < OLD.latest_overlay_revision THEN
            RAISE EXCEPTION 'memory.head_regression';
        END IF;
    END IF;
    IF NEW.latest_overlay_revision = 0 THEN
        IF NEW.overlay_base_revision <> 0
           OR NEW.overlay_op <> ''
           OR NEW.overlay_deleted
           OR NEW.overlay_content IS NOT NULL
           OR NEW.overlay_merge_target IS NOT NULL
           OR NEW.overlay_importance IS NOT NULL
           OR NEW.overlay_operator_id IS NOT NULL
           OR NEW.effective_state <> 'active' THEN
            RAISE EXCEPTION 'memory.head_invalid';
        END IF;
    ELSE
        SELECT * INTO ov FROM oly_cell.memory_overlays
         WHERE tenant_id = NEW.tenant_id
           AND world_id = NEW.world_id
           AND owner_id = NEW.owner_id
           AND persona_id = NEW.persona_id
           AND session_id = NEW.session_id
           AND memory_id = NEW.memory_id
           AND overlay_revision = NEW.latest_overlay_revision;
        IF NOT FOUND THEN
            RAISE EXCEPTION 'memory.head_invalid';
        END IF;
        IF NEW.overlay_base_revision <> ov.base_candidate_revision
           OR NEW.overlay_op <> ov.op
           OR NEW.overlay_operator_id IS DISTINCT FROM ov.operator_id THEN
            RAISE EXCEPTION 'memory.head_invalid';
        END IF;
        IF NEW.overlay_merge_target IS NOT NULL THEN
            IF NEW.effective_state <> 'merged' THEN
                RAISE EXCEPTION 'memory.head_invalid';
            END IF;
        ELSIF NEW.overlay_deleted THEN
            IF NEW.effective_state <> 'deleted' THEN
                RAISE EXCEPTION 'memory.head_invalid';
            END IF;
        ELSIF NEW.effective_state <> 'active' THEN
            RAISE EXCEPTION 'memory.head_invalid';
        END IF;
    END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER memory_heads_guard
    BEFORE INSERT OR UPDATE OR DELETE ON oly_cell.memory_heads
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_memory_head();

-- TRUNCATE bypasses row triggers; protect authority tables from wholesale
-- deletion. Derived projection tables intentionally remain truncatable/rebuildable.
CREATE FUNCTION oly_cell.guard_memory_truncate() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    RAISE EXCEPTION 'memory.truncate_denied';
END $$;
CREATE TRIGGER memory_scopes_no_truncate BEFORE TRUNCATE ON oly_cell.memory_scopes
    FOR EACH STATEMENT EXECUTE FUNCTION oly_cell.guard_memory_truncate();
CREATE TRIGGER memory_revisions_no_truncate BEFORE TRUNCATE
    ON oly_cell.memory_revisions
    FOR EACH STATEMENT EXECUTE FUNCTION oly_cell.guard_memory_truncate();
CREATE TRIGGER memory_overlays_no_truncate BEFORE TRUNCATE
    ON oly_cell.memory_overlays
    FOR EACH STATEMENT EXECUTE FUNCTION oly_cell.guard_memory_truncate();
CREATE TRIGGER memory_heads_no_truncate BEFORE TRUNCATE
    ON oly_cell.memory_heads
    FOR EACH STATEMENT EXECUTE FUNCTION oly_cell.guard_memory_truncate();
CREATE TRIGGER memory_legacy_bindings_no_truncate BEFORE TRUNCATE
    ON oly_cell.memory_legacy_bindings
    FOR EACH STATEMENT EXECUTE FUNCTION oly_cell.guard_memory_truncate();
CREATE TRIGGER memory_commands_no_truncate BEFORE TRUNCATE
    ON oly_cell.memory_commands
    FOR EACH STATEMENT EXECUTE FUNCTION oly_cell.guard_memory_truncate();

INSERT INTO oly_cell.schema_migrations(version, candidate)
VALUES (19, '0019_memory_scopes');
COMMIT;
