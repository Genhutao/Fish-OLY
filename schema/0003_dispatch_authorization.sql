-- Preserve the actual admission mask; historical NULL is never inferred/backfilled.
BEGIN;

DO $$
BEGIN
    IF NOT EXISTS (SELECT 1 FROM oly_cell.schema_migrations
                   WHERE version = 2 AND candidate = '0002_task_runner_dispatch_guard') THEN
        RAISE EXCEPTION '0002_task_runner_dispatch_guard is required';
    END IF;
END $$;

ALTER TABLE oly_cell.receipts
    ADD COLUMN required_permissions bigint CHECK (required_permissions > 0);

CREATE FUNCTION oly_cell.guard_receipt_required_permissions() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    IF NEW.required_permissions IS DISTINCT FROM OLD.required_permissions THEN
        RAISE EXCEPTION 'immutable admission permissions';
    END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER receipt_required_permissions_guard BEFORE UPDATE ON oly_cell.receipts
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_receipt_required_permissions();

INSERT INTO oly_cell.schema_migrations(version, candidate)
VALUES (3, '0003_dispatch_authorization');

COMMIT;
