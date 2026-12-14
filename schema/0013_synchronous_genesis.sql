-- Synchronous stream creation commits the receipt and inbox in terminal state.
-- PostgreSQL fires BEFORE INSERT triggers in name order. receipt_issue_window
-- validates the issuer and sets accepted_at_ms before receipt_synchronous_genesis.
BEGIN;
DO $$ BEGIN
    IF NOT EXISTS (SELECT 1 FROM oly_cell.schema_migrations WHERE version=12
                   AND candidate='0012_admission_quota') THEN
        RAISE EXCEPTION 'synchronous genesis requires migration 0012';
    END IF;
END $$;

CREATE FUNCTION oly_cell.stamp_synchronous_genesis() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
    NEW.terminal_at_ms := NEW.accepted_at_ms;
    RETURN NEW;
END $$;
CREATE TRIGGER receipt_synchronous_genesis BEFORE INSERT ON oly_cell.receipts
    FOR EACH ROW WHEN (NEW.state='committed' AND NEW.result_code='stream.created'
                       AND NEW.terminal_at_ms IS NULL)
    EXECUTE FUNCTION oly_cell.stamp_synchronous_genesis();

INSERT INTO oly_cell.schema_migrations(version,candidate) VALUES (13,'0013_synchronous_genesis');
COMMIT;
