-- Optional for schema-15 readers. Apply with writers drained: CREATE INDEX
-- takes a SHARE lock on the partitioned receipts table.
BEGIN;
DO $$ BEGIN
    IF NOT EXISTS (SELECT 1 FROM oly_cell.schema_migrations WHERE version=15
                   AND candidate='0015_admission_account_lifecycle') THEN
        RAISE EXCEPTION 'command deadline expiry requires migration 0015';
    END IF;
END $$;

CREATE INDEX receipts_due_expiry
    ON oly_cell.receipts
    (partition_id, execution_deadline_ms, tenant_id, principal_id, stream_id, action, command_id)
    WHERE state IN ('accepted','running') AND execution_deadline_ms IS NOT NULL;

INSERT INTO oly_cell.schema_migrations(version,candidate)
VALUES (16,'0016_command_deadline_expiry');
COMMIT;
