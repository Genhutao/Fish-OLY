-- Optional for schema-10 readers. Apply with writers drained: CREATE INDEX
-- takes a SHARE lock. Confirmation alone removes a row from this recovery set.
BEGIN;
DO $$ BEGIN
    IF NOT EXISTS (SELECT 1 FROM oly_cell.schema_migrations WHERE version=10
                   AND candidate='0010_task_candidate_successor_installation') THEN
        RAISE EXCEPTION 'task successor recovery index requires migration 0010';
    END IF;
END $$;

CREATE INDEX task_candidate_successor_activations_unconfirmed
    ON oly_cell.task_candidate_successor_activations
    (partition_id, tenant_id, stream_id, task_id, generation, attempt)
    WHERE confirmed_at_ms IS NULL;

INSERT INTO oly_cell.schema_migrations(version,candidate)
VALUES (11,'0011_task_successor_recovery_index');
COMMIT;
