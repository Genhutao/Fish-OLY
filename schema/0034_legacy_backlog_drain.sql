-- Bounded, auditable drain of historical undated pending commands. Apply with
-- writers drained: it adds one control-plane ledger and does not rewrite any
-- receipt, fact, quota or task rows. Consumers reopen after the migration.
BEGIN;
DO $$ BEGIN
    IF NOT EXISTS (SELECT 1 FROM oly_cell.schema_migrations WHERE version=33
                   AND candidate='0033_memory_forget') THEN
        RAISE EXCEPTION 'legacy backlog drain requires migration 0033';
    END IF;
END $$;

-- One immutable-per-attempt control-plane claim per (tenant, partition, command).
-- The row is inserted before scanning, then completed exactly once in the same
-- transaction with the terminal counts. Exact retries observe the completed row
-- and return the stored counts without draining again; a different digest under
-- the same command is an identity conflict.
CREATE TABLE oly_cell.admission_backlog_drain_commands (
    tenant_id oly_cell.id16 NOT NULL,
    partition_id integer NOT NULL CHECK (partition_id >= 0 AND partition_id < 65536),
    command_id oly_cell.id16 NOT NULL,
    digest_version integer NOT NULL CHECK (digest_version = 1),
    request_digest oly_cell.digest32 NOT NULL,
    owner_epoch bigint NOT NULL CHECK (owner_epoch > 0),
    before_ms bigint NOT NULL CHECK (before_ms >= 0),
    retention_ms bigint NOT NULL CHECK (retention_ms >= 1 AND retention_ms <= 31536000000),
    scan_limit integer NOT NULL CHECK (scan_limit >= 1 AND scan_limit <= 64),
    completed boolean NOT NULL DEFAULT false,
    scanned integer NOT NULL DEFAULT 0 CHECK (scanned >= 0 AND scanned <= 512),
    drained integer NOT NULL DEFAULT 0 CHECK (drained >= 0 AND drained <= 64),
    skipped_evidence integer NOT NULL DEFAULT 0 CHECK (skipped_evidence >= 0 AND skipped_evidence <= 512),
    skipped integer NOT NULL DEFAULT 0 CHECK (skipped >= 0 AND skipped <= 512),
    deferred integer NOT NULL DEFAULT 0 CHECK (deferred >= 0 AND deferred <= 512),
    applied_at_ms bigint NOT NULL DEFAULT oly_cell.wall_ms(),
    PRIMARY KEY (tenant_id, partition_id, command_id),
    CHECK (drained <= scan_limit),
    CHECK (completed OR (scanned = 0 AND drained = 0 AND skipped_evidence = 0
                         AND skipped = 0 AND deferred = 0)),
    CHECK (NOT completed OR scanned = drained + skipped_evidence + skipped + deferred)
);

CREATE FUNCTION oly_cell.guard_admission_backlog_drain_command() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    IF TG_OP = 'DELETE' THEN
        RAISE EXCEPTION 'cell.admission_drain_immutable';
    END IF;
    IF TG_OP = 'INSERT' THEN
        IF NEW.completed OR NEW.scanned <> 0 OR NEW.drained <> 0 OR
           NEW.skipped_evidence <> 0 OR NEW.skipped <> 0 OR NEW.deferred <> 0 THEN
            RAISE EXCEPTION 'cell.admission_drain_immutable';
        END IF;
        RETURN NEW;
    END IF;
    IF OLD.completed OR NEW.completed IS NOT TRUE OR
       (NEW.tenant_id, NEW.partition_id, NEW.command_id, NEW.digest_version,
        NEW.request_digest, NEW.owner_epoch, NEW.before_ms, NEW.retention_ms,
        NEW.scan_limit, NEW.applied_at_ms) IS DISTINCT FROM
       (OLD.tenant_id, OLD.partition_id, OLD.command_id, OLD.digest_version,
        OLD.request_digest, OLD.owner_epoch, OLD.before_ms, OLD.retention_ms,
        OLD.scan_limit, OLD.applied_at_ms) THEN
        RAISE EXCEPTION 'cell.admission_drain_immutable';
    END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER admission_backlog_drain_command_guard
    BEFORE INSERT OR UPDATE OR DELETE ON oly_cell.admission_backlog_drain_commands
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_admission_backlog_drain_command();

-- TRUNCATE bypasses row triggers; keep the completed/replay evidence intact.
CREATE FUNCTION oly_cell.guard_admission_drain_truncate() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    RAISE EXCEPTION 'cell.admission_drain_truncate_denied';
END $$;
CREATE TRIGGER admission_backlog_drain_commands_no_truncate
    BEFORE TRUNCATE ON oly_cell.admission_backlog_drain_commands
    FOR EACH STATEMENT EXECUTE FUNCTION oly_cell.guard_admission_drain_truncate();

INSERT INTO oly_cell.schema_migrations(version, candidate)
VALUES (34, '0034_legacy_backlog_drain');
COMMIT;
