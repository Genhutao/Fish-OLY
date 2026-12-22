-- Candidate migration 0032_timeline_retention, PostgreSQL 17+.
-- F5 retention expiry: optional per-cutpoint and per-pin retention windows, logical
-- expiry evaluated against database time, and bounded reclamation of expired pin rows
-- from the unreleased-pin index. Cutpoints themselves are never deleted or rewritten;
-- expired rows remain verifiable audit evidence and are only filtered from default
-- listings. Additive only: existing timeline rows keep retention_ms=0 (no expiry).
BEGIN;
DO $$ BEGIN
    IF NOT EXISTS (SELECT 1 FROM oly_cell.schema_migrations WHERE version=31
                   AND candidate='0031_scene_message_governance') THEN
        RAISE EXCEPTION 'timeline retention requires migration 31';
    END IF;
END $$;

ALTER TABLE oly_cell.lineage_cutpoints
    ADD COLUMN retention_ms bigint NOT NULL DEFAULT 0
        CHECK (retention_ms = 0 OR retention_ms BETWEEN 100 AND 315360000000),
    ADD COLUMN expires_at_ms bigint,
    ADD CONSTRAINT lineage_cutpoints_retention_shape CHECK (
        (retention_ms = 0 AND expires_at_ms IS NULL)
        OR (retention_ms > 0 AND expires_at_ms IS NOT NULL
            AND expires_at_ms > created_at_ms
            AND expires_at_ms - created_at_ms = retention_ms));

ALTER TABLE oly_cell.lineage_cut_pins
    ADD COLUMN retention_ms bigint NOT NULL DEFAULT 0
        CHECK (retention_ms = 0 OR retention_ms BETWEEN 100 AND 315360000000),
    ADD COLUMN expires_at_ms bigint,
    ADD CONSTRAINT lineage_cut_pins_retention_shape CHECK (
        (retention_ms = 0 AND expires_at_ms IS NULL)
        OR (retention_ms > 0 AND expires_at_ms IS NOT NULL
            AND expires_at_ms > created_at_ms
            AND expires_at_ms - created_at_ms = retention_ms));

-- Expansion pins carry their retention columns in the immutable identity set; only the
-- one-way released_at_ms transition remains mutable.
CREATE OR REPLACE FUNCTION oly_cell.guard_timeline_pin() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    IF TG_OP = 'DELETE' THEN
        RAISE EXCEPTION 'timeline.pin_immutable';
    END IF;
    IF (NEW.pin_id, NEW.tenant_id, NEW.world_id, NEW.cut_id, NEW.created_at_ms,
        NEW.retention_ms, NEW.expires_at_ms)
       IS DISTINCT FROM
       (OLD.pin_id, OLD.tenant_id, OLD.world_id, OLD.cut_id, OLD.created_at_ms,
        OLD.retention_ms, OLD.expires_at_ms) THEN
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

-- Bounded expiry scans: due unreleased pins and retained cutpoints past their expiry.
CREATE INDEX lineage_cut_pins_due
    ON oly_cell.lineage_cut_pins(tenant_id, world_id, expires_at_ms, pin_id)
    WHERE released_at_ms IS NULL AND expires_at_ms IS NOT NULL;
CREATE INDEX lineage_cutpoints_expiry
    ON oly_cell.lineage_cutpoints(tenant_id, world_id, expires_at_ms, cut_id)
    WHERE expires_at_ms IS NOT NULL;

INSERT INTO oly_cell.schema_migrations(version, candidate)
VALUES (32, '0032_timeline_retention');
COMMIT;
