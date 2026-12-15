-- Online admission account configuration: bounded limit updates and retirement.
-- Existing pending counters and metered receipts are preserved. Drain active writers
-- before applying the schema change.
BEGIN;
DO $$ BEGIN
    IF NOT EXISTS (SELECT 1 FROM oly_cell.schema_migrations WHERE version=14
                   AND candidate='0014_admission_bytes') THEN
        RAISE EXCEPTION 'admission account lifecycle requires migration 0014';
    END IF;
END $$;

ALTER TABLE oly_cell.admission_accounts
    ADD COLUMN retired boolean NOT NULL DEFAULT false;

-- Durable idempotency claims for controlled reconfiguration commands.
CREATE TABLE oly_cell.admission_account_commands (
    tenant_id oly_cell.id16 NOT NULL,
    partition_id integer NOT NULL CHECK (partition_id >= 0 AND partition_id < 65536),
    command_id oly_cell.id16 NOT NULL,
    digest_version integer NOT NULL CHECK (digest_version = 1),
    request_digest oly_cell.digest32 NOT NULL,
    applied_at_ms bigint NOT NULL DEFAULT oly_cell.wall_ms(),
    PRIMARY KEY (tenant_id, partition_id, command_id)
);

-- Retired accounts still meter existing pending commands through terminalization,
-- but refuse new admissions. Missing accounts keep the legacy unmetered behavior.
CREATE OR REPLACE FUNCTION oly_cell.account_admission() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
    IF TG_OP = 'INSERT' THEN
        UPDATE oly_cell.admission_accounts SET pending=pending+1
        WHERE tenant_id=NEW.tenant_id AND partition_id=NEW.partition_id
          AND principal_id=NEW.principal_id AND pending < max_pending
          AND NOT retired;
        IF NOT FOUND THEN RAISE EXCEPTION 'cell.admission_quota_exhausted'; END IF;
    ELSIF OLD.state IN ('accepted','running') AND NEW.state NOT IN ('accepted','running') THEN
        UPDATE oly_cell.admission_accounts SET pending=pending-1,
            pending_bytes=pending_bytes-coalesce(OLD.admission_bytes,0)
        WHERE tenant_id=OLD.tenant_id AND partition_id=OLD.partition_id
          AND principal_id=OLD.principal_id AND pending > 0
          AND pending_bytes >= coalesce(OLD.admission_bytes,0);
        IF NOT FOUND THEN RAISE EXCEPTION 'cell.admission_counter_inconsistent'; END IF;
    END IF;
    RETURN NEW;
END $$;

INSERT INTO oly_cell.schema_migrations(version,candidate)
VALUES (15,'0015_admission_account_lifecycle');
COMMIT;
