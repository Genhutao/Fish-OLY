-- Candidate migration 0021_timeline, PostgreSQL 17+.
--
-- F5 persistent session lineage and timeline branches. A timeline is a per
-- (tenant, world) session graph: one root plus fork branches that reference a parent
-- session and a committed fork offset. Fork offsets never point into the parent's future,
-- depth is bounded to 8 and a branch only sees its own ancestor chain. Authority is split
-- into:
--   * `lineage_sessions` mutable node heads. The node identity, parent link, fork offset,
--     canon pointer, sandbox marker, depth and creation time are fixed at insert; only
--     the committed watermark (monotone), the one-way sealed marker, revision and
--     updated_at_ms may move. Discard seals a branch instead of deleting it, and a sealed
--     node can never be revived, advanced or forked from again.
--   * `lineage_cutpoints` immutable canonical checkpoints of one committed prefix
--     [0, cut_seq]. The 32-byte digest binds the complete scope/session/prefix/canon/
--     schema tuple so a checkpoint can be re-verified after restart without trusting
--     caller-supplied bytes. Cutpoints are never updated, deleted or truncated.
--   * `lineage_cut_pins` append-only retention evidence. A pin adds one unreleased row;
--     release writes released_at_ms exactly once (NULL -> timestamp, one-way). The pin
--     count is never used to delete data and is not a backup/HA substitute.
--   * `lineage_commands` immutable idempotent command receipts (same command + same digest
--     replays the committed outcome; a different digest is an identity conflict checked by
--     the store).
-- Triggers backstop direct SQL: root/branch shape, parent existence/sealing, depth bound,
-- fork offset <= parent committed watermark, immutable fork identity, revision
-- monotonicity, one-way sealing, monotone watermark, immutable cutpoints/pins/receipts and
-- a TRUNCATE guard on every table (TRUNCATE bypasses row triggers). Additive only:
-- existing migrations, streams and rows are untouched; 0001-0020 are not modified.
BEGIN;
DO $$ BEGIN
    IF NOT EXISTS (SELECT 1 FROM oly_cell.schema_migrations WHERE version=20
                   AND candidate='0020_budget') THEN
        RAISE EXCEPTION 'timeline requires migration 0020';
    END IF;
END $$;

-- One mutable timeline node head per (tenant, world, session). A root has no parent,
-- fork_offset 0 and depth 0; every other node names one parent in the same scope, is
-- exactly one level deeper and forks at or before the parent's committed watermark.
-- The self reference is DEFERRABLE INITIALLY DEFERRED as a last-resort referential net
-- checked at commit; the BEFORE INSERT trigger is the operative rule and still requires the
-- parent head to be visible at statement time, which is what makes "no fork into the
-- parent's future" enforceable against the current committed watermark.
CREATE TABLE oly_cell.lineage_sessions (
    tenant_id oly_cell.id16 NOT NULL,
    world_id oly_cell.id16 NOT NULL,
    session_id oly_cell.id16 NOT NULL,
    parent_session_id oly_cell.id16,
    fork_offset bigint NOT NULL DEFAULT 0 CHECK (fork_offset >= 0),
    canon_session_id oly_cell.id16 NOT NULL,
    committed_seq bigint NOT NULL DEFAULT 0 CHECK (committed_seq >= 0),
    depth smallint NOT NULL DEFAULT 0 CHECK (depth BETWEEN 0 AND 8),
    sandbox boolean NOT NULL DEFAULT false,
    sealed_at_ms bigint CHECK (sealed_at_ms IS NULL OR sealed_at_ms >= 0),
    revision bigint NOT NULL DEFAULT 1 CHECK (revision > 0),
    created_at_ms bigint NOT NULL CHECK (created_at_ms >= 0),
    updated_at_ms bigint NOT NULL CHECK (updated_at_ms >= 0),
    PRIMARY KEY (tenant_id, world_id, session_id),
    FOREIGN KEY (tenant_id, world_id, parent_session_id)
        REFERENCES oly_cell.lineage_sessions(tenant_id, world_id, session_id)
        DEFERRABLE INITIALLY DEFERRED,
    CHECK ((parent_session_id IS NULL
            AND fork_offset = 0
            AND depth = 0)
           OR (parent_session_id IS NOT NULL
               AND depth BETWEEN 1 AND 8))
);
COMMENT ON TABLE oly_cell.lineage_sessions IS
    'F5 mutable timeline node head: one row per (tenant, world, session) with an immutable '
    'fork identity (parent/offset/canon/sandbox/depth) and mutable committed watermark plus '
    'one-way sealed marker. Discard seals, never deletes; UPDATE/DELETE are guarded.';
CREATE INDEX lineage_sessions_parent
    ON oly_cell.lineage_sessions(tenant_id, world_id, parent_session_id);
CREATE INDEX lineage_sessions_sealed
    ON oly_cell.lineage_sessions(tenant_id, world_id, sealed_at_ms);

-- Immutable cutpoint: one committed prefix [0, cut_seq] of one session. cut_seq is bounded
-- by the session's committed watermark at insert time, schema_version is pinned to the
-- digest layout revision (1), and digest is the full 32-byte canonical tuple hash.
CREATE TABLE oly_cell.lineage_cutpoints (
    cut_id oly_cell.id16 NOT NULL,
    tenant_id oly_cell.id16 NOT NULL,
    world_id oly_cell.id16 NOT NULL,
    session_id oly_cell.id16 NOT NULL,
    cut_seq bigint NOT NULL CHECK (cut_seq >= 0),
    canon_session_id oly_cell.id16 NOT NULL,
    schema_version integer NOT NULL CHECK (schema_version = 1),
    digest bytea NOT NULL CHECK (octet_length(digest) = 32),
    created_at_ms bigint NOT NULL CHECK (created_at_ms >= 0),
    PRIMARY KEY (cut_id),
    UNIQUE (cut_id),
    FOREIGN KEY (tenant_id, world_id, session_id)
        REFERENCES oly_cell.lineage_sessions(tenant_id, world_id, session_id)
        ON DELETE RESTRICT
);
COMMENT ON TABLE oly_cell.lineage_cutpoints IS
    'F5 immutable canonical cutpoints of one committed session prefix. UPDATE/DELETE/'
    'TRUNCATE are rejected; the digest is verified, never rewritten.';
CREATE INDEX lineage_cutpoints_session
    ON oly_cell.lineage_cutpoints(tenant_id, world_id, session_id, cut_seq DESC, cut_id);

-- Append-only retention pin for one cutpoint. created_at_ms is fixed; released_at_ms moves
-- at most once from NULL to a timestamp. Insert performs no extra validation (the FK ties
-- the pin to an existing cutpoint); update/delete/truncate are guarded.
CREATE TABLE oly_cell.lineage_cut_pins (
    pin_id oly_cell.id16 NOT NULL,
    tenant_id oly_cell.id16 NOT NULL,
    world_id oly_cell.id16 NOT NULL,
    cut_id oly_cell.id16 NOT NULL,
    created_at_ms bigint NOT NULL CHECK (created_at_ms >= 0),
    released_at_ms bigint CHECK (released_at_ms IS NULL OR released_at_ms >= 0),
    PRIMARY KEY (pin_id),
    UNIQUE (pin_id),
    FOREIGN KEY (cut_id) REFERENCES oly_cell.lineage_cutpoints(cut_id)
        ON DELETE RESTRICT
);
COMMENT ON TABLE oly_cell.lineage_cut_pins IS
    'F5 append-only cutpoint retention pins; release is one-way (NULL -> timestamp), a '
    'released pin is frozen and pins never delete data.';
CREATE INDEX lineage_cut_pins_unreleased
    ON oly_cell.lineage_cut_pins(cut_id)
    WHERE released_at_ms IS NULL;
CREATE INDEX lineage_cut_pins_scope
    ON oly_cell.lineage_cut_pins(tenant_id, world_id, cut_id);

-- Immutable idempotent command receipt. (tenant, command) is the identity; a same-command/
-- same-digest retry answers from result_kind/result_id without re-reading mutable heads.
CREATE TABLE oly_cell.lineage_commands (
    tenant_id oly_cell.id16 NOT NULL,
    command_id oly_cell.id16 NOT NULL,
    action text COLLATE "C" NOT NULL CHECK (length(action) > 0),
    request_digest bytea NOT NULL CHECK (octet_length(request_digest) = 32),
    result_kind text COLLATE "C" NOT NULL,
    result_id oly_cell.id16,
    created_at_ms bigint NOT NULL CHECK (created_at_ms >= 0),
    PRIMARY KEY (tenant_id, command_id)
);
COMMENT ON TABLE oly_cell.lineage_commands IS
    'F5 immutable idempotent timeline command receipts (tenant, command) -> committed '
    'outcome. UPDATE/DELETE/TRUNCATE are rejected.';

-- Timeline node guard: insert shape/branch rules, update monotonicity, delete denial ---

-- Comparisons below are order-only on non-negative bounded bigint columns (fork offset,
-- committed watermark, cut sequence), so no arithmetic can overflow and no numeric cast is
-- needed; only depth is widened to integer before +1 so the bounded smallint cannot wrap.
CREATE FUNCTION oly_cell.guard_timeline_node() RETURNS trigger
LANGUAGE plpgsql AS $$
DECLARE
    parent oly_cell.lineage_sessions%ROWTYPE;
BEGIN
    IF TG_OP = 'DELETE' THEN
        -- Timeline rows are append-only evidence: discard seals the branch so ancestors,
        -- cutpoints and pins never dangle.
        RAISE EXCEPTION 'timeline.node_delete_denied';
    END IF;
    IF TG_OP = 'UPDATE' THEN
        -- Sealing is the irreversible terminal state. A write that touches the seal marker
        -- itself reports the seal-specific code; every other post-seal write is denied
        -- outright so a sealed node can never be advanced, re-parented or revived.
        IF OLD.sealed_at_ms IS NOT NULL THEN
            IF NEW.sealed_at_ms IS DISTINCT FROM OLD.sealed_at_ms THEN
                RAISE EXCEPTION 'timeline.node_seal_invalid';
            END IF;
            RAISE EXCEPTION 'timeline.node_sealed';
        END IF;
        -- Fork identity is fixed at insert: a node can never be re-parented, re-based,
        -- moved across scopes or have its sandbox/depth marker rewritten.
        IF (NEW.tenant_id, NEW.world_id, NEW.session_id, NEW.parent_session_id,
            NEW.fork_offset, NEW.canon_session_id, NEW.sandbox, NEW.depth,
            NEW.created_at_ms)
           IS DISTINCT FROM
           (OLD.tenant_id, OLD.world_id, OLD.session_id, OLD.parent_session_id,
            OLD.fork_offset, OLD.canon_session_id, OLD.sandbox, OLD.depth,
            OLD.created_at_ms) THEN
            RAISE EXCEPTION 'timeline.node_immutable';
        END IF;
        IF NEW.revision <> OLD.revision + 1 THEN
            RAISE EXCEPTION 'timeline.node_revision_invalid';
        END IF;
        -- advance never rewinds: equal is idempotent at the store, smaller is rejected
        -- because fork offsets and cutpoints were already accepted against the old value.
        IF NEW.committed_seq < OLD.committed_seq THEN
            RAISE EXCEPTION 'timeline.node_watermark_invalid';
        END IF;
        IF NEW.updated_at_ms < OLD.updated_at_ms THEN
            RAISE EXCEPTION 'timeline.node_timestamp_invalid';
        END IF;
        RETURN NEW;
    END IF;
    -- INSERT: a root opens the timeline (no parent, offset 0, depth 0); every branch must
    -- name an existing unsealed parent in the same (tenant, world), be exactly one level
    -- deeper and fork at or before the parent's committed watermark.
    IF NEW.depth > 8 THEN
        RAISE EXCEPTION 'timeline.node_deep';
    END IF;
    IF NEW.parent_session_id IS NULL THEN
        IF NEW.fork_offset <> 0 OR NEW.depth <> 0 THEN
            RAISE EXCEPTION 'timeline.node_parent_invalid';
        END IF;
        RETURN NEW;
    END IF;
    SELECT * INTO parent FROM oly_cell.lineage_sessions
        WHERE tenant_id = NEW.tenant_id
          AND world_id = NEW.world_id
          AND session_id = NEW.parent_session_id;
    IF NOT FOUND THEN
        RAISE EXCEPTION 'timeline.node_parent_invalid';
    END IF;
    IF parent.sealed_at_ms IS NOT NULL THEN
        RAISE EXCEPTION 'timeline.node_sealed';
    END IF;
    IF NEW.depth::integer <> parent.depth::integer + 1
       OR NEW.fork_offset > parent.committed_seq THEN
        RAISE EXCEPTION 'timeline.node_parent_invalid';
    END IF;
    -- id16 already rejects an all-zero (nil) ULID; kept as a defensive backstop so a later
    -- widening of the domain cannot silently admit a nil canon pointer.
    IF NEW.canon_session_id IS NULL
       OR octet_length(NEW.canon_session_id) <> 16
       OR NEW.canon_session_id = decode(repeat('00', 16), 'hex') THEN
        RAISE EXCEPTION 'timeline.node_parent_invalid';
    END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER lineage_sessions_guard
    BEFORE INSERT OR UPDATE OR DELETE ON oly_cell.lineage_sessions
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_timeline_node();

-- Cutpoints are immutable and may only freeze already-committed prefixes --------------

CREATE FUNCTION oly_cell.guard_timeline_cutpoint_insert() RETURNS trigger
LANGUAGE plpgsql AS $$
DECLARE
    node oly_cell.lineage_sessions%ROWTYPE;
BEGIN
    SELECT * INTO node FROM oly_cell.lineage_sessions
        WHERE tenant_id = NEW.tenant_id
          AND world_id = NEW.world_id
          AND session_id = NEW.session_id;
    IF NOT FOUND THEN
        RAISE EXCEPTION 'timeline.cutpoint_not_committed';
    END IF;
    -- A cutpoint may only freeze a prefix the session already committed; naming a future
    -- sequence would invent history that can never be reconstructed.
    IF NEW.cut_seq > node.committed_seq THEN
        RAISE EXCEPTION 'timeline.cutpoint_not_committed';
    END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER lineage_cutpoints_insert_guard
    BEFORE INSERT ON oly_cell.lineage_cutpoints
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_timeline_cutpoint_insert();

CREATE FUNCTION oly_cell.guard_timeline_cutpoint_immutable() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    RAISE EXCEPTION 'timeline.cutpoint_immutable';
END $$;
CREATE TRIGGER lineage_cutpoints_immutable
    BEFORE UPDATE OR DELETE ON oly_cell.lineage_cutpoints
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_timeline_cutpoint_immutable();

-- Pins are append-only: only the single NULL -> timestamp release write is admitted ----

CREATE FUNCTION oly_cell.guard_timeline_pin() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    IF TG_OP = 'DELETE' THEN
        RAISE EXCEPTION 'timeline.pin_immutable';
    END IF;
    IF (NEW.pin_id, NEW.tenant_id, NEW.world_id, NEW.cut_id, NEW.created_at_ms)
       IS DISTINCT FROM
       (OLD.pin_id, OLD.tenant_id, OLD.world_id, OLD.cut_id, OLD.created_at_ms) THEN
        RAISE EXCEPTION 'timeline.pin_immutable';
    END IF;
    IF OLD.released_at_ms IS NOT NULL THEN
        IF NEW.released_at_ms IS DISTINCT FROM OLD.released_at_ms THEN
            RAISE EXCEPTION 'timeline.pin_released';
        END IF;
        RETURN NEW;
    END IF;
    IF NEW.released_at_ms IS NULL THEN
        RAISE EXCEPTION 'timeline.pin_immutable';
    END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER lineage_cut_pins_guard
    BEFORE UPDATE OR DELETE ON oly_cell.lineage_cut_pins
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_timeline_pin();

-- Immutable command receipts -------------------------------------------------------

CREATE FUNCTION oly_cell.guard_timeline_command_immutable() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    RAISE EXCEPTION 'timeline.command_immutable';
END $$;
CREATE TRIGGER lineage_commands_immutable
    BEFORE UPDATE OR DELETE ON oly_cell.lineage_commands
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_timeline_command_immutable();

-- TRUNCATE guards ------------------------------------------------------------------

-- TRUNCATE bypasses row triggers, so every timeline table gets a statement-level guard:
-- lineage, cutpoint and receipt rows are never wiped wholesale (recovery/logical restore
-- rely on them).
CREATE FUNCTION oly_cell.guard_timeline_truncate() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    RAISE EXCEPTION 'timeline.truncate_denied';
END $$;
CREATE TRIGGER lineage_sessions_no_truncate BEFORE TRUNCATE
    ON oly_cell.lineage_sessions
    FOR EACH STATEMENT EXECUTE FUNCTION oly_cell.guard_timeline_truncate();
CREATE TRIGGER lineage_cutpoints_no_truncate BEFORE TRUNCATE
    ON oly_cell.lineage_cutpoints
    FOR EACH STATEMENT EXECUTE FUNCTION oly_cell.guard_timeline_truncate();
CREATE TRIGGER lineage_cut_pins_no_truncate BEFORE TRUNCATE
    ON oly_cell.lineage_cut_pins
    FOR EACH STATEMENT EXECUTE FUNCTION oly_cell.guard_timeline_truncate();
CREATE TRIGGER lineage_commands_no_truncate BEFORE TRUNCATE
    ON oly_cell.lineage_commands
    FOR EACH STATEMENT EXECUTE FUNCTION oly_cell.guard_timeline_truncate();

INSERT INTO oly_cell.schema_migrations(version, candidate)
VALUES (21, '0021_timeline');
COMMIT;
