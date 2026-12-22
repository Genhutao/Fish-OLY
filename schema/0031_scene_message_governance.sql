-- Candidate migration 0031_scene_message_governance, PostgreSQL 17+.
-- F2++ scene message governance: append-only moderation decisions and retention
-- policy revisions. Message facts in oly_cell.scene_messages are never rewritten
-- or deleted; hidden and retention-expired messages remain immutable evidence and
-- are filtered at read time by authorization and database time. Additive only:
-- existing scenes, messages and receipts are untouched.
BEGIN;
DO $$ BEGIN
    IF NOT EXISTS (SELECT 1 FROM oly_cell.schema_migrations WHERE version=30
                   AND candidate='0030_budget_reservation_expiry') THEN
        RAISE EXCEPTION 'scene message governance requires migration 30';
    END IF;
END $$;

-- Immutable moderation decisions per (scene, message seq, revision). The latest
-- revision defines the current moderation state (hide => hidden, restore =>
-- visible); command_id is unique within a scene so same-command retries replay the
-- original decision instead of appending a second audit row. The foreign key binds
-- decisions to existing message evidence and forbids deleting referenced messages.
CREATE TABLE oly_cell.scene_message_moderation_events (
    tenant_id oly_cell.id16 NOT NULL,
    world_id oly_cell.id16 NOT NULL,
    scene_id oly_cell.id16 NOT NULL,
    seq bigint NOT NULL CHECK (seq > 0),
    revision bigint NOT NULL CHECK (revision > 0),
    action text COLLATE "C" NOT NULL CHECK (action IN ('hide', 'restore')),
    reason text COLLATE "C" NOT NULL DEFAULT ''
        CHECK (octet_length(reason) <= 200 AND reason !~ '[[:cntrl:]]'),
    actor_id oly_cell.id16 NOT NULL,
    command_id oly_cell.id16 NOT NULL,
    digest_version bigint NOT NULL CHECK (digest_version > 0),
    digest_hash oly_cell.digest32 NOT NULL,
    created_at_ms bigint NOT NULL CHECK (created_at_ms >= 0),
    PRIMARY KEY (tenant_id, world_id, scene_id, seq, revision),
    UNIQUE (tenant_id, world_id, scene_id, command_id),
    FOREIGN KEY (tenant_id, world_id, scene_id, seq)
        REFERENCES oly_cell.scene_messages(tenant_id, world_id, scene_id, seq)
        ON DELETE RESTRICT
);

-- Immutable retention policy revisions per scene. retention_ms 0 disables expiry;
-- otherwise messages with created_at_ms + retention_ms <= database wall time are
-- hidden from ordinary reads while their rows remain intact. The latest revision
-- is authoritative; earlier revisions stay as immutable audit history.
CREATE TABLE oly_cell.scene_message_retention_policies (
    tenant_id oly_cell.id16 NOT NULL,
    world_id oly_cell.id16 NOT NULL,
    scene_id oly_cell.id16 NOT NULL,
    revision bigint NOT NULL CHECK (revision > 0),
    retention_ms bigint NOT NULL
        CHECK (retention_ms = 0 OR retention_ms BETWEEN 100 AND 315360000000),
    actor_id oly_cell.id16 NOT NULL,
    command_id oly_cell.id16 NOT NULL,
    digest_version bigint NOT NULL CHECK (digest_version > 0),
    digest_hash oly_cell.digest32 NOT NULL,
    created_at_ms bigint NOT NULL CHECK (created_at_ms >= 0),
    PRIMARY KEY (tenant_id, world_id, scene_id, revision),
    UNIQUE (tenant_id, world_id, scene_id, command_id),
    FOREIGN KEY (tenant_id, world_id, scene_id)
        REFERENCES oly_cell.scenes(tenant_id, world_id, scene_id) ON DELETE RESTRICT
);

-- Governance evidence is append-only: decisions and policy revisions are never
-- updated or deleted. TRUNCATE bypasses row triggers and is rejected too.
CREATE FUNCTION oly_cell.guard_scene_governance_immutable() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    RAISE EXCEPTION 'scene.governance_immutable';
END $$;
CREATE TRIGGER scene_message_moderation_events_immutable
    BEFORE UPDATE OR DELETE ON oly_cell.scene_message_moderation_events
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_scene_governance_immutable();
CREATE TRIGGER scene_message_retention_policies_immutable
    BEFORE UPDATE OR DELETE ON oly_cell.scene_message_retention_policies
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_scene_governance_immutable();
CREATE TRIGGER scene_message_moderation_events_no_truncate
    BEFORE TRUNCATE ON oly_cell.scene_message_moderation_events
    FOR EACH STATEMENT EXECUTE FUNCTION oly_cell.guard_scene_truncate();
CREATE TRIGGER scene_message_retention_policies_no_truncate
    BEFORE TRUNCATE ON oly_cell.scene_message_retention_policies
    FOR EACH STATEMENT EXECUTE FUNCTION oly_cell.guard_scene_truncate();

INSERT INTO oly_cell.schema_migrations(version, candidate)
VALUES (31, '0031_scene_message_governance');
COMMIT;
