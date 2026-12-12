-- Bounded keyset discovery of expired durable claims across all streams/tenants.
-- Current owner epoch is checked by the transaction, not stored in this index: a new
-- owner must discover claims left by an old owner. Unknown effects are excluded.
BEGIN;

CREATE INDEX IF NOT EXISTS tasks_expired_recovery
    ON oly_cell.tasks(partition_id, claim_until_ms, tenant_id, task_id)
    WHERE state IN ('claimed', 'dispatching');

INSERT INTO oly_cell.schema_migrations(version, candidate)
VALUES (4, '0004_task_recovery_scan')
ON CONFLICT (version) DO NOTHING;

COMMIT;
