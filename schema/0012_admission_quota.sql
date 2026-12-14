-- Count durable nonterminal commands independently of monetary reservations.
-- Apply after draining writers. New accounts meter subsequent admissions only.
BEGIN;
DO $$ BEGIN
    IF NOT EXISTS (SELECT 1 FROM oly_cell.schema_migrations WHERE version=11
                   AND candidate='0011_task_successor_recovery_index') THEN
        RAISE EXCEPTION 'admission quota requires migration 0011';
    END IF;
END $$;

CREATE TABLE oly_cell.admission_accounts (
    tenant_id oly_cell.id16 NOT NULL,
    partition_id integer NOT NULL REFERENCES oly_cell.partitions(partition_id),
    principal_id oly_cell.id16 NOT NULL,
    max_pending bigint NOT NULL CHECK (max_pending >= 0),
    pending bigint NOT NULL DEFAULT 0 CHECK (pending >= 0 AND pending <= max_pending),
    PRIMARY KEY (tenant_id, partition_id, principal_id)
);

-- Preserve provenance across settings changes and terminal replay. Never charge
-- or release a pre-migration receipt on the basis of a current account alone.
ALTER TABLE oly_cell.receipts ADD COLUMN admission_metered boolean NOT NULL DEFAULT false;

CREATE FUNCTION oly_cell.guard_admission_account() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
    IF TG_OP = 'DELETE' THEN
        IF OLD.pending <> 0 THEN RAISE EXCEPTION 'cell.admission_account_busy'; END IF;
        RETURN OLD;
    END IF;
    IF TG_OP = 'INSERT' THEN
        IF NEW.pending <> 0 THEN RAISE EXCEPTION 'cell.admission_counter_immutable'; END IF;
    ELSE
        IF (NEW.tenant_id, NEW.partition_id, NEW.principal_id) IS DISTINCT FROM
           (OLD.tenant_id, OLD.partition_id, OLD.principal_id) THEN
            RAISE EXCEPTION 'cell.admission_account_immutable';
        END IF;
        -- Reject direct counter edits. Access to triggers/DDL remains privileged.
        IF NEW.pending IS DISTINCT FROM OLD.pending AND pg_trigger_depth() = 1 THEN
            RAISE EXCEPTION 'cell.admission_counter_immutable';
        END IF;
    END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER admission_account_guard BEFORE INSERT OR UPDATE OR DELETE ON oly_cell.admission_accounts
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_admission_account();

CREATE FUNCTION oly_cell.mark_admission() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
    IF TG_OP = 'UPDATE' THEN
        IF NEW.admission_metered IS DISTINCT FROM OLD.admission_metered THEN
            RAISE EXCEPTION 'cell.admission_marker_immutable';
        END IF;
    ELSE
        NEW.admission_metered := NEW.state IN ('accepted','running') AND EXISTS (
            SELECT 1 FROM oly_cell.admission_accounts a
            WHERE a.tenant_id=NEW.tenant_id AND a.partition_id=NEW.partition_id
              AND a.principal_id=NEW.principal_id);
    END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER receipt_admission_marker BEFORE INSERT OR UPDATE OF admission_metered ON oly_cell.receipts
    FOR EACH ROW EXECUTE FUNCTION oly_cell.mark_admission();

-- AFTER INSERT avoids consuming capacity for ON CONFLICT DO NOTHING. Concurrent
-- streams share the atomic account update. Any later failure rolls it back too.
CREATE FUNCTION oly_cell.account_admission() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
    IF TG_OP = 'INSERT' THEN
        UPDATE oly_cell.admission_accounts SET pending=pending+1
        WHERE tenant_id=NEW.tenant_id AND partition_id=NEW.partition_id
          AND principal_id=NEW.principal_id AND pending < max_pending;
        IF NOT FOUND THEN RAISE EXCEPTION 'cell.admission_quota_exhausted'; END IF;
    ELSIF OLD.state IN ('accepted','running') AND NEW.state NOT IN ('accepted','running') THEN
        UPDATE oly_cell.admission_accounts SET pending=pending-1
        WHERE tenant_id=OLD.tenant_id AND partition_id=OLD.partition_id
          AND principal_id=OLD.principal_id AND pending > 0;
        IF NOT FOUND THEN RAISE EXCEPTION 'cell.admission_counter_inconsistent'; END IF;
    END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER receipt_admission_account AFTER INSERT OR UPDATE OF state ON oly_cell.receipts
    FOR EACH ROW WHEN (NEW.admission_metered) EXECUTE FUNCTION oly_cell.account_admission();

INSERT INTO oly_cell.schema_migrations(version,candidate) VALUES (12,'0012_admission_quota');
COMMIT;
